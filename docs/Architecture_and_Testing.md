# storage_engine_xfs 整体架构与测试指南

对应基线 `1190c31fb4b5a85131205e3e24df80aca741b7d9` 上的目录整理补丁。以下路径相对仓库根目录，命令在 Linux 的 Bash 中执行。

**只验证重构时，执行第 5 节即可。** 第 6 节加入 XAL 镜像测试和设备检查，第 7、8 节会写真实设备。只在专用测试环境中运行写测试。

## 1. 系统边界

CPU 对象引擎管理空间、提交和地址版本。上层拿到写入计划后负责写完所有 extent，再按对象回报一次结果。盘内 DPU 执行 DRAM 和 NAND 之间的复制。仓库提供主机侧联调工具，实际 GPU 读写和 VRAM 映射安装由接入方负责。

```mermaid
flowchart TD
    A["上层调用方"] -->|"申请与完成回报"| E["StorageEngine"]
    E -->|"预留"| D["DramPool 裸 DATA"]
    E -->|"预留"| N["XfsFilePool 文件池"]
    N -->|"解析物理位置"| X["XalExtentResolver"]
    E -->|"提交记录"| J["FileMetadataLog"]
    E -->|"提交后安装"| L["CPU L2P"]
    L -->|"可选发布"| G["GPU 映射"]
    E -->|"同步迁移"| M["FirmwareMover"]
    M --> T["SdkCmdTransport"]
    T -->|"xNVMe 写页和轮询"| C["固件 CMD 队列"]
    C -->|"CW 或 CR"| F["DPU 搬运数据"]
```

| 代码位置 | 主要职责 |
|---|---|
| `include/kvstore/` | 公开类型和接口。调用方使用 `#include "kvstore/storage_engine.hpp"` 等路径 |
| `internal/kvstore/` | 库私有头文件，包括搬运器、发现测试入口和 CRC32，不向普通调用方导出 |
| `src/ublk_discovery.cpp`、`namespace_layout.cpp` | 枚举整盘，匹配分区、挂载和 qublk 进程，校验范围 |
| `src/dram_pool.cpp`、`file_pool.cpp` | 管理裸 DATA 块及 XFS chunk 文件的预留、提交和退役 |
| `src/xal_extent_resolver.cpp`、`xnvme_device.cpp` | XAL 索引、文件租约、extent 转换及带边界检查的设备 I/O，仅在启用 XAL 时编译 |
| `src/storage_engine.cpp`、`l2p.cpp` | 对象预留、读查询、提交、映射发布和同盘迁移 |
| `src/storage_journal.cpp`、`metadata_log.cpp` | 前者解释对象记录并恢复映射，后者负责日志文件、CRC、同步写入和尾部截断 |
| `src/data_movement.cpp`、`cmd_page.cpp` | dw/dr、cw/cr 入口及 4 KiB CMD 页校验 |
| `src/firmware_mover.cpp`、`sdk_cmd_transport.cpp` | CR 探测、按 extent 边界拆分、下发和轮询、读回比对 |
| `tools/` | 只读布局检查、SDK 端到端工具、交互式 P6 诊断 |
| `tests/unit/`、`tests/integration/`、`tests/support/` | 自动测试、人工触发的真盘程序、测试专用头文件。两个原有 shell 脚本仍在 `tests/` |
| `docs/design/` | 保留原设计和配图，其中热副本、自动 GC 和热插拔等内容属于设计设想 |

## 2. 分区与地址

`discover_ublks` 按设备编号扫描 `/dev/ublkbN` 整盘。每盘按**分区号**排序，允许跳号。倒数第二个分区必须是 3 GiB 的裸 DRAM_DISK，最后一个是 NAND。P5、P6 只是指定联调机的实例。仅 NAND 挂载 XFS。

| 区域 | 相对所在分区起点的范围 | 用途 |
|---|---|---|
| DRAM_DISK | [0, 64) MiB | 保留 |
| CMD | [64, 68) MiB | 1024 个 4 KiB 槽位 |
| DATA | [68, 1600) MiB | 1532 MiB，共 392192 块。CMD 会话还会保留部分块 |
| DRAM_DISK | [1600, 3072) MiB | 保留 |
| NAND | 从末分区起点开始 | 仅通过分配的 XFS 文件访问，尾部不足 4 KiB 的部分不计入容量 |

CPU L2P、日志 COMMIT 和 GPU 写入计划保存同一套 namespace 绝对 LBA。磁盘由 `DiskKey{node, dev, ns}` 标识，dev 取 ublk 编号。一个对象可以有多个 segment，当前版本只指向一块盘上的一种介质。

