#pragma once

#include <flutter_linux/flutter_linux.h>
#include <gtk/gtk.h>

void wayland_video_register(GtkWindow* window, FlView* view);
