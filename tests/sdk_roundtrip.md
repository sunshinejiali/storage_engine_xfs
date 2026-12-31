# UBLK 双分区对象迁移

## 运行前提

当前联调入口只选 /dev/ublkb2，BDF 0000:03:00.0，NSID 1，HOMI_ID 1。
P5 是裸 DRAM，P6 以可写 XFS 挂在 /mnt/nvme-ublk-p6。保留原来的
xnvme-qublk 进程和挂载，不要切换 NVMe 驱动。库按注册的 NamespaceLayout
执行，不依赖上述设备名。每块盘独立打开 XalContext 和管理队列。

P6 的起点是 60979200，大小为 1012760576，均以 512 字节扇区计。
P6 物理块 0 的命令偏移就是 0。P5 大小只参与分区布局校验，不参与 P6 地址计算。
例如 (60979304 - 60979200) / 8 = 13，盘侧访问 P6 的字节偏移应为 0xd000。
实际联调取决于当前新文件的 extent，不能把 13 或 0 当成固定裸写位置。
确认 DPU 的 raw ioctl 打开 P6，使用 nand_lba_ofst × 4096。
如果运行的应用仍在 P6 内额外加 3072 MiB，需先由固件侧修正。
本程序没有兼容偏移猜测，也不会修改盘侧 SDK。

## 上机命令

在仓库根目录执行。脚本使用 build-sdk-single 目录，不会格式化或挂载设备。

```bash
export AISIO_ROOT=/home/keyvalue/wanglei/code/storage/aisio
bash tests/kvse-sdk-test.sh check
```

check 只核对主机环境。确保 COM5 上 dram_disk 已运行，sgl_run 和 cmd_proc
已启动，CMD 队列刚初始化且 head 为 0，无其他写入者、在途命令或在用 DRAM。
预留 CMD 槽 0、1、2，DATA 第 1024、1025、1026 块和独立 P6 测试文件。
不要在共享业务盘上运行。满足条件后执行一次以下命令。

```bash
bash tests/kvse-sdk-test.sh roundtrip 60979200 1012760576 --fresh-exclusive
echo "exit_code=$?"
```

roundtrip 包含首次 CR 检查。单独用 probe 会消耗槽 0，不能接着运行 roundtrip。
工具也可在 KVSE_BUILD_TESTS=OFF、KVSE_WITH_XAL=ON 下编译。直接运行时使用
`kvse_sdk_roundtrip --roundtrip 60979200 1012760576 --fresh-exclusive`，
并像脚本一样设置运行库路径和设备访问权限。

## 应用接入

1. 用 discover_ublks 和 XalContext::open_ublk 打开目标盘。创建独占的 XFS
   池目录并打开 FileMetadataLog。调用 StorageEngine::register_namespace。
   上下文、日志和 L2P 的生命周期必须覆盖整个引擎，不要并发绕过引擎使用同一设备。
2. 在第一次分配 DRAM 前，针对该盘调用一次
   `engine.start_cmd_session({node, disk.id, disk.homi.nsid})`。该操作有真实 I/O。
   传入 SDK 中 CMD 环和 DATA 的 DCMA 地址可能重叠，故保留 DATA 前 1024 块，
   另用第 1024 块做 CR 探测。DRAM 的相对地址基准保持不变。
   主机只给独占 XFS 文件写一个随机标记。引擎清零探测块并通过固件 CR
   读回标记，完整比对 4096 字节。失败时禁止 CW。仅打开设备不会做这一步。
3. 用 begin_assembly 申请 DRAM 对象，根据返回的绝对 LBA 写入，成功后调用
   object_write_done。等全部写入完成才可提交。示例用库的 dw/dr 先做真盘校验。
4. 调用 `engine.begin_offload(id, expected_epoch)`。读回成功后，重新
   read_lookup 获取 NAND 映射和新 epoch。调用 `engine.begin_load(id, nand_epoch)`
   回载到新分配的 DRAM，再次 read_lookup。两个接口都是同步的。旧 epoch 返回
   VersionMismatch。完整调用示例见 tools/kvse_sdk_roundtrip.cpp。
5. 引擎在同盘分配目标，逐文件持有 XAL 租约，核对实际物理 extent，
   根据 DRAM 和 NAND 分段边界拆包。每次传输只发一个包。主机通过 xNVMe
   写 CMD 页并轮询回包，盘内负责搬运。引擎独立读回两端核对内容，
   再提交元数据、切换 CPU L2P、发布 GPU 映射并退役旧位置。
   主机不通过向目标数据区补写来掩盖搬运失败。校验增加读流量，当前实现面向正确性。
   失败且完成状态不明时保留目标，不允许复用。GPU 发布失败按已有 retry_gpu_publish
   机制处理。未实现自动淘汰、旧 GPU 读者排空或跨重启的易失 DRAM 恢复。

## 判定与故障处理

- 只有退出码 0 和 `[PASS] dw/dr/cw/cr + XFS O_DIRECT bytes=4096` 同时出现
  才算本次四接口通过。工具还检查了三个递增 epoch、CW 后 XFS 内容和
  清空旧 DRAM 后从新 DRAM 块读取的内容。不会测试断电持久性。
- POST 表示准备写 CMD 页。核对 COM5 的 cmd submit list、dev_name、nofst、
  flag、ret 和 rsp_stu。step=3 且 rsp=0 时仍等待。主机必须可从对应 CMD LBA
  读回盘内更新后的页。只读回提交页会超时。CRC 按该 SDK 回显提交值处理。
- 如出现超时或命令通路错误，保留测试目录、分区和槽位，确认盘侧完成或排空后
  再恢复。不要立即重复启动。若 CR 标记不符，检查实际 P6 字节偏移和 DATA 映射。
- SDK 的 24 字节包从第 64 字节开始，126 包结构为 3088 字节，传输页补齐至 4 KiB。
  上传版本的复制长度对多包不安全，故每页只使用一个包。其 head 按 1024 取模、
  tail 按 512 取模，当前每个独占会话最多提交 511 页，包含探测页。
  达到上限返回 OutOfSpace。该限制只能在盘侧修正并验证队列回绕后放宽。
  当前同步迁移持有引擎锁，尚未支持多请求并发或在线重置。
