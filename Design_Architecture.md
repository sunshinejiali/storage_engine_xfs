## Storage Engine 设计方案
本版采用单副本首写。一次写请求对应一个 object、一份分配结果、一次对象级完成回报。一个对象可以有多个 extent，所有 extent 都落在所选介质上。Load 可在盘上 DRAM 增加同内容的热副本。

# 一、总体架构流程概述

### 地址模型约定（实现中的统一规则）

CPU L2P、GPU `StarExtentV2` 和 COMMIT 元数据只保存 Namespace 绝对地址 `namespace_lba + lba_count`。DRAM/NAND Region 的 `base_lba + capacity_4k` 只属于磁盘配置，不作为 L2P 的第二份地址。构造盘端 CMD 时，根据 `ExtentRef.media` 选择对应 Region，通过 `StorageEngine::derive_cmd_address()` 派生 Region-relative 4KiB block offset/count，并完成对齐、范围校验。绝对地址是唯一事实来源，CMD 相对地址是临时计算结果。

![架构](image-13.png)

CPU 负责空间分配、对象提交、L2P 发布和旧位置回收。GPU 保存本会话已安装的 L2P 快照，命中后构造 NVMe 命令，通过uPCIe/xNVMe直接读写 SSD。CPU 选择后台搬运对象并写 CMD 页，盘上 APP 执行 dram_disk ↔ NAND 复制。初始版本只需要实现从DRAM -> NAND的写操作。

CPU会通过调用xal(底层XFS)来进行磁盘的分配。由于数据写入完全绕过xal，因此由CPU控制写入边界。CPU需要知道每个盘的写入数据大小，在分配时严格控制。

一个 object 一般包含 64 个 token，也支持尾对象。GPU 按 Layer-wise存储（后续可以支持多种存储模式，对CPU透明）。CPU 只处理字节数及地址范围。设备 I/O 按 4 KiB 对齐。

权威 L2P 为 object_id → stored_bytes、map_epoch、可选 DRAM 段表、可选 NAND 段表。每个段能定位到 DiskKey、真实 namespace LBA 和对象内偏移。DiskKey 唯一标识节点上的 NVMe namespace。
启动扫描和热插拔。
1. CPU 枚举节点上已就绪的 NVMe namespace，按分区号从小到大排序，选倒数第二个作为 DRAM_DISK，最后一个作为 NAND，读取分区起点、长度和 namespace LBA 大小。将布局登记到 DiskSpaceMeta。
2. 启动扫描和 udev add 事件复用相同的校验与注册逻辑。监听与扫描之间的事件须补处理；同一设备实例的重复 add 保留原分配表。remove 时标记 offline，禁止新分配和新 I/O，撤下受影响的映射，隔离旧队列并排空后释放原实例记录。
3. DRAM_DISK 总长 3072 MiB，按分区内 MiB 划分为 [0,64) 保留、[64,68) CMD、[68,1600) DRAM DATA 和 [1600,3072) 保留。NAND 从自身分区起点开始。各区间使用半开区间，初始化时检查对齐、容量和边界。

4. L2P使用GPU VRAM mirror路径，不依赖UVM，适配没有UVM的卡。
5. DRAM DATA 使用裸区分配器，NAND 使用 XFS 文件池，文件的物理位置通过 XAL 解析。上层 client 按 latent-kv /indexer-key 粒度生成固定大小 `obj-chunk`；引擎按目标介质预留数据块或 chunk 文件。


