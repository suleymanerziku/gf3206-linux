/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* GF3206 hardware layer: spidev protocol, recovered from gfspi.dll (see
 * ../PROTOCOL.md). Included by gf3206-tod.c; runs in the worker thread. */

/* ------------------------------------------------------------------ */
/* Low level SPI (worker thread only)                                  */

typedef struct
{
  int      fd;
  int      err;                 /* first errno seen, 0 if none */
  guint16  reg5c;               /* OTP derived gain tuning, 0 if none */
  guint32  prng;
} Hw;

static void
hw_xfer (Hw *hw, const guint8 *tx, size_t tlen, guint8 *rx, size_t rlen)
{
  struct spi_ioc_transfer t[2];
  int n = 1;

  if (hw->err)
    return;

  memset (t, 0, sizeof t);
  t[0].tx_buf = (guintptr) tx;
  t[0].len = tlen;
  if (rx && rlen)
    {
      t[1].rx_buf = (guintptr) rx;
      t[1].len = rlen;
      n = 2;
    }
  if (ioctl (hw->fd, SPI_IOC_MESSAGE (n), t) < 0)
    hw->err = errno ? errno : EIO;
}

static void
hw_cmd (Hw *hw, guint8 c)
{
  hw_xfer (hw, &c, 1, NULL, 0);
}

static void
hw_wr16 (Hw *hw, guint16 a, guint16 v)
{
  guint8 b[7] = { 0xf0, a >> 8, a & 0xff, 0x00, 0x01, v >> 8, v & 0xff };

  hw_xfer (hw, b, sizeof b, NULL, 0);
}

static void
hw_rd (Hw *hw, guint16 a, guint8 *buf, size_t n)
{
  guint8 s[3] = { 0xf0, a >> 8, a & 0xff };
  guint8 f1 = 0xf1;

  hw_xfer (hw, s, 3, NULL, 0);
  hw_xfer (hw, &f1, 1, buf, n);
}

static guint16
hw_rd16 (Hw *hw, guint16 a)
{
  guint8 b[2] = { 0, 0 };

  hw_rd (hw, a, b, 2);
  return b[0] << 8 | b[1];
}

static void
hw_load (Hw *hw, const guint16 (*t)[2], size_t n)
{
  for (size_t i = 0; i < n; i++)
    hw_wr16 (hw, t[i][0], t[i][1]);
}
#define HW_LOAD(hw, t) hw_load (hw, t, G_N_ELEMENTS (t))

/* FUN_18000b128 config tables */
static const guint16 cfg_init[][2] = {
  {0x0ba, 0x8001}, {0x0ca, 0x0000}, {0x084, 0xc6c8}, {0x086, 0xc6ce}, {0x088, 0xc7bf},
  {0x08a, 0xcfc3}, {0x08c, 0xc8c8}, {0x08e, 0xc9c9}, {0x090, 0xbfbf}, {0x092, 0xc2c2},
  {0x094, 0xc000}, {0x096, 0xc200}, {0x098, 0x0000}, {0x09a, 0x0000}, {0x0d2, 0x0000},
  {0x0d4, 0x0000}, {0x0d6, 0x0000}, {0x0d8, 0x0000}, {0x050, 0x0501}, {0x0d0, 0x0000},
  {0x070, 0x0000}, {0x072, 0x5678}, {0x074, 0x1234}, {0x026, 0x1200}, {0x012, 0x0403},
  {0x020, 0x4010},
};
static const guint16 cfg_image[][2] = {
  {0x12a, 0x0008}, {0x05c, 0x0080}, {0x052, 0x0008}, {0x054, 0x0100}, {0x066, 0x0200},
  {0x07c, 0x4401}, {0x228, 0x0000}, {0x070, 0x0001}, {0x072, 0x5678}, {0x074, 0x1234},
};

