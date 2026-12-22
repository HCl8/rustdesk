#include "wayland_video.h"
#include "wayland_video_scaler.h"

#include <gdk/gdkwayland.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

namespace {
constexpr char kChannel[] = "org.rustdesk.rustdesk/wayland_video";
constexpr int kScaleUnit = 120;
constexpr int kMaxDimension = 8192;

struct Mapping {
  Mapping(uint32_t* pixels, size_t size) : pixels(pixels), size(size) {}
  ~Mapping() { munmap(pixels, size); }

  uint32_t* pixels;
  size_t size;
};

struct Buffer {
  wl_buffer* handle = nullptr;
  std::shared_ptr<Mapping> mapping;
  bool busy = false;
  bool writing = false;
};

struct Video;
// Decoders submit frames from worker threads. Wayland requests and object
// destruction stay on the GTK thread.
std::mutex frames_mutex;
std::unordered_map<int64_t, Video*> videos;

struct Video {
  GtkWindow* window;
  GtkWidget* view;
  FlMethodChannel* channel = nullptr;
  wl_display* display = nullptr;
  wl_compositor* compositor = nullptr;
  wl_subcompositor* subcompositor = nullptr;
  wl_shm* shm = nullptr;
  wp_viewporter* viewporter = nullptr;
  wp_fractional_scale_manager_v1* scale_manager = nullptr;
  wl_surface* surface = nullptr;
  wl_subsurface* subsurface = nullptr;
  wp_viewport* viewport = nullptr;
  wp_fractional_scale_v1* fractional_scale = nullptr;
  wl_callback* frame_callback = nullptr;
  std::array<Buffer, 2> buffers;
  Buffer* pending = nullptr;
  int64_t texture = 0;
  int64_t request_id = 0;
  int width = 0;
  int height = 0;
  int x = 0;
  int y = 0;
  int logical_width = 0;
  int logical_height = 0;
  bool adaptive = false;
  bool pad_edges = false;
  int buffer_width = 0;
  int buffer_height = 0;
  int image_width = 0;
  int image_height = 0;
  int image_x = 0;
  int image_y = 0;
  std::shared_ptr<WaylandVideoScaler> scaler;
  uint32_t scale = 0;
  uint32_t reported_scale = 0;
  guint timer = 0;
  bool bound = false;

  void send_state(uint32_t value) {
    if (reported_scale == value) return;
    reported_scale = value;
    g_autoptr(FlValue) args = fl_value_new_map();
    const double factor = double(value) / kScaleUnit;
    fl_value_set_string_take(args, "request", fl_value_new_int(request_id));
    fl_value_set_string_take(args, "scale", fl_value_new_float(factor));
    if (value) {
      fl_value_set_string_take(args, "imageWidth", fl_value_new_float(image_width / factor));
      fl_value_set_string_take(args, "imageHeight", fl_value_new_float(image_height / factor));
      fl_value_set_string_take(args, "imageX", fl_value_new_float(image_x / factor));
      fl_value_set_string_take(args, "imageY", fl_value_new_float(image_y / factor));
    }
    fl_method_channel_invoke_method(channel, "state", args, nullptr, nullptr, nullptr);
  }

  void release_buffers() {
    std::lock_guard<std::mutex> lock(frames_mutex);
    if (bound) videos.erase(texture);
    bound = false;
    pending = nullptr;
    scaler.reset();
    for (auto& buffer : buffers) {
      if (buffer.handle) wl_buffer_destroy(buffer.handle);
      buffer = {};
    }
  }

  void reset_video() {
    send_state(0);
    if (frame_callback) wl_callback_destroy(frame_callback);
    frame_callback = nullptr;
    if (bound) {
      wl_surface_attach(surface, nullptr, 0, 0);
      wl_surface_commit(surface);
    }
    release_buffers();
  }

  void close_surface() {
    reset_video();
    if (viewport) wp_viewport_destroy(viewport);
    if (fractional_scale) wp_fractional_scale_v1_destroy(fractional_scale);
    if (subsurface) wl_subsurface_destroy(subsurface);
    if (surface) wl_surface_destroy(surface);
    surface = nullptr;
    subsurface = nullptr;
    viewport = nullptr;
    fractional_scale = nullptr;
    scale = 0;
  }