```C++
using NodeId = uint32_t;
using DevId = uint32_t;
using NsId = uint32_t;
using ObjectId = uint64_t;
using AssemblyId = uint64_t;
using MapEpoch = uint64_t;
using AllocGen = uint64_t;
using CmdSessionId = uint64_t;
using GpuSessionId = uint64_t;

enum class TargetMedia : uint8_t { DramData, Nand };
enum class Status : uint8_t {
    Ok, Busy, NotFound, AlreadyExists, OutOfSpace, InvalidArg,
    VersionMismatch, IoError, Timeout, Offline
};

struct DiskKey {
    NodeId node_id;
    DevId dev_id;
    NsId ns_id;
    auto operator<=>(const DiskKey&) const = default;
};
struct DiskKeyHash {
    size_t operator()(const DiskKey& k) const noexcept {
        size_t h = std::hash<NodeId>{}(k.node_id);
        for (uint32_t id : {k.dev_id, k.ns_id})
            h ^= std::hash<uint32_t>{}(id) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};
struct LbaRange {
    uint64_t start_lba;   // namespace 绝对 LBA
    uint64_t lba_count;
};
struct NvmePartitionInfo {
    DiskKey disk;
    uint32_t lba_size_bytes;    // 当前 ns 的 LBA 粒度：512 / 4096 B
    LbaRange dram_partition_lba, nand_partition_lba, cmd_lba, dram_data_lba, nand_lba;
    bool online;
};
struct DiskSpaceMeta;     // 第六节定义
class NvmeDiskInventory {
public:
    ~NvmeDiskInventory(); // 在 DiskSpaceMeta 完整定义后实现
    // 扫描本节点全部就绪 NVMe，输出每个 namespace 的 DRAM 和 NAND 分区信息
    Status ScanAllNvmePartitions(std::vector<NvmePartitionInfo>& out);
    // 单设备路径扫描校验，udev add 时复用
    Status ScanSingleNvme(const std::string& dev_path, NvmePartitionInfo& out);
    // 盘上线回调：校验布局、注册 DiskSpaceMeta，重复 add 保留原有分配表
    Status OnDiskAdd(const std::string& dev_path);
    // 盘下线：标记 offline、隔离队列、排空 IO、准备释放元数据
    // device_incarnation 区分“同路径但是换了一块新盘”
    Status OnDiskRemove(const DiskKey& disk, uint64_t device_incarnation);
    // 启动 udev 监听线程，持续捕获热插拔事件
    void StartHotplugWatcher();
    void StopHotplugWatcher();
private:
    // 以 DiskKey 索引每个命名空间独立的分配器、GC 队列、分配表
    std::unordered_map<DiskKey, std::unique_ptr<DiskSpaceMeta>, DiskKeyHash> disk_meta_map;
};
```


## 二、写数据流程
1. GPU 协调者通过 io kernel 发出 BeginAssemblyReq，携带 object_id , 该介质所在的TierAllocator位置以及存储的整对象长度。注意，不能在一个 object 内混合 DRAM + NAND 作为首写目标。
2. 为支持本版的同盘复制，首版放置策略把全部段放在同一个 DiskKey 上。分配完整后只返回一份 BeginAssemblyResp，包含一个 assembly_id 和按对象偏移排序的 extents。若预留到中途空间不足，归还已预留但未授予 GPU 的段，返回整对象分配失败。
- 按 `TargetMedia` + `DiskKey` 选定对应的 `FilePool`；
- 按 `object_size_bytes` 向上对齐到 chunk 固定尺寸，算出需要多少个 `obj-chunk`；
- 从该 pool 取出足够数量空闲 Chunk（ChunkId）；
- 对每一个 Chunk，调用 xnvme/xal，拿到该 chunk 文件对应的 `LbaRange`；
- 组装 `ExtentRef`（DiskKey + xal 返回的 LbaRange + AllocGen）；
- 按 object 偏移排序，映射为 `StarExtentV2` 返回给 GPU；
- 如果中间任何一步池无空闲 /xal 返回无效 LBA：**已经取出的 chunk 立刻归还回 pool，返回分配失败，维持 “对象整体分配失败” 语义**。
3. GPU 按自身 layout 和 extent 列表构造 NVMe 写命令。落在某段内的写地址为该段 start_lba 加上段内字节偏移除以 lba_size_bytes。跨段请求由 GPU 拆开，多个计算参与者在 GPU 侧协调共享的 4 KiB 块。
4. 全部必需段和子命令成功后，GPU 发送一次 ObjectWriteDoneReq(Success)。任一段失败时停止追加写，待所有已提交写终止，再发送一次 ObjectWriteDoneReq(Failed, reason)。CPU 按 assembly_id 接收整个对象的结果。
5. 成功时，CPU 一次发布整张段表、生成 map_epoch，直接写入共享映射区更新 GPU 可见的 L2P；失败时保留原已提交映射（如有），整批回收本次预留。

