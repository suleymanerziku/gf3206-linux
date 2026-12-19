/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* gfwho DATASET_DIR live/NNNN : which collected finger does a live touch match? */
#include "gf3206-match.h"
#include <dirent.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>

static int load (const char *p, uint16_t *out, int crop)
{
  gchar *b; gsize len; int w, h, mx, off;
  if (!g_file_get_contents (p, &b, &len, NULL)) return -1;
  sscanf (b, "P5 %d %d %d%n", &w, &h, &mx, &off); off++;
  for (int y = 0; y < GF_H; y++)
    for (int x = 0; x < GF_W; x++)
      {
        const guint8 *q = (guint8 *) b + off + 2 * ((y + crop) * w + x + crop);
        out[y * GF_W + x] = q[0] << 8 | q[1];
      }
  g_free (b);
  return 0;
}

static GfFeat *feat (const char *raw, const char *bg, int crop, double *cov)
{
  uint16_t r[GF_NPIX], g[GF_NPIX]; uint8_t img[GF_NPIX], m[GF_NPIX];
  if (load (raw, r, crop) || load (bg, g, crop)) return NULL;
  *cov = gf_enhance (r, g, img, m);
  return gf_feat_new (img, m);
}

int main (int argc, char **argv)
{
  char a[512], b[512]; double cov;
  snprintf (a, sizeof a, "%s-raw.pgm", argv[2]); snprintf (b, sizeof b, "%s-bg.pgm", argv[2]);
  GfFeat *probe = feat (a, b, 0, &cov);
  printf ("%s (coverage %.2f):", strrchr (argv[2], '/') + 1, cov);
  DIR *d = opendir (argv[1]); struct dirent *e;
  while ((e = readdir (d)))
    {
      if (e->d_name[0] == '.') continue;
      int acc = 0, n = 0, best_inl = 0; double best_ncc = 0;
      for (int i = 0; i < 200; i++)
        {
          snprintf (a, sizeof a, "%s/%s/%03d.pgm", argv[1], e->d_name, i);
          snprintf (b, sizeof b, "%s/%s/%03d-bg.pgm", argv[1], e->d_name, i);
          GfFeat *g = feat (a, b, 1, &cov);
          if (!g) break;
          if (cov < 0.35) { gf_feat_free (g); continue; }
          GfPair p = gf_compare (g, probe);
          acc += gf_accept (p); n++;
          if (p.inliers > best_inl) { best_inl = p.inliers; best_ncc = p.ncc; }
          gf_feat_free (g);
        }
      printf ("  %s %d/%d (best %d inl, ncc %.2f)", e->d_name, acc, n, best_inl, best_ncc);
    }
  printf ("\n");
  return 0;
}
