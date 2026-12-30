#!/usr/bin/env bash
# Run as the build user. Each hardware demo enumerates its own live devices.
set -euo pipefail
fail() { echo "[STOP] $*" >&2; exit 1; }
usage() {
  cat <<'HELP'
bash tests/kvse-real-test.sh check
bash tests/kvse-real-test.sh software
bash tests/kvse-real-test.sh nand
bash tests/kvse-real-test.sh roundtrip SLOT OFFSET_4K BLOCKS_4K --dram-rw

check        Read-only inventory and readiness of every /dev/ublkbN.
software     Rebuild and run host/image tests, including multi-device discovery.
nand         Create new XFS files on EACH ready disk. Run plans and NAND dw/dr.
roundtrip    Overwrite the same DRAM DATA range on EACH ready disk, even if
             missing firmware transport causes cw/cr to be skipped (exit 77).
Only use reserved DATA ranges and CMD slots. Check firmware mapping first.
HELP
}
mode=${1:-check}
case "$mode" in
  -h|--help|help) usage; exit 0 ;;
  check|software|nand) (( $# <= 1 )) || { usage; exit 2; } ;;
  roundtrip)
    [[ $# == 5 && ${5:-} == --dram-rw ]] || { usage; exit 2; }
    for n in "$2" "$3" "$4"; do
      [[ $n =~ ^(0|[1-9][0-9]{0,9})$ ]] || fail "Use decimal values without leading zeros"
    done
    (( $2 < 1024 && $4 >= 1 && $4 <= 65536 && $3 + $4 <= 392192 )) ||
      fail "Invalid slot or DATA range"
    ;;
  *) usage; exit 2 ;;
esac
cd "$(dirname "${BASH_SOURCE[0]}")/.."
B=${KVSE_BUILD_DIR:-"$PWD/build"}
[[ -f $B/CMakeCache.txt ]] || fail "Missing $B/CMakeCache.txt"
if [[ $mode == check ]]; then
  grep '^KVSE_CMD_TRANSPORT_' "$B/CMakeCache.txt" || true
  sym=kvse_create_cmd_transport_for_layout
  bin="$B/kvse_cw_cr_integration"
  if [[ -x $bin ]] && ! nm --defined-only "$bin" | awk -v s="$sym" '$NF==s {ok=1} END {exit !ok}'; then
    echo "[WARN] No built-in CMD factory detected. Check shared providers. Exit 77 means SKIP."
  fi
  exec "$B/kvse_layout" --check
fi
A=$(sed -n 's/^KVSE_AISIO_ROOT:PATH=//p' "$B/CMakeCache.txt")
LIB=
if [[ -n $A ]]; then
  LIB="$A/xal/build:$A/xnvme/builddir/lib"
  export LD_LIBRARY_PATH="$LIB${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
if [[ $mode == software ]]; then
  cmake --build "$B" -j"$(nproc)"
  report=$(mktemp)
  trap 'rm -f -- "$report"' EXIT
  ctest --test-dir "$B" -LE requires_hardware --no-tests=error --output-on-failure | tee "$report"
  grep -Eq 'kvse_ublk_discovery .*Passed' "$report" || fail "Missing discovery test"
  if grep -Fxq 'KVSE_WITH_XAL:BOOL=ON' "$B/CMakeCache.txt"; then
    grep -Eq 'kvse_xal_file_io .*Passed' "$report" || fail "Missing or skipped file test"
  fi
  exit 0
fi
grep -Fxq 'KVSE_WITH_XAL:BOOL=ON' "$B/CMakeCache.txt" || fail "XAL is disabled"
kvse_device() {
  local bin=$1
  shift
  sudo env LD_LIBRARY_PATH="$LIB" "$B/$bin" --scan "$@"
}
if [[ $mode == nand ]]; then
  rc=0
  kvse_device kvse_xal_storage_engine_demo || rc=$?
  kvse_device kvse_xal_chunk_demo --rw || rc=$?
  exit "$rc"
fi
echo "ALL ready disks: overwrite DATA at 4K offset $3, blocks $4, CMD slot $2"
rc=0
kvse_device kvse_cw_cr_integration "$2" "$3" "$4" --dram-rw || rc=$?
case $rc in
  0) echo "[PASS] Verify each disk's completions in firmware logs." ;;
  77) echo "[SKIP] cw/cr unavailable. Check per-disk DRAM dw/dr results." >&2 ;;
  *) echo "[STOP] rc=$rc. Keep the pools and reserve the slots and DATA until firmware confirms no pending I/O." >&2 ;;
esac
exit "$rc"
