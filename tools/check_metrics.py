"""Validate the metric catalog and cross-check it against the documents.

The catalog (metrics/catalog.json) is the single source of truth for numbers.
This tool fails when:
  - the catalog itself is malformed or has duplicate / dangling references
  - a document mentions a metric id that does not exist
  - a catalog metric is never referenced by any document
  - a markdown table cell in the "目标" column disagrees with the catalog

Usage:
    python tools/check_metrics.py [root]
    python tools/check_metrics.py --summary
"""

from __future__ import annotations

import json
import pathlib
import re
import sys

ID_RE = re.compile(r"\bM-[A-Z]+-\d{2}\b")
NUM_RE = re.compile(r"([0-9]+(?:\.[0-9]+)?(?:[eE][-+]?[0-9]+)?)")

UNIT_ALIASES = {
    "µs": "us",
    "μs": "us",
    "us": "us",
    "ms": "ms",
    "s": "s",
    "MB": "MB",
    "KB": "KB",
    "GB/s": "GB/s",
    "msg/s": "msg/s",
    "cycles": "cycles",
    "%": "percent",
    "percent": "percent",
    "ratio": "ratio",
    "count": "count",
}

REQUIRED = {
    "id", "family", "name", "unit", "stat", "kind", "target", "direction",
    "definition", "measurement_point", "workload", "samples_min",
    "conditions", "compare_with", "compare_mode", "gate",
}

# catalog 与 measured 共用同一套条件键；schema 2 起 conditions 必须是对象。
CONDITION_KEYS = {
    "arch", "cpu", "kernel", "load", "isolation", "rt_priority",
    "modality", "samples",
}

FAMILIES = {"latency", "jitter", "determinism", "throughput", "resource",
            "robustness", "comparison"}
KINDS = {"number", "ratio", "zero"}
DIRECTIONS = {"lower_is_better", "higher_is_better"}
GATES = {"blocking", "advisory"}
MODES = {"head_to_head", "self_regression"}
STATS = {"p50", "p90", "p99", "p99.9", "p99.99", "max", "value"}


def load_catalog(root: pathlib.Path) -> dict:
    path = root / "metrics" / "catalog.json"
    return json.loads(path.read_text(encoding="utf-8"))


