# 81 · 文档冲突审计：同一事实的不同说法

> 审计员：`aud-conflict`（只读任务）。唯一写入的文件就是本篇；没有改任何代码、脚本、测试或其它文档。
> 平台：Linux（x86-64，GCC 13.3.0，16 核，Release）。远端工作树：`/tmp/keel-audc`。
> 快照时间：2026-12-17 16:37–16:47（CST）。方法：先核实任务书给的 7 个候选，再把同一组
> 数字 / 同一个函数行为 / 同一个错误码在各篇文档里的说法横向对比，最后逐条去代码与测试里
> 判"谁对"。

> **结论先行**
>
> 1. **10 组主题级矛盾**，其中 4 组是"多份文档一起错"（不是一份对一份错），6 组是
>    "一份文档对、另一份文档错"或同一篇内部自相矛盾。
> 2. 最严重的一组不在候选清单里：**所有段的字节数手算表都少了 8192 B**——代码在
>    16:18–16:24 给每条通道段加了 **2 个调试读者页**（`WithDebugReaders`，ring v3），
>    测试跟着改了，**散文文档一处都没改**，而且偏差恰好是每段 +8192 B。
> 3. 任务书给的 7 个候选里，**3 个已经不是矛盾**（`E_CYCLE`/`E_GRAPH_CYCLE` 是两个层的两个码、
>    `many` 各篇已一致、`supervisor` 析构语义三处一致），另外 4 个仍成立（服务进依赖图 /
>    预算口径 / `ctx.Call` 超时 / 计数）。
> 4. **审计期间这棵树没有冻结**：任务书基线是 80/80、44 头；本次推送的树上
>    `ctest -N` = **92**、`check_headers.sh` = **63**、`gate.sh` = 9 项；而且 `build` 在
>    `tests/gap_f_test.cc:134` 上以 `-Werror=unused-result` 失败。详见 §6。

> **矛盾分类（回答"哪些是两份文档都错、哪些是文档对但过时"）**
>
> - **多份文档都错（当下）**：M1（docs/56/65/40/71 的段字节数）、M2（docs/01/02 的
>   朴素公式）、M3（docs/02 的 33 与 docs/00-index/README/44 的 44 都不是当前值）、
>   M4（docs/00-index/README/44/19 的 80/68）、M8（docs/71 的 v2 与 docs/23 的旧签名）。
> - **文档对但过时**（写的时候对，代码后来动了）：docs/50 §6（服务接线/类型/超时）、
>   docs/56/65/40/71 的预算数字（16:18 的调试读者改动之后）、docs/28 §8（94→102）、
>   docs/27:745（292→303）、docs/02 §19（33）、docs/23（10:47 生成后未重生成）。
> - **文档之间直接冲突（一份对、一份错）**：M5（README 的 10 vs docs/02 的 62）、
>   M6（docs/50 vs docs/56/27）、M7（docs/50 vs docs/27/56）、M9（docs/28 §5.1 vs §8）、
>   M10（docs/27 标题 vs 自己的 17 行表格）。
> - **两份文档都"对"但说的不是一件事**：M1 里 docs/56（服务段，无 integrity）与
>   docs/71（通道段，有 integrity）本身不互斥；候选 3 的"两篇互相矛盾"不成立。

---

## 0. 矛盾总表

下表是 10 组主题级矛盾。每一组的原文、行号与代码证据在 §1；§2 是候选清单的逐条核实；
§3 是根因；§4 是按文件的处置清单；§5 是复核命令；§6 是审计边界。

