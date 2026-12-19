/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Small-sensor matcher for the Goodix GF3206; see gf3206-match.h.
 */
#include "gf3206-match.h"

#include <cmath>
#include <vector>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/calib3d.hpp>

/* tuning: chosen with tools/gfeval on a collected dataset */
static const int    SCALE      = 3;
static const double RATIO      = 0.85;
static const double RANSAC_PX  = 10.0;      /* at SCALE */
static const int    BLOCK      = 6;
static const double BLOCK_TOUCH = 100.0;

/* decision rule */
static const int    ACC_INL     = 4;
static const double ACC_NCC     = 0.75;
static const double ACC_OVERLAP = 0.20;
static const int    ACC_INL_HI  = 12;
static const double ACC_NCC_HI  = 0.40;

struct GfFeat
{
  std::vector<cv::KeyPoint> kp;
  cv::Mat des;
  cv::Mat e;            /* CV_32F ridge image, 0 outside mask */
  cv::Mat mask;         /* CV_8U 0/1 */
};

extern "C" double
gf_enhance (const uint16_t *raw, const uint16_t *bg, uint8_t *img8, uint8_t *mask_out)
{
  cv::Mat d (GF_H, GF_W, CV_32F);

  for (int i = 0; i < GF_NPIX; i++)
    d.at<float> (i) = std::max (0.0f, (float) bg[i] - (float) raw[i]);

  /* contact mask from 6x6 block means */
  cv::Mat mask = cv::Mat::zeros (GF_H, GF_W, CV_8U);
  int bh = GF_H / BLOCK, bw = GF_W / BLOCK, touched = 0;
  for (int by = 0; by < bh; by++)
    for (int bx = 0; bx < bw; bx++)
      {
        cv::Rect r (bx * BLOCK, by * BLOCK, BLOCK, BLOCK);
        if (cv::mean (d (r))[0] > BLOCK_TOUCH)
          {
            mask (r).setTo (1);
            touched++;
          }
      }
  cv::erode (mask, mask, cv::Mat::ones (3, 3, CV_8U));

  cv::Mat mu, mu2, sd, e;
  cv::blur (d, mu, cv::Size (11, 11));
  cv::blur (d.mul (d), mu2, cv::Size (11, 11));
  cv::max (mu2 - mu.mul (mu), 1.0, sd);
  cv::sqrt (sd, sd);
  sd += 20.0;
  e = (d - mu) / sd;
  cv::GaussianBlur (e, e, cv::Size (3, 3), 0.7);

  for (int i = 0; i < GF_NPIX; i++)
    {
      float v = mask.at<uint8_t> (i) ? e.at<float> (i) : 0.0f;
      img8[i] = (uint8_t) std::lround (std::min (255.0f, std::max (0.0f, 128.0f + 60.0f * v)));
      mask_out[i] = mask.at<uint8_t> (i);
    }
  return (double) touched / (bh * bw);
}

extern "C" GfFeat *
gf_feat_new (const uint8_t *img8, const uint8_t *mask8)
{
  static thread_local cv::Ptr<cv::SIFT> sift = cv::SIFT::create (0, 3, 0.02, 20);
  GfFeat *f = new GfFeat;
  cv::Mat g (GF_H, GF_W, CV_8U, (void *) img8);
  cv::Mat m (GF_H, GF_W, CV_8U, (void *) mask8);
  cv::Mat gs, ms;

  m.copyTo (f->mask);
  g.convertTo (f->e, CV_32F, 1.0 / 60.0, -128.0 / 60.0);
  f->e.setTo (0, f->mask == 0);

  cv::resize (g, gs, cv::Size (), SCALE, SCALE, cv::INTER_CUBIC);
  cv::resize (m, ms, cv::Size (), SCALE, SCALE, cv::INTER_NEAREST);
  cv::erode (ms, ms, cv::Mat::ones (9, 9, CV_8U));
  sift->detectAndCompute (gs, ms, f->kp, f->des);
  return f;
}

extern "C" int
gf_feat_count (const GfFeat *f)
{
  return (int) f->kp.size ();
}

extern "C" void
gf_feat_free (GfFeat *f)
{
  delete f;
}

extern "C" GfPair
gf_compare (const GfFeat *a, const GfFeat *b)
{
  GfPair p = { 0, 0.0, 0.0 };

  if (a->kp.size () < 3 || b->kp.size () < 3)
    return p;

  cv::BFMatcher bf (cv::NORM_L2);
  std::vector<std::vector<cv::DMatch>> knn;
  bf.knnMatch (b->des, a->des, knn, 2);

  std::vector<cv::Point2f> src, dst;
  for (auto &k : knn)
    if (k.size () == 2 && k[0].distance < RATIO * k[1].distance)
      {
        src.push_back (b->kp[k[0].queryIdx].pt * (1.0f / SCALE));
        dst.push_back (a->kp[k[0].trainIdx].pt * (1.0f / SCALE));
      }
  if (src.size () < 3)
    return p;

  std::vector<uchar> inl;
  cv::theRNG ().state = 0x9e3779b97f4a7c15ULL;   /* deterministic RANSAC */
  cv::Mat M = cv::estimateAffinePartial2D (src, dst, inl, cv::RANSAC, RANSAC_PX / SCALE);
  if (M.empty ())
    return p;
  double s = std::hypot (M.at<double> (0, 0), M.at<double> (1, 0));
  if (s < 0.85 || s > 1.15)
    return p;
  p.inliers = cv::countNonZero (inl);

  cv::Mat wb, wm, mf;
  b->mask.convertTo (mf, CV_32F);
  cv::warpAffine (b->e, wb, M, a->e.size ());
  cv::warpAffine (mf, wm, M, a->e.size (), cv::INTER_NEAREST);
  cv::Mat ov = (wm > 0.5) & (a->mask > 0);
  int n = cv::countNonZero (ov);
  p.overlap = (double) n / GF_NPIX;
  if (n < 200)
    return p;

  double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
  for (int i = 0; i < GF_NPIX; i++)
    if (ov.at<uchar> (i))
      {
        double x = a->e.at<float> (i), y = wb.at<float> (i);
        sx += x; sy += y; sxx += x * x; syy += y * y; sxy += x * y;
      }
  double cxx = sxx - sx * sx / n, cyy = syy - sy * sy / n, cxy = sxy - sx * sy / n;
  p.ncc = cxy / std::sqrt (std::max (cxx * cyy, 1e-12));
  return p;
}

extern "C" int
gf_accept (GfPair p)
{
  return (p.inliers >= ACC_INL && p.ncc >= ACC_NCC && p.overlap >= ACC_OVERLAP) ||
         (p.inliers >= ACC_INL_HI && p.ncc >= ACC_NCC_HI);
}
