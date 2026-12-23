# Ring 并发压力 / 浸泡测试

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

`tests/ring_stress.cc` 是 `include/keel/dp/ring.h` 的独立压力程序（不依赖测试框架）。
单测 `ring_test.cc` 只覆盖顺序语义和少量并发快照，本程序专门打单测无法稳定复现的
交叠窗口。

## 并发契约

测试自身严格遵守实现的三条不变量，否则测试本身就是数据竞争：

- `Publish` 只由单独的写线程调用；
- 每个读者的 `ReadLatest` / `ReadNext` / `Touch` 只在它自己的线程调用；
- `AttachReader` 在对应读者线程启动前由主线程调用（此时尚无并发读写该槽位）。

## 构建与运行

它是**注册进 ctest 的测试**（`ring_stress`，标签 `slow;stress`，超时 300 s），默认带 `--seconds 2`：

```bash
bash scripts/build_linux.sh --target ring_stress    # 走 CMake：-Wall -Wextra -O2 -Werror
ctest --test-dir build/linux -R ring_stress -V      # 等价于 ./build/linux/ring_stress --seconds 2
./build/linux/ring_stress --seconds 10              # 本地长跑（不是 CI 口径）
```

- `--seconds N` 默认 10、范围 1..3600，控制**场景 1 的时长**和**场景 2 的两个阶段**
  （各 N/2）。场景 3/4 使用固定短窗口（约 0.5 s / 2 s）。
- 因为场景 1 本身要求 10 s、场景 2 要求 5 s + 5 s，默认完整运行约 22 s；这是各场景
  规定时长的总和，不是单个 `--seconds` 值。
- 全部 PASS 时进程退出码为 0，否则为 1（参数错误为 2）。

## 场景

### 1. 读写交叠（`RunOverlap`）

- 拓扑：1 写 + 4 读，`kAllow`，环 64 槽 × 64 B，运行 N 秒。
- 读路径：读者 #0/#1 用 `ReadLatest`（latest 语义），#2/#3 用 `ReadNext`（顺序追赶）。
  后者会不断撞上已被覆盖的旧槽位，稳定地打出 `kTorn`，与 latest 路径互补。
- 断言：
  - 每个 `kOk` 的载荷（首 8 字节序号 + 整槽确定性图案）都要等于返回的序号；
  - 每个读者观察到的 `kOk` 序号严格单调递增；
  - 观测到的撕裂数之和 == `ring.torn_count()`；
  - `evicted_count() == 0`，每个读者 `cursor <= latest_seq()`。
- 验证：seqlock 在写者持续覆盖时不会把撕裂数据当作有效数据返回；latest 与 next
  两条读路径都能在交叠下工作。

### 2. 晚挂读者（`RunLateReader`）

- 拓扑：`kForbid`，租约 200 ms；先无读者写 5 s，再挂 1 个读者写 5 s。
- 关键点：`AttachReader` 返回后、读者线程启动前读取 `reader_cursor(id)`，这就是
  attach 时内部保存的 `latest_seq()` 快照。程序同时打印 attach 前/后的 latest，避免
  把并发发布的 ±几个序号误判为失败。
- 时间线：挂上后正常 `Touch`+`ReadNext` 2 s → 完全沉默 500 ms（不 Touch、不读）→
  用 `ReadLatest` 重新对齐并读到结束。沉默期用于逼写者环满停住，再靠租约超期自救。
- 断言：
  - `first_ok_seq >= attach_seq` 且 `min_ok_seq >= attach_seq`（不追溯历史）；
  - 活跃读取期间 `evicted_count() == 0`（正常心跳不被误驱逐）；
  - 沉默后 `evicted_count() == 1`，写者最大发布停顿 ≈ 租约（≥100 ms、≤1.6 s），
    驱逐后 `latest_seq()` 继续增长（未被永久阻塞）；
  - 载荷与序号一致。
- 验证：读者集合变化会让写者水位缓存失效，晚挂读者不被已老化的缓存吞掉；租约
  是写者被沉默读者卡住时的兜底。

### 3. 读者掉线（`RunReaderDropout`）

- 拓扑：`kForbid`，租约 200 ms，2 个读者。A 持续 `Touch`+`ReadNext`；B 读 8 次后
  停止一切心跳和读取（模拟卡死）。
- 断言：
  - 写者先出现 `kFull`（B 的冻结游标挡住水位），最大发布停顿约 200 ms；
  - `evicted_count() == 1`：只剔除 B，正常心跳的 A 不能被误驱逐；
  - 驱逐后 `latest_seq()` 继续增长（写者恢复可写），A 仍能读到有效载荷。
