/*
 * Linux (Wayland): region screenshot overlay. Captures every monitor
 * straight from the compositor (ext-image-copy-capture-v1), then shows a
 * region selector with drawing tools on layer-shell surfaces pinned to each
 * output. A plain Wayland client with cairo: no toolkit, so it starts in
 * about a millisecond and nothing needs to stay running between screenshots.
 */
#define _GNU_SOURCE
#include "screenshot_linux_capture.h"
#include "screenshot_linux_marks.h"
#include "screenshot_linux_rect.h"
#include "screenshot_linux_toolbar.h"

#include "cursor-shape-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define MAX_SCREENS 16

static const double OVERLAY_ALPHA = 0.45;
static const int HANDLE_SIZE = 3;
static const int BORDER_WIDTH = 2;
static const int MIN_SEL_SIZE = 2;

/* ---- types ---- */

typedef enum {
  HT_NONE = -1,
  HT_TL = 0,
  HT_T,
  HT_TR,
  HT_L,
  HT_R,
  HT_BL,
  HT_B,
  HT_BR
} HandleId;

typedef struct {
  int x1, y1, x2, y2;
} SelRect;

typedef enum {
  DRAG_NONE,
  DRAG_SELECTING,
  DRAG_RESIZING,
  DRAG_MOVING,
  /* the last mark is still following the pointer */
  DRAG_DRAWING
} DragMode;

/* A buffer of one screen's surface; the compositor holds it until release. */
typedef struct {
  struct wl_buffer *buffer;
  cairo_surface_t *cairo;
  void *pixels;
  size_t size;
  bool busy;
} Buffer;

/* A monitor and the overlay surface pinned to it. */
typedef struct {
  struct wl_output *output;
  struct zxdg_output_v1 *xdg_output;
  IRect geom; /* logical, in desktop coordinates */

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer;
  int width, height; /* as configured */
  bool configured;
  Buffer buffers[2];
  bool frame_pending; /* the compositor hasn't asked for the next frame */
  bool dirty;         /* what's shown is out of date */
} Screen;

/* What the user is doing in the overlay, in capture coordinates (the
 * desktop's logical layout, shifted so its top left is 0,0). */
typedef struct {
  bool have_sel;
  DragMode drag;
  SelRect sel, resize_anchor;
  int drag_sx, drag_sy;
  int move_off_x, move_off_y;
  HandleId active_handle;

  Tool tool;
  Thickness thickness;
  int color; /* index into PALETTE */
  Popover popover;
  MarkList marks;
  MarkList undone; /* the last one is redone first */
  ButtonId hover;
} Overlay;

typedef struct {
  struct wl_display *display;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct zwlr_layer_shell_v1 *layer_shell;
  struct zxdg_output_manager_v1 *xdg_outputs;
  struct wp_cursor_shape_manager_v1 *cursor_shapes;
  struct ext_output_image_capture_source_manager_v1 *capture_sources;
  struct ext_image_copy_capture_manager_v1 *copier;
  struct wl_seat *seat;

  struct wl_pointer *pointer;
  struct wp_cursor_shape_device_v1 *cursor;
  Screen *pointer_screen;
  uint32_t pointer_serial;
  uint32_t cursor_shape; /* 0 until one is set for this enter */
  DPoint pointer_pos;    /* capture coordinates */

  struct wl_keyboard *keyboard;
  struct xkb_context *xkb;
  struct xkb_keymap *keymap;
  struct xkb_state *xkb_state;

  Screen screens[MAX_SCREENS];
  int screen_count;
  IRect virt; /* union of all screens */

  DesktopCapture capture;
  bool captured;
  Overlay ov;

  bool running;
  int exit_code;
} App;

static App app;

static void quit(int code) {
  app.running = false;
  app.exit_code = code;
}

/* ---- selection geometry ---- */

static IRect sel_to_irect(SelRect s) {
  IRect r;
  r.x = MIN(s.x1, s.x2);
  r.y = MIN(s.y1, s.y2);
  r.w = MAX(s.x1, s.x2) - r.x;
  r.h = MAX(s.y1, s.y2) - r.y;
  return r;
}

/* Capture coordinates of the screen's top left. */
static int screen_off_x(const Screen *s) { return s->geom.x - app.virt.x; }
static int screen_off_y(const Screen *s) { return s->geom.y - app.virt.y; }

/* The monitor holding the selection's center, in capture coordinates. */
static IRect selection_monitor(IRect sel) {
  int cx = sel.x + sel.w / 2, cy = sel.y + sel.h / 2;
  for (int i = 0; i < app.screen_count; i++) {
    const Screen *s = &app.screens[i];
    IRect r = {screen_off_x(s), screen_off_y(s), s->geom.w, s->geom.h};
    if (rect_contains(r, cx, cy))
      return r;
  }
  if (app.screen_count > 0) {
    const Screen *s = &app.screens[0];
    return (IRect){screen_off_x(s), screen_off_y(s), s->geom.w, s->geom.h};
  }
  return (IRect){0, 0, app.virt.w, app.virt.h};
}

static void get_handle_centers(const SelRect *s, int px[8], int py[8]) {
  int l = MIN(s->x1, s->x2), r = MAX(s->x1, s->x2);
  int t = MIN(s->y1, s->y2), b = MAX(s->y1, s->y2);
  int cx = (l + r) / 2, cy = (t + b) / 2;
  px[HT_TL] = l;
  py[HT_TL] = t;
  px[HT_T] = cx;
  py[HT_T] = t;
  px[HT_TR] = r;
  py[HT_TR] = t;
  px[HT_L] = l;
  py[HT_L] = cy;
  px[HT_R] = r;
  py[HT_R] = cy;
  px[HT_BL] = l;
  py[HT_BL] = b;
  px[HT_B] = cx;
  py[HT_B] = b;
  px[HT_BR] = r;
  py[HT_BR] = b;
}