```C++
using ChunkId = uint64_t;

// 共享镜像区结构（这块整体放在 GPU VRAM，CPU 可写入、GPU 只读）
struct GpuL2pVramMirror {
    MapEpoch published_epoch;   // 本次镜像整体版本号，GPU 用来判断是否过期
    // 扁平化哈希/数组索引：ObjectId → L2PEntry（仅包含 stored_bytes、map_epoch、dram、nand 段表）
    // 里面没有额外的 vram 数据副本字段
};

struct ExtentRef {                    // CPU 的一次分配
    DiskKey disk;
    LbaRange range;
    AllocGen alloc_gen;

    std::optional<ChunkId> cid; // 新增：标记这个 extent 来自哪个 file-pool chunk
};
struct ObjectSegment {                // 已提交 L2P 和 CPU 侧预留共用
    uint64_t object_offset_bytes;
    ExtentRef extent;
};
using SegmentList = std::vector<ObjectSegment>;

struct StarExtentV2 {                 // GPU 可写的一个段
    DiskKey disk;
    uint64_t object_offset_bytes;
    LbaRange range;
    uint32_t access_token;            // 定制通道按协商规则校验
};
struct BeginAssemblyReq {
    ObjectId object_id;
    uint64_t object_size_bytes;       // 含 GPU layout 填充，末端分配另按 4 KiB 取整
    TargetMedia target_media;   // 新增：GPU 指定目标介质
};
struct BeginAssemblyResp {
    Status status;                    // 整个对象的分配结果
    AssemblyId assembly_id;           // Ok 时有效
    std::vector<StarExtentV2> extents;
};
enum class ObjectWriteResult : uint8_t { Success, Failed };
enum class WriteError : uint8_t { None, SubmitFailed, DeviceError, Cancelled };
struct ObjectWriteDoneReq {
    AssemblyId assembly_id;
    ObjectWriteResult result;         // 整个对象的最终 I/O 结果
    WriteError failure_reason;
};
struct ObjectWriteDoneResp {
    Status status;
    std::optional<MapEpoch> committed_epoch;
};
namespace StorageEngine {
BeginAssemblyResp BeginAssembly(const BeginAssemblyReq& req);
ObjectWriteDoneResp ObjectWriteDone(const ObjectWriteDoneReq& req);
}
```

示例。 对象 A 分配到同一盘的三个 DRAM 段。BeginAssemblyResp 返回三个段的一份计划。若第 1、3 段成功而第 2 段失败，GPU 只上报一次 A 失败；CPU 不发布 A 的任何新段，三个预留段在排空后一起归还。若三个段均成功，A 的三段在同一个 epoch 生效。分配和完成 RPC 重试应使用通道的同一请求标识；若通道不提供，BeginAssemblyReq 需携带 request_id。


![Write](image-4.png)

## 三、读数据流程
GPU 本地在 VRAM 的 `GpuL2pVramMirror` 查表：命中后选同一已提交版本的 DRAM 段表，只有 NAND 时直接用 NAND 段表。按请求的对象内范围定位涉及的一个或多个段，检查 stored_bytes、目标缓冲和对齐后下发直读。全部读完成且 DMA 对消费 kernel 可见后交付数据。已存在同版 NAND 后备时，允许在 DRAM 读失败后从 NAND 重读。

本地缺失返回 Miss，由 GPU 上层处理。该次 miss 无须向 CPU 查询或触发 L2P 更新；CPU 正常推送对象提交和搬迁产生的增量。首写后要求立即读的调用方可等本 GPU 安装到写回执中的 committed_epoch。设备 I/O 错误单独返回。

## 四、Offload 流程
盘上唯一的搬运 packet 格式如下。R、W 都先填 dram_lba 再填 nand_lba；data_size 是 4 KiB 块数。如下类型是设备 ABI，CPU 的任务元数据保存在页外。
```C++
enum dram_cmd_type : uint8_t {
    dram_cmd_unuse = 0,
    dram_cmd_read  = 1,
    dram_cmd_write = 2,
    dram_cmd_end   = 3,
};
struct DramPacket {
  uint8_t pkt_type; // enum dram_cmd_type
  uint8_t rsp_stu;  // enum dram_rsp_stu
  uint8_t reserved[2];
  uint32_t dram_lba;  // 4KB aligned
  uint32_t nand_lba;  
  uint32_t lba_size;
  uint8_t reserved2[16];
};
struct alignas(4096) DramPage {
  uint16_t pkt_id;  // 0: first packet in page；1: second packet in page
  uint8_t page_use; // enum dram_pkt_step
  uint8_t pkt_sum;  // number of packets in page
  uint32_t page_crc; // CRC32 of the page
  uint8_t page_reserved[56];
  DramPacket packets[126]; // 126 * 32 = 4032
};
enum dram_pkt_step {
	dram_page_unuse = 0,
	dram_page_to_dev,		// host write data
	dram_page_in_proc,		// device in process
	dram_page_cplt,			// device update completed
	dram_page_max_step,
};
enum dram_rsp_stu : uint8_t {
    dram_rsp_unuse = 0,
    dram_rsp_ok,
    dram_rsp_type_err,
    dram_rsp_lba_err,
    dram_rsp_size_err,
    dram_rsp_max_err,
};
```

