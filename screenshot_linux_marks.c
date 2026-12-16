#include "screenshot_linux_marks.h"

#include <math.h>
#include <stdlib.h>

const Rgb PALETTE[PALETTE_LEN] = {
    {0.92, 0.30, 0.29}, /* red */
    {0.94, 0.58, 0.17}, /* orange */
    {0.98, 0.79, 0.14}, /* yellow */
    {0.42, 0.69, 0.30}, /* green */
    {0.18, 0.53, 0.87}, /* blue */
    {0.75, 0.18, 0.87}, /* purple */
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

static bool is_path(MarkKind kind) {
  return kind == MARK_PEN || kind == MARK_HIGHLIGHT;
}

double mark_width(MarkKind kind, Thickness thickness) {
  static const double stroke[THICKNESS_LEN] = {3, 5, 7};
  static const double highlight[THICKNESS_LEN] = {10, 20, 30};
  return (kind == MARK_HIGHLIGHT ? highlight : stroke)[thickness];
}

bool mark_new(MarkKind kind, Rgb color, Thickness thickness, DPoint at,
              Mark *out) {
  Mark m = {.kind = kind, .color = color, .thickness = thickness};
  if (!is_path(kind)) {
    m.u.span.from = m.u.span.to = at;
    *out = m;
    return true;
  }
  DPoint *items = grow(NULL, 0, &m.u.path.cap, sizeof *items);
  if (!items)
    return false;
  m.u.path.items = items;
  m.u.path.items[m.u.path.len++] = at;
  *out = m;
  return true;
}

void mark_clear(Mark *m) {
  if (is_path(m->kind))
    free(m->u.path.items);
  *m = (Mark){0};
}

void mark_extend(Mark *m, DPoint at) {
  if (!is_path(m->kind)) {
    m->u.span.to = at;
    return;
  }
  PointList *p = &m->u.path;
  DPoint last = p->items[p->len - 1];
  if (hypot(at.x - last.x, at.y - last.y) < MIN_POINT_DISTANCE)
    return;
  DPoint *items = grow(p->items, p->len, &p->cap, sizeof *items);
  /* out of memory: the stroke just stops growing */
  if (!items)
    return;
  p->items = items;
  p->items[p->len++] = at;
}

bool mark_is_visible(const Mark *m) {
  if (is_path(m->kind))
    return true;
  double dx = m->u.span.to.x - m->u.span.from.x;
  double dy = m->u.span.to.y - m->u.span.from.y;
  if (m->kind == MARK_BOX)
    return fabs(dx) >= 1 && fabs(dy) >= 1;
  return hypot(dx, dy) >= 1;
}

/* An open head, like a hand drawn one: two arms meeting at a sharp tip,
 * long enough to read at a glance. */
void draw_arrow(cairo_t *cr, DPoint from, DPoint to, double width) {
  double dx = to.x - from.x, dy = to.y - from.y;
  double len = hypot(dx, dy);
  if (len <= 0)
    return;
  double ux = dx / len, uy = dy / len;
  /* the miter of a 60 degree tip reaches one width past its corner */
  double tx = to.x - ux * width, ty = to.y - uy * width;
  /* short ones get a smaller head rather than one longer than themselves */
  double arm = fmin(width * 5, len);
  double back = arm * cos(M_PI / 6), side = arm * sin(M_PI / 6);
  double bx = tx - ux * back, by = ty - uy * back;

  cairo_set_line_width(cr, width);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
  /* starts half a width in so the round cap ends at `from`, and stops short
   * of the tip so it can't blunt it */
  double shaft = len - width * 2.5;
  if (shaft > 0) {
    cairo_move_to(cr, from.x + ux * width / 2, from.y + uy * width / 2);
    cairo_line_to(cr, from.x + ux * (width / 2 + shaft),
                  from.y + uy * (width / 2 + shaft));
  }
  cairo_move_to(cr, bx - uy * side, by + ux * side);
  cairo_line_to(cr, tx, ty);
  cairo_line_to(cr, bx + uy * side, by - ux * side);
  cairo_stroke(cr);
}

void draw_box(cairo_t *cr, DPoint from, DPoint to, double width) {
  double x = fmin(from.x, to.x), y = fmin(from.y, to.y);
  double w = fabs(to.x - from.x), h = fabs(to.y - from.y);
  double r = fmin(width * 2.4, fmin(w, h) / 2);
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
  cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
  cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
  cairo_close_path(cr);
  cairo_set_line_width(cr, width);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_stroke(cr);
}

static void draw_path(cairo_t *cr, const PointList *p, double width) {
  cairo_set_line_width(cr, width);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  /* one that goes nowhere is a dot */
  cairo_move_to(cr, p->items[0].x, p->items[0].y);
  for (size_t i = 0; i < p->len; i++)
    cairo_line_to(cr, p->items[i].x, p->items[i].y);
  /* one stroke for the whole path, so a translucent one doesn't darken
   * where it crosses itself */
  cairo_stroke(cr);
}

static void mark_draw(cairo_t *cr, const Mark *m, double shade) {
  double alpha = m->kind == MARK_HIGHLIGHT ? HIGHLIGHT_ALPHA : 1;
  cairo_set_source_rgba(cr, m->color.r * shade, m->color.g * shade,
                        m->color.b * shade, alpha);
  double width = mark_width(m->kind, m->thickness);
  switch (m->kind) {
  case MARK_PEN:
  case MARK_HIGHLIGHT:
    draw_path(cr, &m->u.path, width);
    break;
  case MARK_LINE:
    cairo_set_line_width(cr, width);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, m->u.span.from.x, m->u.span.from.y);
    cairo_line_to(cr, m->u.span.to.x, m->u.span.to.y);
    cairo_stroke(cr);
    break;
  case MARK_ARROW:
    draw_arrow(cr, m->u.span.from, m->u.span.to, width);
    break;
  case MARK_BOX:
    draw_box(cr, m->u.span.from, m->u.span.to, width);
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
