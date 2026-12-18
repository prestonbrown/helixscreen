// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Screen Orientation setting on iOS. SDL answers UIKit's question of which
// orientations the app supports from SDL_HINT_ORIENTATIONS; without the hint it
// allows only the shape of the window it created, which is landscape.

#include "system/ios_orientation.h"

#include <SDL.h>
#import <UIKit/UIKit.h>

void helix::ios_set_orientations(const char* sdl_orientations) {
    SDL_SetHint(SDL_HINT_ORIENTATIONS, sdl_orientations);
    for (UIScene* scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) {
            continue;
        }
        for (UIWindow* window in ((UIWindowScene*)scene).windows) {
            [window.rootViewController setNeedsUpdateOfSupportedInterfaceOrientations];
        }
    }
}
