# 67 · 录制回放：把一份录制按原时序重放

> 平台：Linux（x86-64 Release / GCC 13.3，16 核测试机）。验证状态：**已验证**（本机
> `replay_test` 7/7；端到端 E2E 统计见 §6）。范围：`include/keel/recorder.h` 的
> `Player` 定时回放模式；**不改 `Recorder` 的现有 API，也不改 KEELREC v1 线格式**。

## 1. 问题：录制有了，回放只有"读"没有"放"

在这次改动之前，`recorder.h` 里的 `Player` 只做一件事：顺序解帧 + 验 CRC +
可选地按通道过滤。它能回答"文件里有什么帧"，但没有回答"怎么把帧按原来的节奏
重新灌回通道"：

| 能力 | 改动前 | 改动后 |
|---|---|---|
| 顺序解码 / CRC / 截断检测 | 有 | 保持 |
| 按时间戳定位（`SeekTime`） | 有（O(文件)） | 保持（顺序读取模式） |
| 按录制时序重新发布 | **没有** | `Next(Item&, now_ns)` |
| 倍速 | **没有** | `Config::speed` |
| 时间戳重基到"现在" | **没有** | `Config::rebase_timestamps` |
| 尽快灌完（压力/吞吐） | **没有** | `Config::preserve_timing=false` |
| 总帧数 / 已放帧数 | **没有** | `total_frames()` / `played_frames()` |
| 损坏文件在 Open 期失败并给偏移 | 只有文件头校验 | 整份录制扫描 |
| 从中间跳转回放 | 只有底层 `SeekTime` | `SeekToRecordTime()` |

`docs/02-api.md` §9.2 与 `docs/25-api-drift.md` M-14 早就把这条缺口写清楚了：
实现只提供"按时间戳把记录读出来"，没有时钟注入、没有节拍。本次补的是**生产者侧
的定时重放**，不是 `SimClock` / 确定性调度（那个仍是缺口，见 §8）。

## 2. 实际形态：一个 `Player`，两种模式

`Player` 原本就被 `keel-cli analyze`、`tests/recorder_test.cc`、`tests/fuzz_recorder.cc`
使用。改名或替换会无谓地动这三个消费点，因此本次**在同一个类里加了互斥的 replay
模式**；顺序读取路径的签名与行为完全不变。新增的公开面如下（真实签名以
`include/keel/recorder.h` 为准）：

```cpp
namespace keel {

class Player {
public:
    struct Config {
        double speed = 1.0;             // 倍速；必须有限且 > 0
        bool preserve_timing = true;    // true=按录制时序；false=尽快灌完
        bool rebase_timestamps = true;  // true=target 重基到首个 Next 的 now_ns
    };

    struct Item {
        std::string channel;
        const std::byte* data = nullptr;  // 指向 Player 内部缓冲
        size_t len = 0;
        uint64_t seq = 0;                 // 原始序号（对齐 e2e::Checker）
        uint64_t record_ts_ns = 0;        // 相对录制起点（未按 speed 缩放）
        uint64_t target_ns = 0;           // 应发布时刻（重基 + 按 speed 缩放）
    };

    // 定时回放。失败返回 nullopt，原因写入 *error（也写 last_open_error()）。
    static std::optional<Player> Open(const char* path, const Config&, std::string* error);

    // 到期返回 true 并填 Item；未到期返回 false，只填 Item.target_ns
    // （调用方据此睡到该时刻）；finished()/出错时返回 false 且 Item 全空。
    bool Next(Item& out, uint64_t now_ns);

    bool finished() const;
    size_t total_frames() const;   // Open 扫描时算好
    size_t played_frames() const;  // 本次 Open 后实际交出的帧数

    bool SeekToRecordTime(uint64_t record_ts_ns, uint64_t now_ns);

    // 诊断
    uint64_t base_ts_ns() const;
    uint64_t end_ts_ns() const;
    uint64_t duration_ns() const;

private:
    // 原有的顺序读取 API 原样保留：
    static std::unique_ptr<Player> Open(const std::string& path);
    bool Next(Record* out);
    bool SeekTime(uint64_t ts_ns);
    void SetChannelFilter(std::vector<std::string>);
};

}  // namespace keel
```

典型用法：

