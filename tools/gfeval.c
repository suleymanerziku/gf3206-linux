/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* gfeval DATASET_DIR MAIN_FINGER [gallery_size] : evaluate the C++ matcher.
 * Genuine: probes of MAIN vs a gallery of other MAIN touches (several random
 * splits). Impostor: every touch of every other finger vs every MAIN touch. */
#include "gf3206-match.h"
#include <dirent.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char name[64]; GfFeat *f; double cov; } Img;

static int load16 (const char *p, uint16_t *out)   /* crop to GF_H x GF_W */
{
  gchar *b; gsize len; int w, h, mx, off;
  if (!g_file_get_contents (p, &b, &len, NULL)) return -1;
  sscanf (b, "P5 %d %d %d%n", &w, &h, &mx, &off); off++;
  for (int y = 0; y < GF_H; y++)
    for (int x = 0; x < GF_W; x++)
      {
        const guint8 *q = (guint8 *) b + off + 2 * ((y + 1) * w + x + 1);
        out[y * GF_W + x] = q[0] << 8 | q[1];
      }
  g_free (b);
  return 0;
}

static int load_dir (const char *dir, Img *out, int max)
{
  int n = 0;
  for (int i = 0; i < 1000 && n < max; i++)
    {
      char p[512], pb[512];
      uint16_t raw[GF_NPIX], bg[GF_NPIX];
      uint8_t img[GF_NPIX], mask[GF_NPIX];
      snprintf (p, sizeof p, "%s/%03d.pgm", dir, i);
      snprintf (pb, sizeof pb, "%s/%03d-bg.pgm", dir, i);
      if (load16 (p, raw) || load16 (pb, bg)) break;
      double c = gf_enhance (raw, bg, img, mask);
      if (c < 0.35) continue;
      snprintf (out[n].name, 64, "%03d", i);
      out[n].cov = c;
      out[n].f = gf_feat_new (img, mask);
      n++;
    }
  return n;
}

typedef struct { int lo_inl; double lo_ncc, lo_ov; int hi_inl; double hi_ncc; } Rule;
static int rule_ok (Rule r, GfPair p)
{
  return (p.inliers >= r.lo_inl && p.ncc >= r.lo_ncc && p.overlap >= r.lo_ov) ||
         (p.inliers >= r.hi_inl && p.ncc >= r.hi_ncc);
}
static GfPair GEN[200][200], IMP[200][1000];

int main (int argc, char **argv)
{
  static Img M[200], O[1000];
  int gal = argc > 3 ? atoi (argv[3]) : 15;
  char p[512];
  snprintf (p, sizeof p, "%s/%s", argv[1], argv[2]);
  int nm = load_dir (p, M, 200), no = 0;
  DIR *d = opendir (argv[1]); struct dirent *e;
  while ((e = readdir (d)))
    if (e->d_name[0] != '.' && strcmp (e->d_name, argv[2]))
      {
        snprintf (p, sizeof p, "%s/%s", argv[1], e->d_name);
        int k = load_dir (p, O + no, 1000 - no);
        printf ("%s: %d usable\n", e->d_name, k);
        no += k;
      }
  printf ("%s: %d usable, gallery %d\n", argv[2], nm, gal);

  for (int i = 0; i < nm; i++)
    for (int j = 0; j < nm; j++) GEN[i][j] = gf_compare (M[i].f, M[j].f);
  for (int i = 0; i < nm; i++)
    for (int j = 0; j < no; j++) IMP[i][j] = gf_compare (M[i].f, O[j].f);
  Rule rules[] = { {3, .75, .15, 12, .40}, {4, .75, .15, 12, .40}, {4, .75, .20, 12, .40},
                   {4, .70, .20, 12, .40}, {4, .75, .20, 10, .50}, {5, .75, .20, 12, .40} };
  for (unsigned ri = 0; ri < G_N_ELEMENTS (rules); ri++)
    {
      Rule r = rules[ri];
      int ia = 0; double worst = 0;
      for (int i = 0; i < nm; i++)
        for (int j = 0; j < no; j++)
          ia += rule_ok (r, IMP[i][j]);
      /* impostor margin: best ncc among pairs that pass the inlier/overlap part */
      for (int i = 0; i < nm; i++)
        for (int j = 0; j < no; j++)
          if (IMP[i][j].inliers >= r.lo_inl && IMP[i][j].overlap >= r.lo_ov && IMP[i][j].ncc > worst)
            worst = IMP[i][j].ncc;
      srand (1);
      int acc = 0, tot = 0;
      for (int rep = 0; rep < 30; rep++)
        {
          int idx[200];
          for (int i = 0; i < nm; i++) idx[i] = i;
          for (int i = nm - 1; i > 0; i--) { int k = rand () % (i + 1), t = idx[i]; idx[i] = idx[k]; idx[k] = t; }
          for (int pi = gal; pi < nm; pi++)
            {
              int ok = 0;
              for (int gi = 0; gi < gal && !ok; gi++) ok = rule_ok (r, GEN[idx[gi]][idx[pi]]);
              acc += ok; tot++;
            }
        }
      printf ("rule inl>=%d ncc>=%.2f ov>=%.2f | inl>=%d ncc>=%.2f : genuine %3.0f%%  impostor pairs %d/%d  impostor best ncc %.2f\n",
              r.lo_inl, r.lo_ncc, r.lo_ov, r.hi_inl, r.hi_ncc, 100.0 * acc / tot, ia, nm * no, worst);
    }
  int mi = 0; for (int i = 0; i < nm; i++) for (int j = 0; j < no; j++) if (IMP[i][j].inliers > mi) mi = IMP[i][j].inliers;
  printf ("most keypoint inliers for any impostor pair: %d\n", mi);
  return 0;
  /* impostor: all pairs */
  int imp_acc = 0, imp_tot = 0; GfPair worst = {0};
  for (int i = 0; i < nm; i++)
    for (int j = 0; j < no; j++)
      {
        GfPair r = gf_compare (M[i].f, O[j].f);
        imp_tot++;
        if (gf_accept (r)) imp_acc++;
        if (r.inliers >= 3 && r.ncc > worst.ncc) worst = r;
      }
  printf ("impostor pairs accepted: %d / %d; highest ncc with >=3 inliers: %.2f (inl %d, ov %.2f)\n",
          imp_acc, imp_tot, worst.ncc, worst.inliers, worst.overlap);

  /* genuine: random gallery splits */
  srand (1);
  int acc = 0, tot = 0;
  for (int rep = 0; rep < 20; rep++)
    {
      int idx[200];
      for (int i = 0; i < nm; i++) idx[i] = i;
      for (int i = nm - 1; i > 0; i--) { int k = rand () % (i + 1), t = idx[i]; idx[i] = idx[k]; idx[k] = t; }
      for (int pi = gal; pi < nm; pi++)
        {
          int ok = 0;
          for (int gi = 0; gi < gal && !ok; gi++)
            ok = gf_accept (gf_compare (M[idx[gi]].f, M[idx[pi]].f));
          acc += ok; tot++;
        }
    }
  printf ("genuine touches accepted: %d / %d (%.0f%%)\n", acc, tot, 100.0 * acc / tot);
  return 0;
}
