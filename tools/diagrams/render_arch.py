"""Render the Keel layered architecture diagram to PNG.

Usage: python tools/diagrams/render_arch.py <output.png>
Requires Pillow.
"""

import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

W, H = 1680, 1020
BG = "#FFFFFF"
INK = "#1F2933"
MUTED = "#5B6B7F"

STYLE = {
    "own":   {"fill": "#E6F2EA", "line": "#2E7D5B", "label": "自研 · 差异化"},
    "reuse": {"fill": "#ECEFF4", "line": "#7B8794", "label": "复用 · 不自研"},
    "cross": {"fill": "#FCF2DF", "line": "#B8860B", "label": "横切能力"},
}

FONT_CANDIDATES = [
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msyhbd.ttc",
    r"C:\Windows\Fonts\simhei.ttf",
    r"C:\Windows\Fonts\simsun.ttc",
]


def load_font(size: int, bold: bool = False):
    names = [r"C:\Windows\Fonts\msyhbd.ttc"] if bold else []
    for path in names + FONT_CANDIDATES:
        try:
            return ImageFont.truetype(path, size)
        except OSError:
            continue
    return ImageFont.load_default(size)


def rounded(draw, box, radius, fill, outline, width=2):
    draw.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def centered(draw, box, text, font, fill=INK):
    x0, y0, x1, y1 = box
    tw = draw.textlength(text, font=font)
    th = font.size
    draw.text((x0 + (x1 - x0 - tw) / 2, y0 + (y1 - y0 - th) / 2 - th * 0.12), text, font=font, fill=fill)


def draw_box(draw, box, text, font, kind, radius=8):
    st = STYLE[kind]
    rounded(draw, box, radius, st["fill"], st["line"])
    centered(draw, box, text, font, INK)


def split_row(items, x0, x1, gap):
    """Distribute items evenly across [x0, x1] with equal widths."""
    n = len(items)
    total_gap = gap * (n - 1)
    w = (x1 - x0 - total_gap) / n
    return [(x0 + i * (w + gap), x0 + i * (w + gap) + w) for i in range(n)]


LAYERS = [
    ("L6", "工具链", "own", [
        ("keelctl", "own"), ("keel-gen", "own"), ("keel-rec / replay", "own"),
        ("keel-studio", "own"), ("keel-bench", "own"), ("keel-analyze", "own"),
    ]),
    ("L5", "语言绑定", "own", [
        ("C++17 原生", "own"), ("C ABI（唯一边界）", "own"), ("Rust（工具链 / 组件）", "own"),
    ]),
    ("L4", "框架服务", "own", [
        ("Graph / Deployment", "own"), ("Component 生命周期", "own"), ("Parameter", "own"),
        ("Health / Supervisor", "own"), ("Recorder", "own"), ("Clock", "own"),
    ]),
    ("L3", "执行", "own", [
        ("Executor", "own"), ("Scheduler（TT / RMA）", "own"), ("WorkQueue", "own"), ("Affinity", "own"),
    ]),
    ("L2", "通信语义", "own", [
        ("Channel / QoS 契约", "own"), ("Service", "own"), ("TypeRegistry", "own"), ("Discovery", "own"),
    ]),
    ("L1", "传输（可插拔）", "own", [
        ("进程内直调", "own"), ("SHM\n自研环形", "own"), ("QUIC\nngtcp2", "reuse"),
        ("RDMA\n按需·未选型", "reuse"), ("DDS / Zenoh\n进程外网关", "reuse"),
    ]),
    ("L0", "OS 抽象 PAL", "own", [
        ("线程 / 亲和", "own"), ("内存 / 锁页", "own"), ("时间 / gPTP", "own"),
        ("共享内存", "own"), ("通知 / 信号", "own"),
    ]),
]


