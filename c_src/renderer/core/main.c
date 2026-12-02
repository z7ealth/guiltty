// guiltty's renderer: a separate program that Guiltty.Window runs as an
// Erlang port. It keeps a mirror of the visible cells, draws them through a
// backend, and reports keys, mouse, paste and window resizes. If it
// crashes, only the window goes away.
//
// Text arrives as codepoints and cluster ids (see protocol.h). Each one is
// looked up in the glyph atlas (atlas.c), which draws it with the right
// font the first time (fonts.c).
//
//   guiltty_gl           port mode: talks the protocol on stdin/stdout
//   guiltty_gl --replay FILE [--screenshot OUT.ppm]
//                        plays back messages a Window recorded
//                        (GUILTTY_RECORD=FILE), and saves the last frame
//   guiltty_gl --demo    standalone: draws a fixed screen, no port
//
// stdout belongs to the protocol. Diagnostics go to stderr only.

#define _GNU_SOURCE

#include <SDL3/SDL.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

#include "atlas.h"
#include "backend.h"
#include "chrome.h"
#include "fonts.h"
#include "images.h"
#include "protocol.h"
#include "sprites.h"

constexpr int default_font_size = 18;
constexpr int padding_px = 6;
constexpr uint16_t default_cols = 80;
constexpr uint16_t default_rows = 24;
constexpr uint16_t max_grid = 4096; // cols or rows; far beyond any screen
constexpr int min_cols = 10;
constexpr int min_rows = 3;
constexpr int max_tabs = 64;
constexpr int max_tab_label = 24; // columns
constexpr int min_tab_label = 6; // columns: tabs shrink to this before the bar scrolls
constexpr int min_tab_room = 16; // columns the tabs keep before the visualizer gives way
constexpr size_t max_short_text = 256; // tab titles, status, preedit (bytes, with the NUL)

// The title bar's buttons, right to left from its end: close last.
enum title_button : int8_t {
    TITLE_NONE = -1,
    TITLE_MINIMIZE,
    TITLE_MAXIMIZE,
    TITLE_CLOSE,
    title_button_count,
};

struct theme {
    uint8_t palette[palette_size][3];
    uint8_t fg[3], bg[3], cursor[3];
};

struct tab {
    char title[max_short_text]; // UTF-8
    int start, end; // columns it occupies in the tab bar, for clicks
};

// An image Elixir sent (MSG_IMAGE), decoded and uploaded: the backend's
// texture, by Elixir's uid.
struct image {
    uint64_t uid;
    uint32_t texture;
    uint32_t width, height;
};

// Images the renderer keeps at once. Elixir drops those no placement
// shows, so this is plenty; past it, new ones are refused.
constexpr size_t max_images = 256;

// Where an image shows (MSG_PLACEMENTS), as Elixir sent it: in cells, so
// a new font size moves and scales it on the next frame.
struct placement {
    uint64_t uid;
    int32_t row;
    uint16_t col, offset_x, offset_y;
    uint32_t src_x, src_y, src_w, src_h;
    uint16_t cells_w, cells_h;
    int32_t z;
};

// The text of a cluster id (protocol.h), as Elixir defined it.
struct cluster {
    uint8_t len;
    char text[max_cluster_bytes];
};

struct renderer {
    // The key that just pasted: its release stays here.
    SDL_Keycode paste_key;
    SDL_Window *window;
    void *backend;
    struct fonts fonts;
    struct atlas atlas;
    bool atlas_full; // a lookup failed: reset the atlas and look everything up again
    char font_family[256];
    int font_size; // in points: the pixel size is font_size * scale
    float scale; // the display's content scale (2.0 on a HiDPI screen)
    int padding_option; // pixels around the grid at scale 1, from the config
    int padding; // pixels around the grid: padding_option * scale
    uint8_t opacity; // the default background's, in percent
    bool transparent; // the window was created able to show what's behind it
    bool bold_is_bright;
    // The tab bar is drawn at the bottom. It's still row 0 of the cell
    // mirror; only where it's drawn (and where clicks land) changes.
    bool tab_bar_bottom;
    int pixel_w, pixel_h; // the drawable's size: where the grid and the buttons go
    bool ligatures; // join "->", "!=" and friends when the font has them
    uint8_t start; // OPTION_START_* from the setup: how the window first shows
    int cell_w, cell_h;
    // The cell size last told to Elixir in a RESIZE (0 before the first):
    // a new font can change it while cols and rows stay the same.
    int sent_cell_w, sent_cell_h;
    // The terminal grid is cols x rows. The cell mirror has one more row on
    // top, the tab bar, so grid row i is cells row i + 1; and one at the
    // end, cells row rows + 1, the title bar.
    uint16_t cols, rows;
    struct cell *cells; // cols * (rows + 2)
    uint32_t *glyphs; // what each cell shows (codepoint or cluster id), to look it up again
    struct cluster *clusters; // indexed by id - first_cluster
    uint32_t cluster_cap;
    int dirty_first, dirty_last; // cell rows changed since the last draw
    uint16_t cursor_row, cursor_col; // in grid rows
    bool cursor_visible;
    uint8_t cursor_style; // enum cursor_shape, | cursor_blinks
    bool blink_off; // in the dark half of a blink
    Uint64 blink_next; // SDL ticks of the next blink change; 0 = not blinking
    bool focused;
    struct theme theme;
    struct tab tabs[max_tabs];
    int tab_count, active_tab;
    // The bar's first column from the right end: the visualizer and the
    // status, drawn against the window's right edge. cols when none.
    int bar_right;
    enum tab_style tab_style;
    // Tab bar colors from the config (MSG_TAB_STYLE): bit i of
    // tab_colors_set says tab_colors[i] is one; the rest come from the theme.
    uint8_t tab_colors_set;
    uint8_t tab_colors[tab_color_count][3];
    char status[max_short_text]; // shown at the right of the tab bar
    uint8_t audio[max_audio_bands]; // the visualizer's bands (MSG_AUDIO)
    uint8_t audio_count; // 0: no bars
    bool status_warning; // draw it as a warning (a broken config)
    // guiltty's own title bar (book chapter 31): the window has no
    // decorations from the desktop. Shown except in fullscreen, or with
    // title_bar: :none.
    bool title_bar;
    bool title_large; // title_bar: :large, two text rows tall
    bool title_none; // title_bar: :none, no bar at all
    char title[max_short_text];
    enum title_button title_hover; // the button under the pointer
    enum title_button title_pressed; // the button a left press started on
    // Its pictures (chrome.c), as textures: the logo, and each button
    // unlit and lit. Made for chrome_key; a new one makes them again.
    bool chrome_made;
    struct chrome_key {
        int cell_w, cell_h, thickness;
        bool large;
        uint8_t fg[3], bg[3], red[3], bar[3];
    } chrome_key;
    uint32_t logo_texture;
    uint32_t button_textures[chrome_icon_count][2];
    char preedit[max_short_text]; // text being composed in an input method
    uint8_t halo_rgb[3];
    Uint64 halo_until; // SDL ticks (ms); 0 = no halo
    SDL_Cursor *link_cursor; // the hand over a link, made on first use
    int mouse_col, mouse_row; // the cell the pointer was last reported in
    uint8_t buttons_held; // bit n = mouse button n (0 left, 1 middle, 2 right)
    uint32_t port_event; // SDL user event type for port messages
    bool frame_owed; // a ROWS message arrived: report the frame that shows it
    bool demo;
    bool dirty;
    // --replay: messages come from a recording, and at its end the last
    // frame may be saved (--screenshot).
    bool replay;
    bool replay_done;
    const char *screenshot;
    uint8_t *capture; // set for the one draw that's saved
    struct image images[max_images];
    size_t image_count;
    struct placement *placements; // for the grid of cols x rows
    size_t placement_count;
};

// The title bar is the cell mirror's last row.
static int title_row(const struct renderer *r) {
    return r->rows + 1;
}

// Its height in pixels: one row of cells, two when large, none in
// fullscreen or with title_bar: :none.
static int title_h(const struct renderer *r) {
    return !r->title_bar ? 0 : r->title_large ? 2 * r->cell_h : r->cell_h;
}

// Where the title bar's pictures go, in pixels, for its mode and the
// cell size. Compact: the buttons are three columns wide and lit as a
// whole. Large: each sits on a circle about half the bar's height, with
// the same room above it and after the last one, like GNOME's.
struct title_layout {
    int h; // the bar's height
    int logo, logo_x; // the logo's side, and its left edge
    int slot; // a button's width; each is as tall as the bar
    int right; // room after the last button
    int icon, circle; // a button's icon's side, and its circle's (0: none)
};

static struct title_layout title_layout(const struct renderer *r) {
    int cw = r->cell_w, ch = r->cell_h;
    if (!r->title_large) {
        int logo = ch * 3 / 4;
        return (struct title_layout){
            .h = ch,
            .logo = logo,
            .logo_x = cw / 2,
            .slot = 3 * cw,
            .icon = (int)(0.9 * (cw < ch ? cw : ch)),
        };
    }
    int h = 2 * ch;
    int circle = h * 13 / 25 / 2 * 2; // even, so it centers on whole pixels
    int logo = h * 31 / 50;
    return (struct title_layout){
        .h = h,
        .logo = logo,
        .logo_x = (h - logo) / 2,
        .slot = circle + h / 4,
        .right = (h - circle) / 2 - h / 8,
        .icon = SDL_max(circle / 2, 7),
        .circle = circle,
    };
}

// Reader thread: blocks on stdin and hands each message to the main thread
// as an SDL user event. data1 is the message (nullptr on EOF or error), code
// its length. SDL_PushEvent is safe to call from any thread.
static int port_reader(void *data) {
    uint32_t type = *(uint32_t *)data;
    for (;;) {
        uint8_t *msg = nullptr;
        uint32_t len = 0;
        enum read_result res = proto_read(STDIN_FILENO, &msg, &len);
        if (res == READ_ERROR)
            fprintf(stderr, "renderer: bad message on stdin\n");
        SDL_Event ev = {.user = {.type = type, .code = (Sint32)len, .data1 = msg}};
        if (!SDL_PushEvent(&ev))
            free(msg);
        if (res != READ_OK)
            return 0;
    }
}

// --- Sending ---

[[nodiscard]] static bool send_hello(void) {
    const char *name = renderer_backend.name;
    size_t name_len = strlen(name);
    uint8_t msg[4 + UINT8_MAX];
    if (name_len > UINT8_MAX)
        return false;
    msg[0] = MSG_HELLO;
    put_u16(msg + 1, protocol_version);
    msg[3] = (uint8_t)name_len;
    memcpy(msg + 4, name, name_len);
    return proto_write(STDOUT_FILENO, msg, (uint32_t)(4 + name_len));
}

static void send_text(const char *text) {
    size_t n = strlen(text);
    if (n == 0 || n > 64)
        return;
    uint8_t msg[1 + 64];
    msg[0] = MSG_TEXT;
    memcpy(msg + 1, text, n);
    (void)proto_write(STDOUT_FILENO, msg, (uint32_t)(1 + n));
}

