# robot_app —— 感知 → 规划 → 控制（组合应用示例）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

`pipeline.cc` / `pipeline_ipc.cc` 证明的是"通道本身能用"。这个示例要证明的是另一件事：
**这些模块拼在一起，能不能跑成一个应用**——三条不同频率的线程、三种角色的组件、
参数热更新、E2E 完整性、看门狗、指标、加载期校验，全部在同一个 3 秒的进程里协同工作。

```
sensor 100 Hz --[scan    kQueue 64]--> perception 50 Hz
perception    --[objects kQueue 16]--> control 100 Hz
control       --[cmd     kLatest  8]--> (执行器不在本示例范围内)
```

- 组件之间**只**通过共享内存通道传数据：`Publisher::Create` / `Subscriber::Open`，
  没有全局变量、没有直接的函数调用；
- 三条线程由 `Scheduler` 按各自的频率驱动，组件实现的是同一个 `Component::Step()`；
- 每一帧都过 E2E：发送侧 `e2e::Seal`（CRC-32C + 序号 + data_id），接收侧 `e2e::Checker`；
- 参数、健康、指标是三条线程共享的**控制面**，全部无锁读；
- 启动前先用 `deployment.h` 校验整张图，有 error 级诊断就一个共享内存段都不建。

## 怎么跑

它是**注册进 ctest 的示例端到端测试**，不需要单独的命令行：

```bash
bash scripts/build_linux.sh                          # 全量：configure + build + 50 个 ctest
ctest --test-dir build/linux -R robot_app -V         # 只跑这一个，-V 看完整输出
./build/linux/robot_app                              # 直接跑（同上，退出码语义见下）
```

- 构建选项由 `CMakeLists.txt` 统一给出：`-Wall -Wextra -O2 -Werror`，链接 `keel_pal`（POSIX 平台层）。
- 源码与报告里都有中文，按 UTF-8 保存；gcc 默认按 UTF-8 读取，不需要额外代码页开关。
- 示例输出**只写 ASCII 结构 + 中文说明**，不依赖终端代码页（Linux 终端默认 UTF-8）。
- 目标名与 ctest 名都是 `robot_app`，因此 CI 的 `ctest -L fast` 也会跑到它。

退出码：

| 码 | 含义 |
| --- | --- |
| `0` | 一切正常：E2E 丢失/重复为 0，看门狗最终 `kOk`，自检和步数判定都通过 |
| `1` | 运行判定失败（报告 `[7]` 逐条写明是哪一项） |
| `2` | 创建/打开通道失败——多半是上一轮进程还没退干净，等它退出再跑 |
| `4` | 加载期校验有 error 级诊断，拒绝启动 |
| `5` | 调度器启动失败 |

连续跑 3 次，退出码 `0, 0, 0`。共享内存段随 `Publisher` / `Subscriber` 析构回收
（Linux 上是析构时显式 `shm_unlink`，见 [22 §3 P0-1](../docs/22-posix-portability.md)），
所以紧接着再跑不会撞段名。

## 看到什么（一次完整运行的输出）

