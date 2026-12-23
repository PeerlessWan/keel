"""Lightweight consistency check for the docs set.

Checks: balanced code fences, resolvable relative links, table row integrity.

Usage: python tools/check_docs.py [root]
"""

import re
import sys
import pathlib

LINK_RE = re.compile(r"\]\((?!https?:)([^)#]+)(?:#[^)]*)?\)")
# 行号锚点单独抓一次：LINK_RE 会丢掉 "#..." 部分，只校验文件存在。
# 于是头文件一改（比如 context.h 加 6 行），docs/15 里的 "#L494" 全部错位，
# 而这个脚本照样报 OK —— 2300 个锚点没有任何守卫。
ANCHOR_RE = re.compile(r"\]\((?!https?:)([^)#]+)#L(\d+)(?:-L?(\d+))?\)")
FENCE_RE = re.compile(r"^\s*```", flags=re.M)
FENCE_LINE = "```"

# 只对这些扩展名校验行号上界：代码文件的行号是有意义的，
# 而指向 .md 的 "#L12" 在多数渲染器里根本不是行锚点。
ANCHOR_SUFFIXES = {".h", ".cc", ".cpp", ".c", ".py", ".sh", ".json", ".yaml", ".yml"}


def check(root: pathlib.Path) -> int:
    issues = 0

    # 构建目录里会出现第三方依赖的 README（例如构建过程中拉下来的 npm 包），
    # 它们不是本项目的文档，检查它们只会制造噪声。
    skip = {"build", "target", ".git", "node_modules", ".rks"}
    for md in sorted(root.rglob("*.md")):
        if skip & set(md.parts):
            continue
        # 以点开头的目录是工作区/脚手架（.rks 之类），不是交付文档；
        # 而且它们常常由外部脚本写成别的编码，不该让整棵树检查失败。
        if any(part.startswith(".") for part in md.relative_to(root).parts[:-1]):
            continue
        text = md.read_text(encoding="utf-8")
        rel = md.relative_to(root)

        fences = FENCE_RE.findall(text)
        if len(fences) % 2:
            print(f"UNBALANCED FENCES ({len(fences)}): {rel}")
            issues += 1

        # 只在**代码围栏之外**找链接和锚点。围栏里的 `](` 是代码，不是 Markdown：
        # C++ 的 lambda `[](keel::Level)` 会被 LINK_RE 当成"链接到 keel::Level"，
        # 报成一个不存在的 BROKEN LINK。实测踩到过 4 次（docs/19、docs/23）。
        prose_lines = []
        in_fence = False
        for i, line in enumerate(text.splitlines(), 1):
            if line.lstrip().startswith(FENCE_LINE):
                in_fence = not in_fence
                prose_lines.append((i, ""))  # 围栏行本身也空白掉，保持行号对齐
                continue
            prose_lines.append((i, "" if in_fence else line))

        for line_no, line in prose_lines:
            for m in LINK_RE.finditer(line):
                target = (md.parent / m.group(1)).resolve()
                if not target.exists():
                    print(f"BROKEN LINK: {rel}:{line_no} -> {m.group(1)}")
                    issues += 1

        # 行号锚点的上界检查。下界（>=1）由正则的 \d+ 保证，这里只查越界。
        # 不做"该行是否真的含有那个符号"的语义检查——那需要解析源码，
        # 属于生成器的职责；这里只回答"这个行号还存不存在"。
        for line_no, line in prose_lines:
            for m in ANCHOR_RE.finditer(line):
                target = (md.parent / m.group(1)).resolve()
                if not target.exists() or target.suffix not in ANCHOR_SUFFIXES:
                    continue
                first = int(m.group(2))
                last = int(m.group(3)) if m.group(3) else first
                if last < first:
                    print(f"ANCHOR RANGE REVERSED: {rel}:{line_no} -> {m.group(1)}#L{first}-{last}")
                    issues += 1
                    continue
                try:
                    total = len(target.read_text(encoding="utf-8", errors="replace").splitlines())
                except OSError:
                    continue
                if last > total:
                    print(
                        f"ANCHOR OUT OF RANGE: {rel}:{line_no} -> {m.group(1)}#L{first}"
                        f"{'-L' + str(last) if last != first else ''} (file has {total} lines)"
                    )
                    issues += 1

        # Patch-format leakage: a leading '+' on prose lines renders as literal text.
        in_fence = False
        for i, line in enumerate(text.splitlines(), 1):
            if line.lstrip().startswith(FENCE_LINE):
                in_fence = not in_fence
                continue
            if not in_fence and line.startswith("+"):
                print(f"STRAY PLUS: {rel}:{i}")
                issues += 1

        lines = text.splitlines()
        for i, line in enumerate(lines):
            if not line.startswith("|"):
                continue
            if not line.rstrip().endswith("|"):
                print(f"TABLE ROW NOT CLOSED: {rel}:{i + 1}")
                issues += 1
                continue
            nxt = lines[i + 1] if i + 1 < len(lines) else ""
            body = nxt.replace("|", "").replace(" ", "")
            if nxt.startswith("|") and body and set(body) <= set("-:"):
                if line.count("|") != nxt.count("|"):
                    print(
                        f"TABLE MISMATCH: {rel}:{i + 1} "
                        f"({line.count('|')} vs {nxt.count('|')})"
                    )
                    issues += 1

    print("OK" if issues == 0 else f"{issues} issue(s) found")
    return 1 if issues else 0


if __name__ == "__main__":
    root_dir = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(".")
    sys.exit(check(root_dir))
