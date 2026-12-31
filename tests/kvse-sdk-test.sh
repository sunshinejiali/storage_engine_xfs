#!/usr/bin/env bash
# Use a separate build directory. No auto-start, auto-mount or device rebind.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
A=${AISIO_ROOT:-"$(dirname "$PWD")"}
B="$PWD/build-sdk-single"
mode=${1:-check}
fail() { echo "[STOP] $*" >&2; exit 1; }
state=/run/kvse-ublkb2.target
[[ -r $state ]] || fail "missing $state, run root-setup.sh first"
{
  read -r bdf serial seq policy
  read -r dram ds dn nand ns nn
} < "$state" || fail "missing partition snapshot, update root-setup.sh"
sys=/sys/class/block/ublkb2
[[ $serial == YFZZLU0EXHSZBC46 && $seq == "$(<"$sys/diskseq")" &&
   /sys/bus/pci/devices/$bdf/driver -ef /sys/bus/pci/drivers/uio_pci_generic ]] ||
   fail "stale ublk target or wrong driver"
for value in "$dram" "$ds" "$dn" "$nand" "$ns" "$nn"; do
  [[ $value =~ ^[1-9][0-9]*$ ]] || fail "invalid setup geometry"
done
(( dram < nand && dn == 6291456 )) || fail "invalid DRAM/NAND pair"
for part in "$dram" "$nand"; do
  node=${sys}p$part
  [[ $(<"$node/partition") == "$part" ]] || fail "missing partition $part"
done
[[ $(<"${sys}p$dram/start") == "$ds" && $(<"${sys}p$dram/size") == "$dn" &&
   $(<"${sys}p$nand/start") == "$ns" && $(<"${sys}p$nand/size") == "$nn" ]] ||
   fail "partition layout changed since setup"