- 对象长度按 4096 字节对齐。设备 LBA 支持 512 和 4096 字节。sysfs 的 `start` 和 `size` 均以 512 字节扇区计。
- 设 `scale = 4096 / namespace_lba_bytes`。构造命令时按介质选择基址，计算 `offset_4k = (absolute_lba - region.base_lba) / scale`、`count_4k = lba_count / scale`。差值和长度都须整除，并校验范围。
- 例如 512 字节 LBA 下，P6 起点 60979200，文件 extent 起点 60979304，命令偏移为 13，盘内字节偏移为 53248。无需再加 P5 的长度。**示例数字仅用于核算，写入必须使用实际分配的 extent。**

## 3. 对象写入、读取和恢复

1. 为每个就绪盘分别创建 `XalContext`，调用 `open_ublk(disk)`。在 NAND 挂载点创建独占目录，打开 `FileMetadataLog`，构造 `L2PManager` 与 `StorageEngine`，调用 `register_namespace(ctx, node, disk.id, dir)`。上下文、日志、映射管理器的生命周期须覆盖引擎。需要搬运时，在首次分配 DRAM 前调用一次 `start_cmd_session(key)`，该操作有真实 I/O。
2. `begin_assembly` 按最多 4 MiB 一块预留空间。DRAM 由裸区直接计算地址。NAND 先预分配并写零，再通过 XAL 获取物理 extent。空间不足或离线时，释放本次预留后才能整单换盘。记录 BEGIN 后返回 assembly ID 和完整的 GPU 写入计划。
3. 非零 `request_id` 在同一进程中用于去重。参数一致的未完成请求返回原计划。提交前新对象不可见，覆盖写期间旧版本仍可查询。全部写完后调用一次 `object_write_done`。失败路径记录 ABORT 并释放预留。
4. 成功路径校验完整覆盖、介质和地址，依次写入并同步 COMMIT、安装 CPU L2P、标记 chunk 已提交、向可选的 GPU publisher 发布。GPU 发布失败时 CPU 映射已更新，应调用 `retry_gpu_publish(object_id)`。此时重报完成返回 `Busy`，防止追加第二次 COMMIT 或回滚已提交位置。完成后仅保留去重和回报所需状态，释放预留中的段表和 chunk 列表。
5. `read_lookup(id, offset, bytes, entry)` 检查范围并返回对象的完整映射和 epoch。数据读取由调用方执行。迁移前用当前 epoch，迁移后重新查询。
6. 重启恢复需先核对设备身份和文件位置，注册原磁盘及文件池，在空 L2P 上调用 `recover()`。回放按 COMMIT 重建映射，忽略未提交的 BEGIN，截去不完整尾记录，完整记录 CRC 错误会报错。已恢复的对象可通过 `retry_gpu_publish` 发布。真实 DramPool 对易失数据的恢复返回 `Offline`，日志含 DRAM 提交时不能假设可以完整回放。编号重新分配或文件 extent 改变后不要直接沿用旧日志。

## 4. dw、dr、cw、cr 的调用关系

| 接口 | 方向 | 实际调用 |
|---|---|---|
| `dw` | 主机 → DATA 或 NAND 文件对应的物理块 | `XnvmeDeviceIo::write`，随后 flush |
| `dr` | DATA 或 NAND 文件对应的物理块 → 主机 | `XnvmeDeviceIo::read` |
| `cw` | 盘上 DRAM → NAND | `begin_offload` → `FirmwareMover` → `SdkCmdTransport` → 写命令 2 |
| `cr` | NAND → 盘上 DRAM | `begin_load` → 同一搬运通路 → 读命令 1 |

直接访问 DATA 的偏移单位是 4 KiB 块，文件重载接口的偏移单位是字节，两者长度都按字节传入。文件直读写在租约有效期间执行。命令通路由主机写 CMD 页并轮询，固件搬运数据。引擎逐文件核对租约下的物理位置，按源和目标的分段边界拆包，比较两端内容后提交新映射。正常迁移完成时旧位置标记为 Retired，暂不复用。

当前 CMD 页为 4096 字节，64 字节头部，126 个 24 字节包，剩余部分补齐。内置 SDK 每页只发一个包。实现针对当前固件的回绕限制，每个独占会话最多发 511 页，包含首次 CR 探测。迁移同步持有引擎锁。自动淘汰、GPU 读者排空后的空间回收、生产 GPU 发布器和在线队列重置仍需另行实现。

