# DRAM_DISK 与 NAND 双分区联调

## 先检查布局

在仓库根目录编译只读工具。它读取 /dev、sysfs 和 /proc。即使尚未挂载或未启动 HOMI，也能显示已发现的分区布局。

```bash
cmake -S . -B build-layout -DKVSE_WITH_XAL=OFF
cmake --build build-layout -j
ctest --test-dir build-layout --output-on-failure
./build-layout/kvse_layout
```

按同一 namespace 的分区号排序，允许跳号。倒数第二个必须为 3 GiB 的裸 DRAM_DISK，最后一个为 NAND。两者均须按 4 KiB 对齐起点，NAND 尾部不足 4 KiB 的部分不参与分配。所有 MiB 区间均为左闭右开。

| 分区 | 分区内位置 | 长度 | 4 KiB 块数 |
|---|---|---:|---:|
| DRAM_DISK | [0,64) MiB | 64 MiB | 16384 |
| DRAM_DISK / CMD | [64,68) MiB | 4 MiB | 1024 |
| DRAM_DISK / DATA | [68,1600) MiB | 1532 MiB | 392192 |
| DRAM_DISK | [1600,3072) MiB | 1472 MiB | 376832 |
| NAND | [0,分区末尾) | 分区容量 | 完整块数 |

保留区禁止分配。CMD 的槽号为 0 到 1023。DATA 的 4 KiB 相对地址为 0 到 392191。L2P 仍保存 namespace 绝对 LBA。NAND 额外偏移为 0 表示其地址基准等于分区起点，文件系统元数据仍占空间。不要把 NAND 的相对地址 0 作为测试写入地址。

## 自动扫描和上机测试

`kvse::discover_ublks` 按设备编号枚举 `/dev/ublkbN` 整盘块设备，排除控制节点、符号链接、分区和原生 NVMe。每块盘独立选择分区。例如 `ublkb2p5/p6` 和 `ublkb10p9/p12` 可同时使用。扫描不会格式化、挂载或写入设备。

1. 保持现有分区表，确认各盘的 DRAM 分区未挂载、未用作 swap，末分区只有一个可写的 XFS 挂载点。
2. 在能看到 qublk 进程的 PID 命名空间内运行。扫描器按 `/proc/self/mountinfo` 中的主次设备号匹配挂载点，从 `xnvme-qublk serve BDF/?nsid=N --be upcie --dev-id D --homi-id H` 的命令行匹配 `ublkbD`。以 root 运行硬件测试时只接受 root 的 xnvme-qublk 进程。缺少映射、同一编号多条映射或同一 BDF/NSID 重复导出时拒绝使用该盘。
3. 从仓库根目录运行。默认使用同级的 xal/build 和 xnvme/builddir，可设置 AISIO_ROOT 指向其它目录。脚本默认使用 build，可通过 KVSE_BUILD_DIR 改变。

```bash
export AISIO_ROOT="${AISIO_ROOT:-$(cd .. && pwd)}"
cmake -S . -B build -DKVSE_WITH_XAL=ON -DKVSE_BUILD_TESTS=ON -DKVSE_AISIO_ROOT="$AISIO_ROOT"
bash tests/kvse-real-test.sh software
bash tests/kvse-real-test.sh check
```

`software` 编译并执行模拟多盘、CPU 和镜像测试。`check` 只读检查全部盘，输出各盘的布局和就绪状态。就绪只代表发现阶段通过。实际打开时还会复核分区、XFS UUID 和 DRAM 独占权限。硬件写测试仅通过显式命令运行。

**以下命令在每块就绪盘上创建独立测试目录并保留文件。** 测试期间保持设备、挂载、分区表及文件 extent 稳定，保留 SIGRTMIN+7 和 SIGIO 给 XAL。

```bash
bash tests/kvse-real-test.sh nand
```

脚本分别运行 `kvse_xal_storage_engine_demo --scan` 和 `kvse_xal_chunk_demo --scan --rw`，逐盘检查两种介质的分配与回滚、4 MiB NAND dw/dr 和 XFS 读回。测试按盘串行执行。异常盘会报错，其他就绪盘继续测试。找不到整盘或任一盘失败时整体返回非零。原有手动指定设备的二进制参数仍可用于单盘诊断。

## 盘内搬运

**仅在所有目标盘的相同 DATA 范围和 CMD 槽都已独占预留、固件地址映射已核对时运行。** 参数依次为槽号、DATA 区内 4 KiB 块偏移和块数。测试使用 node 0、dev 等于各盘的 ublk 编号、ns 等于打开设备的 NSID。

```text
bash tests/kvse-real-test.sh roundtrip SLOT OFFSET_4K BLOCKS_4K --dram-rw
```

此命令先覆盖每块就绪盘的指定 DRAM DATA 范围并通过 dw/dr 校验。没有平台适配器时 cw/cr 跳过，若没有其他失败则返回 77。平台需用 KVSE_CMD_TRANSPORT_SOURCE 提供如下工厂，按 layout->cmd_page(slot, out) 取得绝对地址。单分区旧工厂无法接收新基址，不会被自动调用。

```cpp
extern "C" kvse::ICmdTransport *kvse_create_cmd_transport_for_layout(
    xnvme_dev *device, const kvse::NamespaceLayout *layout);
```

接入后，程序用新建的 NAND 文件取得连续 extent，在写租约内完成 cw、清空并核对 DRAM、cr、读回比较。单 packet 测试拒绝分散的目标 extent。命令引擎仍使用平台 ICmdTransport，软件不会伪造完成状态。出错或超时后须由平台确认排空，禁止直接复用目标或槽位。

DRAM 池为本进程内管理，提交日志不能证明断电后数据仍在。回放遇到裸 DRAM 提交时返回 Offline，恢复机制需另行核验盘端数据。短期 CPU 文件租约不覆盖异步 GPU I/O，已发布的 NAND 文件需由引擎独占管理到读者排空。