static void send_key(const SDL_KeyboardEvent *ev, enum key_kind kind) {
    // What the key types with Shift (or without), in this layout: programs
    // need it for Alt+Shift+1, which reaches them as ESC !. SDL_GetKeyFromScancode(3).
    SDL_Keycode shifted = SDL_GetKeyFromScancode(ev->scancode, ev->mod & SDL_KMOD_SHIFT, false);
    uint8_t msg[key_message_size];
    msg[0] = MSG_KEY;
    put_u32(msg + 1, ev->key);
    put_u16(msg + 5, ev->mod);
    put_u32(msg + 7, shifted);
    msg[11] = kind;
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

static void send_focus(bool focused) {
    uint8_t msg[2] = {MSG_FOCUS, focused};
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

// Pasted text can be large: cap it at what a message may carry.
static void send_paste(const char *text) {
    size_t n = strlen(text);
    if (n == 0)
        return;
    if (n > max_message_size - 1)
        n = max_message_size - 1;
    uint8_t *msg = malloc(n + 1);
    if (msg == nullptr)
        return;
    msg[0] = MSG_PASTE;
    memcpy(msg + 1, text, n);
    (void)proto_write(STDOUT_FILENO, msg, (uint32_t)(n + 1));
    free(msg);
}

static void send_mouse(enum mouse_kind kind, uint8_t button, int col, int row, uint8_t clicks) {
    uint8_t msg[mouse_message_size] = {MSG_MOUSE, kind, button};
    put_u16(msg + 3, (uint16_t)col);
    put_u16(msg + 5, (uint16_t)row);
    put_u16(msg + 7, SDL_GetModState());
    msg[9] = clicks;
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

static void send_resize(uint16_t cols, uint16_t rows, int cell_w, int cell_h) {
    uint8_t msg[resize_message_size];
    msg[0] = MSG_RESIZE;
    put_u16(msg + 1, cols);
    put_u16(msg + 3, rows);
    put_u16(msg + 5, (uint16_t)SDL_clamp(cell_w, 0, UINT16_MAX));
    put_u16(msg + 7, (uint16_t)SDL_clamp(cell_h, 0, UINT16_MAX));
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

static void send_frame(uint32_t micros) {
    uint8_t msg[5] = {MSG_FRAME};
    put_u32(msg + 1, micros);
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

static void send_tab_click(int index) {
    uint8_t msg[2] = {MSG_TAB_CLICK, (uint8_t)index};
    (void)proto_write(STDOUT_FILENO, msg, sizeof msg);
}

// --- Glyphs ---

// The UTF-8 text a glyph stands for.
static size_t glyph_text(const struct renderer *r, uint32_t glyph, char out[max_cluster_bytes]) {
    if (glyph < first_cluster)
        return utf8_put(glyph <= 0x10FFFF ? glyph : 0xFFFD, out);
    uint32_t i = glyph - first_cluster;
    if (i < r->cluster_cap && r->clusters[i].len > 0) {
        memcpy(out, r->clusters[i].text, r->clusters[i].len);
        return r->clusters[i].len;
    }
    return utf8_put(0xFFFD, out); // never defined: shouldn't happen
}

[[nodiscard]] static bool define_cluster(struct renderer *r, uint32_t id, const uint8_t *text, uint8_t len) {
    if (id < first_cluster || id - first_cluster >= max_clusters || len == 0 || len > max_cluster_bytes)
        return false;
    uint32_t i = id - first_cluster;
    if (i >= r->cluster_cap) {
        uint32_t cap = r->cluster_cap == 0 ? 256 : r->cluster_cap;
        while (cap <= i)
            cap *= 2;
        struct cluster *grown = realloc(r->clusters, cap * sizeof *grown);
        if (grown == nullptr)
            return false;
        memset(grown + r->cluster_cap, 0, (cap - r->cluster_cap) * sizeof *grown);
        r->clusters = grown;
        r->cluster_cap = cap;
    }
    r->clusters[i].len = len;
    memcpy(r->clusters[i].text, text, len);
    return true;
}

// Point cell idx at its glyph's atlas slot. The right half of a wide
// character uses the slot after its left half's.
static void find_slot(struct renderer *r, size_t idx) {
    struct cell *c = &r->cells[idx];
    uint32_t glyph = r->glyphs[idx];
    c->slot = 0;
    c->attrs &= (uint16_t)~CELL_COLOR_GLYPH;
    if (c->attrs & ATTR_SPACER) {
        const struct cell *left = idx % r->cols > 0 ? &r->cells[idx - 1] : nullptr;
        if (left != nullptr && (left->attrs & ATTR_WIDE) && left->slot != 0) {
            c->slot = (uint16_t)(left->slot + 1);
            c->attrs |= left->attrs & CELL_COLOR_GLYPH;
        }
        return;
    }
    if (glyph == 0 || glyph == ' ' || (c->attrs & ATTR_HIDDEN) || r->fonts.count == 0)
        return;
    char text[max_cluster_bytes];
    size_t len = glyph_text(r, glyph, text);
    bool color;
    if (!atlas_lookup(&r->atlas, &r->fonts, text, len, (c->attrs & ATTR_WIDE) ? 2 : 1, &c->slot, &color)) {
        r->atlas_full = true;
        return;
    }
    if (color)
        c->attrs |= CELL_COLOR_GLYPH;
}

// Nerd Font icons (powerline prompts are full of them) live in the
// Private Use Area. wcwidth says they're one column, but most are drawn
// wider. Like Ghostty, an icon followed by a plain space gets both cells;
// otherwise it's shrunk into one (fonts.c).
static void widen_icons(struct renderer *r, size_t first) {
    for (size_t c = 0; c + 1 < r->cols; c++) {
        size_t i = first + c;
        struct cell *icon = &r->cells[i], *next = &r->cells[i + 1];
        constexpr uint16_t paired = ATTR_WIDE | ATTR_SPACER | ATTR_HIDDEN;
        if (!private_use(r->glyphs[i]) || sprite_has(r->glyphs[i]) || r->glyphs[i + 1] != ' ' ||
            (icon->attrs & paired) || (next->attrs & paired))
            continue;
        char text[max_cluster_bytes];
        size_t len = glyph_text(r, r->glyphs[i], text);
        uint16_t slot;
        bool color;
        if (!atlas_lookup(&r->atlas, &r->fonts, text, len, 2, &slot, &color)) {
            r->atlas_full = true;
            return;
        }
        // The space shows the icon's right half, in the icon's color.
        icon->slot = slot;
        next->slot = (uint16_t)(slot + 1);
        memcpy(next->fg, icon->fg, 3);
        uint16_t flag = color ? CELL_COLOR_GLYPH : 0;
        icon->attrs = (uint16_t)((icon->attrs & ~CELL_COLOR_GLYPH) | flag);
        next->attrs = (uint16_t)((next->attrs & ~CELL_COLOR_GLYPH) | flag);
        c++;
    }
}

// Programming ligatures. Runs of ASCII punctuation in one style ("->",
// "!=", "|>") are shaped together (fonts_ligatures). Where the font joined
// characters, the span is drawn once into the atlas, as many cells wide,
// and each cell shows its slice, the way a wide character's two cells do.
// Letters and digits are left alone: they're most of the text, and
// shaping every word on every row update would cost more than it shows.
static bool ligature_char(uint32_t glyph) {
    return glyph < 0x80 && ispunct((int)glyph);
}

static bool same_style(const struct cell *a, const struct cell *b) {
    return a->attrs == b->attrs && memcmp(a->fg, b->fg, 3) == 0 && memcmp(a->bg, b->bg, 3) == 0;
}

static void shape_run(struct renderer *r, size_t at, int n) {
    uint32_t cps[max_ligature_run];
    uint8_t spans[max_ligature_run];
    for (int i = 0; i < n; i++)
        cps[i] = r->glyphs[at + (size_t)i];
    fonts_ligatures(&r->fonts, cps, n, spans);
    for (int i = 0; i < n; i++) {
        int k = spans[i];
        // Its slots must fit in one row of the atlas (big zoom, few slots),
        // and it can't run past the run: fonts.c promises that, but it's
        // another file, so check rather than trust it.
        if (k < 2 || k > n - i || k > r->atlas.slots_per_row)
            continue;
        char text[max_ligature_run];
        for (int j = 0; j < k; j++)
            text[j] = (char)cps[i + j];
        uint16_t slot;
        bool color;
        if (!atlas_lookup(&r->atlas, &r->fonts, text, (size_t)k, k, &slot, &color)) {
            r->atlas_full = true;
            return;
        }
        for (int j = 0; j < k; j++)
            r->cells[at + (size_t)(i + j)].slot = (uint16_t)(slot + j);
        i += k - 1;
    }
}

static void find_ligatures(struct renderer *r, size_t first) {
    if (!r->ligatures || r->fonts.count == 0)
        return;
    for (size_t c = 0; c < r->cols;) {
        size_t start = c;
        while (c < r->cols && c - start < max_ligature_run && ligature_char(r->glyphs[first + c]) &&
               !(r->cells[first + c].attrs & ATTR_HIDDEN) &&
               same_style(&r->cells[first + c], &r->cells[first + start]))
            c++;
        if (c - start >= 2)
            shape_run(r, first + start, (int)(c - start));
        if (c == start)
            c++;
    }
}

// Every cell of one row to its atlas slot.
static void row_slots(struct renderer *r, size_t first) {
    for (size_t c = 0; c < r->cols; c++)
        find_slot(r, first + c);
    widen_icons(r, first);
    find_ligatures(r, first);
}

// The atlas filled up: start it over with just what's on screen now.
static void refill_atlas(struct renderer *r) {
    if (!r->atlas_full)
        return;
    atlas_reset(&r->atlas);
    r->atlas_full = false;
    for (size_t row = 0; row <= (size_t)title_row(r); row++)
        row_slots(r, row * r->cols);
    // Still full: more different glyphs on screen than slots. The rest
    // stay blank until the next refill.
    r->atlas_full = false;
    r->dirty_first = 0;
    r->dirty_last = title_row(r);
    r->dirty = true;
}

// --- Cells ---

// Turn a wire color into RGB. Bold makes the 8 basic colors bright, as
// xterm does by default.
static void resolve(const struct theme *t, uint32_t color, const uint8_t def[3], bool bold,
                    uint8_t out[3]) {
    switch ((enum color_kind)(color >> 24)) {
    case COLOR_INDEXED: {
        uint8_t i = (uint8_t)color;
        if (bold && i < 8)
            i += 8;
        memcpy(out, t->palette[i], 3);
        return;
    }
    case COLOR_RGB:
        out[0] = (uint8_t)(color >> 16);
        out[1] = (uint8_t)(color >> 8);
        out[2] = (uint8_t)color;
        return;
    case COLOR_DEFAULT:
        break;
    }
    memcpy(out, def, 3);
}

static void mix(const uint8_t a[3], const uint8_t b[3], int percent_b, uint8_t out[3]) {
    for (int i = 0; i < 3; i++)
        out[i] = (uint8_t)((a[i] * (100 - percent_b) + b[i] * percent_b) / 100);
}

// One wire cell (glyph, attrs, fg, bg) into cell idx of the mirror: the
// theme, inverse, dim, hidden and search marks are applied here so
// backends only see final colors.
static void decode_cell(struct renderer *r, const uint8_t *wire, size_t idx) {
    const struct theme *t = &r->theme;
    struct reader rd = {wire, wire_cell_size};
    uint32_t glyph = 0, fg = 0, bg = 0;
    uint16_t attrs = 0;
    // Can't fail: the caller checked there are wire_cell_size bytes. If
    // that ever changes, the cell comes out blank instead of garbage.
    (void)(rd_u32(&rd, &glyph) && rd_u16(&rd, &attrs) && rd_u32(&rd, &fg) && rd_u32(&rd, &bg));

    struct cell *out = &r->cells[idx];
    // The wire's top bits aren't the core's: keep only what's drawn. A link
    // shows as an underline.
    constexpr uint16_t drawn = 0x1FFF;
    *out = (struct cell){.attrs = (uint16_t)((attrs & drawn) | ((attrs & WIRE_LINK) ? ATTR_UNDERLINE : 0))};
    r->glyphs[idx] = glyph;
    resolve(t, fg, t->fg, (attrs & ATTR_BOLD) && r->bold_is_bright, out->fg);
    resolve(t, bg, t->bg, false, out->bg);

    if (attrs & ATTR_INVERSE) {
        uint8_t tmp[3];
        memcpy(tmp, out->fg, 3);
        memcpy(out->fg, out->bg, 3);
        memcpy(out->bg, tmp, 3);
    }
    if (attrs & ATTR_DIM)
        for (int i = 0; i < 3; i++)
            out->fg[i] = (uint8_t)((out->fg[i] + out->bg[i]) / 2);
    // Search matches: yellow, the current one brighter.
    if (attrs & ATTR_CURRENT_MATCH) {
        memcpy(out->bg, t->palette[11], 3);
        memcpy(out->fg, t->bg, 3);
    } else if (attrs & ATTR_MATCH) {
        mix(t->bg, t->palette[3], 55, out->bg);
        memcpy(out->fg, t->fg, 3);
    }
    if (attrs & ATTR_HIDDEN)
        out->attrs &= (uint16_t)~(ATTR_UNDERLINE | ATTR_STRIKE | ATTR_OVERLINE);
    constexpr uint16_t recolored = ATTR_INVERSE | ATTR_MATCH | ATTR_CURRENT_MATCH;
    if ((bg >> 24) == COLOR_DEFAULT && !(attrs & recolored))
        out->attrs |= CELL_DEFAULT_BG;
    find_slot(r, idx);
}

static struct cell blank_cell(const struct theme *t) {
    struct cell c = {.attrs = CELL_DEFAULT_BG};
    memcpy(c.fg, t->fg, 3);
    memcpy(c.bg, t->bg, 3);
    return c;
}

static size_t grid_index(const struct renderer *r, int row, int col) {
    return (size_t)(row + 1) * r->cols + (size_t)col;
}

static void mark_row(struct renderer *r, int cells_row) {
    r->dirty_first = cells_row < r->dirty_first ? cells_row : r->dirty_first;
    r->dirty_last = cells_row > r->dirty_last ? cells_row : r->dirty_last;
}

// --- The tab bar ---

// Puts UTF-8 text in the cells row that starts at index `first` (a bar:
// the tab bar's or the title bar's) from col, styled like `look`,
// stopping before `limit`. Returns the column after it. Widths come from
// wcwidth(3), like a program would measure them.
static int row_text(struct renderer *r, size_t first, int col, const char *text, struct cell look,
                    int limit) {
    struct cell *cells = r->cells + first;
    uint32_t *glyphs = r->glyphs + first;
    size_t len = strlen(text);
    for (size_t i = 0; i < len && col < limit;) {
        uint32_t cp = utf8_next((const uint8_t *)text, len, &i);
        int w = wcwidth((wchar_t)cp);
        if (w <= 0)
            continue; // combining marks and controls: skip in the tab bar
        if (col + w > limit)
            break;
        cells[col] = look;
        glyphs[col] = cp;
        if (w == 2) {
            cells[col].attrs |= ATTR_WIDE;
            cells[col + 1] = look;
            cells[col + 1].attrs |= ATTR_SPACER;
            glyphs[col + 1] = 0;
        }
        find_slot(r, first + (size_t)col);
        if (w == 2)
            find_slot(r, first + (size_t)col + 1);
        col += w;
    }
    return col;
}

// row_text in the tab bar, cells row 0.
static int bar_text(struct renderer *r, int col, const char *text, struct cell look, int limit) {
    return row_text(r, 0, col, text, look, limit);
}

static int text_columns(const char *text) {
    size_t len = strlen(text);
    int cols = 0;
    for (size_t i = 0; i < len;) {
        int w = wcwidth((wchar_t)utf8_next((const uint8_t *)text, len, &i));
        cols += w > 0 ? w : 0;
    }
    return cols;
}

// Like row_text, but if the text doesn't fit before `limit`, it ends in "…".
static int row_text_cut(struct renderer *r, size_t first, int col, const char *text, struct cell look,
                        int limit) {
    if (col + text_columns(text) <= limit)
        return row_text(r, first, col, text, look, limit);
    int end = row_text(r, first, col, text, look, limit - 1);
    return row_text(r, first, end, "…", look, limit);
}

static int bar_text_cut(struct renderer *r, int col, const char *text, struct cell look, int limit) {
    return row_text_cut(r, 0, col, text, look, limit);
}

// The tab bar's colors (enum tab_color). Each comes from the config if it
// gave one, or else from the theme, in a way that depends on the style:
// the minimal bar is the terminal's own background, and the styles that
// fill the active tab (powerline, rounded, separators) fill it with the
// accent, where flat only makes it a little lighter.
static void tab_colors(const struct renderer *r, uint8_t out[tab_color_count][3]) {
    const struct theme *t = &r->theme;
    bool filled = r->tab_style == TAB_POWERLINE || r->tab_style == TAB_ROUNDED ||
                  r->tab_style == TAB_SEPARATORS;
    if (r->tab_style == TAB_MINIMAL)
        memcpy(out[TAB_COLOR_BAR], t->bg, 3);
    else
        mix(t->bg, t->fg, 8, out[TAB_COLOR_BAR]);
    mix(t->bg, t->fg, 55, out[TAB_COLOR_TEXT]);
    memcpy(out[TAB_COLOR_ACCENT], t->palette[4], 3);
    for (int i = 0; i < tab_color_count; i++)
        if (i != TAB_COLOR_ACTIVE && i != TAB_COLOR_ACTIVE_TEXT && (r->tab_colors_set >> i & 1))
            memcpy(out[i], r->tab_colors[i], 3);
    // The active tab's, from the bar and accent as they ended up.
    if (filled)
        memcpy(out[TAB_COLOR_ACTIVE], out[TAB_COLOR_ACCENT], 3);
    else if (r->tab_style == TAB_MINIMAL)
        memcpy(out[TAB_COLOR_ACTIVE], out[TAB_COLOR_BAR], 3);
    else
        mix(t->bg, t->fg, 16, out[TAB_COLOR_ACTIVE]);
    memcpy(out[TAB_COLOR_ACTIVE_TEXT], filled ? t->bg : t->fg, 3);
    for (int i = TAB_COLOR_ACTIVE; i <= TAB_COLOR_ACTIVE_TEXT; i++)
        if (r->tab_colors_set >> i & 1)
            memcpy(out[i], r->tab_colors[i], 3);
}

static struct cell bar_cell(const uint8_t bg[3], const uint8_t fg[3], uint16_t attrs) {
    struct cell c = {.attrs = attrs};
    memcpy(c.bg, bg, 3);
    memcpy(c.fg, fg, 3);
    return c;
}

// One tab, in the bar's style, from col, its title cut to `label`
// columns. `last`: no tab is drawn after it (a powerline arrow then points
// into the bar). Returns the column after it.
static int draw_tab(struct renderer *r, int i, int col, int limit, int label, bool last,
                    const uint8_t colors[tab_color_count][3]) {
    bool active = i == r->active_tab;
    struct cell bar = bar_cell(colors[TAB_COLOR_BAR], colors[TAB_COLOR_TEXT], 0);
    // A filled style's tab: its block's color, and its title on it.
    uint8_t block[3];
    if (active)
        memcpy(block, colors[TAB_COLOR_ACTIVE], 3);
    else
        mix(colors[TAB_COLOR_BAR], colors[TAB_COLOR_TEXT], 15, block);
    struct cell look =
        active ? bar_cell(colors[TAB_COLOR_ACTIVE], colors[TAB_COLOR_ACTIVE_TEXT], 0) : bar;
    int title_end;

    switch (r->tab_style) {
    case TAB_FLAT:
    case TAB_MINIMAL:
        // "  title  ", the active one with the accent line along its edge.
        if (active)
            look.attrs = CELL_ACCENT;
        col = bar_text(r, col, "  ", look, limit);
        title_end = col + label < limit ? col + label : limit;
        col = bar_text_cut(r, col, r->tabs[i].title, look, title_end);
        return bar_text(r, col, "  ", look, limit);
    case TAB_SEPARATORS:
        // " title " between thin bars, the active one filled.
        if (i > 0)
            col = bar_text(r, col, "│", bar, limit);
        col = bar_text(r, col, " ", look, limit);
        title_end = col + label < limit ? col + label : limit;
        col = bar_text_cut(r, col, r->tabs[i].title, look, title_end);
        return bar_text(r, col, " ", look, limit);
    case TAB_POWERLINE: {
        // " title " on its block, then an arrow from this block into the
        // next one (or into the bar, after the last).
        look = bar_cell(block, active ? colors[TAB_COLOR_ACTIVE_TEXT] : colors[TAB_COLOR_TEXT], 0);
        col = bar_text(r, col, " ", look, limit);
        title_end = col + label < limit - 2 ? col + label : limit - 2;
        col = bar_text_cut(r, col, r->tabs[i].title, look, title_end);
        col = bar_text(r, col, " ", look, limit);
        uint8_t next[3];
        if (last)
            memcpy(next, colors[TAB_COLOR_BAR], 3);
        else if (i + 1 == r->active_tab)
            memcpy(next, colors[TAB_COLOR_ACTIVE], 3);
        else
            mix(colors[TAB_COLOR_BAR], colors[TAB_COLOR_TEXT], 15, next);
        return bar_text(r, col, "\uE0B0", bar_cell(next, block, 0), limit);
    }
    case TAB_ROUNDED:
        // A pill: round ends around " title ", and a gap after it.
        look = bar_cell(block, active ? colors[TAB_COLOR_ACTIVE_TEXT] : colors[TAB_COLOR_TEXT], 0);
        col = bar_text(r, col, "\uE0B6", bar_cell(colors[TAB_COLOR_BAR], block, 0), limit);
        title_end = col + label < limit - 2 ? col + label : limit - 2;
        col = bar_text_cut(r, col, r->tabs[i].title, look, title_end);
        col = bar_text(r, col, "\uE0B4", bar_cell(colors[TAB_COLOR_BAR], block, 0), limit);
        return bar_text(r, col, " ", bar, limit);
    case tab_style_count:
        break;
    }
    unreachable();
}

// The columns draw_tab takes for tab i with titles cut to `label`: the
// title, and around it what the style adds. A title cut short ends in
// "…" within the same `label` columns.
static int tab_width(const struct renderer *r, int i, int label) {
    int title = text_columns(r->tabs[i].title);
    if (title > label)
        title = label;
    switch (r->tab_style) {
    case TAB_FLAT:
    case TAB_MINIMAL:
        return title + 4; // "  title  "
    case TAB_SEPARATORS:
        return title + 2 + (i > 0); // "│ title "
    case TAB_POWERLINE:
    case TAB_ROUNDED:
        return title + 3; // " title " and the arrow; or the two round ends and a gap
    case tab_style_count:
        break;
    }
    unreachable();
}

static int tabs_width(const struct renderer *r, int first, int last, int label) {
    int w = 0;
    for (int i = first; i <= last; i++)
        w += tab_width(r, i, label);
    return w;
}

// Which tabs fit in `room` columns, and how wide their titles can be.
// All of them at full width if they fit; else all of them with shorter
// titles, down to min_tab_label; else the bar scrolls: as many as fit
// around the active tab, with room kept for a count of the hidden ones
// at either end (" ‹3 ", " 5› ", tab_marker_w columns each).
constexpr int tab_marker_w = 5;

static void fit_tabs(const struct renderer *r, int room, int *first, int *last, int *label) {
    *first = 0;
    *last = r->tab_count - 1;
    for (*label = max_tab_label; *label > min_tab_label; (*label)--)
        if (tabs_width(r, 0, *last, *label) <= room)
            return;
    if (tabs_width(r, 0, *last, *label) <= room)
        return;

    int active = r->active_tab >= 0 && r->active_tab < r->tab_count ? r->active_tab : 0;
    int inner = room - 2 * tab_marker_w;
    *first = *last = active;
    int used = tab_width(r, active, *label);
    // Grow one tab at a time, alternating sides, so the active one stays
    // near the middle.
    for (bool grew = true; grew;) {
        grew = false;
        if (*last + 1 < r->tab_count && used + tab_width(r, *last + 1, *label) <= inner) {
            used += tab_width(r, ++*last, *label);
            grew = true;
        }
        if (*first > 0 && used + tab_width(r, *first - 1, *label) <= inner) {
            used += tab_width(r, --*first, *label);
            grew = true;
        }
    }
}

// A count of hidden tabs at an end of the bar, "‹3" or "5›", from col to
// limit. Clicking it goes to the hidden tab next to the ones shown, so
// it gets that tab's columns.
static void draw_marker(struct renderer *r, int tab, int hidden, bool left, int col, int limit,
                        struct cell look) {
    char text[16];
    snprintf(text, sizeof text, left ? "\u2039%d" : "%d\u203A", hidden);
    int w = text_columns(text);
    int start = left ? col + 1 : limit - w - 1;
    if (start < col)
        start = col;
    bar_text(r, start, text, look, limit);
    r->tabs[tab].start = col;
    r->tabs[tab].end = limit;
}

// The visualizer's bars (book chapter 30), one cell per band, from
// start, at the right end of the bar just before the status: each a
// block from "▁" to "█", its height the band's level, in the accent
// color. build_tab_bar keeps their room before it places the tabs.
static void draw_visualizer(struct renderer *r, int start,
                            const uint8_t colors[tab_color_count][3]) {
    struct cell look = bar_cell(colors[TAB_COLOR_BAR], colors[TAB_COLOR_ACCENT], 0);
    for (int i = 0; i < r->audio_count; i++) {
        // 9 heights: a space (silent), then the eighth blocks U+2581 to
        // U+2588, which guiltty draws itself as sprites (sprites.c), so
        // they fill the cell exactly in any font.
        int height = r->audio[i] * 9 / 256;
        r->cells[start + i] = look;
        r->glyphs[start + i] = height == 0 ? ' ' : 0x2580 + (uint32_t)height;
        find_slot(r, (size_t)(start + i));
    }
}

// Draw the tab bar into cells row 0: the tabs from the left, in the
// style the config picked (flat, by default: "  title  " side by side on
// a bar a little lighter than the background, the active tab lighter
// still with an accent line along its edge), and the status (search,
// scrollback) at the right end.
static void build_tab_bar(struct renderer *r) {
    uint8_t colors[tab_color_count][3];
    tab_colors(r, colors);
    struct cell bar = bar_cell(colors[TAB_COLOR_BAR], colors[TAB_COLOR_TEXT], 0);
    for (int c = 0; c < r->cols; c++) {
        r->cells[c] = bar;
        r->glyphs[c] = ' ';
    }

    int limit = r->cols;
    int status_w = text_columns(r->status);
    if (status_w > 0) {
        struct cell look = bar;
        if (r->status_warning) {
            // A warning (the config didn't load) in the theme's red.
            memcpy(look.bg, r->theme.palette[1], 3);
            memcpy(look.fg, r->theme.bg, 3);
            look.attrs = ATTR_BOLD;
        } else {
            mix(r->theme.bg, r->theme.fg, 30, look.bg);
            memcpy(look.fg, r->theme.fg, 3);
        }
        // At most two thirds of the bar: the tabs stay visible.
        int room = r->cols * 2 / 3 - 2;
        if (status_w > room)
            status_w = room > 1 ? room : 1;
        int start = r->cols - status_w - 2;
        if (start < 0)
            start = 0;
        int end = bar_text(r, start, " ", look, r->cols);
        end = bar_text_cut(r, end, r->status, look, end + status_w);
        bar_text(r, end, " ", look, r->cols);
        limit = start - 1;
    }

    // The visualizer's bars, with a space on either side (none after them
    // when they're last, so they reach the window's edge), come first, so
    // tabs can't crowd them out; unless the tabs would be left with less
    // than min_tab_room columns.
    int bars = r->audio_count + (status_w > 0 ? 2 : 1);
    bool visualizer = r->audio_count > 0 && limit - bars >= min_tab_room;
    if (visualizer) {
        limit -= bars;
        draw_visualizer(r, limit + 1, colors);
    }
    // Everything after limit (the bars, the status) is drawn against the
    // window's right edge, past the padding and the leftover columns.
    r->bar_right = limit + 1;

    int col = r->tab_style == TAB_ROUNDED ? bar_text(r, 0, " ", bar, limit) : 0;
    int first, last, label;
    fit_tabs(r, limit - col, &first, &last, &label);
    // Hidden tabs can't be clicked, until a marker gives one its columns.
    for (int i = 0; i < r->tab_count; i++)
        r->tabs[i].start = r->tabs[i].end = -1;
    int end = limit;
    if (first > 0) {
        draw_marker(r, first - 1, first, true, col, col + tab_marker_w, bar);
        col += tab_marker_w;
    }
    if (last + 1 < r->tab_count) {
        end = limit - tab_marker_w;
        draw_marker(r, last + 1, r->tab_count - 1 - last, false, end, limit, bar);
    }
    for (int i = first; i <= last && col < end; i++) {
        r->tabs[i].start = col;
        col = draw_tab(r, i, col, end, label, i == last, colors);
        r->tabs[i].end = col;
    }
    find_ligatures(r, 0);
    mark_row(r, 0);
    r->dirty = true;
}

// The title bar (book chapter 31), cells row rows + 1: the window's
// title in the middle, in the tab bar's colors, dimmed without the focus.
// The logo and the buttons are pictures over it (update_chrome).
static void build_title_bar(struct renderer *r) {
    size_t first = (size_t)title_row(r) * r->cols;
    uint8_t colors[tab_color_count][3];
    tab_colors(r, colors);
    struct cell bar =
        bar_cell(colors[TAB_COLOR_BAR], r->focused ? r->theme.fg : colors[TAB_COLOR_TEXT], 0);
    for (int c = 0; c < r->cols; c++) {
        r->cells[first + (size_t)c] = bar;
        r->glyphs[first + (size_t)c] = ' ';
    }

    // The title centered in the window, unless that runs into the buttons:
    // then against them, and cut short with "…" if it still doesn't fit.
    // It never covers the logo. The row is drawn from the window's left
    // edge, so its columns count from there.
    struct title_layout l = title_layout(r);
    int width = r->pixel_w > 0 ? r->pixel_w : r->cols * r->cell_w;
    int buttons = (width - l.right - title_button_count * l.slot) / r->cell_w;
    int after_logo = (l.logo_x + l.logo + r->cell_w - 1) / r->cell_w + 1;
    int room = SDL_min(buttons - 1, (int)r->cols);
    if (room > after_logo) {
        int w = text_columns(r->title);
        int start = (width / r->cell_w - w) / 2;
        if (start + w > room)
            start = room - w;
        if (start < after_logo)
            start = after_logo;
        row_text_cut(r, first, start, r->title, bar, room);
    }
    for (int c = 0; c < r->cols; c++)
        find_slot(r, first + (size_t)c);
    mark_row(r, title_row(r));
    r->dirty = true;
}

// A picture from chrome.c as a texture (0 if it couldn't be made).
static uint32_t upload_chrome(struct renderer *r, bool made, struct pixels *px) {
    if (!made)
        return 0;
    uint32_t texture = renderer_backend.image_create(r->backend, px->width, px->height, px->rgba);
    free(px->rgba);
    return texture;
}

static void free_chrome(struct renderer *r) {
    if (r->logo_texture != 0)
        renderer_backend.image_destroy(r->backend, r->logo_texture);
    r->logo_texture = 0;
    for (int i = 0; i < chrome_icon_count; i++)
        for (int lit = 0; lit < 2; lit++) {
            if (r->button_textures[i][lit] != 0)
                renderer_backend.image_destroy(r->backend, r->button_textures[i][lit]);
            r->button_textures[i][lit] = 0;
        }
}

// The title bar's pictures, for the cell size, its mode and the colors
// now. They're made again only when one of those changes (a new font,
// theme or mode), not on every hover: both looks of each button are made
// at once. Whatever can't be made (out of memory, out of textures) just
// isn't drawn.
static void update_chrome(struct renderer *r) {
    uint8_t colors[tab_color_count][3];
    tab_colors(r, colors);
    struct chrome_key key;
    memset(&key, 0, sizeof key); // memcmp below compares the padding too
    key.cell_w = r->cell_w;
    key.cell_h = r->cell_h;
    key.thickness = r->atlas.line_thickness;
    key.large = r->title_large;
    memcpy(key.fg, r->theme.fg, 3);
    memcpy(key.bg, r->theme.bg, 3);
    memcpy(key.red, r->theme.palette[1], 3);
    memcpy(key.bar, colors[TAB_COLOR_BAR], 3);
    if (r->chrome_made && memcmp(&key, &r->chrome_key, sizeof key) == 0)
        return;
    free_chrome(r);
    r->chrome_key = key;
    r->chrome_made = true;

    struct title_layout l = title_layout(r);
    struct pixels px;
    r->logo_texture = upload_chrome(r, chrome_logo(l.logo, &px), &px);
    // The font's line thickness, a little more on a large bar on a HiDPI
    // screen, so the icons grow with it.
    int thickness = l.circle > 0 ? SDL_max(key.thickness, (l.h + 16) / 32) : key.thickness;
    for (int i = 0; i < chrome_icon_count; i++)
        for (int lit = 0; lit < 2; lit++) {
            struct chrome_look look = {.icon = l.icon, .thickness = thickness, .circle = l.circle};
            memcpy(look.fg, key.fg, 3);
            memcpy(look.bg, key.fg, 3);
            if (lit && i == CHROME_CLOSE) {
                // Close, lit: the theme's red, the icon in the background color.
                memcpy(look.bg, key.red, 3);
                memcpy(look.fg, key.bg, 3);
                look.bg_alpha = 255;
            } else if (l.circle > 0) {
                // Large: a faint circle, a little stronger under the pointer.
                look.bg_alpha = lit ? 46 : 26;
            } else if (lit) {
                // Compact: the whole button a little lighter than the bar.
                mix(key.bar, key.fg, 15, look.bg);
                look.bg_alpha = 255;
            }
            r->button_textures[i][lit] =
                upload_chrome(r, chrome_button((enum chrome_icon)i, &look, l.slot, l.h, &px), &px);
        }
}

// Keep a title's text, minus control characters.
static void clean_text(const uint8_t *src, size_t len, char *dst, size_t size) {
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < size; i++)
        if (src[i] >= 0x20 && src[i] != 0x7f)
            dst[n++] = (char)src[i];
    // Don't end in the middle of a UTF-8 character.
    while (n > 0 && ((uint8_t)dst[n - 1] & 0xC0) == 0x80 && n + 1 >= size)
        n--;
    dst[n] = '\0';
}

[[nodiscard]] static bool apply_tabs(struct renderer *r, struct reader *rd) {
    uint8_t active, count;
    if (!rd_u8(rd, &active) || !rd_u8(rd, &count))
        return false;
    int n = 0;
    for (int i = 0; i < count; i++) {
        uint8_t len;
        const uint8_t *title;
        if (!rd_u8(rd, &len) || !rd_bytes(rd, len, &title))
            return false;
        if (n < max_tabs)
            clean_text(title, len, r->tabs[n++].title, sizeof r->tabs[0].title);
    }
    r->tab_count = n;
    r->active_tab = active < n ? active : 0;
    build_tab_bar(r);
    return true;
}

// --- Grid size ---

// Replace the cell mirror with a blank one of the given size.
[[nodiscard]] static bool set_grid_size(struct renderer *r, uint16_t cols, uint16_t rows) {
    size_t n;
    if (ckd_mul(&n, (size_t)cols, (size_t)rows + 2))
        return false;
    struct cell *cells = malloc(n * sizeof *cells);
    uint32_t *glyphs = calloc(n, sizeof *glyphs);
    if (cells == nullptr || glyphs == nullptr) {
        free(cells);
        free(glyphs);
        return false;
    }
    struct cell blank = blank_cell(&r->theme);
    for (size_t i = 0; i < n; i++)
        cells[i] = blank;
    free(r->cells);
    free(r->glyphs);
    r->cells = cells;
    r->glyphs = glyphs;
    r->cols = cols;
    r->rows = rows;
    r->cursor_row = r->cursor_row < rows ? r->cursor_row : rows - 1;
    r->cursor_col = r->cursor_col < cols ? r->cursor_col : cols - 1;
    r->dirty_first = 0;
    r->dirty_last = rows + 1;
    // Placements are for a grid size: Elixir sends new ones with the
    // update for this size.
    r->placement_count = 0;
    build_tab_bar(r);
    build_title_bar(r);
    return true;
}

// Where grid row 0 starts, in pixels from the window's top. The title
// bar takes the window's top row. The tab bar sits on the window's edge
// (or right under the title bar) and the grid against the bar, with no
// padding on that side, so the tabs, the visualizer and the panes'
// borders all reach. The padding is on the grid's far side only. The
// window's height is rarely a whole number of cells (grid_for_pixels
// rounds down): the pixels left over go to that far side too, under the
// grid with the bar on top, above it with the bar at the bottom.
static int grid_y(const struct renderer *r) {
    if (!r->tab_bar_bottom)
        return title_h(r) + r->cell_h;
    // Never above the title bar, even when it's too small for one row.
    return SDL_max(r->pixel_h - (r->rows + 1) * r->cell_h, title_h(r));
}

// Where the tab bar starts: under the title bar, or right under the grid.
static int bar_y(const struct renderer *r) {
    return r->tab_bar_bottom ? grid_y(r) + r->rows * r->cell_h : title_h(r);
}

// How many cells fit in a drawable of w x h pixels, beside the bars:
// padding on both sides across, on the far side from the tab bar down,
// and the title bar on top.
static void grid_for_pixels(const struct renderer *r, int w, int h, uint16_t *cols, uint16_t *rows) {
    int c = (w - 2 * r->padding) / r->cell_w;
    int n = (h - r->padding - title_h(r)) / r->cell_h - 1;
    *cols = (uint16_t)SDL_clamp(c, 1, max_grid);
    *rows = (uint16_t)SDL_clamp(n, 1, max_grid);
}

// The window's drawable changed size (or the font did): work out the grid
// that fits and, if it's different, start over with a blank one and tell
// Elixir.
[[nodiscard]] static bool on_pixel_size(struct renderer *r, int w, int h);

// --- Messages from Elixir ---

[[nodiscard]] static bool read_theme(struct reader *rd, struct theme *t) {
    const uint8_t *colors;
    if (!rd_bytes(rd, theme_size, &colors))
        return false;
    memcpy(t->palette, colors, 3 * palette_size);
    memcpy(t->fg, colors + 3 * palette_size, 3);
    memcpy(t->bg, colors + 3 * (palette_size + 1), 3);
    memcpy(t->cursor, colors + 3 * (palette_size + 2), 3);
    return true;
}

// u16 size, then the family name: the rest of the message.
[[nodiscard]] static bool read_font(struct reader *rd, struct renderer *r) {
    uint16_t size;
    if (!rd_u16(rd, &size) || size < 6 || size > 96 || rd->left == 0 ||
        rd->left >= sizeof r->font_family)
        return false;
    r->font_size = size;
    memcpy(r->font_family, rd->p, rd->left);
    r->font_family[rd->left] = '\0';
    rd->p += rd->left;
    rd->left = 0;
    return true;
}

// u16 padding, u8 opacity percent, u8 flags.
[[nodiscard]] static bool read_options(struct reader *rd, struct renderer *r) {
    uint16_t padding;
    uint8_t opacity, flags;
    if (!rd_u16(rd, &padding) || !rd_u8(rd, &opacity) || !rd_u8(rd, &flags) || padding > 100 ||
        opacity < 10 || opacity > 100)
        return false;
    r->padding_option = padding;
    r->opacity = opacity;
    r->bold_is_bright = flags & OPTION_BOLD_IS_BRIGHT;
    r->tab_bar_bottom = flags & OPTION_TAB_BAR_BOTTOM;
    r->title_large = flags & OPTION_TITLE_BAR_LARGE;
    r->title_none = flags & OPTION_TITLE_BAR_NONE;
    r->ligatures = flags & OPTION_LIGATURES;
    r->start = flags & (OPTION_START_MAXIMIZED | OPTION_START_FULLSCREEN);
    return true;
}

// The first message from Elixir must be the setup: grid size, theme,
// options, font.
[[nodiscard]] static enum read_result read_setup(struct renderer *r) {
    uint8_t *msg;
    uint32_t len;
    enum read_result res = proto_read(STDIN_FILENO, &msg, &len);
    if (res != READ_OK)
        return res;
    struct reader rd = {msg, len};
    uint8_t tag;
    bool ok = len > setup_fixed_size && rd_u8(&rd, &tag) && tag == MSG_SETUP &&
              rd_u16(&rd, &r->cols) && rd_u16(&rd, &r->rows) && r->cols > 0 && r->rows > 0 &&
              r->cols <= max_grid && r->rows <= max_grid && read_theme(&rd, &r->theme) &&
              read_options(&rd, r) && read_font(&rd, r);
    free(msg);
    return ok ? READ_OK : READ_ERROR;
}

// Opens the font at the current size and scale, with a fresh atlas for
// it. On failure the old font and atlas stay.
[[nodiscard]] static bool load_font(struct renderer *r) {
    int px = (int)lroundf((float)r->font_size * r->scale);
    struct fonts fonts;
    struct atlas atlas;
    if (!fonts_open(&fonts, r->font_family, px))
        return false;
    if (!atlas_init(&atlas, &fonts)) {
        fonts_close(&fonts);
        return false;
    }
    if (r->fonts.count > 0) {
        atlas_free(&r->atlas);
        fonts_close(&r->fonts);
    }
    r->fonts = fonts;
    r->atlas = atlas;
    r->cell_w = fonts.cell_w;
    r->cell_h = fonts.cell_h;
    r->padding = (int)lroundf((float)r->padding_option * r->scale);
    return true;
}

// The window's own icon, for taskbars that ask the window rather than the
// .desktop file (Xfce's does). SDL3 reads only BMP, so `make icons` keeps a
// BMP copy of the logo next to this binary, in priv/. No icon, no problem.
static void set_window_icon(SDL_Window *window) {
    const char *dir = SDL_GetBasePath();
    char path[4096];
    if (dir == nullptr || snprintf(path, sizeof path, "%sguiltty.bmp", dir) >= (int)sizeof path)
        return;
    SDL_Surface *icon = SDL_LoadBMP(path);
    if (icon == nullptr)
        return;
    SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
}

// The smallest window that still fits min_cols x min_rows, in window
// coordinates (SDL sizes windows in those, not pixels).
static void set_minimum_size(struct renderer *r) {
    float density = SDL_GetWindowPixelDensity(r->window);
    if (density <= 0)
        density = 1;
    int w = min_cols * r->cell_w + 2 * r->padding,
        h = (min_rows + 1) * r->cell_h + r->padding + title_h(r);
    SDL_SetWindowMinimumSize(r->window, (int)((float)w / density), (int)((float)h / density));
}

// A new font (or zoom, or display scale): new atlas, new cell size, so a
// new grid for the same window.
[[nodiscard]] static bool change_font(struct renderer *r) {
    if (!load_font(r) || !renderer_backend.upload_atlas(r->backend, &r->atlas))
        return true; // keep the old font; not worth dying over
    atlas_mark_clean(&r->atlas);
    set_minimum_size(r);
    int w, h;
    if (!SDL_GetWindowSizeInPixels(r->window, &w, &h))
        return true; // no size to fit: keep the grid we have
    // Force a new grid even if cols and rows happen to stay the same.
    r->cols = 0;
    return on_pixel_size(r, w, h);
}

constexpr Uint64 blink_ms = 600;

// The cursor shows solid right after it moves or you type, then blinks
// (if its style says so, and only while the window has the focus).
static void restart_blink(struct renderer *r) {
    r->blink_off = false;
    bool blinks = (r->cursor_style & cursor_blinks) && r->focused;
    r->blink_next = blinks ? SDL_GetTicks() + blink_ms : 0;
    r->dirty = true;
}

// Where the input method should show its candidates: at the cursor, in
// window coordinates.
static void update_text_area(struct renderer *r) {
    if (r->window == nullptr || r->demo)
        return;
    float density = SDL_GetWindowPixelDensity(r->window);
    if (density <= 0)
        density = 1;
    SDL_Rect area = {
        .x = (int)((float)(r->padding + r->cursor_col * r->cell_w) / density),
        .y = (int)((float)(grid_y(r) + r->cursor_row * r->cell_h) / density),
        .w = (int)((float)r->cell_w / density),
        .h = (int)((float)r->cell_h / density),
    };
    SDL_SetTextInputArea(r->window, &area, 0);
}

[[nodiscard]] static bool apply_rows(struct renderer *r, struct reader *rd) {
    uint16_t cols, rows, crow, ccol, nclusters, count;
    uint8_t visible, style;
    if (!rd_u16(rd, &cols) || !rd_u16(rd, &rows) || !rd_u16(rd, &crow) || !rd_u16(rd, &ccol) ||
        !rd_u8(rd, &visible) || !rd_u8(rd, &style) || !rd_u16(rd, &nclusters))
        return false;
    // Elixir waits for a frame report before sending the next update.
    r->frame_owed = true;
    // Cluster definitions apply whatever the size: Elixir won't send them again.
    for (uint16_t i = 0; i < nclusters; i++) {
        uint32_t id;
        uint8_t len;
        const uint8_t *text;
        if (!rd_u32(rd, &id) || !rd_u8(rd, &len) || !rd_bytes(rd, len, &text) ||
            !define_cluster(r, id, text, len))
            return false;
    }
    if (!rd_u16(rd, &count))
        return false;
    // Sent for a grid size we no longer have: the window was resized since.
    // A full update at the new size follows, so dropping it is safe.
    if (cols != r->cols || rows != r->rows)
        return true;

    size_t row_bytes = (size_t)cols * wire_cell_size;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t row;
        const uint8_t *wire;
        if (!rd_u16(rd, &row) || row >= rows || !rd_bytes(rd, row_bytes, &wire))
            return false;
        size_t first = grid_index(r, row, 0);
        for (uint16_t c = 0; c < cols; c++)
            decode_cell(r, wire + (size_t)c * wire_cell_size, first + c);
        widen_icons(r, first);
        find_ligatures(r, first);
        mark_row(r, row + 1);
    }
    bool moved = r->cursor_row != crow || r->cursor_col != ccol || r->cursor_style != style;
    r->cursor_style = style;
    r->cursor_row = crow < rows ? crow : rows - 1;
    r->cursor_col = ccol < cols ? ccol : cols - 1;
    r->cursor_visible = visible != 0;
    if (moved) {
        update_text_area(r);
        restart_blink(r);
    }
    r->dirty = true;
    return true;
}

// Text to put on the clipboard: SDL wants a C string.
static void set_clipboard(struct reader *rd) {
    uint8_t target;
    if (!rd_u8(rd, &target))
        return;
    char *text = malloc(rd->left + 1);
    if (text == nullptr)
        return;
    memcpy(text, rd->p, rd->left);
    text[rd->left] = '\0';
    if (target == 1)
        SDL_SetPrimarySelectionText(text);
    else
        SDL_SetClipboardText(text);
    free(text);
}

// --- Images ---

static const struct image *find_image(const struct renderer *r, uint64_t uid) {
    for (size_t i = 0; i < r->image_count; i++)
        if (r->images[i].uid == uid)
            return &r->images[i];
    return nullptr;
}

static void drop_image(struct renderer *r, uint64_t uid) {
    for (size_t i = 0; i < r->image_count; i++)
        if (r->images[i].uid == uid) {
            renderer_backend.image_destroy(r->backend, r->images[i].texture);
            r->images[i] = r->images[--r->image_count];
            r->dirty = true;
            return;
        }
}

// An image that can't be decoded or kept is skipped: the program's
// picture is missing, and everything else goes on.
static void read_image(struct renderer *r, struct reader *rd) {
    uint64_t uid;
    uint8_t format;
    uint32_t w, h;
    if (!rd_u64(rd, &uid) || !rd_u8(rd, &format) || !rd_u32(rd, &w) || !rd_u32(rd, &h) ||
        format > IMAGE_PNG)
        return;
    drop_image(r, uid);
    struct pixels px;
    if (!image_decode((enum image_format)format, w, h, rd->p, rd->left, &px)) {
        fprintf(stderr, "renderer: an image (format %u, %ux%u) couldn't be decoded\n", format, w, h);
        return;
    }
    uint32_t texture = r->image_count < max_images
                           ? renderer_backend.image_create(r->backend, px.width, px.height, px.rgba)
                           : 0;
    free(px.rgba);
    if (texture == 0) {
        fprintf(stderr, "renderer: no room for another image\n");
        return;
    }
    r->images[r->image_count++] = (struct image){uid, texture, px.width, px.height};
    r->dirty = true;
}

static void read_placements(struct renderer *r, struct reader *rd) {
    uint16_t cols, rows, count;
    if (!rd_u16(rd, &cols) || !rd_u16(rd, &rows) || !rd_u16(rd, &count) || count > max_placements)
        return;
    // For another grid size (sent before a resize reached Elixir): the
    // update for this size brings its own.
    if (cols != r->cols || rows != r->rows)
        return;
    struct placement *list = count > 0 ? calloc(count, sizeof *list) : nullptr;
    if (count > 0 && list == nullptr)
        return;
    for (uint16_t i = 0; i < count; i++) {
        struct placement *p = &list[i];
        uint32_t row, z;
        if (!rd_u64(rd, &p->uid) || !rd_u32(rd, &row) || !rd_u16(rd, &p->col) || !rd_u16(rd, &p->offset_x) ||
            !rd_u16(rd, &p->offset_y) || !rd_u32(rd, &p->src_x) || !rd_u32(rd, &p->src_y) ||
            !rd_u32(rd, &p->src_w) || !rd_u32(rd, &p->src_h) || !rd_u16(rd, &p->cells_w) ||
            !rd_u16(rd, &p->cells_h) || !rd_u32(rd, &z)) {
            free(list);
            return;
        }
        p->row = (int32_t)row;
        p->z = (int32_t)z;
    }
    free(r->placements);
    r->placements = list;
    r->placement_count = count;
    r->dirty = true;
}

// Where a placement goes this frame, in window pixels, with the current
// cell size. False if there's nothing to draw (no such image, an empty
// part of it). Images keep their own pixel size unless the program asked
// for a number of cells; asked for only one of the two, the other keeps
// the picture's shape.
[[nodiscard]] static bool place_image(const struct renderer *r, const struct placement *p, struct image_draw *out) {
    const struct image *img = find_image(r, p->uid);
    if (img == nullptr || p->src_x >= img->width || p->src_y >= img->height)
        return false;
    double sw = p->src_w == 0 || p->src_w > img->width - p->src_x ? img->width - p->src_x : p->src_w;
    double sh = p->src_h == 0 || p->src_h > img->height - p->src_y ? img->height - p->src_y : p->src_h;
    double cw = r->cell_w, ch = r->cell_h;
    double w = sw, h = sh;
    if (p->cells_w > 0 && p->cells_h > 0) {
        w = p->cells_w * cw;
        h = p->cells_h * ch;
    } else if (p->cells_w > 0) {
        w = p->cells_w * cw;
        h = w * sh / sw;
    } else if (p->cells_h > 0) {
        h = p->cells_h * ch;
        w = h * sw / sh;
    }
    double top = grid_y(r);
    *out = (struct image_draw){
        .image = img->texture,
        .x = (float)(r->padding + p->col * cw + p->offset_x),
        .y = (float)(top + p->row * ch + p->offset_y),
        .w = (float)w,
        .h = (float)h,
        .u0 = (float)(p->src_x / (double)img->width),
        .v0 = (float)(p->src_y / (double)img->height),
        .u1 = (float)((p->src_x + sw) / img->width),
        .v1 = (float)((p->src_y + sh) / img->height),
    };
    return true;
}

[[nodiscard]] static bool apply_message(struct renderer *r, const uint8_t *msg, uint32_t len) {
    struct reader rd = {msg, len};
    uint8_t tag;
    if (!rd_u8(&rd, &tag))
        return false;
    switch ((enum msg_tag)tag) {
    case MSG_ROWS:
        return apply_rows(r, &rd);
    case MSG_TITLE: {
        // SDL wants a C string; titles are short (Elixir caps them).
        char title[1024];
        size_t n = rd.left < sizeof title - 1 ? rd.left : sizeof title - 1;
        memcpy(title, rd.p, n);
        title[n] = '\0';
        // The desktop's copy, for the taskbar and the window switcher, and
        // ours, for the title bar.
        SDL_SetWindowTitle(r->window, title);
        clean_text(rd.p, n, r->title, sizeof r->title);
        build_title_bar(r);
        return true;
    }
    case MSG_THEME:
        // Elixir sends every row again after this, decoded with the new theme.
        if (!read_theme(&rd, &r->theme))
            return false;
        build_tab_bar(r);
        build_title_bar(r);
        return true;
    case MSG_STATUS: {
        uint8_t style;
        if (!rd_u8(&rd, &style))
            return false;
        r->status_warning = style == 1;
        clean_text(rd.p, rd.left, r->status, sizeof r->status);
        build_tab_bar(r);
        return true;
    }
    case MSG_CLIPBOARD:
        set_clipboard(&rd);
        return true;
    case MSG_OPTIONS: {
        int padding = r->padding_option;
        bool large = r->title_large, none = r->title_none;
        if (!read_options(&rd, r))
            return false;
        update_text_area(r); // the tab bar may have moved
        if (r->opacity < 100 && !r->transparent)
            fprintf(stderr, "renderer: opacity applies to windows opened from now on\n");
        // Elixir sends every row again (bold may have changed colors). New
        // padding, or a title bar of another height, means a new grid for
        // the same window.
        if (padding != r->padding_option || large != r->title_large || none != r->title_none) {
            r->padding = (int)lroundf((float)r->padding_option * r->scale);
            bool fullscreen = SDL_GetWindowFlags(r->window) & SDL_WINDOW_FULLSCREEN;
            r->title_bar = !r->title_none && !fullscreen;
            r->title_hover = r->title_pressed = TITLE_NONE;
            set_minimum_size(r);
            int w, h;
            if (!SDL_GetWindowSizeInPixels(r->window, &w, &h))
                return true; // no size to fit: keep the grid we have
            r->cols = 0;
            return on_pixel_size(r, w, h);
        }
        r->dirty = true;
        return true;
    }
    case MSG_OPEN_URL: {
        char *url = malloc(rd.left + 1);
        if (url == nullptr)
            return true;
        memcpy(url, rd.p, rd.left);
        url[rd.left] = '\0';
        if (!SDL_OpenURL(url))
            fprintf(stderr, "renderer: can't open %s: %s\n", url, SDL_GetError());
        free(url);
        return true;
    }
    case MSG_PASTE_PRIMARY: {
        char *text = SDL_GetPrimarySelectionText();
        if (text != nullptr)
            send_paste(text);
        SDL_free(text);
        return true;
    }
    case MSG_FONT:
        return read_font(&rd, r) && change_font(r);
    case MSG_TABS:
        return apply_tabs(r, &rd);
    case MSG_AUDIO: {
        uint8_t count;
        const uint8_t *levels;
        if (!rd_u8(&rd, &count) || count > max_audio_bands || !rd_bytes(&rd, count, &levels))
            return false;
        memcpy(r->audio, levels, count);
        r->audio_count = count;
        build_tab_bar(r);
        return true;
    }
    case MSG_TAB_STYLE: {
        uint8_t style, set;
        const uint8_t *colors;
        if (!rd_u8(&rd, &style) || !rd_u8(&rd, &set) || style >= tab_style_count ||
            set >> tab_color_count != 0 || !rd_bytes(&rd, 3 * (size_t)tab_color_count, &colors))
            return false;
        r->tab_style = (enum tab_style)style;
        r->tab_colors_set = set;
        memcpy(r->tab_colors, colors, sizeof r->tab_colors);
        build_tab_bar(r);
        build_title_bar(r);
        return true;
    }
    case MSG_HALO: {
        uint16_t ms;
        if (!rd_u8(&rd, &r->halo_rgb[0]) || !rd_u8(&rd, &r->halo_rgb[1]) ||
            !rd_u8(&rd, &r->halo_rgb[2]) || !rd_u16(&rd, &ms))
            return false;
        r->halo_until = SDL_GetTicks() + ms;
        r->dirty = true;
        return true;
    }
    case MSG_IMAGE:
        read_image(r, &rd);
        return true;
    case MSG_IMAGE_DROP: {
        uint64_t uid;
        if (rd_u64(&rd, &uid))
            drop_image(r, uid);
        return true;
    }
    case MSG_PLACEMENTS:
        read_placements(r, &rd);
        return true;
    case MSG_RAISE:
        SDL_RaiseWindow(r->window);
        return true;
    case MSG_FULLSCREEN: {
        // With no display mode set (SDL_SetWindowFullscreenMode), this is
        // "borderless desktop" fullscreen: the screen keeps its own
        // resolution, and the window is resized to cover it, which comes
        // back as an ordinary resize. X11 and Wayland both have it.
        bool on = (SDL_GetWindowFlags(r->window) & SDL_WINDOW_FULLSCREEN) == 0;
        if (!SDL_SetWindowFullscreen(r->window, on))
            SDL_Log("renderer: can't change fullscreen: %s", SDL_GetError());
        return true;
    }
    case MSG_ATTENTION:
        // Wayland: an xdg-activation request (GNOME shows "is ready");
        // X11: the urgency hint. Either way it stops once the window is
        // focused. Failing is fine: not every desktop can.
        if (!SDL_FlashWindow(r->window, SDL_FLASH_UNTIL_FOCUSED))
            SDL_Log("renderer: can't ask for attention: %s", SDL_GetError());
        return true;
    case MSG_POINTER: {
        uint8_t shape;
        if (!rd_u8(&rd, &shape) || shape >= pointer_shape_count)
            return false;
        if (shape == POINTER_LINK && r->link_cursor == nullptr)
            r->link_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
        // No hand cursor in this theme: keep the default rather than fail.
        SDL_Cursor *cursor = shape == POINTER_LINK && r->link_cursor != nullptr
                                 ? r->link_cursor
                                 : SDL_GetDefaultCursor();
        SDL_SetCursor(cursor);
        return true;
    }
    case MSG_HELLO:
    case MSG_SETUP:
    case MSG_TEXT:
    case MSG_KEY:
    case MSG_RESIZE:
    case MSG_PASTE:
    case MSG_MOUSE:
    case MSG_FRAME:
    case MSG_TAB_CLICK:
    case MSG_FOCUS:
        break;
    }
    fprintf(stderr, "renderer: unexpected message tag %u\n", tag);
    return false;
}

// --- Demo mode ---

// xterm's default palette, for --demo only; in port mode the theme comes
// from Elixir.
static void demo_theme(struct theme *t) {
    static const uint8_t ansi[16][3] = {
        {0, 0, 0},       {205, 0, 0},     {0, 205, 0},     {205, 205, 0},
        {0, 0, 238},     {205, 0, 205},   {0, 205, 205},   {229, 229, 229},
        {127, 127, 127}, {255, 0, 0},     {0, 255, 0},     {255, 255, 0},
        {92, 92, 255},   {255, 0, 255},   {0, 255, 255},   {255, 255, 255},
    };
    static const uint8_t levels[6] = {0, 95, 135, 175, 215, 255};
    memcpy(t->palette, ansi, sizeof ansi);
    for (int i = 0; i < 216; i++) {
        t->palette[16 + i][0] = levels[i / 36];
        t->palette[16 + i][1] = levels[(i / 6) % 6];
        t->palette[16 + i][2] = levels[i % 6];
    }
    for (int i = 0; i < 24; i++)
        memset(t->palette[232 + i], 8 + 10 * i, 3);
    memcpy(t->fg, (uint8_t[]){197, 200, 198}, 3);
    memcpy(t->bg, (uint8_t[]){29, 31, 33}, 3);
    memcpy(t->cursor, t->fg, 3);
}

static void demo_cell(struct renderer *r, uint16_t row, uint16_t col, uint32_t glyph, uint32_t fg,
                      uint32_t bg, uint16_t attrs) {
    uint8_t wire[wire_cell_size];
    put_u32(wire, glyph);
    put_u16(wire + 4, attrs);
    put_u32(wire + 6, fg);
    put_u32(wire + 10, bg);
    decode_cell(r, wire, grid_index(r, row, col));
}

// UTF-8, one codepoint per cell (two when wcwidth says it's wide).
static void demo_text(struct renderer *r, uint16_t row, uint16_t col, const char *text, uint32_t fg,
                      uint32_t bg, uint16_t attrs) {
    size_t len = strlen(text);
    for (size_t i = 0; i < len && row < r->rows;) {
        uint32_t cp = utf8_next((const uint8_t *)text, len, &i);
        int w = wcwidth((wchar_t)cp) == 2 ? 2 : 1;
        if (col + w > r->cols)
            return;
        demo_cell(r, row, col, cp, fg, bg, w == 2 ? attrs | ATTR_WIDE : attrs);
        if (w == 2)
            demo_cell(r, row, col + 1, 0, fg, bg, attrs | ATTR_SPACER);
        col = (uint16_t)(col + w);
    }
}

static void fill_demo(struct renderer *r) {
    constexpr uint32_t def = 0;
    constexpr uint32_t idx = (uint32_t)COLOR_INDEXED << 24;
    constexpr uint32_t rgb = (uint32_t)COLOR_RGB << 24;
    r->tab_count = 2;
    r->active_tab = 0;
    snprintf(r->tabs[0].title, sizeof r->tabs[0].title, "🔒 demo");
    snprintf(r->tabs[1].title, sizeof r->tabs[1].title, "日本語 tab");
    build_tab_bar(r);
    demo_text(r, 0, 0, "guiltty renderer --demo", def, def, ATTR_BOLD);
    demo_text(r, 2, 0, "The quick brown fox jumps over the lazy dog.", def, def, 0);
    demo_text(r, 3, 0, "bold", def, def, ATTR_BOLD);
    demo_text(r, 3, 5, "dim", def, def, ATTR_DIM);
    demo_text(r, 3, 9, "underline", def, def, ATTR_UNDERLINE);
    demo_text(r, 3, 19, "inverse", def, def, ATTR_INVERSE);
    demo_text(r, 3, 27, "strike", def, def, ATTR_STRIKE);
    for (uint16_t i = 0; i < 16; i++) {
        demo_text(r, 5, (uint16_t)(i * 3), "  ", def, idx | i, 0);
        demo_text(r, 6, (uint16_t)(i * 3), "ab", idx | i, def, 0);
    }
    for (uint16_t i = 0; i < 72; i++) {
        uint32_t level = (uint32_t)(i * 255 / 71);
        demo_text(r, 8, i, " ", def, rgb | level << 16 | (255 - level) << 8 | 128, 0);
    }
    for (uint16_t i = 0; i < 24; i++)
        demo_text(r, 9, (uint16_t)(i * 3), "   ", def, idx | (232u + i), 0);
    demo_text(r, 11, 0, "héllo wörld · 日本語のテキスト · 😀 ⚡ ❤ ★ │ ┌─┐ ▒", def, def, 0);
    // Clusters, defined the way Elixir would: e + combining acute, a flag,
    // a thumbs up with a skin tone.
    static const char *clusters[] = {"e\xcc\x81", "\xf0\x9f\x87\xaf\xf0\x9f\x87\xb5",
                                     "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd"};
    for (uint32_t i = 0; i < 3; i++)
        (void)define_cluster(r, first_cluster + i, (const uint8_t *)clusters[i], (uint8_t)strlen(clusters[i]));
    demo_text(r, 12, 0, "clusters:", def, def, 0);
    demo_cell(r, 12, 10, first_cluster, def, def, 0);
    demo_cell(r, 12, 12, first_cluster + 1, def, def, ATTR_WIDE);
    demo_cell(r, 12, 13, 0, def, def, ATTR_SPACER);
    demo_cell(r, 12, 15, first_cluster + 2, def, def, ATTR_WIDE);
    demo_cell(r, 12, 16, 0, def, def, ATTR_SPACER);
    demo_text(r, 13, 0, "search match", def, def, ATTR_MATCH);
    demo_text(r, 13, 13, "current match", def, def, ATTR_MATCH | ATTR_CURRENT_MATCH);
    demo_text(r, 15, 0, "Resize the window; close it to quit.", def, def, 0);
    snprintf(r->status, sizeof r->status, "find: demo");
    build_tab_bar(r);
    refill_atlas(r);
    r->cursor_row = 15;
    r->cursor_col = 37;
    r->cursor_visible = true;
    r->dirty = true;
}

// --- Main loop ---

static bool halo_on(const struct renderer *r) {
    return r->halo_until != 0 && SDL_GetTicks() < r->halo_until;
}

// Text being composed in an input method (a dead key's accent, Japanese
// before it's converted) shows at the cursor, underlined, until it's done.
// It's drawn over the cells for one frame; the row is put back after.
static int overlay_preedit(struct renderer *r, struct cell *saved, uint32_t *saved_glyphs) {
    if (r->preedit[0] == '\0' || !r->cursor_visible)
        return -1;
    int row = r->cursor_row + 1;
    size_t first = (size_t)row * r->cols;
    memcpy(saved, r->cells + first, r->cols * sizeof *saved);
    memcpy(saved_glyphs, r->glyphs + first, r->cols * sizeof *saved_glyphs);
    struct cell look = r->cells[first + r->cursor_col];
    look.attrs = ATTR_UNDERLINE;
    // bar_text writes row 0; shift the row pointers so it writes this one.
    struct cell *cells = r->cells;
    uint32_t *glyphs = r->glyphs;
    r->cells += first;
    r->glyphs += first;
    bar_text(r, r->cursor_col, r->preedit, look, r->cols);
    r->cells = cells;
    r->glyphs = glyphs;
    mark_row(r, row);
    return row;
}

// While a program reads a password (sudo, ssh: echo off, see
// pty_nif.c's echo_state), a lock shows where the cursor is, in the
// cursor's color, and the cursor itself doesn't: Elixir sets cursor_secret
// in the ROWS message. Like the preedit, it's drawn over the cell for one
// frame and the cell is put back after. Returns the cell's index, or -1.
static ptrdiff_t overlay_lock(struct renderer *r, struct cell *saved, uint32_t *saved_glyph) {
    if (!(r->cursor_style & cursor_secret) || !r->cursor_visible || r->fonts.count == 0)
        return -1;
    int row = r->cursor_row + 1;
    size_t at = grid_index(r, r->cursor_row, r->cursor_col);
    // A wide character's half: leave it, the plain cursor shows instead.
    if (r->cells[at].attrs & (ATTR_WIDE | ATTR_SPACER))
        return -1;
    *saved = r->cells[at];
    *saved_glyph = r->glyphs[at];
    struct cell look = {.attrs = 0};
    memcpy(look.fg, r->theme.cursor, 3);
    memcpy(look.bg, saved->bg, sizeof look.bg);
    r->cells[at] = look;
    r->glyphs[at] = sprite_lock;
    find_slot(r, at);
    mark_row(r, row);
    return (ptrdiff_t)at;
}

static void draw(struct renderer *r) {
    struct cell saved[max_grid];
    uint32_t saved_glyphs[max_grid];
    int preedit_row = overlay_preedit(r, saved, saved_glyphs);
    // Typing into an input method shows its text, not the lock.
    struct cell lock_saved;
    uint32_t lock_glyph = 0;
    ptrdiff_t lock_at = preedit_row < 0 ? overlay_lock(r, &lock_saved, &lock_glyph) : -1;
    refill_atlas(r);
    if (!renderer_backend.upload_atlas(r->backend, &r->atlas))
        fprintf(stderr, "renderer: atlas upload failed\n");
    atlas_mark_clean(&r->atlas);

    size_t cursor = grid_index(r, r->cursor_row, r->cursor_col);
    struct frame frame = {
        .cols = r->cols,
        // The title bar is the last row: leaving it out hides it.
        .rows = (uint16_t)(r->rows + 1 + r->title_bar),
        .title = r->title_bar,
        // The title's row of cells, centered in the bar.
        .title_y = (title_h(r) - r->cell_h) / 2,
        .cells = r->cells,
        .dirty_first = r->dirty_first,
        .dirty_last = r->dirty_last,
        .cursor_row = (uint16_t)(r->cursor_row + 1),
        .cursor_col = r->cursor_col,
        .cursor_visible = r->cursor_visible && preedit_row < 0 && lock_at < 0 && !r->blink_off,
        // Without the focus, a hollow block: typing wouldn't go here.
        .cursor_shape = r->focused ? (uint8_t)(r->cursor_style & 0x3) : CURSOR_HOLLOW,
        .opacity = r->transparent ? (float)r->opacity / 100.0f : 1.0f,
        .capture = r->capture,
        .first_row_last = r->tab_bar_bottom,
        .bar_right = r->bar_right,
        .cursor_wide = (r->cells[cursor].attrs & ATTR_WIDE) != 0 && r->cursor_col + 1 < r->cols,
        .origin_x = r->padding,
        // Where the first row under the title bar goes: the tab bar, or
        // grid row 0.
        .origin_y = r->tab_bar_bottom ? grid_y(r) : title_h(r),
    };
    memcpy(frame.cursor_rgb, r->theme.cursor, 3);
    uint8_t tab[tab_color_count][3];
    tab_colors(r, tab);
    memcpy(frame.accent_rgb, tab[TAB_COLOR_ACCENT], 3);
    // The bar's band, across the whole width, so the padding and the
    // leftover columns beside the bar take its color. The tabs stay on
    // the grid's columns.
    memcpy(frame.strips[0].rgb, tab[TAB_COLOR_BAR], 3);
    frame.strips[0].y = bar_y(r);
    frame.strips[0].h = r->cell_h;
    memcpy(frame.strips[1].rgb, tab[TAB_COLOR_BAR], 3);
    frame.strips[1].h = title_h(r);
    // The halo is the padding around the grid, lit up for a moment.
    memcpy(frame.clear_rgb, halo_on(r) ? r->halo_rgb : r->theme.bg, 3);

    // Images, split by z: under the text or over it, each in Elixir's order.
    struct image_draw *draws = r->placement_count > 0 ? calloc(r->placement_count, sizeof *draws) : nullptr;
    size_t below = 0, above = 0;
    if (draws != nullptr) {
        for (size_t pass = 0; pass < 2; pass++)
            for (size_t i = 0; i < r->placement_count; i++) {
                const struct placement *p = &r->placements[i];
                if ((p->z < 0) == (pass == 0) && place_image(r, p, &draws[below + above]))
                    *(pass == 0 ? &below : &above) += 1;
            }
        frame.below = draws;
        frame.below_count = below;
        frame.above = draws + below;
        frame.above_count = above;
    }
    // The title bar's pictures, over everything: the logo, and the
    // buttons, each unlit or lit, maximize's showing restore while
    // maximized.
    if (r->title_bar) {
        update_chrome(r);
        struct title_layout l = title_layout(r);
        size_t n = 0;
        if (r->logo_texture != 0)
            frame.chrome[n++] = (struct image_draw){
                .image = r->logo_texture,
                .x = (float)l.logo_x,
                .y = (float)((l.h - l.logo) / 2),
                .w = (float)l.logo,
                .h = (float)l.logo,
                .u1 = 1,
                .v1 = 1,
            };
        bool maximized = SDL_GetWindowFlags(r->window) & SDL_WINDOW_MAXIMIZED;
        static const enum chrome_icon icons[title_button_count] = {CHROME_MINIMIZE, CHROME_MAXIMIZE,
                                                                   CHROME_CLOSE};
        int x = r->pixel_w - l.right - title_button_count * l.slot;
        for (int b = 0; b < title_button_count; b++, x += l.slot) {
            enum chrome_icon icon = b == TITLE_MAXIMIZE && maximized ? CHROME_RESTORE : icons[b];
            uint32_t texture = r->button_textures[icon][b == r->title_hover];
            if (texture != 0)
                frame.chrome[n++] = (struct image_draw){
                    .image = texture,
                    .x = (float)x,
                    .w = (float)l.slot,
                    .h = (float)l.h,
                    .u1 = 1,
                    .v1 = 1,
                };
        }
        frame.chrome_count = n;
    }
    frame.clip_x = r->padding;
    frame.clip_y = grid_y(r);
    frame.clip_w = r->cols * r->cell_w;
    frame.clip_h = r->rows * r->cell_h;

    Uint64 start = SDL_GetTicksNS();
    renderer_backend.draw_frame(r->backend, &frame);
    free(draws);
    if (r->frame_owed) {
        send_frame((uint32_t)((SDL_GetTicksNS() - start) / 1000));
        r->frame_owed = false;
    }
    r->dirty = false;
    r->dirty_first = INT_MAX;
    r->dirty_last = -1;

    if (lock_at >= 0) {
        r->cells[lock_at] = lock_saved;
        r->glyphs[lock_at] = lock_glyph;
        // Its slot again: the atlas may have been refilled since it was saved.
        find_slot(r, (size_t)lock_at);
        mark_row(r, r->cursor_row + 1);
    }
    if (preedit_row >= 0) {
        size_t first = (size_t)preedit_row * r->cols;
        memcpy(r->cells + first, saved, r->cols * sizeof *saved);
        memcpy(r->glyphs + first, saved_glyphs, r->cols * sizeof *saved_glyphs);
        mark_row(r, preedit_row);
    }
}

[[nodiscard]] static bool on_pixel_size(struct renderer *r, int w, int h) {
    renderer_backend.resize(r->backend, w, h);
    r->pixel_w = w;
    r->pixel_h = h;
    r->dirty = true;
    uint16_t cols, rows;
    grid_for_pixels(r, w, h, &cols, &rows);
    bool same_grid = cols == r->cols && rows == r->rows;
    // Programs that draw images ask for the cell size in pixels, so Elixir
    // hears about it even when the grid stays: at startup, when the setup
    // already had the right grid.
    bool same_cell = r->cell_w == r->sent_cell_w && r->cell_h == r->sent_cell_h;
    if (same_grid && same_cell)
        return true;
    if (!same_grid && !set_grid_size(r, cols, rows))
        return false;
    if (r->demo) {
        if (!same_grid)
            fill_demo(r);
        return true;
    }
    send_resize(cols, rows, r->cell_w, r->cell_h);
    r->sent_cell_w = r->cell_w;
    r->sent_cell_h = r->cell_h;
    return true;
}

// The cell under a point in the window: cells row 0 is the tab bar, and
// -1 the title bar. SDL gives mouse positions in window coordinates; on a
// HiDPI screen a window coordinate is several pixels.
static void cell_at(const struct renderer *r, float x, float y, int *col, int *cells_row) {
    float density = SDL_GetWindowPixelDensity(r->window);
    if (density <= 0)
        density = 1;
    int px = (int)(x * density), py = (int)(y * density);
    if (py < title_h(r)) {
        *col = SDL_clamp(px / r->cell_w, 0, r->cols - 1);
        *cells_row = -1;
        return;
    }
    // The bar is mirror row 0, wherever it's drawn (bar_y). Its tabs start
    // at the window's left edge, without the padding (the vertex shader
    // moves them); only the tabs take clicks. Anywhere else, even in the
    // padding or the leftover, is the nearest grid row: grid row i is
    // mirror row i + 1.
    int bar = bar_y(r);
    if (r->tab_bar_bottom ? py >= bar : py < bar + r->cell_h) {
        *col = SDL_clamp(px / r->cell_w, 0, r->cols - 1);
        *cells_row = 0;
        return;
    }
    *col = SDL_clamp((px - r->padding) / r->cell_w, 0, r->cols - 1);
    *cells_row = SDL_clamp((py - grid_y(r)) / r->cell_h, 0, r->rows - 1) + 1;
}

// SDL numbers buttons 1 left, 2 middle, 3 right; the protocol 0, 1, 2.
static bool protocol_button(uint8_t sdl_button, uint8_t *out) {
    if (sdl_button < SDL_BUTTON_LEFT || sdl_button > SDL_BUTTON_RIGHT)
        return false;
    *out = (uint8_t)(sdl_button - SDL_BUTTON_LEFT);
    return true;
}

// The title bar's button under a point, if any (x in window
// coordinates). The buttons end at the window's right edge, so count from
// there.
static enum title_button title_button_at(const struct renderer *r, float x) {
    float density = SDL_GetWindowPixelDensity(r->window);
    if (density <= 0)
        return TITLE_NONE;
    struct title_layout l = title_layout(r);
    // Pixels from the pointer to where the last button ends.
    int before_end = r->pixel_w - l.right - (int)(x * density);
    if (before_end <= 0)
        return TITLE_NONE;
    int b = title_button_count - 1 - (before_end - 1) / l.slot;
    return b >= 0 ? (enum title_button)b : TITLE_NONE;
}

// The lit button is a picture of its own: the next frame shows it.
static void set_title_hover(struct renderer *r, enum title_button b) {
    if (b == r->title_hover)
        return;
    r->title_hover = b;
    r->dirty = true;
}

// A button was clicked: pressed and released on it.
static void click_title_button(struct renderer *r, enum title_button b) {
    switch (b) {
    case TITLE_MINIMIZE:
        // Not every desktop minimizes (niri has nowhere to put the window).
        if (!SDL_MinimizeWindow(r->window))
            SDL_Log("renderer: can't minimize: %s", SDL_GetError());
        break;
    case TITLE_MAXIMIZE:
        if (SDL_GetWindowFlags(r->window) & SDL_WINDOW_MAXIMIZED)
            (void)SDL_RestoreWindow(r->window);
        else
            (void)SDL_MaximizeWindow(r->window);
        break;
    case TITLE_CLOSE: {
        // The same as the desktop's own close: the event loop quits on it.
        SDL_Event quit = {.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED};
        quit.window.windowID = SDL_GetWindowID(r->window);
        (void)SDL_PushEvent(&quit);
        break;
    }
    case TITLE_NONE:
    case title_button_count:
        break;
    }
}

// The title bar's mouse: buttons light up under the pointer and act when
// a left click starts and ends on them. Pressing anywhere else in the bar
// never reaches here: the hit test (window_hit_test) made it a move.
static void title_bar_mouse(struct renderer *r, const SDL_Event *ev) {
    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION:
        set_title_hover(r, title_button_at(r, ev->motion.x));
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (ev->button.button == SDL_BUTTON_LEFT)
            r->title_pressed = title_button_at(r, ev->button.x);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (ev->button.button == SDL_BUTTON_LEFT && r->title_pressed != TITLE_NONE &&
            r->title_pressed == title_button_at(r, ev->button.x))
            click_title_button(r, r->title_pressed);
        r->title_pressed = TITLE_NONE;
        break;
    default:
        break;
    }
}

static void click_tab_bar(const struct renderer *r, int col) {
    for (int i = 0; i < r->tab_count; i++)
        if (col >= r->tabs[i].start && col < r->tabs[i].end) {
            send_tab_click(i);
            return;
        }
}

// Mouse events go to Elixir, which reports them to the program if it
// asked, or uses them to select and scroll. Motion is sent only when the
// pointer enters a new cell, so moving within one cell costs nothing. A
// click on the tab bar switches tabs instead; a drag that started below
// it (or the title bar) counts as the top row (so a selection can reach
// it). The title bar's own clicks are title_bar_mouse's.
static void handle_mouse(struct renderer *r, const SDL_Event *ev) {
    int col, cells_row;
    uint8_t button;
    if (ev->type != SDL_EVENT_MOUSE_WHEEL) {
        float x = ev->type == SDL_EVENT_MOUSE_MOTION ? ev->motion.x : ev->button.x;
        float y = ev->type == SDL_EVENT_MOUSE_MOTION ? ev->motion.y : ev->button.y;
        cell_at(r, x, y, &col, &cells_row);
        bool in_title = cells_row < 0;
        if (in_title && (r->buttons_held == 0 || r->title_pressed != TITLE_NONE)) {
            title_bar_mouse(r, ev);
            return;
        }
        set_title_hover(r, TITLE_NONE);
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP && ev->button.button == SDL_BUTTON_LEFT)
            r->title_pressed = TITLE_NONE;
    }
    switch (ev->type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!protocol_button(ev->button.button, &button))
            return;
        cell_at(r, ev->button.x, ev->button.y, &col, &cells_row);
        cells_row = cells_row < 0 ? 0 : cells_row; // a drag up into the title bar
        bool down = ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (cells_row == 0 && down) {
            if (button == 0)
                click_tab_bar(r, col);
            return;
        }
        // A release with no press: the press was on the tab bar, or became
        // a move or a resize of the window (window_hit_test), and SDL kept
        // it.
        if (!down && !(r->buttons_held & (1u << button)))
            return;
        if (down)
            r->buttons_held |= (uint8_t)(1u << button);
        else
            r->buttons_held &= (uint8_t)~(1u << button);
        uint8_t clicks = ev->button.clicks > 0 ? ev->button.clicks : 1;
        send_mouse(down ? MOUSE_PRESS : MOUSE_RELEASE, button, col, cells_row > 0 ? cells_row - 1 : 0,
                   clicks);
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
        cell_at(r, ev->motion.x, ev->motion.y, &col, &cells_row);
        cells_row = cells_row < 0 ? 0 : cells_row;
        if ((cells_row == 0 && r->buttons_held == 0) ||
            (col == r->mouse_col && cells_row == r->mouse_row))
            return;
        // Report the lowest button held, or 3 for none.
        button = 3;
        for (uint8_t b = 0; b < 3; b++)
            if (r->buttons_held & (1u << b)) {
                button = b;
                break;
            }
        send_mouse(MOUSE_MOTION, button, col, cells_row > 0 ? cells_row - 1 : 0, 1);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (ev->wheel.y == 0)
            return;
        cell_at(r, ev->wheel.mouse_x, ev->wheel.mouse_y, &col, &cells_row);
        if (cells_row <= 0)
            return;
        send_mouse(MOUSE_WHEEL, ev->wheel.y > 0 ? 0 : 1, col, cells_row - 1, 1);
        break;
    default:
        return;
    }
    r->mouse_col = col;
    r->mouse_row = cells_row;
}

