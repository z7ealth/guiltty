// The title bar's pictures (book chapter 31): guiltty's logo, and the
// minimize, maximize, restore and close buttons. They're drawn here on
// the CPU, at exactly the size they're shown, into premultiplied RGBA
// pixels that a backend uploads as images (image_create). The layout
// (where they go, which one is lit) is main.c's.
#pragma once

#include <stdint.h>

#include "images.h"

enum chrome_icon : uint8_t {
    CHROME_MINIMIZE,
    CHROME_MAXIMIZE,
    CHROME_RESTORE, // maximize's icon while maximized
    CHROME_CLOSE,
    chrome_icon_count,
};

// How a button looks: its icon in `fg`, on a background in `bg` with
// coverage `bg_alpha` (0: none). The background is a circle as tall as
// `circle` pixels, centered, or with circle 0 the whole picture.
struct chrome_look {
    int icon; // the icon's side in pixels
    int thickness; // its lines' width in pixels
    int circle;
    uint8_t fg[3], bg[3];
    uint8_t bg_alpha;
};

// The logo, size x size pixels. False if out of memory.
[[nodiscard]] bool chrome_logo(int size, struct pixels *out);

// One button, w x h pixels. False if out of memory or a size is silly.
[[nodiscard]] bool chrome_button(enum chrome_icon icon, const struct chrome_look *look, int w, int h,
                                 struct pixels *out);
