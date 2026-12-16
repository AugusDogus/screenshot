#include "screenshot_linux_toolbar.h"

#include <math.h>

#define COPY_BTN_WIDTH 60
#define BAR_GAP 6
/* clicks this close to a bar missed it, they aren't for the selection */
#define BAR_SLOP 8
#define CHIP_TEXT_PAD 10.0

#define LEN(a) (sizeof(a) / sizeof((a)[0]))

typedef enum { SIDE_RIGHT, SIDE_TOP, SIDE_BOTTOM } BarSide;

static int button_width(ButtonId id) {
  return id == BTN_COPY ? COPY_BTN_WIDTH : BTN_SIZE;
}

static IRect clamp_into(IRect r, IRect area) {
  /* if it doesn't fit, the start matters more */
  r.x = MAX(area.x, MIN(r.x, area.x + area.w - r.w));
  r.y = MAX(area.y, MIN(r.y, area.y + area.h - r.h));
  return r;
}

/* Outside the selection if the monitor has room, inside it otherwise. */
static IRect place_bar(BarSide side, IRect sel, IRect mon, int w, int h,
                       const BarLayout *placed) {
  int sr = sel.x + sel.w, sb = sel.y + sel.h;
  IRect out = {0, 0, w, h}, in = {sr - BAR_MARGIN - w, 0, w, h};
  bool fits = false;
  switch (side) {
  case SIDE_RIGHT:
    out.x = sr + BAR_MARGIN;
    out.y = sel.y;
    in.y = sel.y + BAR_MARGIN;
    fits = out.x + w <= mon.x + mon.w;
    break;
  case SIDE_TOP:
    out.x = sr - w;
    out.y = sel.y - BAR_MARGIN - h;
    in.y = sel.y + BAR_MARGIN;
    fits = out.y >= mon.y;
    break;
  case SIDE_BOTTOM:
    out.x = sr - w;
    out.y = sb + BAR_MARGIN;
    in.y = sb - BAR_MARGIN - h;
    fits = out.y + h <= mon.y + mon.h;
    break;
  }
  IRect r = clamp_into(fits ? out : in, mon);
  /* inside, they can land on each other, so they line up to the left */
  for (int i = 0; i < placed->count; i++) {
    IRect o = placed->bars[i].frame;
    if (rects_overlap(r, o)) {
      r.x = o.x - BAR_GAP - r.w;
      r = clamp_into(r, mon);
    }
  }
  return r;
}

static void bar_size(bool vertical, const ButtonId *ids, int count, int *w,
                     int *h) {
  int along = 0;
  for (int i = 0; i < count; i++)
    along += (vertical ? BTN_SIZE : button_width(ids[i])) + (i ? BAR_GAP : 0);
  *w = vertical ? BTN_SIZE : along;
  *h = vertical ? along : BTN_SIZE;
}

static Bar *bar_push(BarLayout *layout, IRect frame, bool vertical,
                     const ButtonId *ids, int count) {
  if (layout->count >= MAX_BARS || count > BAR_MAX_BUTTONS)
    return NULL;
  Bar *bar = &layout->bars[layout->count++];
  bar->frame = frame;
  bar->count = count;
  int x = frame.x, y = frame.y;
  for (int i = 0; i < count; i++) {
    IRect r = {x, y, button_width(ids[i]), BTN_SIZE};
    bar->buttons[i] = (Button){ids[i], r};
    if (vertical)
      y += r.h + BAR_GAP;
    else
      x += r.w + BAR_GAP;
  }
  return bar;
}

static Bar *bars_add(BarLayout *layout, BarSide side, bool vertical,
                     const ButtonId *ids, int count, IRect sel, IRect mon) {
  int w, h;
  bar_size(vertical, ids, count, &w, &h);
  return bar_push(layout, place_bar(side, sel, mon, w, h, layout), vertical,
                  ids, count);
}

/* A column of `count` choices from `first` beside the tools, ending level
 * with the `opener` button, on whichever side has room. */
static void add_popover(BarLayout *layout, const Bar *tools, ButtonId opener,
                        ButtonId first, int count, IRect mon) {
  ButtonId ids[BAR_MAX_BUTTONS];
  if (count > BAR_MAX_BUTTONS)
    return;
  for (int i = 0; i < count; i++)
    ids[i] = (ButtonId)(first + i);
  IRect anchor = tools->frame;
  for (int i = 0; i < tools->count; i++) {
    if (tools->buttons[i].id == opener)
      anchor = tools->buttons[i].rect;
  }
  int w, h;
  bar_size(true, ids, count, &w, &h);
  IRect f = tools->frame;
  IRect r = {f.x + f.w + BAR_GAP, anchor.y + anchor.h - h, w, h};
  if (r.x + r.w > mon.x + mon.w)
    r.x = f.x - BAR_GAP - w;
  bar_push(layout, clamp_into(r, mon), true, ids, count);
}