// The title bar comes and goes with fullscreen: the grid gets its row or
// gives it back. With title_bar: :none it stays away.
[[nodiscard]] static bool show_title_bar(struct renderer *r, bool on) {
    on = on && !r->title_none;
    if (on == r->title_bar)
        return true;
    r->title_bar = on;
    r->title_hover = r->title_pressed = TITLE_NONE;
    set_minimum_size(r);
    int w, h;
    if (!SDL_GetWindowSizeInPixels(r->window, &w, &h))
        return true; // no size to fit: the next resize will do it
    r->cols = 0; // a new grid even if the window's size didn't change
    return on_pixel_size(r, w, h);
}

// What the desktop should do with a left press at a point, in window
// coordinates. SDL asks on every pointer motion, keeps the answer, and
// on a press acts on it itself (book chapter 31): DRAGGABLE starts a move
// (xdg_toplevel_move on Wayland, _NET_WM_MOVERESIZE on X11), RESIZE_* a
// resize from that edge, and the press never reaches the event loop.
// NORMAL is an ordinary click, for us. The window has no frame, so its
// edges are the only place to grab for a resize.
static SDL_HitTestResult window_hit_test(SDL_Window *window, const SDL_Point *point, void *data) {
    struct renderer *r = data;
    SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if (flags & SDL_WINDOW_FULLSCREEN)
        return SDL_HITTEST_NORMAL;
    int w, h;
    if (!(flags & SDL_WINDOW_MAXIMIZED) && SDL_GetWindowSize(window, &w, &h)) {
        constexpr int edge = 5; // window coordinates
        bool left = point->x < edge, right = point->x >= w - edge;
        bool top = point->y < edge, bottom = point->y >= h - edge;
        if (top && left)
            return SDL_HITTEST_RESIZE_TOPLEFT;
        if (top && right)
            return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (bottom && left)
            return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (bottom && right)
            return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (top)
            return SDL_HITTEST_RESIZE_TOP;
        if (bottom)
            return SDL_HITTEST_RESIZE_BOTTOM;
        if (left)
            return SDL_HITTEST_RESIZE_LEFT;
        if (right)
            return SDL_HITTEST_RESIZE_RIGHT;
    }
    float density = SDL_GetWindowPixelDensity(window);
    if (density <= 0)
        density = 1;
    // The title bar moves the window, except on its buttons.
    if ((float)point->y * density < (float)title_h(r) &&
        title_button_at(r, (float)point->x) == TITLE_NONE)
        return SDL_HITTEST_DRAGGABLE;
    return SDL_HITTEST_NORMAL;
}