NAND 的基址为最后一个分区的起始 LBA，额外偏移为 0。文件 extent 从分区内地址换算到绝对 LBA 时只加一次分区起点。CPU 的 64 位 LBA 在编码为 packet 的 32 位地址前，须按固件地址单位换算，并检查首尾均不越界。data_size 的计量单位始终为 4 KiB。
1. DRAM DATA 空闲量低于低水位时，CPU 选择对象，优先选已有同内容 NAND 后备的对象，其余按进入 DRAM 的时间做 FIFO。只有 NAND 的对象直接结束。
2. 已有有效 NAND 后备时，直接发布 NAND-only，并登记整个旧 DRAM 段表退役。此次 Offload 不写 CMD 页。
3. 只有 DRAM 时，固定源段、预留同盘 NAND 目标段。按源与目标的连续边界和对象逻辑偏移配对，生成一个或多个 W packet。一页可装多个对象，一个对象也可跨多页。先登记每个对象全部计划片数。页满 126 条或本批结束时写完整 4096 B，pkt_sum 填有效条数；尾页可只装一条。
4. CPU 发命令，盘上 APP 执行复制。CPU 读回本次提交的 CMD 页，逐条查看 rsp_stu。0 继续等，1 记录该片段成功，2 记录该片段失败。未知状态或超时须保留相关范围，待队列层确认终态或完成隔离与排空。
5. 每个对象的所有片段成功后，复核原 map_epoch、源分配和目标预留。CPU 一次发布全部 NAND 段、撤下全部旧 DRAM 段、登记退役并生成 GPU 增量。任一片段失败，待本对象所有可能触及目标的命令终止后，归还本次目标，保持当前已提交映射。相邻对象独立处理。

```C++
enum class MoveDirection : uint8_t { Offload = 'W', Load = 'R' };
struct OffloadCandidate {
    ObjectId object_id;
    MapEpoch expected_epoch;
    uint64_t reclaimable_bytes;
};
struct CmdPageRef {
    DiskKey disk;
    CmdSessionId session_id;
    uint16_t page_slot;             // 0～511
    uint64_t slot_generation;       // CPU 侧区分该槽的不同次使用
};
namespace StorageEngine {
    std::vector<OffloadCandidate> SelectOffloadVictims(
        const DiskKey& disk, uint64_t bytes_to_reclaim);
    Status BeginOffload(ObjectId object_id, MapEpoch expected_object_epoch);
}
namespace SsdCmdQueue {
    Status SubmitPage(const CmdPageRef& slot, const dram_page_type& page);
    Status ReadPageStatus(const CmdPageRef& slot, dram_page_type& out_page);
}
namespace SsdApp {
    Status HandlePage(const CmdPageRef& slot, dram_page_type& device_page);
}
```

BeginOffload 的 Ok 表示已处理无需复制的分支或已接受后台工作；需要复制时以完成后发布的 L2P 为准。盘端接口里的 slot 表示已绑定的页槽上下文，CPU 的完整 CmdPageRef 不占用 packet 字节。

![Offload](image-5.png)


## 六、GC 流程（修改：分配与回收暂时xal处理，CPU只是调用）
GC 按 `DiskKey + TargetMedia` 独立调度，区分 `AbandonedExtent`（未发布、废弃预留）和 `RetiredExtent`（曾经对外发布、已经标记退役）两条队列。

