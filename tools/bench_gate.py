"""比较 bench runner 的当前结果与基线，超标则非零退出。

测量协议：**同一个二进制在一台机器上连跑 3 次，用 3 次的中位数判定**。
`--current` 收多个文件时就是"给定 3 次结果"；`--runner PATH --repeats 3` 则让
本脚本自己跑（GATE.md §1 的推荐用法）。跑一次就判，在共享机器上判的是"今天
别的进程在不在编译"，不是代码。

判定规则（与 bench/GATE.md 一致）：
  - 基线自带标定结果（`gating` 块）时，用它算出来的阈值：
        limit = max(limit_pct% x baseline, limit_ns)
    恶化量超过 limit 才 FAIL。limit_pct / limit_ns 来自"同一份二进制连跑 N 次"
    测出的**自然波动**（bench/calibrate.py），不是拍脑袋的常数；
  - 基线被标成 `gated: false` 的指标**不做门禁**：只打印 INFO。原因写在基线里
    （通常是自然波动 > 30%，即这个数由机器决定而不是代码决定）；
  - 老基线没有 `gating` 块时退回历史规则（p99 15% / p50 10%，基线 < 1 µs 改用
    0.5 µs 绝对阈值），保证旧文件仍然可判；
  - 变快不报警：只打印 IMPROVED，不影响退出码；
  - 当前结果缺少基线里有的负载      -> FAIL（防止悄悄删测试）；
  - 当前结果多了基线里没有的负载    -> 只打印 INFO，不影响退出码。

其余输出都是诊断行（INFO / WARN），不改变退出码：
  - 趋势：对序列做最小二乘拟合，区分**单调恶化**与**随机波动**。R2 高且总涨幅
    >= 10% 判为 rising（单调恶化），R2 低判为 noisy（散点主导）。单次跳高会让
    极差很大但 R2 很低；真正的漂移是点贴着线走；
  - 多次重复：打印每次的值与极差，数"3 次里有几次单独超限"——3 次全超是回归，
    1 次超多半是噪声（判定仍用中位数，诊断只解释它）；
  - 标定噪声：恶化量落在基线 N 次重复测出的最坏自然波动之内时，提示这条 FAIL
    分辨不出回归与环境；
  - 轮间/运行间极差：判断一个 FAIL 是不是本次测量自身的抖动；
  - 负载条件漂移（payload / 订阅者 / 速率变了）：比较无意义，告警；
  - 基线来自不同的 CPU、编译器或构建参数：告警（基线应当在该机器上重打）；
  - torn > 0：环的撕裂读数，属于正确性信号。

退出码：
    0  通过（至少一个指标被判，没有 FAIL）
    1  至少一个指标 FAIL（真回归）
    2  输入文件缺失、格式错误或 runner 执行失败
    3  **不可比（NOT COMPARABLE）**：没有为这台机器标定的基线，或者本次
       一个门禁指标都没判（`coverage: 0 of N`）。空判不是通过——CI 必须
       把 3 和 0 分开看。

用法：
    # CI（按 arch + CPU 指纹自动挑基线；跑 3 次取中位）
    python tools/bench_gate.py --baseline auto --runner build/bench/runner --repeats 3

    # 只挑基线，不测量（scripts/gate.sh 用它决定是否值得跑 bench）
    python tools/bench_gate.py --select-baseline

    # 已经跑完了：给 3 份结果，效果相同
    python tools/bench_gate.py --baseline auto --current run1.json run2.json run3.json

    # 只跑了一次（仍然允许，但噪声大的机器上别这么用）
    python tools/bench_gate.py --baseline auto --current build/bench/current.json
"""

import argparse
import json
import pathlib
import platform
import statistics
import subprocess
import sys
import tempfile

# 历史阈值：只在基线没有 `gating` 块（老文件）时使用，也是新阈值的下限。
P99_REL_LIMIT = 0.15
P50_REL_LIMIT = 0.10
SMALL_METRIC_NS = 1000
ABS_TOLERANCE_NS = 500

# 退出码。3 是"没有结论"，与 0（通过）和 1（回归）严格区分。
EXIT_OK = 0
EXIT_REGRESSION = 1
EXIT_INPUT = 2
EXIT_NOT_COMPARABLE = 3

# 趋势判定。R2 门槛 0.65 对应"5 个点里至少 4 个贴着同一条线"；涨幅门槛 10%
# 与 p50 的历史带宽同量级，低于它的斜率不值得报警。
TREND_R2_STRONG = 0.65
TREND_MIN_RISE = 0.10

# p99.9 / max 只打印不判定：W2 一轮只有 50 个样本（p99.9 按最近秩退化为 max），
# max 基本上等于"这一次 OS 把线程挂起了多久"。
REPORT_METRICS = (
    ("p999_ns", "p99.9"),
    ("max_ns", "max"),
)

# 条件字段：基线里记了、当前结果必须一致，否则两组数字不可比。
CONDITION_FIELDS = ("payload_bytes", "subscribers", "rate_hz")

VERDICT_WIDTH = 9
SUBJECT_WIDTH = 22


def load_json(path: pathlib.Path) -> dict:
    """读 JSON，任何问题都给出可定位的报错。"""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        die(f"ERROR cannot read {path}: {exc}")
    try:
        document = json.loads(text)
    except json.JSONDecodeError as exc:
        die(f"ERROR {path} is not valid JSON: {exc}")
    if not isinstance(document, dict):
        die(f"ERROR {path}: top level must be an object")
    return document