void bars_layout(BarLayout *layout, IRect sel, IRect mon, Popover popover) {
  static const ButtonId tools[TOOLS_LEN] = {
      BTN_POINTER, BTN_PEN,       BTN_HIGHLIGHTER, BTN_LINE,
      BTN_ARROW,   BTN_BOX,       BTN_THICKNESS,   BTN_SWATCH};
  static const ButtonId actions[] = {BTN_COPY};

  layout->count = 0;
  Bar *tool_bar =
      bars_add(layout, SIDE_RIGHT, true, tools, TOOLS_LEN, sel, mon);
  bars_add(layout, SIDE_BOTTOM, false, actions, (int)LEN(actions), sel, mon);
  if (!tool_bar)
    return;
  /* last, so it's drawn over the others and gets clicks first */
  switch (popover) {
  case POPOVER_NONE:
    break;
  case POPOVER_THICKNESS:
    add_popover(layout, tool_bar, BTN_THICKNESS, BTN_THICKNESS_FIRST,
                THICKNESS_LEN, mon);
    break;
  case POPOVER_COLORS:
    add_popover(layout, tool_bar, BTN_SWATCH, BTN_COLOR_FIRST, PALETTE_LEN,
                mon);
    break;
  }
}

ButtonId bars_button_at(const BarLayout *layout, int x, int y) {
  for (int i = layout->count - 1; i >= 0; i--) {
    const Bar *bar = &layout->bars[i];
    for (int j = 0; j < bar->count; j++) {
      if (rect_contains(bar->buttons[j].rect, x, y))
        return bar->buttons[j].id;
    }
  }
  return BTN_NONE;
}

bool bars_near(const BarLayout *layout, int x, int y) {
  for (int i = 0; i < layout->count; i++) {
    IRect f = layout->bars[i].frame;
    IRect near = {f.x - BAR_SLOP, f.y - BAR_SLOP, f.w + 2 * BAR_SLOP,
                  f.h + 2 * BAR_SLOP};
    if (rect_contains(near, x, y))
      return true;
  }
  return false;
}

static bool button_selected(ButtonId id, ToolbarState st) {
  switch (id) {
  case BTN_POINTER:
    return st.tool == TOOL_POINTER;
  case BTN_PEN:
    return st.tool == TOOL_PEN;
  case BTN_HIGHLIGHTER:
    return st.tool == TOOL_HIGHLIGHTER;
  case BTN_LINE:
    return st.tool == TOOL_LINE;
  case BTN_ARROW:
    return st.tool == TOOL_ARROW;
  case BTN_BOX:
    return st.tool == TOOL_BOX;
  case BTN_THICKNESS:
    return st.popover == POPOVER_THICKNESS;
  case BTN_SWATCH:
    return st.popover == POPOVER_COLORS;
  case BTN_COPY:
  case BTN_NONE:
    return false;
  default:
    if (id < BTN_COLOR_FIRST)
      return (Thickness)(id - BTN_THICKNESS_FIRST) == st.thickness;
    return id - BTN_COLOR_FIRST == st.color;
  }
}

/* ---- chips ---- */

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h,
                         double r) {
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
  cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
  cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
  cairo_close_path(cr);
}

static void chip_font(cairo_t *cr) {
  cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
                         CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, 13);
}

int chip_text_width(cairo_t *cr, const char *text) {
  chip_font(cr);
  cairo_text_extents_t ext;
  cairo_text_extents(cr, text, &ext);
  return (int)ceil(ext.width + 2 * CHIP_TEXT_PAD);
}

void draw_chip(cairo_t *cr, IRect r, bool hovered, bool selected) {
  double shade = hovered ? 0.27 : 0.19;
  rounded_rect(cr, r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1, 5);
  cairo_set_source_rgb(cr, shade, shade, shade + 0.01);
  cairo_fill_preserve(cr);
  if (selected)
    cairo_set_source_rgb(cr, 0.36, 0.62, 1.0);
  else
    cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
  cairo_set_line_width(cr, 1);
  cairo_stroke(cr);
}

/* Centered on the font's line rather than the glyphs, so labels with and
 * without descenders share a baseline. */
void draw_chip_text(cairo_t *cr, IRect r, const char *text) {
  chip_font(cr);
  cairo_text_extents_t ext;
  cairo_font_extents_t fe;
  cairo_text_extents(cr, text, &ext);
  cairo_font_extents(cr, &fe);
  cairo_set_source_rgb(cr, 0.93, 0.93, 0.93);
  cairo_move_to(cr, r.x + (r.w - ext.width) / 2 - ext.x_bearing,
                r.y + r.h / 2.0 + (fe.ascent - fe.descent) / 2);
  cairo_show_text(cr, text);
}

/* ---- buttons ---- */

static void fill_polygon(cairo_t *cr, const DPoint *pts, size_t count) {
  for (size_t i = 0; i < count; i++)
    cairo_line_to(cr, pts[i].x, pts[i].y);
  cairo_close_path(cr);
  cairo_fill(cr);
}