| # | 主题 | 文档 A 说 | 文档 B 说 | 代码实际 | 应以谁为准 | 处置建议 |
|---:|---|---|---|---|---|---|
| M1 | 段字节数（服务段 / 通道段 / 内存池对账） | `docs/56:409-421`：depth=8、**读者 1**，pose req 9472 / resp 9216，status 9984 / 9088；合计 37376 / 19072；`docs/56:472`：`total_segment_bytes = 83456`。`docs/65:159` 说"9216 / 9472 的手算表继续成立"；`docs/65:351`：请求段 9216、响应段 9088。`docs/40:312`：需要 9280 B；`docs/40:315`：9216 B 恰好够用。`docs/71:236`：(8,64,1) 9216→9280、(4,256,2) 13568→13632、(8,64,16) 70656→70720 | `docs/71:81-83` 的同一组 9216 / 13568 / 70656 是**裸 `Ring::RequiredBytes(..., readers)`** 的数字（readers=1/2/16）；但 `docs/71:236` 把同一组数字说成 `PoolSegmentBytes` 的"真实对账"。`docs/56:395-400` 的公式写"读者页(1 × 4096)"，而 `deployment.h:1143` 的 `PoolSegmentBytes` 用的是 `WithDebugReaders(subscribers)` = 应用读者 + 2 | `dp/ring.h:85` `kDebugReaderSlots = 2`；`dp/ring.h:89-95` `WithDebugReaders`；`deployment.h:1143` 调用它。真实值：服务 req/resp = **17664 / 17408**，status = **18176 / 17280**；`total_segment_bytes = 157184`（`tests/service_spec_test.cc:398-412,447`）。`service_spec_test --dump` 真实输出：`35072 B`（17408+17664）、`17408 B`、`17664 B`。`tests/yaml_test.cc:1236-1251`：通道 (8,64,1) = **17408 → 17472**，(4,256,2) = 21760 → 21824，(8,64,16) = 78848 → 78912 | **代码 + 测试**。文档的每个数字都恰好少 8192 B（两个调试读者页）；`83456 + 9 × 8192 = 157184`，9 条段一条不差 | P0：删掉散文里的绝对字节数，改成"调 `deploy::PoolSegmentBytes` / 看 `service_spec_test --dump`"；在 docs/15、docs/71 的布局公式里写明"通道段读者数 = 应用订阅者 + 2 调试读者"；把 docs/56/65/40/71 的数字全部按测试值重写或删除 |
| M2 | `E_POOL_TOO_SMALL` 的判据 | `docs/01:247`：内存池要覆盖 `history × 最大消息尺寸 × 订阅者数` | `docs/02:959`：`E_POOL_TOO_SMALL` 触发条件是"声明内存池 < `history × payload_bytes × subscribers`" | `deployment.h:22-24` 文件头：需要量是"头页 + 每读者一页的读者槽位 + 槽位标记 + 载荷，与建段用的 `dp::Ring::RequiredBytes` 同口径"；`deployment.h:1131-1148` 的 `PoolSegmentBytes` 先 `RoundUpPow2(history)`、`WithDebugReaders`、再调 `RequiredBytes`，还叠加认证开销（`:2700`）与 integrity CRC（`:2704-2706`）。朴素乘法会漏掉全部固定开销（`deployment.h:210-215` 自己说"小消息 × 多订阅者时低估可达 8 倍以上"） | **`deployment.h`**。两份文档给的是同一个错误公式，且都写成"加载期校验项 / 错误码的触发条件" | P0：docs/01 §5.3 与 docs/02 §5.4 的该行改为"按 `PoolSegmentBytes` 算，见 deployment.h 文件头"，不要写乘法公式 |
| M3 | 公开头文件数 | `docs/02:1954`："当前共 **33** 个头文件" | `docs/02:14`："共 **47** 个 `.h`，其中 **44 个**是 `check_headers.sh` 认定的公开头"；`docs/00-index:153`："**44** 个"；`README:68`："**44 个公开头**"；`docs/44:18`："公开头文件 **44** 个" | `bash scripts/check_headers.sh` 本次输出：`OK: 63 个公开头文件全部自包含可编译（g++）`（脚本的排除项只有 `detail/`、`test/`、`*_impl.h`，见 `scripts/check_headers.sh:85-90`）。任务书基线是 44（10:4x 的快照）；当前树在 16:18–16:24 之后已增加到 63 | **以 `check_headers.sh` 的末行为准**（docs/00-index §4 自己也是这么写的）。33 是 12-15 的旧快照；44 是 10:4x 的快照；63 是本次树的实测。三个数不能同时是"当前值" | P1：docs/02 §19 的"33"与 §0 的"47/44"至少改成一个并说明快照；README / 00-index / 44 的 44 改成"以命令输出为准"或更新；docs/02 自己前后差 11 个头，必须二选一 |
| M4 | ctest 用例数（含 fast 子集） | `README:13`："**80 个 CTest**"；`README:43`："当前 **80** 个注册用例"；`README:115`："当前 **80** 个用例"；`docs/00-index:152`："**80** 个注册用例，其中 `fast` 标签 **68** 个"；`docs/44:19-20`：同样 80 / 68；`docs/19:46`："目前实际注册 **80** 个 ctest" | 任务书给的基线也是 80/80、fast 68 | 本次树：`ctest --test-dir build/linux -N` → `Total Tests: 92`；`-L fast` → `Total Tests: 78`。`cmake` configure 时打印"已注册 90 个 ctest 测试"，与 `-N` 的 92 相差 2 个由 `add_test` 直接注册的项。**并且当前树构建失败**（`tests/gap_f_test.cc:134`，`-Werror=unused-result`），所以 80/80 在本快照不可复现 | **以 `ctest -N` 与构建汇总行为准**。任务书的 80/44 是 10:4x 的冻结基线；当前共享树已漂移。文档若继续写死 80，就与"以 ctest 汇总行为准"的自我约定冲突 | P1：不要写死；docs/00-index §4 的"当前值"列改成脚本生成的快照；README 的三处 80 与 docs/44 的 80/68 一起更新（或在合并窗口后重测）。同时先修 `gap_f_test` 的编译错误 |
| M5 | `deployment.h` 的错误码数量 | `README:78`："`deployment_test`；**10 个错误码**，加载期拒绝" | `docs/02:941-944`："通道 / 图 / 线格式 / 认证这一层共 **27 个**稳定码……服务 `E_SERVICE_*` **14 个**……执行器 `E_EXECUTOR_*` **21 个**……合计 **62 个**" | `include/keel/deployment.h` 里被引号包住的稳定码：**53 个 `E_*` + 9 个 `W_*` = 62 个**。其中 `E_SERVICE_*` 是 **12** 个 + 2 个 `W_SERVICE_*`；`E_EXECUTOR_*` 是 **18** 个 + 3 个 `W_EXECUTOR_*` | **docs/02 的总数 62 对**；README 的 10 是明显过期值。docs/02 的"E_SERVICE_* 14 / E_EXECUTOR_* 21"把 W_ 码算进了 E_ 家族，属标签不精确（总数仍对） | P1：README 改成"错误码以 deployment.h 文件头为准（当前 62 个，含 9 个 W_）"；docs/02 把三处写成"12 E_SERVICE_* + 2 W_SERVICE_*"、"18 E_EXECUTOR_* + 3 W_EXECUTOR_*" |
| M6 | 服务调用是否已进依赖图 / `Context::Build` 是否消费 `graph.services` | `docs/50:97`："Context 装配 **仍开着**：`Context::Build` 不消费 `graph.services`，`ctx.Call()` **仍不存在**"；`docs/50:164`："服务载荷的类型声明（`ServiceSpec` 只有字节数，没有 `TypeId`）" | `docs/56:457`："**已接线（2026-12-16）**：Build 用 `ServiceOptionsFrom` 建服务端……`ctx.Call()` / `Context::service_server()` 使用它们"；`docs/56:458`："**已支持（2026-12-16）**：`ServiceSpec::request_type/response_type`……"；`docs/56:460`："服务调用**已进依赖图（2026-12-16 补）**"；`docs/27:274-322`、`docs/27:831-833`、`docs/65:443-446` 同 | `deployment.h:84-103` 文件头：`server`/`clients` 产生 `server -> client` 边并参与 `E_CYCLE`；`deployment.h:2781-2818` 建服务边；`deployment.h:2934` 报 `E_CYCLE`；`deployment.h:561-562` 有 `request_type`/`response_type`；`context.h:2215-2229` 遍历 `spec.services` 建服务端/客户端；`context.h:1385-1420` 是 `ctx.Call` 的实现 | **docs/56 / 27 / 65 / 28**。docs/50 的 §6 是 12-16 上午的复核，之后服务接线与类型声明才落地；它把"当时仍开着"写成了"复核后仍开着" | P1：docs/50 §6 的 5 行"仍然开着"逐条改状态（1、3 已关闭；2 见 M7；4、5 仍开放），或整节改为"历史缺口，现行状态见 docs/56 §6"并停止在本篇维护状态 |
| M7 | `ctx.Call` 的 0/0 超时语义 | `docs/50:95`："运行期不给默认值而是拒绝 **未做**——`service.h` 的 `Call()` 仍有 100 ms 默认实参" | `docs/27:320-322`："两者都是 0 → **立刻**返回 `kNotBound`……这条路径**不会**落到 `service.h` 的 `Call()` 默认实参（100 ms）"；`docs/56:104-108`：同样，`ctx.Call()` 走 `CallEx` 且只在两个来源都非 0 时才调用；`docs/02:1835`："裸接口的 `timeout_ns` 默认 100 ms；`ctx.Call` 不隐藏默认值" | `context.h:1412-1420`：`effective_timeout = timeout_ns != 0 ? timeout_ns : declared.timeout_ns`；两个都 0 时直接 `return {Status::kNotBound, 0}`，错误串写明"不会静默使用 100 ms 之类的默认值"；`service.h:404-405` 的 `ServiceClient::Call` 确实有 `timeout_ns = 100000000ull` 默认实参，但 `ctx.Call` 走的是 `CallEx`（`context.h:1461`） | **docs/27 / 56 / 02**。docs/50 把"裸 `ServiceClient::Call` 的默认实参"与"`ctx.Call` 的部署层拒绝"混成了一件事；前者仍是 100 ms，后者确实拒绝 | P1：docs/50 §3 的这一行改为"`ctx.Call` 的 0/0 拒绝已接线（docs/27 §2.5）；裸 `ServiceClient::Call` 仍有 100 ms 默认实参" |
| M8 | 环段头版本 / 生成物里的 `Ring` 签名 | `docs/71:212`："段头版本 **1 → 2**。旧二进制不认识 `integrity` 字段……"；`docs/71:444`："v1 段被 v2 拒绝" | `docs/23:1557` / `docs/23:1567`：`Ring(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false)` / `Ring(void* base, ..., bool integrity = false)`——**没有 `app_readers`** | `dp/ring.h:114`：`constexpr uint32_t kVersion = 3;`；`ring.h:111-113` 注释：v3 在同一块预留区增加 `app_readers`，"通道段的 `max_readers` 比应用订阅者多出固定的调试名额"；`ring.h:276-277` / `285-286` 的构造函数都有 `size_t app_readers = 0` | **代码（v3）**。docs/71 的 1→2 是 integrity 那一轮的快照；debug-reader 这一轮升到了 3。docs/23 是 10:47 生成的，签名落后于 16:24 的 ring.h | P1：docs/71 §3.7 改成"1→2（integrity）；2→3（app_readers/调试读者）"；docs/23 用 `tools/gen_api_docs.py` 重新生成（并把"重新生成后 diff 为空"纳入门禁，见 §3） |
| M9 | `service_graph_test` 的断言数 | `docs/28:335`："**102 项断言**，两部分……（作者原稿 94 项；……修复时一并恢复）" | `docs/28:402`："`./build/linux/service_graph_test` # **94 项**；服务边 / 环 / 跨进程 / 映射" | 本次运行：`service_graph_test` → `全部 102 项检查通过`。§5.1 自己已经解释了 94→102 的来历，但 §8 的复核命令没有跟着改 | **102**。这是同一篇文档内部 §5.1 与 §8 的冲突，代码站在 §5.1 一边 | P2：§8 的"94 项"改成 102；或者删掉具体数字，只留命令 |
| M10 | `context_test` 的组数 / 断言数 | `docs/27:745`："`tests/context_test.cc`（**16 组、292 项断言**，Linux Release 全绿）" | `docs/27` 自己的 §7 表格（`:749-765`）列了 **17 行**，最后一行是 `TestManyRejectedWithoutPrevalidation`（many=true + 1 发布者，12-16 新增） | 本次运行：`context_test: 全部通过（303 项断言）`；日志里有 **17** 个 `[case]`；`ports_test: 210 项断言`（这一项与 docs/27:788 的 210 一致）。`context_call_test` 132 项也与 docs/27:773 一致 | **代码 / 测试（17 组、303 项）**。docs/27 的标题计数没跟上新增的 many 用例，但正文表格已经跟上了 | P2：docs/27:745 改为"17 组、303 项断言"；`context_call_test` 与 `ports_test` 的数字不用动 |