/* FUN_18000c00c: wake to idle */
static gboolean
hw_wake_idle (Hw *hw)
{
  for (int i = 0; i < 6 && !hw->err; i++)
    {
      hw_cmd (hw, 0xc0);
      g_usleep (1000);
      if (hw_rd16 (hw, 0x000e) == 0x0010)
        {
          hw_rd16 (hw, 0x126);
          hw_wr16 (hw, 0x124, 0x00ff);
          return !hw->err;
        }
    }
  return FALSE;
}

/* FUN_180009ba0: one OTP byte */
static guint8
hw_otp_byte (Hw *hw, guint16 bank, guint16 idx)
{
  hw_wr16 (hw, 0x102, 0x20);
  hw_wr16 (hw, 0x104, bank);
  hw_wr16 (hw, 0x102, 0x21);
  hw_wr16 (hw, 0x102, 0x20);
  hw_wr16 (hw, 0x104, idx << 8);
  hw_wr16 (hw, 0x102, 0x22);
  hw_wr16 (hw, 0x102, 0x20);
  return hw_rd16 (hw, 0x106) & 0xff;
}

static guint32
crc32_mpeg2 (const guint8 *p, size_t n)
{
  guint32 c = 0xffffffff;

  while (n--)
    {
      c ^= (guint32) *p++ << 24;
      for (int i = 0; i < 8; i++)
        c = (c & 0x80000000) ? (c << 1) ^ 0x04c11db7 : c << 1;
    }
  return c;
}

/* FUN_180006f0c, verbatim from the decompile */
static guint16
prng_next (guint32 *state)
{
  guint32 p = *state, u = p >> 1 ^ p;
  guint32 lo, hi;

  *state = (((p << 10 ^ p) << 20 ^ u) & 0xc0000000) * 2 | p >> 1;
  lo = ((((((p & 0x1000000) >> 6 | ((p >> 7 ^ p) & 0x80000)) >> 1 |
          ((p >> 15 ^ p) & 0x4000)) >> 2 | (p & 0x2000)) >> 3 |
        ((p >> 16 ^ p << 3) & 0x4000) | ((p >> 9 ^ p << 8) & 0x800) |
        ((p << 6 ^ p >> 7) & 0x100) | (p & 0x100) << 7) >> 8);
  hi = ((((((p >> 15 & 0x2000) >> 1 | (p & 0x20000)) >> 2 | (p & 0x1000)) >> 7 |
          ((p >> 14 ^ p) & 0x200)) >> 1 | (u & 0x40) | (p & 0x20)) >> 1 |
        ((p >> 20 ^ p * 2) & 4) | (p & 1)) * 0x100;
  return (guint16) (lo + hi);
}

static void
descramble (guint8 *buf, size_t len, guint32 seed)
{
  guint32 st = seed;

  for (size_t i = 0; i < (len - 4) / 2; i++)
    {
      guint16 w = buf[2 * i] | buf[2 * i + 1] << 8;
      w ^= prng_next (&st);
      buf[2 * i] = w & 0xff;
      buf[2 * i + 1] = w >> 8;
    }
}

/* FUN_18000a7dc + transpose + border crop. out is H rows x W cols. */
static void
unpack (const guint8 *buf, guint16 *out)
{
  const size_t stride = (IMG_LEN - 4) / RAW_ROWS;

  for (int r = 0; r < RAW_ROWS; r++)
    {
      const guint8 *b = buf + r * stride;
      int px = 0;

      for (int o = 0; o < ROW_DATA && px < RAW_COLS;)
        {
          guint16 p[4];
          int n = 2;

          p[0] = (b[o] << 8 | b[o + 1]) & 0xfff;
          p[1] = b[o + 3] << 4 | b[o] >> 4;
          if (px != RAW_COLS - 2)
            {
              p[2] = (b[o + 5] << 8 | b[o + 2]) & 0xfff;
              p[3] = b[o + 4] << 4 | b[o + 5] >> 4;
              n = 4;
            }
          for (int i = 0; i < n && px < RAW_COLS; i++, px++)
            {
              /* sensor pixel (row px, col r); crop 1 px border */
              int y = px - 1, x = r - 1;
              if (y >= 0 && y < H && x >= 0 && x < W)
                out[y * W + x] = p[i];
            }
          o += (n == 4) ? 6 : 4;
        }
    }
}

