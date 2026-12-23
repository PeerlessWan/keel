# 53 · 模糊测试（短跑有数据 + 一个真 DoS，24 h 未测）

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-16。
>
> 边界：4 个 fuzz 目标都有**秒级短跑**数据，`fuzz_yaml` 已修好并在 5 万次迭代下通过
> （13.15 s，见 [57](57-test-calibration.md)）；**24 h 连续跑、覆盖率曲线、语料库
> 仍然没有**。
>
> **本篇最重要的结论不是“没崩”，而是“崩过并且修了”**：自检修好之后，`fuzz_yaml`
> 在 iter 185 抓到一个**真实的解析器栈溢出 DoS**——`yaml.h` 的 `ParseSequence` 对
> `- - - ...` 递归时原样传 `depth`，`kMaxDepth = 32` 完全失效，64 KiB 的输入就能打崩
> 加载路径（§2.3，已修复）。

---

## 1. 这项要回答什么

1. 解析器/解码器在畸形输入下是否只返回错误，而不是崩溃、挂起、越界或 UB？
2. 失败能不能**逐字节复现**：同一个 `--seed` 的第 N 个输入是否唯一确定？失败报告是否带
   seed 与迭代号？
3. 是否达到 [10 §7](10-verification.md) 的要求：每个目标**连续 ≥ 24 h 无 crash**，
   且覆盖率增长曲线趋于平缓？
4. 攻击面覆盖够不够：部署/图解析、YAML、录制文件、E2E、IDL/CDR、协议帧、CLI 参数、
   Rust FFI——现在真正有 fuzz 目标的是哪几个？
5. `fuzz_yaml` 的自检失败，是解析器太宽松，还是测试装置写错了？
6. 自检通过之后，fuzz 还能不能抓到**真**问题？抓到的崩溃是“测试造出来的边界”，
   还是攻击者拿一份 64 KiB 文本就能触发的加载路径 DoS？

---

## 2. 现在有什么真实数据

### 2.1 四个已注册目标的短跑：通过

| 目标 | x86-64 | RK3588 | ASan/TSan | ctest 迭代数 |
|---|---:|---:|---|---:|
| `fuzz_e2e` | 0.05 s | 0.09 s | 通过 | 50,000 |
| `fuzz_config` | 0.38 s | 0.81 s | 通过 | 50,000 |
| `fuzz_recorder` | 2.20 s | 0.78 s | 通过 | 50,000（显式 `--iters 50000`） |
| `fuzz_yaml` | **13.15 s** | 未测 | 通过（修复后） | 50,000（`ARGS --iters 50000`） |

来源：[33 §2](33-arm-verification.md)（x86 全量）、[36 §4](36-rk3588-verification.md)
（RK3588 全量）、[30 §9](30-sanitizers.md)（ASan/TSan 清单）、[47 §4.1](47-arm-barrier-verify.md)
（TSan 的 fuzz 标签 4 项、9.95 s）。

默认迭代数是 50,000（`tests/fuzz_driver.h`）；`ctest` 只跑这个量级，**不是**长跑。

### 2.2 `fuzz_yaml`：失败 → 定案 → 修复（但没有修复后的日志）

* 2026-12-15 的 TSan 全量里，`fuzz_yaml` 在 0.02 s 内确定性失败：
  `fuzzer 自检失败：种子 24 期望 ok=0，实际 ok=1`；Release 下同样失败
  （[47 §4.3](47-arm-barrier-verify.md)）。
* 后续定案：**测试装置**把种子存成 `const char*`，种子 24 含 NUL，构造 `std::string`
  时在 NUL 处截断，实际只解析了 `"a: 1\n"`，于是把“装置截断”误报成“解析器放行控制
  字节”。不是解析器的漏洞（`tests/fuzz_yaml.cc` 的 `Seed` 注释、`CMakeLists.txt`
  的 `fuzz_yaml` 注册注释）。
* 修复已落在 `tests/fuzz_yaml.cc`（`Seed` 改为 `std::string` + 字面量长度构造），
  `fuzz_yaml` 也已注册进 ctest（`--iters 50000`）。
* **但没有修复后的 ctest/长跑日志**，所以本轮只能记“根因已定位、代码已改”，
  不能记“已通过”。
* **2026-12-16 复核：这一条已补上。** 修复后 `fuzz_yaml` 以 `--iters 50000` 注册进
  ctest（`CMakeLists.txt:333`，`LABELS "slow;fuzz"`），实测 **13.15 s / Passed**，
  50 000 次迭代 0 断言失败、0 崩溃；另外两个 seed（1 / 999）各 14.95 s / 14.71 s，
  同样干净（[57 §2.5、§4](57-test-calibration.md)）。**“自检通过”到这里才算有了证据。**
  但注意：自检一通过，立刻暴露了下面这个大得多的问题。

### 2.3 自检修好后抓到的**真漏洞**：`- - -` 递归栈溢出（`yaml.h` 的 `ParseSequence`）

