#!/usr/bin/env python3
"""重复性标定：同一份二进制在同一台机器上连跑 N 次，量化每个指标的**自然波动**，
并据此生成可提交的基线（含"这个指标到底能不能做门禁"的结论）。

为什么需要它：`bench/GATE.md` 最早的阈值（p99 15% / p50 10%）是拍出来的。
同一个仓库、同一份二进制，在 Linux 共享机器上连跑 10 次，p99 的极差可以是
几倍——那个"回归"其实是环境。门禁阈值必须**大于同一份二进制自己的波动**，
否则它拦住的不是退化，而是今天别的进程在不在编译。

本脚本把这件事变成可复现的测量：

  1. 连跑 N 次 `bench/runner`，每次前后记环境快照（loadavg / PSI / 频率 / 占用
     进程），原始 JSON 与日志全部留档；
  2. 每个指标（p50/p90/p99/p99.9/max/抖动）给出中位、极差、最坏相对差；
  3. 按 GATE.md 的规则给每个指标下"能不能做门禁"的结论并算出阈值；
  4. 需要时直接写出 baseline 文件（顶层数值 = N 次重复的中位数）。

不做的事：**不挑最好那一轮，不剔除离群值**。离群值本身是环境的一部分，基线
必须能复现它，否则门禁会在最需要它的时候误报。

用法：
    python3 bench/calibrate.py --runner build/bench/runner --runs 10 --rounds 5 \
        --outdir build/bench/calib --baseline-out bench/baseline-x86.json

产物：
    OUTDIR/env.json        每次运行前后的环境快照
    OUTDIR/runNN.json      每次运行 runner 的原始输出（保留 per_round 明细）
    OUTDIR/runNN.log       每次运行的 stdout/stderr
    OUTDIR/summary.json    统计结果（机器可读）
    OUTDIR/summary.md      统计结果（人读，可直接贴进 issue）
    --baseline-out         可提交的基线文件（schema 2）

退出码：0 正常；1 有一次运行失败；2 参数/输入错误。
"""

import argparse
import hashlib
import json
import math
import os
import pathlib
import statistics
import subprocess
import sys
import time

# 门禁候选指标：runner 的顶层字段名 -> 人读名。
GATED_METRICS = (("p50_ns", "p50"), ("p99_ns", "p99"))
REPORT_METRICS = (
    ("p90_ns", "p90"),
    ("p999_ns", "p99.9"),
    ("max_ns", "max"),
    ("jitter_p50_ns", "jit p50"),
    ("jitter_p99_ns", "jit p99"),
    ("jitter_p999_ns", "jit p99.9"),
)

# 标定规则。改这些数字等于改门禁合同，必须同步 bench/GATE.md。
# 自然波动 = 10 次重复里**任意两次的最大相对差** (max-min)/min，即最坏情况下
# 同一份二进制自己就能造出的"回归"幅度。
NOISE_MARGIN = 1.25          # 阈值 = 最坏自然波动 x 1.25，留 25% 余量
MAX_GATEABLE_NOISE_PCT = 30.0  # 自然波动 > 30% 的指标不做门禁（GATE.md §3.1）
DEFAULT_LIMIT_PCT = {"p50_ns": 10.0, "p99_ns": 15.0}  # 历史阈值，作为下限
MIN_ABS_FLOOR_NS = 20        # 绝对下限：时钟粒度 + 一次上下文切换的量级

SOURCE_SUFFIXES = {".cc", ".h", ".hpp"}
SOURCE_DIRS = ("include", "src", "bench")


# ---------------------------------------------------------------- 环境快照


def read_text(path):
    try:
        return pathlib.Path(path).read_text(errors="replace").strip()
    except OSError:
        return ""


def cpu_count():
    return os.cpu_count() or 1


def cpu_freqs_khz():
    """每核当前频率（kHz）。虚拟机通常没有 cpufreq，退回 /proc/cpuinfo 的 cpu MHz。"""
    freqs = []
    for index in range(cpu_count()):
        for name in ("scaling_cur_freq", "cpuinfo_cur_freq"):
            text = read_text(f"/sys/devices/system/cpu/cpu{index}/cpufreq/{name}")
            if text.isdigit():
                freqs.append(int(text))
                break
    if freqs:
        return freqs
    for line in read_text("/proc/cpuinfo").splitlines():
        if line.startswith("cpu MHz"):
            try:
                freqs.append(int(float(line.split(":", 1)[1]) * 1000))
            except (IndexError, ValueError):
                pass
    return freqs


