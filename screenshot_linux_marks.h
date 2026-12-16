/* Linux: what gets drawn onto a screenshot, in capture coordinates. */
#pragma once

#include <cairo.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
  double x, y;
} DPoint;

typedef struct {
  double r, g, b;
} Rgb;

#define PALETTE_LEN 8
extern const Rgb PALETTE[PALETTE_LEN];

#define HIGHLIGHT_ALPHA 0.4

typedef enum { THICKNESS_SMALL, THICKNESS_MEDIUM, THICKNESS_LARGE } Thickness;
#define THICKNESS_LEN 3

typedef struct {
  DPoint *items;
  size_t len, cap;
} PointList;

/* Pen and highlighter follow the pointer; the others span from where the
 * drag started to where it is. */
typedef enum {
  MARK_PEN,
  MARK_HIGHLIGHT,
  MARK_LINE,
  MARK_ARROW,
  MARK_BOX,
} MarkKind;

typedef struct {
  MarkKind kind;
  Rgb color;
  Thickness thickness;
  union {
    PointList path; /* MARK_PEN, MARK_HIGHLIGHT; never empty */
    struct {
      DPoint from, to;
    } span; /* MARK_LINE, MARK_ARROW, MARK_BOX */
  } u;
} Mark;

/* Oldest first. Moving a mark between lists moves its points with it. */
typedef struct {
  Mark *items;
  size_t len, cap;
} MarkList;

/* Its stroke width in logical pixels; the highlighter's is wider. */
double mark_width(MarkKind kind, Thickness thickness);

/* A mark of `kind` started at `at`. False when out of memory; nothing was
 * created then. */
bool mark_new(MarkKind kind, Rgb color, Thickness thickness, DPoint at,
              Mark *out);
void mark_clear(Mark *m);

/* Follows the pointer: a new point on a path, or the far end of a span. */
void mark_extend(Mark *m, DPoint at);

/* A click without a drag leaves a dot with the pen or highlighter, but the
 * others need a direction or an area. */
bool mark_is_visible(const Mark *m);

/* `shade` scales the color: a mark of opacity o under a black overlay of
 * opacity a is exactly its color times (1 - a) at opacity o over the dimmed
 * capture. */
void marks_draw(cairo_t *cr, const MarkList *list, double shade);

/* Use the current source. They scale with `width`, so they also draw the
 * toolbar icons in unit space. */
void draw_arrow(cairo_t *cr, DPoint from, DPoint to, double width);
void draw_box(cairo_t *cr, DPoint from, DPoint to, double width);

/* False when out of memory; the list is unchanged then and `m` still
 * belongs to the caller. */
bool marks_push(MarkList *list, Mark m);
Mark *marks_last(MarkList *list);
/* Hands the newest mark to the caller. False when the list is empty. */
bool marks_pop(MarkList *list, Mark *out);
void marks_clear(MarkList *list);