def die(message: str) -> None:
    """输入错误统一 exit 2：CI 要能把"没有结论"和"有回归"分开。"""
    print(message, file=sys.stderr)
    raise SystemExit(EXIT_INPUT)


def not_comparable(message: str) -> None:
    """不可比统一 exit 3：这是"这台机器上没有结论"，不是通过也不是回归。"""
    print(message, file=sys.stderr)
    raise SystemExit(EXIT_NOT_COMPARABLE)


def extract_workloads(document: dict, path: pathlib.Path) -> dict:
    workloads = document.get("workloads")
    if not isinstance(workloads, dict) or not workloads:
        die(f'ERROR {path}: no non-empty "workloads" object')
    for name, entry in workloads.items():
        if not isinstance(entry, dict):
            die(f"ERROR {path}: workload '{name}' is not an object")
    return workloads


def number_of(entry: dict, key: str):
    """取一个非负整数指标；缺失或类型不对返回 None。"""
    value = entry.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if value < 0:
        return None
    return int(value)


def platform_of(document: dict) -> dict:
    platform = document.get("platform")
    return platform if isinstance(platform, dict) else {}


def normalize_fingerprint(text) -> str:
    """把 CPU 型号串规范成单空格分隔：/proc 与基线之间的空白差异不算换机器。"""
    return " ".join(str(text or "").split())


def host_fingerprint() -> tuple:
    """按 bench/runner.cc 的同一口径读本机 (arch, cpu)。

    先试 /proc/device-tree/model（ARM 板级型号），再试 /proc/cpuinfo 的
    "model name" / "Hardware"。两处都读不到就回报架构名，绝不用"未知"去
    匹配任何基线。
    """
    arch = platform.machine().lower()
    try:
        raw = pathlib.Path("/proc/device-tree/model").read_bytes()
        text = raw.split(b"\0", 1)[0].decode("utf-8", "replace")
        if normalize_fingerprint(text):
            return arch, normalize_fingerprint(text)
    except OSError:
        pass
    try:
        with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as info:
            for line in info:
                key, separator, value = line.partition(":")
                if not separator:
                    continue
                # 与 runner.cc 一致：不用 ARM 的 "Model"（它常常是 "0"）。
                if key.strip() not in ("model name", "Hardware"):
                    continue
                if normalize_fingerprint(value):
                    return arch, normalize_fingerprint(value)
    except OSError:
        pass
    return arch, f"unknown ({arch})"


def pct_text(base: int, delta: int) -> str:
    if base <= 0:
        return "(n/a)"
    return f"({delta / base * 100:+.1f}%)"


def emit(verdict: str, subject: str, detail: str) -> None:
    print(f"{verdict:<{VERDICT_WIDTH}}{subject:<{SUBJECT_WIDTH}}{detail}")


def metric_detail(base: int, current: int, delta: int, rule: str) -> str:
    return (
        f"base={base:>8d} ns  cur={current:>8d} ns  delta={delta:>+8d} ns  "
        f"{pct_text(base, delta):>11}  {rule}"
    )


# ---------------------------------------------------------------- 多份 current


def merge_current(documents: list, paths: list) -> tuple:
    """多份 current 合成一份：数值取中位数，条件字段必须一致。

    噪声大的机器上，单次运行与基线的差可能只是环境（见 GATE.md §5）。基线本身
    已经是 N 次重复的中位数，这里让当前结果用同一口径，比较才有意义。

    返回 (merged, dropped_workloads)：后者是"某一次运行没跑这个负载"的名字，
    调用方要告警——静默丢掉一半的负载再判 PASS 是最坏的失败模式。
    """
    if len(documents) == 1:
        return documents[0], []
    first = documents[0]
    merged = {
        "schema": first.get("schema", 1),
        "generated_at": first.get("generated_at", ""),
        "tool": first.get("tool", "keel-bench-runner"),
        "platform": dict(platform_of(first)),
        "workloads": {},
        "note": f"median over {len(documents)} runs: " + ", ".join(str(p) for p in paths),
    }
    merged["platform"]["generated_from"] = [str(path) for path in paths]

    names_of_all = []
    for document in documents:
        for name in document.get("workloads", {}):
            if name not in names_of_all:
                names_of_all.append(name)
    # 只保留所有文件都有的负载；缺的那次没有样本，不能用别次的数顶替。
    names = [name for name in names_of_all
             if all(name in document.get("workloads", {}) for document in documents)]
    dropped = [name for name in names_of_all if name not in names]

    for name in names:
        entries = [document["workloads"][name] for document in documents]
        merged_entry = dict(entries[0])
        merged_entry.pop("per_round", None)
        keys = set()
        for entry in entries:
            keys.update(entry.keys())
        for key in keys:
            values = [number_of(entry, key) for entry in entries]
            values = [value for value in values if value is not None]
            if len(values) != len(entries):
                continue
            if key == "torn":
                merged_entry[key] = max(values)  # 任何一次撕裂都算撕裂
            else:
                merged_entry[key] = int(statistics.median(values))
        merged["workloads"][name] = merged_entry
    return merged, dropped


def series_of(name: str, key: str, documents: list, cur_entry: dict) -> tuple:
    """趋势检测的输入序列。

    多份 current：用每次运行自己的中位数（3 次运行 -> 3 个点）。判的是"这几分钟
    里机器/代码是不是一次比一次慢"，这正是 3 次重复协议要回答的问题；把 15 个
    轮内样本串起来会被轮内噪声淹掉。

    单份 current：用 per_round 的轮间序列（运行内漂移）。

    返回 (values, 说明)。
    """
    if len(documents) > 1:
        values = []
        for document in documents:
            value = number_of(document.get("workloads", {}).get(name, {}), key)
            if value is None:
                return [], ""
            values.append(value)
        if len(values) >= 3:
            return values, f"across {len(values)} runs"
        return [], ""

    rounds = cur_entry.get("per_round")
    if not isinstance(rounds, list) or len(rounds) < 2:
        return [], ""
    values = []
    for item in rounds:
        value = number_of(item, key) if isinstance(item, dict) else None
        if value is None:
            return [], ""
        values.append(value)
    return values, f"over {len(values)} rounds"