> **口径说明**：M1 的"文档 A/B"不是严格的"两份互斥文档"——它是"多份文档抄了同一组旧数字"。
> 真正"一份对、一份错"的是 M6、M7（docs/50 对 docs/56/27）、M5（README 对 docs/02）、
> M3（docs/02 §19 对 docs/00-index/README/44）；M9、M10 是同一篇内部的自相矛盾。

---

## 1. 逐组证据

### M1 · 每条段都少了 8192 B：调试读者页没有进任何一份手算表

这是本次审计发现的最大一组，也是候选 3（"`PoolSegmentBytes` / `E_POOL_TOO_SMALL` 的预算口径"）
的真正答案：**integrity 确实在预算里**，但真正让所有数字对不上的是**调试读者**。

**文档 A（docs/56 §5.1–§5.2，:395-421）**

> ```
> 段 = 头页(4096)
>    + 读者页(1 × 4096)                            // max_subscribers=1，每读者独占一页
>    + 槽位标记(depth × 64)
>    + depth × (32 B 头 + 载荷)
> ```
>
> `depth=8`，读者 1：`4096 + 4096 = 8192`，`8192 + 8×64 = 8704` 是载荷起点。
>
> | 段 | 槽大小 | 载荷区 | 段字节 |
> |---|---|---|---|
> | `pose` req | 32+64 = 96 | 8×96 = 768 | 8704+768 = **9472** |
> | `pose` resp | 32+32 = 64 | 8×64 = 512 | 8704+512 = **9216** |
> | `status` req | 32+128 = 160 | 8×160 = 1280 | 8704+1280 = **9984** |
> | `status` resp | 32+16 = 48 | 8×48 = 384 | 8704+384 = **9088** |
>
> | 服务 | 段条数 | 合计字节 |
> |---|---|---|
> | `pose` | 2 × 2 = 4 | 2×9472 + 2×9216 = **37376** |
> | `status` | 2 × 1 = 2 | 9984 + 9088 = **19072** |

同篇 `:472` 还写（节选）："合法两服务图……段字节与 §5.2 的手算逐项相等；`total_segment_bytes = 83456`、
`total_payload_bytes = 5888`"。

**文档 B（docs/65 / docs/40 / docs/71 的重复引用）**

- `docs/65:159`："`docs/56 §5.2` 的手算表（`9216 / 9472 / …`）与 `tests/service_spec_test.cc` 的断言全部继续成立"。
- `docs/65:351`："请求段 `9216`、响应段 `9088`（`depth=8`、单读者、32 B 头 + 32/16 B 载荷）"。
- `docs/40:312`：真实输出"……`memory_bytes: 9216`……需要 `9280 B`（"points" 8 槽 × 64 B（含槽位 CRC 数组 +64 B） × **1 读者** = 9280 B）"。
- `docs/40:315`："同一条通道把 `integrity` 改回 `off`……时，**9216 B 恰好够用**、零诊断"。
- `docs/40:704` / `docs/71:236`：`(8,64,1) 9216→9280`、`(4,256,2) 13568→13632`、`(8,64,16) 70656→70720`。

**代码实际**

`deployment.h:1135-1148`：

```cpp
inline size_t PoolSegmentBytes(size_t history, size_t payload_bytes, size_t subscribers,
                               bool integrity = false) {
    ...
    // 段上还有固定的调试读者页。CPU 利用率不看读者数，但这几页是真的共享内存。
    const size_t readers = dp::WithDebugReaders(subscribers == 0 ? 1 : subscribers);
    ...
    return dp::Ring::RequiredBytes(depth, payload, readers, integrity);
}
```

`dp/ring.h:82-95`：

```cpp
constexpr size_t kDebugReaderSlots = 2;
inline size_t WithDebugReaders(size_t app_readers) { ... return app_readers + kDebugReaderSlots; }
```

所以服务段（depth=8、应用读者 1）的读者页是 **3 页**，不是 1 页：

```
pose req : 4096 + 3×4096 + 8×64 + 8×(32+64)  = 4096 + 12288 + 512 + 768  = 17664
pose resp: 4096 + 3×4096 + 8×64 + 8×(32+32)  = 4096 + 12288 + 512 + 512  = 17408
status req : 4096 + 3×4096 + 8×64 + 8×(32+128) = 18176
status resp: 4096 + 3×4096 + 8×64 + 8×(32+16)  = 17280
```

`tests/service_spec_test.cc:398-412` 逐项断言了这四个数（17664 / 17408 / 18176 / 17280），
`:447` 断言 `total_segment_bytes = 51584 + 70144 + 35456 = 157184`。`--dump` 的真实诊断：

```
ERROR E_POOL_TOO_SMALL: 进程 "p" 声明的内存池 35071 B 不足：需要 35072 B
（服务 "cfg" 的 1 条响应段 × 17408 B = 17408 B、服务 "cfg" 的客户端 "cli" 建 1 条请求段 = 17664 B）
ERROR E_POOL_TOO_SMALL: 进程 "p" 声明的内存池 17407 B 不足：需要 17408 B（服务 "cfg" 的 1 条响应段 × 17408 B = 17408 B）
ERROR E_POOL_TOO_SMALL: 进程 "q" 声明的内存池 17663 B 不足：需要 17664 B（服务 "cfg" 的客户端 "cli" 建 1 条请求段 = 17664 B）
```

对照 `docs/56:264/270/271` 的旧输出（18688 / 9216 / 9472），每个数字都少 **8192**：
`18688 + 2×8192 = 35072`、`9216 + 8192 = 17408`、`9472 + 8192 = 17664`。
`docs/56:472` 的 `83456` 与真实的 `157184` 相差 **73728 = 9 × 8192**。拆开看：
旧通道 9472 + 8960 + 8576 = 27008，旧服务 37376 + 19072 = 56448，合计 **83456**；
新通道 17664 + 17152 + 16768 = 51584，新服务 70144 + 35456 = 105600，合计 **157184**。
3 条通道段 + 6 条服务段 = 9 条段，每条恰好少两个读者页。这个等式是"根因是调试读者页"的
直接证据，不是估算。

通道侧同理：`tests/yaml_test.cc:1236-1251` 的注释与用例是

