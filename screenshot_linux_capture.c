#define _GNU_SOURCE
#include "screenshot_linux_capture.h"

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* A stuck compositor must not leave a hotkey press hanging. */
#define CAPTURE_TIMEOUT_MS 1000

/* The pixel pass is bound by memory bandwidth, which one core can't
 * saturate. */
#define BLIT_THREADS 8

/* In order: each output only moves forward, or fails. */
typedef enum {
  OUT_NEGOTIATING, /* waiting for the session's buffer constraints */
  OUT_NEGOTIATED,
  OUT_CAPTURING,
  OUT_READY,
  OUT_FAILED,
} OutputPhase;

/* One output during the capture. */
typedef struct {
  CaptureOutput in;
  struct ext_image_capture_source_v1 *source;
  struct ext_image_copy_capture_session_v1 *session;
  struct ext_image_copy_capture_frame_v1 *frame;
  struct wl_buffer *buffer;
  void *pixels;
  size_t size;
  int width, height; /* of the buffer, in physical pixels */
  uint32_t format;
  bool has_format;
  uint32_t transform;
  OutputPhase phase;
  char error[256]; /* set once phase is OUT_FAILED */
} OutputCapture;

static int64_t now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

__attribute__((format(printf, 2, 3))) static void
output_fail(OutputCapture *o, const char *fmt, ...) {
  if (o->phase == OUT_FAILED)
    return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(o->error, sizeof o->error, fmt, ap);
  va_end(ap);
  o->phase = OUT_FAILED;
}

/* ---- session: what buffer the compositor wants ---- */

static void on_buffer_size(void *data,
                           struct ext_image_copy_capture_session_v1 *session,
                           uint32_t width, uint32_t height) {
  (void)session;
  OutputCapture *o = data;
  o->width = (int)width;
  o->height = (int)height;
}

/* The 8-bit formats; 0 for the rest. Cairo reads the best two as they are,
 * the other two (all COSMIC offers) after swapping red and blue. */
static int shm_format_rank(uint32_t format) {
  switch (format) {
  case WL_SHM_FORMAT_XRGB8888:
    return 4;
  case WL_SHM_FORMAT_ARGB8888:
    return 3;
  case WL_SHM_FORMAT_XBGR8888:
    return 2;
  case WL_SHM_FORMAT_ABGR8888:
    return 1;
  default:
    return 0;
  }
}

static bool format_is_bgr(uint32_t format) {
  return format == WL_SHM_FORMAT_XBGR8888 || format == WL_SHM_FORMAT_ABGR8888;
}

static void on_shm_format(void *data,
                          struct ext_image_copy_capture_session_v1 *session,
                          uint32_t format) {
  (void)session;
  OutputCapture *o = data;
  int rank = shm_format_rank(format);
  if (rank > 0 && (!o->has_format || rank > shm_format_rank(o->format))) {
    o->format = format;
    o->has_format = true;
  }
}

static void on_dmabuf_device(void *data,
                             struct ext_image_copy_capture_session_v1 *session,
                             struct wl_array *device) {
  (void)data;
  (void)session;
  (void)device;
}

static void on_dmabuf_format(void *data,
                             struct ext_image_copy_capture_session_v1 *session,
                             uint32_t format, struct wl_array *modifiers) {
  (void)data;
  (void)session;
  (void)format;
  (void)modifiers;
}

static void on_session_done(void *data,
                            struct ext_image_copy_capture_session_v1 *session) {
  (void)session;
  OutputCapture *o = data;
  if (o->phase == OUT_NEGOTIATING)
    o->phase = OUT_NEGOTIATED;
}

static void on_session_stopped(void *data,
                               struct ext_image_copy_capture_session_v1 *session) {
  (void)session;
  output_fail(data, "the compositor stopped the capture session (was the "
                    "monitor unplugged?)");
}

static const struct ext_image_copy_capture_session_v1_listener
    session_listener = {on_buffer_size,  on_shm_format,   on_dmabuf_device,
                        on_dmabuf_format, on_session_done, on_session_stopped};

/* ---- frame: one copy of the output ---- */

static void on_transform(void *data,
                         struct ext_image_copy_capture_frame_v1 *frame,
                         uint32_t transform) {
  (void)frame;
  OutputCapture *o = data;
  o->transform = transform;
}

