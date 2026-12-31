# KV Storage Engine (CPU-side)

This repository is a CPU-side implementation skeleton following `Storage_Engine_Code.pdf`.

## Boundary

* SGLang/GPU owns GPU-side NVMe command construction, TP/DP aggregation, GPU L2P VRAM mirror installation and read-drain watermarks.
* Firmware owns CMD page consumption and DRAM<->NAND copy execution.
* Storage Engine owns chunk-file reservation, XAL extent resolution, object-level write commit, authoritative CPU L2P, metadata journal, retirement and GC policy.

## Two partitions per namespace

Run `./build/kvse_layout` to list all `/dev/ublkbN` block namespaces in
numeric order. No disk arguments are needed. `--check` also requires one
writable XFS mount and an unambiguous upcie qublk mapping on every disk.
The optional explicit namespace path still works for single-disk inspection. The second-highest partition number identifies
the 3 GiB raw DRAM disk. Only [68,1600) MiB is allocatable. The preceding
[64,68) MiB holds 1024 CMD pages. The highest partition number identifies
NAND, with its base at the partition start. Mount XFS there only.

Use `kvse::discover_ublks(disks)` to get all layouts, including per-disk errors.
For each ready entry open a separate `XalContext` with `context.open_ublk(disk)`,
then call `engine.register_namespace(context, node, disk.id, nand_pool_dir)`
with an existing pool directory on that disk's NAND mount. Keep all contexts
alive until engine shutdown. The kernel dev-id distinguishes disks sharing an
NSID. Do not replay metadata after dev-id reassignment without verifying the
original namespace identities. A shared DramPool allocates raw
DATA and XfsFilePool allocates NAND files. Keep the context alive and the
partition table fixed throughout use. See [setup and tests](tests/mock_cw_cr_demo.md).

## NAND XAL model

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

For the aisio Meson trees, use the [HOMI, qublk and XFS test guide](tests/mock_cw_cr_demo.md).

```bash
cmake -S . -B build -DKVSE_WITH_XAL=ON -DKVSE_AISIO_ROOT="$PWD/.." -DKVSE_BUILD_TESTS=ON
bash tests/kvse-real-test.sh software
bash tests/kvse-real-test.sh check
```

For installed builds, use pkg-config packages with the same HOMI and XAL lease APIs.

```bash
cmake -S . -B build-xal -DKVSE_WITH_XAL=ON
cmake --build build-xal -j
ctest --test-dir build-xal --output-on-failure
```

Use `XalContext::open_ublk` for a discovered qublk export. Use XalContext::open for native namespaces. Construct XalExtentResolver
from the context to keep the NONE index separate from the unindexed lease
handle used by synchronous dw/dr. The context must outlive all users.

## Firmware object movement

With XAL enabled, register each namespace and call `start_cmd_session(disk_key)`
once before allocating DRAM on an exclusively owned, fresh firmware queue.
This writes a private XFS marker and issues a real CR. After a successful probe,
`begin_offload(object_id, epoch)` and `begin_load(object_id, epoch)` perform
synchronous CW and CR through the built-in CMD transport. Read the new epoch
from `read_lookup` after each successful move. The NAND base is exactly the
start of the XFS partition. Only the firmware copies the object between media.
See [hardware prerequisites, limits and commands](tests/sdk_roundtrip.md).

The engine serializes moves, compares both regions before committing and
retains retired chunks pending GPU drain. Hardware qualification, queue
wraparound in the supplied SDK, safe-epoch reclamation, volatile DRAM recovery
and a production GPU publisher remain outstanding.

## API use

`begin_assembly()` returns an object-wide extent plan. GPU writes all extents and calls `object_write_done(Success)` once. On failure it calls `object_write_done(Failed)` once. The engine publishes one complete L2P version or frees all reserved chunks. `read_lookup()` only resolves CPU authoritative metadata; actual reads remain on the GPU side.