def main(out_path: Path):
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)

    f_title = load_font(42, bold=True)
    f_sub = load_font(19)
    f_layer = load_font(21, bold=True)
    f_layer_sub = load_font(15)
    f_box = load_font(17)
    f_legend = load_font(17)
    f_note = load_font(16)

    # Header
    d.text((48, 34), "Keel 架构总览", font=f_title, fill=INK)
    d.text((50, 88), "自研契约 / 确定性 / 证据三层  ·  传输与生态复用  ·  依赖严格单向", font=f_sub, fill=MUTED)

    # Geometry
    left_gutter = 150
    x0, x1 = 186, 1420
    top = 140
    heights = [64, 64, 84, 74, 84, 96, 96]
    gap = 16

    y = top
    for (code, name, kind, items), h in zip(LAYERS, heights):
        # layer label
        st = STYLE[kind]
        d.rounded_rectangle((48, y, left_gutter, y + h), radius=8, fill=st["fill"], outline=st["line"], width=2)
        tw = d.textlength(code, font=f_layer)
        d.text((48 + (left_gutter - 48 - tw) / 2, y + 10), code, font=f_layer, fill=st["line"])
        nw = d.textlength(name, font=f_layer_sub)
        d.text((48 + (left_gutter - 48 - nw) / 2, y + h - 28), name, font=f_layer_sub, fill=MUTED)

        # container
        d.rounded_rectangle((x0 - 12, y, x1 + 12, y + h), radius=10, outline="#D6DCE5", width=2, fill="#FBFCFE")

        n = len(items)
        g = 12
        widths = (x1 - x0 - g * (n - 1)) / n
        for i, (text, ikind) in enumerate(items):
            bx0 = x0 + i * (widths + g)
            box = (bx0, y + 8, bx0 + widths, y + h - 8)
            st2 = STYLE[ikind]
            rounded(d, box, 7, st2["fill"], st2["line"], width=2)
            lines = text.split("\n")
            if len(lines) == 1:
                centered(d, box, text, f_box, INK)
            else:
                lh = f_box.size + 6
                total = lh * len(lines)
                ty = box[1] + (box[3] - box[1] - total) / 2
                for ln in lines:
                    lw = d.textlength(ln, font=f_box)
                    d.text((box[0] + (box[2] - box[0] - lw) / 2, ty), ln, font=f_box, fill=INK)
                    ty += lh

        y += h + gap

    # Cross-cutting band (right)
    band_x0, band_x1 = 1448, 1632
    d.rounded_rectangle((band_x0, top, band_x1, y - gap), radius=10, fill=STYLE["cross"]["fill"],
                        outline=STYLE["cross"]["line"], width=2)
    bw = d.textlength("横切能力", font=f_layer)
    d.text((band_x0 + (band_x1 - band_x0 - bw) / 2, top + 14), "横切能力", font=f_layer,
           fill=STYLE["cross"]["line"])
    cross_items = ["Security", "ACL / 加密", "Observability", "trace / metric", "Config", "分层 + 热更新"]
    ty = top + 58
    for i, item in enumerate(cross_items):
        font = f_box if i % 2 == 0 else f_layer_sub
        col = INK if i % 2 == 0 else MUTED
        twi = d.textlength(item, font=font)
        d.text((band_x0 + (band_x1 - band_x0 - twi) / 2, ty), item, font=font, fill=col)
        ty += 34 if i % 2 == 0 else 42

    # Legend
    ly = y - gap + 30
    lx = 48
    for kind in ("own", "reuse", "cross"):
        st = STYLE[kind]
        d.rounded_rectangle((lx, ly, lx + 26, ly + 26), radius=6, fill=st["fill"], outline=st["line"], width=2)
        d.text((lx + 36, ly + 3), st["label"], font=f_legend, fill=MUTED)
        lx += 36 + d.textlength(st["label"], font=f_legend) + 46

    # Note
    d.text((48, H - 46),
           "依赖方向：上层 → 下层单向。下层只能通过注册的接口回调访问上层 —— 这是 ASIL 免于干扰（FFI）论证的前提。",
           font=f_note, fill=MUTED)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    img.save(out_path, "PNG")
    print(f"written: {out_path} ({img.width}x{img.height})")


if __name__ == "__main__":
    dest = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("docs/assets/architecture.png")
    main(dest)