```
keel robot_app：sensor 100 Hz -> perception 50 Hz -> control 100 Hz，跑 3 s
  scan    : keel.example.robot.scan      36 B/帧  depth=64 kQueue
  objects : keel.example.robot.objects   36 B/帧  depth=16 kQueue
  cmd     : keel.example.robot.cmd       44 B/帧  depth=8  kLatest

[加载期校验] 3 条通道 / 3 个组件
WARNING W_CHANNEL_UNCONSUMED: 通道 "keel.example.robot.cmd" 由组件 control 发布，但没有任何组件订阅
[    0 ms] 加载期校验通过（警告只是提示，不阻止启动）
[    0 ms] E2E 自检：通过（kOk / kDuplicate / kLost / kBadCrc 四个判定都按预期给出）
[    0 ms] 通道就绪：scan 订阅者=1（发布者建段、订阅者挂载，双方只认名字和布局）
[    0 ms] 调度器已启动：3 条线程各按自己的频率跑（不绑核，交给 OS 调度）
[ 1503 ms] main  : 提交参数事务 control.gain 1.00 -> 1.50，版本 1
[ 1511 ms] control: 参数已生效，版本号 1：增益 1.00 -> 1.50（本拍起使用新值）
[ 1900 ms] main  : 提交参数事务 sensor.publish_divisor 1 -> 2，版本 2（100 Hz -> 50 Hz）
[ 1900 ms] sensor : 参数已生效，版本号 2：publish_divisor 1 -> 2（发布频率 100 -> 50 Hz）
[ 2509 ms] main  : 注入故障：感知下一拍卡死 300 ms（看门狗 timeout=80 ms，连续 3 次超期升级 kFatal）
[ 2520 ms] perception: [故障注入] 本拍卡死 300 ms：不心跳、不产出（scan 队列开始积压）
[ 2581 ms] watchdog: perception kOk -> kDegraded（累计超期窗口 1，累计心跳 126）
[ 2601 ms] watchdog: perception kDegraded -> kFatal（累计超期窗口 3，累计心跳 126）
[ 2828 ms] perception: [故障恢复] 卡死结束（实测 307.2 ms），心跳已恢复，开始排空积压
[ 2828 ms] perception: 一拍内排空 16 帧积压（逐帧过 E2E，下游只收最新结果）
[ 2831 ms] watchdog: perception kFatal -> kOk（累计超期窗口 25，累计心跳 128）
[ 3000 ms] main  : 运行结束，停止调度器

================ 运行报告（3.000 s） ================

[1] 组件步数（keel::Scheduler::PrintStats）
component             steps   overruns      mean_us       max_us   core
sensor                  300          0         3.17        46.20     -1
perception              136          1      2263.99    307184.70     -1
control                 300          0         2.88        62.20     -1

[2] 每组件细节
  sensor    : 采集/发布=245  订阅者=1  发布失败=0  队列满被拒=0
  perception: 校验通过(scan)=244  objects 发布=134  读错误=0  发布失败=0
  control   : cmd 发布=300  无新目标拍数=166  读错误=0  发布失败=0
  最后一条 cmd：gain=1.50  command=0.38  param_version=2

[3] E2E 校验（ok=通过 / lost=丢失 / duplicate=重复）
  scan     ok=244 lost=0 duplicate=0 | bad_crc=0 bad_data_id=0 reordered=0 truncated=0 size_mismatch=0
  objects  ok=134 lost=0 duplicate=0 | bad_crc=0 bad_data_id=0 reordered=0 truncated=0 size_mismatch=0
  cmd      发送侧没有订阅者，没有 Checker；已 Seal 并发布 300 条
  序号对账：scan 发布=245 已校验=244（在途 1 帧）；objects 发布=134 已校验=134（在途 0 帧）

[4] 指标（keel::Registry）
  sensor.publish_ns      count=245   p50≈    0.5 us  p99≈    2.3 us  max=3.7 us
  control.jitter_ns      count=299   p50≈    0.5 us  p99≈   23.6 us  max=77.8 us
  counters: perception.detections=347  sensor.publish_rejects=0
  Registry::ToJson(): {"counters":{"perception.detections":347,"sensor.publish_rejects":0},"histograms":{"control.jitter_ns":{"count":299,"min":0,"max":77824,"sum":538776,"mean":1801.926,"p50":512,"p90":2944,"p99":23552,"p999":77824},"sensor.publish_ns":{"count":245,"min":104,"max":3712,"sum":145400,"mean":593.469,"p50":512,"p90":928,"p99":2304,"p999":3712}}}

[5] 看门狗（perception，timeout=80 ms，fatal_after=3）
  最终状态=kOk  心跳=136  超期窗口=25  最大心跳间隔=327.2 ms  实测卡死=307.2 ms
  状态历史：
     2.581 s  kOk        -> kDegraded （累计超期窗口 1）
     2.601 s  kDegraded  -> kFatal    （累计超期窗口 3）
     2.831 s  kFatal     -> kOk       （累计超期窗口 25）

[6] 参数版本历史
  v1 @  1.503 s  control.gain             1.00 -> 1.50
  v2 @  1.900 s  sensor.publish_divisor   1.00 -> 2.00
  最终版本号=2（0 = 从未提交）

[7] 判定
  E2E 丢失/重复：scan lost=0 duplicate=0；objects lost=0 duplicate=0（要求 0/0）
  看门狗：最终 kOk（要求 kOk，即故障后已恢复）
  逐项：步数=OK  E2E=OK  E2E 自检=OK  参数提交=OK
  共享内存：3 条通道的段由 Publisher/Subscriber 持有，main 返回时析构回收

RESULT: OK（E2E 无丢失/重复，看门狗已恢复）
```

