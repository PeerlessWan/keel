# keel-bench

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

`keel-bench` 是 `keel::dp::Ring` 的单进程微基准骨架：按三个固定负载测量写者
`Publish()` 到读者 `ReadLatest()` 返回 `kOk` 的延迟，输出控制台表格和
`bench/out/report.json`。

## 1. 测量口径

- 单进程、1 个写者线程、N 个读者线程；每个读者独立 `AttachReader()`。
- 环深固定 16，`slot_size = payload_bytes`，覆盖策略 `Overwrite::kAllow`
  （latest 语义）。
- 写者在 `Publish` **之前**取 `steady_clock::now()`，把纳秒时间戳写到载荷前
  8 字节，然后发布。
- 读者循环 `ReadLatest` + `Touch`；在返回 `ReadStatus::kOk` 后立刻取一次
  `steady_clock::now()`，`latency = now - 载荷中的时间戳`。
- 所有成功读取都保留在 `std::vector<uint64_t>`，运行结束后合并、排序，用最近
  秩（nearest-rank）计算 p50/p90/p99/p99.9/max。
- 每轮发布 `rate × duration` 帧，时间窗口为 `[start, start + duration)`。写者
  忙等对齐每个发布时刻：`sleep_for` 的粒度不足以支撑 10 kHz（Linux 上由内核
  HZ 与调度器决定，且不保证），忙等是为了拿到确定的发布时刻；读者同样忙轮询，
  CPU 占用是预期行为。
- 测量前先向环里写 16 帧“预热”，填满所有槽并触碰 1 MB 载荷页，避免首次
  `memcpy` 的缺页开销落进测量窗口；读者在预热之后才 attach，游标对齐到最新
  序号。预热帧不计入样本。

## 2. 负载

| 名称 | 拓扑 | 载荷 | 速率 | 时长 | 发布帧数 |
|---|---|---|---:|---:|---:|
| W1 | 1 写 → 1 读 | 64 B | 1 kHz | 10 s | 10,000 |
| W3 | 1 写 → 4 读 | 4 KB | 10 kHz | 5 s | 50,000 |
| W2 | 1 写 → 1 读 | 1 MB | 10 Hz | 5 s | 50 |

注意：`docs/11-metrics.md` 里的 W3 是 16 订阅者，`docs/14-test-matrix.md` 里
的 W2 通常是 6000 样本；本骨架严格按本任务给出的 **4 订阅者 / 5 s 窗口**
实现，不要和文档里的长跑参数直接对比。

## 3. 构建

在仓库根目录执行（Linux，任何 shell）：

```bash
bash scripts/build_linux.sh --target keel_bench   # 走 CMake，-O2 -Wall -Wextra -Werror
./build/linux/keel_bench                          # 构建产物
```

也可以直接用 g++，与 `CMakeLists.txt` 的选项保持一致：

```bash
mkdir -p build/bench
g++ -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude -pthread \
    -o build/bench/bench bench/bench_main.cc
```

- 必须带 `-O2`：`-O0`/`-O3`/`-march=native` 都会让数字与基线不可比。
- 源码与 JSON 里有中文，gcc 默认按 UTF-8 读取，**不需要**额外的代码页开关。
- 本目录下的 `out/report.json` 是历史产物（Windows / MSVC `/Od` 时期生成），
  **不要**把它当作当前平台的可比数字。

格式化（仓库内无 clang-format 强制检查，CI 不跑）：

```bash
clang-format -i bench/bench_main.cc bench/stats.h
```

## 4. 运行

从仓库根目录运行：

```bash
./build/linux/keel_bench
```

程序会创建 `bench/out/` 并覆盖 `bench/out/report.json`；正常结束退出码为 0。
总耗时约 20.2 s（10 + 5 + 5，再加预热和每轮 50 ms 排空）。

## 5. 输出

### 5.1 stdout 表格

```text
workload    payload  subs    samples      rate_hz     p50_ns     p90_ns     p99_ns    p999_ns     max_ns   torn
W1               64     1      10000      1000.00        400       1000      12600     146800     650100      0
W3             4096     4     199631     10000.00       1000       1400       7100      62100     170700      0
W2          1048576     1         50        10.00     272700     426500     604500     604500     604500      0
```

这是**历史产物**（24 逻辑 CPU，MSVC `/Od`，单次运行），只用于展示格式，不是
性能承诺，也不代表 Linux。当前 Linux 真机数字见 [GATE.md §5](GATE.md)。