  ~Video() {
    if (timer) g_source_remove(timer);
    reported_scale = 0;
    close_surface();
    if (scale_manager) wp_fractional_scale_manager_v1_destroy(scale_manager);
    if (viewporter) wp_viewporter_destroy(viewporter);
    if (shm) wl_shm_destroy(shm);
    if (subcompositor) wl_subcompositor_destroy(subcompositor);
    if (compositor) wl_compositor_destroy(compositor);
  }

  bool open_surface(GdkWindow* gdk_window);
  bool allocate_buffers();
  bool update();
};

void global(void* data, wl_registry* registry, uint32_t name,
            const char* interface, uint32_t version) {
  auto& v = *static_cast<Video*>(data);
  if (!v.compositor && g_str_equal(interface, wl_compositor_interface.name) && version >= 4)
    v.compositor = static_cast<wl_compositor*>(wl_registry_bind(registry, name, &wl_compositor_interface, 4));
  if (!v.subcompositor && g_str_equal(interface, wl_subcompositor_interface.name))
    v.subcompositor = static_cast<wl_subcompositor*>(wl_registry_bind(registry, name, &wl_subcompositor_interface, 1));
  if (!v.shm && g_str_equal(interface, wl_shm_interface.name))
    v.shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
  if (!v.viewporter && g_str_equal(interface, wp_viewporter_interface.name))
    v.viewporter = static_cast<wp_viewporter*>(wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
  if (!v.scale_manager && g_str_equal(interface, wp_fractional_scale_manager_v1_interface.name))
    v.scale_manager = static_cast<wp_fractional_scale_manager_v1*>(wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1));
}

const wl_registry_listener registry_listener = {global, [](void*, wl_registry*, uint32_t) {}};
const wp_fractional_scale_v1_listener scale_listener = {
    [](void* data, wp_fractional_scale_v1*, uint32_t scale) {
      static_cast<Video*>(data)->scale = scale;
    }};
const wl_buffer_listener release_listener = {
    [](void* data, wl_buffer*) {
      std::lock_guard<std::mutex> lock(frames_mutex);
      static_cast<Buffer*>(data)->busy = false;
    }};
const wl_callback_listener frame_listener = {
    [](void* data, wl_callback* callback, uint32_t) {
      wl_callback_destroy(callback);
      static_cast<Video*>(data)->frame_callback = nullptr;
    }};

bool Video::open_surface(GdkWindow* gdk_window) {
  if (!display) {
    display = gdk_wayland_display_get_wl_display(gdk_window_get_display(gdk_window));
    auto* registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, this);
    const int result = wl_display_roundtrip(display);
    wl_registry_destroy(registry);
    if (result < 0) return false;
  }
  if (!compositor || !subcompositor || !shm || !viewporter || !scale_manager) return false;
  auto* parent = gdk_wayland_window_get_wl_surface(gdk_window);
  if (!parent) return false;
  surface = wl_compositor_create_surface(compositor);
  viewport = wp_viewporter_get_viewport(viewporter, surface);
  fractional_scale = wp_fractional_scale_manager_v1_get_fractional_scale(scale_manager, surface);
  wp_fractional_scale_v1_add_listener(fractional_scale, &scale_listener, this);
  subsurface = wl_subcompositor_get_subsurface(subcompositor, surface, parent);
  wl_subsurface_place_below(subsurface, parent);
  wl_subsurface_set_desync(subsurface);
  auto* input = wl_compositor_create_region(compositor);
  wl_surface_set_input_region(surface, input);
  wl_region_destroy(input);
  wl_surface_commit(surface);
  gtk_widget_queue_draw(GTK_WIDGET(window));
  return true;
}

bool Video::allocate_buffers() {
  size_t size = size_t(buffer_width) * buffer_height * sizeof(uint32_t);
  for (auto& buffer : buffers) {
    int fd = memfd_create("rustdesk-video", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, size) != 0) {
      close(fd);
      return false;
    }
    auto* pixels = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
      close(fd);
      return false;
    }
    auto* pool = wl_shm_create_pool(shm, fd, size);
    close(fd);
    buffer.mapping = std::make_shared<Mapping>(static_cast<uint32_t*>(pixels), size);
    buffer.handle = wl_shm_pool_create_buffer(pool, 0, buffer_width, buffer_height,
                                               buffer_width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    wl_buffer_add_listener(buffer.handle, &release_listener, &buffer);
  }
  std::lock_guard<std::mutex> lock(frames_mutex);
  videos[texture] = this;
  bound = true;
  return true;
}