static gboolean
hw_init (Hw *hw, GError **error)
{
  guint8 id[4] = { 0 };
  guint8 otp16, otp17;
  guint32 chip;

  hw_cmd (hw, 0xc0);
  g_usleep (10000);
  hw_wr16 (hw, 0x124, 0x0500);
  hw_wr16 (hw, 0x204, 0x0000);
  hw_rd (hw, 0x0000, id, 4);
  chip = (guint32) id[2] << 24 | id[3] << 16 | id[0] << 8 | id[1];
  if (!hw->err && (chip >> 8) != CHIP_MILAN_G)
    {
      g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED,
                   "Unsupported Goodix chip id %08x", chip);
      return FALSE;
    }
  fp_dbg ("chip id %08x", chip);

  if (!hw_wake_idle (hw))
    goto fail;

  otp16 = hw_otp_byte (hw, 0x16 >> 2, 0x16 & 3);
  otp17 = hw_otp_byte (hw, 0x17 >> 2, 0x17 & 3);
  hw->reg5c = 0;
  if (otp16 && otp16 + otp17 == 0xff)
    hw->reg5c = ((otp16 >> 4) + 1) * 16;
  fp_dbg ("otp tuning reg5c=%#x", hw->reg5c);

  HW_LOAD (hw, cfg_init);
  if (!hw->err)
    return TRUE;

fail:
  g_set_error (error, G_IO_ERROR, hw->err ? g_io_error_from_errno (hw->err) : G_IO_ERROR_TIMED_OUT,
               "GF3206 init failed: %s", hw->err ? g_strerror (hw->err) : "sensor did not reach idle");
  return FALSE;
}

static gboolean
hw_capture (Hw *hw, guint8 *buf, guint16 *frame, GError **error)
{
  for (int attempt = 0; attempt < 3; attempt++)
    {
      gint64 deadline;
      guint16 st = 0;
      guint32 want, crc;
      size_t n = IMG_LEN - 4;

      if (!hw_wake_idle (hw))
        break;
      HW_LOAD (hw, cfg_image);
      hw_wr16 (hw, 0x066, 0x0200);
      if (hw->reg5c)
        hw_wr16 (hw, 0x05c, hw->reg5c);
      hw_cmd (hw, 0xc2);
      g_usleep (1000);
      hw_wr16 (hw, 0x054, 0x0110);

      deadline = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
      for (;;)
        {
          st = hw_rd16 (hw, 0x126);
          if (hw->err)
            break;
          if (st & 0x7ff)
            {
              hw_wr16 (hw, 0x124, st);
              if ((st & 0x7ff) == 0x008)
                break;
              fp_dbg ("unexpected status %04x", st);
            }
          if (g_get_monotonic_time () > deadline)
            {
              g_set_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                           "GF3206: timeout waiting for image");
              return FALSE;
            }
          g_usleep (2000);
        }

      hw_rd (hw, 0xaaaa, buf, IMG_LEN);
      if (hw->err)
        break;

      want = (guint32) buf[n + 2] << 24 | buf[n + 3] << 16 | buf[n] << 8 | buf[n + 1];
      crc = crc32_mpeg2 (buf, n);
      if (crc != want)
        {
          fp_dbg ("frame crc mismatch (%08x vs %08x), retrying", crc, want);
          continue;
        }

      descramble (buf, IMG_LEN, (guint32) hw_rd16 (hw, 0x074) << 16 | hw_rd16 (hw, 0x072));
      if (hw->err)
        break;
      unpack (buf, frame);
      return TRUE;
    }

  if (hw->err)
    g_set_error (error, G_IO_ERROR, g_io_error_from_errno (hw->err),
                 "GF3206 SPI transfer failed: %s%s", g_strerror (hw->err),
                 hw->err == EMSGSIZE ? " (load spidev with bufsiz=32768)" : "");
  else
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "GF3206: image read failed (sensor not idle or CRC errors)");
  return FALSE;
}

