# DRAM_DISK 与 NAND 双分区联调

## 先检查布局

在仓库根目录编译只读工具。它读取 sysfs，不依赖挂载、HOMI 或 XAL，也不会改变分区表。

```bash
cmake -S . -B build-layout -DKVSE_WITH_XAL=OFF
cmake --build build-layout -j
ctest --test-dir build-layout --output-on-failure
./build-layout/kvse_layout /dev/nvme1n2
# qublk 模式改用实际导出的整盘设备，例如 /dev/ublkb2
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

## 上机准备

确认没有其它应用使用 DRAM 分区，保留现有分区表。DRAM 分区不挂载、不创建文件系统。打开时使用 O_EXCL 申请该分区，失败即停止。仅在末分区挂载 XFS。若原来挂载 p4 而当前存在 p5、p6，则传入 p6 的挂载点。程序不会自动格式化或迁移数据。切换布局后使用独立的新元数据日志和测试池，避免旧地址误用。

```bash
AISIO_ROOT=/home/keyvalue/wanglei/code/aisio bash tests/run_aisio.sh --test
```

aisio 目录应包含相互匹配的 xal/build 与 xnvme/builddir，支持 HOMI、XAL 的 UUID 和 attach_fd 租约接口。已安装库可省略 KVSE_AISIO_ROOT，改走 pkg-config。--test 运行本地测试，文件后端用例需要支持 FIEMAP、O_DIRECT、租约及稀疏文件。两个手动用例在 CTest 中禁用，未提供参数的四接口用例返回 77。

以下示例假设原有 HOMI 和 qublk 已运行，挂载点为 /mnt/nvme-ublk-p6。请按实际设备替换。上机命令会创建 NAND 测试文件。

```bash
M=/mnt/nvme-ublk-p6
findmnt -M "$M" -t xfs
sudo ./build-aisio/kvse_xal_storage_engine_demo 0000:c5:00.0 "$M" "$M/kvse-plan" --homi 1 1
sudo env XFS_MOUNT="$M" bash tests/run_aisio.sh --rw
```

第一条 demo 验证两个介质的分配与回滚，第二条创建新文件并验证 NAND 直接写读与 XFS 读回。原生模式可给 demo 传 /dev/nvme1n2 并去掉 --homi 1 1。进程需保留 SIGRTMIN+7 和 SIGIO 给 XAL。硬件测试期间禁止其它进程修改测试文件、迁移块或改变分区。

## 盘内搬运

四接口程序参数已随布局更改。只有在确认目标 DRAM 范围、CMD 槽及 NAND 测试池均可覆盖时使用。

```text
kvse_cw_cr_integration <namespace|BDF> <NAND-XFS-mount> <pool-dir> <node> <dev>
    <slot> <dram-offset-4k> <blocks-4k> --dram-rw [--homi <nsid> <homi-id>]
```

此命令会覆盖指定 DRAM DATA 范围。先用 dw/dr 校验数据，未链接平台适配器时返回 77。平台需用 KVSE_CMD_TRANSPORT_SOURCE 提供如下工厂，按 layout->cmd_page(slot, out) 取得绝对地址。单分区旧工厂无法接收新基址，不会被自动调用。

```cpp
extern "C" kvse::ICmdTransport *kvse_create_cmd_transport_for_layout(
    xnvme_dev *device, const kvse::NamespaceLayout *layout);
```

接入后，程序用新建的 NAND 文件取得连续 extent，在写租约内完成 cw、清空并核对 DRAM、cr、读回比较。单 packet 测试拒绝分散的目标 extent。命令引擎仍使用平台 ICmdTransport，软件不会伪造完成状态。出错或超时后须由平台确认排空，禁止直接复用目标或槽位。

DRAM 池为本进程内管理，提交日志不能证明断电后数据仍在。回放遇到裸 DRAM 提交时返回 Offline，恢复机制需另行核验盘端数据。短期 CPU 文件租约不覆盖异步 GPU I/O，已发布的 NAND 文件需由引擎独占管理到读者排空。