bool Video::update() {
  auto* gdk_window = gtk_widget_get_window(GTK_WIDGET(window));
  if (texture == 0 || !gdk_window || !GDK_IS_WAYLAND_WINDOW(gdk_window) ||
      !gtk_widget_get_mapped(GTK_WIDGET(window)) ||
      (!adaptive && !(gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_FULLSCREEN))) {
    if (surface) close_surface();
    return texture != 0;
  }
  if (!surface && !open_surface(gdk_window)) return false;
  // Match KWin's rounded device-space viewport so the composed video is 1:1.
  const int pixel_width = std::lround(double(logical_width) * scale / kScaleUnit);
  const int pixel_height = std::lround(double(logical_height) * scale / kScaleUnit);
  const bool exact_size = pixel_width >= width && pixel_width - width <= 1 &&
                          pixel_height >= height && pixel_height - height <= 1;
  const bool allowed = scale && pixel_width > 0 && pixel_height > 0 &&
      pixel_width <= kMaxDimension + 1 && pixel_height <= kMaxDimension + 1 &&
      ((adaptive && x + logical_width <= gtk_widget_get_allocated_width(view) &&
                    y + logical_height <= gtk_widget_get_allocated_height(view)) ||
       (!adaptive && exact_size && scale % kScaleUnit != 0));
  if (bound && (!allowed || pixel_width != buffer_width || pixel_height != buffer_height)) {
    reset_video();
  }
  if (!allowed) return true;
  if (!bound) {
    buffer_width = pixel_width;
    buffer_height = pixel_height;
    image_width = width;
    image_height = height;
    image_x = image_y = 0;
    pad_edges = exact_size;
    if (!exact_size) {
      const double fit = std::min(double(pixel_width) / width, double(pixel_height) / height);
      image_width = std::max(1L, std::lround(width * fit));
      image_height = std::max(1L, std::lround(height * fit));
      image_x = (pixel_width - image_width) / 2;
      image_y = (pixel_height - image_height) / 2;
      if (image_width != width || image_height != height) {
        scaler = std::make_shared<WaylandVideoScaler>(width, height, image_width, image_height);
      }
    }
    if (!allocate_buffers()) {
      close_surface();
      return false;
    }
    int view_x = 0;
    int view_y = 0;
    gtk_widget_translate_coordinates(view, GTK_WIDGET(window), 0, 0, &view_x, &view_y);
    wl_subsurface_set_position(subsurface, view_x + x, view_y + y);
    wp_viewport_set_destination(viewport, logical_width, logical_height);
    gtk_widget_queue_draw(GTK_WIDGET(window));
  }
  {
    std::lock_guard<std::mutex> lock(frames_mutex);
    if (!pending || frame_callback) return true;
    wl_surface_attach(surface, pending->handle, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, buffer_width, buffer_height);
    frame_callback = wl_surface_frame(surface);
    wl_callback_add_listener(frame_callback, &frame_listener, this);
    wl_surface_commit(surface);
    pending->busy = true;
    pending = nullptr;
  }
  send_state(scale);
  return true;
}

int64_t get_int(FlValue* args, const char* key) {
  auto* value = fl_value_lookup_string(args, key);
  return value && fl_value_get_type(value) == FL_VALUE_TYPE_INT ? fl_value_get_int(value) : 0;
}

void call(FlMethodChannel*, FlMethodCall* method, gpointer data) {
  auto& v = *static_cast<Video*>(data);
  auto* args = fl_method_call_get_args(method);
  if (!g_str_equal(fl_method_call_get_name(method), "setTexture") ||
      fl_value_get_type(args) != FL_VALUE_TYPE_MAP) {
    fl_method_call_respond_not_implemented(method, nullptr);
    return;
  }
  auto texture = get_int(args, "texture");
  const auto width = get_int(args, "width");
  const auto height = get_int(args, "height");
  const auto x = get_int(args, "x");
  const auto y = get_int(args, "y");
  const auto logical_width = get_int(args, "logicalWidth");
  const auto logical_height = get_int(args, "logicalHeight");
  const bool adaptive = get_int(args, "adaptive") == 1;
  if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension ||
      x < 0 || y < 0 || x > kMaxDimension || y > kMaxDimension ||
      logical_width <= 0 || logical_height <= 0 ||
      logical_width > kMaxDimension || logical_height > kMaxDimension) {
    texture = 0;
  }
  v.request_id = get_int(args, "request");
  auto* gdk_window = gtk_widget_get_window(GTK_WIDGET(v.window));
  const bool fullscreen = gdk_window && (gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_FULLSCREEN);
  if (texture == 0) {
    v.close_surface();
  } else if (v.bound && v.texture == texture && v.width == width && v.height == height &&
             v.x == x && v.y == y && v.logical_width == logical_width &&
             v.logical_height == logical_height && v.pad_edges &&
             (adaptive || (fullscreen && v.scale % kScaleUnit != 0))) {
    v.adaptive = adaptive;
    // A matching fullscreen frame can be reused across view modes even when
    // the host is idle and has no new frame to send.
    v.reported_scale = 0;
    v.send_state(v.scale);
    fl_method_call_respond_success(method, nullptr, nullptr);
    return;
  } else {
    v.reset_video();
  }
  v.texture = texture;
  if (texture) {
    v.width = width;
    v.height = height;
    v.x = x;
    v.y = y;
    v.logical_width = logical_width;
    v.logical_height = logical_height;
    v.adaptive = adaptive;
    if (!v.timer) {
      v.timer = g_timeout_add(8, [](gpointer data) -> gboolean {
        auto& video = *static_cast<Video*>(data);
        if (video.update()) return G_SOURCE_CONTINUE;
        video.timer = 0;
        return G_SOURCE_REMOVE;
      }, &v);
    }
  }
  fl_method_call_respond_success(method, nullptr, nullptr);
}
}  // namespace

