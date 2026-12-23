#!/usr/bin/env python3
"""Append 2026-12-22 gap-close measurements. Idempotent on run_id."""

from __future__ import annotations

import json
import pathlib

ROOT = pathlib.Path(__file__).resolve().parents[1]
PATH = ROOT / "metrics" / "measured.json"


def delta(field, required, actual, impact, severity="blocking"):
    return {
        "field": field,
        "required": required,
        "actual": actual,
        "impact": impact,
        "severity": severity,
    }


X86_COND = {
    "arch": "x86_64",
    "cpu": "Intel Xeon w7-2495X KVM guest / 16 vCPU（clocksource=kvm-clock）",
    "kernel": "7.0.0-42-generic",
    "load": "开跑 load1 约 0.2–1.9，测台未同时编译",
    "isolation": "shared-vm：未隔离核、未关 SMT；/proc/cmdline 无 isolcpus",
    "rt_priority": "none：SCHED_OTHER（非 root，RLIMIT_RTPRIO=0）",
}

RK_COND = {
    "arch": "aarch64",
    "cpu": "Rockchip RK3588 / 8 核（4×A55 + 4×A76）/ gcc 11.4",
    "kernel": "6.1.99-rockchip-rk3588",
    "load": "开跑 load1 0.10，跑完约 1.2",
    "isolation": "shared：未绑核、未隔离；cmdline 无 isolcpus",
    "rt_priority": "none：SCHED_OTHER",
}


def jit_record(run_id, statement, value, p50, samples, cond, extra_deltas, notes):
    measured = {
        "stat": "p99.9",
        "value": value,
        "unit": "us",
        "p50": p50,
        "p99_9": value,
        "samples": samples,
        "aggregate": "median-of-5-rounds",
    }
    conditions = dict(cond)
    conditions["modality"] = "in-process SPMC；4 订阅者；读者忙等；10 kHz"
    conditions["samples"] = samples
    return {
        "run_id": run_id,
        "id": "M-JIT-01",
        "statement": statement,
        "target": {
            "kind": "catalog",
            "value": 20,
            "unit": "us",
            "stat": "p99.9",
            "direction": "lower_is_better",
            "source": "metrics/catalog.json#M-JIT-01",
        },
        "measured": measured,
        "conditions_scope": "actual",
        "conditions": conditions,
        "conditions_delta": extra_deltas,
        "verdict": "PASS" if value <= 20 else "FAIL",
        "evidence": {
            "producer": "bench/runner.cc W3 jitter（5 轮取中位）",
            "reproduce": "g++ -O2 -std=c++17 -Iinclude -pthread -o build/linux/runner bench/runner.cc && ./build/linux/runner --rounds 5 --workloads W3",
            "source": "docs/89-gap-close.md",
        },
        "notes": notes,
    }


def lat03(run_id, variant, statement, target, value, p50, rounds, modality, notes):
    return {
        "run_id": run_id,
        "id": "M-LAT-03",
        "catalog_variant": variant,
        "statement": statement,
        "target": {
            "kind": "catalog",
            "value": target,
            "unit": "us",
            "stat": "p99",
            "direction": "lower_is_better",
            "source": f"metrics/catalog.json#M-LAT-03/variants/{variant}",
        },
        "measured": {
            "stat": "p99",
            "value": value,
            "unit": "us",
            "p50": p50,
            "p99": value,
            "samples": 2500,
            "aggregate": "median-of-5-rounds",
            "rounds_p99": rounds,
            "cpu_pct": 100.0,
        },
        "conditions_scope": "actual",
        "conditions": {
            **X86_COND,
            "cpu": X86_COND["cpu"] + "；写者与读者由 lat_1mb 按 /proc/stat 选空闲核并绑核",
            "modality": modality,
            "samples": 2500,
        },
        "conditions_delta": [
            delta("isolation", "rt-isolated：isolcpus + nohz_full + 独占核",
                  "shared-vm，只绑核，无 isolcpus", "p99 仍受共享机调度影响"),
            delta("rt_priority", "SCHED_FIFO 80 + mlockall",
                  "SCHED_OTHER，FIFO 通常 EPERM", "抢占后不能立刻拿回 CPU"),
            delta("samples", ">= 6000", "2500（5×500 @ 10 Hz）",
                  "p99 有 25 个点，低于 catalog 下限"),
        ],
        "profile_check": {
            "met": value <= target,
            "checks": [{
                "stat": "p99",
                "bound": target,
                "measured": value,
                "verdict": "PASS" if value <= target else "FAIL",
                "direction": "lower_is_better",
            }],
        },
        "verdict": "PASS" if value <= target else "FAIL",
        "evidence": {
            "producer": "tests/lat_1mb.cc --plan all --rounds 5",
            "reproduce": "./build/linux/lat_1mb --plan all --case CASE --rounds 5",
            "source": "docs/89-gap-close.md",
        },
        "notes": notes,
    }


