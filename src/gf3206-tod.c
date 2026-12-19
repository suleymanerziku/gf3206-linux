/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * libfprint TOD driver for the Goodix GF3206 ("Milan G") SPI fingerprint
 * sensor, ACPI id GXFP3200 (e.g. ASUS ZenBook UX370UAR).
 *
 * The sensor protocol was reverse engineered from the Windows driver
 * gfspi.dll; see PROTOCOL.md. The sensor is too small for libfprint's
 * minutiae matcher (1-3 minutiae per touch), so this is a plain FpDevice
 * with its own matcher (gf3206-match.cpp: SIFT + RANSAC + ridge
 * correlation at the found transform). Templates are the enhanced ridge
 * images of the enrolled touches, stored in the print as raw data.
 *
 * Hardware access is synchronous spidev ioctls in a GTask worker thread,
 * one frame per task; the finger-detection state machine runs on the main
 * loop.
 *
 * Environment:
 *   GF3206_DUMP_DIR  if set, write every accepted touch (raw + bg) as PGM
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or (at
 * your option) any later version.
 */

#define FP_COMPONENT "gf3206"

#include "drivers_api.h"
#include "gf3206-match.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define IMG_LEN       0x4624
#define RAW_ROWS      176
#define RAW_COLS      54
#define ROW_DATA      82
#define W             GF_W
#define H             GF_H
#define NPIX          GF_NPIX
#define CHIP_MILAN_G  0x2208

#include "gf3206-hw.inc"

/* finger detection (block means of background - frame) */
#define BLK           6
#define BLK_TOUCH     100
#define COVER_ON      0.15
#define COVER_OFF     0.05
#define COVER_MIN     0.35      /* touched fraction needed to use a touch */
#define MIN_KEYPOINTS 15
#define SETTLE_MIN    3
#define SETTLE_MAX    10
#define POLL_MS       40

#define ENROLL_STAGES 15
#define TEMPLATE_VERSION 1

typedef enum {
  PH_IDLE,
  PH_WAIT_CLEAR,                /* finger must be off before a new touch */
  PH_WAIT_DOWN,
  PH_SETTLE,
  PH_WAIT_UP,                   /* between enroll stages */
} Phase;

typedef enum {
  OP_INIT,
  OP_FRAME,
  OP_MATCH,
} Op;

struct _FpiDeviceGf3206
{
  FpDevice parent;

  Hw       hw;
  guint8  *xfer_buf;
  guint16 *frame, *bg, *best;

  Phase    phase;
  gboolean busy;                /* a task or timeout is pending */
  gboolean cancelling;
  double   best_cover, prev_cover;
  int      settle_count, clear_count;

  /* enroll: enhanced touches collected so far */
  GPtrArray *enroll_imgs;       /* guint8[NPIX] img8 followed by mask */

  /* match job (worker thread) */
  guint8  *probe;               /* img8 + mask, 2 * NPIX */
  GPtrArray *match_gallery;     /* of GVariant templates (one per print) */
  int      match_result;        /* index of matching template, -1 none */

  char    *dump_dir;
  guint    dump_seq;
};

G_DECLARE_FINAL_TYPE (FpiDeviceGf3206, fpi_device_gf3206, FPI, DEVICE_GF3206, FpDevice);
G_DEFINE_TYPE (FpiDeviceGf3206, fpi_device_gf3206, FP_TYPE_DEVICE);

static void loop_step (FpiDeviceGf3206 *self);
static void start_touch (FpiDeviceGf3206 *self);

/* ------------------------------------------------------------------ */
/* Templates                                                           */

/* "(qa(ayay))": version, list of (ridge image, contact mask) */
static GVariant *
template_new (GPtrArray *imgs)
{
  GVariantBuilder b;

  g_variant_builder_init (&b, G_VARIANT_TYPE ("a(ayay)"));
  for (guint i = 0; i < imgs->len; i++)
    {
      const guint8 *p = imgs->pdata[i];
      g_variant_builder_add (&b, "(@ay@ay)",
                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, p, NPIX, 1),
                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, p + NPIX, NPIX, 1));
    }
  return g_variant_new ("(qa(ayay))", TEMPLATE_VERSION, &b);
}

