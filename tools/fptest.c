/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* fptest - exercise a libfprint device through the public API.
 *   fptest list
 *   fptest capture out.pgm
 *   fptest enroll print.bin
 *   fptest verify print.bin [times]
 * Run with FP_TOD_DRIVERS_DIR=<dir with the driver .so> to test a TOD
 * driver without installing it. */
#include <fprint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void enroll_progress (FpDevice *dev, gint stage, FpPrint *print, gpointer data, GError *error)
{
  if (error)
    printf ("  stage %d: retry (%s) - lift and touch again\n", stage, error->message);
  else
    printf ("  stage %d/%d done - lift and touch again\n", stage, fp_device_get_nr_enroll_stages (dev));
  fflush (stdout);
}

static FpDevice *get_device (FpContext *ctx)
{
  GPtrArray *devs = fp_context_get_devices (ctx);
  for (guint i = 0; i < devs->len; i++)
    printf ("device %u: %s [%s]\n", i, fp_device_get_name (devs->pdata[i]), fp_device_get_driver (devs->pdata[i]));
  for (guint i = 0; i < devs->len; i++)
    if (!strcmp (fp_device_get_driver (devs->pdata[i]), "gf3206"))
      return devs->pdata[i];
  return NULL;
}

int main (int argc, char **argv)
{
  g_autoptr(FpContext) ctx = fp_context_new ();
  g_autoptr(GError) err = NULL;
  FpDevice *dev;

  if (argc < 2)
    goto usage;
  dev = get_device (ctx);
  if (!strcmp (argv[1], "list"))
    return dev ? 0 : 1;
  if (!dev)
    {
      fprintf (stderr, "no gf3206 device found\n");
      return 1;
    }
  if (!fp_device_open_sync (dev, NULL, &err))
    {
      fprintf (stderr, "open: %s\n", err->message);
      return 1;
    }

  if (!strcmp (argv[1], "capture") && argc > 2)
    {
      printf ("touch the sensor\n"); fflush (stdout);
      g_autoptr(FpImage) img = fp_device_capture_sync (dev, TRUE, NULL, &err);
      if (!img) { fprintf (stderr, "capture: %s\n", err->message); return 1; }
      gsize len;
      const guchar *d = fp_image_get_data (img, &len);
      FILE *f = fopen (argv[2], "wb");
      fprintf (f, "P5\n%u %u\n255\n", fp_image_get_width (img), fp_image_get_height (img));
      fwrite (d, 1, len, f);
      fclose (f);
      GPtrArray *m = fp_image_get_minutiae (img);
      printf ("wrote %s (%ux%u), %u minutiae\n", argv[2], fp_image_get_width (img), fp_image_get_height (img), m ? m->len : 0);
    }
  else if (!strcmp (argv[1], "enroll") && argc > 2)
    {
      FpPrint *tmpl = fp_print_new (dev);
      fp_print_set_finger (tmpl, FP_FINGER_RIGHT_INDEX);
      printf ("enrolling: touch the sensor %d times, lifting in between\n", fp_device_get_nr_enroll_stages (dev));
      fflush (stdout);
      g_autoptr(FpPrint) p = fp_device_enroll_sync (dev, tmpl, NULL, enroll_progress, NULL, &err);
      if (!p) { fprintf (stderr, "enroll: %s\n", err->message); return 1; }
      guchar *data; gsize len;
      if (!fp_print_serialize (p, &data, &len, &err)) { fprintf (stderr, "serialize: %s\n", err->message); return 1; }
      g_file_set_contents (argv[2], (char *) data, len, NULL);
      g_free (data);
      printf ("enrolled, saved to %s\n", argv[2]);
    }
  else if (!strcmp (argv[1], "verify") && argc > 2)
    {
      g_autofree gchar *data = NULL; gsize len;
      if (!g_file_get_contents (argv[2], &data, &len, &err)) { fprintf (stderr, "%s\n", err->message); return 1; }
      g_autoptr(FpPrint) p = fp_print_deserialize ((guchar *) data, len, &err);
      if (!p) { fprintf (stderr, "deserialize: %s\n", err->message); return 1; }
      int times = argc > 3 ? atoi (argv[3]) : 1, ok = 0;
      for (int i = 0; i < times; i++)
        {
          gboolean match = FALSE;
          g_clear_error (&err);
          printf ("verify %d/%d: touch the sensor\n", i + 1, times); fflush (stdout);
          if (!fp_device_verify_sync (dev, p, NULL, NULL, NULL, &match, NULL, &err))
            { printf ("  error/retry: %s\n", err->message); continue; }
          printf ("  %s\n", match ? "MATCH" : "no match");
          ok += match;
        }
      printf ("%d/%d matched\n", ok, times);
    }
  else
    goto usage;

  fp_device_close_sync (dev, NULL, NULL);
  return 0;
usage:
  fprintf (stderr, "usage: fptest list | capture out.pgm | enroll print.bin | verify print.bin [n]\n");
  return 2;
}