### 数值会变，但不变的是那几条

每次运行的计数会有 ±1 的差异，原因都是"3.0 s 这一刀切在哪儿"：

- **步数**：100 Hz 的传感器/控制名义 300 拍（实测 300±1）；50 Hz 的感知名义 150 拍，
  减去卡死的 300 ms（约 15 拍）后约 135，实测 136。
- **`scan 发布` 与 `已校验` 可能差 1**：停机瞬间环里还有一帧没被感知读走。它没有丢
  （`lost=0`），只是没人消费了；报告把它记成"在途"，不记成丢失。
- **`sensor.publish_ns` / `control.jitter_ns` 的尾部**：这是一台还在跑编译器、终端和
  其他进程的桌面机。同一份二进制连续跑，p99 通常在 10~40 µs；机器忙的时候会看到
  毫秒级尖峰（实测出现过 max=7.9 ms / 12.1 ms）。直方图如实记录，不做修剪，也不假装
  这是实时系统该有的数字——隔离核、提高定时器精度是部署阶段的事。
- 标记为 `≈` 的分位数是直方图桶的**上界**，最多高估 6.25%（`metrics.h` 的约定）。

## 3 秒里发生了什么

| 时刻 | 谁 | 做了什么 |
| --- | --- | --- |
| 0 s | main | 声明 3 个参数；注册 2 个 Counter / 2 个 Histogram；建看门狗；加载期校验；E2E 自检；建 3 条通道；起 3 条线程 |
| 0~1.5 s | 三条线程 | 传感器 100 Hz 发布，感知 50 Hz 校验并发布，控制 100 Hz 读目标、发指令 |
| 1.5 s | main | 提交事务 `control.gain 1.0 -> 1.5`，版本 1 |
| ~1.511 s | control | 下一拍读到新增益，打印"参数已生效，版本号 1" |
| 1.9 s | main | 提交事务 `sensor.publish_divisor 1 -> 2`，版本 2（发布频率 100 → 50 Hz） |
| ~1.900 s | sensor | 下一拍按新分频发布，打印"参数已生效，版本号 2" |
| 2.5 s | main | 置故障注入标志；感知下一拍在 `Step()` 里卡死 300 ms（不 Beat、不产出） |
| ~2.581 s | control | `Watchdog::Check()` 发现 80 ms 没心跳 → `kDegraded` |
| ~2.601 s | control | 连续第 3 个超期窗口 → `kFatal` |
| ~2.82 s | perception | 卡死结束，先恢复心跳再打印；随后一拍排空 16 帧积压（逐帧过 E2E） |
| ~2.83 s | control | 下一次 Check 看到心跳新鲜 → `kOk`，恢复 |
| 3.0 s | main | `Scheduler::Stop()` join 三条线程，打印报告，退出 0 |

注意 `kDegraded` 出现在 2.581 s 而不是 2.8 s：超时是从**最后一次心跳**（约 2.48 s，
离注入还有约 20 ms）起算的，所以注入后约 60 ms 就出现了第一次判定。

## 每个模块是怎么被用起来的

| 模块 | 用在哪 | 用的能力 |
| --- | --- | --- |
| `channel.h` | 三条通道 | `Publisher::Create` / `Subscriber::Open`，`Read` 扫描输入，`PublishEx` 区分环满与超限，`subscribers()` 做握手 |
| `executor.h` | 全部组件 | `Component` 基类 + `keel::Clock`；单线程 `Executor` 没直接用，但 `Scheduler` 复用的就是这套接口 |
| `scheduler.h` | main | 3 条线程、100/50/100 Hz、各自固定节拍、`Start`/`Stop`/`stats`/`PrintStats` |
| `e2e.h` | 传感器、感知、控制 | 发送侧 `Seal`（CRC-32C + 序号 + data_id），接收侧 `Checker::Verify` 的 7 种判定；另有一个启动自检 |
| `param.h` | 三个组件 + main | 事务提交（`Begin/Set/Commit`）、无锁 `Get`、跨字段一致快照 `Read()`、版本号 |
| `health.h` | 感知（Beat）、控制（Check） | 超时 → `kDegraded` → 连续超期 → `kFatal` → 心跳恢复 `kOk`，回调只在状态变化时触发 |
| `metrics.h` | 传感器、感知、控制 | `Counter`（检出数、队列满被拒）、`Histogram`（发布耗时、控制抖动）、`Registry` 导出 JSON |
| `deployment.h` | main（启动前） | 整图校验：通道/组件引用、发布者、投递语义、利用率、调度环；error 拒绝启动 |