def psi_cpu():
    """PSI：CPU 上"至少有一个任务在等"的时间占比。比 loadavg 更能说明被抢了多少。"""
    text = read_text("/proc/pressure/cpu")
    result = {}
    for token in text.split():
        if "=" in token:
            key, value = token.split("=", 1)
            result[key] = value
    return result


def top_processes(limit=5):
    """当前吃 CPU 最多的几个进程，用来回答"跑的时候有没有别人"。"""
    try:
        completed = subprocess.run(
            ["ps", "-eo", "pcpu=,comm=", "--sort=-pcpu"],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    rows = []
    for line in completed.stdout.splitlines()[:limit]:
        parts = line.strip().split(None, 1)
        if len(parts) == 2:
            rows.append(f"{parts[0]}% {parts[1]}")
    return rows


def snapshot(tag):
    freqs = cpu_freqs_khz()
    return {
        "tag": tag,
        "unix_time": int(time.time()),
        "iso_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "loadavg": read_text("/proc/loadavg"),
        "psi_cpu": psi_cpu(),
        "freq_khz_median": int(statistics.median(freqs)) if freqs else None,
        "freq_khz_min": min(freqs) if freqs else None,
        "freq_khz_max": max(freqs) if freqs else None,
        "freq_source": (
            "cpufreq" if read_text("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq") else
            ("/proc/cpuinfo" if freqs else "unavailable")
        ),
        "top_cpu": top_processes(),
    }


def loadavg_first(field):
    text = read_text("/proc/loadavg").split()
    try:
        return float(text[field])
    except (IndexError, ValueError):
        return None


# ---------------------------------------------------------------- 身份指纹


def runner_sha256(path):
    """被测二进制的哈希——"同一份二进制"这句话的唯一硬证据。"""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def snapshot_sha256(root):
    """工作区没有 git（快照是 tar 推过去的），所以用源码内容哈希代替 commit id。

    只纳入**会被编译进被测二进制**的源文件（include/ src/ bench/ 下的 .cc/.h/
    .hpp）。这是"测的是什么代码"的准确回答：改文档、改 tools/*.py 不该让基线看
    起来换了代码，而改环的实现必须变。
    """
    digest = hashlib.sha256()
    entries = []
    for base in SOURCE_DIRS:
        directory = root / base
        if not directory.is_dir():
            continue
        for path in sorted(directory.rglob("*")):
            if not path.is_file() or path.suffix not in SOURCE_SUFFIXES:
                continue
            if "__pycache__" in path.parts:
                continue
            entries.append(path)
    for path in sorted(entries, key=lambda item: str(item.relative_to(root))):
        digest.update(str(path.relative_to(root)).replace(os.sep, "/").encode("utf-8"))
        digest.update(b"\0")
        digest.update(path.read_bytes())
        digest.update(b"\0")
    return digest.hexdigest(), len(entries)


def uname_fields():
    try:
        uname = os.uname()
        return uname.sysname, uname.release, uname.machine
    except AttributeError:  # 非 POSIX
        import platform as platform_module

        return platform_module.system(), platform_module.release(), platform_module.machine()


# ---------------------------------------------------------------- 统计


def ceil_to_step(value, step=5.0):
    return math.ceil(value / step - 1e-9) * step


def describe(values):
    """一个指标在 N 次重复里的分布。自然波动用**最坏相对差**表达。"""
    ordered = sorted(values)
    count = len(ordered)
    median = statistics.median(ordered)
    mean = statistics.fmean(ordered)
    stdev = statistics.stdev(ordered) if count > 1 else 0.0
    low, high = ordered[0], ordered[-1]
    # 去掉最好和最坏各一个之后的极差：用来区分"整体在漂"和"偶发一两次离群"。
    if count >= 4:
        trimmed_high, trimmed_low = ordered[-2], ordered[1]
    else:
        trimmed_high, trimmed_low = high, low
    return {
        "n": count,
        "min": low,
        "max": high,
        "median": median,
        "mean": round(mean, 3),
        "stdev": round(stdev, 3),
        "cv_pct": round(stdev / mean * 100.0, 2) if mean else None,
        "worst_delta_pct": round((high - low) / low * 100.0, 2) if low else None,
        "worst_delta_ns": high - low,
        "trimmed_delta_pct": round((trimmed_high - trimmed_low) / trimmed_low * 100.0, 2)
        if trimmed_low
        else None,
        "max_over_median_pct": round((high - median) / median * 100.0, 2) if median else None,
        "values": values,
    }


def decide_gating(stats, key):
    """一个指标能不能做门禁 + 阈值多少。

    规则（与 GATE.md §3 一致）：
      阈值 = max(历史下限, 最坏自然波动 x 1.25)，两个门槛同时要满足才做门禁：
        a) 自然波动 <= 30%（否则同一份二进制自己就能造出 30% 的"回归"）；
        b) 算出的阈值 < 30%（否则这条门禁比真实退化的量级还宽，等于测不到）。
    任何一个不满足 -> 不做门禁，并在基线里写明原因。
    """
    label = key.replace("_ns", "")
    if stats["min"] <= 0:
        return {
            "gated": False,
            "reason": f"{label} baseline minimum is 0 ns: the value is below the clock "
            "resolution, a percentage threshold is meaningless",
        }
    worst_pct = (stats["max"] - stats["min"]) / stats["min"] * 100.0
    worst_ns = stats["max"] - stats["min"]
    required_pct = ceil_to_step(worst_pct * NOISE_MARGIN)
    limit_pct = max(required_pct, DEFAULT_LIMIT_PCT[key])
    limit_ns = max(int(math.ceil(worst_ns * NOISE_MARGIN)), MIN_ABS_FLOOR_NS)

    # N 次重复落在同一个数上：这不是"稳定"，更可能是读数被时钟步进量化了。
    # RK3588 的 CLOCK_MONOTONIC 步进 291 ns，W1 的 p50 永远报 292、W3 的 p50 永远
    # 报 1167（4 个步进）——波动 0%，但一个步进就可能是 +100%，百分比阈值在这里
    # 既看不见小退化，又会把一次跳档判成巨大回归。宁可明确写"不做门禁"。
    if stats["min"] == stats["max"]:
        return {
            "gated": False,
            "noise_pct": 0.0,
            "reason": f"all {stats['n']} repeats landed on exactly {stats['min']} ns: the reading "
            "is quantized to the clock step, so a threshold below one step cannot see a "
            "regression and a one-step flip looks like a +100% regression",
        }

    if worst_pct > MAX_GATEABLE_NOISE_PCT:
        return {
            "gated": False,
            "noise_pct": round(worst_pct, 2),
            "reason": f"natural variation {worst_pct:.0f}% > {MAX_GATEABLE_NOISE_PCT:.0f}%: "
            "the metric is dominated by the environment, not the code",
        }
    if limit_pct >= MAX_GATEABLE_NOISE_PCT:
        return {
            "gated": False,
            "noise_pct": round(worst_pct, 2),
            "reason": f"clearing the natural variation needs a {limit_pct:.0f}% threshold, "
            f"which is as wide as the regressions this gate must catch "
            f"(>= {MAX_GATEABLE_NOISE_PCT:.0f}%)",
        }
    return {
        "gated": True,
        "noise_pct": round(worst_pct, 2),
        "limit_pct": limit_pct,
        "limit_ns": limit_ns,
        "basis": f"max({DEFAULT_LIMIT_PCT[key]:.0f}%, "
        f"{worst_pct:.1f}% noise x {NOISE_MARGIN}) -> {limit_pct:.0f}%; "
        f"absolute floor max({worst_ns} ns noise x {NOISE_MARGIN}, {MIN_ABS_FLOOR_NS} ns) "
        f"-> {limit_ns} ns",
    }


# ---------------------------------------------------------------- 运行


def run_once(runner, out_path, log_path, rounds, label):
    command = [str(runner), "--out", str(out_path), "--rounds", str(rounds)]
    if label:
        command += ["--build-label", label]
    with open(log_path, "w", encoding="utf-8", errors="replace") as log:
        completed = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=False)
    return completed.returncode