```
// 段长在应用读者之外再加 2 个调试读者页（+8192 B）：
// (8,64,1) 17408、(4,256,2) 21760、(8,64,16) 78848。
// 开 integrity 后每段再多 AlignUp(depth × 4, 64) B（这里都是 64 B）。
{"a", 64, 8, 1, 17408, 17472},
{"b", 256, 4, 2, 21760, 21824},
{"c", 64, 8, 16, 78848, 78912},
```

`tests/yaml_test.cc:1296-1344` 进一步把"17408 B 够 off、不够 on（需要 17472）"钉成用例。
所以 `docs/40:315` 的"9216 B 恰好够用"不是"过时一点"，而是会让照着文档配池子的图在
加载期直接 `E_POOL_TOO_SMALL`。

**判定**

- **代码与测试对**：`PoolSegmentBytes` 的读者数必须包含 `kDebugReaderSlots = 2`；这是
  `Publisher::Create` 真实建段的口径（`channel.h:1113-1115` 同样用 `WithDebugReaders`）。
- **docs/56、docs/65、docs/40、docs/71 的数字都错**；其中 docs/71 的
  `+AlignUp(depth × 4, 64)` 这个**增量结论是对的**（`tests/yaml_test.cc:1286-1289`
  用 `IntegritySegmentOverhead` 钉住），错的只是它引用的**绝对值**。
- `docs/71:81-83` 的表本身是"裸 `Ring::RequiredBytes(..., readers)"，readers=1/2/16；
  作为函数调用示例它没错；错在 `docs/71:236` 把同一组数字说成 `PoolSegmentBytes`
  的"真实对账"。

**处置**

1. docs/56 §5.1 的公式加一行："通道/服务段的读者数 = 应用订阅者 + `kDebugReaderSlots`（2）"。
2. docs/56 §5.2 的四个段字节、两个服务合计、`total_segment_bytes` 全部改成
   17664 / 17408 / 18176 / 17280、70144 / 35456、157184；`total_payload_bytes = 5888`
   **不用改**（载荷口径不含读者页，这一点文档是对的）。
3. docs/56 §4.2 的三条 E_POOL 输出改成 35072 / 17408 / 17664。
4. docs/65 §3.2 的"9216/9472 继续成立"与 §8.1 的"请求段 9216、响应段 9088"改成
   17664 / 17408（或删除具体数字）。
5. docs/40 §5.2.1 的三组数字改成 `(8,64,1) 17408→17472`、`(4,256,2) 21760→21824`、
   `(8,64,16) 78848→78912`；"9216 恰好够用"改成"17408 恰好够用"。
6. docs/71 §3.8 的数字改成 `tests/yaml_test.cc:1236-1251` 的数字；§3.1 的表保留，
   但加一句"这是裸 `Ring` 的 readers 参数，不是 `PoolSegmentBytes` 的读者数"。

### M2 · `E_POOL_TOO_SMALL` 被写成了"history × payload × subscribers"

**文档 A（docs/01 §5.3，:240-250）**

> 加载期校验项（不满足则**拒绝启动**，打印可定位诊断）：
> - ……
> - 声明的内存池足以覆盖 `history × 最大消息尺寸 × 订阅者数`

**文档 B（docs/02 §5.4，:959）**

> | `E_POOL_TOO_SMALL` | 声明内存池 < `history × payload_bytes × subscribers` |

**代码实际**

`deployment.h:22-24` 的文件头写的是：

> `E_POOL_TOO_SMALL` 声明的内存池 < 该进程发布通道的真实段字节数之和
> （头页 + 每读者一页的读者槽位 + 槽位标记 + 载荷，与建段用的 `dp::Ring::RequiredBytes` 同口径）

`deployment.h:210-215` 还专门解释了为什么不能自己乘：

> 自己乘一遍 history × payload × subscribers 会漏掉全部固定开销：读者页每读者独占
> 一页 4 KB，小消息 × 多订阅者时低估可达 8 倍以上（见 budget.h 文件头）。

`deployment.h:2660-2666` 的校验实现也写明"需要量 = Σ(该进程要真实建出来的段字节数)"，
并且逐通道叠加认证开销（`:2700`）与 integrity CRC（`:2704-2706`），最后调
`detail::PoolSegmentBytes(...)`（`:2706`）。

**判定**：docs/01 与 docs/02 都错，而且错的是同一个公式；代码对。这两篇是"总体架构"与
"核心 API"，被大量文档当作前置引用（docs/25 自己说 02 被 03/04/07/14/15 反复引用），
所以这个错误公式的影响面比 M1 更大。

**处置**：两处都改成"按 `deploy::PoolSegmentBytes`（= `dp::Ring::RequiredBytes`，读者数
含 2 个调试读者页、可叠加 auth/integrity）算；不要用乘法估算"。docs/02 的这一行最好
直接链到 `deployment.h:22-24`。

### M3 · 公开头文件数：33 / 44 / 63 三个"当前值"

**同一篇里就自相矛盾（docs/02）**

- `:14`（文件头，2026-12-17 更新过）："`include/keel/` 下共 **47** 个 `.h`，其中 **44 个**是
  `bash scripts/check_headers.sh` 认定的公开头"。
- `:1954`（§19）："此后工作区新增了 12 个头文件与若干工具（**当前共 33 个头文件**）"。

**其它篇**

- `docs/00-index:153`："公开头文件数 | `bash scripts/check_headers.sh` 的末行 | **44 个**"。
- `README:68`："`bash scripts/check_headers.sh` 逐个 `g++ -std=c++17 -fsyntax-only` 过
  **44 个公开头**"。
- `docs/44:18`："公开头文件 **44** 个（多了 `rtps.h`……）"；`:43` 的 `headers` 项动作也写"44 个"。

**代码 / 脚本实际**

本次 `bash scripts/check_headers.sh` 的末行：

```
OK: 63 个公开头文件全部自包含可编译（g++）
```

脚本的排除规则（`scripts/check_headers.sh:85-90`）只有 `detail/`、`test/`、`*_impl.h`；
当前树 `include/keel` 下 `.h` 总数 66，减 3 个排除项 = 63。44 是 10:4x 那棵树的值
（当时总数 47）；33 是 12-15 的值。docs/02 的文件头自己已经写"47/44"，与 §19 的"33"
差 11 个，说明同一次更新只改了一处。

**判定**：以脚本末行为准（docs/00-index §4 自己把"唯一来源"定义为这条命令）。
33 与 44 都不能作为"当前值"；docs/02 内部必须先统一。若任务书坚持 80/44 的冻结基线，
那么 63 属于"审计期间共享树漂移"（见 §6），但 docs/02 的 33 无论如何都是错的。

**处置**：README / 00-index / 44 改成"以 `check_headers.sh` 末行为准"或更新为 63；
docs/02 §0/§19 统一；docs/44 的 `headers` / `format` 两项都写"44 个"（`:43`、`:378`、
`:789`、`:834`），要一起改。

### M4 · ctest 用例数：80 vs 92（fast 68 vs 78）

**文档**

- `README:13`："**80 个 CTest**（x86-64 / GCC 13.3 / 16 核……）"；`:43`："当前 **80** 个注册用例"；
  `:115`："当前 **80** 个用例，约 268 s"；`:132` 注释再写一次 80。
- `docs/00-index:152`："**80** 个注册用例（2026-12-17 10:4x 全量：**80/80 通过**……
  其中 `fast` 标签 **68** 个）"。
- `docs/44:19-20`："注册 ctest **80** 个，其中 `fast` 标签 **68** 个（`ctest` 全量
  **80/80 通过**，`Total Test time (real) = 268.12 s`）"。
