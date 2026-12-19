/* SPDX-License-Identifier: LGPL-2.1-or-later */
// gf3206 - userspace probe/capture tool for the Goodix GF3206 ("Milan G")
// SPI fingerprint sensor (ACPI GXFP3200), via Linux spidev.
// Protocol reverse engineered from the Windows driver; see PROTOCOL.md.
//
//   gf3206 [-d /dev/spidevX.Y] id          read chip id only (no register writes)
//   gf3206 [-d ...] otp                     read 32-byte OTP calibration block
//   gf3206 [-d ...] capture out.pgm [n]     init + capture n frames (default 1)
//
// Build: gcc -O2 -Wall -o gf3206 gf3206.c

#include <errno.h>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define IMG_LEN   0x4624          /* bytes read from 0xAAAA */
#define RAW_ROWS  176
#define RAW_COLS  54
#define ROW_DATA  82              /* packed bytes per row */

static int fd = -1;
static int verbose;

static void msleep(int ms) { usleep(ms * 1000); }

static void die(const char *m) { perror(m); exit(1); }

static int xfer(const uint8_t *tx, size_t tlen, uint8_t *rx, size_t rlen)
{
	struct spi_ioc_transfer t[2];
	memset(t, 0, sizeof t);
	t[0].tx_buf = (uintptr_t)tx;
	t[0].len = tlen;
	int n = 1;
	if (rx && rlen) {
		t[1].rx_buf = (uintptr_t)rx;
		t[1].len = rlen;
		n = 2;
	}
	if (ioctl(fd, SPI_IOC_MESSAGE(n), t) < 0) {
		perror("SPI_IOC_MESSAGE");
		return -1;
	}
	return 0;
}

static int cmd(uint8_t c)
{
	if (verbose) fprintf(stderr, "cmd %02x\n", c);
	return xfer(&c, 1, NULL, 0);
}

static int wr16(uint16_t a, uint16_t v)
{
	uint8_t b[7] = { 0xf0, a >> 8, a, 0x00, 0x01, v >> 8, v };
	if (verbose) fprintf(stderr, "w %03x=%04x\n", a, v);
	return xfer(b, 7, NULL, 0);
}

static int rd(uint16_t a, uint8_t *buf, size_t n)
{
	uint8_t s[3] = { 0xf0, a >> 8, a }, f1 = 0xf1;
	if (xfer(s, 3, NULL, 0)) return -1;
	return xfer(&f1, 1, buf, n);
}

static int rd16(uint16_t a, uint16_t *v)
{
	uint8_t b[2];
	if (rd(a, b, 2)) return -1;
	*v = b[0] << 8 | b[1];
	if (verbose) fprintf(stderr, "r %03x=%04x\n", a, *v);
	return 0;
}

/* ---- chip id ---- */
static uint32_t read_chip_id(void)
{
	uint8_t b[4] = { 0 };
	rd(0x0000, b, 4);
	printf("raw id bytes: %02x %02x %02x %02x\n", b[0], b[1], b[2], b[3]);
	return (uint32_t)b[2] << 24 | b[3] << 16 | b[0] << 8 | b[1];
}

/* ---- wake to idle (FUN_18000c00c) ---- */
static int wake_idle(void)
{
	uint16_t v = 0;
	for (int i = 0; i < 6; i++) {
		cmd(0xc0);
		msleep(1);
		rd16(0x000e, &v);
		if (v == 0x0010) {
			uint16_t st;
			rd16(0x126, &st);
			wr16(0x124, 0x00ff);
			return 0;
		}
	}
	fprintf(stderr, "wake_idle: reg 0x0e = %04x (expected 0010)\n", v);
	return -1;
}