```cpp
std::string error;
Player::Config config;  // speed=1, 按原时序, 重基到 now
auto player = keel::Player::Open(record_path, config, &error);
if (!player) {
    std::fprintf(stderr, "open failed: %s\n", error.c_str());
    return 1;
}
while (!player->finished()) {
    const uint64_t now = NowNs();  // 必须是单调时钟
    keel::Player::Item item;
    if (player->Next(item, now)) {
        publisher[item.channel]->Publish(item.data, item.len);
    } else if (!player->error().empty()) {
        break;  // IO 错误
    } else {
        SleepUntil(item.target_ns);  // 还没到期
    }
}
```

几条必须遵守的契约：

- `item.data` 指向 Player 内部缓冲，**下一次 `Next` / `SeekToRecordTime` / 析构
  后失效**；要跨调用保存就自己拷贝。
- `now_ns` 只由调用方提供，Player 内部不读时钟。这让"虚拟时钟 / 手工推进"的
  测试是确定性的，也避免把回放绑定到某一条系统时间轴上。
- `Open` 会顺序扫描整份录制（解帧 + CRC），因此 `total_frames()` 在 Open 返回时
  已经准确，损坏/截断在 Open 阶段就失败，错误信息带记录偏移，例如：
  `回放打开失败：文件在偏移 1695 处损坏：记录 CRC32C 校验失败`。
- 定时回放模式与顺序读取模式互斥：replay 模式下调 `Next(Record*)` / `SeekTime`
  会明确报错，避免"跳过时序调度"的静默误用。

## 3. 五个必须回答的问题

### 3.1 时间戳重基：默认重基到"按下回放的那一刻"

**决策：`rebase_timestamps` 默认 `true`；`record_ts_ns = ts_ns - min_ts`，
`target_ns = anchor + record_ts_ns / speed`，`anchor` 在首次 `Next` 时取
`now_ns - 首帧的 record_ts/speed`（首帧因此恰好在此刻到期）。**

理由：

1. 录制里的 `ts_ns` 是**当时的单调钟**（例如 `steady_clock`），换一台机器、
   甚至同一台机器重启后，这个数都落在完全不同的时间轴上。直接拿它当发布的
   目标时刻，读者看到的是"过去的时刻"或"几十年后的时刻"，而不是"现在"。
2. 回放要保留的是**间隔**，不是绝对数。重基后第 2 帧与第 1 帧的 target 差
   仍然等于录制里的相对间隔，时序语义完整保留。
3. 锚点放在**首次 `Next`** 而不是 `Open`：Open 可能要做全文件扫描、调用方可能
   还要建通道/起线程，这些准备时间不该算进回放时间轴——否则第一帧一出门就
   已经迟到几百毫秒。首帧 `target == now` 也让调用方不需要在开头额外睡一次。
4. 基准取录制里的**最小** `ts_ns` 而不是文件第一条：线格式明确允许时间戳
   非单调（`recorder.h` 的文件头注释），取最小值保证 `record_ts_ns` 永远非负；
   文件顺序仍是发布顺序，倒退的时间戳只会"立即到期"，不会被重排。

`rebase_timestamps=false` 时 `target_ns = base_ts + record_ts_ns / speed`，即
保留录制时钟域。它只适合调用方的 `now_ns` 与录制同源（仿真时钟、共享 trace
时钟、或正在用录制里的绝对时间做对照实验）。拿系统单调钟去调它，第一次
`Next` 就可能永远不到期——文档与头文件都写明了这一点。

### 3.2 `preserve_timing=false` 能测什么

它是"把录制当成一串**有效输入字节**尽快喂给系统"，不模拟时间。用途：

- **吞吐上限**：消费者/通道/序列化路径到底能吃多快，去掉节拍后测的是纯处理能力；
- **压力与积压**：短时间灌入大量帧，看 `kQueue` 背压、覆盖、内存增长、超时行为；
- **预热/播种**：先把通道填到有数据，再开始实时阶段；
- **下游逻辑回归**：用真实录制当输入语料，跑新算法/新版本，比较输出而不是时序。

实测同一份 390 ms 的录制：定时回放 **0.390 s**，`preserve_timing=false`
**0.000029 s**（约 29 µs，快约 1.3 万倍）。这也反过来证明：定时回放的耗时
几乎全部来自等待，而不是解码/CRC。

### 3.3 序号与 E2E：原样保留，不做重编号