### 5.2 JSON 字段

下面只截取 W1 的 run 作为字段示例，实际 `report.json` 的 `runs` 包含
W1/W3/W2 三条。

```json
{
  "runs": [
    {
      "workload": "W1",
      "payload_bytes": 64,
      "subscribers": 1,
      "samples": 10000,
      "latency_ns": {"p50": 400, "p90": 1000, "p99": 12600, "p999": 146800, "max": 650100},
      "torn": 0,
      "conditions": "single-process, in-process ring, latest semantics",
      "target_rate_hz": 1000,
      "measured_rate_hz": 1000.00,
      "elapsed_s": 10.000,
      "published": 10000,
      "dropped": 0,
      "empty_reads": 175294488,
      "samples_per_subscriber": [10000]
    }
  ],
  "note": "单进程机制测量，非 IPC"
}
```

| 字段 | 含义 |
|---|---|
| `runs[].workload` | 负载名：W1 / W3 / W2 |
| `payload_bytes` | 载荷字节数：64 / 4096 / 1048576 |
| `subscribers` | 读者线程数 |
| `samples` | **所有订阅者**成功读取的样本总数；W3 最多为 4 × 50,000 = 200,000 |
| `latency_ns` | 最近秩分位数与最大值，单位纳秒 |
| `torn` | 读者观察到 `kTorn` 的次数之和 |
| `conditions` | 固定说明：单进程、进程内环、latest 语义 |
| `target_rate_hz` | 目标发布速率 |
| `measured_rate_hz` | `published / elapsed_s` |
| `elapsed_s` | 写者测量窗口实际时长（`start` 到计划结束），不含 50 ms 排空 |
| `published` | `Publish` 返回 `kOk` 的帧数 |
| `dropped` | `Publish` 返回非 `kOk` 的帧数；`kAllow` 且 `len == slot_size` 时应为 0 |
| `empty_reads` | 空轮询次数，仅作诊断；**不计入丢弃** |
| `samples_per_subscriber` | 每个读者成功读取的样本数 |
| `note` | 固定的口径提醒 |

分位数采用最近秩：对已排序的 n 个样本，取第 `ceil(q * n)` 个（q = 0.5 /
0.9 / 0.99 / 0.999）。它总是返回真实观测值，不做线性插值。

`dropped` 只统计发布失败。`ReadStatus::kEmpty` 的轮询不算丢弃；latest 语义
下读者被调度延迟时会直接跳到最新序号、跳过中间帧，这部分按任务要求**不
单独统计**。`samples` 可能略小于 `published × subscribers`，差额来自这种
跳过，不是环丢帧。

## 6. 判读与局限

- **单进程、非 IPC**：这里没有跨进程共享内存、没有唤醒系统调用；数字不能
  外推到 `docs/08-performance.md` 的跨进程 L_vis 目标。
- `ReadLatest` 会 `memcpy` 整个 `slot_size`，因此本口径的“读者取 now()”发生
  在整槽拷贝之后。W2 的数字包含读者侧 1 MB 拷贝，比文档里“首字节可访问”的
  L_vis 更保守；W1/W3 的拷贝很小，影响可忽略。
- W2 只有 50 个样本，p99.9 按最近秩退化为 max，**没有统计意义**；W1 的 max
  也容易被一次 OS 调度抖动拉高，尾部分析应结合 p99/p99.9 和重复运行。
- 读者忙轮询会占满核心；写者忙等也会占一个核心。跑之前确认机器有足够空闲
  核心，否则数字主要反映调度。
- 数字依赖 CPU、内存带宽、NUMA、频率调节、后台负载和编译选项；报告里的
  `conditions` 只描述机制，不描述硬件。
- 这是骨架：没有 pinning、没有实时优先级、没有跨进程 adapter、没有多轮重复
  统计。后续要拿它和 iceoryx2 对比，需要先补这些控制变量。

## 7. 文件

| 文件 | 说明 |
|---|---|
| `bench/bench_main.cc` | 负载、线程、时间戳、JSON 输出 |
| `bench/stats.h` | 自实现的最近秩分位数 |
| `bench/README.md` | 本文件 |
| `bench/out/report.json` | 运行后生成（会被覆盖） |
| `build/linux/keel_bench` | 构建产物（CMake 目标） |
