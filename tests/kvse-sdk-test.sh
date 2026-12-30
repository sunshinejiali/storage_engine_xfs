#!/usr/bin/env bash
# Use a separate build directory. No auto-start, auto-mount or device rebind.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
A=${AISIO_ROOT:-"$(dirname "$PWD")"}
B="$PWD/build-sdk-single"
mode=${1:-check}
case "$mode" in
  check) (( $# <= 1 )) || exit 2 ;;
  probe|roundtrip)
    if [[ $# != 4 || ${4:-} != --fresh-exclusive ||
          ! $2 =~ ^[0-9]+$ || ! $3 =~ ^[0-9]+$ ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh $mode DPU_START_512 DPU_SIZE_512 --fresh-exclusive" >&2
      exit 2
    fi ;;
  *) echo 'expected check, probe or roundtrip' >&2; exit 2 ;;
esac
cmake -S . -B "$B" -DKVSE_WITH_XAL=ON -DKVSE_BUILD_TESTS=ON \
    -DKVSE_AISIO_ROOT="$A" -DCMAKE_BUILD_TYPE=Debug
cmake --build "$B" --target kvse_layout kvse_sdk_roundtrip -j"$(nproc)"
lib="$A/xal/build:$A/xnvme/builddir/lib"
export LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if [[ $mode == check ]]; then
  hostname
  lsblk -o NAME,SIZE,START,FSTYPE,MOUNTPOINTS /dev/ublkb2
  findmnt -n -o SOURCE,TARGET,FSTYPE,OPTIONS --mountpoint /mnt/nvme-ublk-p6
  readlink -f /sys/bus/pci/devices/0000:03:00.0/driver || true
  pgrep -a -x xnvme-qublk || true
  "$B/kvse_layout" --check
  echo '[CHECK] Inventory only. This does not prove firmware readiness.'
  exit 0
fi
sudo env LD_LIBRARY_PATH="$lib" "$B/kvse_sdk_roundtrip" --check "$2" "$3"
echo "Overwriting /dev/ublkb2p5 CMD slots 0..2 and DATA block 1024; private P6 XFS file."
exec sudo env LD_LIBRARY_PATH="$lib" "$B/kvse_sdk_roundtrip" "--$mode" "$2" "$3" "$4"