static bool hit_in_rect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static HandleId hit_test(const SelRect *s, int x, int y) {
  IRect n = sel_to_irect(*s);
  if (n.w < 1 || n.h < 1)
    return HT_NONE;
  int px[8], py[8];
  get_handle_centers(s, px, py);
  const int hs = HANDLE_SIZE;
  for (int i = 0; i < 8; i++) {
    if (hit_in_rect(x, y, px[i] - hs, py[i] - hs, hs * 2, hs * 2))
      return (HandleId)i;
  }
  const int edge = HANDLE_SIZE + 2;
  int l = n.x, r = n.x + n.w, t = n.y, b = n.y + n.h;
  if (hit_in_rect(x, y, l + edge, t - edge, (r - l) - 2 * edge, 2 * edge))
    return HT_T;
  if (hit_in_rect(x, y, l + edge, b - edge, (r - l) - 2 * edge, 2 * edge))
    return HT_B;
  if (hit_in_rect(x, y, l - edge, t + edge, 2 * edge, (b - t) - 2 * edge))
    return HT_L;
  if (hit_in_rect(x, y, r - edge, t + edge, 2 * edge, (b - t) - 2 * edge))
    return HT_R;
  return HT_NONE;
}

static bool pt_in_sel(const SelRect *s, int x, int y) {
  return rect_contains(sel_to_irect(*s), x, y);
}

static HandleId swap_h(HandleId h) {
  switch (h) {
  case HT_L:
    return HT_R;
  case HT_R:
    return HT_L;
  case HT_TL:
    return HT_TR;
  case HT_TR:
    return HT_TL;
  case HT_BL:
    return HT_BR;
  case HT_BR:
    return HT_BL;
  default:
    return h;
  }
}

static HandleId swap_v(HandleId h) {
  switch (h) {
  case HT_T:
    return HT_B;
  case HT_B:
    return HT_T;
  case HT_TL:
    return HT_BL;
  case HT_BL:
    return HT_TL;
  case HT_TR:
    return HT_BR;
  case HT_BR:
    return HT_TR;
  default:
    return h;
  }
}

/* Resizes from `anchor`; handles flip when dragged across the other side. */
static void resize_robust(HandleId *h_io, int px, int py, SelRect *anchor,
                          SelRect *out_sel) {
  HandleId h = *h_io;
  int L = MIN(anchor->x1, anchor->x2), R = MAX(anchor->x1, anchor->x2);
  int T = MIN(anchor->y1, anchor->y2), B = MAX(anchor->y1, anchor->y2);

  if (h == HT_R || h == HT_TR || h == HT_BR) {
    if (px < L) {
      R = L;
      h = swap_h(h);
      anchor->x1 = anchor->x2 = R;
    } else {
      R = (px < L + MIN_SEL_SIZE) ? (L + MIN_SEL_SIZE) : px;
    }
  } else if (h == HT_L || h == HT_TL || h == HT_BL) {
    if (px > R) {
      L = R;
      h = swap_h(h);
      anchor->x1 = anchor->x2 = L;
    } else {
      L = (px > R - MIN_SEL_SIZE) ? (R - MIN_SEL_SIZE) : px;
    }
  }

  if (h == HT_B || h == HT_BL || h == HT_BR) {
    if (py < T) {
      B = T;
      h = swap_v(h);
      anchor->y1 = anchor->y2 = B;
    } else {
      B = (py < T + MIN_SEL_SIZE) ? (T + MIN_SEL_SIZE) : py;
    }
  } else if (h == HT_T || h == HT_TL || h == HT_TR) {
    if (py > B) {
      T = B;
      h = swap_v(h);
      anchor->y1 = anchor->y2 = T;
    } else {
      T = (py > B - MIN_SEL_SIZE) ? (B - MIN_SEL_SIZE) : py;
    }
  }

  out_sel->x1 = L;
  out_sel->x2 = R;
  out_sel->y1 = T;
  out_sel->y2 = B;
  *h_io = h;
}

/* ---- toolbars ---- */

/* Hidden while the selection changes, they would only be in the way. */
static void current_bars(BarLayout *layout) {
  layout->count = 0;
  const Overlay *ov = &app.ov;
  if (!ov->have_sel || (ov->drag != DRAG_NONE && ov->drag != DRAG_DRAWING))
    return;
  IRect n = sel_to_irect(ov->sel);
  if (n.w < MIN_SEL_SIZE || n.h < MIN_SEL_SIZE)
    return;
  bars_layout(layout, n, selection_monitor(n), ov->popover);
}

static ToolbarState toolbar_state(void) {
  return (ToolbarState){app.ov.tool, app.ov.thickness, app.ov.color,
                        app.ov.popover, app.ov.hover};
}

/* ---- buffers and frames ---- */

static void buffer_release(void *data, struct wl_buffer *buffer);
static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void buffer_clear(Buffer *b) {
  if (b->cairo)
    cairo_surface_destroy(b->cairo);
  if (b->buffer)
    wl_buffer_destroy(b->buffer);
  if (b->pixels)
    munmap(b->pixels, b->size);
  *b = (Buffer){0};
}

static bool buffer_init(Buffer *b, int width, int height) {
  int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
  if (stride <= 0 || height <= 0)
    return false;
  size_t size = (size_t)stride * (size_t)height;
  int fd = memfd_create("screenshot-frame", MFD_CLOEXEC);
  if (fd < 0)
    return false;
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return false;
  }
  void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(app.shm, fd, (int32_t)size);
  b->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
                                        WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  b->pixels = pixels;
  b->size = size;
  b->cairo = cairo_image_surface_create_for_data(pixels, CAIRO_FORMAT_ARGB32,
                                                 width, height, stride);
  wl_buffer_add_listener(b->buffer, &buffer_listener, b);
  return true;
}