`RetiredExtent` 对应的 L2P 条目，是在标记退役（Offload / Load 切换介质）的时候就由 CPU 直写共享内存完成修改；GC 不再负责修改 L2P，只等安全条件满足后回收地址。

```C++
enum class ExtentState : uint8_t { Reserved, Live, Retired };
struct AllocKey {
    uint64_t start_lba;
    AllocGen alloc_gen;
    auto operator<=>(const AllocKey&) const = default;
};

struct ExtentMeta {
    ExtentRef extent;
    TargetMedia media;
    ExtentState state;
    uint32_t device_refs;
};
struct TierAllocator {
    LbaRange region;        // 本介质在 namespace 内的合法 LBA 范围（dram_data_lba / nand_lba）
    uint64_t reserved_bytes;// 前台写保留容量
    uint64_t low_watermark; // Offload 触发水位（仅 DRAM DATA）
    uint64_t used_bytes;    // 已分配统计（来自 FilePool 上报，本地做水位判断）
};
struct RetiredExtent {
    ExtentRef extent;
    uint64_t device_incarnation;
    MapEpoch retire_epoch;
    // 所有 GPU 会话的安全水位跟踪，用来判断没有读者
    std::vector<GpuSessionId> readers;
};
// 预留但是最终失败、没有发布到 GPU L2P 的废弃分配
enum class OwnerKind : uint8_t { ObjectWrite, BackgroundCopy };
struct AbandonedExtent {
    ExtentRef extent;
    uint64_t device_incarnation;
    OwnerKind owner_kind;
    uint64_t owner_id;                // assembly_id 或 CPU 工作记录的 work_cookie
    bool submission_closed;
    // GC 同时核对所属首写/搬运工作的排空结果和 ExtentMeta::device_refs
};
struct GcQueues {
    std::deque<RetiredExtent> retired;
    std::deque<AbandonedExtent> abandoned;
};
struct DiskSpaceMeta {
    NvmePartitionInfo partition;
    uint64_t device_incarnation;
    TierAllocator dram_allocator, nand_allocator;
    std::map<AllocKey, ExtentMeta> allocations;
    GcQueues dram_gc, nand_gc;
};
struct ReclaimResult { size_t extent_count; uint64_t reclaimed_bytes; };
namespace StorageEngine {
void ReportGpuSafeEpoch(GpuSessionId session, MapEpoch safe_epoch);
// CPU 直写共享 L2P 表：更新/删除条目，GPU 无感知、不参与
// 这个接口在标记对象 Retired / 发布新 L2P 时调用，不是 GC 内部调用
Status UpdateSharedGpuL2p(SharedGpuL2pRegion* region, const L2PEntry& entry, bool remove);
ReclaimResult CollectGarbage(const DiskKey& disk, TargetMedia media, size_t max_extents);
}
```
allocations 在一个 DiskKey 内以 (start_lba, alloc_gen) 为键。同一起始地址重新分配须取得新的代次。校验旧分配、移除记录并归还相应空闲段应在同一临界区完成，只合并同介质的相邻空闲段。

![GC](image-7.png)

## 七、CPU 模块详细设计
CPU 维护四类状态：已提交的对象 L2P、各 namespace 的空间分配表、按 assembly_id 管理的首写预留、按 CMD 页槽管理的在途后台复制。CPU 只跟踪首写的对象级结果；后台 packet 由 CPU 下发，因此 CPU 需要跟踪它们的完成情况。

