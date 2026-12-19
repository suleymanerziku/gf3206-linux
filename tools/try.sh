#!/bin/sh
# Test the freshly built driver with libfprint, without installing it.
# Needs read/write access to /dev/spidev0.0 (e.g. run as root) and fprintd stopped.
#   tools/try.sh enroll | verify [n]       (print stored in build/test.print)
R=$(cd "$(dirname "$0")/.." && pwd)
export FP_TOD_DRIVERS_DIR=$R/build G_MESSAGES_DEBUG=libfprint-gf3206
P=$R/build/test.print
case "$1" in
  enroll) "$R/build/fptest" enroll "$P" ;;
  verify) "$R/build/fptest" verify "$P" "${2:-1}" ;;
  *) echo "usage: $0 enroll | verify [n]"; exit 2 ;;
esac
