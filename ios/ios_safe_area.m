// SPDX-License-Identifier: GPL-3.0-or-later
//
// The safe area of the app's window, for LVGL's SDL driver
// (patches/lvgl_sdl_window.patch), which keeps the UI clear of the notch or
// Dynamic Island, the status area and the home indicator. SDL2 itself has no
// safe-area query on UIKit.

#import <UIKit/UIKit.h>

#include <SDL.h>
#include <SDL_syswm.h>

#include "render_scale.h"

/// The window's safe-area insets in native pixels, all 0 when unknown.
void helix_ios_safe_area_insets(SDL_Window* window, helix_render_insets_t* out) {
    *out = (helix_render_insets_t){0, 0, 0, 0};
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_UIKIT ||
        info.info.uikit.window == nil) {
        return;
    }
    UIWindow* uiwindow = info.info.uikit.window;
    const UIEdgeInsets insets = uiwindow.safeAreaInsets;
    const CGFloat scale = uiwindow.screen.nativeScale;
    out->left = (int)(insets.left * scale + 0.5);
    out->top = (int)(insets.top * scale + 0.5);
    out->right = (int)(insets.right * scale + 0.5);
    out->bottom = (int)(insets.bottom * scale + 0.5);
}