- `docs/19:46`："目前实际注册 **80 个 ctest 可执行文件**"。

**代码 / 命令实际**

```
$ ctest --test-dir build/linux -N
Total Tests: 92
$ ctest --test-dir build/linux -N -L fast
Total Tests: 78
```

`cmake` configure 时打印的是"已注册 90 个 ctest 测试"，`-N` 是 92——差额来自 2 个直接
`add_test` 的项（例如 `keel_someip_self`）。**并且**本次 `bash scripts/build_linux.sh --build`
在 `tests/gap_f_test.cc:134` 失败：

```
/tmp/keel-audc/tests/gap_f_test.cc:134:26: error: ignoring return value of
'ssize_t write(int, const void*, size_t)' declared with attribute 'warn_unused_result'
[-Werror=unused-result]
```

所以"80/80 全绿"在当前树上既不是 80，也不是全绿。

**判定**：任务书的 80/44/9 是 10:4x 的冻结基线；共享树在 12-17 下午又落了 12 个测试
（`CMakeLists.txt` mtime 16:21）、19 个头（16:18–16:24）。文档没有跟上，但这不是
"文档 A 对、文档 B 错"——四篇文档（README / 00-index / 44 / 19）都抄了同一个旧数字。
`docs/78:104` 自己已经写过"实测发现这棵树没有冻结"，这句话对今天的计数同样成立。

**处置**：先修 `gap_f_test` 的编译错误，再决定用哪个基线；文档里不要写死 80/68，
只写"以 `ctest -N` / 构建汇总行为准"。若保留"当前值"列，应由脚本生成，不允许手改。

### M5 · `deployment.h` 的错误码：10 vs 62

**文档 A（README:78）**

> | 部署校验 | `deployment.h` | `deployment_test`；**10 个错误码**，加载期拒绝 |

**文档 B（docs/02:941-944）**

> 通道 / 图 / 线格式 / 认证这一层共 **27 个**稳定码……另有服务 `E_SERVICE_*` **14 个**……
> 与执行器 `E_EXECUTOR_*` **21 个**……合计 **62 个**。

**代码实际**

`deployment.h` 里被引号包住的稳定码共 **62** 个：53 个 `E_*` + 9 个 `W_*`。
其中 `E_SERVICE_*` 12 个 + `W_SERVICE_*` 2 个；`E_EXECUTOR_*` 18 个 + `W_EXECUTOR_*` 3 个。
docs/02 的 27 + 14 + 21 = 62 在**总数**上是对的，但把 W_ 码算进了 `E_*` 家族（14 里有 2 个是
W_，21 里有 3 个是 W_）。README 的 10 与代码差 52 个，是明显的旧值。

**判定**：docs/02 的总数对，README 错；docs/02 的三处"E_SERVICE_* 14 / E_EXECUTOR_* 21"
应写成 `12 E_ + 2 W_` / `18 E_ + 3 W_`。

**处置**：README 改成"错误码以 deployment.h 文件头为准（当前 62 个，含 9 个 W_）"；
docs/02 修标签。不要再写"10 个错误码"。

### M6 · 服务调用已进依赖图，但 docs/50 的"复核"仍说没接线

**文档 A（docs/50 §6，:89-99 与 :160-166）**

> | Context 装配 | **仍开着**：`Context::Build` 不消费 `graph.services`，`ctx.Call()` 仍不存在（[56 §6](56-service-spec.md)） |
>
> **仍然开着的**（不要在别处写成已完成）：
> 1. `Context::Build` 消费 `graph.services`；`ctx.Call()` 的接线（[27 §8](27-context.md)）。
> 3. 服务载荷的类型声明（`ServiceSpec` 只有字节数，没有 `TypeId`）。

**文档 B（docs/56 §6，:457-460）**

> | `Context::Build` 消费 `graph.services` | **已接线（2026-12-16）**：Build 用 `ServiceOptionsFrom` 建服务端……
> | 服务载荷的类型声明 | **已支持（2026-12-16）**：`ServiceSpec::request_type/response_type` + `ComponentSpec::service_request_types/service_response_types`……
> | 服务调用对调度图的影响 | **已进依赖图（2026-12-16 补）**……

docs/27:274-322（§2.5 `ctx.Call`）与 docs/27:831-833（"服务调用**已进依赖图**"）、
docs/65:443-446 也都是"已落地"口径。

**代码实际**

- `deployment.h:84-103` 文件头：`server`/`clients` 产生依赖边，"参与 §10 的 `E_CYCLE`"。
- `deployment.h:2781-2818`：把 `service_edges` 展开成 `(server, client)`。
- `deployment.h:2934`：环检测报 `E_CYCLE`。
- `deployment.h:561-562`：`ServiceSpec::request_type` / `response_type` 存在。
- `context.h:2215-2229`：`for (const deploy::ServiceSpec& service : spec.services)` 建服务端；
  `:2246-2259` 建客户端；`context.h:1385-1420` 是 `ctx.Call` 的实现。

**判定**：docs/56 / 27 / 65 / 28 对；docs/50 的 §6 是 12-16 上午的复核，之后服务接线才落地，
它把"当时仍开着"写成了"复核后仍开着"。docs/50 的 §1–§4 保留原始缺口分析是对的，问题只在
§6 的当前状态表。

**处置**：docs/50 §6 的 5 行逐条改状态（1、3 已关闭；2 见 M7；4、5 仍开放），或把 §6 改成
"历史缺口，现行状态见 docs/56 §6"，并停止在本篇维护状态。否则它每被引用一次，
就把"服务调用还在缺口里"这个错误结论传播一次。

### M7 · `ctx.Call` 的 0/0 超时：拒绝，不是 100 ms

**文档 A（docs/50:95）**

> | 超时契约 | **半关闭**：加载期 `W_SERVICE_TIMEOUT_DEFAULT` 有真实输出；
> “运行期不给默认值而是拒绝”**未做**——`service.h` 的 `Call()` 仍有 100 ms 默认实参（[56 §2.4](56-service-spec.md)） |

**文档 B（docs/27:316-322）**

> **超时从哪来**（设计稿要求“必须显式给，无默认值”）：
> 1. `Call` 的 `timeout_ns != 0` → 用它……
> 2. 否则用 `ServiceSpec::timeout_ns`；
> 3. 两者都是 0 → **立刻**返回 `kNotBound`，`LastError()` 写明“部署图与本次调用都没给超时”。
>    这条路径**不会**落到 `service.h` 的 `Call()` 默认实参（100 ms），否则加载期的
>    `W_SERVICE_TIMEOUT_DEFAULT` 就只是噪音（[56 §2.4](56-service-spec.md)）。

docs/56:104-108 同；docs/02:1835 也写"裸接口的 `timeout_ns` 默认 100 ms；`ctx.Call` 不隐藏默认值"。

**代码实际**

`context.h:1412-1420`：

```cpp
const uint64_t effective_timeout = timeout_ns != 0 ? timeout_ns : declared.timeout_ns;
if (effective_timeout == 0) {
    ...
    return {Status::kNotBound, 0};   // 错误串：不会静默使用 100 ms 之类的默认值
}
```

`context.h:1461` 调的是 `client.CallEx(...)`；`service.h:404-405` 的
`ServiceClient::Call(..., uint64_t timeout_ns = 100000000ull)` 仍有 100 ms 默认实参。

**判定**：docs/27 / 56 / 02 对；docs/50 把"裸 `ServiceClient::Call` 的默认实参"与
"`ctx.Call` 的部署层拒绝"混成一件事。两件事都真实存在，但不是同一个 API。

**处置**：docs/50 的这一行改成"`ctx.Call` 的 0/0 拒绝已接线（docs/27 §2.5）；
裸 `ServiceClient::Call` 仍有 100 ms 默认实参"。

