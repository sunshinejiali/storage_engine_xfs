# KV Storage Engine (CPU-side)

This repository is a CPU-side implementation skeleton following `Storage_Engine_Code.pdf`.

## Boundary

* SGLang/GPU owns GPU-side NVMe command construction, TP/DP aggregation, GPU L2P VRAM mirror installation and read-drain watermarks.
* Firmware owns CMD page consumption and DRAM<->NAND copy execution.
* Storage Engine owns chunk-file reservation, XAL extent resolution, object-level write commit, authoritative CPU L2P, metadata journal, retirement and GC policy.

## Important XAL model

XAL maps extents; it does not allocate XFS blocks. `XfsFilePool` therefore creates and preallocates fixed-size chunk files (`posix_fallocate`) first. `XalExtentResolver` indexes the XFS/FIEMAP view and resolves each extent with `xal_extent_in_bytes()`. It converts the resulting physical byte offset and length to Namespace LBA only at the resolver boundary. Extents carrying `UNWRITTEN`, `NOADDR` or `SHARED` are rejected. The file must remain immutable while its physical extents are published. Do not reuse, truncate, unlink or rewrite a committed chunk until its L2P mapping has been retired and all GPU readers have passed the safe epoch.

## Canonical address model

CPU L2P, the metadata COMMIT record and GPU `StarExtentV2` store one canonical address: `namespace_lba + lba_count` in the absolute Namespace address space. They do not store a second Region-relative address. `DiskConfig` owns the DRAM/NAND Region base and 4KiB capacity. Immediately before building a firmware CMD packet, call `StorageEngine::derive_cmd_address()`; it derives the Region-relative 4KiB offset/count from the absolute LBA and the selected media Region, validating alignment and bounds. A single Object is allocated on one Namespace; placement may retry another disk only after the whole reservation on the previous disk has been released.

The Namespace LBA size is explicit (`namespace_lba_bytes`). Region capacity and CMD offsets are always measured in 4KiB blocks; absolute LBA conversion accounts for devices whose Namespace LBA is smaller than 4KiB.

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

Integration work still required before production: persistent chunk inventory policy; production GPU mirror publisher; xNVMe device lifecycle/queue adapter; CMD slot allocator/transport and packet completion state machine; offload planner and GC gated by GPU safe_epoch; request deduplication persistence; and hardware validation of the XAL/firmware path. Do not enable data-path writes until these are completed.

## API use

`begin_assembly()` returns an object-wide extent plan. GPU writes all extents and calls `object_write_done(Success)` once. On failure it calls `object_write_done(Failed)` once. The engine publishes one complete L2P version or frees all reserved chunks. `read_lookup()` only resolves CPU authoritative metadata; actual reads remain on the GPU side.
