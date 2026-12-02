#include "chrome.h"

#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>

// --- The logo ---

// guiltty's icon, baked in like the shaders, so there's no file to find.
// It's drawn small, so it's made from the biggest one, scaled down here.
static const uint8_t logo_png[] = {
#embed "../../../priv/icons/guiltty-256.png"
};

// An area average: each pixel of the size x size result is the mean of
// the source pixels under it. The source is premultiplied, so averaging
// its channels is right, and edges don't darken. Returns nullptr when
// out of memory.
static uint8_t *shrink(const struct pixels *src, int size) {
    size_t bytes;
    if (size <= 0 || ckd_mul(&bytes, (size_t)size * (size_t)size, 4))
        return nullptr;
    uint8_t *out = malloc(bytes);
    if (out == nullptr)
        return nullptr;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            // The source rectangle: at least one pixel.
            size_t x0 = (size_t)x * src->width / (size_t)size, x1 = (size_t)(x + 1) * src->width / (size_t)size;
            size_t y0 = (size_t)y * src->height / (size_t)size, y1 = (size_t)(y + 1) * src->height / (size_t)size;
            x1 = x1 > x0 ? x1 : x0 + 1;
            y1 = y1 > y0 ? y1 : y0 + 1;
            uint32_t sum[4] = {0};
            for (size_t sy = y0; sy < y1; sy++)
                for (size_t sx = x0; sx < x1; sx++)
                    for (int c = 0; c < 4; c++)
                        sum[c] += src->rgba[(sy * src->width + sx) * 4 + (size_t)c];
            uint32_t n = (uint32_t)((x1 - x0) * (y1 - y0));
            for (int c = 0; c < 4; c++)
                out[((size_t)y * (size_t)size + (size_t)x) * 4 + (size_t)c] = (uint8_t)((sum[c] + n / 2) / n);
        }
    return out;
}

bool chrome_logo(int size, struct pixels *out) {
    struct pixels logo;
    if (!image_decode(IMAGE_PNG, 0, 0, logo_png, sizeof logo_png, &logo))
        return false;
    uint8_t *rgba = shrink(&logo, size);
    free(logo.rgba);
    if (rgba == nullptr)
        return false;
    *out = (struct pixels){(uint32_t)size, (uint32_t)size, rgba};
    return true;
}

// --- The buttons ---

// Whether a point is on the icon: minimize (a bar), maximize (a square),
// restore (two squares, one behind the other) or close (an X), in a
// square of side s from (left, top). Lines are t wide.
static bool on_icon(enum chrome_icon icon, double x, double y, double left, double top, double s,
                    double t) {
    double right = left + s, bottom = top + s;
    // On the outline of the square from (x0, y0) to (x1, y1).
#define OUTLINE(x0, y0, x1, y1)                                                                    \
    (x >= (x0) && x <= (x1) && y >= (y0) && y <= (y1) &&                                           \
     (x < (x0) + t || x > (x1) - t || y < (y0) + t || y > (y1) - t))
    switch (icon) {
    case CHROME_MINIMIZE: // along the square's bottom, where GNOME and Windows put it
        return x >= left && x <= right && y >= bottom - t && y <= bottom;
    case CHROME_MAXIMIZE:
        return OUTLINE(left, top, right, bottom);
    case CHROME_RESTORE: {
        // The front square, lower left; of the one behind, only the top and
        // right edges that stick out.
        double d = 0.25 * s;
        return OUTLINE(left, top + d, right - d, bottom) ||
               (OUTLINE(left + d, top, right, bottom - d) && (x > right - d || y < top + d));
    }
    case CHROME_CLOSE: {
        // The two diagonals: distance to y = x and y = -x, around the center.
        if (x < left || x > right || y < top || y > bottom)
            return false;
        double u = x - (left + right) / 2, v = y - (top + bottom) / 2;
        return fabs(u - v) / sqrt(2.0) <= t / 2 || fabs(u + v) / sqrt(2.0) <= t / 2;
    }
    case chrome_icon_count:
        break;
    }
#undef OUTLINE
    unreachable();
}

// "Over" for premultiplied pixels: `color` with coverage a (0..1) on top
// of what's at p.
static void over(uint8_t *p, const uint8_t color[3], double a) {
    for (int c = 0; c < 3; c++)
        p[c] = (uint8_t)lround(color[c] * a + p[c] * (1 - a));
    p[3] = (uint8_t)lround(255 * a + p[3] * (1 - a));
}

bool chrome_button(enum chrome_icon icon, const struct chrome_look *look, int w, int h, struct pixels *out) {
    size_t bytes;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || ckd_mul(&bytes, (size_t)w * (size_t)h, 4))
        return false;
    uint8_t *rgba = calloc(bytes, 1);
    if (rgba == nullptr)
        return false;
    // The icon on whole pixels, so its lines come out sharp and the same
    // on all four sides; the circle around the picture's center.
    double s = look->icon, t = look->thickness > 1 ? look->thickness : 1;
    double left = floor((w - s) / 2), top = floor((h - s) / 2);
    double cx = w / 2.0, cy = h / 2.0, radius = look->circle / 2.0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            // Each pixel sampled 4 x 4 times, so the X's diagonals and the
            // circle's edge come out smooth.
            int on_bg = 0, on_fg = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    double px = x + (sx + 0.5) / 4, py = y + (sy + 0.5) / 4;
                    on_bg += look->circle == 0 || hypot(px - cx, py - cy) <= radius;
                    on_fg += on_icon(icon, px, py, left, top, s, t);
                }
            uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4;
            if (look->bg_alpha > 0 && on_bg > 0)
                over(p, look->bg, on_bg / 16.0 * look->bg_alpha / 255.0);
            if (on_fg > 0)
                over(p, look->fg, on_fg / 16.0);
        }
    *out = (struct pixels){(uint32_t)w, (uint32_t)h, rgba};
    return true;
}