## 5. 应用补丁与无硬件测试

已有本地修改时建议用独立工作树。下面假设补丁已放在原仓库的上一级目录，且本地已有基线提交。补丁会删除仓库误跟踪的 `build/Makefile`，原目录中由 CMake 重新生成的版本可能造成冲突。使用工作树可保留原目录中的构建结果。

```bash
patch="$(pwd)/../storage_engine_xfs-refactor.diff"
git worktree add -b kvse-refactor ../storage_engine_xfs-clean 1190c31fb4b5a85131205e3e24df80aca741b7d9
cd ../storage_engine_xfs-clean
git apply --check "$patch" && git apply "$patch"
git status --short
```

已经在干净基线目录时，直接执行上面的补丁检查和应用即可。补丁已包含本文档。头文件和内部对象布局有调整，应用和库需同时重新编译。

需要 CMake 3.20+、C++20 编译器和支持 `O_DIRECT` 与预分配的本地文件系统。以下命令不需要 XAL、GPU、DPU 或 root。测试会在构建目录创建临时文件。

```bash
cmake -S . -B build-core -DKVSE_WITH_XAL=OFF -DKVSE_BUILD_TESTS=ON
cmake --build build-core -j4
ctest --test-dir build-core --output-on-failure
```

应得到 6 项通过、0 项失败。定位单项问题时可用 `ctest --test-dir build-core -R '^kvse_write_demo$' -V`。

| CTest 名称 | 主要检查 |
|---|---|
| `kvse_ublk_discovery` | 模拟多盘、分区跳号、XFS 挂载、swap 和 qublk 冲突 |
| `kvse_partition` | 512/4096 字节 LBA 换算、CMD 边界、DRAM 分配与回滚 |
| `kvse_smoke` | CMD 编码、已知 CRC、篡改与越界 |
| `kvse_write_demo` | 临时文件池、模拟 extent、重复请求、发布失败重试、日志重放和残缺尾记录 |
| `kvse_cpu_core_tests` | 文件池容量、释放与复用、退役保护 |
| `kvse_sdk_transport` | 模拟设备回包，验证方向、槽位推进和超时封锁。不能据此推断 DPU 搬运成功 |

## 6. XAL 镜像测试和设备检查

需要配套的 aisio 构建树，其中 xNVMe 支持 HOMI、upcie，XAL 支持 FIEMAP 和文件租约。把 `AISIO_ROOT` 指向同时包含 `xal/` 和 `xnvme/` 的目录。以下示例沿用联调机目录。

```bash
export AISIO_ROOT=/home/keyvalue/wanglei/code/storage/aisio
export KVSE_BUILD_DIR="$PWD/build-xal"
ls "$AISIO_ROOT/xal/build/libxal.so" "$AISIO_ROOT/xnvme/builddir/lib/libxnvme.so"
cmake -S . -B "$KVSE_BUILD_DIR" -DKVSE_WITH_XAL=ON -DKVSE_BUILD_TESTS=ON \
  -DKVSE_AISIO_ROOT="$AISIO_ROOT" -DCMAKE_BUILD_TYPE=Debug
bash tests/kvse-real-test.sh software
```

`software` 排除硬件测试，额外运行 `kvse_xal_file_io`，使用独立稀疏镜像验证映射、租约和读写。脚本要求镜像测试实际通过，返回 77 被 CTest 跳过时脚本会报错。检查构建目录的文件系统、FIEMAP 和稀疏文件支持。若依赖通过 pkg-config 安装，可另选构建目录并省略 `KVSE_AISIO_ROOT`，先用 `pkg-config --modversion xnvme xal` 检查，仍需相同的 HOMI 和租约 API。第 8 节的脚本直接依赖 aisio 构建树。

仅做主机侧检查可使用以下命令。前两条也可在第 5 节完成后直接执行。

```bash
./build-core/kvse_layout
./build-core/kvse_layout --check
bash tests/kvse-real-test.sh check
```

没有 ublk 设备时检查返回非零。逐盘核对 `[READY]`、挂载点、BDF、NSID、HOMI_ID。扫描器从 mountinfo 匹配主次设备号，从可见的 `xnvme-qublk serve` 进程匹配 dev-id，root 运行时只接受 root 启动的服务。避免重复导出同一 BDF/NSID。DRAM 分区须未挂载且未作 swap，NAND 须有唯一可写 XFS 挂载。实际打开时还会复核布局、HOMI 下的 XFS UUID 和 DRAM 独占权限。主机检查无法证明固件已就绪。