### 通道：为什么 `kQueue` 和 `kLatest` 混用

- `scan`、`objects` 用 `kQueue`：E2E 要按序号逐帧验证，就不能允许写者静默覆盖慢读者的帧。
  环满时 `PublishEx` 返回 `kFull`，生产者知道"这帧没发出去"，E2E 序号不推进，下一拍重发
  ——"丢失"变成了可观测的背压，而不是悄悄少一帧。
- `cmd` 用 `kLatest`：指令只关心最新一条，旧指令被覆盖是正确语义。

深度按"要吸收多长的下游停顿"选：

| 通道 | 深度 | 缓冲 | 依据 |
| --- | --- | --- | --- |
| `scan` | 64 | 640 ms @100 Hz | 覆盖感知 300 ms 卡死并留一倍余量，所以整场 `publish_rejects=0` |
| `objects` | 16 | 320 ms @50 Hz | 控制 100 Hz 每拍都排空，够用 |
| `cmd` | 8 | — | 没有订阅者，深度只是形式 |

租约是 1 s 而不是默认 200 ms：感知会故意卡 300 ms，租约必须长于故障窗口，
否则写者会把这个"还在恢复中"的读者当死读者驱逐掉。

### E2E：序号只随"成功发布"前进

这是本示例最容易写错的一处，也是它真实使用 E2E 的证据：

```cpp
const size_t sealed = keel::e2e::Seal(buffer, sizeof(buffer), &scan, sizeof(scan),
                                      kScanDataId, static_cast<uint32_t>(next_frame_));
const keel::dp::PublishStatus status = publisher_.PublishEx(buffer, sealed);
if (status != keel::dp::PublishStatus::kOk) {
    ...  // 环满：不推进 next_frame_，下一拍原样重发
    return true;
}
++next_frame_;
```

如果先推进序号再发布，一次 `kFull` 就会在接收侧表现为 `kLost`（序号跳了），
把背压误报成丢帧。反过来，序号不推进就必须重发同一个 `frame_id`，否则接收侧会看到重复。

启动时的 `E2eSelfTest()` 用四个已知输入把判定钉死：正常帧 → `kOk`、重放 → `kDuplicate`、
跳号 → `kLost`、翻一位 → `kBadCrc`。没有这一步，"管线里 lost=0" 只说明 Checker 没工作过。

### 参数：热更新为什么"下一拍"就生效

控制每拍做一次**作用域内**的快照读：

```cpp
double gain = 0.0;
uint64_t version = 0;
{
    const keel::ParamSet::Snapshot snapshot = params_.Read();
    gain = snapshot.Get("control.gain", 1.0);
    version = snapshot.version();       // 和 gain 同属一个已提交版本
}
```

`Read()` 只钉住 slab 到作用域结束，读者不等待写者；`Commit()` 由主线程做，写者等的是
"钉住旧 slab 的读者离开"这条极窄的窗口。组件比较的是"本拍读到的值"与"上拍用的值"，
所以打印的版本号就是它真正开始使用新增益的那一版，而不是主线程提交的版本号。

第二次提交只改 `publish_divisor`，`gain` 自动保持 1.5（事务以当前已发布版本为底板覆盖），
报告里最后一条 cmd 的 `param_version=2`、`gain=1.50` 正是这个语义的证据。

### 看门狗：谁 Beat、谁 Check

任务描述里写的是"控制给感知打心跳"。示例**没有**这么做：心跳由感知组件在自己的
`Step()` 里打，控制组件只负责每拍 `Check()`。