### M8 · 环段头版本：文档停在 2，代码已经 3

**文档 A（docs/71 §3.7，:212；§7，:444）**

> - 段头版本 **1 → 2**。旧二进制不认识 `integrity` 字段；不升版本的话，旧读者会
>   打开新段、**静默地**读到正确数据但不校验……
>
> | 跨版本接管 | v1 段被 v2 拒绝，需要先删段 |

**文档 B（docs/23 生成物，:1557 / :1567）**

> `Ring(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false)`
>
> `Ring(void* base, size_t bytes, size_t slot_count, size_t slot_size, size_t max_readers,
> bool init, uint64_t writer_pid = 0, bool integrity = false)`

两处都**没有** `app_readers`。

**代码实际**

`dp/ring.h:111-114`：

```cpp
// v3 在同一块预留区里增加 `app_readers`：通道段的 `max_readers` 比应用订阅者
// 多出固定的调试名额。旧读者若按"每个槽位都参与水位"来挂，会把监视器算进
// 队列背压。升版本后旧段直接拒绝挂载。
constexpr uint32_t kVersion = 3;
```

`ring.h:276-277` / `285-286` 的构造函数都有 `size_t app_readers = 0`；
`ring.h:305` 的 `SegmentInfo::app_readers` 也是 v3 的字段。

**判定**：代码对（v3）。docs/71 的 1→2 是 integrity 那一轮的快照，debug-reader 这一轮
（16:24）升到 3，docs/71 没改；docs/23 是 10:47 生成的，签名/字段都落后。

**处置**：docs/71 §3.7 改成"1→2（integrity）；2→3（`app_readers` / 调试读者）"，
§7 的"v1 段被 v2 拒绝"改成"v1/v2 段都被 v3 拒绝"；`tools/gen_api_docs.py` 重新生成 docs/23
（并把"重新生成后 `git diff --exit-code docs/23-api-reference.md`"纳入门禁，见 §3）。

### M9 · `service_graph_test`：102 还是 94

**同一篇的两处（docs/28）**

- `:335`（§5.1）："**102 项断言**……（作者原稿 94 项；……修复时一并恢复）"。
- `:402`（§8 复核）："`./build/linux/service_graph_test` # **94 项**；服务边 / 环 / 跨进程 / 映射"。

**代码实际**

```
$ ./build/linux/service_graph_test
全部 102 项检查通过
```

**判定**：102。§5.1 已经解释了 94→102 的来历（修复时恢复了 4 项边明细断言等），
§8 的复核命令没跟着改。这是同一篇内部的自相矛盾，不是两篇文档之间的冲突。

**处置**：§8 改成 102，或删掉数字只留命令。

### M10 · `context_test`：16 组 / 292 项，还是 17 组 / 303 项

**文档（docs/27:745，以及它自己的表格）**

> `tests/context_test.cc`（**16 组、292 项断言**，Linux Release 全绿）

但同一节 `:749-765` 的表格列了 **17 行**，最后一行是
`TestManyRejectedWithoutPrevalidation`（many=true + 1 发布者，12-16 新增）。

**代码实际**

```
$ ./build/linux/context_test
context_test: 全部通过（303 项断言）
```

日志里有 **17** 个 `[case]`；`ports_test` 是 **210** 项（与 docs/27:788 的 210 一致），
`context_call_test` 是 **132** 项（与 docs/27:773 的 132 一致）。所以只有 context_test 的
标题计数漏了新增用例。

**判定**：17 组 / 303 项。docs/27 的正文表格已经包含 many 用例，只是标题没改。

**处置**：docs/27:745 改成"17 组、303 项断言"。

---

## 2. 任务书 7 个候选的逐条核实

| # | 候选 | 核实结论 | 证据 / 说明 |
|---:|---|---|---|
| 1 | 服务调用与依赖图：docs/27 / 56 / 65 说"不进"，docs/28 §3.4 说"已进" | **现在四篇都说"已进"**；真正的矛盾在 **docs/50 §6** 仍说"Context 装配没接线、ctx.Call 不存在"。见 M6 | `deployment.h:84-103,2781-2818,2934`；`context.h:2215-2229`；docs/27:831-833；docs/56:460；docs/65:443-446；docs/28:218-267。docs/28 §3.4 的"已进"是对的 |
| 2 | `E_CYCLE` vs `E_GRAPH_CYCLE`：deployment.h 用哪个、graph.h 用哪个、各篇写的是哪个、是否同名不同义 | **没有冲突，也不存在同名不同义**。`deployment.h` 报 **`E_CYCLE`**（`:25`、`:2934`、`:2941`），`graph.h` 报 **`E_GRAPH_CYCLE`**（`:810`、`:815`）；两篇/多层文档的映射全部正确：docs/02:960（deploy→E_CYCLE）、docs/27:833（deploy→E_CYCLE，BuildSchedule→E_GRAPH_CYCLE）、docs/28:230/257/283/322、docs/40:333、docs/56:286/320/460、docs/65:444。两个码是两个层的名字，不是同一个码的两种写法 | 唯一容易读错的是 docs/28:343"两层环检测同一口径"——它说的是**路径方向与服务边标注**一致，不是错误码相同。建议在 docs/28 §5.1 加一句"码名不同是有意的：E_CYCLE 属于整图 Validate，E_GRAPH_CYCLE 属于单进程 BuildSchedule" |
| 3 | `PoolSegmentBytes` / `E_POOL_TOO_SMALL` 的预算口径：docs/56 手算表 vs docs/71 的 `+AlignUp(depth×4,64)`，integrity 在不在预算里 | **integrity 在预算里**：`deployment.h:2704-2706` 把 `channel.integrity == kOn` 透传给 `PoolSegmentBytes`；`tests/yaml_test.cc:1286-1289` 用 `IntegritySegmentOverhead` 钉住 `+AlignUp(depth×4,64)`。这一点 docs/71 的**结构结论对**、docs/56 的**服务段不适用**（`ServiceSpec` 没有 integrity 字段，服务段永远按 off 建）。但两篇引用的**绝对值都错**，原因是调试读者页（M1）：docs/56 的 9472/9216 与 docs/71:236 的 9216→9280 都少了 8192 | 见 M1 的算术与 `service_spec_test --dump`。候选 3 的"两篇互相矛盾"其实不成立：docs/56 谈服务段（无 integrity），docs/71 谈通道段（有 integrity）；真正错的是两边都没算调试读者 |
| 4 | `many` 的语义：docs/02 / 14 / 27 / 40 各怎么说；Validate 现在报错，哪几篇还说"允许" | **没有一篇当前文档还说"允许"**。docs/02:776/865/953、docs/14:233、docs/27:650/815、docs/40:261/267、docs/68 §6、docs/79:167 都说"`many: true` → `E_MANY_UNSUPPORTED`（error）；`many: false` + ≥2 发布者 → `E_MULTI_PUBLISHER`"。代码 `deployment.h:2496-2503` 与 `tests/deployment_test.cc` 一致 | **唯一看起来像"允许"的是 docs/68 §6.1（:330-333）的历史代码块**：`ExpectNoError(keel::deploy::Validate(many), ...)`。它前面有"修复前"、后面有"修复后"的对照，属于刻意保留的历史证据，不是当前口径。建议给这种块加 `text` 标注或在标题写"历史（不得引用）"，避免搜索命中时误读 |
| 5 | `ctx.Call` 的超时默认值：`service.h` 有 100 ms 默认实参，`context.h` 的 `ctx.Call` 两个 0 就 `kNotBound`；docs/27 / 56 / 65 写的是哪个 | docs/27、56、65、02 都写"显式 > Spec > 两个 0 → `kNotBound`，不落到 100 ms"；**docs/50 写"未做"**，是唯一错的。见 M7 | `context.h:1412-1420`（拒绝）、`:1461`（CallEx）；`service.h:404-405`（裸 Call 的 100 ms 默认实参，仍然存在，但 ctx.Call 不用它） |
| 6 | 测试数 / 头文件数 / 门禁项数：README、docs/00-index §4、docs/44 各写多少；任务书说真实是 80 / 44 / 9 | **README / 00-index §4 / docs/44 三处都写 80 / 44 / 9**（与任务书基线一致）；docs/02 写 33（错）；README 另有"10 个错误码"（错，见 M5）。**但本次推送树实测是 92 / 63 / 9**，且 build 红——任务书基线是 10:4x 的冻结值，共享树在 16:18–16:24 之后已漂移（见 §6） | `ctest -N` = 92；`-L fast` = 78；`check_headers.sh` = 63；`gate.sh` 的 `item_*` 恰好 9 个（`build/exe/headers/format/ctest/asan/xproc/bench/shm`）。门禁项数 9 三处都对 |
| 7 | `supervisor` 的析构语义：docs/29 vs docs/73 vs `capi_runtime.h` 的注释 | **没有冲突**。三处都写"析构先 `WaitForActions(destruct_wait_ns)`（默认 100 ms，0 = 不设上限），超预算放弃；动作在预算内返回时析构返回本身就是 happens-before 边；被放弃的动作仍可能访问捕获对象"。`supervisor.h:61-77/196-202` 与代码 `:584` 的 `WaitForActions(options_.destruct_wait_ns)` 也一致 | docs/29:369-384；docs/73:658-664；`capi_runtime.h:218-225`。docs/30:424 的"析构不 join"是旧实现，但 `docs/30:436` 已加"2026-12-16 后续：已改成有界等待"的更新注；docs/29:669/677 也明确标注 ASan/TSan 两行对应旧实现。没有需要裁决的矛盾 |

