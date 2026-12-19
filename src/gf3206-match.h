/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Small-sensor fingerprint matcher for the Goodix GF3206 (C API over OpenCV).
 *
 * Images are the 52 x 172 area inside the sensor's dead border.
 * Matching: SIFT keypoints on the enhanced ridge image (3x upscaled), Lowe
 * ratio test, RANSAC similarity transform, then the normalised correlation
 * of the ridge images at that transform. Correlation alone is not used for
 * alignment search: parallel ridges of different fingers correlate well.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GF_W 172
#define GF_H 52
#define GF_NPIX (GF_W * GF_H)

typedef struct
{
  int    inliers;               /* RANSAC inliers of keypoint matches */
  double ncc;                   /* ridge correlation at that transform */
  double overlap;               /* overlap / gallery image area */
} GfPair;

/* raw, bg: GF_H x GF_W 12-bit pixels. Writes the 8-bit ridge image and a 0/1
 * contact mask; returns the touched fraction of the sensor (0..1). */
double gf_enhance (const uint16_t *raw, const uint16_t *bg, uint8_t *img8, uint8_t *mask);

typedef struct GfFeat GfFeat;

GfFeat *gf_feat_new (const uint8_t *img8, const uint8_t *mask);
int     gf_feat_count (const GfFeat *f);
void    gf_feat_free (GfFeat *f);

GfPair  gf_compare (const GfFeat *gallery, const GfFeat *probe);
int     gf_accept (GfPair p);

#ifdef __cplusplus
}
#endif
