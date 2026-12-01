#include "screenshot_linux_marks.h"

#include <math.h>
#include <stdlib.h>

const Rgb PALETTE[PALETTE_LEN] = {
    {0.90, 0.10, 0.14}, /* red */
    {1.00, 0.80, 0.00}, /* yellow */
    {0.15, 0.75, 0.25}, /* green */
    {0.10, 0.45, 0.95}, /* blue */
    {1.00, 1.00, 1.00}, /* white */
    {0.00, 0.00, 0.00}, /* black */
};

/* a mouse reports far more points than anyone can see */
static const double MIN_POINT_DISTANCE = 0.5;

/* `items` with room for one more of `size` bytes each, or NULL when out of
 * memory, leaving `items` and `*cap` as they were. */
static void *grow(void *items, size_t len, size_t *cap, size_t size) {
  if (len < *cap)
    return items;
  size_t next = *cap ? *cap * 2 : 16;
  void *p = realloc(items, next * size);
  if (p)
    *cap = next;
  return p;
}

bool mark_pen(Rgb color, DPoint at, Mark *out) {
  Mark m = {.kind = MARK_PEN, .color = color};
  DPoint *items = grow(NULL, 0, &m.u.pen.cap, sizeof *items);
  if (!items)
    return false;
  m.u.pen.items = items;
  m.u.pen.items[m.u.pen.len++] = at;
  *out = m;
  return true;
}

Mark mark_arrow(Rgb color, DPoint at) {
  return (Mark){.kind = MARK_ARROW, .color = color, .u.arrow = {at, at}};
}

void mark_clear(Mark *m) {
  if (m->kind == MARK_PEN)
    free(m->u.pen.items);
  *m = (Mark){0};
}

void mark_extend(Mark *m, DPoint at) {
  switch (m->kind) {
  case MARK_PEN: {
    PointList *p = &m->u.pen;
    DPoint last = p->items[p->len - 1];
    if (hypot(at.x - last.x, at.y - last.y) < MIN_POINT_DISTANCE)
      return;
    DPoint *items = grow(p->items, p->len, &p->cap, sizeof *items);
    /* out of memory: the stroke just stops growing */
    if (!items)
      return;
    p->items = items;
    p->items[p->len++] = at;
    break;
  }
  case MARK_ARROW:
    m->u.arrow.to = at;
    break;
  }
}

bool mark_is_visible(const Mark *m) {
  switch (m->kind) {
  case MARK_PEN:
    return true;
  case MARK_ARROW:
    return hypot(m->u.arrow.to.x - m->u.arrow.from.x,
                 m->u.arrow.to.y - m->u.arrow.from.y) >= 1;
  }
  return false;
}

void draw_arrow(cairo_t *cr, DPoint from, DPoint to, double width) {
  double dx = to.x - from.x, dy = to.y - from.y;
  double len = hypot(dx, dy);
  if (len <= 0)
    return;
  double ux = dx / len, uy = dy / len;
  /* short ones get a smaller head rather than one longer than themselves */
  double head = fmin(width * 4.5, len);
  double half = head * 0.55;
  double bx = to.x - ux * head, by = to.y - uy * head;

  cairo_set_line_width(cr, width);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  /* ends inside the head, so the round cap can't poke out of the tip */
  cairo_move_to(cr, from.x, from.y);
  cairo_line_to(cr, bx + ux * head * 0.3, by + uy * head * 0.3);
  cairo_stroke(cr);

  cairo_move_to(cr, to.x, to.y);
  cairo_line_to(cr, bx - uy * half, by + ux * half);
  cairo_line_to(cr, bx + uy * half, by - ux * half);
  cairo_close_path(cr);
  cairo_fill_preserve(cr);
  cairo_set_line_width(cr, width / 2);
  cairo_stroke(cr);
}

static void mark_draw(cairo_t *cr, const Mark *m, double shade) {
  cairo_set_source_rgb(cr, m->color.r * shade, m->color.g * shade,
                       m->color.b * shade);
  switch (m->kind) {
  case MARK_PEN: {
    const PointList *p = &m->u.pen;
    cairo_set_line_width(cr, STROKE_WIDTH);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    /* one that goes nowhere is a dot */
    cairo_move_to(cr, p->items[0].x, p->items[0].y);
    for (size_t i = 0; i < p->len; i++)
      cairo_line_to(cr, p->items[i].x, p->items[i].y);
    cairo_stroke(cr);
    break;
  }
  case MARK_ARROW:
    draw_arrow(cr, m->u.arrow.from, m->u.arrow.to, STROKE_WIDTH);
    break;
  }
}

void marks_draw(cairo_t *cr, const MarkList *list, double shade) {
  cairo_save(cr);
  for (size_t i = 0; i < list->len; i++)
    mark_draw(cr, &list->items[i], shade);
  cairo_restore(cr);
}

bool marks_push(MarkList *list, Mark m) {
  Mark *items = grow(list->items, list->len, &list->cap, sizeof *items);
  if (!items)
    return false;
  list->items = items;
  list->items[list->len++] = m;
  return true;
}

Mark *marks_last(MarkList *list) {
  return list->len ? &list->items[list->len - 1] : NULL;
}

bool marks_pop(MarkList *list, Mark *out) {
  if (list->len == 0)
    return false;
  *out = list->items[--list->len];
  return true;
}

void marks_clear(MarkList *list) {
  for (size_t i = 0; i < list->len; i++)
    mark_clear(&list->items[i]);
  free(list->items);
  *list = (MarkList){0};
}
