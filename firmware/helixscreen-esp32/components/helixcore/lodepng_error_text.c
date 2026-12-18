// SPDX-License-Identifier: GPL-3.0-or-later
// lodepng's error text, sized for the app image: CMakeLists.txt builds lodepng.c
// with LODEPNG_NO_COMPILE_ERROR_TEXT, dropping its ~6 KB of strings.

// LVGL logs this next to the numeric code; lodepng.c's switch() lists what
// each code means.
const char* lodepng_error_text(unsigned code) {
    (void)code;
    return "lodepng error (code meanings: lib/lvgl/src/libs/lodepng/lodepng.c)";
}