def load_json(path):
    return json.loads(pathlib.Path(path).read_text(encoding="utf-8"))


def metrics_of(entry, key):
    value = entry.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return int(value)


def analyze(runs, keys):
    """把 N 次运行的 JSON 汇总成 {负载: {指标: 统计}}。"""
    workloads = {}
    for document in runs:
        for name, entry in document.get("workloads", {}).items():
            workloads.setdefault(name, {})
            for key in keys:
                value = metrics_of(entry, key)
                if value is not None:
                    workloads[name].setdefault(key, []).append(value)
    summary = {}
    for name, per_key in workloads.items():
        summary[name] = {}
        for key, values in per_key.items():
            if len(values) == len(runs):
                summary[name][key] = describe(values)
    return summary


def pick_canonical(runs, summary):
    """挑离散度最小的那次运行当 canonical（只用于记录 per_round 明细）。"""
    best_index, best_score = 0, None
    for index, document in enumerate(runs):
        score = 0.0
        for name, per_key in summary.items():
            entry = document.get("workloads", {}).get(name, {})
            for key, stats in per_key.items():
                value = metrics_of(entry, key)
                if value is None or not stats["median"]:
                    score += 1.0
                    continue
                score += abs(value - stats["median"]) / stats["median"]
        if best_score is None or score < best_score:
            best_index, best_score = index, score
    return best_index, best_score