/* A buffer the compositor isn't reading, made on first use. */
static Buffer *screen_free_buffer(Screen *s) {
  for (int i = 0; i < 2; i++) {
    Buffer *b = &s->buffers[i];
    if (!b->buffer) {
      if (!buffer_init(b, s->width, s->height)) {
        fprintf(stderr,
                "screenshot: allocating a %dx%d frame buffer failed: %s\n",
                s->width, s->height, strerror(errno));
        buffer_clear(b);
        return NULL;
      }
      return b;
    }
    if (!b->busy)
      return b;
  }
  return NULL;
}

static void paint_screen(cairo_t *cr, const Screen *s);
static void screen_render(Screen *s);

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)time;
  wl_callback_destroy(cb);
  Screen *s = data;
  s->frame_pending = false;
  if (s->dirty)
    screen_render(s);
}

static const struct wl_callback_listener frame_listener = {frame_done};

/* Draws now, or as soon as the compositor wants the next frame; motion
 * between frames only marks it dirty. */
static void screen_render(Screen *s) {
  s->dirty = true;
  if (!app.captured || !s->configured || s->frame_pending)
    return;
  Buffer *b = screen_free_buffer(s);
  if (!b)
    return; /* drawn again once one is released */
  cairo_t *cr = cairo_create(b->cairo);
  paint_screen(cr, s);
  cairo_destroy(cr);
  cairo_surface_flush(b->cairo);

  wl_surface_attach(s->surface, b->buffer, 0, 0);
  wl_surface_damage_buffer(s->surface, 0, 0, s->width, s->height);
  struct wl_callback *cb = wl_surface_frame(s->surface);
  wl_callback_add_listener(cb, &frame_listener, s);
  wl_surface_commit(s->surface);
  b->busy = true;
  s->frame_pending = true;
  s->dirty = false;
}

static void buffer_release(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  Buffer *b = data;
  b->busy = false;
  for (int i = 0; i < app.screen_count; i++) {
    Screen *s = &app.screens[i];
    if (s->dirty && (b == &s->buffers[0] || b == &s->buffers[1]))
      screen_render(s);
  }
}

static void redraw_all(void) {
  for (int i = 0; i < app.screen_count; i++)
    screen_render(&app.screens[i]);
}

/* ---- painting ---- */

static void paint_size_label(cairo_t *cr, IRect n, int off_x, int off_y) {
  char buf[64];
  snprintf(buf, sizeof buf, "%dx%d", n.w, n.h);
  const int outside = BAR_MARGIN;
  int box_w = chip_text_width(cr, buf), box_h = BTN_SIZE;
  IRect mon = selection_monitor(n);
  int mon_r = mon.x + mon.w, mon_b = mon.y + mon.h;
  int gbx = n.x - outside - box_w, gby = n.y;
  if (gbx < mon.x) {
    gbx = n.x;
    gby = n.y - outside - box_h;
  }
  if (gby < mon.y) {
    gbx = n.x + outside;
    gby = n.y + outside;
  }
  if (gbx + box_w > mon_r)
    gbx = MAX(mon.x, mon_r - box_w);
  if (gby + box_h > mon_b)
    gby = MAX(mon.y, mon_b - box_h);
  IRect label = {gbx - off_x, gby - off_y, box_w, box_h};
  draw_chip(cr, label, false, false);
  draw_chip_text(cr, label, buf);
}

