/*
 * Linux (Wayland): capture every monitor straight from the compositor with
 * ext-image-copy-capture-v1.
 */
#pragma once

#include "screenshot_linux_rect.h"

#include <cairo.h>
#include <stdbool.h>
#include <wayland-client.h>

struct ext_output_image_capture_source_manager_v1;
struct ext_image_copy_capture_manager_v1;

/* The globals a capture needs, bound by the caller. */
typedef struct {
  struct wl_display *display;
  struct wl_shm *shm;
  struct ext_output_image_capture_source_manager_v1 *sources;
  struct ext_image_copy_capture_manager_v1 *copier;
} CaptureContext;

typedef struct {
  struct wl_output *output;
  IRect geom; /* logical, in desktop coordinates */
} CaptureOutput;

/* The desktop as it was, and the same darkened as if under black at the
 * requested opacity, made in the same pass because the overlay shows that
 * first. Both are the caller's to destroy. */
typedef struct {
  cairo_surface_t *bright;
  cairo_surface_t *dimmed;
} DesktopCapture;

/*
 * Captures `outputs`, laid out like `virt` (the union of their logical
 * geometry), with `dim` as the black overlay's opacity in [0, 1]. Dispatches
 * the display's default queue while it waits, so other listeners keep
 * running. Returns false, after logging why, when a capture fails or the
 * compositor takes too long.
 */
bool capture_desktop(const CaptureContext *ctx, const CaptureOutput *outputs,
                     int count, IRect virt, double dim, DesktopCapture *out);
