# gf3206-linux: Goodix GF3206 SPI fingerprint sensor on Linux

An unofficial, reverse-engineered driver for the **Goodix GF3206** ("Milan G")
fingerprint sensor connected over **SPI** (ACPI id `GXFP3200`), found in the
**ASUS ZenBook UX370UAR** and possibly other laptops. It plugs into Ubuntu's
fingerprint stack: fprintd, GNOME Settings, the login and lock screens, and
optionally sudo.

> **Status: experimental.** It works on one UX370UAR and has been tested on
> one person's fingers. Treat it as a convenience login, not strong security.
> Your password stays the real protection. See [Accuracy](#accuracy).

## Is this my sensor?

```sh
ls /sys/bus/spi/devices/ | grep GXFP3200      # expect: spi-GXFP3200:00
```

A Goodix sensor that shows up in `lsusb` is a different (USB) model and is not
supported here. Only chip id `0x2208` (Milan G) is supported; the driver
refuses other chips. `build/gf3206 id` prints the chip id (see
[Developer tools](#developer-tools)).

## Requirements

- Ubuntu or Debian with libfprint's **TOD** (out-of-tree driver) support,
  package `libfprint-2-tod1`. Ubuntu installs it by default.
- OpenCV 4 runtime: core, imgproc, features2d, calib3d and flann. The
  `-dev` packages below pull it in.

## Build and install

```sh
sudo apt install build-essential pkg-config libfprint-2-tod-dev libglib2.0-dev \
     libopencv-core-dev libopencv-imgproc-dev libopencv-features2d-dev libopencv-calib3d-dev
make driver
sudo sh scripts/install.sh               # add --sudo-pam to also use the fingerprint for sudo
```

Then enroll a finger in **Settings > Users > Fingerprint Login**, or run
`fprintd-enroll`. Enrollment takes 15 touches: shift the finger slightly
each time so different parts of it are recorded. Test with `fprintd-verify`.

`install.sh` installs:

| file | purpose |
|---|---|
| `/usr/lib/<arch>/libfprint-2/tod-1/libfprint-tod-goodix-gf3206.so` | the driver, loaded by libfprint |
| `/etc/udev/rules.d/60-goodix-gf3206.rules` | binds the kernel `spidev` driver to the sensor at boot |
| `/etc/modprobe.d/goodix-gf3206-spidev.conf` | `spidev bufsiz=32768`: one frame (17,956 bytes) must be read in one transfer |
| `/usr/share/pam-configs/fprintd-gf3206` (with `--sudo-pam`) | fingerprint for sudo, 3 tries in 20 s instead of Ubuntu's 1 try in 10 s |

Uninstall with `sudo sh scripts/uninstall.sh`.

## How it works

- **Protocol:** recovered from the Windows driver `gfspi.dll` and documented
  in [PROTOCOL.md](PROTOCOL.md). It covers the register access commands,
  wake-up, configuration tables, the on-chip calibration data (OTP), and
  image capture (CRC-32 check, descrambling, 12-bit unpacking). The status
  register is polled; the interrupt line isn't used.
- **Finger detection:** each frame is compared with a no-finger background
  image, in 6x6 pixel blocks.
- **Matching:** the sensor sees only about 8.6 x 2.6 mm of the finger, so
  each touch has just 1-3 minutiae (ridge endings and splits). libfprint's
  standard matcher (NBIS/Bozorth) can't work with so few. The driver
  therefore has its own matcher in `src/gf3206-match.cpp`, built on OpenCV:
  1. SIFT keypoints on the enhanced ridge image
  2. the Lowe ratio test
  3. a RANSAC similarity transform (shift and rotation)
  4. normalised correlation of the ridge images **at that transform**

  It accepts with ≥ 4 inliers, correlation ≥ 0.75 and overlap ≥ 20%, or
  with ≥ 12 inliers and correlation ≥ 0.40. Correlation is never used on its
  own to search for an alignment: parallel ridges of *different* fingers
  correlate well (up to 0.86 in testing).
- **Templates:** the stored print holds the 15 enrolled ridge images
  (52 x 172 pixels each, about 270 KB).

## Accuracy

Measured on one person with `tools/gfeval`: 28 touches of the enrolled
finger, and 28 touches of three other fingers as impostors.

| | result |
|---|---|
| enrolled finger accepted, per touch (15-touch enrollment) | about 70% (live test: 8 of 10) |
| enrolled finger accepted within 3 tries | about 97%, if touches are independent |
| other fingers accepted | 0 of 784 offline pairs, 0 of 13 live touches |

These numbers come from one person's fingers. The rate at which strangers'
fingers would be accepted is **unknown**. If you can help measure it, see
below.

## Help wanted: measure accuracy on your fingers

```sh
make tools
sudo systemctl stop fprintd
sudo build/gf3206 collect dataset/right-index 30     # the finger you would enroll
sudo build/gf3206 collect dataset/right-middle 10    # other fingers, ideally also another person
sudo build/gf3206 collect dataset/left-index 10
build/gfeval dataset right-index 15
```

Please open an issue with the `gfeval` output: only the numbers, **not the
images**. The `dataset/` files are raw images of your fingerprints, so keep
them private and delete them when you're done.

## Developer tools

| tool | purpose |
|---|---|
| `build/gf3206 id \| otp \| capture out.pgm \| collect dir n` | standalone sensor access over spidev, no libfprint |
| `build/fptest list \| capture \| enroll \| verify` | exercises the driver through libfprint's public API |
| `tools/try.sh enroll \| verify` | runs `fptest` against `build/` without installing |
| `build/gfeval dataset finger [gallery]` | genuine and impostor rates of the matcher on a dataset |
| `build/gfwho dataset dump/NNNN` | which collected finger a saved live touch matches |

Setting `GF3206_DUMP_DIR=/some/dir` makes the driver save every touch as a PGM
image.

## Troubleshooting

```sh
ls -l /dev/spidev*                                   # sensor exposed?
cat /sys/module/spidev/parameters/bufsiz             # expect 32768
readlink /sys/bus/spi/devices/spi-GXFP3200:00/driver # expect .../spidev
fprintd-list $USER
journalctl -u fprintd -b
```

- **`Message too long` (EMSGSIZE):** spidev was loaded with its default
  4 KB buffer. Reboot after installing.
- **The driver stopped loading after an upgrade:** TOD plug-ins are built
  against one libfprint TOD version. Rebuild and reinstall.
- **apt fails to download OpenCV packages (401 from esm.ubuntu.com):** your
  apt prefers Ubuntu Pro (ESM) builds that this machine can't download.
  Install the archive build explicitly: `apt install libopencv-core410=<archive version> ...`
  (see `apt-cache policy libopencv-core410`).

## Legal

This is an independent project, not affiliated with Goodix or ASUS. The
protocol was worked out by analysing the Windows driver, for interoperability
only. The repository contains no Goodix binaries or decompiled source. The
sensor's register tables and the image descrambling routine are implemented
as recovered from that analysis. Use at your own risk.

Licensed under the GNU LGPL, version 2.1 or later (see [LICENSE](LICENSE)),
like libfprint.
