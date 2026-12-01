/*
 * Linux: the buttons beside the selection (tools, colors, Copy) and the chip
 * look they share with the size label.
 */
#pragma once

#include "screenshot_linux_marks.h"
#include "screenshot_linux_rect.h"

#include <cairo.h>
#include <stdbool.h>

typedef enum { TOOL_POINTER, TOOL_PEN, TOOL_ARROW } Tool;

typedef enum {
  BTN_NONE = -1,
  BTN_POINTER = 0,
  BTN_PEN,
  BTN_ARROW,
  BTN_COLOR_FIRST,
  BTN_COPY = BTN_COLOR_FIRST + PALETTE_LEN,
} ButtonId;

/* What the buttons show as active. */
typedef struct {
  Tool tool;
  int color; /* index into PALETTE */
  ButtonId hover;
} ToolbarState;

#define BTN_SIZE 30
/* further out than the selection's handles, so those stay reachable */
#define BAR_MARGIN 10

#define BAR_MAX_BUTTONS PALETTE_LEN
#define MAX_BARS 3

typedef struct {
  ButtonId id;
  IRect rect;
} Button;

typedef struct {
  IRect frame;
  int count;
  Button buttons[BAR_MAX_BUTTONS];
} Bar;

/* The bars that are shown, in capture coordinates. */
typedef struct {
  int count;
  Bar bars[MAX_BARS];
} BarLayout;

/* Places the bars around `sel`, kept on `mon`: tools to the right, colors
 * above while a drawing tool is active, Copy below. Inside the selection
 * when the monitor has no room outside. */
void bars_layout(BarLayout *layout, IRect sel, IRect mon, Tool tool);
ButtonId bars_button_at(const BarLayout *layout, int x, int y);
/* Close enough to a bar that a click there was meant for it. */
bool bars_near(const BarLayout *layout, int x, int y);
void bars_draw(cairo_t *cr, const BarLayout *layout, ToolbarState state);

/* Width of a chip that holds just this text, at BTN_SIZE height. */
int chip_text_width(cairo_t *cr, const char *text);
void draw_chip(cairo_t *cr, IRect r, bool hovered, bool selected);
void draw_chip_text(cairo_t *cr, IRect r, const char *text);