// Ctrl+Shift+V and Shift+Insert paste the clipboard instead of being keys.
static bool is_paste(SDL_Keycode key, SDL_Keymod mod) {
    bool shift = mod & SDL_KMOD_SHIFT, ctrl = mod & SDL_KMOD_CTRL;
    return (key == SDLK_V && ctrl && shift) || (key == SDLK_INSERT && shift && !ctrl);
}

// The window moved to a screen with another scale: same font size in
// points, more (or fewer) pixels.
[[nodiscard]] static bool on_scale(struct renderer *r) {
    float scale = SDL_GetWindowDisplayScale(r->window);
    if (scale <= 0 || scale == r->scale)
        return true;
    r->scale = scale;
    return change_font(r);
}

// Returns false when it's time to quit.
[[nodiscard]] static bool handle_event(struct renderer *r, const SDL_Event *ev, int *status) {
    if (ev->type == r->port_event) {
        uint8_t *msg = ev->user.data1;
        if (msg == nullptr) {
            // stdin closed: Elixir is done with us, or the recording ended.
            r->replay_done = r->replay;
            return false;
        }
        bool ok = apply_message(r, msg, (uint32_t)ev->user.code);
        free(msg);
        if (!ok) {
            *status = 2;
            return false;
        }
        return true;
    }
    switch (ev->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        return false;
    case SDL_EVENT_TEXT_INPUT:
        // A finished composition (é after a dead key) arrives here.
        r->preedit[0] = '\0';
        restart_blink(r);
        // Left Alt makes a key a command, which the key event carries; SDL may
        // or may not type its letter too. Right Alt is AltGr, and does type.
        if (!r->demo && !(SDL_GetModState() & SDL_KMOD_LALT))
            send_text(ev->text.text);
        break;
    case SDL_EVENT_TEXT_EDITING:
        // An input method is composing: show what it has so far.
        snprintf(r->preedit, sizeof r->preedit, "%s", ev->edit.text != nullptr ? ev->edit.text : "");
        mark_row(r, r->cursor_row + 1);
        r->dirty = true;
        break;
    case SDL_EVENT_KEY_DOWN:
        restart_blink(r);
        // In --demo, stdout is the terminal you started it from: send nothing.
        if (r->demo)
            break;
        if (is_paste(ev->key.key, ev->key.mod)) {
            char *text = SDL_GetClipboardText();
            if (text != nullptr)
                send_paste(text);
            SDL_free(text);
            r->paste_key = ev->key.key;
        } else {
            send_key(&ev->key, ev->key.repeat ? KEY_REPEAT : KEY_PRESS);
        }
        break;
    case SDL_EVENT_KEY_UP:
        // A program that asked for key releases shouldn't see one for a key
        // it never saw pressed.
        if (r->paste_key == ev->key.key)
            r->paste_key = 0;
        else if (!r->demo)
            send_key(&ev->key, KEY_RELEASE);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_WHEEL:
        if (!r->demo)
            handle_mouse(r, ev);
        break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        if (!on_pixel_size(r, ev->window.data1, ev->window.data2)) {
            *status = 1;
            return false;
        }
        break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        if (!on_scale(r)) {
            *status = 1;
            return false;
        }
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
        r->dirty = true;
        break;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        if (!show_title_bar(r, ev->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN)) {
            *status = 1;
            return false;
        }
        break;
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
        r->dirty = true; // maximize's icon becomes restore's, and back
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        set_title_hover(r, TITLE_NONE);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        r->focused = ev->type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        build_title_bar(r); // the title dims without the focus
        restart_blink(r);
        if (!r->demo)
            send_focus(r->focused);
        break;
    default:
        break;
    }
    return true;
}