static void on_damage(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                      int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)data;
  (void)frame;
  (void)x;
  (void)y;
  (void)w;
  (void)h;
}

static void on_presentation_time(void *data,
                                 struct ext_image_copy_capture_frame_v1 *frame,
                                 uint32_t sec_hi, uint32_t sec_lo,
                                 uint32_t nsec) {
  (void)data;
  (void)frame;
  (void)sec_hi;
  (void)sec_lo;
  (void)nsec;
}

static void on_ready(void *data,
                     struct ext_image_copy_capture_frame_v1 *frame) {
  (void)frame;
  OutputCapture *o = data;
  if (o->phase == OUT_CAPTURING)
    o->phase = OUT_READY;
}

static void on_failed(void *data, struct ext_image_copy_capture_frame_v1 *frame,
                      uint32_t reason) {
  (void)frame;
  const char *why =
      reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
          ? "the buffer no longer matches what the compositor wants"
      : reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED
          ? "the capture session stopped"
          : "the compositor gave no reason";
  output_fail(data, "the compositor failed the frame: %s", why);
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    on_transform, on_damage, on_presentation_time, on_ready, on_failed};

/* ---- event loop ---- */

/* Reads and dispatches what arrives within `timeout_ms`. False only when the
 * connection broke. */
static bool dispatch_once(struct wl_display *d, int timeout_ms) {
  if (wl_display_prepare_read(d) != 0)
    return wl_display_dispatch_pending(d) >= 0;
  if (wl_display_flush(d) < 0 && errno != EAGAIN) {
    wl_display_cancel_read(d);
    return false;
  }
  struct pollfd pfd = {wl_display_get_fd(d), POLLIN, 0};
  int r = poll(&pfd, 1, timeout_ms);
  if (r <= 0) {
    wl_display_cancel_read(d);
    return r == 0 || errno == EINTR;
  }
  if (wl_display_read_events(d) < 0)
    return false;
  return wl_display_dispatch_pending(d) >= 0;
}

static bool wait_for_all(struct wl_display *d, OutputCapture *outs, int count,
                         OutputPhase target, int64_t deadline,
                         const char *stage) {
  for (;;) {
    bool waiting = false;
    for (int i = 0; i < count; i++) {
      if (outs[i].phase == OUT_FAILED)
        return false;
      if (outs[i].phase < target)
        waiting = true;
    }
    if (!waiting)
      return true;

    int64_t left = deadline - now_ms();
    if (left <= 0) {
      for (int i = 0; i < count; i++) {
        if (outs[i].phase < target)
          output_fail(&outs[i],
                      "the compositor did not answer within %d ms while %s",
                      CAPTURE_TIMEOUT_MS, stage);
      }
      return false;
    }
    if (!dispatch_once(d, (int)left)) {
      fprintf(stderr,
              "screenshot: the Wayland connection broke while %s: %s\n", stage,
              strerror(errno));
      return false;
    }
  }
}

/* ---- buffers ---- */

static bool alloc_buffer(const CaptureContext *ctx, OutputCapture *o) {
  if (!o->has_format) {
    output_fail(o, "the compositor offered no 8-bit RGB shm buffer format");
    return false;
  }
  if (o->width <= 0 || o->height <= 0 || o->width > INT32_MAX / 4 / o->height) {
    output_fail(o, "the compositor asked for an unusable %dx%d buffer",
                o->width, o->height);
    return false;
  }
  int stride = o->width * 4;
  size_t size = (size_t)stride * (size_t)o->height;

  int fd = memfd_create("screenshot-capture", MFD_CLOEXEC);
  if (fd < 0) {
    output_fail(o, "memfd_create failed: %s", strerror(errno));
    return false;
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    output_fail(o, "sizing the %zu byte capture buffer failed: %s", size,
                strerror(errno));
    close(fd);
    return false;
  }
  void *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    output_fail(o, "mapping the %zu byte capture buffer failed: %s", size,
                strerror(errno));
    close(fd);
    return false;
  }
  o->pixels = pixels;
  o->size = size;

  struct wl_shm_pool *pool = wl_shm_create_pool(ctx->shm, fd, (int32_t)size);
  o->buffer = wl_shm_pool_create_buffer(pool, 0, o->width, o->height, stride,
                                        o->format);
  wl_shm_pool_destroy(pool);
  close(fd);
  return true;
}

