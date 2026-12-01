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

#define PALETTE_LEN 6
extern const Rgb PALETTE[PALETTE_LEN];

/* Width of every stroke, in logical pixels. */
#define STROKE_WIDTH 4.0

typedef struct {
  DPoint *items;
  size_t len, cap;
} PointList;

typedef enum { MARK_PEN, MARK_ARROW } MarkKind;

typedef struct {
  MarkKind kind;
  Rgb color;
  union {
    PointList pen; /* never empty */
    struct {
      DPoint from, to;
    } arrow;
  } u;
} Mark;

/* Oldest first. Moving a mark between lists moves its points with it. */
typedef struct {
  Mark *items;
  size_t len, cap;
} MarkList;

/* False when out of memory; nothing was created then. */
bool mark_pen(Rgb color, DPoint at, Mark *out);
Mark mark_arrow(Rgb color, DPoint at);
void mark_clear(Mark *m);

/* Follows the pointer: a new pen point, or the arrow's tip. */
void mark_extend(Mark *m, DPoint at);

/* A click without a drag leaves a dot with the pen, but an arrow needs a
 * direction. */
bool mark_is_visible(const Mark *m);

/* `shade` scales the color: an opaque mark under a black overlay of opacity
 * a is exactly its color times (1 - a). */
void marks_draw(cairo_t *cr, const MarkList *list, double shade);

/* Uses the current source. The head scales with `width`, so it also draws
 * the toolbar icon in unit space. */
void draw_arrow(cairo_t *cr, DPoint from, DPoint to, double width);

/* False when out of memory; the list is unchanged then and `m` still
 * belongs to the caller. */
bool marks_push(MarkList *list, Mark m);
Mark *marks_last(MarkList *list);
/* Hands the newest mark to the caller. False when the list is empty. */
bool marks_pop(MarkList *list, Mark *out);
void marks_clear(MarkList *list);
