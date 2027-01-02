#ifndef INSTAR_UI_LINUX_RENDER_H
#define INSTAR_UI_LINUX_RENDER_H

#include "ui.h"
#include <X11/Xlib.h>
#include <cairo.h>

typedef enum { UI_BACKEND_AUTO, UI_BACKEND_VULKAN, UI_BACKEND_SOFTWARE } UiLinuxBackend;
typedef struct UiVulkan UiVulkan;
typedef enum { UI_VULKAN_FAILED, UI_VULKAN_PRESENTED, UI_VULKAN_RETRY } UiVulkanPresent;

UiLinuxBackend ui_linux_backend(void);
void ui_linux_profile(const char *message);
UiVulkan *ui_vulkan_open(Display *display, Window window);
void ui_vulkan_close(UiVulkan *vk);
UiVulkanPresent ui_vulkan_present(UiVulkan *vk, int width, int height, const UiDraw *draws, size_t count);

bool ui_rasterize(uint8_t *rgba, int width, int height, int scale, const UiDraw *draws, size_t count);
bool ui_software_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count);
char *ui_cairo_string(const char *value, size_t length);
void ui_cairo_font(cairo_t *ctx, float size, int weight, const char *family, size_t family_len, int slant);
cairo_surface_t *ui_cairo_asset(UiDraw draw, int scale);
bool ui_cairo_path(cairo_t *ctx, UiDraw draw);

#endif