/* returns TRUE if the probe matches any touch of the template */
static gboolean
template_match (GVariant *tmpl, const GfFeat *probe, GfPair *best)
{
  g_autoptr(GVariant) list = NULL;
  guint16 version;
  gboolean ok = FALSE;

  if (!tmpl || !g_variant_is_of_type (tmpl, G_VARIANT_TYPE ("(qa(ayay))")))
    return FALSE;
  g_variant_get (tmpl, "(q@a(ayay))", &version, &list);
  if (version != TEMPLATE_VERSION)
    return FALSE;

  for (gsize i = 0; i < g_variant_n_children (list) && !ok; i++)
    {
      g_autoptr(GVariant) vi = NULL, vm = NULL;
      const guint8 *img, *mask;
      gsize ni, nm;
      GfFeat *g;
      GfPair p;

      g_variant_get_child (list, i, "(@ay@ay)", &vi, &vm);
      img = g_variant_get_fixed_array (vi, &ni, 1);
      mask = g_variant_get_fixed_array (vm, &nm, 1);
      if (ni != NPIX || nm != NPIX)
        continue;
      g = gf_feat_new (img, mask);
      p = gf_compare (g, probe);
      gf_feat_free (g);
      if (p.ncc > best->ncc || p.inliers > best->inliers)
        *best = p;
      ok = gf_accept (p);
      if (ok)
        *best = p;
    }
  return ok;
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */

static void
worker (GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable)
{
  FpiDeviceGf3206 *self = source;
  GError *error = NULL;
  gboolean ok = TRUE;

  self->hw.err = 0;
  switch (GPOINTER_TO_INT (task_data))
    {
    case OP_INIT:
      ok = hw_init (&self->hw, &error);
      break;

    case OP_FRAME:
      ok = hw_capture (&self->hw, self->xfer_buf, self->frame, &error);
      break;

    case OP_MATCH:
      {
        GfFeat *probe = gf_feat_new (self->probe, self->probe + NPIX);
        self->match_result = -1;
        for (guint i = 0; i < self->match_gallery->len; i++)
          {
            GfPair best = { 0 };
            gboolean m = template_match (self->match_gallery->pdata[i], probe, &best);
            fp_dbg ("template %u: %s (inliers %d ncc %.2f overlap %.2f)", i,
                    m ? "MATCH" : "no match", best.inliers, best.ncc, best.overlap);
            if (m)
              {
                self->match_result = i;
                break;
              }
          }
        gf_feat_free (probe);
        break;
      }
    }

  if (ok)
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, error);
}

static void
run_op (FpiDeviceGf3206 *self, Op op, GAsyncReadyCallback cb)
{
  g_autoptr(GTask) task = g_task_new (self, NULL, cb, NULL);

  self->busy = TRUE;
  g_task_set_task_data (task, GINT_TO_POINTER (op), NULL);
  g_task_run_in_thread (task, worker);
}

static void
hw_go_idle (FpiDeviceGf3206 *self)
{
  if (self->hw.fd >= 0)
    {
      self->hw.err = 0;
      hw_cmd (&self->hw, 0xc0);
    }
}

/* ------------------------------------------------------------------ */
/* Frame analysis                                                      */

static double
frame_coverage (FpiDeviceGf3206 *self, const guint16 *fr, double *brighter)
{
  int covered = 0, bright = 0, total = 0;

  for (int by = 0; by + BLK <= H; by += BLK)
    for (int bx = 0; bx + BLK <= W; bx += BLK)
      {
        long s = 0;

        for (int y = by; y < by + BLK; y++)
          for (int x = bx; x < bx + BLK; x++)
            s += (int) self->bg[y * W + x] - (int) fr[y * W + x];
        s /= BLK * BLK;
        covered += s > BLK_TOUCH;
        bright += s < -BLK_TOUCH;
        total++;
      }
  if (brighter)
    *brighter = (double) bright / total;
  return (double) covered / total;
}

static void
dump16 (FpiDeviceGf3206 *self, const char *tag, const guint16 *data)
{
  g_autofree char *path = NULL;
  FILE *f;

  if (!self->dump_dir)
    return;
  path = g_strdup_printf ("%s/%04u-%s.pgm", self->dump_dir, self->dump_seq, tag);
  if (!(f = fopen (path, "wb")))
    return;
  fprintf (f, "P5\n%d %d\n4095\n", W, H);
  for (int i = 0; i < NPIX; i++)
    {
      fputc (data[i] >> 8, f);
      fputc (data[i] & 0xff, f);
    }
  fclose (f);
}

/* ------------------------------------------------------------------ */
/* Action helpers                                                      */

static void
action_fail (FpiDeviceGf3206 *self, GError *error)
{
  self->phase = PH_IDLE;
  self->cancelling = FALSE;
  hw_go_idle (self);
  fpi_device_action_error (FP_DEVICE (self), error);
}