static void paint_screen(cairo_t *cr, const Screen *s) {
  const Overlay *ov = &app.ov;
  int width = s->width, height = s->height;
  int off_x = screen_off_x(s), off_y = screen_off_y(s);

  /* What's outside the selection, drawings included, isn't in the result,
   * so it's darkened: a plain copy of the pre-darkened capture, which is
   * far cheaper than blending a dark layer over the screen every frame. */
  IRect n = sel_to_irect(ov->sel);
  int lx = n.x - off_x;
  int ly = n.y - off_y;
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface(cr, app.capture.dimmed, -off_x, -off_y);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  cairo_save(cr);
  if (ov->have_sel) {
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_rectangle(cr, 0, 0, width, height);
    cairo_rectangle(cr, lx, ly, n.w, n.h);
    cairo_clip(cr);
  }
  cairo_translate(cr, -off_x, -off_y);
  marks_draw(cr, &ov->marks, 1 - OVERLAY_ALPHA);
  cairo_restore(cr);

  if (!ov->have_sel)
    return;

  cairo_save(cr);
  cairo_rectangle(cr, lx, ly, n.w, n.h);
  cairo_clip(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface(cr, app.capture.bright, -off_x, -off_y);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
  cairo_translate(cr, -off_x, -off_y);
  marks_draw(cr, &ov->marks, 1);
  cairo_restore(cr);

  cairo_set_source_rgba(cr, 1, 1, 1, 1);
  cairo_set_line_width(cr, BORDER_WIDTH);
  cairo_rectangle(cr, lx + 0.5, ly + 0.5, n.w - 1, n.h - 1);
  cairo_stroke(cr);

  int px[8], py[8];
  get_handle_centers(&ov->sel, px, py);
  cairo_set_source_rgb(cr, 0, 0, 0);
  for (int i = 0; i < 8; i++) {
    cairo_rectangle(cr, px[i] - off_x - HANDLE_SIZE,
                    py[i] - off_y - HANDLE_SIZE, HANDLE_SIZE * 2,
                    HANDLE_SIZE * 2);
    cairo_fill(cr);
  }
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_set_line_width(cr, 1);
  for (int i = 0; i < 8; i++) {
    cairo_rectangle(cr, px[i] - off_x - HANDLE_SIZE + 0.5,
                    py[i] - off_y - HANDLE_SIZE + 0.5, HANDLE_SIZE * 2 - 1,
                    HANDLE_SIZE * 2 - 1);
    cairo_stroke(cr);
  }

  paint_size_label(cr, n, off_x, off_y);

  BarLayout bars;
  current_bars(&bars);
  cairo_save(cr);
  cairo_translate(cr, -off_x, -off_y);
  bars_draw(cr, &bars, toolbar_state());
  cairo_restore(cr);
}

/* ---- export ---- */

typedef struct {
  unsigned char *data;
  size_t len, cap;
} ByteBuf;

static cairo_status_t append_png_chunk(void *closure, const unsigned char *data,
                                       unsigned int length) {
  ByteBuf *b = closure;
  if (b->len + length > b->cap) {
    size_t cap = b->cap ? b->cap : (size_t)1 << 20;
    while (cap < b->len + length)
      cap *= 2;
    unsigned char *p = realloc(b->data, cap);
    if (!p)
      return CAIRO_STATUS_NO_MEMORY;
    b->data = p;
    b->cap = cap;
  }
  memcpy(b->data + b->len, data, length);
  b->len += length;
  return CAIRO_STATUS_SUCCESS;
}

/* The capture with what was drawn on it, cropped to a region inside it. */
static bool encode_region_png(IRect n, ByteBuf *png) {
  cairo_surface_t *out =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, n.w, n.h);
  cairo_status_t st = cairo_surface_status(out);
  if (st == CAIRO_STATUS_SUCCESS) {
    cairo_t *cr = cairo_create(out);
    cairo_set_source_surface(cr, app.capture.bright, -n.x, -n.y);
    cairo_paint(cr);
    cairo_translate(cr, -n.x, -n.y);
    marks_draw(cr, &app.ov.marks, 1);
    st = cairo_status(cr);
    cairo_destroy(cr);
  }
  *png = (ByteBuf){0};
  if (st == CAIRO_STATUS_SUCCESS)
    st = cairo_surface_write_to_png_stream(out, append_png_chunk, png);
  cairo_surface_destroy(out);
  if (st != CAIRO_STATUS_SUCCESS) {
    fprintf(stderr,
            "screenshot: rendering the %dx%d selection to png failed: %s; "
            "nothing was copied, the overlay stays open\n",
            n.w, n.h, cairo_status_to_string(st));
    free(png->data);
    *png = (ByteBuf){0};
    return false;
  }
  return true;
}

/* Hands the image to wl-copy, which stays behind to serve the clipboard
 * after this process exits. */
static bool copy_png_to_clipboard(const ByteBuf *png) {
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) < 0) {
    fprintf(stderr, "screenshot: making a pipe for wl-copy failed: %s\n",
            strerror(errno));
    return false;
  }
  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "screenshot: starting wl-copy failed: %s\n",
            strerror(errno));
    close(pipefd[0]);
    close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    dup2(pipefd[0], STDIN_FILENO);
    char *argv[] = {"wl-copy", "--type", "image/png", NULL};
    execvp(argv[0], argv);
    fprintf(stderr,
            "screenshot: running wl-copy failed: %s; is wl-clipboard "
            "installed?\n",
            strerror(errno));
    _exit(127);
  }
  close(pipefd[0]);
  bool wrote = true;
  for (size_t off = 0; off < png->len;) {
    ssize_t n = write(pipefd[1], png->data + off, png->len - off);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      fprintf(stderr, "screenshot: sending the image to wl-copy failed: %s\n",
              strerror(errno));
      wrote = false;
      break;
    }
    off += (size_t)n;
  }
  close(pipefd[1]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    ;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr,
            "screenshot: wl-copy failed (status %d); the clipboard was not "
            "changed, the overlay stays open\n",
            WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return false;
  }
  return wrote;
}

static bool copy_selection_to_clipboard(void) {
  if (!app.ov.have_sel)
    return false;
  IRect n = sel_to_irect(app.ov.sel);
  if (n.x < 0) {
    n.w += n.x;
    n.x = 0;
  }
  if (n.y < 0) {
    n.h += n.y;
    n.y = 0;
  }
  if (n.x + n.w > app.virt.w)
    n.w = app.virt.w - n.x;
  if (n.y + n.h > app.virt.h)
    n.h = app.virt.h - n.y;
  if (n.w <= 0 || n.h <= 0)
    return false;

  ByteBuf png;
  if (!encode_region_png(n, &png))
    return false;
  bool ok = copy_png_to_clipboard(&png);
  free(png.data);
  return ok;
}

static void finish_with_copy(void) {
  if (copy_selection_to_clipboard())
    quit(0);
}

/* ---- drawing ---- */

/* What a drawing tool draws; false for the pointer. */
static bool tool_mark_kind(Tool tool, MarkKind *out) {
  switch (tool) {
  case TOOL_POINTER:
    return false;
  case TOOL_PEN:
    *out = MARK_PEN;
    return true;
  case TOOL_HIGHLIGHTER:
    *out = MARK_HIGHLIGHT;
    return true;
  case TOOL_LINE:
    *out = MARK_LINE;
    return true;
  case TOOL_ARROW:
    *out = MARK_ARROW;
    return true;
  case TOOL_BOX:
    *out = MARK_BOX;
    return true;
  }
  return false;
}