def main() -> None:
    data = json.loads(PATH.read_text(encoding="utf-8"))
    data["updated"] = "2026-12-22"
    existing = {r["run_id"] for r in data["measurements"]}
    existing_s = {r["run_id"] for r in data["supporting"]}

    jit_delta_common = [
        delta("workload.subscribers", "16（W3）", "4（bench runner 的 W3 实现）",
              "订阅者少，抖动偏乐观"),
        delta("workload.duration_s", "60（W3）", "5 s/轮 × 5 轮",
              "样本量够 60 万，但不是 60 s 长跑"),
        delta("modality", "notify（读者不忙等）", "读者忙等轮询",
              "忙等减小调度抖动，偏乐观"),
        delta("isolation", "隔离核", "未隔离核、未绑核",
              "调度迁移会抬尾部"),
        delta("rt_priority", "SCHED_FIFO 80 + mlockall", "SCHED_OTHER",
              "非 RT 档"),
    ]

    new_meas = [
        jit_record(
            "M-JIT-01/rk3588-4kb-10khz-20261222",
            "4 KB @ 10 kHz 的投递间隔抖动 p99.9（RK3588，2026-12-22 复测）",
            0.544, 0.041, 999940, RK_COND,
            jit_delta_common + [
                delta("arch", "x86_64（ARM 分平台报告）", "aarch64 RK3588",
                      "ARM 数字只作跨平台对照", "blocking"),
                delta("clock", ">= 1 ns 级时钟", "291 ns 步进",
                      "分位数被量化，本次数值仍低于 20 µs", "context"),
            ],
            "五轮 jit99.9 为 544/835/1791/544/544 ns，中位 0.544 µs。旧记录 35.624 µs 仍保留；指标汇总仍按历史 FAIL 计，除非后续重算规则改变。",
        ),
        jit_record(
            "M-JIT-01/x86-4kb-10khz-20261222",
            "4 KB @ 10 kHz 的投递间隔抖动 p99.9（x86 KVM，2026-12-22 复测）",
            2.480, 0.029, 999910, X86_COND,
            jit_delta_common,
            "五轮 jit99.9 为 747/20672/2480/711/4590 ns，中位 2.480 µs。第 2 轮 20.672 µs 超过 20 µs，中位仍 PASS。",
        ),
        lat03(
            "M-LAT-03/x86-publish-queue-spin-10hz-5r-20261222",
            "publish-copy",
            "cross-process 1 MB, 10 Hz, spinning reader, Publish: L_vis p99（2026-12-22 复测）",
            150, 79.84, 45.23, [147.19, 79.44, 82.45, 79.08, 79.84],
            "spin（Publish memcpy；读者轮询）",
            "L_vis p99 中位 79.84 µs ≤ 150。第 1 轮 147.19。这是拷贝路径，数字受内存带宽支配。",
        ),
        lat03(
            "M-LAT-03/x86-loan-queue-spin-10hz-5r-20261222",
            "loan-spin",
            "cross-process 1 MB, 10 Hz, spinning reader, Loan: L_vis p99（2026-12-22 复测）",
            3, 0.78, 0.43, [0.73, 0.78, 0.91, 0.84, 0.74],
            "spin（Loan 零拷贝；读者轮询 latest_seq）",
            "L_vis p99 中位 0.78 µs ≤ 3。",
        ),
        {
            "run_id": "M-LAT-04/x86-publish-queue-copy-10hz-5r-20261222",
            "id": "M-LAT-04",
            "statement": "cross-process 1 MB L_full p99: Publish + reader copy-out（2026-12-22 复测）",
            "target": {
                "kind": "catalog",
                "value": 100,
                "unit": "us",
                "stat": "p99",
                "direction": "lower_is_better",
                "source": "metrics/catalog.json#M-LAT-04",
            },
            "measured": {
                "stat": "p99",
                "value": 152.09,
                "unit": "us",
                "p50": 107.91,
                "p99": 152.09,
                "samples": 2500,
                "aggregate": "median-of-5-rounds",
                "rounds_p99": [304.68, 147.85, 149.01, 153.96, 152.09],
            },
            "conditions_scope": "actual",
            "conditions": {
                **X86_COND,
                "modality": "Publish 写侧 memcpy + 读者拷出 1 MB",
                "samples": 2500,
            },
            "conditions_delta": [
                delta("isolation", "隔离核", "shared-vm，只绑核", "共享机调度"),
                delta("samples", ">= 6000", "2500", "低于 catalog 下限"),
            ],
            "verdict": "FAIL",
            "evidence": {
                "producer": "tests/lat_1mb.cc --plan all --case publish-queue-spin --rounds 5",
                "reproduce": "./build/linux/lat_1mb --plan all --case publish-queue-spin --rounds 5",
                "source": "docs/89-gap-close.md",
            },
            "notes": "L_full p99 中位 152.09 µs > 100。Publish 路径搬两次 1 MB，受内存带宽支配。",
        },
        {
            "run_id": "M-LAT-04/x86-loan-queue-copy-10hz-5r-20261222",
            "id": "M-LAT-04",
            "statement": "cross-process 1 MB L_full p99: Loan + reader copy-out（2026-12-22 复测）",
            "target": {
                "kind": "catalog",
                "value": 100,
                "unit": "us",
                "stat": "p99",
                "direction": "lower_is_better",
                "source": "metrics/catalog.json#M-LAT-04",
            },
            "measured": {
                "stat": "p99",
                "value": 74.60,
                "unit": "us",
                "p50": 63.04,
                "p99": 74.60,
                "samples": 2500,
                "aggregate": "median-of-5-rounds",
                "rounds_p99": [72.76, 74.60, 74.03, 74.78, 75.04],
            },
            "conditions_scope": "actual",
            "conditions": {
                **X86_COND,
                "modality": "Loan 写槽 + 读者拷出 1 MB",
                "samples": 2500,
            },
            "conditions_delta": [
                delta("isolation", "隔离核", "shared-vm，只绑核", "共享机调度"),
                delta("samples", ">= 6000", "2500", "低于 catalog 下限"),
            ],
            "verdict": "PASS",
            "evidence": {
                "producer": "tests/lat_1mb.cc --plan all --case loan-queue-spin --rounds 5",
                "reproduce": "./build/linux/lat_1mb --plan all --case loan-queue-spin --rounds 5",
                "source": "docs/89-gap-close.md",
            },
            "notes": "L_full p99 中位 74.60 µs ≤ 100。",
        },
        {
            "run_id": "M-ROB-05/x86-overload-60s-20261222",
            "id": "M-ROB-05",
            "statement": "latest 通道 10 kHz 发布、读者约 5 kHz，持续 60 s 的尾/头 p99 比",
            "target": {
                "kind": "catalog",
                "value": 2.0,
                "unit": "ratio",
                "stat": "value",
                "direction": "lower_is_better",
                "source": "metrics/catalog.json#M-ROB-05",
            },
            "measured": {
                "stat": "value",
                "value": 0.728,
                "unit": "ratio",
                "samples": 60,
                "p99_head_us": 95.693,
                "p99_tail_us": 69.693,
                "published": 600001,
                "observed": 239763,
            },
            "conditions_scope": "actual",
            "conditions": {
                **X86_COND,
                "cpu": X86_COND["cpu"] + "；单通道 latest，不是完整 W5 图",
                "load": "发布 10 kHz，读者每帧睡 200 µs，持续 60 s",
                "modality": "overload latest（cmp_sweep --full，1 s 窗口折成头/尾四分位）",
                "samples": 60,
            },
            "conditions_delta": [
                delta("cpu", "W5 图", "单通道 latest 过载，不是 W5",
                      "不是 catalog 的完整混合负载"),
                delta("isolation", "rt-isolated", "shared-vm，无 isolcpus",
                      "尾延迟含调度噪声"),
                delta("rt_priority", "SCHED_FIFO 80", "SCHED_OTHER", "非 RT 档"),
                delta("method", "稳态端到端延迟 ÷ 标称延迟",
                      "尾四分位 p99 ÷ 头四分位 p99 = 69.693/95.693",
                      "口径接近有界性，不是 W5 标称延迟比", "context"),
            ],
            "verdict": "PASS",
            "evidence": {
                "producer": "tests/cmp_sweep.cc --full",
                "reproduce": "./build/linux/cmp_sweep --full",
                "source": "docs/89-gap-close.md",
            },
            "notes": "头 p99 95.693 µs，尾 p99 69.693 µs，比值 0.728 ≤ 2，尾部没有继续抬升。同批双流水线：A 读者每帧忙等 3 ms 时，B 的 p99 为 0.462 µs，对照单独跑 B 为 0.917 µs，比值 0.504。",
        },
    ]

    for rec in new_meas:
        if rec["run_id"] not in existing:
            data["measurements"].append(rec)

    for rec in data["measurements"]:
        if rec.get("run_id") == "M-THR-03/unmeasured":
            rec["missing"] = [
                "x86 16 核：scaling_test 要求 18 核才跑 16 读者，本轮打印 skip",
                "RK3588 8 核：8 读者与 16 读者都 skip",
                "catalog 还要求隔离核与 notify 模态；当前 scaling_test 是同进程自旋读者",
            ]
            rec["notes"] = (
                "catalog 目标：1.2 ratio；advisory。本轮未测到 16 订阅者，保持 UNMEASURED。"
                "x86 同进程自旋：1 读者 p99 0.93 µs，8 读者 p99 0.66 µs，不能外推 16。"
            )
        if rec.get("run_id") == "M-LAT-05/unmeasured":
            rec["missing"] = [
                "两端同构 x86 + 千兆直连 + gPTP；当前是 x86 与 RK3588 跨架构局域网",
                "默认构建未打开 KEEL_WITH_NGTCP2，QUIC DATAGRAM 未跑",
                "本轮 UDP 1 KB 往返 58008 样本：p50 90004 µs、p99 424728 µs，不能记成 M-LAT-05",
            ]
            rec["notes"] = (
                "catalog 目标：250 us（p99，lower_is_better）；blocking。"
                "跨机 UDP 已跑通，但口径不是 QUIC L_vis，M-LAT-05 保持 UNMEASURED。"
            )
        if rec.get("run_id") == "M-CMP-01/unmeasured":
            rec["missing"] = [
                "测试机有 libiceoryx 2.0.5，没有 iceoryx2 可执行对照",
                "口径对不齐 p99，不写入对照比",
            ]
            rec["notes"] = "catalog 目标：0.85 ratio。iceoryx2 未安装，保持 UNMEASURED。"
        if rec.get("run_id") == "M-ROB-04/unmeasured":
            rec["missing"] = [
                "72 h 连续跑批尚未满；本轮只计划在回归后于 ARM 机脱离会话启动",
                "首/末 24 h 分位数对比仍缺",
            ]
            rec["notes"] = "catalog 目标：5 percent。未满 72 h 不得改 PASS。"

    support = {
        "run_id": "S-UDP-XHOST/x86-rk3588-1kb",
        "id": "S-UDP-XHOST",
        "statement": "x86 与 RK3588 之间 1 KB UDP 往返（不是 M-LAT-05）",
        "target": {
            "kind": "claim",
            "statement": "跨机 1 KB UDP 往返 p99 不超过 250 µs（仅作对照，不是 M-LAT-05）",
            "value": 250,
            "unit": "us",
            "stat": "p99",
            "direction": "lower_is_better",
            "source": "docs/89-gap-close.md",
        },
        "measured": {
            "stat": "p99",
            "value": 424727.785,
            "unit": "us",
            "p50": 90004.319,
            "p99": 424727.785,
            "samples": 58008,
        },
        "conditions_scope": "actual",
        "conditions": {
            "arch": "x86_64 对 aarch64 RK3588",
            "cpu": "两端默认调度",
            "kernel": "x86 7.0.0-42-generic；RK3588 6.1.99-rockchip-rk3588",
            "load": "实验室局域网，非千兆直连声明",
            "isolation": "跨机，不适用 isolcpus",
            "rt_priority": "SCHED_OTHER",
            "modality": "UDP ping-pong 1 KB，1 ms 间隔，60 s",
            "samples": 58008,
        },
        "conditions_delta": [
            delta("arch", "两端同构 x86", "x86 对 RK3588", "跨架构局域网"),
            delta("modality", "QUIC DATAGRAM L_vis + gPTP", "UDP 往返",
                  "不能记入 M-LAT-05"),
        ],
        "verdict": "FAIL",
        "verdict_reason": "p99 424728 µs 远高于 250 µs 对照阈值；且口径是往返不是 QUIC 单向可见。",
        "informs": ["M-LAT-05"],
        "evidence": {
            "producer": "tests/udp_pair.cc",
            "reproduce": "udp_pair --role listen/ping --bytes 1024 --seconds 60",
            "source": "docs/89-gap-close.md",
        },
        "notes": "ICMP 到 RK3588 约 6–11 ms。UDP 1 kHz 往返出现排队，p50 已到 90 ms。",
    }
    if support["run_id"] not in existing_s:
        data["supporting"].append(support)

    PATH.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print("updated", PATH)


if __name__ == "__main__":
    main()
