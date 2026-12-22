# KV Storage Engine (CPU-side)

This repository is a CPU-side implementation skeleton following `Storage_Engine_Code.pdf`.

## Boundary

* SGLang/GPU owns GPU-side NVMe command construction, TP/DP aggregation, GPU L2P VRAM mirror installation and read-drain watermarks.
* Firmware owns CMD page consumption and DRAM<->NAND copy execution.
* Storage Engine owns chunk-file reservation, XAL extent resolution, object-level write commit, authoritative CPU L2P, metadata journal, retirement and GC policy.

## Important XAL model

XAL maps extents; it does not allocate XFS blocks. `XfsFilePool` therefore creates and preallocates fixed-size chunk files (`posix_fallocate`) first. `XalExtentResolver` indexes the XFS/FIEMAP view and translates each file extent with `xal_extent_in_lba()`. Extents carrying `UNWRITTEN`, `NOADDR` or `SHARED` are rejected. The file must remain immutable while its physical extents are published. Do not reuse, truncate, unlink or rewrite a committed chunk until its L2P mapping has been retired and all GPU readers have passed the safe epoch.

## Build

Mock/core-only build (no XAL installation):

```bash
cmake -S . -B build -DKVSE_WITH_XAL=OFF
cmake --build build -j
ctest --test-dir build --output-on-failure
```

XAL adapter build expects `xnvme` (0.8.0 or later) and `xal` pkg-config packages:

```bash
cmake -S . -B build -DKVSE_WITH_XAL=ON
cmake --build build -j
```

The `XalExtentResolver` expects a live `xnvme_dev` and `xal` opened against the same namespace. For a mounted XFS file pool, configure `xal_opts.be = XAL_BACKEND_FIEMAP`, `watch_mode = XAL_WATCHMODE_NONE`, and `mountpoint` to the XFS mount. Open the xNVMe device on the namespace that backs that mount. For a detached-driver path, use the XFS backend and the matching xNVMe URI; the filesystem should not be concurrently modified by a kernel mount.

## Current implementation status

Implemented: file pool preallocation, XAL lookup/sequence-lock validation, extent-to-LBA conversion, all-or-nothing multi-extent reservation, begin/write-done object transaction, L2P epoch publication interface, append-only checksummed metadata records, CMD ABI layout and packet range checks.

Integration work still required before production: recovery/replay of metadata log; persistent chunk inventory; real GPU mirror publisher; xNVMe device lifecycle/queue adapter; CMD slot allocator/transport and packet completion state machine; offload planner and GC gated by GPU safe_epoch; multi-disk placement policy; request deduplication persistence; rollback/recovery protocol if the L2P publisher succeeds but journal fsync fails. Do not enable data-path writes until these are completed.

## API use

`begin_assembly()` returns an object-wide extent plan. GPU writes all extents and calls `object_write_done(Success)` once. On failure it calls `object_write_done(Failed)` once. The engine publishes one complete L2P version or frees all reserved chunks. `read_lookup()` only resolves CPU authoritative metadata; actual reads remain on the GPU side.