## 7. 可选的多盘 NAND 写入测试

**该命令会在每块就绪盘上创建并保留新文件。** 仅在所有就绪盘均供测试使用时运行。确认无业务访问，分区表、挂载点及文件 extent 稳定，保留 SIGRTMIN+7 和 SIGIO 给 XAL。沿用第 6 节的环境变量。

```bash
bash tests/kvse-real-test.sh nand
```

脚本先运行 `kvse_xal_storage_engine_demo --scan`，验证 DRAM 和 NAND 分配计划并回滚。再运行 `kvse_xal_chunk_demo --scan --rw`，对 4 MiB 文件执行 dw、flush、dr，并经 XFS 独立读回。核对每轮汇总中的 `failed=0`、`skipped=0` 和退出码。任一盘异常时其余就绪盘仍可能被写入。此步骤不执行固件搬运。

## 8. 指定联调机的真实四接口测试

内置工具 `tools/kvse_sdk_roundtrip.cpp` 针对特定设备设置了限制。通用库仍支持多盘。以下条件不匹配时请停止，不要绕过设备检查。

- `/dev/ublkb2`，BDF `0000:03:00.0`，NSID 1，HOMI_ID 1，逻辑块 512 字节。P5 为裸 DRAM，CMD 和 DATA 的绝对起点分别为 54818816、54827008。
- P6 挂在 `/mnt/nvme-ublk-p6`，文件系统为可写 XFS。下面的示例针对起点 60979200、长度 1012760576 的 P6，两个值均以 512 字节扇区计。先核对实际输出和盘侧配置。
- 保留已有驱动、qublk 进程和挂载。脚本用 `build-sdk-single` 单独编译，不负责启动固件或挂载设备。

```bash
export AISIO_ROOT=/home/keyvalue/wanglei/code/storage/aisio
bash tests/kvse-sdk-test.sh check
cat /sys/class/block/ublkb2p6/start /sys/class/block/ublkb2p6/size
findmnt --mountpoint /mnt/nvme-ublk-p6
```

**运行前须独占测试盘和新初始化的 CMD 队列。** 确认盘侧 dram_disk、sgl_run、cmd_proc 已运行，队列 head 为 0，无其他写入者、在途命令或使用中的 DATA。核对盘侧 raw 设备指向 P6，字节偏移为 `nand_lba_ofst × 4096`，没有重复叠加 3072 MiB。保留 CMD 槽 0 至 2。考虑当前固件的地址重叠，DATA 前 1024 块隔离，1024 至 1026 块供本次探测和对象使用。

符合上述条件后运行一次。roundtrip 自带 CR 探测。单独运行 probe 会消耗槽 0，同一队列不能再从头运行 roundtrip。

```bash
bash tests/kvse-sdk-test.sh roundtrip 60979200 1012760576 --fresh-exclusive
echo "exit_code=$?"
```

| 顺序 | 实际动作 | 检查点 |
|---|---|---|
| 1 | 生成独占 XFS 标记，CR 到 DATA 1024 | 整个 4096 字节匹配才允许 CW |
| 2 | 在 DATA 1025 执行 dw/dr 并提交 | 读回随机数据一致，得到首个 epoch |
| 3 | 同盘 offload，固件 CW 到已分配的 P6 文件 | L2P 只指向 NAND，epoch 递增，XFS O_DIRECT 内容匹配 |
| 4 | 清零旧 DRAM，固件 CR 到新分配的 DATA 1026 | L2P 只指向 DRAM，epoch 再次递增，dr 与 XFS 复读都匹配 |

**退出码为 0 且出现 `[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=4096` 才算通过。** 该结果覆盖单对象 4 KiB 往返，不代表断电持久性或并发性能。未配置外部工厂时，兼容目标 `kvse_cw_cr_integration` 复用相同入口。显式设置 `KVSE_CMD_TRANSPORT_SOURCE` 或 `KVSE_CMD_TRANSPORT_LIBRARIES` 后才启用外部适配器。无参数返回 77 代表跳过。

若失败，保存日志中的测试池路径和 `[POST]`、`[POLL]` 信息。对照盘侧的设备名、偏移、命令类型、ret 和 rsp_stu。step=3 但 rsp=0 时仍需等待。CR 标记不匹配时应停止 CW，检查 DATA 基址与 P6 物理偏移。超时、进程崩溃或完成状态不明时，保留文件、槽位和 DATA，先确认盘侧 I/O 已排空，再按平台流程恢复队列，避免直接重跑或删除文件。