def pooled_series(name: str, key: str, documents: list) -> tuple:
    """把多次运行的 per_round 按时间顺序串起来（3 次 x 5 轮 = 15 个点）。

    跨运行中位数（series_of）会把轮内漂移平均掉；这条序列用来补查"运行内部
    一轮比一轮慢"的漂移，只在结果判 FAIL 且跨运行趋势看不出来时才打印。
    """
    pooled = []
    for document in documents:
        rounds = document.get("workloads", {}).get(name, {}).get("per_round")
        if not isinstance(rounds, list) or len(rounds) < 2:
            pooled = []
            break
        for item in rounds:
            value = number_of(item, key) if isinstance(item, dict) else None
            if value is None:
                pooled = []
                break
            pooled.append(value)
        if not pooled:
            break
    if len(pooled) >= 3:
        label = f"over {len(pooled)} rounds"
        if len(documents) > 1:
            label += f" across {len(documents)} runs"
        return pooled, label
    return [], ""


def run_series(documents: list, name: str, key: str) -> list:
    """每次运行自己的顶层指标值（不是 per_round 明细）。

    多次重复的意义就在这里：判的是中位数，但"3 次里几次超限"比中位数更能说明
    一条 FAIL 是真回归还是碰上一次坏运行。
    """
    values = []
    for document in documents:
        value = number_of(document.get("workloads", {}).get(name, {}), key)
        if value is None:
            return []
        values.append(value)
    return values


def check_run_consistency(documents: list, paths: list, counters: dict) -> None:
    """多次重复必须来自同一台机器、同一份构建、同样的轮数。

    把不同机器的 3 次运行取中位数，得到的数字没有解释力；这种输入要显式告警，
    而不是安静地算下去。
    """
    if len(documents) < 2:
        return
    for key, label in (
        ("arch", "arch"),
        ("cpu", "CPU"),
        ("compiler", "compiler"),
        ("build", "build"),
        ("rounds", "rounds"),
    ):
        values = [str(platform_of(document).get(key, "?")) for document in documents]
        if len(set(values)) <= 1:
            continue
        pairs = ", ".join(f"{path.name}={value}" for path, value in zip(paths, values))
        emit("WARN", "current", f"runs disagree on {label}: {pairs}: the median mixes runs "
                                "that are not directly comparable")
        counters["warnings"] += 1


# ---------------------------------------------------------------- 趋势


def least_squares(values: list):
    """对 (i, values[i]) 做最小二乘直线拟合，返回 (slope, intercept, r2)。"""
    count = len(values)
    if count < 2:
        return None
    mean_x = (count - 1) / 2.0
    mean_y = sum(values) / count
    sxx = sum((x - mean_x) ** 2 for x in range(count))
    if sxx <= 0:
        return None
    sxy = sum((x - mean_x) * (y - mean_y) for x, y in enumerate(values))
    slope = sxy / sxx
    intercept = mean_y - slope * mean_x
    ss_tot = sum((y - mean_y) ** 2 for y in values)
    ss_res = sum((y - (intercept + slope * x)) ** 2 for x, y in enumerate(values))
    if ss_tot <= 0:
        r2 = 1.0  # 所有点相同：完美拟合，斜率为 0
    else:
        r2 = max(0.0, 1.0 - ss_res / ss_tot)
    return slope, intercept, r2


def classify_trend(values: list):
    """把"单调恶化"和"随机波动"分开。

    最小二乘斜率回答"每步涨多少"，R2 回答"这条线解释了多少变化"。
    单次跳高（一次调度）会让极差和斜率都很大，但 R2 很低；真正的漂移（频率
    下降、内存泄漏、读者被逐轮推迟）则是点贴着线走，R2 接近 1。
    """
    fit = least_squares(values)
    if fit is None:
        return None
    slope, _intercept, r2 = fit
    count = len(values)
    mean = sum(values) / count
    total = slope * (count - 1)
    relative = total / mean if mean else 0.0
    if mean <= 0:
        return None
    if slope > 0 and r2 >= TREND_R2_STRONG and relative >= TREND_MIN_RISE:
        kind = "rising"  # 单调恶化：每一轮都比上一轮高，且总涨幅可观
    elif slope < 0 and r2 >= TREND_R2_STRONG and -relative >= TREND_MIN_RISE:
        kind = "falling"  # 单调变快：通常是预热/C-state 退出，不是回归
    elif r2 >= TREND_R2_STRONG:
        kind = "stable"  # 有明确的线，但幅度太小，不值得提
    else:
        kind = "noisy"  # 没有可辨识的趋势：散点主导
    return {
        "kind": kind,
        "slope": slope,
        "r2": r2,
        "total_ns": total,
        "relative": relative,
        "n": count,
    }


def trend_detail(trend: dict, series_label: str) -> str:
    return (
        f"{series_label}: slope {trend['slope']:+.2f} ns/step, "
        f"total {trend['total_ns']:+.0f} ns ({trend['relative'] * 100:+.1f}%), "
        f"R2={trend['r2']:.2f}"
    )


# ---------------------------------------------------------------- 标定阈值