# ---------------------------------------------------------------- 输出


def format_ns(value):
    if value is None:
        return "-"
    if value >= 10000:
        return f"{value / 1000.0:.1f} us"
    return f"{value} ns"


def format_pct(value):
    return "-" if value is None else f"{value:.1f}"


def markdown_report(meta, summary, title):
    lines = [f"# {title}", ""]
    lines.append(f"- 机器：{meta['platform']['cpu']} / {meta['platform']['arch']} / "
                 f"{meta['platform']['os']} {meta['platform']['kernel']}")
    lines.append(f"- 编译：{meta['platform']['compiler']}，构建标签 `{meta['platform']['build']}`")
    lines.append(f"- 时钟源：{meta['platform']['clocksource']}，虚拟化：{meta['platform']['virt']}")
    lines.append(f"- 重复：{meta['calibration']['repeats']} 次 x "
                 f"{meta['calibration']['rounds_per_repeat']} 轮；"
                 f"runner sha256 `{meta['platform']['runner_sha256'][:16]}...`")
    lines.append(f"- 开跑 loadavg：{meta['platform']['loadavg_at_start']}；"
                 f"全程 load(1m) {format_pct(meta['calibration']['loadavg_1m']['min'])}"
                 f"..{format_pct(meta['calibration']['loadavg_1m']['max'])}；"
                 f"PSI cpu some avg10 峰值 "
                 f"{format_pct(meta['calibration']['psi_some_avg10']['max'])}")
    lines.append("")
    lines.append("自然波动 = 这 N 次重复里**任意两次的最大相对差** `(max-min)/min`；"
                 "它是同一份二进制自己就能造出来的「回归」幅度。")
    lines.append("")

    for name, per_key in summary.items():
        lines.append(f"## {name}")
        lines.append("")
        lines.append("| 指标 | 中位 | 最小 | 最大 | 极差 | 极差% | 去头尾极差% | CV% | 门禁 |")
        lines.append("|---|---:|---:|---:|---|---:|---:|---:|---|")
        for key, label in GATED_METRICS + REPORT_METRICS:
            stats = per_key.get(key)
            if stats is None:
                continue
            # gating 只覆盖门禁候选指标（p50/p99）；p90/p99.9/max/抖动只报告，
            # 这里必须有默认值，否则一次正常标定会在写报告时 KeyError。
            gating = meta["gating"].get(name, {}).get(key)
            if gating is None:
                verdict = "—（只报告）"
            elif gating["gated"]:
                verdict = f"是（{gating['limit_pct']:.0f}% / {gating['limit_ns']} ns）"
            else:
                verdict = "**否**"
            lines.append(
                f"| {label} | {format_ns(stats['median'])} | {format_ns(stats['min'])} | "
                f"{format_ns(stats['max'])} | {format_ns(stats['worst_delta_ns'])} | "
                f"{format_pct(stats['worst_delta_pct'])} | "
                f"{format_pct(stats['trimmed_delta_pct'])} | "
                f"{format_pct(stats['cv_pct'])} | {verdict} |"
            )
        lines.append("")
        for key, label in GATED_METRICS:
            stats = per_key.get(key)
            if stats is None:
                continue
            gating = meta["gating"][name][key]
            values = ", ".join(str(value) for value in stats["values"])
            lines.append(f"- `{label}` 每次的值：{values}")
            if not gating["gated"]:
                lines.append(f"- `{label}` 不做门禁：{gating['reason']}")
        lines.append("")
    return "\n".join(lines)


