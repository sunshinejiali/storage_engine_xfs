# 单盘 4 KiB 固件联调

针对随附的 dram_disk 源码和主机 keyvalue-MS-7C75。只接受 /dev/ublkb2、
BDF 0000:03:00.0、NSID 1、HOMI_ID 1、P5 原始区和 P6 XFS /mnt/nvme-ublk-p6。
保留原 kvse_cw_cr_integration 供其他平台使用。新目标不参加自动写盘测试。

## 1. 主机编译和只读检查

在打过补丁的仓库根目录运行。默认用仓库上一级的 xal 和 xnvme 构建树。

```bash
export AISIO_ROOT=/home/keyvalue/wanglei/code/storage/aisio
bash tests/kvse-sdk-test.sh check
```

只读指不向目标盘提交测试写入。确认 xnvme-qublk 的 --dev-id 2、BDF、NSID、
HOMI 以及挂载点。不要把 ublk 节点当作原生 NVMe 交给 edgeblaze_libvirt_serv。
不要解绑正在为已挂载 XFS 服务的控制器。远端九分区设备不适用本测试。

## 2. 在该盘的 DPU Linux shell 读取参数

请通过平台已支持的管理通道进入这块盘。主机的 /sys、另一台 Ubuntu 主机、
dram_disk 命令提示符都不能替代盘内 Linux shell。先确认与主机是同一命名空间、
相同绝对地址坐标。以下只读取信息。

```sh
cat /proc/partitions
last=0
for p in /sys/class/block/nvme0n1p*; do
    [ -r "$p/partition" ] || continue
    n=$(cat "$p/partition")
    echo "$p start=$(cat "$p/start") size=$(cat "$p/size")"
    if [ "$n" -gt "$last" ]; then last=$n; fi
done
if [ "$last" -gt 0 ]; then
    p=/sys/class/block/nvme0n1p$last
    echo "DPU_PAIR $(cat "$p/start") $(cat "$p/size")"
fi
ps | grep '[d]ram_disk'
```

确认运行版本与提供的 SDK 一致，sgl_run 和 cmd_proc 已启动，无其他用户或在途命令。
需要独占、刚初始化且 head 为 0 的 CMD 队列。预留 CMD 槽 0、1、2、DATA 块 1024
和对应 DCMA 区域，确认测试盘 DRAM 区可覆盖。不要和业务共享这块盘做本测试。
若无法确认盘内服务、映射或独占条件，停在第 1 步。没有 DPU_PAIR 时不要猜值。

## 3. 在原主机运行一次

在仓库根目录粘贴 DPU_PAIR 后的两个数字，单位为 sysfs 的 512 字节扇区。
roundtrip 已包含探测，不需要先跑 probe。

```bash
read -r -p 'DPU start size: ' DPU_START DPU_SIZE
bash tests/kvse-sdk-test.sh roundtrip "$DPU_START" "$DPU_SIZE" --fresh-exclusive
echo "exit_code=$?"
```

如需只排查 CR，可将 roundtrip 改成 probe。probe 也会写新测试文件、DRAM 和
CMD 槽 0，成功后不能直接接着运行 roundtrip。每次运行都需要新的空队列。

- drv_ssdmsg.cpp 选择盘内编号最大的分区。dram_disk.cpp 的 raw ioctl 在该分区内
  额外加 3072 MiB。按 XAL 文件的绝对地址减去盘内分区起点和 3072 MiB，
  再除以 4096 得到命令里的 NAND 块偏移。若盘内最后分区与 P6 同起点，
  P6 前 3 GiB 不可达。若最后分区等于 P5 且只有 3 GiB，也不可用。
  程序会拒绝窗口外的 extent。不要手动改偏移绕过检查。
- 先用 O_DIRECT 向新建的私有文件写入随机标记，持有 XAL 租约并核对实际 extent。
  清零 DRAM 后通过槽 0 发 CR。只有回包和 DRAM 标记都正确才继续。
  DW/DR 校验另一组随机数据，槽 1 发 CW，独立读 NAND 检查，清零并确认后
  槽 2 发 CR，再 DR 校验。释放租约后通过 XFS O_DIRECT 复读文件。
- POST 只表示准备下发。成功要求退出码 0 且输出
  `[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=4096`。没有测试断电持久性。
- 固件将包复制到内部队列 head，当前源码不足以证明主机能从对应 CMD LBA
  回读该副本。本程序把这一点作为待测条件。没有回包、CRC 或 ID 不匹配会超时。
  step=3 且 rsp=0 仍须等待。rsp=6 表示盘侧 I/O 错误。任何失败均保留文件，
  在确认 DPU 无在途 DMA 前不得删除文件、复用槽或 DATA、重试或切换驱动。
  对照主机 POST/POLL 和 DPU 的 cmd submit list、dev_name、nofst、ret、rsp_stu。
  若 DPU 已完成而主机只读到提交页，需确认平台提供的完成队列或映射接口。

## SDK 限制

包为 24 字节，页结构为 3088 字节，传输仍为 4096 字节。只用一个包，
前 24 字节与主机字段对齐。当前固件按 64 + pkt_sum × 3088 复制，
两个包就超过 4 KiB。入队和出队取模分别是 1024 和 512。本测试只用前三槽。
固件不重算 CRC。适配器先核对固件回显的提交 CRC、ID、包字段和实际状态，
再为主机接口重新计算完成页 CRC。不能据此宣称固件校验过 CRC。
DATA 的 DCMA 基址和 CMD 队列存在重叠风险，测试避开前 1024 个块，
并通过首个 CR 验证假定的 DATA 相对地址。没有改动 SDK。
