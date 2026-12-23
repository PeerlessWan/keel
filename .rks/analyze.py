"""Analyse the RK3588 soak run: internal invariants + external 60 s samples + freq residency.

Inputs  (.rks/data/): rks30.log, rks30.csv, freq_t03.txt, freq_end.txt
Output  (stdout)    : markdown tables used by docs/37-rk3588-soak.md
"""

import pathlib
import re
import statistics as st
import sys

data = pathlib.Path(__file__).resolve().parent / "data"
TAG = sys.argv[1] if len(sys.argv) > 1 else "rks30"
log_path = data / f"{TAG}.log"
csv_path = data / f"{TAG}.csv"

print(f"# analysis for {TAG}\n")


def read(path):
    try:
        return path.read_text(encoding="utf-8", errors="replace").splitlines()
    except FileNotFoundError:
        return []


# ---------------------------------------------------------------- internal log
log = read(log_path)
print(f"log lines: {len(log)}")


def kv(line, key):
    m = re.search(rf"{key}=([-+0-9.]+)", line)
    return float(m.group(1)) if m else None


progress = []
for line in log:
    m = re.match(r"\[t=\s*(\d+)s\] frames=(\d+) rate=([\d.]+)/s p99=([\d.]+)us "
                 r"ws=([\d.]+)MB handles=(\d+) evicted=(\d+) torn=(\d+)", line)
    if m:
        progress.append(dict(t=int(m.group(1)), frames=int(m.group(2)), rate=float(m.group(3)),
                             p99=float(m.group(4)), ws=float(m.group(5)), handles=int(m.group(6)),
                             evicted=int(m.group(7)), torn=int(m.group(8))))

viol = [ln for ln in log if "INVARIANT VIOLATED" in ln]
print(f"progress samples: {len(progress)}, violations printed: {len(viol)}")

summary = {}
for line in log:
    m = re.match(r"\s{2}([a-z ]+?)\s*:\s*(.+)$", line)
    if m:
        summary.setdefault(m.group(1).strip(), []).append(m.group(2))

print("\n## summary block (verbatim)\n")
in_sum = False
for line in log:
    if line.startswith("[summary]"):
        in_sum = True
    if in_sum:
        print(line)

# ---------------------------------------------------------------- external csv
rows = []
csv_lines = read(csv_path)


def norm(line):
    return re.sub(r"\s+", " ", line.strip())


for line in csv_lines[1:]:
    f = norm(line).split(",")
    if len(f) < 16 or not f[0].strip().isdigit():
        continue
    # 进程退出后 monitor 还会写一行（字段全空、pid_alive=0）：那是收尾，不是采样点。
    if not f[2].strip():
        print(f"(skipped post-exit monitor row: t={f[1]} alive={f[17]})")
        continue
    rows.append(dict(
        t=int(f[1]), rss=int(f[2]), threads=int(f[3]), vol=int(f[4]), nonvol=int(f[5]),
        fds=int(f[6]), shm=int(f[7]), soak_shm=int(f[8]), keel_shm=int(f[9]),
        l1=float(f[10]), l5=float(f[11]), l15=float(f[12]),
        busy=float(f[13]) if f[13].strip() else None,
        temps=[int(x) for x in f[14].split(";") if x.strip()],
        freqs=[int(x) for x in f[15].split(";") if x.strip()],
        cool=[int(x) for x in f[16].split(";") if x.strip()],
        alive=int(f[17]),
    ))
print(f"\nexternal csv rows: {len(rows)}")

if rows:
    first, last = rows[0], rows[-1]
    span_min = (last["t"] - first["t"]) / 60.0
    print(f"span: {span_min:.1f} min, t0={first['t']}, tN={last['t']}\n")


def slope_per_hour(vals, times_s):
    if len(vals) < 3:
        return 0.0
    n = len(vals)
    mx = sum(times_s) / n
    my = sum(vals) / n
    num = sum((t - mx) * (v - my) for t, v in zip(times_s, vals))
    den = sum((t - mx) ** 2 for t in times_s)
    return 0.0 if den == 0 else num / den * 3600.0