---

## 3. 根因：不是"谁写错了"，是缺少单一事实来源和传播机制

这 10 组矛盾里，绝大多数不是作者编造，而是"**写的时候对，代码后来动了，文档没跟上**"。
具体有五个结构性原因：

### 3.1 数字没有单一事实来源，只有"抄"

- 代码侧其实有单一来源：`PoolSegmentBytes`（= `dp::Ring::RequiredBytes`）、
  `WithDebugReaders`、`check_headers.sh`、`ctest -N`。
- 文档侧却把**结果**抄进正文：`9216`、`44`、`80`、`10 个错误码`、`94 项`、`292 项`。
  代码改一个常量（`kDebugReaderSlots = 2`），要改 4 篇文档的 9 处数字；没人能记得全。
- 仓库里只有**指标**有"唯一来源 + 校验器"（`metrics/catalog.json` + `tools/check_metrics.py`），
  布局字节数、头文件数、测试数都没有对应的 checker。docs/00-index §4 已经写对了原则
  （"以命令输出为准"），但下一列又把快照写死——原则与做法自相矛盾。

### 3.2 横向改动没有"文档影响面"清单

`+2 个调试读者页` 这一轮改动同时碰了：

- `include/keel/dp/ring.h`（`kDebugReaderSlots`、`WithDebugReaders`、`kVersion=3`）；
- `include/keel/deployment.h`（`PoolSegmentBytes` 的 `readers`）；
- `include/keel/budget.h`（`Compute` 的 `readers`）；
- `tests/service_spec_test.cc`、`tests/yaml_test.cc`、`tests/budget_test.cc`、
  `tests/deployment_test.cc`、`tests/ring_integrity_test.cc` 等（16:19–16:27 更新）；
- 但**散文文档（docs/56 10:53、docs/40 14:56、docs/65 12-16、docs/71 12-16）一处没动**。

测试跟着代码改了，文档没有；这不是"文档写错了"，是**改动清单里没有 docs 这一项**。
如果 16:18 的那次提交在 CI 里跑一个"grep 9216/9472/RequiredBytes 的文档并失败"的检查，
这 9 处会在合并前暴露。

### 3.3 同一事实在多篇里重复维护，没有"所有者"

- 服务预算同时写在 docs/56（服务篇）、docs/65（类型篇）、docs/40（YAML 篇）、docs/71（完整性篇）。
- 服务状态同时写在 docs/50（缺口篇）与 docs/56（实现篇）；docs/50 §6 一旧，M6/M7 就出现。
- 测试数同时写在 README、docs/00-index、docs/44、docs/19。

重复不是错，但**重复的每一份都要有人负责更新**。现状是"谁写的那篇谁维护"，跨篇的数字
没有 owner；docs/00-index 只是索引，不是事实来源。

### 3.4 生成物没有纳入门禁

`docs/23-api-reference.md` 由 `tools/gen_api_docs.py` 生成（docs/00-index 明说"勿手改"），
但它停在 10:47；`ring.h` 16:24 加了 `app_readers` 参数，docs/23 的 `Ring(...)` 签名
（`:1557`、`:1567`）就落后了。生成物只要没有"重新生成后 diff 为空"的检查，就一定会漂移。

### 3.5 历史快照与"当前值"混排

- docs/44 顶部同时保留 `43 / 74 / 62`（12-16 17:2x）与 `44 / 80 / 68`（12-17 10:4x）两段；
  它明确说"上面那段是旧快照，保留原样"，这是好习惯。
- docs/02 §0 写 `47 / 44`（12-17），§19 写 `33`（12-15），没有"这是旧快照"的标注。
- docs/50 保留 §1–§4 原文（好），但 §6 的"复核后仍开着"没有标"复核时间早于落地时间"（坏）。

历史保留本身是对的；问题是**当前值没有醒目的"当前"标记**，读者要读完整段才知道哪句是今天的。

### 3.6 工作区不冻结（本次审计的直接环境因素）

`docs/78:104` 已经写过"实测发现这棵树没有冻结"。本次也一样：任务书基线是 10:4x 的
80/80、44 头；我 16:4x 推送的树已经是 92 个测试、63 个头，且 `gap_f_test` 编译失败。
在这个前提下，"文档与当前值不一致"有一部分是**并发改动**造成的，不全是文档作者的责任。
但反过来说：**只要文档写死快照数字，它就必然在下一个并发改动后变成矛盾**——这正是
docs/00-index §4 那条"以命令输出为准"想避免的事。

---

## 4. 处置清单（按文件，P0 → P2）

### P0（会让人算错预算 / 照着文档配池子会失败）

1. **docs/56 §5.1–§5.2、§4.2、§7、§5.3**
   - 公式加"读者数 = 应用订阅者 + 2 调试读者页"；
   - 四个服务段字节改成 17664 / 17408 / 18176 / 17280；
   - `pose`/`status` 合计改成 70144 / 35456；`total_segment_bytes` 改成 157184
     （`total_payload_bytes = 5888` 不用改）；
   - §4.2 的三条 E_POOL 输出改成 35072 / 17408 / 17664；
   - §5.3 的"18688 B，不是 37376 B"改成"35072 B，不是 70144 B"；
   - 建议：删掉绝对数，改成"见 `service_spec_test --dump`"。
2. **docs/65 §3.2（:159）、§8.1（:351）、§8.3（:410）**
   - 把 9216/9472/9088 改成 17408/17664/17280，或改成函数名。
3. **docs/40 §5.2.1（:309-315、:704）**
   - 9216→9280 改成 17408→17472；"9216 恰好够用"改成"17408 恰好够用"；
   - 三组对账改成 `(8,64,1) 17408→17472`、`(4,256,2) 21760→21824`、
     `(8,64,16) 78848→78912`。
