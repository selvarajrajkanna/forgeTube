#pragma once

#include <cstdint>

namespace omega::ui {

// Direct Wayland subsurface HUD (`wl_subcompositor` + `wl_shm` ARGB8888, desync mode)
// for Stats for Nerds. Updates independently of NUI/DALi so 1 Hz stat redraws never wake
// the managed UI thread or re-composite the full-screen NUI surface.

constexpr int kHudX = 36;
constexpr int kHudY = 28;
constexpr int kHudWidth = 980;
constexpr int kHudHeight = 128;

// Renders premultiplied ARGB8888 pixels (rounded dark backdrop + crisp monospace text) into `dst`.
void render_hud_argb8888(uint32_t* dst, int width, int height, const char* text, float opacity);

// Lazily attaches a desync Wayland subsurface above `ecore_window` and presents `text`.
void hud_update(void* ecore_window, const char* text, float opacity);

// Detaches the Wayland subsurface buffer so the HUD disappears immediately.
void hud_hide();

// Releases all Wayland subsurface and shared-memory resources.
void hud_destroy();

}  // namespace omega::ui