static void drawing_begin(DPoint at) {
  MarkKind kind;
  Mark m;
  if (!tool_mark_kind(app.ov.tool, &kind) ||
      !mark_new(kind, PALETTE[app.ov.color], app.ov.thickness, at, &m))
    return;
  if (!marks_push(&app.ov.marks, m)) {
    mark_clear(&m);
    return;
  }
  app.ov.drag = DRAG_DRAWING;
}

static void drawing_end(void) {
  if (app.ov.drag != DRAG_DRAWING)
    return;
  app.ov.drag = DRAG_NONE;
  Mark *last = marks_last(&app.ov.marks);
  if (last && !mark_is_visible(last)) {
    Mark m;
    if (marks_pop(&app.ov.marks, &m))
      mark_clear(&m);
    return;
  }
  marks_clear(&app.ov.undone);
}

static void drawing_cancel(void) {
  if (app.ov.drag != DRAG_DRAWING)
    return;
  app.ov.drag = DRAG_NONE;
  Mark m;
  if (marks_pop(&app.ov.marks, &m))
    mark_clear(&m);
}

/* Moves the newest mark of one list onto the other. */
static void marks_shift(MarkList *from, MarkList *to) {
  Mark m;
  if (app.ov.drag == DRAG_DRAWING || !marks_pop(from, &m))
    return;
  if (!marks_push(to, m))
    marks_push(from, m); /* out of memory: it stays where it was */
}

/* ---- cursor ---- */

static void set_cursor(uint32_t shape) {
  if (!app.cursor || !app.pointer_screen || app.cursor_shape == shape)
    return;
  wp_cursor_shape_device_v1_set_shape(app.cursor, app.pointer_serial, shape);
  app.cursor_shape = shape;
}

static uint32_t cursor_for_handle(HandleId h) {
  switch (h) {
  case HT_T:
  case HT_B:
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
  case HT_L:
  case HT_R:
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
  case HT_TL:
  case HT_BR:
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
  case HT_TR:
  case HT_BL:
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
  default:
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
  }
}

