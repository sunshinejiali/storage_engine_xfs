#!/usr/bin/env bash
# Run as the normal build user. Only individual device demos use sudo.
set -euo pipefail
fail() { echo "[STOP] $*" >&2; exit 1; }
usage() {
  cat <<'EOF'
bash kvse-real-test.sh check
bash kvse-real-test.sh software
bash kvse-real-test.sh nand BDF NSID HOMI_ID
bash kvse-real-test.sh roundtrip BDF NSID HOMI_ID NODE DEV SLOT OFFSET_4K BLOCKS_4K --dram-rw

check        Read-only layout, mount and firmware linkage checks.
software     Rebuild and run five host/image tests.
nand         Create isolated files on p6. Exercise planning and 4 MiB NAND dw/dr.
roundtrip    Overwrite the selected p5 DATA blocks. If available, use the
             firmware transport for cw/cr with a new file on p6. A missing
             transport can still result in a DRAM write and exit code 77.
Only use an exclusively reserved DATA range and CMD slot on a test device.
Check the firmware mapping, command ABI and completion handling beforehand.
EOF
}
mode=${1:-check}
case "$mode" in
  -h|--help|help) usage; exit 0 ;;
  check|software) (( $# <= 1 )) || fail "Unexpected arguments" ;;
  nand) (( $# == 4 )) || { usage; exit 2; } ;;
  roundtrip) [[ $# == 10 && ${10:-} == --dram-rw ]] || { usage; exit 2; } ;;
  *) usage; exit 2 ;;
esac
A=${AISIO_ROOT:-/home/keyvalue/wanglei/code/storage/aisio}
cd "$A/storage_engine_xal"
B=$PWD/build
M=/mnt/nvme-ublk-p6
LIB="$A/xal/build:$A/xnvme/builddir/lib"
export LD_LIBRARY_PATH="$LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
[[ -f $B/CMakeCache.txt ]] || fail "Missing build/CMakeCache.txt"
grep -Fxq "KVSE_AISIO_ROOT:PATH=$A" "$B/CMakeCache.txt" || fail "Unexpected KVSE_AISIO_ROOT"
grep -Fxq 'KVSE_WITH_XAL:BOOL=ON' "$B/CMakeCache.txt" || fail "XAL is disabled"
if [[ $mode == software ]]; then
  cmake --build "$B" -j"$(nproc)"
  report=$(mktemp)
  trap 'rm -f -- "$report"' EXIT
  ctest --test-dir "$B" -R '^(kvse_partition|kvse_smoke|kvse_write_demo|kvse_cpu_core_tests|kvse_xal_file_io)$' --output-on-failure | tee "$report"
  [[ $(grep -Ec 'Test +#[0-9]+: .*Passed' "$report") == 5 ]] || fail "Expected five passes, including the file test"
  exit 0
fi
if [[ $mode != check ]]; then
  bdf=$2
  nsid=$3
  homi=$4
  [[ $bdf =~ ^[[:xdigit:]]{4}:[[:xdigit:]]{2}:[01][[:xdigit:]]\.[0-7]$ ]] || fail "Invalid BDF"
  [[ $nsid =~ ^[1-9][0-9]*$ && $homi =~ ^[1-9][0-9]*$ ]] || fail "Use positive decimal NSID and HOMI ID"
  if [[ $mode == roundtrip ]]; then
    for n in "$5" "$6" "$7" "$8" "$9"; do
      [[ $n =~ ^(0|[1-9][0-9]{0,9})$ ]] || fail "Use decimal values without leading zeros"
    done
    (( $7 < 1024 && $9 >= 1 && $9 <= 65536 && $8 + $9 <= 392192 )) || fail "Invalid slot or DATA range"
  fi
fi
kvse_preflight() {
  [[ -b /dev/ublkb2p5 && -b /dev/ublkb2p6 ]] || fail "Missing p5 or p6"
  findmnt -rn -M "$M" -t xfs -o SOURCE,TARGET,FSTYPE,OPTIONS
  [[ $(findmnt -rn -M "$M" -o SOURCE) == /dev/ublkb2p6 ]] || fail "Wrong p6 mount"
  [[ ,$(findmnt -rn -M "$M" -o OPTIONS), == *,rw,* ]] || fail "Read-only XFS"
  [[ -z $(lsblk -dnro MOUNTPOINTS /dev/ublkb2p5) ]] || fail "p5 mounted or swap"
  [[ $(lsblk -dnbo SIZE /dev/ublkb2p5) == 3221225472 ]] || fail "p5 must be exactly 3 GiB"
  local layout
  layout=$("$B/kvse_layout" /dev/ublkb2)
  echo "$layout"
  [[ $layout == *"DRAM_DISK=/dev/ublkb2p5 "* && $layout == *"NAND=/dev/ublkb2p6 "* ]] || fail "Unexpected partition layout"
}
kvse_preflight
grep '^KVSE_CMD_TRANSPORT_' "$B/CMakeCache.txt" || true
sym=kvse_create_cmd_transport_for_layout
bin="$B/kvse_cw_cr_integration"
if nm --defined-only "$bin" | awk -v sym="$sym" '$NF==sym {found=1} END {exit !found}'; then
  echo "CMD factory defined in executable. Verify it is the real firmware adapter."
else
  echo "[WARN] No built-in CMD factory detected. Check shared providers. Exit 77 means SKIP."
  nm -D "$bin" | grep -F "$sym" || true
fi
if [[ $mode == check ]]; then
  lsblk -o NAME,SIZE,TYPE,FSTYPE,MOUNTPOINTS /dev/ublkb2
  ps -eo pid,args | grep -Ei '[q]ublk|[h]omi|[d]ram_disk' || true
  exit 0
fi
# The demos validate the XFS UUID against the actual namespace before raw I/O.
kvse_device() { sudo env LD_LIBRARY_PATH="$LIB" "$B/$1" "${@:2}"; }
sudo -v
if [[ $mode == nand ]]; then
  root=$(sudo mktemp -d "$M/kvse-nand.XXXXXXXX")
  echo "Keep test files in $root"
  kvse_device kvse_xal_storage_engine_demo "$bdf" "$M" "$root/plan" --homi "$nsid" "$homi"
  kvse_device kvse_xal_chunk_demo "$bdf" "$M" "$root/chunk" --homi "$nsid" "$homi" --rw
  exit 0
fi
echo "Overwriting p5 DATA at partition byte $((68*1024*1024+$8*4096)), length $(($9*4096)), CMD slot $7"
root=$(sudo mktemp -d "$M/kvse-cmd.XXXXXXXX")
echo "Keep test files in $root"
rc=0
kvse_device kvse_cw_cr_integration "$bdf" "$M" "$root/pool" "$5" "$6" "$7" "$8" "$9" --dram-rw --homi "$nsid" "$homi" || rc=$?
case $rc in
  0) echo "[PASS] Round trip finished. Correlate the slot and both completions with firmware logs." ;;
  77) echo "[SKIP] cw/cr unavailable. Check above for DRAM dw/dr result." >&2 ;;
  *) echo "[STOP] rc=$rc. Keep the pool and reserve the slot and DATA range until firmware confirms no pending I/O." >&2 ;;
esac
exit "$rc"
