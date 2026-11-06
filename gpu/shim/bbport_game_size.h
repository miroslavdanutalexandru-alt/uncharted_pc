// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// bbport: the game's own render size, the native size of its scene targets: BB_GAME_RES
// (Uncharted, src/runtime_display.c: the same bounds, made even), else 1920x1080.
#include <cstdio>
#include <cstdlib>

namespace BbGameSize {
struct Size {
    unsigned width, height;
};
inline Size Get() {
    static const Size size = [] {
        Size s{1920, 1080};
        if (const char* res = std::getenv("BB_GAME_RES")) {
            unsigned w = 0, h = 0;
            if (std::sscanf(res, "%ux%u", &w, &h) == 2 && w >= 640 && h >= 360 && w <= 7680 &&
                h <= 4320) {
                s = {w & ~1u, h & ~1u};
            }
        }
        return s;
    }();
    return size;
}
} // namespace BbGameSize
