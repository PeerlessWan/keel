"""校验 metrics/measured.json 与 catalog.json 的一致性（schema 2）。

与 schema 1 相比，这里只加检查、不放宽：

  - 顶层 schema 必须是 2；每条记录必须有 run_id / id / statement / target /
    measured / conditions / verdict / evidence；run_id 全局唯一
  - verdict 只能是 PASS / FAIL / UNMEASURED；PASS/FAIL 由 target vs measured
    重新计算，记录里写的必须与计算结果一致（方向错了直接报错）
  - measured 必须给出 target.stat 对应的分位字段（p99.9 -> p99_9），且
    measured.value 必须等于它；unit 必须与 target 一致
  - conditions 必须是对象，8 个键（arch / cpu / kernel / load / isolation /
    rt_priority / modality / samples）全部非空；UNMEASURED 的 scope 必须是
    required，PASS/FAIL 必须是 actual
  - conditions_delta 每条必须是 {field, required, actual, impact, severity}；
    field 必须是条件键或白名单路径；至少有 1 条偏差，除非显式声明
    conditions_exact=true（此时 conditions 里不得出现"未记录"/unknown，且
    samples 必须 >= catalog 下限）
  - measured.samples 与 conditions.samples 同时为整数时必须相等；低于 catalog
    下限时必须在 conditions_delta 里有一条 field=samples 的偏差
  - 分档指标（catalog 里带 criteria 的 variant）必须给出 profile_check，
    覆盖全部 criteria，各项 verdict 与 met 重新计算；读者 CPU 超过
    cpu_budget_pct 时必须在 delta 里出现 field=cpu_pct
  - evidence 必须有 producer / reproduce / source；source 里的文档路径必须存在
  - 每条 catalog 指标都必须被覆盖（有记录，或被 merged_into 显式合并）；
    merged 条目不得有自己的记录，且目标值必须与合并目标的 variant 一致
  - supporting（S-*）记录的 target.kind 只能是 doc 或 claim；claim 必须写
    verdict_reason；informs 里的指标 id 必须存在

任何一条不满足即非零退出。
"""

from __future__ import annotations

import json
import pathlib
import re
import sys

CONDITION_KEYS = ("arch", "cpu", "kernel", "load", "isolation", "rt_priority",
                  "modality", "samples")
VERDICTS = {"PASS", "FAIL", "UNMEASURED"}
SCOPES = {"actual", "required"}
SEVERITIES = {"blocking", "context"}
TOP_REQUIRED = ("run_id", "id", "statement", "target", "measured", "conditions",
                "verdict", "evidence")
STAT_FIELD = {
    "p50": "p50",
    "p90": "p90",
    "p99": "p99",
    "p99.9": "p99_9",
    "p99_99": "p99_99",
    "max": "max",
    "value": "value",
    "throughput": "value",
    "ratio": "value",
}
EXTRA_DELTA_FIELDS = {
    "workload", "workload.payload_bytes", "workload.rate_hz",
    "workload.subscribers", "workload.duration_s", "clock", "cpu_pct",
    "method", "collector",
}
ALLOWED_DELTA_FIELDS = set(CONDITION_KEYS) | EXTRA_DELTA_FIELDS
SOURCE_PATH_RE = re.compile(r"^([\w./-]+\.(?:md|json))")
# 只匹配独立的 n/a 或 unknown，避免误伤 "DYNAMIC" 里的 "na"。
UNRECORDED_RE = re.compile(r"未记录|unknown|(?<![A-Za-z])n/?a(?![A-Za-z])", re.IGNORECASE)