static void update_hover_and_cursor(int gx, int gy) {
  BarLayout bars;
  current_bars(&bars);
  ButtonId hover = bars_button_at(&bars, gx, gy);
  if (hover != app.ov.hover) {
    app.ov.hover = hover;
    redraw_all();
  }

  if (hover != BTN_NONE) {
    set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
  } else if (bars_near(&bars, gx, gy)) {
    set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  } else if (app.ov.tool != TOOL_POINTER || !app.ov.have_sel) {
    set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
  } else {
    HandleId h = hit_test(&app.ov.sel, gx, gy);
    set_cursor(h != HT_NONE ? cursor_for_handle(h)
               : pt_in_sel(&app.ov.sel, gx, gy)
                   ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE
                   : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
  }
}

/* ---- input: actions ---- */

static void select_tool(Tool tool) {
  app.ov.tool = tool;
  redraw_all();
}

static void press_button(ButtonId id) {
  /* popovers close on any choice; their own button toggles them */
  Popover was_open = app.ov.popover;
  app.ov.popover = POPOVER_NONE;
  switch (id) {
  case BTN_NONE:
    return;
  case BTN_POINTER:
    select_tool(TOOL_POINTER);
    return;
  case BTN_PEN:
    select_tool(TOOL_PEN);
    return;
  case BTN_HIGHLIGHTER:
    select_tool(TOOL_HIGHLIGHTER);
    return;
  case BTN_LINE:
    select_tool(TOOL_LINE);
    return;
  case BTN_ARROW:
    select_tool(TOOL_ARROW);
    return;
  case BTN_BOX:
    select_tool(TOOL_BOX);
    return;
  case BTN_THICKNESS:
    if (was_open != POPOVER_THICKNESS)
      app.ov.popover = POPOVER_THICKNESS;
    redraw_all();
    return;
  case BTN_SWATCH:
    if (was_open != POPOVER_COLORS)
      app.ov.popover = POPOVER_COLORS;
    redraw_all();
    return;
  case BTN_COPY:
    finish_with_copy();
    return;
  default:
    if (id >= BTN_THICKNESS_FIRST && id < BTN_COLOR_FIRST)
      app.ov.thickness = (Thickness)(id - BTN_THICKNESS_FIRST);
    else if (id >= BTN_COLOR_FIRST && id < BTN_COLOR_FIRST + PALETTE_LEN)
      app.ov.color = id - BTN_COLOR_FIRST;
    redraw_all();
    return;
  }
}

static void on_left_press(DPoint p) {
  Overlay *ov = &app.ov;
  int gx = (int)p.x, gy = (int)p.y;

  BarLayout bars;
  current_bars(&bars);
  ButtonId hit = bars_button_at(&bars, gx, gy);
  if (hit != BTN_NONE) {
    press_button(hit);
    return;
  }
  if (bars_near(&bars, gx, gy))
    return;
  /* a click away from an open popover only closes it */
  if (ov->popover != POPOVER_NONE) {
    ov->popover = POPOVER_NONE;
    redraw_all();
    return;
  }

  if (ov->tool != TOOL_POINTER) {
    drawing_begin(p);
    redraw_all();
    return;
  }

  SelRect *sr = &ov->sel;
  if (ov->have_sel) {
    HandleId h = hit_test(sr, gx, gy);
    if (h != HT_NONE) {
      ov->drag = DRAG_RESIZING;
      ov->active_handle = h;
      ov->resize_anchor = *sr;
      redraw_all();
      return;
    }
    if (pt_in_sel(sr, gx, gy)) {
      ov->drag = DRAG_MOVING;
      IRect n = sel_to_irect(*sr);
      ov->move_off_x = gx - n.x;
      ov->move_off_y = gy - n.y;
      redraw_all();
      return;
    }
  }

  ov->drag = DRAG_SELECTING;
  ov->have_sel = true;
  ov->drag_sx = gx;
  ov->drag_sy = gy;
  sr->x1 = sr->x2 = gx;
  sr->y1 = sr->y2 = gy;
  redraw_all();
}

static void on_left_release(void) {
  drawing_end();
  app.ov.drag = DRAG_NONE;
  redraw_all();
}

static void on_right_press(void) {
  if (app.ov.drag == DRAG_DRAWING) {
    drawing_cancel();
    redraw_all();
    return;
  }
  quit(0);
}

static void on_motion(DPoint p) {
  Overlay *ov = &app.ov;
  int gx = (int)p.x, gy = (int)p.y;
  SelRect *sr = &ov->sel;
  int cw = app.virt.w, ch = app.virt.h;

  switch (ov->drag) {
  case DRAG_DRAWING: {
    Mark *m = marks_last(&ov->marks);
    if (m)
      mark_extend(m, p);
    redraw_all();
    return;
  }
  case DRAG_SELECTING:
    sr->x1 = ov->drag_sx;
    sr->y1 = ov->drag_sy;
    sr->x2 = CLAMP(gx, 0, cw);
    sr->y2 = CLAMP(gy, 0, ch);
    redraw_all();
    return;
  case DRAG_RESIZING: {
    SelRect tmp = *sr;
    HandleId h = ov->active_handle;
    resize_robust(&h, gx, gy, &ov->resize_anchor, &tmp);
    ov->active_handle = h;
    *sr = tmp;
    sr->x1 = MAX(sr->x1, 0);
    sr->y1 = MAX(sr->y1, 0);
    sr->x2 = MIN(sr->x2, cw);
    sr->y2 = MIN(sr->y2, ch);
    redraw_all();
    return;
  }
  case DRAG_MOVING: {
    IRect n = sel_to_irect(*sr);
    int nl = CLAMP(gx - ov->move_off_x, 0, cw - n.w);
    int nt = CLAMP(gy - ov->move_off_y, 0, ch - n.h);
    sr->x1 = nl;
    sr->y1 = nt;
    sr->x2 = nl + n.w;
    sr->y2 = nt + n.h;
    redraw_all();
    return;
  }
  case DRAG_NONE:
    update_hover_and_cursor(gx, gy);
    return;
  }
}

static void on_key(xkb_keysym_t sym) {
  bool ctrl = xkb_state_mod_name_is_active(app.xkb_state, XKB_MOD_NAME_CTRL,
                                           XKB_STATE_MODS_EFFECTIVE) > 0;
  bool shift = xkb_state_mod_name_is_active(app.xkb_state, XKB_MOD_NAME_SHIFT,
                                            XKB_STATE_MODS_EFFECTIVE) > 0;
  switch (sym) {
  case XKB_KEY_Escape:
    /* one step at a time, it would be a shame to lose what was drawn */
    if (app.ov.drag == DRAG_DRAWING) {
      drawing_cancel();
      redraw_all();
    } else if (app.ov.popover != POPOVER_NONE) {
      app.ov.popover = POPOVER_NONE;
      redraw_all();
    } else if (app.ov.tool != TOOL_POINTER) {
      select_tool(TOOL_POINTER);
    } else {
      quit(0);
    }
    return;
  case XKB_KEY_Return:
  case XKB_KEY_KP_Enter:
    finish_with_copy();
    return;
  case XKB_KEY_c:
  case XKB_KEY_C:
    if (ctrl)
      finish_with_copy();
    return;
  case XKB_KEY_z:
  case XKB_KEY_Z:
    if (!ctrl)
      return;
    if (shift)
      marks_shift(&app.ov.undone, &app.ov.marks);
    else
      marks_shift(&app.ov.marks, &app.ov.undone);
    redraw_all();
    return;
  default:
    return;
  }
}

/* ---- pointer ---- */

static Screen *screen_for_surface(struct wl_surface *surface) {
  for (int i = 0; i < app.screen_count; i++) {
    if (app.screens[i].surface == surface)
      return &app.screens[i];
  }
  return NULL;
}

/* While a button is held, the surface it was pressed on keeps getting the
 * events, with coordinates beyond its edges, so drags work across
 * monitors. */
static DPoint to_capture(const Screen *s, wl_fixed_t sx, wl_fixed_t sy) {
  return (DPoint){wl_fixed_to_double(sx) + screen_off_x(s),
                  wl_fixed_to_double(sy) + screen_off_y(s)};
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx,
                          wl_fixed_t sy) {
  (void)data;
  (void)p;
  app.pointer_screen = screen_for_surface(surface);
  app.pointer_serial = serial;
  app.cursor_shape = 0;
  if (!app.pointer_screen)
    return;
  app.pointer_pos = to_capture(app.pointer_screen, sx, sy);
  set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
  if (app.ov.drag == DRAG_NONE)
    update_hover_and_cursor((int)app.pointer_pos.x, (int)app.pointer_pos.y);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface) {
  (void)data;
  (void)p;
  (void)serial;
  (void)surface;
  app.pointer_screen = NULL;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy) {
  (void)data;
  (void)p;
  (void)time;
  if (!app.pointer_screen)
    return;
  app.pointer_pos = to_capture(app.pointer_screen, sx, sy);
  on_motion(app.pointer_pos);
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state) {
  (void)data;
  (void)p;
  (void)serial;
  (void)time;
  if (!app.pointer_screen || !app.captured)
    return;
  bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
  if (button == BTN_LEFT) {
    if (pressed)
      on_left_press(app.pointer_pos);
    else
      on_left_release();
  } else if (button == BTN_RIGHT && pressed) {
    on_right_press();
  }
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {
  (void)data;
  (void)p;
  (void)time;
  (void)axis;
  (void)value;
}

static void pointer_frame(void *data, struct wl_pointer *p) {
  (void)data;
  (void)p;
}

static void pointer_axis_source(void *data, struct wl_pointer *p,
                                uint32_t source) {
  (void)data;
  (void)p;
  (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time,
                              uint32_t axis) {
  (void)data;
  (void)p;
  (void)time;
  (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *p,
                                  uint32_t axis, int32_t discrete) {
  (void)data;
  (void)p;
  (void)axis;
  (void)discrete;
}

/* The seat is bound at version 5, so later pointer events never arrive. */
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

/* ---- keyboard ---- */

static void keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format,
                            int32_t fd, uint32_t size) {
  (void)data;
  (void)k;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !app.xkb) {
    close(fd);
    return;
  }
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED)
    return;
  struct xkb_keymap *keymap = xkb_keymap_new_from_buffer(
      app.xkb, map, strnlen(map, size), XKB_KEYMAP_FORMAT_TEXT_V1,
      XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map, size);
  struct xkb_state *state = keymap ? xkb_state_new(keymap) : NULL;
  if (!state) {
    fprintf(stderr, "screenshot: the compositor's keymap could not be read; "
                    "keys won't work, the mouse still does\n");
    if (keymap)
      xkb_keymap_unref(keymap);
    return;
  }
  if (app.xkb_state)
    xkb_state_unref(app.xkb_state);
  if (app.keymap)
    xkb_keymap_unref(app.keymap);
  app.keymap = keymap;
  app.xkb_state = state;
}

static void keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface, struct wl_array *keys) {
  (void)data;
  (void)k;
  (void)serial;
  (void)surface;
  (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                           struct wl_surface *surface) {
  (void)data;
  (void)k;
  (void)serial;
  (void)surface;
}

static void keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial,
                         uint32_t time, uint32_t key, uint32_t state) {
  (void)data;
  (void)k;
  (void)serial;
  (void)time;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !app.xkb_state ||
      !app.captured)
    return;
  /* evdev key codes are 8 below XKB's */
  on_key(xkb_state_key_get_one_sym(app.xkb_state, key + 8));
}