def calibrated_spec(base_entry: dict, key: str):
    """从基线读标定结果。返回 dict：gated / limit_pct / limit_ns / reason / source。"""
    block = base_entry.get("gating")
    if isinstance(block, dict):
        label = key.replace("_ns", "")
        item = block.get(label)
        if not isinstance(item, dict):
            item = block.get(key)
        if isinstance(item, dict):
            if item.get("gated") is False:
                return {
                    "gated": False,
                    "reason": str(item.get("reason", "calibrated as not gateable")),
                    "source": "calibrated",
                }
            limit_pct = item.get("limit_pct")
            limit_ns = item.get("limit_ns")
            if isinstance(limit_pct, (int, float)) and not isinstance(limit_pct, bool):
                return {
                    "gated": True,
                    "limit_pct": float(limit_pct),
                    "limit_ns": int(limit_ns) if isinstance(limit_ns, (int, float)) else 0,
                    "source": "calibrated",
                }
    return {"gated": True, "limit_pct": None, "limit_ns": None, "source": "legacy"}


def judge(base: int, current: int, spec: dict) -> tuple:
    """标定基线的阈值：max(limit_pct% x baseline, limit_ns)。"""
    delta = current - base
    relative = base * spec["limit_pct"] / 100.0
    limit = max(relative, float(spec["limit_ns"]))
    rule = (
        f"limit +{limit:.0f} ns (max of +{spec['limit_pct']:.0f}% = {relative:.0f} ns "
        f"and calibrated floor {spec['limit_ns']} ns)"
    )
    return delta <= limit, rule


def judge_legacy(base: int, current: int, rel_limit: float, args) -> tuple:
    delta = current - base
    if base < args.small_ns:
        rule = f"limit +{args.abs_tol_ns} ns (absolute, base < {args.small_ns} ns)"
        return delta <= args.abs_tol_ns, rule
    rule = f"limit +{rel_limit * 100:.0f}% (relative)"
    return delta <= base * rel_limit, rule


def value_ok(base: int, value: int, spec: dict, rel_limit: float, args) -> bool:
    """同一个阈值作用在**单次重复**的值上，供"几次重复里几次超限"使用。"""
    if spec["source"] == "calibrated":
        return judge(base, value, spec)[0]
    return judge_legacy(base, value, rel_limit, args)[0]


def emit_runs(subject: str, per_run: list, median) -> None:
    """多次重复时把每次的值摆出来：判的是中位数，但分布决定它值不值得信。"""
    if not per_run or median is None:
        return
    low, high = min(per_run), max(per_run)
    span = f"{high / low:.2f}x" if low > 0 else "n/a"
    emit(
        "INFO",
        f"{subject}.runs",
        f"{len(per_run)} runs: " + "/".join(str(value) for value in per_run)
        + f" ns (median {median} ns, range {span})",
    )


def check_conditions(name: str, base_entry: dict, cur_entry: dict) -> list:
    """条件漂移：同一个负载名但定义变了，比较无意义。"""
    problems = []
    for field in CONDITION_FIELDS:
        base_value = base_entry.get(field)
        cur_value = cur_entry.get(field)
        if base_value is None or cur_value is None:
            continue
        if base_value != cur_value:
            problems.append(f"{field} {base_value} -> {cur_value}")
    if not problems:
        return []
    return [
        (
            "WARN",
            name,
            "conditions differ: "
            + ", ".join(problems)
            + " (these are not the same workload; re-baseline instead)",
        )
    ]


def metric_spread(entry: dict, key: str):
    """某个指标在本次运行里的轮间极差 (min, max, max/min)。"""
    rounds = entry.get("per_round")
    if not isinstance(rounds, list) or len(rounds) < 2:
        return None
    values = [number_of(item, key) for item in rounds if isinstance(item, dict)]
    values = [value for value in values if value is not None]
    if len(values) < 2:
        return None
    low, high = min(values), max(values)
    if low <= 0:
        return low, high, float("inf")
    return low, high, high / low


def calibrated_noise(base_entry: dict, key: str):
    """基线里记录的、10 次重复测出的最坏自然波动 (ns, pct)。"""
    block = base_entry.get("repeatability")
    if not isinstance(block, dict):
        return None
    item = block.get(key)
    if not isinstance(item, dict):
        return None
    worst_ns = item.get("worst_delta_ns")
    worst_pct = item.get("worst_delta_pct")
    if not isinstance(worst_ns, (int, float)):
        return None
    return int(worst_ns), worst_pct


