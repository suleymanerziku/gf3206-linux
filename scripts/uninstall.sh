#!/bin/sh
# Remove the Goodix GF3206 driver, its boot-time setup and its PAM profile. Run as root.
[ "$(id -u)" = 0 ] || { echo "run as root, e.g.: sudo sh $0"; exit 1; }
MULTIARCH=$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || echo x86_64-linux-gnu)
if [ -f /usr/share/pam-configs/fprintd-gf3206 ]; then
  pam-auth-update --disable fprintd-gf3206
  rm -f /usr/share/pam-configs/fprintd-gf3206
fi
rm -f /usr/lib/$MULTIARCH/libfprint-2/tod-1/libfprint-tod-goodix-gf3206.so
rm -f /etc/udev/rules.d/60-goodix-gf3206.rules /etc/modprobe.d/goodix-gf3206-spidev.conf
udevadm control --reload
systemctl stop fprintd 2>/dev/null || true
echo "removed. Enrolled prints remain in /var/lib/fprint (remove with fprintd-delete)."