/* ---- config tables (FUN_18000b128) ---- */
static const uint16_t cfg_init[][2] = {
	{0x0ba,0x8001},{0x0ca,0x0000},{0x084,0xc6c8},{0x086,0xc6ce},{0x088,0xc7bf},
	{0x08a,0xcfc3},{0x08c,0xc8c8},{0x08e,0xc9c9},{0x090,0xbfbf},{0x092,0xc2c2},
	{0x094,0xc000},{0x096,0xc200},{0x098,0x0000},{0x09a,0x0000},{0x0d2,0x0000},
	{0x0d4,0x0000},{0x0d6,0x0000},{0x0d8,0x0000},{0x050,0x0501},{0x0d0,0x0000},
	{0x070,0x0000},{0x072,0x5678},{0x074,0x1234},{0x026,0x1200},{0x012,0x0403},
	{0x020,0x4010},
};
static const uint16_t cfg_image[][2] = {
	{0x12a,0x0008},{0x05c,0x0080},{0x052,0x0008},{0x054,0x0100},{0x066,0x0200},
	{0x07c,0x4401},{0x228,0x0000},{0x070,0x0001},{0x072,0x5678},{0x074,0x1234},
};
#define LOAD(t) load_cfg(t, sizeof(t) / sizeof(t[0]))
static int load_cfg(const uint16_t (*t)[2], size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (wr16(t[i][0], t[i][1])) return -1;
	return 0;
}

/* ---- OTP (FUN_180009ba0) ---- */
static uint8_t otp_byte(uint16_t bank, uint16_t idx)
{
	uint16_t v = 0;
	wr16(0x102, 0x20); wr16(0x104, bank);
	wr16(0x102, 0x21); wr16(0x102, 0x20);
	wr16(0x104, idx << 8);
	wr16(0x102, 0x22); wr16(0x102, 0x20);
	rd16(0x106, &v);
	return v & 0xff;
}

static void read_otp(uint8_t otp[32])
{
	for (int k = 0; k < 32; k++)
		otp[k] = otp_byte(k >> 2, k & 3);
}

/* ---- CRC-32/MPEG-2 (FUN_18000167c / FUN_1800016c0) ---- */
static uint32_t crc32_mpeg2(const uint8_t *p, size_t n)
{
	uint32_t c = 0xffffffff;
	while (n--) {
		c ^= (uint32_t)*p++ << 24;
		for (int i = 0; i < 8; i++)
			c = (c & 0x80000000) ? (c << 1) ^ 0x04c11db7 : c << 1;
	}
	return c;
}

/* ---- descrambler PRNG (FUN_180006f0c), verbatim ---- */
static uint32_t prng_state;
static uint16_t prng_next(void)
{
	uint32_t p = prng_state, u = p >> 1 ^ p;
	prng_state = (((p << 10 ^ p) << 20 ^ u) & 0xc0000000) * 2 | p >> 1;
	uint32_t lo = ((((((p & 0x1000000) >> 6 | (p >> 7 ^ p) & 0x80000) >> 1 |
	                  (p >> 15 ^ p) & 0x4000) >> 2 | p & 0x2000) >> 3 |
	                (p >> 16 ^ p << 3) & 0x4000 | (p >> 9 ^ p << 8) & 0x800 |
	                (p << 6 ^ p >> 7) & 0x100 | (p & 0x100) << 7) >> 8);
	uint32_t hi = ((((((p >> 15 & 0x2000) >> 1 | p & 0x20000) >> 2 | p & 0x1000) >> 7 |
	                 (p >> 14 ^ p) & 0x200) >> 1 | u & 0x40 | p & 0x20) >> 1 |
	               (p >> 20 ^ p * 2) & 4 | p & 1) * 0x100;
	return (uint16_t)(lo + hi);
}

static void descramble(uint8_t *buf, size_t len, uint32_t seed)
{
	prng_state = seed;
	for (size_t i = 0; i < (len - 4) / 2; i++) {
		uint16_t w = buf[2 * i] | buf[2 * i + 1] << 8;
		w ^= prng_next();
		buf[2 * i] = w; buf[2 * i + 1] = w >> 8;
	}
}

/* ---- unpack 12-bit pixels (FUN_18000a7dc, param_6 == 0) + transpose ---- */
static void unpack(const uint8_t *buf, size_t len, uint16_t out[RAW_COLS][RAW_ROWS])
{
	size_t stride = (len - 4) / RAW_ROWS;
	for (int r = 0; r < RAW_ROWS; r++) {
		const uint8_t *b = buf + r * stride;
		int px = 0;
		for (int o = 0; o < ROW_DATA && px < RAW_COLS; ) {
			uint16_t p[4];
			p[0] = (b[o] << 8 | b[o + 1]) & 0xfff;
			p[1] = b[o + 3] << 4 | b[o] >> 4;
			int n = 2;
			if (px % RAW_COLS != RAW_COLS - 2) {
				p[2] = (b[o + 5] << 8 | b[o + 2]) & 0xfff;
				p[3] = b[o + 4] << 4 | b[o + 5] >> 4;
				n = 4;
			}
			for (int i = 0; i < n && px < RAW_COLS; i++)
				out[px++][r] = p[i];
			o += (n == 4) ? 6 : 4;
		}
	}
}