def check_workload(name, base_entry, cur_entry, documents, args, counters, gated_metrics,
                   platform_ok=True, base_cpu="unknown"):
    counters["checks"] += 1
    failed_metrics = []

    for verdict_line in check_conditions(name, base_entry, cur_entry):
        emit(*verdict_line)
        counters["warnings"] += 1

    for key, label, rel_limit in gated_metrics:
        subject = f"{name}.{label}"
        base = number_of(base_entry, key)
        current = number_of(cur_entry, key)
        spec = calibrated_spec(base_entry, key)
        per_run = run_series(documents, name, key) if len(documents) > 1 else []

        if base is None:
            emit("WARN", subject, f"baseline has no {key}; not gated")
            counters["warnings"] += 1
            continue
        if not platform_ok:
            counters["skipped"] += 1
            counters["skipped_subjects"].append(subject)
            detail = (
                f"not gated: the baseline was calibrated on {base_cpu}, these thresholds do not "
                "apply here (re-baseline on this machine)"
            )
            if current is None:
                emit("INFO", subject, detail)
            else:
                emit("INFO", subject, metric_detail(base, current, current - base, detail))
            emit_runs(subject, per_run, current)
            continue
        if not spec["gated"]:
            counters["skipped"] += 1
            counters["skipped_subjects"].append(subject)
            if current is None:
                emit("INFO", subject, f"not gated on this machine: {spec['reason']}")
            else:
                emit(
                    "INFO",
                    subject,
                    metric_detail(
                        base, current, current - base,
                        "not gated on this machine: " + spec["reason"],
                    ),
                )
            emit_runs(subject, per_run, current)
            continue
        if current is None:
            emit("FAIL", subject, f"current result has no {key}")
            counters["failures"] += 1
            continue
        if current <= 0:
            emit("FAIL", subject, f"current {key}=0 is not a usable measurement")
            counters["failures"] += 1
            continue

        counters["gated"] += 1
        delta = current - base
        if spec["source"] == "calibrated":
            ok, rule = judge(base, current, spec)
        else:
            ok, rule = judge_legacy(base, current, rel_limit, args)

        if delta < 0:
            emit("IMPROVED", subject, metric_detail(base, current, delta, "improvement, not gated"))
            counters["improved"] += 1
        elif ok:
            emit("PASS", subject, metric_detail(base, current, delta, rule))
        else:
            emit("FAIL", subject, metric_detail(base, current, delta, rule))
            counters["failures"] += 1
            failed_metrics.append((key, label, delta, rel_limit, per_run))
        emit_runs(subject, per_run, current)

    for key, label in REPORT_METRICS:
        base = number_of(base_entry, key)
        current = number_of(cur_entry, key)
        if base is None or current is None:
            continue
        delta = current - base
        emit("INFO", f"{name}.{label}", metric_detail(base, current, delta, "not gated"))

    # 趋势：轮间（或跨运行）序列的最小二乘拟合。FAIL 时用它区分"真漂移"和"噪声"。
    trends = {}
    for key, label, _rel in gated_metrics:
        values, series_label = series_of(name, key, documents, cur_entry)
        trend = classify_trend(values) if values else None
        trends[key] = trend
        if trend is None or trend["kind"] == "stable":
            continue
        if trend["kind"] == "rising":
            emit(
                "WARN",
                f"{name}.{label}.trend",
                trend_detail(trend, series_label)
                + ": monotonic rise, this is a drift rather than a one-off spike",
            )
            counters["warnings"] += 1
            counters["trends"] += 1
        elif trend["kind"] == "falling":
            emit(
                "INFO",
                f"{name}.{label}.trend",
                trend_detail(trend, series_label) + ": monotonic fall (warm-up or frequency ramp)",
            )
        else:
            emit(
                "INFO",
                f"{name}.{label}.trend",
                trend_detail(trend, series_label) + ": no trend, scatter dominates",
            )

    torn = number_of(cur_entry, "torn")
    if torn:
        emit("WARN", name, f"torn={torn}: readers observed a torn frame (correctness signal)")
        counters["warnings"] += 1

    samples = number_of(cur_entry, "samples_per_round")
    if samples == 0:
        emit("FAIL", name, "samples_per_round=0: the workload produced no latency samples")
        counters["failures"] += 1

    spread = metric_spread(cur_entry, "p99_ns")
    if spread is not None:
        low, high, ratio = spread
        emit("INFO", f"{name}.spread", f"round-to-round p99 {low}..{high} ns ({ratio:.2f}x)")

    # 判读 FAIL。证据从强到弱：
    #   1) 序列单调恶化（线性拟合 R2 高）      -> 真回归
    #   2) 每一次重复都单独超限                -> 真回归
    #   3) 恶化量 <= 基线标定的自然波动        -> 可能是噪声
    #   4) 恶化量 <= 这几次重复自己的极差      -> 可能是噪声
    #   5) 恶化量 <= 本次运行内部轮间极差      -> 可能是噪声
    for key, label, delta, rel_limit, per_run in failed_metrics:
        # 重新取 base/spec：上面的循环变量在退出后指向最后一个指标，不能复用。
        base = number_of(base_entry, key)
        spec = calibrated_spec(base_entry, key)
        if base is None:
            continue
        trend = trends.get(key)
        if trend is not None and trend["kind"] == "rising":
            emit(
                "WARN",
                f"{name}.{label}.verdict",
                f"delta {delta:+d} ns comes with a monotonic rise "
                f"(R2={trend['r2']:.2f}): treat the FAIL as a real slowdown",
            )
            counters["warnings"] += 1
            continue
        if len(documents) > 1:
            # 跨运行中位数可能把轮内漂移平均掉，再查一遍串联的轮序列。
            values, series_label = pooled_series(name, key, documents)
            pooled = classify_trend(values) if values else None
            if pooled is not None and pooled["kind"] == "rising":
                emit(
                    "WARN",
                    f"{name}.{label}.verdict",
                    trend_detail(pooled, series_label)
                    + ": monotonic rise inside the repeats, the FAIL is a drift rather than "
                    "a one-off spike",
                )
                counters["warnings"] += 1
                continue
        if per_run:
            over = [
                value for value in per_run
                if not value_ok(base, value, spec, rel_limit, args)
            ]
            if len(over) == len(per_run):
                emit(
                    "INFO",
                    f"{name}.{label}.repro",
                    f"all {len(per_run)} runs individually exceed the limit: the slowdown "
                    "reproduces, not a one-off bad run",
                )
                continue
            if over:
                emit(
                    "WARN",
                    f"{name}.{label}.repro",
                    f"only {len(over)} of {len(per_run)} runs exceed the limit on their own: "
                    "the median FAIL may rest on one bad run, re-run before calling it a "
                    "regression",
                )
                counters["warnings"] += 1
                continue
        noise = calibrated_noise(base_entry, key)
        if noise is not None and 0 <= delta <= noise[0]:
            emit(
                "WARN",
                f"{name}.{label}.noise",
                f"delta {delta:+d} ns is inside the calibrated natural variation "
                f"({noise[0]} ns / {noise[1]:.0f}% worst case over the baseline repeats): "
                "the FAIL may be noise, re-run before calling it a regression",
            )
            counters["warnings"] += 1
            continue
        if per_run:
            low, high = min(per_run), max(per_run)
            if delta <= high - low:
                emit(
                    "WARN",
                    f"{name}.{label}.runspread",
                    f"delta {delta:+d} ns is inside the run-to-run spread {low}..{high} ns of "
                    f"these {len(per_run)} repeats: the FAIL may be noise",
                )
                counters["warnings"] += 1
                continue
        own = metric_spread(cur_entry, key)
        if own is None:
            continue
        low, high, _ = own
        if delta <= high - low:
            emit(
                "WARN",
                f"{name}.{label}.spread",
                f"delta {delta:+d} ns is inside this run's own round-to-round spread "
                f"{low}..{high} ns: the FAIL may be noise",
            )
            counters["warnings"] += 1