// Sleep until an event arrives, or until something on a timer changes:
// the halo going out, the cursor blinking. Returns false for a timer.
static bool wait_event(struct renderer *r, SDL_Event *ev) {
    Uint64 deadline = r->halo_until;
    if (r->blink_next != 0 && (deadline == 0 || r->blink_next < deadline))
        deadline = r->blink_next;
    if (deadline == 0)
        return SDL_WaitEvent(ev);
    Uint64 now = SDL_GetTicks();
    if (now < deadline && SDL_WaitEventTimeout(ev, (Sint32)(deadline - now)))
        return true;
    now = SDL_GetTicks();
    if (r->halo_until != 0 && now >= r->halo_until) {
        r->halo_until = 0;
        r->dirty = true;
    }
    if (r->blink_next != 0 && now >= r->blink_next) {
        r->blink_off = !r->blink_off;
        r->blink_next = now + blink_ms;
        r->dirty = true;
    }
    return false;
}

// The last frame of a replay, as a PPM file: the simplest image format, a
// short text header and then the RGB bytes.
[[nodiscard]] static bool save_screenshot(struct renderer *r) {
    int w, h;
    if (!SDL_GetWindowSizeInPixels(r->window, &w, &h))
        return false;
    size_t bytes;
    if (w <= 0 || h <= 0 || ckd_mul(&bytes, (size_t)w * (size_t)h, (size_t)4))
        return false;
    r->capture = calloc(bytes, 1);
    if (r->capture == nullptr)
        return false;
    r->dirty = true;
    draw(r);
    FILE *out = fopen(r->screenshot, "wb");
    bool ok = out != nullptr;
    if (ok) {
        fprintf(out, "P6\n%d %d\n255\n", w, h);
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++)
            ok = ok && fwrite(r->capture + i * 4, 1, 3, out) == 3;
        ok = fclose(out) == 0 && ok;
    }
    free(r->capture);
    r->capture = nullptr;
    return ok;
}