/* A usable touch has been captured into self->best. */
static void touch_captured (FpiDeviceGf3206 *self);

/* ------------------------------------------------------------------ */
/* Capture state machine                                               */

static void
poll_timeout_cb (FpDevice *dev, gpointer user_data)
{
  FPI_DEVICE_GF3206 (dev)->busy = FALSE;
  loop_step (FPI_DEVICE_GF3206 (dev));
}

static void
schedule_next (FpiDeviceGf3206 *self, guint delay_ms)
{
  self->busy = TRUE;
  if (delay_ms)
    fpi_device_add_timeout (FP_DEVICE (self), delay_ms, poll_timeout_cb, NULL, NULL);
  else
    poll_timeout_cb (FP_DEVICE (self), NULL);
}

static void
frame_done_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (source);
  FpDevice *dev = FP_DEVICE (self);
  GError *error = NULL;
  double cover, brighter;

  self->busy = FALSE;
  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      if (self->cancelling)
        g_clear_error (&error);
      action_fail (self, error ? error : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled"));
      return;
    }
  if (self->cancelling)
    {
      action_fail (self, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled"));
      return;
    }

  cover = frame_coverage (self, self->frame, &brighter);

  switch (self->phase)
    {
    case PH_WAIT_CLEAR:
    case PH_WAIT_UP:
      if (brighter > 0.3)
        {
          fp_dbg ("background was stale (%.2f brighter), replacing", brighter);
          memcpy (self->bg, self->frame, NPIX * sizeof (guint16));
          cover = 0;
        }
      self->clear_count = cover < COVER_OFF ? self->clear_count + 1 : 0;
      if (self->clear_count >= 2)
        {
          fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED, FP_FINGER_STATUS_PRESENT);
          self->phase = PH_WAIT_DOWN;
          schedule_next (self, 0);
        }
      else
        {
          schedule_next (self, POLL_MS);
        }
      return;

    case PH_WAIT_DOWN:
      if (cover >= COVER_ON)
        {
          fp_dbg ("finger down, coverage %.2f", cover);
          fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT, FP_FINGER_STATUS_NEEDED);
          self->phase = PH_SETTLE;
          self->settle_count = 1;
          self->best_cover = self->prev_cover = cover;
          memcpy (self->best, self->frame, NPIX * sizeof (guint16));
          schedule_next (self, 0);
          return;
        }
      if (brighter > 0.3)
        memcpy (self->bg, self->frame, NPIX * sizeof (guint16));
      else if (cover < COVER_OFF)
        for (int i = 0; i < NPIX; i++)
          self->bg[i] = (self->bg[i] * 7 + self->frame[i] + 4) / 8;
      schedule_next (self, POLL_MS);
      return;

    case PH_SETTLE:
      self->settle_count++;
      if (cover > self->best_cover)
        {
          self->best_cover = cover;
          memcpy (self->best, self->frame, NPIX * sizeof (guint16));
        }
      if (cover < COVER_OFF || self->settle_count >= SETTLE_MAX ||
          (self->settle_count >= SETTLE_MIN && cover <= self->prev_cover + 0.02))
        {
          self->phase = PH_IDLE;
          touch_captured (self);
          return;
        }
      self->prev_cover = cover;
      schedule_next (self, 0);
      return;

    case PH_IDLE:
    default:
      return;
    }
}