```cpp
// 感知（被监控方，50 Hz 线程）
watchdog_.Beat(kPerceptionHealth);   // 卡死期间这一行执行不到

// 控制（监控方，100 Hz 线程）
watchdog_.Check();                   // 每 10 ms 推进一次状态机
```

原因是看门狗的语义：`Beat()` 记录的是"这条线程刚刚活着"。由控制代打心跳，无论感知
死没死控制都会每拍打一次，看门狗就永远 `kOk`——它监控的是控制自己。
`Watchdog` 的接口没有强制这个归属（见下面的吐槽），只能靠用法约定。

回调只做"入队"，打印放在主线程（`PumpUntil` 里 `Flush`）：`health.h` 明确要求回调
"短小且不得阻塞"，而 `printf` 在终端/管道上可能阻塞几毫秒——它跑在控制线程里，就是
控制周期抖动。事件时间戳仍是回调时刻，所以日志行和报告里的状态历史对得上。

### 指标：热路径只有一次原子加

- `sensor.publish_ns`：`Seal + Publish` 的耗时，p50 约 0.5 µs（这一档桶宽 32 ns；
  两次时钟读取、CRC-32C 和一次 36 B 拷贝都在里面）。
- `control.jitter_ns`：`|实际周期 - 10 ms|`，p50 约 0.5 µs，p99 几十 µs。
- `perception.detections`：每一帧的检出目标数，`Counter::Add(n)` 一次原子加。
- `sensor.publish_rejects`：`kQueue` 环满被拒的次数；整场为 0，说明 64 槽足够吸收
  300 ms 卡死。

`Registry::ToJson()` 直接把两个直方图和两个计数器导成一行 JSON，报告里原样打印。

### 加载期校验：先拒绝，再建段

`MakeDeploymentGraph()` 把三条通道、三个组件声明成 `GraphSpec`，`Validate()` 检查引用、
发布者、投递语义、CPU 利用率、调度环。`cmd` 没有消费者，所以得到一条
`W_CHANNEL_UNCONSUMED` 告警——这正是本示例想展示的处理方式：**error 拒绝启动，
warning 只提示**。执行器不在示例范围内，这条告警是预期的。

## 让它失败一次（证明判定不是摆设）

把传感器里唯一一处 `++next_frame_;` 临时改成 `next_frame_ += 2;`（跳过一帧的 E2E 序号，
模拟真丢帧），重新编译运行：

```
[3] E2E 校验（ok=通过 / lost=丢失 / duplicate=重复）
  scan     ok=1 lost=245 duplicate=0 | bad_crc=0 bad_data_id=0 reordered=0 truncated=0 size_mismatch=0
  objects  ok=135 lost=0 duplicate=0 | ...
  E2E 丢失/重复：scan lost=245 duplicate=0；objects lost=0 duplicate=0（要求 0/0）
  逐项：步数=OK  E2E=FAIL  E2E 自检=OK  参数提交=OK
RESULT: FAILED（见上面逐项）
```

退出码 `1`。第一帧 `kOk`，之后每一帧都比期望大 2，于是每帧都是 `kLost`。
管道本身一帧没丢（通道照常送达），E2E 抓的是"发送侧少发了序号"——这正是 E2E 该干的事。
改回 `++next_frame_` 即恢复正常。

## 组合时发现的接口不顺手的地方

按"真写应用时卡了多久"排序。这些不是 bug，是这套 API 在**组合**场景下的摩擦点。

### 1. 通道布局参数要两端各写一遍，失败只给一个 `nullopt`

`Publisher::Create` 和 `Subscriber::Open` 都吃 `ChannelOptions`，而
`payload_bytes / depth / max_subscribers` 必须两端完全一致。库没有提供"通道描述"类型，
示例只好自己造一个 `ChannelDef`，两端从它派生：

```cpp
struct ChannelDef { const char* name; size_t payload_bytes; size_t depth; ... };
constexpr ChannelDef kScanChannel{"keel.example.robot.scan", kScanFrameBytes, 64, 4, ...};
```

更难受的是失败信息：`Create/Open` 返回 `std::optional`，`nullopt` 可能是"参数非法"、
"段已存在（上一轮没退干净）"、"段不存在（生产者还没起）"、"布局对不上"、"读者槽位满了"
中的任意一种。示例只能打印"打不开或建不了"，排障全靠猜。建议给一个带 code 的
`Status`（通道层已经有 `PublishStatus` / `ReadStatus` 的风格），至少把"布局不匹配"和
"段不存在"分开。