def compare_platform(baseline: dict, current: dict, counters: dict) -> bool:
    """比对平台指纹。返回 False 表示"基线不是这台机器上标定的"。

    阈值是按机器标定的（同一份二进制在 jetson 上 p99 波动 17%，在 x86 的共享
    机器上是 1254%），所以**换了 CPU 还照判就是拿别人的尺子量自己**。这台机器
    与基线不同时，后面会把门禁指标降级为 INFO：不是"通过"，而是"这台机器上
    没有可比基线"，GATE.md 要求重打。
    """
    base_platform = platform_of(baseline)
    cur_platform = platform_of(current)
    same_machine = True
    for key, label in (
        ("cpu", "CPU"),
        ("compiler", "compiler"),
        ("build", "build"),
        ("priority", "thread priority"),
        ("pinned", "affinity mode"),
    ):
        base_value = base_platform.get(key)
        cur_value = cur_platform.get(key)
        if base_value is None or cur_value is None:
            continue
        if base_value != cur_value:
            if key == "cpu":
                same_machine = False
            emit(
                "WARN",
                "platform",
                f"{label} {base_value} -> {cur_value} (baseline may be stale)",
            )
            counters["warnings"] += 1

    base_rounds = base_platform.get("rounds")
    cur_rounds = cur_platform.get("rounds")
    if isinstance(base_rounds, int) and isinstance(cur_rounds, int) and base_rounds != cur_rounds:
        emit(
            "WARN",
            "platform",
            f"rounds {base_rounds} -> {cur_rounds}: medians over different round counts are "
            "not directly comparable",
        )
        counters["warnings"] += 1

    # 基线是被标定过的（有 gating 块）时，顺手核对一下"同一台机器"的指纹。
    for key, label in (("kernel", "kernel"), ("clocksource", "clocksource")):
        base_value = base_platform.get(key)
        cur_value = cur_platform.get(key)
        if base_value and cur_value and base_value != cur_value:
            emit("WARN", "platform", f"{label} {base_value} -> {cur_value}")
            counters["warnings"] += 1
    return same_machine


def bench_dir_of() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parent.parent / "bench"


def baseline_catalog(bench_dir: pathlib.Path) -> list:
    """列出所有候选基线：(path, arch, cpu, schema, error)。

    读不动的文件也列出来（error 非空），否则"没有匹配"时看不到它。
    """
    rows = []
    for path in sorted(bench_dir.glob("baseline*.json")):
        if not path.is_file():
            continue
        try:
            document = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            rows.append((path, "", "", 0, str(exc)))
            continue
        if not isinstance(document, dict):
            rows.append((path, "", "", 0, "top level is not an object"))
            continue
        info = platform_of(document)
        rows.append((
            path,
            normalize_fingerprint(info.get("arch", "")).lower(),
            normalize_fingerprint(info.get("cpu", "")),
            document.get("schema", 1) if isinstance(document.get("schema", 1), int) else 1,
            "",
        ))
    return rows


def describe_baseline_catalog(bench_dir: pathlib.Path, arch: str, cpu: str) -> str:
    """没有匹配时把"本机是谁、仓库里有什么"完整写进日志。"""
    lines = [f"host: {arch} / {cpu}"]
    rows = baseline_catalog(bench_dir)
    if not rows:
        lines.append(f"available baselines: none in {bench_dir}")
        return "\n".join(lines)
    lines.append("available baselines:")
    for path, file_arch, file_cpu, schema, error in rows:
        if error:
            lines.append(f"  {path.name}: unreadable ({error})")
        else:
            lines.append(
                f"  {path.name}: arch={file_arch or '?'} cpu={file_cpu or '?'} schema={schema}"
            )
    lines.append(
        "a baseline is only comparable on the CPU it was calibrated on; "
        "re-baseline with bench/calibrate.py instead of borrowing another machine's numbers"
    )
    return "\n".join(lines)