static int wait_status(uint16_t want, int timeout_ms, uint16_t *got)
{
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		uint16_t st = 0;
		rd16(0x126, &st);
		if (st & 0x7ff) {
			wr16(0x124, st);
			if ((st & 0x7ff) == want) { *got = st; return 0; }
			fprintf(stderr, "status %04x (waiting for %04x)\n", st, want);
		}
		clock_gettime(CLOCK_MONOTONIC, &t);
		if ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 > timeout_ms)
			return -1;
		msleep(2);
	}
}

static int wait_finger; /* -w: wait up to 30 s for a finger, save when image changes */

static int capture(const char *path, int frames)
{
	static uint8_t buf[IMG_LEN];
	static uint16_t img[RAW_COLS][RAW_ROWS];
	uint16_t st;

	cmd(0xc0); msleep(10);
	wr16(0x124, 0x0500); wr16(0x204, 0x0000);
	if (wake_idle()) return -1;

	uint8_t otp[32];
	read_otp(otp);
	uint16_t reg5c = 0, reg82hi = 0;
	if (otp[0x16] && otp[0x16] + otp[0x17] == 0xff) {
		reg5c = ((otp[0x16] >> 4) + 1) * 16;
		reg82hi = ((((otp[0x16] & 0xf) + 2) * 0x6400 / reg5c) / 3) >> 4;
	}
	printf("otp tuning: reg5c=%#x reg82hi=%#x\n", reg5c, reg82hi);

	LOAD(cfg_init);

	FILE *f = fopen(path, "wb");
	if (!f) die(path);
	fprintf(f, "P5\n%d %d\n4095\n", RAW_ROWS, RAW_COLS * frames);

	static uint16_t bg[RAW_COLS][RAW_ROWS];
	int saved = 0, total = 0;
	for (int fr = 0; saved < frames; fr++) {
		if (wake_idle()) return -1;
		LOAD(cfg_image);
		wr16(0x066, 0x0200);
		if (reg5c) wr16(0x05c, reg5c);
		cmd(0xc2);
		msleep(1);
		wr16(0x054, 0x0110);
		if (wait_status(0x008, 2000, &st)) {
			fprintf(stderr, "timeout waiting for image\n");
			return -1;
		}
		if (rd(0xaaaa, buf, IMG_LEN)) return -1;
		size_t n = IMG_LEN - 4;
		uint32_t want = (uint32_t)buf[n + 2] << 24 | buf[n + 3] << 16 | buf[n] << 8 | buf[n + 1];
		uint32_t crc = crc32_mpeg2(buf, n);
		if (crc != want || verbose) printf("frame %d: crc %s (%08x vs %08x)\n", fr, crc == want ? "OK" : "FAILED", crc, want);

		uint16_t k72 = 0, k74 = 0;
		rd16(0x072, &k72); rd16(0x074, &k74);
		descramble(buf, IMG_LEN, (uint32_t)k74 << 16 | k72);
		unpack(buf, IMG_LEN, img);
		total++;
		if (wait_finger) {
			if (fr == 0) {
				memcpy(bg, img, sizeof bg);
				printf("background captured - touch the sensor now\n");
				fflush(stdout);
				continue;
			}
			long d = 0;
			for (int r = 0; r < RAW_COLS; r++)
				for (int c = 0; c < RAW_ROWS; c++)
					d += abs((int)img[r][c] - (int)bg[r][c]);
			d /= RAW_COLS * RAW_ROWS;
			if (verbose || fr % 48 == 0) printf("frame %d mean diff %ld\n", fr, d);
			if (d < 150) {
				if (fr > 1500) { fprintf(stderr, "no finger detected within 60 s\n"); return -1; }
				continue;
			}
			printf("finger detected (mean diff %ld)\n", d);
		}
		saved++;

		for (int r = 0; r < RAW_COLS; r++)
			for (int c = 0; c < RAW_ROWS; c++) {
				uint16_t v = img[r][c];
				fputc(v >> 8, f); fputc(v & 0xff, f);
			}
		char raw[256];
		snprintf(raw, sizeof raw, "%s.%d.raw", path, saved - 1);
		FILE *rf = fopen(raw, "wb");
		if (rf) { fwrite(buf, 1, IMG_LEN, rf); fclose(rf); }
	}
	fclose(f);
	cmd(0xc0);
	printf("wrote %s\n", path);
	return 0;
}