4. **docs/71 §3.8（:236）**
   - 同一组数字改成上面的值；§3.1 的表加"裸 `Ring` 的 readers 参数，不是
     `PoolSegmentBytes` 的读者数"。
5. **docs/01:247 / docs/02:959**
   - 删除"history × 最大尺寸 × 订阅者数"的乘法公式，改成"按 `PoolSegmentBytes` /
     `RequiredBytes` 算"。

### P1（行为/状态说错，或计数与来源不一致）

6. **docs/50 §6（:89-99、:160-166）**
   - 1、3 改"已关闭（2026-12-16）"；2 指向 docs/27 §2.5；4、5 保留；
   - 或在 §6 标题加"本表是 12-16 上午的状态；现行状态见 docs/56 §6"。
7. **README**
   - `:78` 的"10 个错误码"改成"以 deployment.h 文件头为准（当前 62 个，含 9 个 W_）"；
   - `:13`、`:43`、`:115`、`:132` 的 80 与 `:68` 的 44 改成"以 `ctest -N` /
     `check_headers.sh` 为准"或更新到合并后的值。
8. **docs/00-index §4（:152-153）**
   - 若要保留"当前值"，由脚本生成，不要手写；否则删掉"当前值"列，只留"唯一来源"。
9. **docs/44（:18-21、:43、:378、:789、:834）**
   - 44 与 80/68 跟随上面的口径；动作描述里的"44 个"改成"脚本 `--list` 的个数"。
10. **docs/19:46**
    - "80 个"改成"以 `ctest -N` 为准"或更新。
11. **docs/02 §19（:1954）与 §0（:14）**
    - "33"与"47/44"统一，注明快照时间；`E_SERVICE_*` / `E_EXECUTOR_*` 的 14/21
      改成 12+2 / 18+3（总数 62 保留）。
12. **docs/28 §8（:402）**
    - 94 → 102。
13. **docs/27:745**
    - 16 组 / 292 项 → 17 组 / 303 项。
14. **docs/23**
    - 重新生成（`tools/gen_api_docs.py`），并把"重新生成后 diff 为空"纳入 gate。
15. **docs/71 §3.7（:212）/§7（:444）**
    - 1→2 → 1→2（integrity）+ 2→3（app_readers/调试读者）；"v1 段被 v2 拒绝"
      → "v1/v2 段被 v3 拒绝"。

### P2（流程/防复发）

16. **加一个 `tools/check_docs_facts.py`**（或扩展 `check_docs.py`）：
    - 从测试的 `--dump` / `check_headers.sh` / `ctest -N` 产出一份 `facts.json`；
    - 扫描 docs 里出现的 `9216|9472|17408|80/80|44 个|62 个` 等关键词，和 facts 对比；
    - 不一致就失败。这比"靠人记得改 9 处"便宜得多。
17. **给 `ring.h` 的布局变更定一条规矩**：改 `WithDebugReaders` / `kDebugReaderSlots` /
    `kVersion` 必须在同一 PR 里改 docs/15、docs/56、docs/71、docs/40 的布局段（或让
    checker 失败）。
18. **生成物门禁**：`gen_api_docs.py` 在 CI 里重新生成到临时文件，`diff` 非空即失败。
19. **给 docs/81 在 docs/00-index 表里加一行**（本任务只允许写 docs/81，见 §6）。

---

## 5. 复核命令（本次实际跑的）

```powershell
# 推送（不要改 scripts/remote.ps1）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audc -Push -Fresh

# 构建（当前树在 gap_f_test 处红）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audc -InRepo -Command "bash scripts/build_linux.sh --build"

# 计数与布局
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audc -InRepo `
  -Command "ctest --test-dir build/linux -N | tail -2; ctest --test-dir build/linux -N -L fast | tail -2; bash scripts/check_headers.sh | tail -2"

# 测试断言数与真实 E_POOL 文本
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audc -InRepo `
  -Command "./build/linux/service_spec_test --dump | grep -A2 E_POOL_TOO_SMALL; ./build/linux/service_spec_test | tail -1; ./build/linux/service_graph_test | tail -1; ./build/linux/context_test | tail -1; ./build/linux/ports_test | tail -1"
```

本次得到的关键数字：

| 命令 | 输出 |
|---|---|
| `ctest -N` | `Total Tests: 92` |
| `ctest -N -L fast` | `Total Tests: 78` |
| `check_headers.sh` | `OK: 63 个公开头文件全部自包含可编译（g++）` |
| `service_spec_test` | `全部 159 项检查通过`（**条数对，但内部数字已换成 17664/17408/18176/17280**） |
| `service_spec_test --dump` | `35072 / 17408 / 17664` |
| `service_graph_test` | `全部 102 项检查通过` |
| `context_test` | `303 项断言`（17 个 `[case]`） |
| `ports_test` | `210 项断言` |
| `service_type_test` | `135 项检查，0 项失败` |
| `yaml_test` | `386 项检查，失败 2 项`（2 项都是"设计稿字段"错误串/列号，与预算无关；预算用例已通过） |
| `deployment_test` | `全部 73 项检查通过` |
| `budget_test` | `全部 102 项检查通过` |
| `capi_runtime_test` | `629 checks, 0 failures` |
| `supervisor_test` | `ALL PASS`（15 个用例） |
| `build_linux.sh --build` | **FAIL**：`tests/gap_f_test.cc:134` `-Werror=unused-result` |

---

## 6. 审计边界与环境告警

1. **任务书基线 80/44/9 与本次树的 92/63/9 不一致。** 我按任务书的要求先跑基线，
   但推送后的树已经不是 10:4x 的那棵：`CMakeLists.txt` 16:21、`ring.h` 16:24、
   `deployment.h` 16:18、`budget.h` 16:18、`tests/*.cc` 16:19–16:27 都在变。
   **因此**：
   - 判"M1/M2/M8"这类与 `ring.h` 布局有关的矛盾时，我以**本次树**的代码+测试为准；
   - 判"M3/M4"这类计数时，我同时给出"任务书基线 44/80"与"本次树实测 63/92"，
     并标注哪一个是冻结基线、哪一个是漂移后的树；
   - 如果 16:18 的调试读者改动最终被回退，M1 的**数字**会回到 9216/9472，但
     **M2（朴素公式）与 M8 的 v3 结论**仍然成立；如果改动保留，M1 必须按本文修。
2. **当前树不是全绿。** `gap_f_test` 编译失败、`yaml_test` 2 项失败（"设计稿字段"，
   与本文的预算/服务主题无关）。任务书说"基线 80/80 全绿"——在本快照无法复现。
   我没有修任何代码（只读），请 lead 在合并窗口后用冻结树复核这些数字。
3. **没有 git 元数据。** 工作区不是 git 仓库（`git status` 报 "not a git repository"），
   所以无法用 `git diff` 判断某个数字是哪次提交改的；本文的时间判断全部基于文件 mtime
   与测试内容，结论是"当前树 vs 当前文档"，不是"某次提交 vs 某次提交"。
4. **docs/81 没有进 docs/00-index 的表。** 该索引的维护规则第 1 条要求"新增一篇文档 =
   本表加一行"，但本任务只允许写 `docs/81-audit-conflicts.md`，所以我不能改索引。
   请 lead 在合并时补一行（编号 81、一句话、验证状态"纯审计，未改代码"、平台）。
5. **本文件的数字只代表 2026-12-17 16:37–16:47 的快照。** 任何"当前值"在共享工作区里
   都可能已经变了；引用本文时请把它当作"某一次快照的审计记录"，而不是新的单一事实来源。