def select_baseline(arch: str, cpu: str, bench_dir: pathlib.Path = None):
    """按 arch + CPU 指纹挑基线；挑不到返回 None。

    这是对旧 `--baseline auto`（只按 arch 挑）的修正：Jetson 与 RK3588 都是
    aarch64，只按 arch 挑会把 Jetson 的阈值套到 RK3588 上，然后用
    `coverage: 0 of 6` 假装通过。CPU 串必须一致，否则宁可不判。

    多个文件同时匹配（历史 baseline.json + baseline-<arch>.json）时优先
    规范化文件名，其次 schema 更高者。只按文件名挑会挑回旧的 schema 1。
    """
    bench_dir = bench_dir or bench_dir_of()
    arch = normalize_fingerprint(arch).lower()
    cpu = normalize_fingerprint(cpu)
    if not arch or not cpu or cpu.startswith("unknown"):
        return None
    matches = []
    for path, file_arch, file_cpu, schema, error in baseline_catalog(bench_dir):
        if error or file_arch != arch or file_cpu != cpu:
            continue
        canonical = path.name == f"baseline-{arch}.json"
        matches.append((canonical, schema, path.name, path))
    if not matches:
        return None
    # canonical 优先，其次 schema 更高；仍并列时取文件名字典序最后一个（稳定即可）。
    return max(matches)[3]


def resolve_baseline(arg: str, current: dict) -> pathlib.Path:
    """--baseline auto：按当前结果的 arch + CPU 指纹挑基线。

    挑不到时 exit 3（不可比），不再退回"按 arch 随便挑一个"。这正是
    rk3588 空判的根因：借来的基线让 coverage 变成 0，而旧代码返回 0。
    """
    if arg.lower() != "auto":
        return pathlib.Path(arg)
    info = platform_of(current)
    arch = normalize_fingerprint(info.get("arch", "")).lower()
    cpu = normalize_fingerprint(info.get("cpu", ""))
    bench_dir = bench_dir_of()
    path = select_baseline(arch, cpu, bench_dir)
    if path is None:
        detail = describe_baseline_catalog(bench_dir, arch, cpu)
        not_comparable("ERROR --baseline auto: no calibrated baseline for this machine\n"
                       + detail)
    return path


def run_repeats(args) -> tuple:
    """--runner：由门禁自己连跑 N 次，每次都写到独立的 JSON。

    为什么不直接判一次：同一份二进制在共享机器上的单次 p99 可以差几倍
    （GATE.md §3.1），一次运行判出来的是"今天别人在不在编译"。跑 3 次取中位
    数和基线本身的口径一致（基线也是 M 次重复的中位数）。

    返回 (paths, outdir)。原始 JSON / 日志留在 outdir 里，便于事后判读。
    """
    runner = pathlib.Path(args.runner)
    if not runner.is_file():
        die(f"ERROR --runner not found: {runner}")
    outdir = pathlib.Path(args.keep_runs) if args.keep_runs else pathlib.Path(
        tempfile.mkdtemp(prefix="keel-gate-")
    )
    outdir.mkdir(parents=True, exist_ok=True)
    paths = []
    for index in range(args.repeats):
        out_path = outdir / f"run{index + 1:02d}.json"
        log_path = outdir / f"run{index + 1:02d}.log"
        command = [str(runner), "--out", str(out_path), "--rounds", str(args.rounds)]
        if args.build_label:
            command += ["--build-label", args.build_label]
        with open(log_path, "w", encoding="utf-8", errors="replace") as log:
            completed = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=False)
        if completed.returncode != 0 or not out_path.is_file():
            die(
                f"ERROR runner failed on repeat {index + 1}/{args.repeats} "
                f"(exit {completed.returncode}); see {log_path}"
            )
        print(f"measure : repeat {index + 1}/{args.repeats} -> {out_path}")
        paths.append(out_path)
    return paths, outdir