这是本轮 fuzz 唯一的真实收获，也是“模糊测试有用”的实证。完整定案在
[57 §2.3](57-test-calibration.md)，这里记结论与可复现路径。

**现象**（种子 24 修好后的第一次 5 万次迭代）：

```
[fuzz] 未处理信号 11；seed=12345 iter=185 strategy=structure
[fuzz] 崩溃上下文：signal=11 seed=12345 iter=185 strategy=structure op=join-lines
      输入字节=65530 已保存到=build/fuzz/corpus/yaml/12345-iter185-crash.bin
```

崩溃输入是**一行 65 530 字节的 `- - - ... - x`**。栈回溯里两万帧只重复两个地址，
指向 `ParseSequence` ↔ `ParseBlock` 的递归对。

**根因**：`ParseSequence` 的“`- - item` 就地展开”分支把 `depth` 原样往下传：

```cpp
line.content = rest;
line.indent = rest_column - 1;
if (StartsDash(rest)) {
    node.items.push_back(ParseBlock(line.indent, depth));   // ← 原样传 depth
} else {
    node.items.push_back(ParseMapping(line.indent, depth)); // ← 原样传 depth
}
```

`ParseBlock` → `ParseSequence` → `ParseBlock` 每层都拿同一个 `depth`，**`depth`
永远到不了 0，`kMaxDepth = 32` 对这条路径完全失效**。每层 `- ` 只占 2 字节，
单行上限 64 KiB 刚好放得下 **32 760 层**，于是栈溢出。

**为什么这是安全问题而不是理论边界**：65 530 字节**小于**文档写的单行上限
65 536 字节，是一份“完全合法大小”的输入；而解析器正长在部署配置的加载路径上，
直接吃任意文件。**一个 64 KiB 的文本就能把进程打崩，是启动路径的 DoS。**

**修复**：该分支改传 `depth - 1`（`include/keel/yaml.h` 的 `ParseSequence`，
复核时（2026-12-16 11:29）在第 **760 / 762** 行——该文件正被并行修改，**引用请按
`ParseBlock(line.indent, depth - 1)` 搜索，不要按行号**），源码里留了注释说明原委：

```cpp
// 这里必须扣一层 depth：`- - - ...` 是每层一个列表容器，如果原样
// 传 depth，ParseBlock -> ParseSequence 会无限递归（单行 64 KiB
node.items.push_back(ParseBlock(line.indent, depth - 1));
node.items.push_back(ParseMapping(line.indent, depth - 1));
```

修复后同一输入返回：

```
bytes=65522 ok=0 errors=1 first=第 1 行第 65 列: 嵌套深度超过上限 32 层
```

**回归锚点**：自检种子表新增第 27 条（40 层 `- - ... x`，期望**拒绝**）。它不依赖
随机算子在 5 万次里恰好生成 32 层以上的 `- -`，每次自检都会走这条路径，所以这个
漏洞即使再被引入，也会在 0.02 s 内被抓住，而不是等下一次崩溃。

**这一节的验证状态**：根因、修复、修复前后行为对照都有（ASan 最小复现 =
`AddressSanitizer: stack-overflow`，`--replay` 崩溃文件 3.478 ms / 0 断言失败）。
**但只修了这一条递归路径**：见 §3 的“递归深度类输入”一行，同类问题没有系统化排查。

### 2.4 一次性 YAML fuzz（不是 ctest 目标）

[40 §9](40-yaml.md) 记录了一次性随机 fuzz：**220k 个输入**（随机字节串 200k + 对合法
模板做 1–6 处变异 20k），ASan/UBSan 下全部无崩溃、无 UB、无死循环；驱动未入库。
这是真实数据，但**不可从仓库复现**，也不是连续 24 h。

### 2.5 没有的东西

* 没有 24 h 连续跑，没有覆盖率数字/增长曲线，没有语料库入库。
* 没有**其它**已知 crash（`fuzz_yaml` 的那一个是已知的、已修的，见 §2.3）。
* 没有 IDL/CDR、协议帧、CLI 参数、Rust FFI 的 fuzz 目标（[10 §7](10-verification.md)
  的表中还有这些项）。
* ARM 上只跑过短跑，没有 ARM 长跑；`fuzz_yaml` 在 ARM 上**一次都没跑过**。

---

## 3. 还缺什么