static void keyboard_modifiers(void *data, struct wl_keyboard *k,
                               uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked,
                               uint32_t group) {
  (void)data;
  (void)k;
  (void)serial;
  if (app.xkb_state)
    xkb_state_update_mask(app.xkb_state, depressed, latched, locked, 0, 0,
                          group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *k,
                                 int32_t rate, int32_t delay) {
  (void)data;
  (void)k;
  (void)rate;
  (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

/* ---- seat ---- */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
  (void)data;
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app.pointer) {
    app.pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(app.pointer, &pointer_listener, NULL);
    if (app.cursor_shapes)
      app.cursor = wp_cursor_shape_manager_v1_get_pointer(app.cursor_shapes,
                                                          app.pointer);
  }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app.keyboard) {
    app.keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(app.keyboard, &keyboard_listener, NULL);
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data;
  (void)seat;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {seat_capabilities,
                                                      seat_name};

/* ---- outputs ---- */

static void xdg_output_position(void *data, struct zxdg_output_v1 *o,
                                int32_t x, int32_t y) {
  (void)o;
  Screen *s = data;
  s->geom.x = x;
  s->geom.y = y;
}

static void xdg_output_size(void *data, struct zxdg_output_v1 *o, int32_t w,
                            int32_t h) {
  (void)o;
  Screen *s = data;
  s->geom.w = w;
  s->geom.h = h;
}

static void xdg_output_done(void *data, struct zxdg_output_v1 *o) {
  (void)data;
  (void)o;
}

static void xdg_output_name(void *data, struct zxdg_output_v1 *o,
                            const char *name) {
  (void)data;
  (void)o;
  (void)name;
}

static void xdg_output_description(void *data, struct zxdg_output_v1 *o,
                                   const char *desc) {
  (void)data;
  (void)o;
  (void)desc;
}

static const struct zxdg_output_v1_listener xdg_output_listener = {
    xdg_output_position, xdg_output_size, xdg_output_done, xdg_output_name,
    xdg_output_description};

/* ---- layer surfaces ---- */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
                            uint32_t serial, uint32_t width, uint32_t height) {
  Screen *s = data;
  zwlr_layer_surface_v1_ack_configure(layer, serial);
  if ((int)width != s->width || (int)height != s->height) {
    for (int i = 0; i < 2; i++)
      buffer_clear(&s->buffers[i]);
    s->width = (int)width;
    s->height = (int)height;
  }
  s->configured = s->width > 0 && s->height > 0;
  screen_render(s);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
  (void)data;
  (void)layer;
  /* the monitor went away or the compositor dismissed the overlay */
  quit(0);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    layer_configure, layer_closed};

/* Made before the capture, so the compositor's configure roundtrip overlaps
 * it. Nothing shows until a buffer is attached, so the capture can't see
 * it. */
static void screen_create_surface(Screen *s) {
  s->surface = wl_compositor_create_surface(app.compositor);
  s->layer = zwlr_layer_shell_v1_get_layer_surface(
      app.layer_shell, s->surface, s->output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      "screenshot");
  zwlr_layer_surface_v1_set_anchor(s->layer,
                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                       ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                       ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                       ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(s->layer, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      s->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
  zwlr_layer_surface_v1_add_listener(s->layer, &layer_listener, s);
  wl_surface_commit(s->surface);
}

/* ---- registry ---- */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *iface,
                            uint32_t version) {
  (void)data;
#define BIND(interface, want)                                                  \
  wl_registry_bind(registry, name, &(interface), MIN(version, (uint32_t)(want)))
  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    app.compositor = BIND(wl_compositor_interface, 4);
  } else if (strcmp(iface, wl_shm_interface.name) == 0) {
    app.shm = BIND(wl_shm_interface, 1);
  } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
    app.layer_shell = BIND(zwlr_layer_shell_v1_interface, 4);
  } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
    app.xdg_outputs = BIND(zxdg_output_manager_v1_interface, 3);
  } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
    app.cursor_shapes = BIND(wp_cursor_shape_manager_v1_interface, 1);
  } else if (strcmp(iface,
                    ext_output_image_capture_source_manager_v1_interface
                        .name) == 0) {
    app.capture_sources =
        BIND(ext_output_image_capture_source_manager_v1_interface, 1);
  } else if (strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) ==
             0) {
    app.copier = BIND(ext_image_copy_capture_manager_v1_interface, 1);
  } else if (strcmp(iface, wl_seat_interface.name) == 0 && !app.seat) {
    app.seat = BIND(wl_seat_interface, 5);
    wl_seat_add_listener(app.seat, &seat_listener, NULL);
  } else if (strcmp(iface, wl_output_interface.name) == 0 &&
             app.screen_count < MAX_SCREENS) {
    app.screens[app.screen_count++].output = BIND(wl_output_interface, 1);
  }