def parse_args(argv) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Fail when bench/runner results regress against a committed baseline.",
    )
    parser.add_argument(
        "--baseline",
        help="committed baseline JSON, or 'auto' to pick bench/baseline-<arch>.json",
    )
    parser.add_argument(
        "--select-baseline",
        action="store_true",
        help="print 'arch<TAB>cpu<TAB>baseline-path' for this host and exit "
             "(exit 3 when no baseline was calibrated for this CPU)",
    )
    parser.add_argument(
        "--current",
        nargs="+",
        help="current runner JSON; more than one is judged on their median "
             "(give 3 for the recommended protocol)",
    )
    parser.add_argument(
        "--runner",
        help="bench/runner binary to execute instead of --current: runs it --repeats times",
    )
    parser.add_argument(
        "--repeats",
        type=int,
        default=3,
        help="repeats when using --runner (default 3; 1 undoes the noise protection)",
    )
    parser.add_argument(
        "--rounds",
        type=int,
        default=5,
        help="rounds per repeat passed to the runner (default 5, must match the baseline)",
    )
    parser.add_argument(
        "--keep-runs",
        help="directory for the raw JSON/logs produced by --runner (default: a temp dir)",
    )
    parser.add_argument(
        "--build-label",
        help="--build-label passed through to the runner (must match the baseline)",
    )
    parser.add_argument(
        "--p99-rel",
        type=float,
        default=P99_REL_LIMIT,
        help=f"p99 relative limit for legacy baselines (default {P99_REL_LIMIT})",
    )
    parser.add_argument(
        "--p50-rel",
        type=float,
        default=P50_REL_LIMIT,
        help=f"p50 relative limit for legacy baselines (default {P50_REL_LIMIT})",
    )
    parser.add_argument(
        "--small-ns",
        type=int,
        default=SMALL_METRIC_NS,
        help=f"legacy: baselines below this use the absolute threshold (default {SMALL_METRIC_NS})",
    )
    parser.add_argument(
        "--abs-tol-ns",
        type=int,
        default=ABS_TOLERANCE_NS,
        help=f"legacy absolute tolerance for small metrics (default {ABS_TOLERANCE_NS})",
    )
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)

    if args.select_baseline:
        arch, cpu = host_fingerprint()
        path = select_baseline(arch, cpu)
        if path is None:
            print(f"{arch}\t{cpu}\t")
            print(describe_baseline_catalog(bench_dir_of(), arch, cpu), file=sys.stderr)
            return EXIT_NOT_COMPARABLE
        print(f"{arch}\t{cpu}\t{path}")
        return EXIT_OK

    if not args.baseline:
        die("ERROR --baseline is required (or pass --select-baseline)")
    # 阈值可调只是为了本地试算；CI 必须用基线里标定的值，GATE.md 里写的就是默认值。
    gated_metrics = (
        ("p50_ns", "p50", args.p50_rel),
        ("p99_ns", "p99", args.p99_rel),
    )

    if args.runner and args.current:
        die("ERROR pass either --current or --runner, not both")
    if not args.runner and not args.current:
        die("ERROR pass --current FILE... or --runner PATH")
    if args.repeats < 1:
        die("ERROR --repeats must be >= 1")
    if args.rounds < 1:
        die("ERROR --rounds must be >= 1")

    run_dir = None
    if args.runner:
        current_paths, run_dir = run_repeats(args)
        print("")
    else:
        current_paths = [pathlib.Path(item) for item in args.current]
    documents = [load_json(path) for path in current_paths]
    merged, dropped = merge_current(documents, current_paths)
    baseline_path = resolve_baseline(args.baseline, merged)
    baseline = load_json(baseline_path)
    cur_workloads = extract_workloads(merged, current_paths[0])
    base_workloads = extract_workloads(baseline, baseline_path)

    counters = {
        "checks": 0,
        "failures": 0,
        "improved": 0,
        "warnings": 0,
        "gated": 0,
        "skipped": 0,
        "trends": 0,
        "skipped_subjects": [],
    }

    base_platform = platform_of(baseline)
    cur_platform = platform_of(merged)
    source_hash = base_platform.get("snapshot_sha256")
    print(
        f"baseline: {baseline_path}  ({base_platform.get('rounds', '?')} rounds, "
        f"{base_platform.get('repeats', '?')} repeat(s), "
        f"{base_platform.get('arch', '?')}"
        + (f", source {str(source_hash)[:12]}" if source_hash else "")
        + ")"
    )
    if len(current_paths) == 1:
        print(f"current : {current_paths[0]}  ({cur_platform.get('rounds', '?')} rounds)")
    else:
        print(f"current : median of {len(current_paths)} runs  ({cur_platform.get('rounds', '?')} "
              f"rounds each)")
        for path in current_paths:
            print(f"          {path}")
    if run_dir is not None:
        print(f"raw     : {run_dir}  (JSON + runner log per repeat)")
    print(
        f"rules   : thresholds are calibrated per machine (bench/calibrate.py); "
        f"legacy fallback p99 > +{args.p99_rel * 100:.0f}%, p50 > +{args.p50_rel * 100:.0f}%; "
        "metrics marked not-gateable in the baseline are reported only"
    )
    print("")

    if dropped:
        emit(
            "WARN",
            "current",
            f"workload(s) missing from at least one repeat: {', '.join(dropped)} "
            "(dropped from the comparison; a partial run must not look like a PASS)",
        )
        counters["warnings"] += 1
    check_run_consistency(documents, current_paths, counters)
    platform_ok = compare_platform(baseline, merged, counters)
    base_cpu = str(base_platform.get("cpu", "unknown"))

    for name in base_workloads:
        if name not in cur_workloads:
            emit(
                "FAIL",
                name,
                "missing from current result (baseline has it; do not delete benchmarks)",
            )
            counters["failures"] += 1
            continue
        check_workload(
            name, base_workloads[name], cur_workloads[name], documents, args, counters,
            gated_metrics, platform_ok, base_cpu,
        )

    for name in cur_workloads:
        if name not in base_workloads:
            emit("INFO", name, "new workload, not in baseline (nothing to compare)")

    total_metrics = counters["gated"] + counters["skipped"]
    if total_metrics:
        detail = (
            f"coverage: {counters['gated']} of {total_metrics} gated metric(s) judged"
        )
        if counters["skipped_subjects"]:
            detail += "; not gateable on this machine: " + ", ".join(counters["skipped_subjects"])
        emit("INFO", "gate", detail)
    if total_metrics and counters["gated"] == 0:
        emit(
            "WARN",
            "gate",
            "no metric was judged on this machine: either the baseline marks it not gateable "
            "(GATE.md §0.2) or it was calibrated on another machine (§6.4). The gate cannot "
            "fail on a regression here",
        )
        counters["warnings"] += 1

    print("")
    summary = (
        f"{counters['checks']} workload(s) checked, "
        f"{counters['failures']} regression(s), {counters['improved']} improvement(s), "
        f"{counters['warnings']} warning(s)"
    )
    if counters["failures"]:
        print(f"FAIL  {summary}")
        return EXIT_REGRESSION
    if counters["gated"] == 0:
        # 0 个指标被判 = 没有判决力。旧版本在这里打印 PASS 并返回 0，rk3588 /
        # ubuntu-latest 的"性能通过"就是这么来的。空判必须显式化。
        print(
            f"NOT COMPARABLE  {summary}; 0 of {total_metrics} gated metric(s) judged "
            "(no regression can be detected on this machine)"
        )
        return EXIT_NOT_COMPARABLE
    print(f"PASS  {summary}")
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
