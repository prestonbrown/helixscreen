// SPDX-License-Identifier: GPL-3.0-or-later
//
// The safe area of the app's window, for LVGL's SDL driver
// (patches/lvgl_sdl_window.patch), which sizes the UI to avoid the notch or
// Dynamic Island. SDL2 itself has no safe-area query on UIKit.

#import <UIKit/UIKit.h>

#include <SDL.h>
#include <SDL_syswm.h>

/// The window's left and right safe-area insets in native pixels, 0 when unknown.
void helix_ios_safe_area_side_insets(SDL_Window* window, int* left, int* right) {
    *left = 0;
    *right = 0;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_UIKIT ||
        info.info.uikit.window == nil) {
        return;
    }
    UIWindow* uiwindow = info.info.uikit.window;
    const UIEdgeInsets insets = uiwindow.safeAreaInsets;
    const CGFloat scale = uiwindow.screen.nativeScale;
    *left = (int)(insets.left * scale + 0.5);
    *right = (int)(insets.right * scale + 0.5);
}