def validate_catalog(cat: dict) -> list[str]:
    errors: list[str] = []
    workloads = {w["id"] for w in cat.get("workloads", [])}
    seen: set[str] = set()

    for m in cat.get("metrics", []):
        mid = m.get("id", "<missing>")
        missing = REQUIRED - set(m)
        if missing:
            errors.append(f"{mid}: missing fields {sorted(missing)}")
        if mid in seen:
            errors.append(f"{mid}: duplicate id")
        seen.add(mid)

        if m.get("family") not in FAMILIES:
            errors.append(f"{mid}: bad family {m.get('family')!r}")
        if m.get("kind") not in KINDS:
            errors.append(f"{mid}: bad kind {m.get('kind')!r}")
        if m.get("direction") not in DIRECTIONS:
            errors.append(f"{mid}: bad direction {m.get('direction')!r}")
        if m.get("gate") not in GATES:
            errors.append(f"{mid}: bad gate {m.get('gate')!r}")
        if m.get("compare_mode") not in MODES:
            errors.append(f"{mid}: bad compare_mode {m.get('compare_mode')!r}")
        if m.get("stat") not in STATS:
            errors.append(f"{mid}: bad stat {m.get('stat')!r}")
        if m.get("workload") not in workloads:
            errors.append(f"{mid}: unknown workload {m.get('workload')!r}")
        if not isinstance(m.get("samples_min"), int) or m.get("samples_min", 0) <= 0:
            errors.append(f"{mid}: samples_min must be a positive integer")

        conds = m.get("conditions")
        if not isinstance(conds, dict) or set(conds) != CONDITION_KEYS:
            errors.append(f"{mid}: conditions must be an object with keys {sorted(CONDITION_KEYS)}")
        else:
            for key, value in conds.items():
                if isinstance(value, str) and value.strip():
                    continue
                if isinstance(value, (int, float)) and not isinstance(value, bool) and value > 0:
                    continue
                errors.append(f"{mid}: conditions.{key} must be a non-empty string or positive number")

        for vname, v in (m.get("variants") or {}).items():
            vtag = f"{mid}/{vname}"
            for key in ("target", "stat", "unit", "direction", "samples_min", "conditions"):
                if key not in v:
                    errors.append(f"{vtag}: variant missing '{key}'")
            if "target" in v and not isinstance(v["target"], (int, float)):
                errors.append(f"{vtag}: variant target must be numeric")
            if "samples_min" in v and (not isinstance(v["samples_min"], int) or v["samples_min"] <= 0):
                errors.append(f"{vtag}: variant samples_min must be a positive integer")
            # 每一档都是一个独立判据：阈值必须能追到实测或具名文档段落，
            # 不许只有一个数字。gate / cpu_budget_pct 是判据的一部分，一并强制。
            if v.get("gate") not in GATES:
                errors.append(f"{vtag}: variant gate must be one of {sorted(GATES)}, got {v.get('gate')!r}")
            for key in ("basis", "source"):
                value = v.get(key)
                if not (isinstance(value, str) and value.strip()):
                    errors.append(f"{vtag}: variant {key} must be a non-empty string (阈值必须写依据)")
            if "cpu_budget_pct" in v and not (
                isinstance(v["cpu_budget_pct"], (int, float))
                and not isinstance(v["cpu_budget_pct"], bool)
                and v["cpu_budget_pct"] > 0
            ):
                errors.append(f"{vtag}: variant cpu_budget_pct must be a positive number")
            if "criteria" in v:
                if not isinstance(v["criteria"], list) or not v["criteria"]:
                    errors.append(f"{vtag}: variant criteria must be a non-empty list")
            # provisional 必须是显式的、带理由、带缺什么；不允许悄悄挂一个不可能的目标。
            if "provisional" in v and not isinstance(v["provisional"], bool):
                errors.append(f"{vtag}: variant provisional must be a boolean")
            if v.get("provisional") is True:
                reason = v.get("provisional_reason")
                if not (isinstance(reason, str) and reason.strip()):
                    errors.append(f"{vtag}: provisional variant needs provisional_reason")
                missing = v.get("missing")
                if not (isinstance(missing, list) and missing):
                    errors.append(f"{vtag}: provisional variant needs a non-empty missing list")
            vconds = v.get("conditions")
            if not isinstance(vconds, dict) or set(vconds) != CONDITION_KEYS:
                errors.append(f"{vtag}: variant conditions must have keys {sorted(CONDITION_KEYS)}")
            for crit in v.get("criteria", []):
                if not isinstance(crit, dict):
                    errors.append(f"{vtag}: criteria item must be an object")
                    continue
                for key in ("stat", "bound", "direction"):
                    if key not in crit:
                        errors.append(f"{vtag}: criteria item missing '{key}'")
                if "bound" in crit and not isinstance(crit["bound"], (int, float)):
                    errors.append(f"{vtag}: criteria bound must be numeric")
                if crit.get("direction") not in DIRECTIONS:
                    errors.append(f"{vtag}: criteria direction is invalid")

        if "provisional" in m and not isinstance(m["provisional"], bool):
            errors.append(f"{mid}: provisional must be a boolean")
        if m.get("provisional") is True:
            reason = m.get("provisional_reason")
            if not (isinstance(reason, str) and reason.strip()):
                errors.append(f"{mid}: provisional metric needs provisional_reason")
        if "basis" in m and not (isinstance(m["basis"], str) and m["basis"].strip()):
            errors.append(f"{mid}: basis must be a non-empty string when present")

        target = m.get("target")
        if not isinstance(target, (int, float)):
            errors.append(f"{mid}: target must be numeric")
        elif m.get("kind") == "zero" and target != 0:
            errors.append(f"{mid}: kind=zero requires target 0")
        elif m.get("kind") == "ratio" and not (0 <= target <= 1):
            errors.append(f"{mid}: kind=ratio requires target in [0, 1]")

        if m.get("compare_mode") == "head_to_head" and not m.get("compare_with"):
            errors.append(f"{mid}: head_to_head needs compare_with")

    for w in cat.get("workloads", []):
        for mid in w.get("used_by", []):
            if mid not in seen:
                errors.append(f"workload {w['id']}: references unknown metric {mid}")

    return errors