if rows:
    ts = [r["t"] for r in rows]
    print("## external metrics trend (60 s grid)\n")
    print("| metric | first | last | min | max | slope/h |")
    print("|---|---|---|---|---|---|")
    spec = [
        ("VmRSS KB", [r["rss"] for r in rows], 0),
        ("Threads", [r["threads"] for r in rows], 0),
        ("fd count", [r["fds"] for r in rows], 0),
        ("voluntary ctxt sw", [r["vol"] for r in rows], 0),
        ("nonvol ctxt sw", [r["nonvol"] for r in rows], 0),
        ("/dev/shm entries", [r["shm"] for r in rows], 0),
        ("/dev/shm keel*", [r["keel_shm"] for r in rows], 0),
        ("load1", [r["l1"] for r in rows], 2),
        ("cpu busy %", [r["busy"] for r in rows if r["busy"] is not None], 1),
        ("max temp m°C", [max(r["temps"]) for r in rows], 0),
        ("bigcore0 m°C", [r["temps"][1] for r in rows], 0),
        ("cooling states (sum)", [sum(r["cool"]) for r in rows], 0),
        ("big freq kHz (cpu4)", [r["freqs"][1] for r in rows], 0),
    ]
    for name, vals, nd in spec:
        clean = [v for v in vals if v is not None]
        if not clean:
            continue
        sl = slope_per_hour(clean, ts[: len(clean)])
        fmt = f"{{:.{nd}f}}"
        print(f"| {name} | " + fmt.format(clean[0]) + " | " + fmt.format(clean[-1]) + " | " +
              fmt.format(min(clean)) + " | " + fmt.format(max(clean)) + " | " +
              (f"{sl:+.1f}" if nd == 0 else f"{sl:+.2f}") + " |")

    # per-zone temperature stats
    print("\n| thermal zone | first | max | last |")
    print("|---|---|---|---|")
    names = ["soc", "bigcore0", "bigcore1", "littlecore", "center", "gpu", "npu"]
    for i, nm in enumerate(names):
        vals = [r["temps"][i] for r in rows if len(r["temps"]) > i]
        if vals:
            print(f"| {nm} | {vals[0]/1000:.1f} °C | {max(vals)/1000:.1f} °C | "
                  f"{vals[-1]/1000:.1f} °C |")

    print("\n### full external table\n")
    print("| t s | RSS KB | thr | fd | shm | vol_csw | nonvol | load1 | busy% | soc | big0 | "
          "big1 | ltl | gpu | big freq | cool |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for r in rows:
        tm = r["temps"]
        fr = r["freqs"]
        print(f"| {r['t']} | {r['rss']} | {r['threads']} | {r['fds']} | {r['keel_shm']} | "
              f"{r['vol']} | {r['nonvol']} | {r['l1']:.2f} | "
              f"{'' if r['busy'] is None else format(r['busy'], '.1f')} | "
              f"{tm[0]/1000:.1f} | {tm[1]/1000:.1f} | {tm[2]/1000:.1f} | {tm[3]/1000:.1f} | "
              f"{tm[5]/1000:.1f} | {fr[1] if len(fr) > 1 else ''} | {sum(r['cool'])} |")

# ---------------------------------------------------------------- internal series
if progress:
    print("\n## internal 10 s series\n")
    t0 = progress[0]["t"]
    ws = [p["ws"] for p in progress]
    print(f"samples={len(progress)} t={t0}..{progress[-1]['t']}s ws min/max="
          f"{min(ws)}/{max(ws)} MB (delta {1000*(ws[-1]-ws[0]):+.0f} KB), "
          f"handles {progress[0]['handles']}->{progress[-1]['handles']}, "
          f"frames {progress[0]['frames']}->{progress[-1]['frames']}")
    n = len(progress)
    third = max(1, n // 3)
    def seg(vals):
        return st.mean(vals) if vals else 0.0
    print(f"rate: first third {seg([p['rate'] for p in progress[:third]]):.1f}/s, "
          f"last third {seg([p['rate'] for p in progress[-third:]]):.1f}/s")
    print(f"p99 : first third {seg([p['p99'] for p in progress[:third]]):.2f}us, "
          f"last third {seg([p['p99'] for p in progress[-third:]]):.2f}us")
    print(f"rate min/max over run: {min(p['rate'] for p in progress):.1f} / "
          f"{max(p['rate'] for p in progress):.1f}")
    print(f"p99  min/max over run: {min(p['p99'] for p in progress):.2f} / "
          f"{max(p['p99'] for p in progress):.2f} us")

    print("\n| t s | frames | rate/s | p99 us | ws MB | handles | evicted | torn |")
    print("|---|---|---|---|---|---|---|---|")
    for p in progress[::3]:
        print(f"| {p['t']} | {p['frames']} | {p['rate']:.1f} | {p['p99']:.2f} | {p['ws']} | "
              f"{p['handles']} | {p['evicted']} | {p['torn']} |")


# ---------------------------------------------------------------- freq residency
def parse_freq(path):
    out = {}
    cur = None
    for line in read(path):
        m = re.match(r"== (\S+) cpus=(\S+(?: \d+)*) governor=(\S+) ==", line)
        if m:
            cur = m.group(2).replace(" ", "-")
            out[cur] = {}
            continue
        m = re.match(r"(\d+)\s+(\d+)$", line.strip())
        if m and cur:
            out[cur][int(m.group(1))] = int(m.group(2))
    return out


before = parse_freq(data / "freq_t03.txt")
after = parse_freq(data / "freq_end.txt")
if before and after:
    print("\n## frequency residency over the sampled window\n")
    print("| policy | freq MHz | ms in window | share |")
    print("|---|---|---|---|")
    for pol in after:
        if pol not in before:
            continue
        delta = {f: after[pol].get(f, 0) - before[pol].get(f, 0) for f in after[pol]}
        total = sum(v for v in delta.values() if v > 0)
        for f in sorted(delta, reverse=True):
            v = delta[f]
            if v <= 0:
                continue
            print(f"| cpu{pol} | {f/1000:.0f} | {v/1000:.1f} s | {100*v/total:.1f}% |")
        mean = sum(f * v for f, v in delta.items() if v > 0) / total if total else 0
        print(f"| cpu{pol} | **mean** | {total/1000:.1f} s | {mean/1000:.0f} MHz |")