### 2. `Publisher` 只有 `Create`，没有 `Open/Attach`

段的创建者只能是发布者，而发布者不能挂到已经存在的段上。于是"谁先启动"被固定死：
发布者必须先跑，订阅者只能重试等待或直接失败。示例里 sensor → perception → control
的创建顺序不是设计选择，是 API 逼出来的；"supervisor 先建好所有段、组件只挂上去"
这种部署方式也做不到。`pipeline_ipc.md` 里已经记过这个缺口，这里再次被它限制。

### 3. 通道 API 不返回实际载荷长度，E2E 却要求精确长度

`Subscriber::Read` 按 `slot_size` 整槽拷贝，`Borrow` 返回的 `*out_len` 也是 `slot_size`，
都不是**这一帧**的真实长度。而 `Checker::Verify` 要求 `frame_len == 12 + length`，
多一个字节都判 `kTruncated`。于是应用必须保证：

- 每条通道只放一种定长消息；
- 槽位大小严格等于 `kHeaderSize + sizeof(T)`；
- 接收侧传的容量恰好等于这个值。

三处手工对齐，编译器一处都不检查。示例用 `static_assert(sizeof(T) == N)` +
`kScanFrameBytes` 兜住，但变长载荷的通道就没法这样过 E2E。`Read(..., size_t* out_len)`
（或 E2E 提供一个"按头部 length 验帧"的重载）能直接消掉这一整类问题。

### 4. E2E 序号必须由应用维护，而且必须和发布成败绑定

`e2e::Seal` 要调用方传 `seq`，通道却自己另有一个 ring 序号。两个序号、两条推进路径，
必须手写"发布失败就不推进 E2E 序号"，否则背压会变成 `kLost`。建议让 E2E 发送侧拥有
序号（例如 `e2e::Sender` 或 `Publisher::PublishSealed(payload, data_id)`），把
"发布成功才推进"做成库的不变量，而不是每个应用自己记得。

### 5. 看门狗回调跑在 `Check()` 线程，而示例又必须"看见"事件

`health.h` 要求回调短小、不阻塞；但最自然的写法就是在回调里 `printf`，而 `printf`
在终端/管道上可能阻塞几毫秒。它跑在控制线程里，直接就变成控制周期抖动。示例最后
是"回调只入队 + 主线程 `Flush`"，但这套写法不在 API 的引导里——很容易写成在回调里打日志。

另外 `HealthRecord::max_gap_ns` 只在**下一次 Beat** 时更新：`kDegraded` / `kFatal`
触发的那一刻，记录里的 `max_gap` 还是故障前的旧值，日志里说不出"到底断了多久"。
示例只能把注入的卡死时长单独记一份（`实测卡死=307.2 ms`）。如果 `Watchdog` 能提供
`since_last_beat(index)`（或 `HealthRecord::current_gap_ns`），降级日志会有用得多。

### 6. `Beat()` 的线程归属没有任何机制保证

看门狗只在"被监控方自己 Beat"时才有意义。但 API 允许任何线程 `Beat` 任何对象——
任务描述里"控制给感知打心跳"的写法，会让看门狗永远看不到感知卡死（它监控的是控制
自己还活着）。示例按正确语义分工，并在代码里写了注释；但更稳的设计是给被监控组件
一个只能由它持有的 `Heartbeat` 句柄（move-only），让"代打心跳"在类型上就写不出来。

### 7. `ParamSet` 是进程内的，而通道是跨进程的

这是组合时最明显的一块拼图缺失：通道可以把 `objects` 送到另一个进程，参数却不能。
真把感知拆成独立进程后，`control.gain` 的热更新就传不过去——`ParamSet` 只有进程内
slab，没有共享内存版本。要么参数也走一条通道（自己序列化 + 一致性），要么等一个
跨进程参数面。

进程内还有两个使用上的坑：`Snapshot` 必须手工用作用域限制生命周期（长期持有会让
写者在 `Commit` 里等它）；同一线程"持有 Snapshot 再 Commit"会自锁（文档写了，但很容易
在控制律里顺手写出来）。