void wayland_video_register(GtkWindow* window, FlView* view) {
  if (!GDK_IS_WAYLAND_DISPLAY(gtk_widget_get_display(GTK_WIDGET(window))) ||
      g_object_get_data(G_OBJECT(window), kChannel)) return;
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  auto* channel = fl_method_channel_new(fl_engine_get_binary_messenger(fl_view_get_engine(view)),
                                        kChannel, FL_METHOD_CODEC(codec));
  auto* video = new Video{};
  video->window = window;
  video->view = GTK_WIDGET(view);
  video->channel = channel;
  fl_method_channel_set_method_call_handler(channel, call, video,
      [](gpointer data) { delete static_cast<Video*>(data); });
  g_object_set_data_full(G_OBJECT(window), kChannel, channel, g_object_unref);
  g_signal_connect(window, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer data) {
    fl_method_channel_set_method_call_handler(FL_METHOD_CHANNEL(data), nullptr, nullptr, nullptr);
  }), channel);
}

extern "C" void rustdesk_wayland_video_submit(void* texture, const uint8_t* rgba,
                                               int len, int width, int height) {
  const auto id = reinterpret_cast<int64_t>(texture);
  std::unique_lock<std::mutex> lock(frames_mutex);
  auto entry = videos.find(id);
  if (entry == videos.end()) return;
  auto& video = *entry->second;
  if (width != video.width || height != video.height || len != width * height * 4) return;
  for (auto& buffer : video.buffers) {
    if (buffer.busy || buffer.writing) continue;
    if (video.pending == &buffer) video.pending = nullptr;
    buffer.writing = true;
    auto mapping = buffer.mapping;
    auto scaler = video.scaler;
    const int stride = video.buffer_width;
    const int rows = video.buffer_height;
    const int image_x = video.image_x;
    const int image_y = video.image_y;
    const bool pad_edges = video.pad_edges;
    // The decoder thread can finish the copy while the GTK thread resizes or
    // leaves the session. Keep this mapping alive and publish only if it still
    // belongs to the active set of buffers.
    lock.unlock();
    auto* pixels = mapping->pixels;
    if (scaler) {
      scaler->scale(rgba, pixels + size_t(image_y) * stride + image_x, stride);
    } else {
      // ABGR from the decoder is RGBA in memory. Wayland XRGB8888 is BGRX.
      // Fill a spare edge pixel rather than stretching a matching frame.
      const int copy_height = pad_edges ? rows : height;
      for (int y = 0; y < copy_height; ++y) {
        const auto* source = rgba + size_t(std::min(y, height - 1)) * width * 4;
        auto* destination = pixels + size_t(y + image_y) * stride + image_x;
        for (int x = 0; x < width; ++x, source += 4) {
          destination[x] = (uint32_t(source[0]) << 16) | (uint32_t(source[1]) << 8) | source[2];
        }
        if (pad_edges && stride > width) destination[width] = destination[width - 1];
      }
    }
    lock.lock();
    entry = videos.find(id);
    if (entry == videos.end()) return;
    for (auto& current : entry->second->buffers) {
      if (current.mapping != mapping) continue;
      current.writing = false;
      entry->second->pending = &current;
      break;
    }
    return;
  }
}
