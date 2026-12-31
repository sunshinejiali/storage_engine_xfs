#!/usr/bin/env bash
# Use a separate build directory. No auto-start, auto-mount or device rebind.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
A=${AISIO_ROOT:-"$(dirname "$PWD")"}
B="$PWD/build-sdk-single"
mode=${1:-check}
case "$mode" in
  check) (( $# <= 1 )) || exit 2 ;;
  sequence)
    if [[ $# != 2 || ${2:-} != --fresh-exclusive ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh sequence --fresh-exclusive" >&2
      exit 2
    fi
    if findmnt -rn -M /mnt/nvmep2 -o SOURCE,TARGET; then
      echo '[STOP] Check the old P2 mount before any device writes.' >&2
      exit 1
    fi
    p6=/sys/class/block/ublkb2p6
    read -r start < "$p6/start"
    read -r size < "$p6/size"
    set -- "$mode" "$start" "$size" "$2"
    ;;
  probe|roundtrip)
    if [[ $# != 4 || ${4:-} != --fresh-exclusive ||
          ! $2 =~ ^[0-9]+$ || ! $3 =~ ^[0-9]+$ ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh $mode P6_START_512 P6_SIZE_512 --fresh-exclusive" >&2
      exit 2
    fi ;;
  *) echo 'expected check, probe, roundtrip or sequence' >&2; exit 2 ;;
esac
cmake -S . -B "$B" -DKVSE_WITH_XAL=ON -DKVSE_BUILD_TESTS=ON \
    -DKVSE_AISIO_ROOT="$A" -DCMAKE_BUILD_TYPE=Debug
cmake --build "$B" --target kvse_layout kvse_sdk_roundtrip -j"$(nproc)"
lib="$A/xal/build:$A/xnvme/builddir/lib"
export LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
read -r bdf serial seq policy < /run/kvse-ublkb2.target
[[ $serial == YFZZLU0EXHSZBC46 && $seq == "$(</sys/class/block/ublkb2/diskseq)" &&
   /sys/bus/pci/devices/$bdf/driver -ef /sys/bus/pci/drivers/uio_pci_generic ]] ||
   { echo '[STOP] stale ublk target or wrong driver' >&2; exit 1; }
if [[ $mode == check ]]; then
  hostname
  lsblk -o NAME,SIZE,START,FSTYPE,MOUNTPOINTS /dev/ublkb2
  findmnt -n -o SOURCE,TARGET,FSTYPE,OPTIONS --mountpoint /mnt/nvme-ublk-p6
  echo "[CHECK] BDF=$bdf serial=$serial P5_setup_policy=$policy"
  pgrep -a -x xnvme-qublk || true
  layout=$("$B/kvse_layout" --check) || { echo "$layout"; exit 1; }
  echo "$layout"
  expected="[READY] /dev/ublkb2 mount=\"/mnt/nvme-ublk-p6\" BDF=$bdf NSID=1 HOMI_ID=1"
  grep -Fxq "$expected" <<<"$layout" || { echo "[STOP] expected $expected" >&2; exit 1; }
  echo '[CHECK] Inventory only. This does not prove firmware readiness.'
  exit 0
fi
if [[ $mode == sequence ]]; then
  cmake --build "$B" --target kvse_partition kvse_ublk_discovery kvse_sdk_transport -j"$(nproc)"
  ctest --test-dir "$B" --no-tests=error --output-on-failure \
      -R '^(kvse_partition|kvse_ublk_discovery|kvse_sdk_transport)$'
fi
# One process opens and exclusively claims P5, verifies the layout and runs the
# entire session. Never wait for console input or retry a possibly pending CMD.
runner=()
if (( EUID != 0 )); then
  runner=(sudo)
  if [[ $mode == sequence ]]; then runner+=(-n); fi
fi
echo "Exclusive /dev/ublkb2p5 CMD 0..2, raw DRAM_DISK DATA, private P6 XFS pool. NAND starts at P6 + 4 MiB."
exec "${runner[@]}" env LD_LIBRARY_PATH="$lib" "$B/kvse_sdk_roundtrip" "--$mode" "$2" "$3" "$4" </dev/null