**决策：`seq` 逐字节保留，不重排、不重新 `Seal`。整份录制从开头回放时
`e2e::Checker` 应当 `kLost == 0`；从中间跳转时，每个"跳变"产生 1 个 `kLost`，
这是正确信号，不是缺陷。**

理由：

1. 录制文件是**证据**。真实的丢帧、重复、乱序都写在 seq 里；回放时重编号会
   把这些证据抹掉，`Checker` 也就失去了检出能力。
2. `seq` 在 E2E 头的 CRC 覆盖范围内。要改 seq 就必须重新 Seal，而 Player 不知道
   `data_id`、也不知道载荷结构（录制只存字节），不能安全地做这件事。
3. 从开头完整回放时 seq 天然连续，`Checker(data_id, 0)` 看到的是 `kOk` 序列；
   这正是"回放没有引入丢失"的证明。

一个容易被误解的点：**`kLost` 计数的是"发现不连续的次数"，不是丢了多少帧**。
从 1.0 s 跳转回放时，scan 的第一帧是 seq=100，`Checker(scan_id, 0)` 对它的
判定是 1 个 `kLost`，随后 101..299 全部 `kOk`——实测 `lost=1, ok=199`，而不是
"100 个 kLost"。如果调用方把 `Checker` 的 `initial_seq` 设成第一条
`Item.seq`（这是 `Item.seq` 存在的原因），同一段回放是 `lost=0, ok=200`。

因此使用建议是：

- 从头回放：`Checker(data_id, 0)`，`kLost` 必须为 0；不为 0 说明录制本身有缺口
  （录制时丢帧/写失败），应该去查录制侧；
- 从中间回放：要么用第一条 `Item.seq` 初始化 `Checker`，要么接受每个跳转
  1 个 `kLost`，并把它当"这里跳转过"的标记；
- 反向/重复回放才会出现 `kReordered` / `kDuplicate`，它们同样是预期语义。

### 3.4 多通道时序：单个文件游标

**决策：只有一个文件游标，按文件顺序逐条交出；不做按通道重排，也不为每个
通道维护独立游标。**

录制是单写者按发布顺序追加的，文件顺序天然就是跨通道的相对顺序。两个通道的
帧交错写入时，回放按同一顺序交错交出，时间戳只决定"什么时候到期"。如果按
通道各开一个游标再合并，必须先知道每个通道的下一帧（需要索引/预读），还会在
时间戳相等时引入不稳定顺序，反而破坏真实交错。

代价是：定时回放模式不支持按通道过滤（顺序读取模式的 `SetChannelFilter`
仍在）。如果以后要支持，正确做法是"跳过不匹配的帧但保留它们在时间轴上的
位置"，而不是重排；这次没有实现，因为问题复现首先需要完整输入。

### 3.5 倍速与"跟不上"

`target_ns = anchor + (ts_ns - base_ts_ns) / speed`。`speed=1.0` 走整数原样
返回，避免浮点误差；其他倍速用 `long double` 计算后截断，极端 `speed < 1`
时饱和到 `uint64_t` 最大值而不是 UB。实测 390 ms 的录制：`speed=1` 用
0.390 s，`speed=2` 用 0.195 s（比值 0.500）。

**机器跟不上时不丢帧**：多帧同时到期就按文件顺序连续交出，每帧的
`target_ns` 仍是它"本该"发布的时刻，调用方可以用 `now_ns - target_ns`
统计迟到量。回放整体会滞后，但输入序列是完整的。

这是刻意的取舍：丢帧会改变被测系统看到的输入，回放就不再是复现；要测吞吐
上限应该用 `preserve_timing=false`，让"丢不丢"由被测系统自己的 QoS 决定，
而不是由回放器偷偷决定。也**不做追赶压缩**（不会因为落后就把后面的间隔
缩短），时间轴只被缩放、不被局部扭曲。

- **暂停**：不调 `Next`（或让 `now_ns` 停住）即可。Player 没有内部时钟，
  恢复后所有已到期的帧会立即交出，不丢帧。
- **跳转**：`SeekToRecordTime(rel, now)` 定位到文件顺序上第一条
  `ts >= base + rel` 的记录，并把它锚定在 `now` 到期。定位是 O(文件大小)
  顺序扫描（文件里没有索引），`played_frames()` 不回退、`total_frames()`
  仍是整份录制的帧数。