- 验证：租约驱逐路径与恢复路径；`evicted_count` 是可观测的。

### 4. `kForbid` 满环（`RunForbidFull`）

- 拓扑：`kForbid`，1 写 + 1 慢读者，读者每 1 ms 读一次并 `Touch`，写者全速。
- 租约设为 1 s（防止调度抖动误驱逐），1 ms 心跳远小于租约。
- 先让写者把 64 个槽写满（`latest_seq() >= 64`，此时下一次发布必然 `kFull`），再启动
  慢读者，避免把“读者与首条发布交叠”误判成覆盖。
- 断言：出现 `kFull`；读者第一条 `kOk` 是 0；所有 `kOk` 序号严格连续（从 0 到
  last，`gaps == 0`）；`torn == 0`、`non_monotonic == 0`、载荷一致、`evicted == 0`。
- 验证：`kForbid` 的水位检查不会覆盖未消费槽位，因此不会出现覆盖导致的序号跳变。
- 注：`sleep_for(1 ms)` 的实际粒度由内核 HZ 与调度器决定，并不保证是 1 ms；为满足
  “每 1 ms 读一次”，读者用自旋到截止时间实现（否则 2 s 只能读到一百多次）。

## 输出与判定

每个场景打印名称、持续时间、发布数（ok/attempts/full/too_large）、读取数
（ok/torn/empty/too_small）、撕裂数（观测值/`ring.torn_count()`）、驱逐数以及
`PASS`/`FAIL`。任一断言失败会打印 `CHECK FAILED: ...`，最终汇总 `x/4 PASS`。

## 参考运行（历史记录：MSVC 构建，默认 `--seconds 10`，**未在 Linux 上重测**）

> 下表是 Windows 时期的输出，保留它是因为**断言与计数的量级**有参考价值；Linux（`-O2`，
> `gcc 13.3`）只跑过 ctest 的 `--seconds 2` 短跑，计数没有收录，因此不给出替代数字。

| 场景 | 发布 ok | 读取 ok | torn | evicted | 关键计数 |
|---|---:|---:|---:|---:|---|
| 1 读写交叠 | 32,474,937 | 115,931,107 | 7,702,399 | 0 | payload/nonmono=0 |
| 2 晚挂读者 | 47,314,289 | 16,078,319 | 35 | 1 | attach=first_ok=28,261,462；stall=199.983 ms |
| 3 读者掉线 | 772,441 | 772,447 | 0 | 1 | stall=200.000 ms；live cursor=772,440 |
| 4 kForbid 满环 | 2,063 | 1,999 | 0 | 0 | seq 0..1998 连续；kFull 尝试 10,929,436 |

汇总：`4/4 scenarios PASS, torn=7702434, evicted=2, exit=0`。

## 观察（未导致失败）

1. **`kAllow` 的撕裂主要来自 `ReadNext`**：本次 latest 读者约 2,900 万次 ok 中各只有
   224/135 次撕裂；两个 `ReadNext` 读者分别有 479 万/291 万次撕裂。latest 读者通常读
   `latest-1`（已完成发布），只有被抢占时才会撞上 seqlock 窗口；顺序读则会持续追赶
   已被覆盖的旧槽位。两种情况下撕裂都没有被当作 `kOk` 返回。
2. **驱逐后的读者仍能调用 `Read*`/`Touch`**：`Read*` 不检查 `state`，不返回“已驱逐”；
   写者已不再保护该读者，所以场景 2 恢复读取后仍观测到 35 次撕裂。`Touch` 也不会让
   `kStateEvicted` 复活。
3. **租约只在 `kForbid` 的 `ReserveSlot` 中检查**：`kAllow` 完全不扫描水位，因此即使
   读者停止心跳，`evicted_count()` 也永远为 0，`ReaderSlot` 不会再被 `AttachReader`
   复用（当前没有 Detach/回收 API）。长期运行且有读者死亡时，`max_readers` 可能耗尽。
4. **写者 `kFull` 忙等时的重扫成本**：阻塞期间 `seq == cached_min + K` 恒成立，每次
   `Publish` 失败尝试都会重扫所有读者槽位。场景 4 的 2 s 内累计约 1,093 万次 `kFull`
   尝试；场景 2 全程约 139 万次。不是正确性问题，但 `kFull` 路径的 CPU 成本是
   O(readers × 尝试次数)。
5. `kForbid` 下写者最多领先最慢存活读者 K 条；场景 3 停止时 live 读者只落后
   `latest_seq` 1 条（`772,440` vs `772,441`），仍在水位约束内。