/* ---- composing ---- */

typedef struct {
  void *pixels;
  size_t size;
} Mapping;

static const cairo_user_data_key_t mapping_key;

static void mapping_free(void *data) {
  Mapping *m = data;
  munmap(m->pixels, m->size);
  free(m);
}

/* Mapped directly rather than malloc'd, so the kernel can back it with huge
 * pages: one fault per 2 MB while it's filled instead of one per 4 KB. */
static cairo_surface_t *mapped_surface_new(int width, int height) {
  int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
  size_t size = stride > 0 ? (size_t)stride * (size_t)height : 0;
  void *pixels = size ? mmap(NULL, size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
                      : MAP_FAILED;
  Mapping *m = pixels != MAP_FAILED ? malloc(sizeof *m) : NULL;
  if (!m) {
    if (pixels != MAP_FAILED)
      munmap(pixels, size);
    return cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  }
  madvise(pixels, size, MADV_HUGEPAGE);
  cairo_surface_t *s = cairo_image_surface_create_for_data(
      pixels, CAIRO_FORMAT_ARGB32, width, height, stride);
  *m = (Mapping){pixels, size};
  if (cairo_surface_set_user_data(s, &mapping_key, m, mapping_free) !=
      CAIRO_STATUS_SUCCESS)
    mapping_free(m); /* the surface reports its own error state */
  return s;
}

/* Rows [y0, y1) of one unscaled output, written to both images. */
typedef struct {
  const OutputCapture *o;
  unsigned char *bright, *dimmed;
  int stride, dx, dy, y0, y1;
  uint32_t keep; /* 0..256: how much of each channel survives the dimming */
} BlitJob;

static void *blit_job_run(void *data) {
  const BlitJob *j = data;
  const OutputCapture *o = j->o;
  bool bgr = format_is_bgr(o->format);
  const uint32_t *src = o->pixels;
  for (int y = j->y0; y < j->y1; y++) {
    const uint32_t *s = src + (size_t)y * (size_t)o->width;
    size_t row = (size_t)(j->dy + y) * (size_t)j->stride;
    uint32_t *b = (uint32_t *)(void *)(j->bright + row) + j->dx;
    uint32_t *d = (uint32_t *)(void *)(j->dimmed + row) + j->dx;
    for (int x = 0; x < o->width; x++) {
      uint32_t p = s[x];
      uint32_t r = bgr ? p & 0xffu : (p >> 16) & 0xffu;
      uint32_t g = (p >> 8) & 0xffu;
      uint32_t bl = bgr ? (p >> 16) & 0xffu : p & 0xffu;
      /* opaque: the X channel may hold anything */
      b[x] = 0xff000000u | (r << 16) | (g << 8) | bl;
      d[x] = 0xff000000u | (((r * j->keep) >> 8) << 16) |
             (((g * j->keep) >> 8) << 8) | ((bl * j->keep) >> 8);
    }
  }
  return NULL;
}

static bool fits_unscaled(const OutputCapture *o, IRect virt) {
  IRect g = o->in.geom;
  return o->width == g.w && o->height == g.h && g.x >= virt.x &&
         g.y >= virt.y && g.x + g.w <= virt.x + virt.w &&
         g.y + g.h <= virt.y + virt.h;
}

/* A scaled output is resampled by cairo, which reads XRGB only. */
static void blit_scaled(cairo_t *bright, cairo_t *dimmed, IRect virt,
                        OutputCapture *o, double dim) {
  if (format_is_bgr(o->format)) {
    uint32_t *px = o->pixels;
    size_t n = (size_t)o->width * (size_t)o->height;
    for (size_t i = 0; i < n; i++) {
      uint32_t p = px[i];
      px[i] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
    }
  }
  cairo_surface_t *src = cairo_image_surface_create_for_data(
      o->pixels, CAIRO_FORMAT_RGB24, o->width, o->height, o->width * 4);
  cairo_t *targets[] = {bright, dimmed};
  for (size_t i = 0; i < 2; i++) {
    cairo_t *cr = targets[i];
    cairo_save(cr);
    cairo_translate(cr, o->in.geom.x - virt.x, o->in.geom.y - virt.y);
    cairo_rectangle(cr, 0, 0, o->in.geom.w, o->in.geom.h);
    cairo_clip(cr);
    cairo_scale(cr, (double)o->in.geom.w / o->width,
                (double)o->in.geom.h / o->height);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_paint(cr);
    if (cr == dimmed) {
      cairo_set_source_rgba(cr, 0, 0, 0, dim);
      cairo_paint(cr);
    }
    cairo_restore(cr);
  }
  cairo_surface_destroy(src);
}

#define MAX_JOBS (BLIT_THREADS * 2)

static void blit_unscaled_parallel(cairo_surface_t *bright,
                                   cairo_surface_t *dimmed, IRect virt,
                                   const OutputCapture *outs, int count,
                                   double dim) {
  int unscaled = 0;
  for (int i = 0; i < count; i++)
    unscaled += fits_unscaled(&outs[i], virt);
  if (unscaled == 0)
    return;

  int per_output = MAX(1, BLIT_THREADS / unscaled);
  BlitJob jobs[MAX_JOBS];
  pthread_t threads[MAX_JOBS];
  bool started[MAX_JOBS] = {0};
  int n = 0;
  for (int i = 0; i < count; i++) {
    const OutputCapture *o = &outs[i];
    if (!fits_unscaled(o, virt))
      continue;
    /* past MAX_JOBS, one stripe per output still covers it */
    int stripes = n + per_output <= MAX_JOBS ? per_output : 1;
    for (int k = 0; k < stripes && n < MAX_JOBS; k++) {
      jobs[n++] = (BlitJob){
          .o = o,
          .bright = cairo_image_surface_get_data(bright),
          .dimmed = cairo_image_surface_get_data(dimmed),
          .stride = cairo_image_surface_get_stride(bright),
          .dx = o->in.geom.x - virt.x,
          .dy = o->in.geom.y - virt.y,
          .y0 = o->height * k / stripes,
          .y1 = o->height * (k + 1) / stripes,
          .keep = (uint32_t)((1.0 - dim) * 256 + 0.5),
      };
    }
    if (n == MAX_JOBS && i + 1 < count) {
      /* more monitors than jobs: run what's queued, then keep going */
      for (int j = 0; j < n; j++)
        blit_job_run(&jobs[j]);
      n = 0;
    }
  }
  if (n == 0)
    return;
  /* the last stripe runs here instead of waiting idle */
  for (int i = 0; i < n - 1; i++)
    started[i] = pthread_create(&threads[i], NULL, blit_job_run, &jobs[i]) == 0;
  blit_job_run(&jobs[n - 1]);
  for (int i = 0; i < n - 1; i++) {
    if (started[i])
      pthread_join(threads[i], NULL);
    else
      blit_job_run(&jobs[i]); /* no thread to be had: do it here */
  }
}

/* Each output in its logical place. */
static bool compose(OutputCapture *outs, int count, IRect virt, double dim,
                    DesktopCapture *out) {
  for (int i = 0; i < count; i++) {
    if (outs[i].transform != WL_OUTPUT_TRANSFORM_NORMAL) {
      output_fail(&outs[i],
                  "rotated or flipped monitors (transform %u) aren't "
                  "supported yet",
                  outs[i].transform);
      return false;
    }
  }

  cairo_surface_t *bright = mapped_surface_new(virt.w, virt.h);
  cairo_surface_t *dimmed = mapped_surface_new(virt.w, virt.h);
  cairo_status_t st = cairo_surface_status(bright);
  if (st == CAIRO_STATUS_SUCCESS)
    st = cairo_surface_status(dimmed);
  if (st == CAIRO_STATUS_SUCCESS) {
    cairo_t *bcr = cairo_create(bright);
    cairo_t *dcr = cairo_create(dimmed);
    /* fresh mappings are zero, which is transparent: where no monitor is
     * (when they differ in size), paint black */
    long covered = 0;
    for (int i = 0; i < count; i++)
      covered += (long)outs[i].in.geom.w * outs[i].in.geom.h;
    if (covered < (long)virt.w * virt.h) {
      cairo_set_source_rgb(bcr, 0, 0, 0);
      cairo_paint(bcr);
      cairo_set_source_rgb(dcr, 0, 0, 0);
      cairo_paint(dcr);
    }
    cairo_surface_flush(bright);
    cairo_surface_flush(dimmed);
    blit_unscaled_parallel(bright, dimmed, virt, outs, count, dim);
    cairo_surface_mark_dirty(bright);
    cairo_surface_mark_dirty(dimmed);
    for (int i = 0; i < count; i++) {
      if (!fits_unscaled(&outs[i], virt))
        blit_scaled(bcr, dcr, virt, &outs[i], dim);
    }
    st = cairo_status(bcr);
    if (st == CAIRO_STATUS_SUCCESS)
      st = cairo_status(dcr);
    cairo_destroy(bcr);
    cairo_destroy(dcr);
  }
  if (st != CAIRO_STATUS_SUCCESS) {
    fprintf(stderr,
            "screenshot: composing the %dx%d desktop image failed: %s\n",
            virt.w, virt.h, cairo_status_to_string(st));
    cairo_surface_destroy(bright);
    cairo_surface_destroy(dimmed);
    return false;
  }
  *out = (DesktopCapture){bright, dimmed};
  return true;
}

/* ---- one capture ---- */

static void start_frame(OutputCapture *o) {
  o->frame = ext_image_copy_capture_session_v1_create_frame(o->session);
  ext_image_copy_capture_frame_v1_add_listener(o->frame, &frame_listener, o);
  ext_image_copy_capture_frame_v1_attach_buffer(o->frame, o->buffer);
  ext_image_copy_capture_frame_v1_damage_buffer(o->frame, 0, 0, o->width,
                                                o->height);
  ext_image_copy_capture_frame_v1_capture(o->frame);
  o->phase = OUT_CAPTURING;
}

static void outputs_free(OutputCapture *outs, int count) {
  for (int i = 0; i < count; i++) {
    OutputCapture *o = &outs[i];
    if (o->phase == OUT_FAILED)
      fprintf(stderr,
              "screenshot: capturing monitor %d (%dx%d at %d,%d) failed: %s; "
              "no screenshot was taken\n",
              i, o->in.geom.w, o->in.geom.h, o->in.geom.x, o->in.geom.y,
              o->error);
    if (o->frame)
      ext_image_copy_capture_frame_v1_destroy(o->frame);
    if (o->buffer)
      wl_buffer_destroy(o->buffer);
    if (o->session)
      ext_image_copy_capture_session_v1_destroy(o->session);
    if (o->source)
      ext_image_capture_source_v1_destroy(o->source);
    if (o->pixels)
      munmap(o->pixels, o->size);
  }
  free(outs);
}

bool capture_desktop(const CaptureContext *ctx, const CaptureOutput *outputs,
                     int count, IRect virt, double dim, DesktopCapture *out) {
  if (count <= 0) {
    fprintf(stderr, "screenshot: there are no monitors to capture\n");
    return false;
  }
  OutputCapture *outs = calloc((size_t)count, sizeof *outs);
  if (!outs) {
    fprintf(stderr, "screenshot: out of memory starting the capture\n");
    return false;
  }
  int64_t deadline = now_ms() + CAPTURE_TIMEOUT_MS;
  for (int i = 0; i < count; i++) {
    OutputCapture *o = &outs[i];
    o->in = outputs[i];
    o->source = ext_output_image_capture_source_manager_v1_create_source(
        ctx->sources, o->in.output);
    /* no cursor in the picture */
    o->session = ext_image_copy_capture_manager_v1_create_session(
        ctx->copier, o->source, 0);
    ext_image_copy_capture_session_v1_add_listener(o->session,
                                                   &session_listener, o);
  }

  bool ok = wait_for_all(ctx->display, outs, count, OUT_NEGOTIATED, deadline,
                         "negotiating buffers");
  for (int i = 0; i < count && ok; i++) {
    ok = alloc_buffer(ctx, &outs[i]);
    if (ok)
      start_frame(&outs[i]);
  }
  ok = ok && wait_for_all(ctx->display, outs, count, OUT_READY, deadline,
                          "copying the screen");
  ok = ok && compose(outs, count, virt, CLAMP(dim, 0.0, 1.0), out);
  outputs_free(outs, count);
  wl_display_flush(ctx->display);
  return ok;
}