/* ---- dataset collection: one 16-bit PGM per touch plus its background ---- */
static int grab(uint8_t *buf, uint16_t img[RAW_COLS][RAW_ROWS], uint16_t reg5c)
{
	uint16_t st;
	for (int attempt = 0; attempt < 3; attempt++) {
		if (wake_idle()) return -1;
		LOAD(cfg_image);
		wr16(0x066, 0x0200);
		if (reg5c) wr16(0x05c, reg5c);
		cmd(0xc2);
		msleep(1);
		wr16(0x054, 0x0110);
		if (wait_status(0x008, 2000, &st)) return -1;
		if (rd(0xaaaa, buf, IMG_LEN)) return -1;
		size_t n = IMG_LEN - 4;
		uint32_t want = (uint32_t)buf[n + 2] << 24 | buf[n + 3] << 16 | buf[n] << 8 | buf[n + 1];
		if (crc32_mpeg2(buf, n) != want) continue;
		uint16_t k72 = 0, k74 = 0;
		rd16(0x072, &k72); rd16(0x074, &k74);
		descramble(buf, IMG_LEN, (uint32_t)k74 << 16 | k72);
		unpack(buf, IMG_LEN, img);
		return 0;
	}
	return -1;
}

/* fraction of 6x6 blocks (inside the 1 px dead border) darker than bg by > 100 */
static double coverage(uint16_t bg[RAW_COLS][RAW_ROWS], uint16_t img[RAW_COLS][RAW_ROWS], double *bright)
{
	int cov = 0, br = 0, tot = 0;
	for (int by = 1; by + 6 <= RAW_COLS - 1; by += 6)
		for (int bx = 1; bx + 6 <= RAW_ROWS - 1; bx += 6) {
			long s = 0;
			for (int y = by; y < by + 6; y++)
				for (int x = bx; x < bx + 6; x++)
					s += (int)bg[y][x] - (int)img[y][x];
			s /= 36;
			cov += s > 100; br += s < -100; tot++;
		}
	if (bright) *bright = (double)br / tot;
	return (double)cov / tot;
}

static void save16(const char *path, uint16_t a[RAW_COLS][RAW_ROWS])
{
	FILE *f = fopen(path, "wb");
	if (!f) die(path);
	fprintf(f, "P5\n%d %d\n4095\n", RAW_ROWS, RAW_COLS);
	for (int r = 0; r < RAW_COLS; r++)
		for (int c = 0; c < RAW_ROWS; c++) { fputc(a[r][c] >> 8, f); fputc(a[r][c] & 0xff, f); }
	fclose(f);
}