static void
loop_step (FpiDeviceGf3206 *self)
{
  if (self->cancelling)
    {
      action_fail (self, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled"));
      return;
    }
  run_op (self, OP_FRAME, frame_done_cb);
}

/* wait for the sensor to be clear, then for a finger */
static void
start_touch (FpiDeviceGf3206 *self)
{
  self->phase = PH_WAIT_CLEAR;
  self->clear_count = 0;
  loop_step (self);
}

/* ------------------------------------------------------------------ */
/* Enroll / verify / identify                                          */

static void
match_done_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (source);
  FpDevice *dev = FP_DEVICE (self);
  GError *error = NULL;
  FpiDeviceAction action = fpi_device_get_current_action (dev);

  self->busy = FALSE;
  g_task_propagate_boolean (G_TASK (res), &error);
  g_clear_pointer (&self->match_gallery, g_ptr_array_unref);
  hw_go_idle (self);

  if (self->cancelling)
    {
      g_clear_error (&error);
      action_fail (self, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled"));
      return;
    }

  if (action == FPI_DEVICE_ACTION_VERIFY)
    {
      fpi_device_verify_report (dev, self->match_result >= 0 ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL, NULL, NULL);
      fpi_device_verify_complete (dev, NULL);
    }
  else
    {
      GPtrArray *prints = NULL;
      FpPrint *match = NULL;

      fpi_device_get_identify_data (dev, &prints);
      if (self->match_result >= 0 && self->match_result < (int) prints->len)
        match = g_ptr_array_index (prints, self->match_result);
      fpi_device_identify_report (dev, match, NULL, NULL);
      fpi_device_identify_complete (dev, NULL);
    }
}

static void
enroll_add_touch (FpiDeviceGf3206 *self, guint8 *img)
{
  FpDevice *dev = FP_DEVICE (self);
  FpPrint *print = NULL;

  g_ptr_array_add (self->enroll_imgs, img);
  fpi_device_enroll_progress (dev, self->enroll_imgs->len, NULL, NULL);

  if (self->enroll_imgs->len < ENROLL_STAGES)
    {
      start_touch (self);
      return;
    }

  fpi_device_get_enroll_data (dev, &print);
  fpi_print_set_type (print, FPI_PRINT_RAW);
  fpi_print_set_device_stored (print, FALSE);
  g_object_set (print, "fpi-data", template_new (self->enroll_imgs), NULL);
  g_ptr_array_set_size (self->enroll_imgs, 0);
  hw_go_idle (self);
  fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
}

static void
touch_captured (FpiDeviceGf3206 *self)
{
  FpDevice *dev = FP_DEVICE (self);
  FpiDeviceAction action = fpi_device_get_current_action (dev);
  g_autofree guint8 *img = g_malloc (2 * NPIX);
  double cov;
  int nkp;
  GfFeat *f;

  cov = gf_enhance (self->best, self->bg, img, img + NPIX);
  f = gf_feat_new (img, img + NPIX);
  nkp = gf_feat_count (f);
  gf_feat_free (f);
  fp_dbg ("touch: coverage %.2f, %d keypoints", cov, nkp);

  dump16 (self, "raw", self->best);
  dump16 (self, "bg", self->bg);
  self->dump_seq++;

  if (cov < COVER_MIN || nkp < MIN_KEYPOINTS)
    {
      GError *retry = fpi_device_retry_new (cov < COVER_MIN ? FP_DEVICE_RETRY_CENTER_FINGER
                                                            : FP_DEVICE_RETRY_GENERAL);
      if (action == FPI_DEVICE_ACTION_ENROLL)
        {
          fpi_device_enroll_progress (dev, self->enroll_imgs->len, NULL, retry);
          start_touch (self);
        }
      else if (action == FPI_DEVICE_ACTION_VERIFY)
        {
          hw_go_idle (self);
          fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, retry);
          fpi_device_verify_complete (dev, NULL);
        }
      else
        {
          hw_go_idle (self);
          fpi_device_identify_report (dev, NULL, NULL, retry);
          fpi_device_identify_complete (dev, NULL);
        }
      return;
    }

  if (action == FPI_DEVICE_ACTION_ENROLL)
    {
      enroll_add_touch (self, g_steal_pointer (&img));
      return;
    }

  /* verify / identify: match in the worker thread */
  g_free (self->probe);
  self->probe = g_steal_pointer (&img);
  self->match_gallery = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  if (action == FPI_DEVICE_ACTION_VERIFY)
    {
      FpPrint *print = NULL;
      GVariant *data = NULL;
      fpi_device_get_verify_data (dev, &print);
      g_object_get (print, "fpi-data", &data, NULL);
      g_ptr_array_add (self->match_gallery, data);
    }
  else
    {
      GPtrArray *prints = NULL;
      fpi_device_get_identify_data (dev, &prints);
      for (guint i = 0; i < prints->len; i++)
        {
          GVariant *data = NULL;
          g_object_get (g_ptr_array_index (prints, i), "fpi-data", &data, NULL);
          g_ptr_array_add (self->match_gallery, data);   /* may be NULL: never matches */
        }
    }
  run_op (self, OP_MATCH, match_done_cb);
}

static void
gf3206_enroll (FpDevice *dev)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (dev);

  self->cancelling = FALSE;
  g_ptr_array_set_size (self->enroll_imgs, 0);
  start_touch (self);
}

static void
gf3206_verify_identify (FpDevice *dev)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (dev);

  self->cancelling = FALSE;
  start_touch (self);
}