## 4. 实现要点

- 全部在 `include/keel/recorder.h` 内（header-only），复用原有的
  `recorder_detail` 端序/CRC/IO 辅助函数；`Recorder` 与文件格式一行未改。
- `Open(replay)` 先走原有文件头校验，再顺序扫描：逐条解帧、验 CRC、统计
  帧数与 `min/max ts`。扫描时 `materialize_payload=false`，只填 channel/seq/ts，
  不为每条记录拷贝载荷；扫描完 `Rewind()` 回到数据区，回放时再按需读取。
- 内存是 **O(最大帧)**，不是 O(文件)：一个读缓冲 + 一条待交付记录。文件里
  不建索引（与写侧"纯追加"一致），因此 `total_frames` 靠一次扫描、跳转靠
  一次扫描，这是明确的已知限制（GB 级录制需要旁路索引，见 §8）。
- `Player` 增加了移动构造/赋值（`std::optional<Player>` 按值返回所需）；
  移动后源对象不再持有文件。定时回放仍是单读者、无锁。
- 读路径的 CRC/长度自洽检查原样复用，任何损坏记录都不会作为 `Item` 交出。

## 5. 测试与实测

`tests/replay_test.cc`，7 个用例，本机（x86-64 / GCC 13.3 / Release）全绿：

| 用例 | 覆盖 | 实测 |
|---|---|---|
| `Replay200PreservesFrames` | 2 通道 200 帧（10 ms / 20 ms）：帧数、文件顺序、载荷逐字节、未到期返回 false 的契约 | 200/200，`first_target == first_now` |
| `TimedReplayMatchesDuration` | `preserve_timing=true` 总耗时 ≈ 录制时长 ±10% | 0.390 s vs 0.390 s，ratio **1.000** |
| `FastReplayIsFaster` | `preserve_timing=false` 明显更快 | **29 µs**（录制 390 ms） |
| `DoubleSpeedHalvesDuration` | `speed=2.0` 耗时约一半 | 0.195 s vs 0.390 s，ratio **0.500** |
| `TimestampRebase` | 首帧 `target == now`；`record_ts` 正确；`rebase=false` 留在录制时钟域 | 通过 |
| `CorruptFileRejected` | 翻载荷字节 / 截断到长度字段中间 / 非法 speed / 不存在路径 / 空录制 | 错误带 `偏移 1695`、`CRC`、`截断` |
| `E2eReplayRobotAppLike` | 端到端（见 §6） | 见 §6 |

测试的临时文件写在可执行文件目录（构建目录），开始/结束各清一次；不依赖
仓库根目录，也不依赖固定路径。

## 6. 端到端：robot_app 录制 → 回放 → `e2e::Checker`

`examples/robot_app.cc` 本身**没有录制钩子**——它是一条 100 Hz/50 Hz/100 Hz 的
实时链路，往里塞一个带锁的 Recorder 会改变它要演示的东西。因此端到端用例
按 robot_app 的三条链路逐字节复刻生产者：同样的通道名
（`keel.example.robot.scan` / `objects` / `cmd`）、同样的 `data_id`
（`0x0101/0x0102/0x0103`）、同样的 24/24/32 B 结构体、同样的 100/50/100 Hz，
每帧都先 `e2e::Seal` 再 `Recorder::Append`，录 3 s 共 750 帧（scan 300、
objects 150、cmd 300），然后回放：

| 回放方式 | 通道 | ok | lost | duplicate | bad_crc |
|---|---|---:|---:|---:|---:|
| 完整（从 0 开始，`initial_seq=0`） | scan | 300 | **0** | 0 | 0 |
| 完整 | objects | 150 | **0** | 0 | 0 |
| 完整 | cmd | 300 | **0** | 0 | 0 |
| 从 1.0 s 跳转，`Checker` 对齐 `Item.seq` | scan | 200 | **0** | 0 | 0 |
| 从 1.0 s 跳转，`Checker(initial_seq=0)`（未对齐） | scan | 199 | **1** | 0 | 0 |

结论：

- **整份回放的 `kLost = 0` 是应有的结果**。如果这里出现 `kLost`，问题在录制
  侧（录制时真的丢了帧/写失败），不在回放器。