static int collect(const char *dir, int count)
{
	static uint8_t buf[IMG_LEN];
	static uint16_t img[RAW_COLS][RAW_ROWS], bg[RAW_COLS][RAW_ROWS], best[RAW_COLS][RAW_ROWS];
	char path[512];

	cmd(0xc0); msleep(10);
	wr16(0x124, 0x0500); wr16(0x204, 0x0000);
	if (wake_idle()) return -1;
	uint8_t otp[32];
	read_otp(otp);
	uint16_t reg5c = 0;
	if (otp[0x16] && otp[0x16] + otp[0x17] == 0xff)
		reg5c = ((otp[0x16] >> 4) + 1) * 16;
	LOAD(cfg_init);
	if (grab(buf, bg, reg5c)) return -1;

	int start = 0;
	for (;; start++) {
		snprintf(path, sizeof path, "%s/%03d.pgm", dir, start);
		if (access(path, F_OK)) break;
	}
	for (int k = start; k < start + count; k++) {
		double br;
		printf("[%d/%d] touch the sensor\n", k - start + 1, count);
		fflush(stdout);
		/* wait for finger, tracking background drift */
		for (;;) {
			if (grab(buf, img, reg5c)) return -1;
			double c = coverage(bg, img, &br);
			if (c >= 0.15) break;
			if (br > 0.3) memcpy(bg, img, sizeof bg);
			else if (c < 0.05)
				for (int r = 0; r < RAW_COLS; r++)
					for (int x = 0; x < RAW_ROWS; x++) bg[r][x] = (bg[r][x] * 7 + img[r][x] + 4) / 8;
			msleep(40);
		}
		/* settle: keep the best covered frame */
		double bc = -1, prev = 0;
		for (int n = 1; n <= 10; n++) {
			double c = coverage(bg, img, NULL);
			if (c > bc) { bc = c; memcpy(best, img, sizeof best); }
			if (c < 0.05 || (n >= 3 && c <= prev + 0.02)) break;
			prev = c;
			if (grab(buf, img, reg5c)) return -1;
		}
		snprintf(path, sizeof path, "%s/%03d.pgm", dir, k);
		save16(path, best);
		snprintf(path, sizeof path, "%s/%03d-bg.pgm", dir, k);
		save16(path, bg);
		printf("      saved (coverage %.0f%%)%s - lift your finger\n", bc * 100, bc < 0.35 ? " LOW" : "");
		fflush(stdout);
		int off = 0;
		while (off < 2) {
			msleep(40);
			if (grab(buf, img, reg5c)) return -1;
			off = coverage(bg, img, NULL) < 0.05 ? off + 1 : 0;
		}
	}
	cmd(0xc0);
	printf("done: %d touches in %s\n", count, dir);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/spidev0.0";
	int opt;
	while ((opt = getopt(argc, argv, "d:vw")) != -1) {
		if (opt == 'd') dev = optarg;
		else if (opt == 'w') wait_finger = 1;
		else if (opt == 'v') verbose = 1;
		else goto usage;
	}
	if (optind >= argc) goto usage;

	fd = open(dev, O_RDWR);
	if (fd < 0) die(dev);
	uint8_t mode; uint32_t speed;
	ioctl(fd, SPI_IOC_RD_MODE, &mode);
	ioctl(fd, SPI_IOC_RD_MAX_SPEED_HZ, &speed);
	printf("%s: mode %u, %u Hz\n", dev, mode, speed);

	const char *c = argv[optind];
	if (!strcmp(c, "id")) {
		cmd(0xc0);
		msleep(10);
		uint32_t id = read_chip_id();
		printf("chip id: %08x -> %06x ", id, id >> 8);
		switch (id >> 8) {
		case 0x2202: puts("(Milan F)"); break;
		case 0x2207: puts("(Milan E)"); break;
		case 0x2208: puts("(Milan G, GF3206)"); break;
		default: puts("(unknown)"); return 2;
		}
		uint16_t v = 0;
		rd16(0x000e, &v);
		printf("reg 0x0e: %04x\n", v);
	} else if (!strcmp(c, "otp")) {
		uint8_t otp[32];
		read_otp(otp);
		for (int i = 0; i < 32; i++) printf("%02x%c", otp[i], i % 16 == 15 ? '\n' : ' ');
	} else if (!strcmp(c, "capture") && optind + 1 < argc) {
		int n = optind + 2 < argc ? atoi(argv[optind + 2]) : 1;
		return capture(argv[optind + 1], n < 1 ? 1 : n) ? 1 : 0;
	} else if (!strcmp(c, "collect") && optind + 1 < argc) {
		int n = optind + 2 < argc ? atoi(argv[optind + 2]) : 10;
		char tmp[512];
		snprintf(tmp, sizeof tmp, "%s", argv[optind + 1]);
		for (char *q = tmp + 1; *q; q++)
			if (*q == '/') { *q = 0; mkdir(tmp, 0755); *q = '/'; }
		mkdir(tmp, 0755);
		return collect(argv[optind + 1], n < 1 ? 1 : n) ? 1 : 0;
	} else {
		goto usage;
	}
	return 0;
usage:
	fprintf(stderr, "usage: %s [-v] [-w] [-d /dev/spidevX.Y] id | otp | capture out.pgm [frames] | collect dir [n]\n", argv[0]);
	return 1;
}