static void
gf3206_cancel (FpDevice *dev)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (dev);

  fp_dbg ("cancel requested");
  self->cancelling = TRUE;
  /* a pending task or timeout notices the flag and fails the action */
}

/* ------------------------------------------------------------------ */
/* Open / close                                                        */

static void
open_bg_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (source);
  GError *error = NULL;

  self->busy = FALSE;
  if (g_task_propagate_boolean (G_TASK (res), &error))
    {
      memcpy (self->bg, self->frame, NPIX * sizeof (guint16));
      hw_go_idle (self);
    }
  fpi_device_open_complete (FP_DEVICE (self), error);
}

static void
open_init_cb (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (source);
  GError *error = NULL;

  self->busy = FALSE;
  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      fpi_device_open_complete (FP_DEVICE (self), error);
      return;
    }
  run_op (self, OP_FRAME, open_bg_cb);
}

static void
gf3206_open (FpDevice *dev)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (dev);
  const char *path = fpi_device_get_udev_data (dev, FPI_DEVICE_UDEV_SUBTYPE_SPIDEV);
  const char *env;
  GError *error = NULL;

  self->hw.fd = path ? open (path, O_RDWR | O_CLOEXEC) : -1;
  if (self->hw.fd < 0)
    {
      g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "Unable to open %s: %s", path ? path : "(no spidev)", g_strerror (errno));
      fpi_device_open_complete (dev, error);
      return;
    }

  g_clear_pointer (&self->dump_dir, g_free);
  if ((env = g_getenv ("GF3206_DUMP_DIR")) && *env)
    {
      g_autofree char *probe = NULL;
      self->dump_dir = g_strdup (env);
      g_mkdir_with_parents (env, 0700);
      /* continue numbering after existing dumps */
      for (self->dump_seq = 0;; self->dump_seq++)
        {
          g_free (probe);
          probe = g_strdup_printf ("%s/%04u-raw.pgm", env, self->dump_seq);
          if (!g_file_test (probe, G_FILE_TEST_EXISTS))
            break;
        }
    }

  run_op (self, OP_INIT, open_init_cb);
}

static void
gf3206_close (FpDevice *dev)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (dev);

  if (self->hw.fd >= 0)
    {
      hw_go_idle (self);
      close (self->hw.fd);
      self->hw.fd = -1;
    }
  fpi_device_close_complete (dev, NULL);
}

/* ------------------------------------------------------------------ */
/* GObject                                                             */

static const FpIdEntry id_table[] = {
  { .udev_types = FPI_DEVICE_UDEV_SUBTYPE_SPIDEV, .spi_acpi_id = "GXFP3200" },
  { .udev_types = 0 }
};

static void
fpi_device_gf3206_init (FpiDeviceGf3206 *self)
{
  self->hw.fd = -1;
  self->xfer_buf = g_malloc0 (IMG_LEN);
  self->frame = g_new0 (guint16, NPIX);
  self->bg = g_new0 (guint16, NPIX);
  self->best = g_new0 (guint16, NPIX);
  self->enroll_imgs = g_ptr_array_new_with_free_func (g_free);
}

static void
fpi_device_gf3206_finalize (GObject *obj)
{
  FpiDeviceGf3206 *self = FPI_DEVICE_GF3206 (obj);

  g_free (self->xfer_buf);
  g_free (self->frame);
  g_free (self->bg);
  g_free (self->best);
  g_free (self->probe);
  g_free (self->dump_dir);
  g_ptr_array_unref (self->enroll_imgs);
  g_clear_pointer (&self->match_gallery, g_ptr_array_unref);
  G_OBJECT_CLASS (fpi_device_gf3206_parent_class)->finalize (obj);
}

static void
fpi_device_gf3206_class_init (FpiDeviceGf3206Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  dev_class->id = "gf3206";
  dev_class->full_name = "Goodix GF3206 SPI Fingerprint Sensor";
  dev_class->type = FP_DEVICE_TYPE_UDEV;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = ENROLL_STAGES;

  dev_class->open = gf3206_open;
  dev_class->close = gf3206_close;
  dev_class->enroll = gf3206_enroll;
  dev_class->verify = gf3206_verify_identify;
  dev_class->identify = gf3206_verify_identify;
  dev_class->cancel = gf3206_cancel;

  G_OBJECT_CLASS (klass)->finalize = fpi_device_gf3206_finalize;
}

/* TOD entry point */
G_MODULE_EXPORT GType
fpi_tod_shared_driver_get_type (void)
{
  return fpi_device_gf3206_get_type ();
}