- **跳转回放的 1 个 `kLost` 是预期行为**，不是"大量 kLost"。它表示"回放从
  中间开始了"，`Checker` 只能报"发现一次不连续"，报不出跳过了多少帧；要知道
  跳过了多少，应该看第一条 `Item.seq` 或 `keel-cli analyze` 的序号统计。
- 对齐 `initial_seq` 后 `kLost=0`，说明回放本身没有引入重复/乱序/损坏。

诚实边界：这不是"启动 `examples/robot_app` 二进制"录下来的文件，而是**与它
同构的负载**。理由见上；如果哪天 robot_app 的布局/`data_id` 变了，这个用例
的结构体 `static_assert` 和通道常量需要同步（测试文件里已注明）。

## 7. 对"问题复现"的真实价值（诚实评估）

**能提供的价值：**

1. **消费者侧逻辑/状态机的可重复输入**：把现场录制灌回同一套通道，消费者的
   参数、阈值、故障处理逻辑都可以在真实数据上重跑；载荷逐字节一致，不是仿真
   造出来的近似数据。
2. **跨通道交错是真实的**：文件顺序保留了发布时的相对顺序，这对"两个通道的
   帧先后关系"敏感的问题（合并、超时、背压）比单通道回放更有价值。
3. **快速迭代**：`preserve_timing=false` 把 390 ms 压到 29 µs，回归测试可以
   在几毫秒内跑完一段真实输入；倍速/跳转让"只关心故障前后几秒"的调试不必
   等完整段。
4. **E2E 语义可对账**：完整回放 `kLost=0` 是回放器不引入丢失的硬证据；
   跳转的 1 个 `kLost` 也把"回放点"和"真实丢帧"区分开了。

**不能提供、也不该指望的：**

1. **不是确定性执行**。没有 `SimClock` 注入，消费者仍按各自线程/节拍跑，
   同一份录制回放两次，下游输出不保证逐比特一致（`docs/10-verification.md`
   的"回放 diff"门禁仍做不到）。它能复现**输入**，不能复现**调度**。
2. **不是"现场本身"**。录制只包含被接线的通道字节；参数、拓扑、代码版本、
   当时的 QoS/队列状态都不在文件里。参数错误、布局错误、依赖库版本差异导致
   的问题，回放帮不上忙。
3. **录制侧还没有落地**。`robot_app`/`pipeline` 都没有接 Recorder，`keel-cli`
   也没有 `rec` 子命令。能力已经具备，但"现场把录制拿回来"这条链路目前
   需要使用者自己接线——这是当前价值最大的缺口，而不是回放器本身。
4. **消费端跟不上时，回放无法还原当时的背压**。`kQueue` 深度的差异会让同一份
   输入在消费者侧表现不同；回放器只能保证"按原时序交给通道"。
5. **大文件代价**。Open 全量扫描、跳转 O(文件大小)、无索引；GB 级录制上
   打开和跳转都会明显变慢。作为调试工具可以接受，作为常规回归基础设施需要
   索引/分片。

一句话：**对"消费者逻辑 + E2E + 算法回归"是高价值；对"现场故障的端到端
复现"目前是中等价值，瓶颈在录制没有接进部署、且没有确定性时钟。** 这不是
回放器自身的缺陷，但在把它宣传成"问题复现利器"之前，应该先把 `Record` 的
接线和 sidecar 元数据（参数版本/图/构建号）补上。

## 8. 已知限制与后续

- 无索引：`Open` 扫描整份文件，`SeekToRecordTime` 为 O(文件大小)；
  GB 级录制需要旁路索引或按时间段分片。
- 定时回放模式没有通道过滤；需要过滤时先完整回放，或在调用方按 `Item.channel`
  丢弃（会改变时间轴上的负载）。
- 没有循环回放、反向回放、暂停 API（暂停 = 不调 `Next`）。
- 不检测"机器跟不上"并告警；迟到量需要调用方用 `now_ns - target_ns` 自己统计。
- 不回放 QoS/队列状态，也不重建当时的订阅关系；订阅者要由调用方提前建好。
- 后续优先级：① `Recorder` 接进部署（或 `keel-cli rec`）；② 录制 sidecar
  元数据；③ 旁路索引；④ `SimClock` / 确定性调度（这是另一条更大的工作，
  见 `docs/25-api-drift.md` U-06 / U-19）。