static void draw_color_dot(cairo_t *cr, Rgb c) {
  cairo_arc(cr, 0.5, 0.5, 0.47, 0, 2 * M_PI);
  cairo_set_source_rgb(cr, c.r, c.g, c.b);
  cairo_fill_preserve(cr);
  /* so the dark ones can be seen */
  cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.8);
  cairo_set_line_width(cr, 0.06);
  cairo_stroke(cr);
}

/* A stroke as thick, relative to the others, as one of that thickness. */
static void draw_thickness(cairo_t *cr, Thickness t) {
  cairo_set_line_width(cr, mark_width(MARK_PEN, t) * 0.035);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_move_to(cr, 0.15, 0.5);
  cairo_line_to(cr, 0.85, 0.5);
  cairo_stroke(cr);
}

/* Draws in a unit square. */
static void draw_icon(cairo_t *cr, ButtonId id, ToolbarState st) {
  static const DPoint pointer[] = {{0.24, 0.04}, {0.24, 0.84}, {0.43, 0.67},
                                   {0.56, 0.95}, {0.69, 0.89}, {0.56, 0.62},
                                   {0.80, 0.60}};
  static const DPoint pen_tip[] = {{0.05, 0.95}, {0.12, 0.69}, {0.31, 0.88}};
  static const DPoint pen_body[] = {
      {0.17, 0.64}, {0.61, 0.20}, {0.80, 0.39}, {0.36, 0.83}};
  static const DPoint pen_cap[] = {
      {0.66, 0.15}, {0.75, 0.06}, {0.94, 0.25}, {0.85, 0.34}};
  /* pointing along +x from the origin, the tip cut at an angle */
  static const DPoint marker_tip[] = {
      {0.00, -0.02}, {0.14, -0.12}, {0.14, 0.12}, {0.00, 0.12}};
  static const DPoint marker_body[] = {
      {0.18, -0.16}, {0.70, -0.16}, {0.70, 0.16}, {0.18, 0.16}};

  switch (id) {
  case BTN_POINTER:
    fill_polygon(cr, pointer, LEN(pointer));
    break;
  case BTN_PEN:
    fill_polygon(cr, pen_tip, LEN(pen_tip));
    fill_polygon(cr, pen_body, LEN(pen_body));
    fill_polygon(cr, pen_cap, LEN(pen_cap));
    break;
  case BTN_HIGHLIGHTER:
    cairo_save(cr);
    /* the mark it leaves, ending at the tip */
    cairo_set_source_rgba(cr, 0.93, 0.93, 0.93, 0.45);
    cairo_rectangle(cr, 0.0, 0.70, 0.46, 0.26);
    cairo_fill(cr);
    cairo_restore(cr);
    cairo_save(cr);
    cairo_translate(cr, 0.40, 0.66);
    cairo_rotate(cr, -M_PI / 4);
    fill_polygon(cr, marker_tip, LEN(marker_tip));
    fill_polygon(cr, marker_body, LEN(marker_body));
    cairo_restore(cr);
    break;
  case BTN_LINE:
    cairo_set_line_width(cr, 0.12);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, 0.12, 0.88);
    cairo_line_to(cr, 0.88, 0.12);
    cairo_stroke(cr);
    break;
  case BTN_ARROW:
    draw_arrow(cr, (DPoint){0.1, 0.9}, (DPoint){0.92, 0.08}, 0.11);
    break;
  case BTN_BOX:
    draw_box(cr, (DPoint){0.08, 0.2}, (DPoint){0.92, 0.8}, 0.11);
    break;
  case BTN_THICKNESS:
    draw_thickness(cr, st.thickness);
    break;
  case BTN_SWATCH:
    draw_color_dot(cr, PALETTE[st.color]);
    break;
  case BTN_COPY:
  case BTN_NONE:
    break;
  default:
    if (id < BTN_COLOR_FIRST)
      draw_thickness(cr, (Thickness)(id - BTN_THICKNESS_FIRST));
    else
      draw_color_dot(cr, PALETTE[id - BTN_COLOR_FIRST]);
    break;
  }
}

static void draw_button(cairo_t *cr, const Button *b, ToolbarState st) {
  const double icon_margin = 6;
  IRect r = b->rect;
  draw_chip(cr, r, b->id == st.hover, button_selected(b->id, st));

  if (b->id == BTN_COPY) {
    draw_chip_text(cr, r, "Copy");
    return;
  }
  cairo_set_source_rgb(cr, 0.93, 0.93, 0.93);
  cairo_save(cr);
  cairo_translate(cr, r.x + icon_margin, r.y + icon_margin);
  cairo_scale(cr, r.w - 2 * icon_margin, r.h - 2 * icon_margin);
  draw_icon(cr, b->id, st);
  cairo_restore(cr);
}

void bars_draw(cairo_t *cr, const BarLayout *layout, ToolbarState state) {
  for (int i = 0; i < layout->count; i++) {
    const Bar *bar = &layout->bars[i];
    for (int j = 0; j < bar->count; j++)
      draw_button(cr, &bar->buttons[j], state);
  }
}