```C++
struct L2PEntry {
    ObjectId object_id;
    uint64_t stored_bytes;
    MapEpoch map_epoch;
    std::optional<SegmentList> dram;  // 存在时必须覆盖整个对象
    std::optional<SegmentList> nand;  // 同内容完整后备
};
struct PacketOwner {
    ObjectId object_id;
    uint64_t work_cookie;            // 仅用于 CPU 内部关联此次工作
    uint32_t piece_index;
    bool consumed;
};
struct PendingPage {
    CmdPageRef ref;
    uint8_t pkt_count;
    std::array<PacketOwner,126> owners;
};
struct ObjectCopyProgress {
    ObjectId object_id;
    MapEpoch expected_epoch;
    MoveDirection direction;
    SegmentList source, target;
    uint64_t remaining_packets;      // 本对象全部计划片段，含跨页部分
    bool any_failed;
};
namespace StorageEngine {
Status OnPacketDone(PendingPage& pending, uint8_t pkt_idx, uint8_t rsp_stu);
}
struct L2PUpdateBatch {
    MapEpoch base_epoch, new_epoch;
    std::vector<L2PEntry> upserts;
    std::vector<ObjectId> removed;
};
class L2PManager {
public:
    Status CommitObject(const L2PEntry& next, std::optional<MapEpoch> expected,
                        MapEpoch& out_published);
    Status BuildIncrementPush(MapEpoch from_epoch, L2PIncrementPush& out) const;
    Status LookupLatest(ObjectId object_id, L2PEntry& out_entry,
                        MapEpoch& observed_epoch) const;
};
```
- 页提交前先建立 (CmdPageRef, pkt_idx) → PacketOwner 关联。重复轮询同一终态只消费一次。一个对象的 remaining_packets 归零且 any_failed 为假才允许发布。确定未下发的剩余片段可结为失败；提交结果不明的片段仍须等设备终态。
- CommitObject 在同一次元数据更新中核对对象预期版本、目标分配代次，安装位置、记录旧位置退役并生成增量。首次创建传空 expected。发布后的 GPU 推送可重试。
- 段表按 object_offset_bytes 升序排列。每份有效段表在对象逻辑上无重叠、无缺口，覆盖整个对象；末段允许 4 KiB 对齐填充。搬运源、目标可以有不同的分段边界，复制计划须覆盖所有已存储的字节。
- CPU 内存模型可以使用 vector 和 optional。下发 GPU 时将对象条目和段描述符序列化成平坦数组，用下标和数量索引，按同一 epoch 安装。不能把宿主容器地址直接复制给 GPU。
- 页槽复用前须确认全部有效 packet 已处理、且设备已交还该槽。CPU 本地 slot_generation 用于拒绝过期回调。设备端对新一轮提交的确认由页交接协议保证。
- 评估时分别记录每对象 extent 数、最大连续空闲段、CMD 页平均有效 packet 数、等待 GC 的字节数和前台写分配等待 P99。只有已经归还的空间才计入实际空闲量。


## 八、GPU 模块详细设计
1. GPU 按 DiskKey 选择已绑定的 NVMe 队列和 namespace，通过起始 LBA、范围及对象内偏移构造命令。读取使用本会话的已提交快照，首写使用 BeginAssemblyResp 的整对象可写计划。
2. 同一对象可有多个 TP/DP 参与者和多条 NVMe 命令。GPU 协调者负责段覆盖、完成汇总及失败原因，CPU 只接收一个 ObjectWriteDoneReq。
3. 快照安装水位与读排空水位分别推进。safe_epoch = E 表示早于 E 的批次已经关闭提交入口并排空，包括已取地址尚未提交的读和重试。

```C++
// GPU L2P 共享映射区管理器：CPU 持有，用来直接写 GPU 侧表
// 这块 VA 是初始化阶段建立的 CPU 可写、GPU 可读的共享映射
struct SharedGpuL2pRegion {
    void* cpu_write_ptr;    // CPU 虚拟地址，直接写
    uint64_t gpu_va;        // GPU 看到的虚拟地址
    size_t capacity_bytes;
    // 配套版本表、epoch 管理，CPU 独占写
};
```


## 九、NVMe SSD 模块详细设计
- CMD 区固定 4 MiB，共 1024 个 4 KiB 页槽。一页 64 B 页头，最多 126 个 32 B packet。盘按 pkt_sum 处理有效项，校验范围和方向；在该 packet 的所有子 I/O 终止后写回 rsp_stu。提交 CMD 页的完成只代表页写入完成。
- DRAM DATA 区固定 1532 MiB，与 CMD 区合计 1536 MiB。按整对象请求分配，可优先连续分配，也可使用同介质多个 extent。满 64-token 对象可用常见尺寸槽；尾对象按实际长度对齐。前台写和 Load 共享 DATA 空间，Load 受写保留水位限制。
- NAND 区和DRAM区，由GPU确认数据直接分配在DRAM上还是NAND上。
- 固件联调边界包括 packet 地址字段使用的 LBA 单位及基址、设备字节序、page_crc 的覆盖和回填规则、page_use 页交接顺序、轮询可见性与复位排空保证。保留字节清零；这些约定在设备适配层统一实现