def build_baseline(meta, summary, runs, canonical_index):
    """把 10 次重复压成一份可提交的基线：顶层数值 = 重复的中位数。"""
    canonical = runs[canonical_index]
    platform = dict(canonical.get("platform", {}))
    platform.update(
        {
            "kernel": meta["platform"]["kernel"],
            "machine": meta["platform"]["machine"],
            "clocksource": meta["platform"]["clocksource"],
            "virt": meta["platform"]["virt"],
            "governor": meta["platform"]["governor"],
            "snapshot_sha256": meta["platform"]["snapshot_sha256"],
            "runner_sha256": meta["platform"]["runner_sha256"],
            "loadavg_at_start": meta["platform"]["loadavg_at_start"],
            "psi_cpu_some_avg10_at_start": meta["platform"]["psi_cpu_some_avg10_at_start"],
            "repeats": meta["calibration"]["repeats"],
            "calibrated_at": meta["calibration"]["finished_at"],
            "per_round_source": f"repeat {canonical_index + 1} "
            "(the repeat closest to the median of all repeats)",
        }
    )

    workloads = {}
    for name, entry in canonical.get("workloads", {}).items():
        emitted = dict(entry)
        per_key = summary.get(name, {})
        for key in [item[0] for item in GATED_METRICS + REPORT_METRICS]:
            stats = per_key.get(key)
            if stats is None:
                continue
            emitted[key] = int(round(stats["median"]))
        emitted["repeat_medians"] = {
            key: [int(value) for value in per_key[key]["values"]]
            for key, _ in GATED_METRICS
            if key in per_key
        }
        emitted["repeatability"] = {
            key: {k: v for k, v in stats.items() if k != "values"}
            for key, stats in per_key.items()
        }
        emitted["gating"] = {
            key: decide_gating(per_key[key], key) for key, _ in GATED_METRICS if key in per_key
        }
        workloads[name] = emitted

    document = {
        "schema": 2,
        "generated_at": meta["calibration"]["finished_at"],
        "tool": "keel-bench-runner + bench/calibrate.py",
        "calibration": {
            "repeats": meta["calibration"]["repeats"],
            "rounds_per_repeat": meta["calibration"]["rounds_per_repeat"],
            "started_at": meta["calibration"]["started_at"],
            "finished_at": meta["calibration"]["finished_at"],
            "method": "one binary, one machine, N sequential repeats; each repeat is already "
            "the median of its rounds; the baseline value is the median over repeats",
            "noise_definition": "worst-case relative difference between any two repeats: "
            "(max-min)/min",
            "gate_rule": "gate only if natural variation <= 30% and the threshold needed to "
            "clear it stays below 30%; threshold = max(history, noise x "
            f"{NOISE_MARGIN})",
            "loadavg_1m": meta["calibration"]["loadavg_1m"],
            "psi_some_avg10": meta["calibration"]["psi_some_avg10"],
            "note": meta["calibration"]["note"],
        },
        "platform": platform,
        "workloads": workloads,
        "note": "单进程机制测量，非 IPC；每个负载的延迟为 N 轮中位数，基线值为 M 次重复的中位数",
    }
    return document


