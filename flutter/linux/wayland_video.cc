#include "wayland_video.h"

#include <gdk/gdkwayland.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

namespace {
constexpr char kChannel[] = "org.rustdesk.rustdesk/wayland_video";
constexpr int kScaleUnit = 120;
constexpr int kMaxDimension = 8192;

struct Buffer {
  wl_buffer* handle = nullptr;
  uint32_t* pixels = nullptr;
  size_t size = 0;
  bool busy = false;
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
  int width = 0;
  int height = 0;
  int logical_width = 0;
  int logical_height = 0;
  int buffer_width = 0;
  int buffer_height = 0;
  uint32_t scale = 0;
  uint32_t reported_scale = 0;
  guint timer = 0;
  bool bound = false;

  void send_state(uint32_t value) {
    if (reported_scale == value) return;
    reported_scale = value;
    g_autoptr(FlValue) args = fl_value_new_map();
    fl_value_set_string_take(args, "texture", fl_value_new_int(texture));
    fl_value_set_string_take(args, "scale", fl_value_new_float(double(value) / kScaleUnit));
    fl_method_channel_invoke_method(channel, "state", args, nullptr, nullptr, nullptr);
  }

  void release_buffers() {
    std::lock_guard<std::mutex> lock(frames_mutex);
    if (bound) videos.erase(texture);
    bound = false;
    pending = nullptr;
    for (auto& buffer : buffers) {
      if (buffer.handle) wl_buffer_destroy(buffer.handle);
      if (buffer.pixels) munmap(buffer.pixels, buffer.size);
      buffer = {};
    }
  }

  void close_surface() {
    send_state(0);
    release_buffers();
    if (frame_callback) wl_callback_destroy(frame_callback);
    if (viewport) wp_viewport_destroy(viewport);
    if (fractional_scale) wp_fractional_scale_v1_destroy(fractional_scale);
    if (subsurface) wl_subsurface_destroy(subsurface);
    if (surface) wl_surface_destroy(surface);
    surface = nullptr;
    subsurface = nullptr;
    viewport = nullptr;
    fractional_scale = nullptr;
    frame_callback = nullptr;
    scale = 0;
    logical_width = logical_height = 0;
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
    buffer.pixels = static_cast<uint32_t*>(pixels);
    buffer.size = size;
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
      !(gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_FULLSCREEN)) {
    if (surface) close_surface();
    return texture != 0;
  }
  if (!surface && !open_surface(gdk_window)) return false;
  const int w = gtk_widget_get_allocated_width(view);
  const int h = gtk_widget_get_allocated_height(view);
  // The surface size is integral in Wayland. Allow the one logical pixel
  // needed to represent a fullscreen extent such as 2880 / 1.75.
  const int pixel_width = std::lround(double(w) * scale / kScaleUnit);
  const int pixel_height = std::lround(double(h) * scale / kScaleUnit);
  const bool matches = scale && scale % kScaleUnit != 0 &&
      pixel_width >= width && pixel_width - width <= 1 &&
      pixel_height >= height && pixel_height - height <= 1;
  if (!matches || (bound && (pixel_width != buffer_width || pixel_height != buffer_height))) {
    if (bound) {
      send_state(0);
      wl_surface_attach(surface, nullptr, 0, 0);
      wl_surface_commit(surface);
      if (frame_callback) wl_callback_destroy(frame_callback);
      frame_callback = nullptr;
      release_buffers();
    }
    if (!matches) return true;
  }
  if (!bound) {
    // KWin snaps the integral viewport destination to physical pixels. Fill
    // any extra edge pixel in the buffer instead of stretching the frame.
    buffer_width = pixel_width;
    buffer_height = pixel_height;
    if (!allocate_buffers()) {
      close_surface();
      return false;
    }
  }
  {
    std::lock_guard<std::mutex> lock(frames_mutex);
    if (!pending || frame_callback) return true;
    if (w != logical_width || h != logical_height) {
      wp_viewport_set_destination(viewport, w, h);
      logical_width = w;
      logical_height = h;
    }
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
  if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension)
    texture = 0;
  if (v.texture != texture || (texture && (width != v.width || height != v.height))) {
    v.close_surface();
    v.texture = texture;
    v.width = texture ? width : 0;
    v.height = texture ? height : 0;
    if (texture && !v.timer) {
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
  std::lock_guard<std::mutex> lock(frames_mutex);
  const auto entry = videos.find(reinterpret_cast<int64_t>(texture));
  if (entry == videos.end()) return;
  auto& v = *entry->second;
  if (width != v.width || height != v.height || len != width * height * 4) return;
  for (auto& buffer : v.buffers) {
    if (buffer.busy) continue;
    // The Rust decoder's ABGR format is RGBA in memory on Linux amd64.
    // Wayland XRGB8888 is BGRX in memory.
    for (int y = 0; y < v.buffer_height; ++y) {
      const auto* source = rgba + size_t(std::min(y, height - 1)) * width * 4;
      auto* destination = buffer.pixels + size_t(y) * v.buffer_width;
      for (int x = 0; x < width; ++x) {
        destination[x] = (uint32_t(source[0]) << 16) | (uint32_t(source[1]) << 8) | source[2];
        source += 4;
      }
      if (v.buffer_width > width) destination[width] = destination[width - 1];
    }
    v.pending = &buffer;
    return;
  }
}
