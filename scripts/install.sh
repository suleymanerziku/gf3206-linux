#!/bin/sh
# Install the Goodix GF3206 libfprint TOD driver (run as root after `make driver`).
#   install.sh [--sudo-pam]
#     --sudo-pam   also use the fingerprint for sudo/terminal logins, 3 tries in 20 s
# Undo with scripts/uninstall.sh.
set -e
[ "$(id -u)" = 0 ] || { echo "run as root, e.g.: sudo sh $0"; exit 1; }
R=$(cd "$(dirname "$0")/.." && pwd)
SO=$R/build/libfprint-tod-goodix-gf3206.so
[ -f "$SO" ] || { echo "$SO not found: run 'make driver' first"; exit 1; }
MULTIARCH=$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || echo x86_64-linux-gnu)
TOD=/usr/lib/$MULTIARCH/libfprint-2/tod-1

install -D -m 644 "$SO" "$TOD/libfprint-tod-goodix-gf3206.so"
install -D -m 644 "$R/data/60-goodix-gf3206.rules" /etc/udev/rules.d/60-goodix-gf3206.rules
install -D -m 644 "$R/data/goodix-gf3206-spidev.conf" /etc/modprobe.d/goodix-gf3206-spidev.conf
udevadm control --reload

if [ "$1" = "--sudo-pam" ]; then
  install -D -m 644 "$R/data/fprintd-gf3206.pam-config" /usr/share/pam-configs/fprintd-gf3206
  pam-auth-update --disable fprintd
  pam-auth-update --enable fprintd-gf3206
fi

systemctl stop fprintd 2>/dev/null || true

# take effect now if the sensor is present: rebind spidev with the larger buffer
if [ -e /sys/bus/spi/devices/spi-GXFP3200:00 ]; then
  if [ "$(cat /sys/module/spidev/parameters/bufsiz 2>/dev/null)" != 32768 ]; then
    echo spi-GXFP3200:00 > /sys/bus/spi/drivers/spidev/unbind 2>/dev/null || true
    modprobe -r spidev 2>/dev/null || true
  fi
  modprobe spidev
  udevadm trigger --action=add /sys/bus/spi/devices/spi-GXFP3200:00
  udevadm settle
fi
echo "installed. Enroll in Settings > Users > Fingerprint Login, or: fprintd-enroll"