### 8. `deployment.h` 和数据面是两套并行类型

`deploy::ChannelSpec` vs `ChannelOptions`、`deploy::Delivery` vs `keel::Delivery`、
`ComponentSpec` vs `ScheduleConfig`——全部手工对应。示例的 `MakeDeploymentGraph()`
就是把同一份事实再写一遍，而且**校验的图和真正建出来的图没有任何机制保证一致**：
把某条通道的 `delivery` 在校验里写成 `kQueue`、运行期用 `kLatest`，加载期不会报错。
理想情况是"一份描述，校验器和装配器都消费它"；退一步，至少让
`ChannelOptions` 能从 `ChannelSpec` 直接构造，少一次手抄。

### 9. `Registry::Counter/Histogram` 在"查询"时也会创建

报告里写错一个指标名，`Registry::Counter("...")` 会安静地建一个新计数器并打印 0，
看起来像"这项没有问题"。示例靠"注册时拿引用、之后一直用引用"绕开了，但 API 本身
没有区分"注册"和"查找"。`Find()` 返回 `nullptr` 会让拼写错误立刻暴露。

### 10. `Scheduler` 没有"线程还活着吗"的查询；绑核是个没有反馈的赌注

用 `Start()/Stop()` 跑时间线（而不是 `Run(duration)`）时，`Step()` 返回 `false`
只会让那条线程退出，没有 `failed()` / `exited()` 之类的查询，示例只能拿
"步数 >= 100"当存活代理。建议把 `Run()` 里用到的 `exited_` 暴露出来。

绑核（`ScheduleConfig::core`）也是尽力而为且没有反馈：第一版把三个组件钉在 0/1/2，
主线程每秒醒近千次，被调度到 2 号核上和控制线程抢同一颗核，抖动 p99 从几十微秒涨到
8 ms（max 39 ms）。去掉绑核后恢复正常。`stats()` 里的 `core_actual` 只能告诉你
"绑上了"，不能告诉你"绑得对不对"——这类信息要么不给，要么给全。

### 顺带说三件用起来很顺的地方

- `Component` 接口在单线程 `Executor` 和多线程 `Scheduler` 之间完全一致，三个组件
  从单线程版迁到多线程版没有改一行 `Step()`。
- `ParamSet` 的读侧真的是无锁：控制 100 Hz 每拍 `Read()` + `Get()`，主线程提交事务时
  没有任何可观测的停顿；版本号与值同源这一点也让"用了新值却报旧版本"的错配不可能发生。
- 看门狗"只在状态变化时回调"的设计很实用：300 ms 的故障里只有 3 次回调，日志干净，
  而 `missed_windows` 又保留了"一共超期了多少个窗口"的取证信息。

## 已知限制

- 只在 **Linux/POSIX** 上构建（`src/pal/*_posix.cc`）。旧版的终端代码页设置调用已随
  平台分支删除，其余代码与平台无关。
- 单进程、3 秒、三条线程。通道本身支持跨进程订阅，示例没演示多进程拆分；参数面更是
  进程内的（见吐槽 7）。
- 载荷定长（24/24/32 B），没有分片、没有变长编码。
- 抖动是在一台**仍有其他进程在跑**的 Linux 测试机上量的（见本节开头的条件），尾部如实
  包含 OS 抢占；没有绑核、没有提升定时器精度、没有实时优先级。要看调度器本身的下限，
  应该在隔离核上量。
- 控制线程里仍有一次 `printf`（"参数已生效"那一行）落在被测区间内，会给
  300 个抖动样本贡献 1 个偏大的值。真实 RT 线程里不该有 `printf`；示例保留它是因为
  "控制组件自己打印参数生效"比从别处代打更有说服力。
- 故障注入是 `sleep_for(300 ms)`，模拟的是"组件卡住不干活"，不是死锁、崩溃或内存破坏；
  看门狗能看到的只有"没心跳"。
- `cmd` 没有消费者，加载期会有一条 `W_CHANNEL_UNCONSUMED` 告警——预期行为。
- `Histogram::Quantile` 返回桶上界（最多高估 6.25%），报告里用 `≈` 标注，不当作实测分位数。
