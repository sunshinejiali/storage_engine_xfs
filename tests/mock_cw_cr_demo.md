# Mock cw/cr Demo

This target validates the Host-side CMD packet model only. It does not open an NVMe
namespace, issue real NVMe I/O, access firmware DRAM, or submit a firmware CMD page.

The model uses the existing ABI:
- `dram_cmd_write` (`2`): copy DRAM -> NAND (`cw`)
- `dram_cmd_read` (`1`): copy NAND -> DRAM (`cr`)
- `dram_lba` and `nand_lba`: region-relative 4 KiB block offsets
- `lba_size`: number of 4 KiB blocks

## Build and run

```bash
cd ~/jiali/storage_engine_xal
cmake -S . -B build -DKVSE_WITH_XAL=OFF -DKVSE_BUILD_TESTS=ON
cmake --build build -j"$(nproc)"
./build/kvse_mock_cw_cr_demo
ctest --test-dir build --output-on-failure
```

Expected terminal marker:

```text
=== RESULT: MOCK_CW_CR_PASS ===
```

The test writes a deterministic 16 KiB pattern into simulated DRAM, runs `cw`,
overwrites the DRAM source with `0xA5`, runs `cr`, and compares the restored bytes
against the original pattern. It also checks an out-of-range packet.

## Firmware Console

The firmware Console remains a separate manual test path. The known commands from
the current hardware log are:

```text
dr 0 4
cr 0 6
dr 0
```

Do not infer the `dw` argument format or use `cw` until checking the firmware command
parser and confirming the selected NAND test range is safe. The software demo's
`cw/cr` are not wired to those Console commands.