def parse_tables(text: str) -> list[list[list[str]]]:
    """Return all markdown tables as lists of rows (cells stripped)."""
    tables: list[list[list[str]]] = []
    current: list[list[str]] = []
    in_fence = False

    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            in_fence = not in_fence
            if current:
                tables.append(current)
                current = []
            continue
        if in_fence:
            continue
        if line.startswith("|") and line.rstrip().endswith("|"):
            cells = [c.strip() for c in line.strip().strip("|").split("|")]
            current.append(cells)
        else:
            if current:
                tables.append(current)
                current = []
    if current:
        tables.append(current)
    return tables


def normalize_unit(token: str) -> str | None:
    return UNIT_ALIASES.get(token)


def check_docs(root: pathlib.Path, cat: dict) -> tuple[list[str], set[str]]:
    errors: list[str] = []
    known = {m["id"]: m for m in cat["metrics"]}
    referenced: set[str] = set()

    for path in sorted(root.rglob("*.md")):
        # 与 check_docs.py 一致：跳过构建产物、依赖，以及以点开头的工作目录
        # （.rks 之类由外部脚本写成 UTF-16，不该让台账校验失败）。
        if {"build", "target", "node_modules", ".git"} & set(path.parts):
            continue
        rel = path.relative_to(root)
        if any(part.startswith(".") for part in rel.parts[:-1]):
            continue
        text = path.read_text(encoding="utf-8")

        for mid in ID_RE.findall(text):
            referenced.add(mid)
            if mid not in known:
                errors.append(f"{rel}: unknown metric id {mid}")

        for table in parse_tables(text):
            if len(table) < 3:
                continue
            header = table[0]
            if "目标" not in header:
                continue
            col = header.index("目标")
            for row in table[2:]:
                if not row or not ID_RE.fullmatch(row[0]):
                    continue
                mid = row[0]
                if mid not in known or col >= len(row):
                    continue
                cell = row[col]
                num = NUM_RE.search(cell)
                if not num:
                    errors.append(f"{rel}: {mid} 目标单元格无数值: {cell!r}")
                    continue
                value = float(num.group(1))
                expected = float(known[mid]["target"])
                if abs(value - expected) > max(1e-9, abs(expected) * 1e-6):
                    errors.append(
                        f"{rel}: {mid} 目标值 {value:g} 与 catalog {expected:g} 不一致"
                    )
                unit_tokens = [
                    t for t in re.findall(r"[A-Za-zµμ%/]+", cell)
                    if normalize_unit(t)
                ]
                if unit_tokens:
                    got = normalize_unit(unit_tokens[0])
                    want = known[mid]["unit"]
                    if got != want:
                        errors.append(
                            f"{rel}: {mid} 单位 {unit_tokens[0]!r} 与 catalog {want!r} 不一致"
                        )

    orphans = set(known) - referenced
    for mid in sorted(orphans):
        errors.append(f"catalog: {mid} 未被任何文档引用")

    return errors, referenced


def summary(cat: dict) -> None:
    rows = sorted(cat["metrics"], key=lambda m: m["id"])
    print(f"{'ID':<10} {'family':<12} {'stat':<7} {'target':>12} {'unit':<7} gate")
    print("-" * 62)
    for m in rows:
        print(
            f"{m['id']:<10} {m['family']:<12} {m['stat']:<7} "
            f"{m['target']:>12g} {m['unit']:<7} {m['gate']}"
        )
    print(f"\n{len(rows)} metrics, {len(cat['workloads'])} workloads")


def main(argv: list[str]) -> int:
    root = pathlib.Path(".")
    if "--summary" in argv:
        summary(load_catalog(root))
        return 0
    if len(argv) > 1 and not argv[1].startswith("-"):
        root = pathlib.Path(argv[1])

    cat = load_catalog(root)
    errors = validate_catalog(cat)
    doc_errors, referenced = check_docs(root, cat)
    errors += doc_errors

    if errors:
        for e in errors:
            print(f"ERROR  {e}")
        print(f"\n{len(errors)} problem(s)")
        return 1

    head = sum(1 for m in cat["metrics"] if m["compare_mode"] == "head_to_head")
    print(
        f"OK  {len(cat['metrics'])} metrics, {head} head-to-head, "
        f"{len(referenced)} referenced in docs"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
