#version 330 core

// One instance per cell, four vertices per instance (a triangle strip).
// Per-cell data (struct cell, 12 bytes):
layout(location = 0) in uint a_slot; // the glyph's slot in the atlas, 0 = blank
layout(location = 1) in uint a_attrs; // bold, underline, strike, color glyph bits
layout(location = 2) in vec3 a_fg; // final colors, 0..1
layout(location = 3) in vec3 a_bg;

uniform vec2 u_viewport; // window size in pixels
uniform vec2 u_origin; // where the first row on screen starts, in pixels
uniform vec2 u_cell; // cell size in pixels
uniform int u_cols; // grid columns
uniform int u_atlas_cols; // slots per atlas row
uniform int u_cursor; // instance index of the cursor cell, -1 if hidden
uniform int u_cursor2; // its right half when it's on a wide character, or -1
uniform int u_rows; // rows of cells, the tab bar's and the title bar's included
uniform int u_first_row_last; // 1: draw row 0 (the tab bar) at the bottom
uniform int u_bar_right; // the bar's columns before this start at the left edge, the rest end at the right
uniform int u_title; // 1: the last row is the title bar's text, drawn at the window's top
uniform int u_title_y; // where that row goes, in pixels from the top

out vec2 v_texel; // position in the atlas, in texels
out vec2 v_local; // position inside the cell, in pixels
flat out uint v_attrs;
flat out vec3 v_fg;
flat out vec3 v_bg;
flat out int v_is_cursor; // 0 no, 1 the cursor's cell, 2 its right half (wide character)

void main() {
    // Strip order: (0,0) (1,0) (0,1) (1,1)
    vec2 corner = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    int row = gl_InstanceID / u_cols;
    int col = gl_InstanceID % u_cols;
    // The title bar's text, the last row, goes at the window's top
    // (u_title_y), from its left edge; the rest (the tab bar and the grid)
    // are body rows, from u_origin.
    bool is_title = u_title == 1 && row == u_rows - 1;
    int body = u_rows - u_title;
    if (!is_title && u_first_row_last == 1)
        row = row == 0 ? body - 1 : row - 1;
    bool is_bar = !is_title && row == (u_first_row_last == 1 ? body - 1 : 0);
    // The tab bar's ends against the window's sides, past the padding:
    // the tabs from the left edge, the right end (the visualizer, the
    // status) up to the right edge, past the pixels left over after the
    // last column. The title starts at the left edge too.
    float right = is_title ? -u_origin.x
                  : !is_bar ? 0.0
                  : col < u_bar_right ? -u_origin.x
                                      : max(u_viewport.x - u_origin.x - float(u_cols) * u_cell.x, 0.0);

    vec2 origin = is_title ? vec2(u_origin.x, float(u_title_y)) : u_origin;
    vec2 cell = vec2(col, is_title ? 0 : row);
    vec2 px = origin + (cell + corner) * u_cell + vec2(right, 0.0);
    vec2 ndc = px / u_viewport * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0); // pixels grow down, NDC grows up

    // A wide glyph fills two neighboring slots; each half of the character
    // is a cell of its own that names its slot.
    int slot = int(a_slot);
    vec2 slot_xy = vec2(slot % u_atlas_cols, slot / u_atlas_cols);
    v_texel = (slot_xy + corner) * u_cell;
    v_local = corner * u_cell;
    v_attrs = a_attrs;
    v_fg = a_fg;
    v_bg = a_bg;
    v_is_cursor = gl_InstanceID == u_cursor ? 1 : gl_InstanceID == u_cursor2 ? 2 : 0;
}