| 缺口 | 为什么现在答不了 | 需要什么条件 |
|---|---|---|
| 每目标 24 h | 现有是秒级；[10 §7](10-verification.md) 要求 ≥ 24 h | 空闲机 + 至少 24 h 窗口 + 失败自动留证 |
| 覆盖率 | 当前驱动是确定性随机，不测覆盖率 | 接 libFuzzer/AFL++ 或至少记录“新路径数” |
| 语料库 | 没有入库，失败输入只落到本地 `build/fuzz/corpus` | 固定 corpus 目录 + 版本化 |
| ~~`fuzz_yaml` 修复后回归~~ | **已关闭**（2026-12-16）：`--iters 50000` 13.15 s Passed，另两 seed 各约 15 s 干净 | —— |
| **递归深度类输入的系统化排查** | 只修了 `ParseSequence` 这一条路径（§2.3）；`ParseInline` / `ParseFlowSequence` / `ParseBlock` 的其它分支**没有逐个构造深度输入验证**，也不知道 `kMaxDepth` 在哪些分支上同样不生效 | 对每个接受“子容器”的分支各写一个 64 KiB 深嵌套夹具，断言“拒绝且不崩”；或做一次 `depth` 传参的静态审计 |
| 崩溃产物入库 | `12345-iter185-crash.bin` 只落在 `build/fuzz/corpus`（不入库），换台机器就丢了 | 把该文件连同 seed/迭代号纳入版本化语料 |
| 缺失目标 | IDL/CDR、协议帧、CLI、Rust FFI 没有 fuzz | 每个目标一个 driver + 固定 seed |
| ARM 长跑 | 只有 x86 的短跑 | Jetson/RK3588 各 24 h（可与 x86 并行） |
| 失败分级 | 没有“crash / hang / OOM / 仅错误返回”的分类统计 | 统一报告格式 + 退出码 |

---

## 4. 怎么测（可执行）

```bash
# 0) 先确认 fuzz_yaml 修复后的自检（不要改断言去凑绿）
cmake --build build/linux --target fuzz_yaml -j 8
./build/linux/fuzz_yaml --seed 24 --iters 25; echo "exit=$?"
# 自检种子第 27 条就是 40 层 `- - ... x`（期望拒绝），修 §2.3 的回归锚点

# 0b) 复现 §2.3 的 DoS：崩溃产物 + 修复后的行为
./build/linux/fuzz_yaml --replay build/fuzz/corpus/yaml/12345-iter185-crash.bin
# 期望：exit=0，约 3.5 ms，0 条断言失败（修复前这里是 SIGSEGV）

# 1) 四个已注册目标各加长到 200k（固定 seed，可复现）
for t in fuzz_e2e fuzz_config fuzz_recorder fuzz_yaml; do
  ./build/linux/$t --seed 12345 --iters 200000 > /tmp/$t.200k.log 2>&1
  echo "$t exit=$?"
done

# 2) ASan 下同 seed 复跑（只跑 fuzz_ 前缀）
bash scripts/sanitize.sh --asan --asan-filter 'fuzz_' --jobs 4

# 3) 24 h 连续（每目标一条；--time 单位是秒）
nohup ./build/linux/fuzz_config --seed 1 --time 86400 > fuzz_config.24h.log 2>&1 &
nohup ./build/linux/fuzz_recorder --seed 1 --time 86400 > fuzz_recorder.24h.log 2>&1 &
nohup ./build/linux/fuzz_e2e --seed 1 --time 86400 > fuzz_e2e.24h.log 2>&1 &
nohup ./build/linux/fuzz_yaml --seed 1 --time 86400 > fuzz_yaml.24h.log 2>&1 &

# 4) 失败复现：报告里有 seed + 迭代号，按它重放
./build/linux/fuzz_config --seed <S> --iters <N>
```

**通过判据**：24 h 内 0 crash / 0 hang / 0 OOB / 0 UB；每个失败都能用 `--seed S
--iters N` 复现；`fuzz_yaml` 自检先过，再谈长跑；覆盖率曲线趋于平缓（若接了覆盖率）。

**记录**：二进制 SHA256、seed、迭代数、机器负载、是否有别的 agent 在跑。

---

## 5. 结论

* 四个目标（e2e / config / recorder / yaml）在 x86 的秒级短跑通过，ASan/TSan 下也
  通过；这证明“短输入不崩”，**不证明** [10 §7](10-verification.md) 的 24 h 要求。
* `fuzz_yaml` 的**自检失败**是测试装置 bug（`const char*` 在 NUL 处截断），已定位并
  修复；**修复后的回归已跑过**：`--iters 50000` 13.15 s、0 断言、0 崩溃
  （[57 §4](57-test-calibration.md)）。**这一条现在可以记 PASS。**
* 同一轮 fuzz 抓到一个**真实的解析器栈溢出 DoS**（§2.3）：`yaml.h` 的 `ParseSequence`
  对 `- - - ...` 原样传 `depth`，`kMaxDepth` 失效，65 530 字节输入 → 32 760 层递归 →
  SIGSEGV。已修为 `depth - 1` 并加自检种子 27 作回归锚点。**“fuzz 没崩”与“fuzz 崩了
  并修好”是两种完全不同的价值，本轮拿到的是后者。**
* 仍然成立的边界：**24 h 未测**，覆盖率未接，语料库未入库，`fuzz_yaml` 在 ARM 上
  一次都没跑；`kMaxDepth` 是否在其它递归分支上也失效，**没有系统排查**（§3）。
* 下一步最便宜的顺序：先补 §3 的“递归深度类输入系统化排查”（一个 64 KiB 夹具就能
  验，成本以分钟计），再决定是否值得占 4 台机时做 24 h；覆盖率工具可以后补，但不能
  用“跑了 50k 没崩”代替“长跑通过”。
