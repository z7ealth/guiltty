// Characters guiltty draws itself instead of taking them from a font:
// block elements (█ ▀ ▌ ▖...), shades (░ ▒ ▓), box-drawing lines
// (─ │ ┌ ┼ ╭...) and the solid powerline shapes (Nerd Fonts' U+E0B0,
// U+E0B2, U+E0B4, U+E0B6), the password lock and the title bar's buttons. A font's versions rarely fill the cell exactly, so
// neighbors leave gaps, and its shades are dot patterns. Drawn here, they
// fill the cell to the pixel and meet the next one.
#pragma once

#include <stddef.h>
#include <stdint.h>

// The password lock (see overlay_lock in main.c). U+10FFFF is a
// noncharacter, the last codepoint there is: text has no business using
// it, so it's free to name a drawing of our own.
constexpr uint32_t sprite_lock = 0x10FFFF;

// The title bar's buttons (book chapter 31). U+FDD0..U+FDEF are
// noncharacters too, set aside for a program's own use.
constexpr uint32_t sprite_minimize = 0xFDD0;
constexpr uint32_t sprite_maximize = 0xFDD1;
constexpr uint32_t sprite_restore = 0xFDD2; // maximize's icon while maximized
constexpr uint32_t sprite_close = 0xFDD3;

// Whether `cp` is one of ours. Those are always one cell wide: never
// widened like a font's icons.
bool sprite_has(uint32_t cp);

// Draws codepoint `cp` into a cell_w x cell_h RGBA area (white, alpha as
// coverage). Returns false if it isn't one of ours.
bool sprite_render(uint32_t cp, int cell_w, int cell_h, int thickness, uint8_t *rgba, size_t stride);