// --replay FILE: the recording takes stdin's place, and what would go to
// Elixir goes nowhere. Everything else runs as in port mode.
//
// GCC's analyzer reports the fds dup2(2) makes here (0 and 1) as leaked:
// they're meant to stay open for the life of the process.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
[[nodiscard]] static bool open_replay(const char *path) {
    int in = open(path, O_RDONLY | O_CLOEXEC);
    int out = open("/dev/null", O_WRONLY | O_CLOEXEC);
    bool ok = in >= 0 && out >= 0 && dup2(in, STDIN_FILENO) >= 0 && dup2(out, STDOUT_FILENO) >= 0;
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    return ok;
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

int main(int argc, char *argv[]) {
    struct renderer r = {
        .demo = argc > 1 && strcmp(argv[1], "--demo") == 0,
        .font_family = "monospace",
        .font_size = default_font_size,
        .scale = 1.0f,
        .padding_option = padding_px,
        .opacity = 100,
        .bold_is_bright = true,
        .focused = true,
        .cursor_visible = true,
        .dirty_first = INT_MAX,
        .dirty_last = -1,
        .mouse_col = -1,
        .mouse_row = -1,
        .title_bar = true,
        .title = "guiltty",
        .title_hover = TITLE_NONE,
        .title_pressed = TITLE_NONE,
    };
    // If Elixir goes away, writes to stdout fail with EPIPE instead of
    // killing us with SIGPIPE.
    signal(SIGPIPE, SIG_IGN);
    // wcwidth(3) needs a UTF-8 locale to know how wide characters are.
    setlocale(LC_CTYPE, "C.UTF-8");

    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--replay") == 0) {
            r.replay = true;
            if (!open_replay(argv[++i])) {
                fprintf(stderr, "renderer: can't replay %s\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--screenshot") == 0) {
            r.screenshot = argv[++i];
        }
    }

    if (r.demo) {
        r.cols = default_cols;
        r.rows = default_rows;
        demo_theme(&r.theme);
    } else {
        // If the hello can't be written or stdin ends before the setup,
        // Elixir already closed the port: nothing to do.
        enum read_result res = send_hello() ? read_setup(&r) : READ_EOF;
        if (res == READ_EOF)
            return 0;
        if (res == READ_ERROR) {
            fprintf(stderr, "renderer: handshake failed\n");
            return 2;
        }
    }
    // title_bar: :none, read in the setup: the window starts without it.
    r.title_bar = !r.title_none;

    int status = 1;
    // The window's class (WM_CLASS on X11, app_id on Wayland) is what
    // desktops use to match it with guiltty.desktop: its name and icon in
    // the taskbar and the window switcher.
    (void)SDL_SetAppMetadata("guiltty", nullptr, "guiltty");
    // On a Wayland compositor without the wp_fifo_v1 protocol (niri,
    // Sway), SDL3 picks XWayland instead, for frame pacing. guiltty would
    // then be an X11 window, decorated by XWayland, with input through XIM.
    // Naming the drivers skips that check. SDL_VIDEO_DRIVER (the same
    // hint) still wins when it's set, and X11 stays as the fallback.
    if (SDL_getenv("SDL_VIDEO_DRIVER") == nullptr && SDL_getenv("WAYLAND_DISPLAY") != nullptr)
        (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "renderer: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    // The font's pixel size depends on the screen's scale, so the font
    // loads now, before the window exists (its size depends on the font).
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    r.scale = scale > 0 ? scale : 1.0f;
    if (!load_font(&r))
        goto out_sdl;
    if (!set_grid_size(&r, r.cols, r.rows))
        goto out_font;

    int width, height;
    if (ckd_mul(&width, (int)r.cols, r.cell_w) || ckd_add(&width, width, 2 * r.padding) ||
        ckd_mul(&height, (int)r.rows + 1, r.cell_h) || ckd_add(&height, height, r.padding + title_h(&r)))
        goto out_font;
    if (!renderer_backend.configure())
        goto out_font;
    // HIGH_PIXEL_DENSITY: on a HiDPI screen, draw at full resolution instead
    // of being scaled up blurry. TRANSPARENT: a window with an alpha
    // channel, which the compositor blends with what's behind it. It can
    // only be chosen now, so a later change of opacity needs a new window.
    // BORDERLESS: no title bar or frame from the desktop (on Wayland, no
    // libdecor either): guiltty draws its own (book chapter 31). Even with
    // title_bar: :none, so that no bar at all means none from libdecor
    // either; tiling desktops (niri, sway) move windows themselves.
    r.transparent = r.opacity < 100;
    r.window = SDL_CreateWindow("guiltty", width, height,
                                renderer_backend.window_flags | SDL_WINDOW_RESIZABLE |
                                    SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS |
                                    (r.transparent ? SDL_WINDOW_TRANSPARENT : 0));
    if (r.window == nullptr) {
        fprintf(stderr, "renderer: SDL_CreateWindow: %s\n", SDL_GetError());
        goto out_font;
    }
    // Moving and resizing: SDL asks window_hit_test where a press landed.
    if (!SDL_SetWindowHitTest(r.window, window_hit_test, &r))
        SDL_Log("renderer: no title bar dragging: %s", SDL_GetError());
    // We asked for pixels, but SDL sizes windows in window coordinates.
    float density = SDL_GetWindowPixelDensity(r.window);
    if (density > 1.0f)
        SDL_SetWindowSize(r.window, (int)((float)width / density), (int)((float)height / density));
    set_minimum_size(&r);
    // window: [start: ...]. Asked for now, right after the window is made
    // and given its normal size, so leaving fullscreen or unmaximizing
    // comes back to that size. On Wayland nothing has been drawn yet, so
    // it never shows at the normal size first.
    if (r.start & OPTION_START_FULLSCREEN) {
        if (!SDL_SetWindowFullscreen(r.window, true))
            SDL_Log("renderer: can't start fullscreen: %s", SDL_GetError());
    } else if (r.start & OPTION_START_MAXIMIZED) {
        if (!SDL_MaximizeWindow(r.window))
            SDL_Log("renderer: can't start maximized: %s", SDL_GetError());
    }
    set_window_icon(r.window);
    r.backend = renderer_backend.init(r.window);
    if (r.backend == nullptr || !renderer_backend.upload_atlas(r.backend, &r.atlas))
        goto out_window;
    atlas_mark_clean(&r.atlas);

    if (r.demo) {
        fill_demo(&r);
    } else {
        r.port_event = SDL_RegisterEvents(1);
        SDL_Thread *reader = SDL_CreateThread(port_reader, "port_reader", &r.port_event);
        if (r.port_event == 0 || reader == nullptr)
            goto out_backend;
        // It may be blocked in read() when we quit; nobody needs to join it.
        SDL_DetachThread(reader);
    }

    // The window manager may not have given us the size we asked for (a
    // tiling one never does): start from what we actually got. And the
    // window may be on another screen than the primary one.
    int pw, ph;
    if (!SDL_GetWindowSizeInPixels(r.window, &pw, &ph) || !on_pixel_size(&r, pw, ph) ||
        !on_scale(&r))
        goto out_backend;
    SDL_StartTextInput(r.window);
    update_text_area(&r);

    status = 0;
    bool running = true;
    while (running) {
        SDL_Event ev;
        if (wait_event(&r, &ev)) {
            running = handle_event(&r, &ev, &status);
            // Drain whatever else is queued before drawing once. A replay
            // stops at each screen update instead: live, Elixir sends the
            // next one only after the frame report, so every update is a
            // frame of its own, and a replay should draw them the same way.
            while (running && !(r.replay && r.frame_owed) && SDL_PollEvent(&ev))
                running = handle_event(&r, &ev, &status);
        }
        if (running && r.dirty)
            draw(&r);
        else if (running && r.frame_owed) {
            // Nothing visible changed (an update for an old size): still
            // tell Elixir, or it would wait forever.
            send_frame(0);
            r.frame_owed = false;
        }
    }
    if (r.replay_done && r.screenshot != nullptr && !save_screenshot(&r)) {
        fprintf(stderr, "renderer: can't save %s\n", r.screenshot);
        status = 1;
    }

out_backend:
    for (size_t i = 0; i < r.image_count; i++)
        renderer_backend.image_destroy(r.backend, r.images[i].texture);
    renderer_backend.shutdown(r.backend);
out_window:
    if (r.link_cursor != nullptr)
        SDL_DestroyCursor(r.link_cursor);
    SDL_DestroyWindow(r.window);
out_font:
    atlas_free(&r.atlas);
    fonts_close(&r.fonts);
out_sdl:
    SDL_Quit();
    free(r.cells);
    free(r.glyphs);
    free(r.clusters);
    free(r.placements);
    return status;
}