def main(argv=None):
    parser = argparse.ArgumentParser(description="Repeatability calibration for bench/runner.")
    parser.add_argument("--runner", required=True, help="path to the compiled bench runner")
    parser.add_argument("--runs", type=int, default=10, help="number of repeats (default 10)")
    parser.add_argument("--rounds", type=int, default=5, help="rounds per repeat (default 5)")
    parser.add_argument("--outdir", required=True, help="directory for raw JSON/log/summary")
    parser.add_argument("--baseline-out", help="write a committable baseline JSON here")
    parser.add_argument("--build-label", default="", help="override platform.build")
    parser.add_argument("--note", default="", help="free-form note recorded in the summary")
    parser.add_argument("--title", default="bench 重复性标定", help="markdown report title")
    args = parser.parse_args(sys.argv[1:] if argv is None else argv)

    runner = pathlib.Path(args.runner).resolve()
    if not runner.is_file():
        raise SystemExit(f"ERROR runner not found: {runner}")
    if args.runs < 2:
        raise SystemExit("ERROR --runs must be >= 2 (one repeat says nothing about variation)")
    outdir = pathlib.Path(args.outdir).resolve()
    outdir.mkdir(parents=True, exist_ok=True)

    root = pathlib.Path.cwd()
    source_hash, source_files = snapshot_sha256(root)
    runner_hash = runner_sha256(runner)
    sysname, release, machine = uname_fields()
    governor = read_text("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor") or "n/a"
    clocksource = read_text("/sys/devices/system/clocksource/clocksource0/current_clocksource")
    if not clocksource:
        clocksource = "n/a"

    started_at = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    print(f"calibrate: {args.runs} repeats x {args.rounds} rounds, runner={runner}")
    print(f"calibrate: source {source_files} files sha256={source_hash[:16]}... "
          f"runner sha256={runner_hash[:16]}...")

    runs = []
    env = []
    for index in range(args.runs):
        before = snapshot(f"run{index + 1}-before")
        out_path = outdir / f"run{index + 1:02d}.json"
        log_path = outdir / f"run{index + 1:02d}.log"
        load = loadavg_first(0)
        print(f"[{index + 1}/{args.runs}] load1={load} -> {out_path.name}", flush=True)
        code = run_once(runner, out_path, log_path, args.rounds, args.build_label)
        after = snapshot(f"run{index + 1}-after")
        env.append({"before": before, "after": after, "exit_code": code})
        if code != 0 or not out_path.is_file():
            print(f"calibrate: repeat {index + 1} failed with exit code {code}", file=sys.stderr)
            (outdir / "env.json").write_text(
                json.dumps(env, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
            )
            return 1
        runs.append(load_json(out_path))

    finished_at = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())

    keys = [key for key, _ in GATED_METRICS + REPORT_METRICS]
    summary = analyze(runs, keys)
    canonical_index, canonical_score = pick_canonical(runs, summary)

    before_loads = [item["before"]["loadavg"].split()[0] for item in env
                    if item["before"]["loadavg"]]
    after_loads = [item["after"]["loadavg"].split()[0] for item in env
                   if item["after"]["loadavg"]]
    try:
        all_loads = [float(value) for value in before_loads + after_loads]
    except ValueError:
        all_loads = []
    psi_values = []
    for item in env:
        for phase in ("before", "after"):
            value = item[phase]["psi_cpu"].get("avg10")
            if value is not None:
                try:
                    psi_values.append(float(value))
                except ValueError:
                    pass

    first_platform = runs[0].get("platform", {})
    meta = {
        "title": args.title,
        "platform": {
            "cpu": first_platform.get("cpu", "unknown"),
            "arch": first_platform.get("arch", machine),
            "os": sysname,
            "kernel": release,
            "machine": machine,
            "compiler": first_platform.get("compiler", "unknown"),
            "build": first_platform.get("build", args.build_label),
            "clocksource": clocksource,
            "virt": read_text("/sys/hypervisor/type") or "none/kvm-guest",
            "governor": governor,
            "logical_cores": os.cpu_count(),
            "runner_sha256": runner_hash,
            "snapshot_sha256": source_hash,
            "snapshot_files": source_files,
            "loadavg_at_start": env[0]["before"]["loadavg"],
            "psi_cpu_some_avg10_at_start": env[0]["before"]["psi_cpu"].get("avg10"),
        },
        "calibration": {
            "repeats": args.runs,
            "rounds_per_repeat": args.rounds,
            "started_at": started_at,
            "finished_at": finished_at,
            "loadavg_1m": {
                "min": min(all_loads) if all_loads else None,
                "max": max(all_loads) if all_loads else None,
            },
            "psi_some_avg10": {
                "min": min(psi_values) if psi_values else None,
                "max": max(psi_values) if psi_values else None,
            },
            "note": args.note,
        },
        "gating": {},
        "canonical_index": canonical_index,
        "canonical_score": canonical_score,
    }
    for name, per_key in summary.items():
        meta["gating"][name] = {
            key: decide_gating(per_key[key], key) for key, _ in GATED_METRICS if key in per_key
        }

    (outdir / "env.json").write_text(
        json.dumps(env, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    (outdir / "summary.json").write_text(
        json.dumps(
            {"platform": meta["platform"], "calibration": meta["calibration"],
             "stats": summary, "gating": meta["gating"]},
            indent=2,
            ensure_ascii=False,
        )
        + "\n",
        encoding="utf-8",
    )
    report = markdown_report(meta, summary, args.title)
    (outdir / "summary.md").write_text(report + "\n", encoding="utf-8")

    if args.baseline_out:
        document = build_baseline(meta, summary, runs, canonical_index)
        pathlib.Path(args.baseline_out).write_text(
            json.dumps(document, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
        )
        print(f"calibrate: wrote baseline {args.baseline_out}")

    print("")
    print(report)
    print("")
    print(f"calibrate: raw data in {outdir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