mnt=/mnt/nvme-ublk-p$nand
cmd_lba=$((ds + 64 * 2048))
case "$mode" in
  check) (( $# <= 1 )) || exit 2 ;;
  inspect)
    # Parse the unprivileged log here. Never open user-supplied logs as root.
    if [[ $# != 2 ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh inspect kvse-auto-test.log" >&2
      exit 2
    fi
    [[ -f $2 && -r $2 ]] || fail "cannot read probe log $2 in $PWD"
    mapfile -t markers < <(grep '^\[PROBE\] private marker ' -- "$2")
    mapfile -t posts < <(grep '^\[POST\]' -- "$2")
    marker='^\[PROBE\] private marker '"$mnt"'/kvse-sdk\.([A-Za-z0-9]{6})/chunk-([1-9][0-9]*)\.bin$'
    post='^\[POST\] cr slot=0 id=([0-9]+) CMD_lba='"$cmd_lba"' dram_4k=1024 nand_4k=([0-9]+) blocks=1 (NAND|P6)_bytes=0x[[:xdigit:]]+$'
    if (( ${#markers[@]} == 0 && ${#posts[@]} == 0 )); then
      fail "no hardware probe in $2, check the first [STOP] before running inspect"
    fi
    if [[ ${#markers[@]} != 1 || ${#posts[@]} > 1 || ! ${markers[0]} =~ $marker ]]; then
      echo '[STOP] expected one private marker and at most the initial CR' >&2
      exit 2
    fi
    suffix=${BASH_REMATCH[1]}
    if [[ ${BASH_REMATCH[2]} != 1 ]]; then suffix+=":${BASH_REMATCH[2]}"; fi
    if (( ${#posts[@]} == 0 )); then
      grep -Eq '^\[STOP\] CR probe, CW blocked status=[0-9]+\.' -- "$2" ||
        fail "no POST and no CR probe failure in log"
      grep -Fxq "[NAND] start_lba=$ns size=$nn reserved_4k=1024 NAND_base_lba=$((ns + 8192))" -- "$2" ||
        fail "probe NAND geometry differs from current setup"
      set -- inspect "$ns" "$nn" "$suffix"
    else
      [[ ${posts[0]} =~ $post ]] || { echo '[STOP] invalid CR geometry' >&2; exit 2; }
      set -- inspect "$ns" "$nn" "$suffix" "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    fi
    ;;
  sequence)
    if [[ ${2:-} != --fresh-exclusive || ( $# != 2 && $# != 4 ) ||
          ( $# == 4 && $3 != --dedicated-dram ) ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh sequence --fresh-exclusive [--dedicated-dram DEVICE@START_512]" >&2
      exit 2
    fi
    if [[ $# == 4 && $4 != "/dev/ublkb2p$dram@$ds" ]]; then
      fail "dedicated DRAM argument differs from the current setup"
    fi
    if findmnt -rn -M /mnt/nvmep2 -o SOURCE,TARGET; then
      echo '[STOP] Check the old P2 mount before any device writes.' >&2
      exit 1
    fi
    set -- "$mode" "$ns" "$nn" "${@:2}"
    ;;
  probe|roundtrip)
    if [[ $# != 4 || ${4:-} != --fresh-exclusive ||
          ! $2 =~ ^[0-9]+$ || ! $3 =~ ^[0-9]+$ ]]; then
      echo "usage: bash tests/kvse-sdk-test.sh $mode NAND_START_512 NAND_SIZE_512 --fresh-exclusive" >&2
      exit 2
    fi ;;
  *) echo 'expected check, inspect, probe, roundtrip or sequence' >&2; exit 2 ;;
esac
cmake -S . -B "$B" -DKVSE_WITH_XAL=ON -DKVSE_BUILD_TESTS=ON \
    -DKVSE_AISIO_ROOT="$A" -DCMAKE_BUILD_TYPE=Debug
cmake --build "$B" --target kvse_layout kvse_sdk_roundtrip -j"$(nproc)"
lib="$A/xal/build:$A/xnvme/builddir/lib"
export LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
if [[ $mode == check ]]; then
  hostname
  lsblk -o NAME,SIZE,START,FSTYPE,MOUNTPOINTS /dev/ublkb2
  findmnt -n -o SOURCE,TARGET,FSTYPE,OPTIONS --mountpoint "$mnt" -S "/dev/ublkb2p$nand" -t xfs
  echo "[CHECK] BDF=$bdf serial=$serial DRAM=p$dram NAND=p$nand DRAM_setup_policy=$policy"
  echo "[CHECK] DRAM identity=/dev/ublkb2p$dram@$ds"
  pgrep -a -x xnvme-qublk || true
  layout=$("$B/kvse_layout" --check) || { echo "$layout"; exit 1; }
  echo "$layout"
  expected="[READY] /dev/ublkb2 mount=\"$mnt\" BDF=$bdf NSID=1 HOMI_ID=1"
  grep -Fxq "$expected" <<<"$layout" || { echo "[STOP] expected $expected" >&2; exit 1; }
  echo '[CHECK] Inventory only. This does not prove firmware readiness.'
  exit 0
fi
if [[ $mode == sequence ]]; then
  cmake --build "$B" --target kvse_partition kvse_ublk_discovery kvse_sdk_transport -j"$(nproc)"
  ctest --test-dir "$B" --no-tests=error --output-on-failure \
      -R '^(kvse_partition|kvse_ublk_discovery|kvse_sdk_transport)$'
fi
# One process opens and exclusively claims DRAM, verifies the layout and runs the
# entire session. Never wait for console input or retry a possibly pending CMD.
runner=()
if (( EUID != 0 )); then
  runner=(sudo)
  if [[ $mode == sequence || $mode == inspect ]]; then runner+=(-n); fi
fi
if [[ $mode == inspect ]]; then
  echo '[INSPECT] read only. No CMD submission, release, or retry.'
else
  echo "Exclusive /dev/ublkb2p$dram CMD 0..2, raw DRAM_DISK DATA, private XFS pool on p$nand. NAND starts at +4 MiB."
fi
exec "${runner[@]}" env LD_LIBRARY_PATH="$lib" "$B/kvse_sdk_roundtrip" "--$mode" "${@:2}" </dev/null