#undef BIND
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    registry_global, registry_global_remove};

/* ---- startup ---- */

/* One at a time: pressing the shortcut again while the overlay is up does
 * nothing. The lock goes away with the process, so a crash can't leave it
 * stuck. False when another one holds it. */
static bool take_instance_lock(void) {
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (!dir || !*dir)
    return true; /* nowhere private to lock; run anyway */
  char path[4096];
  if (snprintf(path, sizeof path, "%s/com.screenshot.app.lock", dir) >=
      (int)sizeof path)
    return true;
  int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    fprintf(stderr,
            "screenshot: opening the lock %s failed: %s; running without "
            "it, so a second press may open a second overlay\n",
            path, strerror(errno));
    return true;
  }
  /* held until exit: deliberately never closed */
  return flock(fd, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK;
}

static bool check_globals(void) {
  const struct {
    bool present;
    const char *name;
  } required[] = {
      {app.compositor != NULL, "wl_compositor"},
      {app.shm != NULL, "wl_shm"},
      {app.layer_shell != NULL, "zwlr_layer_shell_v1"},
      {app.xdg_outputs != NULL, "zxdg_output_manager_v1"},
      {app.capture_sources != NULL,
       "ext_output_image_capture_source_manager_v1"},
      {app.copier != NULL, "ext_image_copy_capture_manager_v1"},
  };
  bool ok = true;
  for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
    if (!required[i].present) {
      fprintf(stderr,
              "screenshot: the compositor doesn't offer %s, which this tool "
              "needs; it works on compositors with layer-shell and "
              "ext-image-copy-capture, such as COSMIC, sway or Hyprland\n",
              required[i].name);
      ok = false;
    }
  }
  if (app.screen_count == 0) {
    fprintf(stderr, "screenshot: the compositor reports no monitors\n");
    ok = false;
  }
  return ok;
}

static void compute_virt(void) {
  IRect g = app.screens[0].geom;
  int l = g.x, t = g.y, r = g.x + g.w, b = g.y + g.h;
  for (int i = 1; i < app.screen_count; i++) {
    g = app.screens[i].geom;
    l = MIN(l, g.x);
    t = MIN(t, g.y);
    r = MAX(r, g.x + g.w);
    b = MAX(b, g.y + g.h);
  }
  app.virt = (IRect){l, t, r - l, b - t};
}

static bool start(void) {
  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "screenshot: connecting to the Wayland compositor "
                    "failed; is this a Wayland session (WAYLAND_DISPLAY)?\n");
    return false;
  }
  app.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  struct wl_registry *registry = wl_display_get_registry(app.display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  if (wl_display_roundtrip(app.display) < 0 || !check_globals())
    return false;

  for (int i = 0; i < app.screen_count; i++) {
    Screen *s = &app.screens[i];
    s->xdg_output =
        zxdg_output_manager_v1_get_xdg_output(app.xdg_outputs, s->output);
    zxdg_output_v1_add_listener(s->xdg_output, &xdg_output_listener, s);
  }
  if (wl_display_roundtrip(app.display) < 0)
    return false;
  compute_virt();
  if (app.virt.w <= 0 || app.virt.h <= 0) {
    fprintf(stderr, "screenshot: the monitors report no usable layout\n");
    return false;
  }

  for (int i = 0; i < app.screen_count; i++)
    screen_create_surface(&app.screens[i]);

  CaptureOutput outs[MAX_SCREENS];
  for (int i = 0; i < app.screen_count; i++)
    outs[i] = (CaptureOutput){app.screens[i].output, app.screens[i].geom};
  CaptureContext ctx = {app.display, app.shm, app.capture_sources, app.copier};
  if (!capture_desktop(&ctx, outs, app.screen_count, app.virt, OVERLAY_ALPHA,
                       &app.capture))
    return false;

  app.captured = true;
  redraw_all();
  return true;
}

int main(void) {
  /* a failed write to wl-copy must be an error, not a kill */
  signal(SIGPIPE, SIG_IGN);
  if (!take_instance_lock())
    return 0;

  app.running = true;
  app.ov.hover = BTN_NONE;
  app.ov.thickness = THICKNESS_MEDIUM;
  if (!start())
    return 1;
  while (app.running && wl_display_dispatch(app.display) >= 0)
    ;
  if (app.running) {
    fprintf(stderr, "screenshot: the Wayland connection broke: %s\n",
            strerror(errno));
    return 1;
  }
  /* the compositor drops the surfaces along with the connection */
  wl_display_flush(app.display);
  return app.exit_code;
}