def is_number(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def nonempty_str(v) -> bool:
    return isinstance(v, str) and bool(v.strip())


def expected_verdict(value: float, target: float, direction: str) -> str:
    eps = 1e-12 * max(1.0, abs(target))
    if direction == "lower_is_better":
        return "PASS" if value <= target + eps else "FAIL"
    if direction == "higher_is_better":
        return "PASS" if value >= target - eps else "FAIL"
    raise ValueError(f"bad direction {direction!r}")


def main() -> int:
    args = list(sys.argv[1:])
    measured_path = None
    if "--measured" in args:
        i = args.index("--measured")
        if i + 1 >= len(args):
            print("--measured needs a path")
            return 2
        measured_path = pathlib.Path(args[i + 1])
        del args[i:i + 2]
    root = pathlib.Path(args[0] if args else ".")
    cat = json.loads((root / "metrics" / "catalog.json").read_text(encoding="utf-8"))
    data_path = measured_path or (root / "metrics" / "measured.json")
    data = json.loads(data_path.read_text(encoding="utf-8"))

    errors: list[str] = []
    warnings: list[str] = []

    if data.get("schema") != 2:
        errors.append(f"top-level: schema must be 2, got {data.get('schema')!r}")
    if cat.get("schema") != 2:
        errors.append(f"catalog: schema must be 2, got {cat.get('schema')!r}")

    metrics = {m["id"]: m for m in cat["metrics"]}
    merged = {mid: m for mid, m in metrics.items() if m.get("merged_into")}

    measurements = data.get("measurements")
    supporting = data.get("supporting")
    if not isinstance(measurements, list) or not measurements:
        errors.append("measured: 'measurements' must be a non-empty list")
        measurements = []
    if not isinstance(supporting, list):
        errors.append("measured: 'supporting' must be a list")
        supporting = []

    seen_run_ids: dict[str, int] = {}

    def check_source(tag: str, source: str, field: str) -> None:
        m = SOURCE_PATH_RE.match(source.strip())
        if not m:
            errors.append(f"{tag}: {field} does not start with a doc/catalog path: {source!r}")
            return
        path = root / m.group(1)
        if not path.exists():
            errors.append(f"{tag}: {field} points to missing file {m.group(1)!r}")

    def check_evidence(tag: str, evidence) -> None:
        if not isinstance(evidence, dict):
            errors.append(f"{tag}: evidence must be an object")
            return
        for key in ("producer", "reproduce", "source"):
            if not nonempty_str(evidence.get(key)):
                errors.append(f"{tag}: evidence.{key} must be a non-empty string")
        if nonempty_str(evidence.get("source")):
            check_source(tag, evidence["source"], "evidence.source")

    def check_conditions(tag: str, record: dict) -> bool:
        conds = record.get("conditions")
        if not isinstance(conds, dict):
            errors.append(f"{tag}: conditions must be an object with keys {CONDITION_KEYS}")
            return False
        ok = True
        for key in CONDITION_KEYS:
            v = conds.get(key)
            if v is None:
                errors.append(f"{tag}: conditions.{key} is missing")
                ok = False
            elif isinstance(v, str):
                if not v.strip():
                    errors.append(f"{tag}: conditions.{key} is empty")
                    ok = False
            elif is_number(v):
                if v <= 0:
                    errors.append(f"{tag}: conditions.{key} must be > 0")
                    ok = False
            else:
                errors.append(f"{tag}: conditions.{key} must be a string or number")
                ok = False
        return ok

    def check_deltas(tag: str, record: dict) -> list[dict]:
        if record.get("verdict") == "UNMEASURED":
            # UNMEASURED 用 missing[]，不用 conditions_delta。
            return []
        deltas = record.get("conditions_delta")
        if not isinstance(deltas, list):
            errors.append(f"{tag}: conditions_delta must be a list")
            return []
        exact = record.get("conditions_exact") is True
        if not deltas and not exact:
            errors.append(
                f"{tag}: conditions_delta is empty (set conditions_exact=true only if "
                "the catalog conditions really are met)"
            )
        if deltas and exact:
            errors.append(f"{tag}: conditions_exact=true contradicts a non-empty conditions_delta")
        for i, delta in enumerate(deltas):
            if not isinstance(delta, dict):
                errors.append(f"{tag}: conditions_delta[{i}] must be an object")
                continue
            for key in ("field", "required", "actual", "impact", "severity"):
                if not nonempty_str(delta.get(key)):
                    errors.append(f"{tag}: conditions_delta[{i}].{key} must be a non-empty string")
            field = delta.get("field")
            if isinstance(field, str) and field not in ALLOWED_DELTA_FIELDS:
                errors.append(f"{tag}: conditions_delta[{i}].field {field!r} is not a condition key")
            if delta.get("severity") not in SEVERITIES:
                errors.append(f"{tag}: conditions_delta[{i}].severity must be one of {sorted(SEVERITIES)}")
        if exact:
            for key in CONDITION_KEYS:
                v = record.get("conditions", {}).get(key)
                if isinstance(v, str) and UNRECORDED_RE.search(v):
                    errors.append(
                        f"{tag}: conditions_exact=true but conditions.{key} is not concrete: {v!r}"
                    )
        return deltas

    def resolve_target(tag: str, record: dict) -> dict | None:
        """Return the catalog target this record must match (or None for supporting)."""
        target = record.get("target")
        if not isinstance(target, dict):
            errors.append(f"{tag}: target must be an object")
            return None
        kind = target.get("kind")
        if kind not in {"catalog", "doc", "claim"}:
            errors.append(f"{tag}: target.kind must be catalog/doc/claim, got {kind!r}")
            return None
        if not nonempty_str(target.get("source")):
            errors.append(f"{tag}: target.source must be a non-empty string")
        else:
            check_source(tag, target["source"], "target.source")
        if kind == "claim":
            if not nonempty_str(target.get("statement")):
                errors.append(f"{tag}: claim target needs a non-empty statement")
            return None
        for key in ("value", "unit", "stat", "direction"):
            if key not in target:
                errors.append(f"{tag}: target.{key} is missing")
        if not is_number(target.get("value")):
            errors.append(f"{tag}: target.value must be numeric")
        if target.get("direction") not in {"lower_is_better", "higher_is_better"}:
            errors.append(f"{tag}: target.direction is invalid: {target.get('direction')!r}")
        if not nonempty_str(target.get("unit")):
            errors.append(f"{tag}: target.unit must be a non-empty string")
        if target.get("stat") not in STAT_FIELD:
            errors.append(f"{tag}: target.stat is invalid: {target.get('stat')!r}")
        return target

    def check_catalog_target(tag: str, record: dict, target: dict) -> None:
        mid = record.get("id")
        variant = record.get("catalog_variant")
        metric = metrics.get(mid)
        if metric is None:
            errors.append(f"{tag}: id {mid!r} is not in catalog")
            return
        if metric.get("merged_into"):
            errors.append(f"{tag}: {mid} is merged into {metric['merged_into']}; record against the target metric instead")
            return
        # 分档指标必须点明判的是哪一档：否则一条共享机记录会被拿去比 E2 档的目标。
        if variant is None and (metric.get("variants") or {}):
            errors.append(
                f"{tag}: {mid} defines variants; catalog_variant is required "
                f"(one of {sorted(metric['variants'])})"
            )
            return
        if variant:
            variants = metric.get("variants") or {}
            if variant not in variants:
                errors.append(f"{tag}: catalog_variant {variant!r} not in catalog {mid}")
                return
            want = variants[variant]
        else:
            want = metric
        for got_key, exp_key in (("value", "target"), ("unit", "unit"),
                                 ("stat", "stat"), ("direction", "direction")):
            got = target.get(got_key)
            exp = want.get(exp_key)
            if got != exp:
                errors.append(f"{tag}: target.{got_key} {got!r} != catalog {exp!r}")

    def check_measured(tag: str, record: dict, target: dict) -> str | None:
        """Validate PASS/FAIL measured block; return the computed verdict."""
        meas = record.get("measured")
        if not isinstance(meas, dict):
            errors.append(f"{tag}: measured must be an object for PASS/FAIL")
            return None
        stat = target["stat"]
        field = STAT_FIELD[stat]
        if not is_number(meas.get("value")):
            errors.append(f"{tag}: measured.value must be numeric")
            return None
        value = float(meas["value"])
        if field != "value":
            if not is_number(meas.get(field)):
                errors.append(f"{tag}: measured.{field} is required for target.stat={stat}")
            elif abs(float(meas[field]) - value) > 1e-9 * max(1.0, abs(value)):
                errors.append(
                    f"{tag}: measured.value {value} != measured.{field} {meas[field]}"
                )
        if meas.get("unit") != target.get("unit"):
            errors.append(f"{tag}: measured.unit {meas.get('unit')!r} != target.unit {target.get('unit')!r}")
        if meas.get("stat") not in (None, stat):
            errors.append(f"{tag}: measured.stat {meas.get('stat')!r} != target.stat {stat!r}")

        # samples: int > 0, or null + samples_note
        samples = meas.get("samples")
        if samples is None:
            if not nonempty_str(meas.get("samples_note")):
                errors.append(f"{tag}: measured.samples is null; samples_note is required")
        elif not is_number(samples) or samples <= 0:
            errors.append(f"{tag}: measured.samples must be a positive number or null")
        cond_samples = record.get("conditions", {}).get("samples")
        if is_number(samples) and is_number(cond_samples) and float(samples) != float(cond_samples):
            errors.append(
                f"{tag}: measured.samples {samples} != conditions.samples {cond_samples}"
            )

        verdict = expected_verdict(value, float(target["value"]), target["direction"])
        if record.get("verdict") != verdict:
            errors.append(
                f"{tag}: verdict {record.get('verdict')!r} contradicts {value} vs "
                f"target {target['value']} ({target['direction']}); expected {verdict}"
            )
        return verdict

    def check_profile(tag: str, record: dict, target: dict, metric: dict) -> None:
        variant = record.get("catalog_variant")
        criteria = None
        if variant:
            criteria = (metric.get("variants") or {}).get(variant, {}).get("criteria")
        elif metric.get("criteria"):
            criteria = metric["criteria"]
        pc = record.get("profile_check")
        if criteria is None:
            if pc is not None:
                errors.append(f"{tag}: profile_check given but catalog has no criteria")
            return
        if not isinstance(pc, dict):
            errors.append(f"{tag}: profile_check is required (catalog defines criteria)")
            return
        checks = pc.get("checks")
        if not isinstance(checks, list):
            errors.append(f"{tag}: profile_check.checks must be a list")
            return
        by_stat = {c.get("stat"): c for c in checks if isinstance(c, dict)}
        want_stats = [c["stat"] for c in criteria]
        if set(by_stat) != set(want_stats):
            errors.append(f"{tag}: profile_check stats {sorted(by_stat)} != catalog {sorted(want_stats)}")
            return
        all_pass = True
        meas = record.get("measured") or {}
        for crit in criteria:
            stat = crit["stat"]
            chk = by_stat[stat]
            field = STAT_FIELD.get(stat, stat)
            if chk.get("bound") != crit.get("bound") or chk.get("direction") != crit.get("direction"):
                errors.append(f"{tag}: profile_check[{stat}] bound/direction != catalog criteria")
            actual = chk.get("measured")
            if not is_number(actual):
                errors.append(f"{tag}: profile_check[{stat}].measured must be numeric")
                all_pass = False
                continue
            if field != "value":
                if not is_number(meas.get(field)):
                    errors.append(f"{tag}: measured.{field} missing for profile_check[{stat}]")
                elif abs(float(meas[field]) - float(actual)) > 1e-9 * max(1.0, abs(float(actual))):
                    errors.append(
                        f"{tag}: profile_check[{stat}].measured {actual} != measured.{field} {meas[field]}"
                    )
            exp = expected_verdict(float(actual), float(crit["bound"]), crit["direction"])
            if chk.get("verdict") != exp:
                errors.append(f"{tag}: profile_check[{stat}] verdict {chk.get('verdict')!r} != {exp}")
            if exp != "PASS":
                all_pass = False
        if pc.get("met") is not all_pass:
            errors.append(f"{tag}: profile_check.met {pc.get('met')!r} != computed {all_pass}")
        budget = (metric.get("variants") or {}).get(variant, {}).get("cpu_budget_pct") if variant else None
        if is_number(budget):
            cpu = meas.get("cpu_pct")
            if not is_number(cpu):
                errors.append(f"{tag}: measured.cpu_pct is required (catalog cpu_budget_pct={budget})")
            elif float(cpu) > float(budget):
                fields = {d.get("field") for d in (record.get("conditions_delta") or []) if isinstance(d, dict)}
                if "cpu_pct" not in fields:
                    errors.append(
                        f"{tag}: cpu_pct {cpu} exceeds budget {budget} but no conditions_delta entry has field=cpu_pct"
                    )

    def check_record(record: dict, index: int, is_supporting: bool) -> None:
        tag = record.get("run_id") or f"#{index}"
        if not isinstance(record, dict):
            errors.append(f"#{index}: record must be an object")
            return
        for key in TOP_REQUIRED:
            if key not in record:
                errors.append(f"{tag}: missing field '{key}'")
        if not nonempty_str(record.get("run_id")):
            errors.append(f"{tag}: run_id must be a non-empty string")
        else:
            if record["run_id"] in seen_run_ids:
                errors.append(f"{tag}: duplicate run_id")
            seen_run_ids[record["run_id"]] = index
        if not nonempty_str(record.get("statement")):
            errors.append(f"{tag}: statement must be a non-empty string")
        if record.get("verdict") not in VERDICTS:
            errors.append(f"{tag}: bad verdict {record.get('verdict')!r} (must be PASS/FAIL/UNMEASURED)")

        scope = record.get("conditions_scope")
        if scope not in SCOPES:
            errors.append(f"{tag}: conditions_scope must be one of {sorted(SCOPES)}")
        cond_ok = check_conditions(tag, record)
        deltas = check_deltas(tag, record)

        mid = record.get("id")
        if is_supporting:
            if not (isinstance(mid, str) and mid.startswith("S-")):
                errors.append(f"{tag}: supporting id must start with 'S-', got {mid!r}")
            if not isinstance(record.get("run_id"), str) or not record["run_id"].startswith(str(mid)):
                errors.append(f"{tag}: run_id should start with the supporting id {mid!r}")
            informs = record.get("informs", [])
            if not isinstance(informs, list):
                errors.append(f"{tag}: informs must be a list")
            else:
                for ref in informs:
                    if ref not in metrics:
                        errors.append(f"{tag}: informs unknown metric {ref!r}")
        else:
            if mid not in metrics:
                errors.append(f"{tag}: id {mid!r} is not in catalog")
            if not isinstance(record.get("run_id"), str) or not record["run_id"].startswith(str(mid)):
                errors.append(f"{tag}: run_id should start with the metric id {mid!r}")

        target = resolve_target(tag, record)
        if target is None:
            if record.get("verdict") == "UNMEASURED":
                errors.append(f"{tag}: UNMEASURED is only allowed for catalog metrics")
            if record.get("verdict") in {"PASS", "FAIL"}:
                if not nonempty_str(record.get("verdict_reason")):
                    errors.append(f"{tag}: claim record needs a non-empty verdict_reason")
                if not isinstance(record.get("measured"), dict) or not record["measured"]:
                    errors.append(f"{tag}: claim record needs a non-empty measured object")
                check_evidence(tag, record.get("evidence"))
            if is_supporting:
                deltas = record.get("conditions_delta") or []
            return

        if not is_supporting:
            if target.get("kind") != "catalog":
                errors.append(f"{tag}: measurement target.kind must be 'catalog'")
            else:
                src = target.get("source", "")
                if not src.startswith("metrics/catalog.json#"):
                    errors.append(
                        f"{tag}: measurement target.source must start with "
                        f"'metrics/catalog.json#', got {src!r}"
                    )
                elif mid not in src:
                    errors.append(f"{tag}: target.source {src!r} does not mention metric {mid}")
                else:
                    variant = record.get("catalog_variant")
                    if variant and f"/variants/{variant}" not in src:
                        errors.append(
                            f"{tag}: target.source {src!r} does not point at variant {variant!r}"
                        )
                check_catalog_target(tag, record, target)
        elif target.get("kind") == "catalog":
            errors.append(f"{tag}: supporting record target.kind must be doc/claim")

        verdict = record.get("verdict")
        if verdict == "UNMEASURED":
            if record.get("measured") is not None:
                errors.append(f"{tag}: UNMEASURED requires measured=null")
            if scope != "required":
                errors.append(f"{tag}: UNMEASURED requires conditions_scope='required'")
            missing = record.get("missing")
            if not isinstance(missing, list) or not missing:
                errors.append(f"{tag}: UNMEASURED requires a non-empty 'missing' list")
            else:
                for i, item in enumerate(missing):
                    if not nonempty_str(item):
                        errors.append(f"{tag}: missing[{i}] must be a non-empty string")
            if record.get("conditions_delta"):
                errors.append(f"{tag}: UNMEASURED should use 'missing', not conditions_delta")
            check_evidence(tag, record.get("evidence"))
            return

        # PASS / FAIL
        if scope != "actual":
            errors.append(f"{tag}: PASS/FAIL requires conditions_scope='actual'")
        computed = check_measured(tag, record, target) if cond_ok else None
        if computed is None:
            return
        if not is_supporting:
            metric = metrics.get(mid)
            if metric is not None:
                check_profile(tag, record, target, metric)
        # samples below catalog minimum must be declared
        catalog_min = None
        if not is_supporting:
            metric = metrics.get(mid) or {}
            variant = record.get("catalog_variant")
            if variant:
                catalog_min = (metric.get("variants") or {}).get(variant, {}).get("samples_min")
            if catalog_min is None:
                catalog_min = metric.get("samples_min")
        meas = record.get("measured") or {}
        samples = meas.get("samples")
        if is_number(catalog_min) and is_number(samples) and float(samples) < float(catalog_min):
            fields = {d.get("field") for d in deltas}
            if "samples" not in fields:
                errors.append(
                    f"{tag}: samples {samples} < catalog minimum {catalog_min} but no "
                    "conditions_delta entry has field=samples"
                )
        # PASS with blocking deltas is legal, but must be visible in the summary.
        blocking = [d for d in deltas if isinstance(d, dict) and d.get("severity") == "blocking"]
        pc = record.get("profile_check")
        pc_ok = True if not isinstance(pc, dict) else bool(pc.get("met"))
        if not is_supporting and verdict == "PASS" and (blocking or not pc_ok):
            warnings.append(
                f"{tag}: PASS as-measured, but profile NOT met "
                f"({'blocking condition deltas' if blocking else 'profile_check failed'})"
            )
        # provisional 目标上拿到 PASS 也必须可见：不得对外引用。
        if not is_supporting and verdict == "PASS":
            metric = metrics.get(mid) or {}
            variant = record.get("catalog_variant")
            effective = (metric.get("variants") or {}).get(variant) if variant else metric
            if isinstance(effective, dict) and effective.get("provisional") is True:
                warnings.append(f"{tag}: PASS against a provisional target; do not quote it")
        check_evidence(tag, record.get("evidence"))

    for i, record in enumerate(measurements):
        check_record(record, i, is_supporting=False)
    for i, record in enumerate(supporting):
        check_record(record, i, is_supporting=True)

    # -------------------------------------------------------------- 覆盖检查
    covered = {r.get("id") for r in measurements if isinstance(r, dict)}
    for mid, metric in metrics.items():
        if metric.get("merged_into"):
            if mid in covered:
                errors.append(f"catalog: {mid} is merged into {metric['merged_into']} but still has records")
            ref = metric["merged_into"]
            if "#" not in ref:
                errors.append(f"catalog: {mid}.merged_into must be '<metric>#<variant>'")
                continue
            target_id, variant = ref.split("#", 1)
            target_metric = metrics.get(target_id)
            if target_metric is None:
                errors.append(f"catalog: {mid}.merged_into points to unknown metric {target_id!r}")
                continue
            variants = target_metric.get("variants") or {}
            if variant not in variants:
                errors.append(f"catalog: {mid}.merged_into variant {variant!r} not found")
                continue
            v = variants[variant]
            for key in ("target", "unit", "stat", "direction"):
                if metric.get(key) != v.get(key):
                    errors.append(
                        f"catalog: {mid}.{key} {metric.get(key)!r} != {ref}.{key} {v.get(key)!r}"
                    )
        elif mid not in covered:
            errors.append(f"catalog: {mid} has no record in measured.json (and is not merged)")

    # -------------------------------------------------------------- 汇总
    def status(verdicts: list[str]) -> str:
        if "FAIL" in verdicts:
            return "FAIL"
        if "PASS" in verdicts:
            return "PASS"
        return "UNMEASURED"

    mid_verdicts: dict[str, list[str]] = {}
    variant_verdicts: dict[tuple[str, str], list[str]] = {}
    profile_met = 0
    profile_total = 0
    for r in measurements:
        if not isinstance(r, dict):
            continue
        mid = r.get("id")
        v = r.get("verdict")
        mid_verdicts.setdefault(mid, []).append(v)
        if v in {"PASS", "FAIL"}:
            variant_verdicts.setdefault((mid, r.get("catalog_variant") or "-"), []).append(v)
            profile_total += 1
            blocking = any(
                isinstance(d, dict) and d.get("severity") == "blocking"
                for d in (r.get("conditions_delta") or [])
            )
            pc = r.get("profile_check")
            pc_ok = True if not isinstance(pc, dict) else bool(pc.get("met"))
            if not blocking and pc_ok:
                profile_met += 1

    counts = {v: sum(1 for r in measurements if isinstance(r, dict) and r.get("verdict") == v)
              for v in ("PASS", "FAIL", "UNMEASURED")}
    scounts = {v: sum(1 for r in supporting if isinstance(r, dict) and r.get("verdict") == v)
               for v in ("PASS", "FAIL", "UNMEASURED")}
    exact = sum(1 for r in measurements if isinstance(r, dict) and r.get("conditions_exact") is True)

    print(f"records: {len(measurements)} measurements "
          f"({counts['PASS']} PASS / {counts['FAIL']} FAIL / {counts['UNMEASURED']} UNMEASURED) "
          f"+ {len(supporting)} supporting "
          f"({scounts['PASS']} PASS / {scounts['FAIL']} FAIL / {scounts['UNMEASURED']} UNMEASURED)")
    print(f"condition-exact records: {exact}; profile-met measured records: "
          f"{profile_met}/{profile_total}")
    print("metric status:")
    for mid in sorted(metrics):
        if mid in merged:
            print(f"  {mid}: MERGED -> {metrics[mid]['merged_into']}")
            continue
        print(f"  {mid}: {status(mid_verdicts.get(mid, []))}")
    print("variant status:")
    for mid in sorted(metrics):
        variants = metrics[mid].get("variants") or {}
        if not variants:
            continue
        print(f"  {mid}:")
        for key, variant in variants.items():
            vs = variant_verdicts.get((mid, key), [])
            flags = ""
            if isinstance(variant, dict) and variant.get("diagnostic"):
                flags += " (diagnostic)"
            if isinstance(variant, dict) and variant.get("provisional") is True:
                flags += " (provisional)"
            print(f"    {key}: {status(vs) if vs else 'UNMEASURED'}{flags}")

    for w in warnings:
        print(f"  WARN {w}")
    if errors:
        for e in errors:
            print(f"  ERROR {e}")
        return 1
    print("OK  measured.json satisfies schema 2 and is consistent with catalog")
    return 0


if __name__ == "__main__":
    sys.exit(main())
