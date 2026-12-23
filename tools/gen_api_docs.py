#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 include/keel 下的头文件生成 Markdown API 参考。

用法:
    python tools/gen_api_docs.py --include include/keel --out docs/23-api-reference.md

设计约束:
- 不依赖 libclang: 先用一个小扫描器把注释 / 字符串 / 预处理指令掩码，再用
  正则识别 namespace / class / struct / enum / 函数，并用括号配对跳过函数体。
- 解析失败时优雅退化: 无法配对的片段原样放进 ```cpp 代码块，绝不崩溃或静默丢弃。
- 幂等: 不写入时间戳，所有集合按固定顺序输出，同一输入逐字节相同。
- 按模块分组输出（MODULE_GROUPS），未登记的头文件落到「其它」组，不会静默丢节。
- 排除 private / protected 区段、`namespace detail` 与 `*_detail` 命名空间、
  `detail/` 与 `test/` 目录下的私有头（可用 --exclude-dir 覆盖）、
  #include / static_assert / 前向声明 / 类外成员定义 / 类外嵌套类型定义。
"""

from __future__ import annotations

import argparse
import bisect
import os
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

# ---------------------------------------------------------------------------
# 数据模型
# ---------------------------------------------------------------------------


@dataclass
class Member:
    kind: str  # method | field | alias | nested
    signature: str
    doc: list[str]
    line: int
    anchor: str = ""
    type_kind: str = ""
    type_name: str = ""


@dataclass
class EnumValue:
    name: str
    value: str
    doc: list[str]
    line: int


@dataclass
class Item:
    kind: str  # class | struct | union | enum
    name: str
    qualname: str
    header: str
    line: int
    end_line: int
    doc: list[str] = field(default_factory=list)
    template: str = ""
    bases: str = ""
    value_type: str = ""
    members: list[Member] = field(default_factory=list)
    children: list["Item"] = field(default_factory=list)
    values: list[EnumValue] = field(default_factory=list)
    anchor: str = ""
    signature: str = ""

    @property
    def display_qualname(self) -> str:
        """标题/目录/索引里显示的名字：模板类补上模板实参名。

        `qualname` 本身保持不含实参（锚点由它推导，改标题不能改锚点）；
        显式特化的名字在源码里已经带 `<...>`，此时不再追加。
        """

        if "<" in self.qualname:
            return self.qualname
        return self.qualname + template_arg_names(self.template)


@dataclass
class SimpleItem:
    """命名空间作用域的简单条目: 自由函数 / 常量 / 别名 / 宏。"""

    kind: str
    name: str
    signature: str
    doc: list[str]
    line: int
    header: str
    qualname: str = ""


@dataclass
class HeaderDoc:
    relpath: str
    module_path: str
    abs_path: str
    line_count: int
    summary: str
    anchor: str = ""
    items: list[Item] = field(default_factory=list)
    functions: list[SimpleItem] = field(default_factory=list)
    constants: list[SimpleItem] = field(default_factory=list)
    aliases: list[SimpleItem] = field(default_factory=list)
    macros: list[SimpleItem] = field(default_factory=list)
    skipped_defs: int = 0
    warnings: list[str] = field(default_factory=list)


# ---------------------------------------------------------------------------
# 词法掩码: 注释 / 字符串 / 预处理指令
# ---------------------------------------------------------------------------


@dataclass
class Comment:
    start: int
    end: int
    style: str  # line | block
    text: str


def mask_source(text: str) -> tuple[str, list[Comment]]:
    """把注释与字符串内容替换为空格，保留换行与字符偏移。

    返回 (masked_text, comments)。comments 保留注释文本，供字段行尾注释使用。
    """

    chars = list(text)
    n = len(text)
    comments: list[Comment] = []
    i = 0
    state = "code"

    while i < n:
        c = text[i]
        if state == "code":
            if c == "/" and i + 1 < n and text[i + 1] == "/":
                start = i
                j = text.find("\n", i)
                if j < 0:
                    j = n
                text_ = text[i + 2 : j]
                if text_.startswith("/<"):
                    text_ = text_[2:]
                elif text_.startswith("/"):
                    # 支持 ///< 与 ///
                    text_ = text_[1:]
                    if text_.startswith("<"):
                        text_ = text_[1:]
                comments.append(Comment(start, j, "line", text_.strip()))
                for k in range(i, j):
                    chars[k] = " "
                i = j
                continue
            if c == "/" and i + 1 < n and text[i + 1] == "*":
                start = i
                j = text.find("*/", i + 2)
                if j < 0:
                    j = n - 2
                body = text[i + 2 : j]
                comments.append(Comment(start, j + 2, "block", clean_block_comment(body)))
                for k in range(i, min(j + 2, n)):
                    if chars[k] != "\n":
                        chars[k] = " "
                i = min(j + 2, n)
                continue
            if c == "R" and i + 1 < n and text[i + 1] == '"':
                # 原始字符串 R"delim(...)delim"
                delim_start = i + 2
                paren = text.find("(", delim_start)
                if paren >= 0:
                    delim = text[delim_start:paren]
                    closing = ")" + delim + '"'
                    end = text.find(closing, paren + 1)
                    if end < 0:
                        end = n - len(closing)
                    end += len(closing)
                    for k in range(i, end):
                        if chars[k] != "\n":
                            chars[k] = " "
                    i = end
                    continue
            if c == '"':
                chars[i] = " "
                i += 1
                state = "string"
                continue
            if c == "'":
                chars[i] = " "
                i += 1
                state = "char"
                continue
            i += 1
            continue

        if state == "line":
            if c == "\n":
                state = "code"
            else:
                chars[i] = " "
            i += 1
            continue

        if state == "block":
            if c == "*" and i + 1 < n and text[i + 1] == "/":
                chars[i] = chars[i + 1] = " "
                i += 2
                state = "code"
            else:
                if c != "\n":
                    chars[i] = " "
                i += 1
            continue

        if state in ("string", "char"):
            quote = '"' if state == "string" else "'"
            if c == "\\":
                chars[i] = " "
                if i + 1 < n and text[i + 1] != "\n":
                    chars[i + 1] = " "
                i += 2
            elif c == quote:
                chars[i] = " "
                i += 1
                state = "code"
            else:
                if c != "\n":
                    chars[i] = " "
                i += 1
            continue

    return "".join(chars), comments


def clean_block_comment(body: str) -> str:
    lines = []
    for raw in body.splitlines():
        line = raw.strip()
        if line.startswith("*"):
            line = line[1:].lstrip()
        lines.append(line.rstrip())
    while lines and not lines[0]:
        lines.pop(0)
    while lines and not lines[-1]:
        lines.pop()
    return "\n".join(lines)


def blank_directives(masked: str) -> str:
    """把预处理行（含续行）替换为空格，避免宏体里的括号干扰配平。"""

    lines = masked.split("\n")
    i = 0
    while i < len(lines):
        if re.match(r"^[ \t]*#", lines[i]):
            continued = lines[i].rstrip().endswith("\\")
            lines[i] = " " * len(lines[i])
            while continued and i + 1 < len(lines):
                i += 1
                continued = lines[i].rstrip().endswith("\\")
                lines[i] = " " * len(lines[i])
        i += 1
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 通用文本工具
# ---------------------------------------------------------------------------


def normalize_ws(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def strip_signature_noise(sig: str) -> str:
    sig = normalize_ws(sig)
    sig = re.sub(r"\bKEEL_CAPI_API\b\s*", "", sig)
    sig = re.sub(r"\bKEEL_NODISCARD\b\s*", "", sig)
    sig = re.sub(r"^inline\s+", "", sig)
    return sig.rstrip(";").strip()


def clean_function_signature(sig: str) -> str:
    """去掉构造函数的初始化列表，只保留参数表与限定符。"""

    p = find_top_level_paren(sig)
    if p < 0:
        return sig
    close = match_paren(sig, p)
    if close < 0:
        return sig
    rest = sig[close + 1 :]
    depth = 0
    cut = -1
    for i, c in enumerate(rest):
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth = max(0, depth - 1)
        elif c == ":" and depth == 0 and not (i + 1 < len(rest) and rest[i + 1] == ":"):
            cut = i
            break
    if cut >= 0:
        rest = rest[:cut]
    return (sig[: close + 1] + rest).strip()


def find_top_level_paren(text: str) -> int:
    """返回第一个不在模板实参里的 '('；忽略 operator< 之类的比较。"""

    angle = 0
    for i, c in enumerate(text):
        if c == "<":
            prev = text[i - 1] if i > 0 else ""
            if angle > 0:
                angle += 1
            elif prev.isalnum() or prev in "_:>.":
                angle += 1
        elif c == ">":
            if angle > 0:
                angle -= 1
        elif c == "(" and angle == 0:
            return i
    return -1


def match_paren(text: str, open_pos: int) -> int:
    depth = 0
    for i in range(open_pos, len(text)):
        if text[i] == "(":
            depth += 1
        elif text[i] == ")":
            depth -= 1
            if depth == 0:
                return i
    return -1


def find_top_level_char(text: str, ch: str, start: int, end: int) -> int:
    angle = 0
    paren = 0
    for i in range(start, min(end, len(text))):
        c = text[i]
        if c == "<":
            prev = text[i - 1] if i > 0 else ""
            if angle > 0:
                angle += 1
            elif prev.isalnum() or prev in "_:>.":
                angle += 1
        elif c == ">":
            if angle > 0:
                angle -= 1
        elif c == "(":
            paren += 1
        elif c == ")":
            paren = max(0, paren - 1)
        elif c == ch and angle == 0 and paren == 0:
            return i
    return -1


def find_init_colon(sig: str) -> int:
    """找构造函数初始化列表的冒号；跳过 `::`（std::string 之类）里的冒号。"""

    angle = 0
    paren = 0
    for i in range(len(sig)):
        c = sig[i]
        if c == "<":
            prev = sig[i - 1] if i > 0 else ""
            if angle > 0:
                angle += 1
            elif prev.isalnum() or prev in "_:>.":
                angle += 1
        elif c == ">":
            if angle > 0:
                angle -= 1
        elif c == "(":
            paren += 1
        elif c == ")":
            paren = max(0, paren - 1)
        elif c == ":" and angle == 0 and paren == 0:
            if (i + 1 < len(sig) and sig[i + 1] == ":") or (i > 0 and sig[i - 1] == ":"):
                continue
            return i
    return -1


def has_top_level_paren(text: str) -> bool:
    return find_top_level_paren(text) >= 0


def looks_like_function(sig: str) -> bool:
    s = sig.strip()
    if not s:
        return False
    if re.search(r"\boperator\s*(?:\(\)|[^\s(]+)", s):
        return True
    p = find_top_level_paren(s)
    if p < 0:
        return False
    eq = find_top_level_char(s, "=", 0, p)
    if eq >= 0:
        tail = s[eq + 1 :].strip()
        if tail not in ("default", "delete", "0"):
            return False
    close = match_paren(s, p)
    if close < 0:
        return False
    rest = s[close + 1 :].strip()
    if rest.startswith(("(", "[", ">")):
        return False
    return True


def function_name(sig: str, template: str = "") -> str:
    s = sig.strip()
    if template:
        s = s.strip()
    if re.search(r"\boperator\s*\(\)", s):
        return "operator()"
    m = re.search(r"\boperator\s*([^\s(]+)", s)
    if m:
        return "operator" + m.group(1)
    p = find_top_level_paren(s)
    if p < 0:
        return ""
    head = s[:p].rstrip()
    m = re.search(r"(~?[A-Za-z_]\w*)$", head)
    return m.group(1) if m else ""


def qualified_member_definition(sig: str) -> bool:
    """判断命名空间作用域的语句是否是 `Class::Method` 的类外定义。"""

    p = find_top_level_paren(sig)
    head = sig[:p] if p >= 0 else sig
    head = normalize_ws(head)
    if re.search(r"\b[A-Z]\w*\s*::\s*[~A-Za-z_]", head):
        return True
    m = re.search(r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*$", head)
    if m and "::" in m.group(1):
        return True
    return False


def split_top_level(text: str, separator: str = ",") -> list[tuple[int, int]]:
    parts: list[tuple[int, int]] = []
    depth = 0
    start = 0
    for i, c in enumerate(text):
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth = max(0, depth - 1)
        elif c == separator and depth == 0:
            parts.append((start, i))
            start = i + 1
    parts.append((start, len(text)))
    return parts


def split_template_params(body: str) -> list[str]:
    """按顶层逗号切模板形参表；`<>` 只在像模板实参时计深度。

    与 `find_top_level_paren` 同一套启发式：`<` 前是空白时不当作模板实参
    （`(a < b)` 这类默认实参里的比较不会被误算成尖括号嵌套）。
    """

    parts: list[str] = []
    depth = 0
    start = 0
    for i, c in enumerate(body):
        if c == "<":
            prev = body[i - 1] if i > 0 else ""
            if prev.isalnum() or prev in "_:>.":
                depth += 1
        elif c == ">":
            depth = max(0, depth - 1)
        elif c == "," and depth == 0:
            parts.append(body[start:i])
            start = i + 1
    parts.append(body[start:])
    return parts


def template_arg_names(template: str) -> str:
    """从 `template <typename T, int N = 3>` 里取出形参名，返回 `<T, N>`。

    解析不出来时返回空串（宁可不显示，也不显示错的名字）：显式特化
    （`template <>`）本来就没有形参名。
    """

    start = template.find("<")
    if start < 0:
        return ""
    # 第一个 `<` 是模板形参表的开口；表内的 `<` 仍用「前一个字符像标识符」
    # 的启发式，避免把默认实参里的 `(1 < 2)` 算成嵌套。
    depth = 1
    end = -1
    for i in range(start + 1, len(template)):
        c = template[i]
        if c == "<":
            prev = template[i - 1]
            if prev.isalnum() or prev in "_:>.":
                depth += 1
        elif c == ">":
            depth -= 1
            if depth == 0:
                end = i
                break
    if end < 0:
        return ""
    body = template[start + 1 : end].strip()
    if not body:
        return ""

    names: list[str] = []
    for raw in split_template_params(body):
        param = normalize_ws(raw)
        eq = find_top_level_char(param, "=", 0, len(param))
        if eq >= 0:
            param = param[:eq].strip()
        param = re.sub(r"^(?:typename|class)\s+", "", param)
        if not param:
            continue
        ellipsis = re.search(r"([A-Za-z_]\w*)\s*\.\.\.$", param)
        if ellipsis:
            names.append(ellipsis.group(1) + "...")
            continue
        named = re.search(r"([A-Za-z_]\w*)$", param)
        names.append(named.group(1) if named else param)
    if not names:
        return ""
    return "<" + ", ".join(names) + ">"


def slugify(text: str) -> str:
    text = text.lower()
    text = re.sub(r"[^a-z0-9]+", "-", text)
    return text.strip("-") or "item"


def rel_path_or_abs(path: str, base: str) -> str:
    """仓库相对路径；`--out` 跨盘（Windows）时退化为绝对路径。

    `os.path.relpath` 在 Windows 上遇到不同盘符会抛 ValueError——那不该让
    整个生成失败，链接退化成绝对路径仍然可读。
    """

    try:
        return os.path.relpath(path, base).replace(os.sep, "/")
    except ValueError:
        return Path(path).as_posix()


def escape_md(text: str) -> str:
    """转义正文里会被 Markdown 当作 HTML/标题的东西；代码跨度内原样保留。"""

    # 文档注释里的代码（例如对 lambda 的举例 `[&](Level from, Level to) {`）
    # 会被 Markdown 与 tools/check_docs.py 当成链接 `[...](...)`。插一个空格
    # 断开它：C++ 里 `[&] (args)`、`a[i] (x)` 都是合法写法，而被破坏的链接
    # 形状会让 check_docs 直接报断链。
    text = text.replace("](", "] (")

    out = []
    in_code = False
    for ch in text:
        if ch == "`":
            in_code = not in_code
            out.append(ch)
        elif ch == "<" and not in_code:
            out.append("&lt;")
        elif ch == ">" and not in_code:
            out.append("&gt;")
        else:
            out.append(ch)
    result = "".join(out)
    if result.startswith("+"):
        result = "\\" + result
    if result.startswith("|"):
        result = "\\" + result
    if result.startswith("#"):
        result = "\\" + result
    return result


def escape_table_cell(text: str) -> str:
    text = escape_md(text)
    return text.replace("|", "\\|")


def doc_to_markdown(doc: list[str]) -> str:
    lines = [escape_md(line.rstrip()) for line in doc]
    while lines and not lines[0].strip():
        lines.pop(0)
    while lines and not lines[-1].strip():
        lines.pop()
    return "\n".join(lines)


def doc_to_cell(doc: list[str]) -> str:
    if not doc:
        return "—"
    parts = [escape_table_cell(line.rstrip()) for line in doc]
    return "<br>".join(parts)


# ---------------------------------------------------------------------------
# 单个头文件的启发式解析器
# ---------------------------------------------------------------------------


ACCESS_RE = re.compile(r"\b(public|protected|private)\s*:")
TEMPLATE_RE = re.compile(r"\btemplate\s*<")
NAMESPACE_RE = re.compile(
    r"(?:inline\s+)?namespace\s+([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\{"
)
ANON_NAMESPACE_RE = re.compile(r"namespace\s*\{")
EXTERN_C_RE = re.compile(r"extern\s*\{")
ENUM_START_RE = re.compile(
    r"(?:typedef\s+)?enum\s+(?:class\s+|struct\s+)?([A-Za-z_]\w*)?\s*"
    r"(?::\s*([^{}]*?))?\s*\{"
)
TYPE_START_RE = re.compile(
    r"(?:typedef\s+)?(class|struct|union)\s+"
    r"(?:(?:alignas\s*\([^)]*\))\s+)?"
    r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*(?:\s*<[^{};]*>)?)?\s*([^;{]*?)\s*\{"
)
USING_RE = re.compile(r"using\s+([A-Za-z_]\w*)\s*=")
TYPEDEF_RE = re.compile(r"typedef\b")


class HeaderParser:
    def __init__(self, abs_path: Path, relpath: str, out_dir: Path, module_path: str = ""):
        self.abs_path = abs_path
        self.relpath = relpath
        self.module_path = module_path or relpath
        self.out_dir = out_dir
        self.text = abs_path.read_text(encoding="utf-8")
        self.lines = self.text.split("\n")
        if self.lines and self.lines[-1] == "":
            self.lines.pop()
        masked, comments = mask_source(self.text)
        self.masked = blank_directives(masked)
        self.comments = comments
        self.line_starts = [0]
        for m in re.finditer(r"\n", self.text):
            self.line_starts.append(m.end())
        self.line_count = len(self.lines)

        self.comments_by_line: dict[int, list[str]] = {}
        for comment in comments:
            line = self.line_of(comment.start)
            self.comments_by_line.setdefault(line, []).append(comment.text)

        self.doc = HeaderDoc(
            relpath=relpath,
            module_path=self.module_path,
            abs_path=str(abs_path),
            line_count=self.line_count,
            summary=self.extract_summary(),
        )
        self.skipped_defs = 0

    # -- 基础定位 ---------------------------------------------------------

    def line_of(self, pos: int) -> int:
        return bisect.bisect_right(self.line_starts, pos)

    def skip_ws(self, pos: int, end: int) -> int:
        while pos < end and self.masked[pos].isspace():
            pos += 1
        return pos

    def find_matching(self, open_pos: int, end: int, open_ch: str = "{", close_ch: str = "}") -> int:
        depth = 0
        i = open_pos
        while i < end:
            c = self.masked[i]
            if c == open_ch:
                depth += 1
            elif c == close_ch:
                depth -= 1
                if depth == 0:
                    return i
            i += 1
        return -1

    def rel_link(self, line: int) -> str:
        target = rel_path_or_abs(str(self.abs_path), str(self.out_dir))
        return f"{target}#L{line}"

    def location_code(self, line: int) -> str:
        return f"`{self.relpath}:{line}`"

    # -- 注释 -------------------------------------------------------------

    def doc_above(self, line: int) -> list[str]:
        """取紧邻 line 之上的 /// 块（或 /** */ 块）。"""

        j = line - 2
        docs: list[str] = []
        while j >= 0:
            s = self.lines[j].strip()
            if s.startswith("///") and not s.startswith("///<"):
                docs.append(re.sub(r"^///\s?", "", s))
                j -= 1
            else:
                break
        if docs:
            return list(reversed(docs))

        if j >= 0 and self.lines[j].strip().endswith("*/"):
            k = j
            while k >= 0 and "/*" not in self.lines[k]:
                k -= 1
            if k >= 0:
                first = self.lines[k].strip()
                if first.startswith("/**") or first.startswith("/*!"):
                    body_lines = []
                    for raw in self.lines[k : j + 1]:
                        s = raw.strip()
                        s = re.sub(r"^/\*\*?!?", "", s)
                        s = re.sub(r"\*/$", "", s)
                        s = re.sub(r"^\*\s?", "", s)
                        body_lines.append(s.rstrip())
                    while body_lines and not body_lines[0]:
                        body_lines.pop(0)
                    while body_lines and not body_lines[-1]:
                        body_lines.pop()
                    return body_lines
        return []

    def trailing_comment(self, line: int) -> list[str]:
        texts = self.comments_by_line.get(line, [])
        if not texts:
            return []
        text = texts[-1].strip()
        return [text] if text else []

    def extract_summary(self) -> str:
        """文件首块注释的第一段/第一句。"""

        texts: list[str] = []
        for raw in self.lines:
            s = raw.strip()
            if s.startswith("//"):
                s = s[2:]
                if s.startswith("/"):
                    s = s[1:]
                texts.append(s.strip())
                continue
            if not s:
                if texts:
                    break
                continue
            break
        if not texts:
            return "（无文件头注释）"
        paragraph: list[str] = []
        for t in texts:
            if not t:
                if paragraph:
                    break
                continue
            paragraph.append(t)
        summary = " ".join(paragraph).strip()
        cut = summary.find("。")
        if cut >= 0:
            summary = summary[: cut + 1]
        if len(summary) > 160:
            summary = summary[:157] + "..."
        return summary or "（无文件头注释）"

    # -- 语句扫描 ---------------------------------------------------------

    def read_template(self, pos: int, end: int) -> tuple[int, str]:
        """若 pos 处是 template<...>，返回 (模板结束后的位置, 原文)。"""

        m = TEMPLATE_RE.match(self.masked, pos)
        if not m:
            return pos, ""
        j = m.end() - 1  # 指向 '<'
        depth = 0
        k = j
        while k < end:
            c = self.masked[k]
            if c == "<":
                depth += 1
            elif c == ">":
                depth -= 1
                if depth == 0:
                    k += 1
                    break
            k += 1
        return k, normalize_ws(self.text[pos:k])

    def scan_statement(self, start: int, end: int):
        """扫描一条声明/定义。

        返回 dict: sig, sig_end, term(';' | 'body' | 'eof' | 'close'),
        next_pos, body_open, body_close。
        """

        paren = 0
        bracket = 0
        j = start
        while j < end:
            c = self.masked[j]
            if c == "(":
                paren += 1
            elif c == ")":
                paren = max(0, paren - 1)
            elif c == "[":
                bracket += 1
            elif c == "]":
                bracket = max(0, bracket - 1)
            elif c == ";" and paren == 0 and bracket == 0:
                return {
                    "sig": self.text[start:j],
                    "sig_end": j,
                    "term": ";",
                    "next": j + 1,
                }
            elif c == "}" and paren == 0 and bracket == 0:
                return {
                    "sig": self.text[start:j],
                    "sig_end": j,
                    "term": "close",
                    "next": j + 1,
                }
            elif c == "{" and paren == 0 and bracket == 0:
                sig = self.text[start:j]
                body_role = self.brace_is_body(sig)
                close = self.find_matching(j, end)
                if close < 0:
                    return {
                        "sig": sig,
                        "sig_end": j,
                        "term": "unbalanced",
                        "next": end,
                    }
                if body_role:
                    return {
                        "sig": sig,
                        "sig_end": j,
                        "term": "body",
                        "next": close + 1,
                        "body_open": j,
                        "body_close": close,
                    }
                # 花括号初始化：继续找 ';'
                j = close + 1
                continue
            j += 1
        return {
            "sig": self.text[start:end],
            "sig_end": end,
            "term": "eof",
            "next": end,
        }

    def brace_is_body(self, sig: str) -> bool:
        if not has_top_level_paren(sig):
            return False
        colon = find_init_colon(sig)
        if colon < 0:
            return True
        prev = sig.rstrip()[-1:] if sig.rstrip() else ""
        return prev in ")]}>"

    def member_end_line(self, start: int, sig_end: int) -> int:
        return self.line_of(max(start, sig_end - 1))

    # -- 顶层解析 ---------------------------------------------------------

    def parse(self) -> HeaderDoc:
        macros = self.extract_macros()
        self.parse_scope(0, len(self.masked), [], None)
        self.doc.macros = macros
        self.doc.skipped_defs = self.skipped_defs
        return self.doc

    def parse_scope(self, start: int, end: int, ns_parts: list[str], parent: Item | None) -> None:
        i = start
        while i < end:
            i = self.skip_ws(i, end)
            if i >= end:
                break
            c = self.masked[i]
            if c in ";}":
                i += 1
                continue

            decl_start = i
            template_end, template = self.read_template(i, end)
            if template:
                i = self.skip_ws(template_end, end)
                if i >= end:
                    break

            # namespace
            m = NAMESPACE_RE.match(self.masked, i)
            if m:
                name = m.group(1)
                parts = [p for p in name.split("::") if p]
                brace = m.end() - 1
                close = self.find_matching(brace, end)
                if close < 0:
                    self.degrade(decl_start, end, "命名空间花括号未配对")
                    return
                if not self.is_internal_namespace(parts):
                    self.parse_scope(brace + 1, close, ns_parts + parts, None)
                i = close + 1
                continue

            m = ANON_NAMESPACE_RE.match(self.masked, i)
            if m:
                brace = m.end() - 1
                close = self.find_matching(brace, end)
                if close < 0:
                    self.degrade(decl_start, end, "匿名命名空间花括号未配对")
                    return
                i = close + 1  # 匿名命名空间属于实现细节，整段跳过
                continue

            m = EXTERN_C_RE.match(self.masked, i)
            if m:
                brace = m.end() - 1
                close = self.find_matching(brace, end)
                if close < 0:
                    self.degrade(decl_start, end, "extern \"C\" 花括号未配对")
                    return
                self.parse_scope(brace + 1, close, ns_parts, parent)
                i = close + 1
                continue

            # 枚举
            m = ENUM_START_RE.match(self.masked, i)
            if m:
                item = self.parse_enum(decl_start, m, end, ns_parts, parent, template)
                if item is None:
                    return
                i = item
                continue

            # 类型定义
            m = TYPE_START_RE.match(self.masked, i)
            if m:
                result = self.parse_class(decl_start, m, end, ns_parts, parent, template)
                if result is None:
                    return
                i = result
                continue

            m = ACCESS_RE.match(self.masked, i)
            if m:
                # 命名空间作用域不该出现访问说明符；跳过以免死循环
                i = m.end()
                continue

            stmt = self.scan_statement(i, end)
            if stmt["term"] in ("unbalanced", "close"):
                self.degrade(decl_start, min(end, stmt["sig_end"] + 1), "语句花括号未配对")
                return
            if stmt["term"] == "eof":
                # 文件末尾的空闲内容：忽略空白，不算错误
                break

            i = self.finish_simple_statement(stmt, ns_parts, parent, decl_start, template)
            if i is None:
                return

    @staticmethod
    def is_internal_namespace(parts: list[str]) -> bool:
        for p in parts:
            if p == "detail" or p.endswith("_detail") or p == "internal":
                return True
        return False

    def finish_simple_statement(
        self,
        stmt: dict,
        ns_parts: list[str],
        parent: Item | None,
        decl_start: int,
        template: str,
    ) -> int | None:
        """处理命名空间作用域的函数/常量/别名/不透明 typedef。"""

        sig_raw = stmt["sig"]
        sig = strip_signature_noise(sig_raw)
        if not sig:
            return stmt["next"]
        line = self.line_of(decl_start)
        doc = self.doc_above(line)

        # using 别名
        m = USING_RE.match(self.masked, decl_start)
        if m or re.match(r"using\b", self.masked[decl_start:].lstrip()):
            self.add_alias(sig, line, doc, ns_parts)
            return stmt["next"]

        # typedef（含不透明句柄 / 函数指针）
        if TYPEDEF_RE.match(self.masked, decl_start) or sig.lstrip().startswith("typedef"):
            self.add_alias(sig, line, doc, ns_parts)
            return stmt["next"]

        if re.match(r"static_assert\b", self.masked[decl_start:].lstrip()):
            return stmt["next"]

        if re.match(r"(?:class|struct|union|enum(?:\s+class)?)\s+[A-Za-z_]\w*$", sig):
            # 前向声明：不是 API 条目（定义如果在后面会单独收录）。
            return stmt["next"]

        if re.match(r"using\s+namespace\b", sig):
            # using 指令不是别名。
            return stmt["next"]

        if qualified_member_definition(sig):
            self.skipped_defs += 1
            return stmt["next"]

        if looks_like_function(sig):
            name = function_name(sig)
            if not name:
                self.degrade(decl_start, stmt["sig_end"], "无法识别函数名")
                return stmt["next"]
            qualname = "::".join(ns_parts + [name])
            item = SimpleItem(
                kind="function",
                name=name,
                signature=sig,
                doc=doc,
                line=line,
                header=self.relpath,
            )
            self.add_function(item, qualname, template)
            return stmt["next"]

        # 常量 / 变量
        name = self.simple_name(sig)
        if name:
            item = SimpleItem(
                kind="constant",
                name=name,
                signature=sig,
                doc=doc or (self.trailing_comment(self.member_end_line(decl_start, stmt["sig_end"]))),
                line=line,
                header=self.relpath,
            )
            self.add_constant(item, "::".join(ns_parts + [name]))
        return stmt["next"]

    @staticmethod
    def simple_name(sig: str) -> str:
        s = sig.split("=")[0].strip()
        m = re.search(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*$", s)
        return m.group(1) if m else ""

    def add_function(self, item: SimpleItem, qualname: str, template: str) -> None:
        if template:
            item.signature = f"{template} {item.signature}"
        # 去重键必须是**限定名**：以前这里拿 existing.name 去比 qualname，
        # 名字永远不等，于是「原型 + 定义」在产物里成对出现（runtime.h 的
        # BuildLaunchPlan、deployment.h 的 Validate 等）。限定名相同且参数表
        # 相同就是同一个函数，只保留第一次出现（通常带着文档注释），后面那份
        # 只在原型没有注释时把注释补上。
        item.qualname = qualname
        key = (qualname, self.param_key(item.signature))
        for existing in self.doc.functions:
            if (existing.qualname, self.param_key(existing.signature)) == key:
                if not existing.doc and item.doc:
                    existing.doc = item.doc
                return
        self.doc.functions.append(item)

    @staticmethod
    def param_key(sig: str) -> str:
        p = find_top_level_paren(sig)
        if p < 0:
            return ""
        close = match_paren(sig, p)
        if close < 0:
            return normalize_ws(sig[p:])
        return re.sub(r"\s+", "", sig[p : close + 1])

    def add_constant(self, item: SimpleItem, qualname: str) -> None:
        item.qualname = qualname
        key = (qualname, item.signature)
        for existing in self.doc.constants:
            if (existing.qualname, existing.signature) == key:
                return
        self.doc.constants.append(item)

    def add_alias(self, sig: str, line: int, doc: list[str], ns_parts: list[str]) -> None:
        name = ""
        m = re.match(r"using\s+([A-Za-z_]\w*)", sig)
        if m:
            name = m.group(1)
        else:
            m = re.search(r"([A-Za-z_]\w*)\s*;?$", sig)
            if m:
                name = m.group(1)
        if not name:
            return
        for existing in self.doc.aliases:
            if existing.name == name and existing.signature == sig:
                return
        self.doc.aliases.append(
            SimpleItem(
                kind="alias",
                name=name,
                signature=sig,
                doc=doc or self.trailing_comment(line),
                line=line,
                header=self.relpath,
            )
        )

    # -- class / struct / union ------------------------------------------

    def parse_class(
        self,
        decl_start: int,
        m: re.Match,
        end: int,
        ns_parts: list[str],
        parent: Item | None,
        template: str,
    ) -> int | None:
        kind = m.group(1)
        name = (m.group(2) or "").strip()
        bases = normalize_ws(m.group(3) or "")
        if not name:
            name = "anonymous"
        line = self.line_of(decl_start)
        brace = m.end() - 1
        close = self.find_matching(brace, end)
        if close < 0:
            self.degrade(decl_start, end, f"{kind} {name} 的花括号未配对")
            return None
        # 只检查名字本身（`<...>` 之前）里的 `::`：`TypeName<std::byte>` 是
        # 显式特化，不是 `Context::Impl` 那种类外嵌套类型定义。
        if parent is None and "::" in name.split("<", 1)[0]:
            # 类外定义的嵌套类型（例如 `struct Context::Impl`）是实现细节，
            # 与其声明所在的访问区段（通常是 private）保持一致，不收录。
            self.skipped_defs += 1
            return self.consume_type_tail(decl_start, close, end)
        if self.is_internal_qualname(parent, ns_parts, name):
            return self.consume_type_tail(decl_start, close, end)

        qualname = self.make_qualname(ns_parts, parent, name)
        item = Item(
            kind=kind,
            name=name,
            qualname=qualname,
            header=self.relpath,
            line=line,
            end_line=self.line_of(close),
            doc=self.doc_above(line),
            template=template,
            bases=bases,
        )
        item.anchor = self.unique_anchor(("c" if kind == "class" else "s") + "-" + qualname)

        self.parse_class_body(item, brace + 1, close)

        if parent is None:
            self.doc.items.append(item)
        else:
            parent.children.append(item)
        return self.consume_type_tail(decl_start, close, end)

    def is_internal_qualname(self, parent: Item | None, ns_parts: list[str], name: str) -> bool:
        if self.is_internal_namespace(ns_parts):
            return True
        if name == "detail" or name.endswith("_detail"):
            return True
        return False

    @staticmethod
    def make_qualname(ns_parts: list[str], parent: Item | None, name: str) -> str:
        if parent is not None:
            return parent.qualname + "::" + name
        return "::".join(ns_parts + [name]) if ns_parts else name

    def unique_anchor(self, base: str) -> str:
        if not hasattr(self, "_anchors"):
            self._anchors = set()
        base = slugify(base)
        candidate = base
        n = 2
        while candidate in self._anchors:
            candidate = f"{base}-{n}"
            n += 1
        self._anchors.add(candidate)
        return candidate

    def consume_type_tail(self, decl_start: int, close: int, end: int) -> int:
        """跳过类型定义结尾的 `;`；typedef 还要跳过 `} Alias;` 里的别名。"""

        i = self.skip_ws(close + 1, end)
        if i < end and self.masked[i] == ";":
            return i + 1
        is_typedef = self.masked[decl_start:close].lstrip().startswith("typedef")
        if is_typedef:
            j = i
            while j < end:
                c = self.masked[j]
                if c == ";":
                    return j + 1
                if c == "{" or c == "}":
                    break
                j += 1
        return close + 1

    def parse_class_body(self, item: Item, start: int, end: int) -> None:
        access = "public" if item.kind in ("struct", "union") else "private"
        i = start
        while i < end:
            i = self.skip_ws(i, end)
            if i >= end:
                break
            c = self.masked[i]
            if c in ";}":
                i += 1
                continue

            m = ACCESS_RE.match(self.masked, i)
            if m:
                access = m.group(1)
                i = m.end()
                continue

            decl_start = i
            template_end, template = self.read_template(i, end)
            if template:
                i = self.skip_ws(template_end, end)
                if i >= end:
                    break
            line = self.line_of(decl_start)

            # 嵌套 enum
            em = ENUM_START_RE.match(self.masked, i)
            if em:
                result = self.parse_nested_enum(
                    decl_start, em, end, item, template, access == "public"
                )
                if result is None:
                    return
                i = result[1]
                continue

            # 嵌套 class / struct / union
            tm = TYPE_START_RE.match(self.masked, i)
            if tm:
                result = self.parse_nested_class(
                    decl_start, tm, end, item, template, access == "public"
                )
                if result is None:
                    return
                i = result[1]
                continue

            # friend / static_assert / 前向声明
            if re.match(r"friend\b", self.masked[i:].lstrip()):
                stmt = self.scan_statement(i, end)
                i = stmt["next"]
                continue
            if re.match(r"static_assert\b", self.masked[i:].lstrip()):
                stmt = self.scan_statement(i, end)
                i = stmt["next"]
                continue

            # using / typedef 别名
            if re.match(r"using\b", self.masked[i:].lstrip()) or re.match(
                r"typedef\b", self.masked[i:].lstrip()
            ):
                stmt = self.scan_statement(i, end)
                if stmt["term"] == "unbalanced":
                    self.degrade_member(item, decl_start, end, "别名声明花括号未配对")
                    return
                if access == "public":
                    sig = strip_signature_noise(stmt["sig"])
                    if sig:
                        if template:
                            sig = f"{template} {sig}"
                        item.members.append(
                            Member(
                                kind="alias",
                                signature=sig,
                                doc=self.doc_above(line) or self.trailing_comment(line),
                                line=line,
                            )
                        )
                i = stmt["next"]
                continue

            stmt = self.scan_statement(i, end)
            if stmt["term"] == "unbalanced":
                self.degrade_member(item, decl_start, end, "成员声明花括号未配对")
                return
            if stmt["term"] == "close":
                i = stmt["next"]
                continue
            if stmt["term"] == "eof":
                break

            sig = strip_signature_noise(stmt["sig"])
            if sig:
                if re.match(r"(?:class|struct|union|enum(?:\s+class)?)\s+[A-Za-z_]\w*$", sig):
                    # 类内的前向声明（`struct Impl;`）：不是字段，也不是公开接口。
                    i = stmt["next"]
                    continue
                is_function = looks_like_function(sig)
                if is_function:
                    # 构造函数：去掉初始化列表（默认实参里的三元表达式之类不是接口）。
                    sig = clean_function_signature(sig)
                if template:
                    # 成员模板：`template <...>` 是签名的一部分，丢了它
                    # `Ready` / `T` 这类形参在文档里就成了无源之水。
                    sig = f"{template} {sig}"
                end_line = self.member_end_line(decl_start, stmt["sig_end"])
                doc = self.doc_above(line) or self.trailing_comment(end_line)
                if access == "public":
                    kind = "method" if is_function else "field"
                    item.members.append(
                        Member(kind=kind, signature=sig, doc=doc, line=line)
                    )
            i = stmt["next"]

    def add_nested_member(self, parent: Item, child: Item, line: int) -> None:
        label = child.display_qualname
        parent.members.append(
            Member(
                kind="nested",
                signature=f"{child.kind} {label}",
                doc=[],
                line=line,
                anchor=child.anchor,
                type_kind=child.kind,
                type_name=label,
            )
        )

    def parse_nested_class(
        self,
        decl_start: int,
        m: re.Match,
        end: int,
        parent: Item,
        template: str,
        record: bool,
    ) -> tuple[Item | None, int] | None:
        kind = m.group(1)
        name = (m.group(2) or "anonymous").strip()
        line = self.line_of(decl_start)
        brace = m.end() - 1
        close = self.find_matching(brace, end)
        if close < 0:
            self.degrade(decl_start, end, f"嵌套类型 {name} 花括号未配对")
            return None
        child = Item(
            kind=kind,
            name=name,
            qualname=parent.qualname + "::" + name,
            header=self.relpath,
            line=line,
            end_line=self.line_of(close),
            doc=self.doc_above(line),
            template=template,
            bases=normalize_ws(m.group(3) or ""),
        )
        child.anchor = self.unique_anchor(
            ("c" if kind == "class" else "s") + "-" + child.qualname
        )
        self.parse_class_body(child, brace + 1, close)
        if record:
            parent.children.append(child)
            self.add_nested_member(parent, child, line)
        return child, self.consume_type_tail(decl_start, close, end)

    def parse_nested_enum(
        self,
        decl_start: int,
        m: re.Match,
        end: int,
        parent: Item,
        template: str,
        record: bool,
    ) -> tuple[Item | None, int] | None:
        name = m.group(1) or "anonymous"
        value_type = normalize_ws(m.group(2) or "")
        line = self.line_of(decl_start)
        brace = m.end() - 1
        close = self.find_matching(brace, end)
        if close < 0:
            self.degrade(decl_start, end, f"嵌套枚举 {name} 花括号未配对")
            return None
        child = Item(
            kind="enum",
            name=name,
            qualname=parent.qualname + "::" + name,
            header=self.relpath,
            line=line,
            end_line=self.line_of(close),
            doc=self.doc_above(line),
            template=template,
            value_type=value_type,
        )
        child.anchor = self.unique_anchor("e-" + child.qualname)
        child.values = self.parse_enum_values(brace + 1, close, line)
        if record:
            parent.children.append(child)
            self.add_nested_member(parent, child, line)
        return child, self.consume_type_tail(decl_start, close, end)

    # -- enum -------------------------------------------------------------

    def parse_enum(
        self,
        decl_start: int,
        m: re.Match,
        end: int,
        ns_parts: list[str],
        parent: Item | None,
        template: str,
    ) -> int | None:
        name = m.group(1) or "anonymous"
        value_type = normalize_ws(m.group(2) or "")
        line = self.line_of(decl_start)
        brace = m.end() - 1
        close = self.find_matching(brace, end)
        if close < 0:
            self.degrade(decl_start, end, f"枚举 {name} 的花括号未配对")
            return None
        qualname = self.make_qualname(ns_parts, parent, name)
        item = Item(
            kind="enum",
            name=name,
            qualname=qualname,
            header=self.relpath,
            line=line,
            end_line=self.line_of(close),
            doc=self.doc_above(line),
            template=template,
            value_type=value_type,
        )
        item.anchor = self.unique_anchor("e-" + qualname)
        item.values = self.parse_enum_values(brace + 1, close, line)
        if parent is None:
            self.doc.items.append(item)
        else:
            parent.children.append(item)
        return self.consume_type_tail(decl_start, close, end)

    def parse_enum_values(self, start: int, end: int, enum_line: int) -> list[EnumValue]:
        masked_body = self.masked[start:end]
        values: list[EnumValue] = []
        for a, b in split_top_level(masked_body):
            chunk = masked_body[a:b]
            lead = len(chunk) - len(chunk.lstrip())
            if not chunk.strip():
                continue
            pos = start + a + lead
            line = self.line_of(pos)
            end_line = self.line_of(start + max(a, b - 1))
            text = chunk.strip()
            eq = find_top_level_char(text, "=", 0, len(text))
            if eq >= 0:
                name = text[:eq].strip()
                value = text[eq + 1 :].strip()
            else:
                name = text
                value = ""
            name = re.sub(r"\s+", "", name)
            if not name:
                continue
            doc = []
            if line > enum_line:
                doc = self.doc_above(line)
            if not doc:
                doc = self.trailing_comment(end_line)
            values.append(EnumValue(name=name, value=normalize_ws(value), doc=doc, line=line))
        return values

    # -- 宏 ---------------------------------------------------------------

    def extract_macros(self) -> list[SimpleItem]:
        macros: list[SimpleItem] = []
        seen: set[str] = set()
        i = 0
        while i < len(self.lines):
            raw = self.lines[i]
            m = re.match(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)(\()?", raw)
            if not m:
                i += 1
                continue
            name = m.group(1)
            is_function = m.group(2) is not None
            line = i + 1
            full = raw.rstrip()
            j = i
            while full.endswith("\\") and j + 1 < len(self.lines):
                j += 1
                full = full[:-1] + " " + self.lines[j].strip()
            if "(" in raw[m.end(1) :] and not is_function:
                is_function = False
            value = full.split(name, 1)[1] if name in full else ""
            value = value.strip()
            doc = self.doc_above(line)
            keep = bool(doc)
            if not keep and not is_function and name.startswith("KEEL_"):
                if value and not name.endswith("_H_") and name != "KEEL_CAPI_API":
                    keep = True
            if keep and name not in seen:
                seen.add(name)
                if is_function:
                    params = raw.split("(", 1)[1].split(")", 1)[0].strip()
                    sig = f"#define {name}({params})"
                else:
                    first_line_value = value.split("\n")[0].strip()
                    sig = f"#define {name} {first_line_value}".rstrip()
                macros.append(
                    SimpleItem(
                        kind="macro",
                        name=name,
                        signature=sig,
                        doc=doc,
                        line=line,
                        header=self.relpath,
                    )
                )
            i = j + 1
        return macros

    # -- 退化处理 ---------------------------------------------------------

    def degrade(self, start: int, end: int, reason: str) -> None:
        """把无法解析的整段原文放进一个代码块条目。"""

        start_line = self.line_of(start)
        end_line = self.line_of(min(end, len(self.text) - 1))
        snippet = "\n".join(self.lines[start_line - 1 : end_line])
        item = Item(
            kind="raw",
            name="无法解析的片段",
            qualname=f"{self.relpath}:{start_line}",
            header=self.relpath,
            line=start_line,
            end_line=end_line,
            doc=[f"解析器退化：{reason}。以下为原文，供人工核对。"],
            signature=snippet,
        )
        item.anchor = self.unique_anchor("raw-" + self.relpath + f"-{start_line}")
        self.doc.items.append(item)
        self.doc.warnings.append(f"{self.relpath}:{start_line} {reason}（已按原文保留）")

    def degrade_member(self, parent: Item, start: int, end: int, reason: str) -> None:
        start_line = self.line_of(start)
        end_line = self.line_of(min(end, len(self.text) - 1))
        snippet = "\n".join(self.lines[start_line - 1 : end_line])
        parent.members.append(
            Member(
                kind="raw",
                signature=snippet,
                doc=[f"解析器退化：{reason}。以下为原文，供人工核对。"],
                line=start_line,
            )
        )
        self.doc.warnings.append(f"{self.relpath}:{start_line} {reason}（已按原文保留）")


# ---------------------------------------------------------------------------
# Markdown 生成
# ---------------------------------------------------------------------------


# 模块分组：顺序即目录顺序。头文件用「相对 include/keel 的路径」匹配，
# 没有列进来的头文件不会丢，会落到最后的「其它」组。
MODULE_GROUPS: list[dict] = [
    {
        "key": "dataplane",
        "title": "数据面",
        "intro": "通道、环形缓冲、类型化端口、QoS、E2E、多写者汇聚、服务发现与同步 RPC——数据路径上的全部构件。",
        "headers": [
            "channel.h",
            "dp/ring.h",
            "dp/ring_impl.h",
            "qos.h",
            "e2e.h",
            "e2e_auth.h",
            "merger.h",
            "discovery.h",
            "service.h",
            "ports.h",
        ],
    },
    {
        "key": "pal",
        "title": "平台适配层（PAL）",
        "intro": "共享内存、通知、时钟、进程身份与实时线程：把 OS 差异收敛到 L0，向上只暴露最小原语。",
        "headers": [
            "pal/shm.h",
            "pal/notify.h",
            "pal/clock.h",
            "pal/process.h",
            "pal/rt.h",
        ],
    },
    {
        "key": "exec",
        "title": "执行与确定性",
        "intro": "组件模型、执行器、调度器、依赖图、相位锁定与运行期上下文，决定「谁在什么时候跑」。",
        "headers": [
            "executor.h",
            "scheduler.h",
            "executor_plan.h",
            "graph.h",
            "phase.h",
            "let.h",
            "context.h",
        ],
    },
    {
        "key": "runtime",
        "title": "运行期装配",
        "intro": "把部署图 + 组件实现 + 执行器计划装成真在跑的进程：注册表、启动计划、线程预算与 Runtime 生命周期。",
        "headers": [
            "runtime.h",
        ],
    },
    {
        "key": "safety",
        "title": "安全与契约",
        "intro": "降级链、故障注入、健康监控、资源预算与部署校验——系统在异常输入与故障下的行为契约。",
        "headers": [
            "supervisor.h",
            "supervisor_config.h",
            "fault.h",
            "health.h",
            "clock_health.h",
            "budget.h",
            "deployment.h",
        ],
    },
    {
        "key": "config",
        "title": "配置与参数",
        "intro": "部署配置的文本解析（含极简 YAML 子集）、多套部署 profile、参数集事务与运行时参数访问。",
        "headers": [
            "config.h",
            "yaml.h",
            "profile.h",
            "param.h",
        ],
    },
    {
        "key": "interop",
        "title": "类型与互操作",
        "intro": "IDL 内存布局、CDR 线格式编解码与对端网关：与 DDS / ROS 2 生态交换数据的那一层。",
        "headers": [
            "idl.h",
            "cdr.h",
            "gateway.h",
            "gateway_cdr.h",
        ],
    },
    {
        "key": "observability",
        "title": "观测与工具",
        "intro": "指标注册表/直方图与录制回放：不改变数据面语义的旁路观测能力。",
        "headers": [
            "metrics.h",
            "recorder.h",
        ],
    },
    {
        "key": "capi",
        "title": "对外 C ABI",
        "intro": "稳定 C 接口：通道、参数与调度/监控；数值、结构布局与句柄语义都是 ABI 的一部分。",
        "headers": [
            "capi.h",
            "capi_param.h",
            "capi_runtime.h",
        ],
    },
]


@dataclass
class GroupPlan:
    key: str
    title: str
    intro: str
    headers: list[HeaderDoc] = field(default_factory=list)


def plan_groups(headers: list[HeaderDoc]) -> list[GroupPlan]:
    """按 MODULE_GROUPS 分组；未登记的头文件按路径排序后放进「其它」组。"""

    by_module = {header.module_path: header for header in headers}
    used: set[str] = set()
    groups: list[GroupPlan] = []
    for spec in MODULE_GROUPS:
        chosen: list[HeaderDoc] = []
        for name in spec["headers"]:
            header = by_module.get(name)
            if header is None or header.module_path in used:
                continue
            chosen.append(header)
            used.add(header.module_path)
        if chosen:
            groups.append(GroupPlan(spec["key"], spec["title"], spec["intro"], chosen))
    rest = sorted(
        (header for header in headers if header.module_path not in used),
        key=lambda header: header.module_path,
    )
    if rest:
        groups.append(
            GroupPlan(
                "other",
                "其它",
                "未在生成器的分组表里登记的头文件；新增头文件时请补 MODULE_GROUPS，别让它们沉在这里。",
                rest,
            )
        )
    return groups


def code_inline(text: str) -> str:
    """反引号内的签名：`<`、`>`、`#` 在代码跨度里原样显示，不能转义成实体。"""

    return normalize_ws(text).replace("`", "'").replace("](", "] (")


def code_cell(text: str) -> str:
    """表格里的代码跨度：额外转义竖线（GFM 会把它当单元格分隔符）。"""

    return code_inline(text).replace("|", "\\|")


class DocWriter:
    def __init__(self, headers: list[HeaderDoc], out_dir: Path):
        self.out_dir = out_dir
        self.groups = plan_groups(headers)
        self.headers = [header for group in self.groups for header in group.headers]
        self.group_of: dict[str, str] = {}
        for group in self.groups:
            for header in group.headers:
                self.group_of[header.relpath] = group.title
        self.lines: list[str] = []
        self.toc: list[str] = []
        self.anchors: set[str] = set()
        for header in self.headers:
            base = "mod-" + slugify(header.module_path)
            anchor = base
            n = 2
            while anchor in self.anchors:
                anchor = f"{base}-{n}"
                n += 1
            self.anchors.add(anchor)
            header.anchor = anchor

    # -- 统计 -------------------------------------------------------------

    def stats(self) -> dict[str, int]:
        result = {
            "groups": len(self.groups),
            "headers": len(self.headers),
            "items": 0,
            "classes": 0,
            "enums": 0,
            "methods": 0,
            "fields": 0,
            "aliases": 0,
            "functions": 0,
            "constants": 0,
            "macros": 0,
            "warnings": 0,
        }
        for header in self.headers:
            result["warnings"] += len(header.warnings)

            def visit(item: Item) -> None:
                if item.kind == "raw":
                    result["items"] += 1
                    return
                result["items"] += 1
                if item.kind == "enum":
                    result["enums"] += 1
                else:
                    result["classes"] += 1
                for member in item.members:
                    if member.kind == "method":
                        result["methods"] += 1
                    elif member.kind == "field":
                        result["fields"] += 1
                    elif member.kind == "alias":
                        result["aliases"] += 1
                for child in item.children:
                    visit(child)

            for item in header.items:
                visit(item)
            result["functions"] += len(header.functions)
            result["constants"] += len(header.constants)
            result["aliases"] += len(header.aliases)
            result["macros"] += len(header.macros)
        return result

    # -- 生成 -------------------------------------------------------------

    def build(self) -> str:
        stats = self.stats()
        self.lines.append("# Keel API 参考")
        self.lines.append("")
        self.lines.append(
            "> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-16。"
        )
        self.lines.append(">")
        self.lines.append(
            "> 本文件由 `tools/gen_api_docs.py` 自动生成，请勿手工编辑。"
        )
        self.lines.append(">")
        self.lines.append(
            "> 生成命令：`python tools/gen_api_docs.py --include include/keel --out docs/23-api-reference.md`"
        )
        self.lines.append("")
        self.lines.append('<a id="overview"></a>')
        self.lines.append("## 概览")
        self.lines.append("")
        self.lines.append("| 指标 | 数量 |")
        self.lines.append("| --- | --- |")
        self.lines.append(f"| 模块组 | {stats['groups']} |")
        self.lines.append(f"| 头文件（节） | {stats['headers']} |")
        self.lines.append(f"| 类 / 结构体 / 联合体 | {stats['classes']} |")
        self.lines.append(f"| 枚举 | {stats['enums']} |")
        self.lines.append(f"| 类内公开方法 | {stats['methods']} |")
        self.lines.append(f"| 公开字段 | {stats['fields']} |")
        self.lines.append(f"| 类型别名（类内 + 命名空间级） | {stats['aliases']} |")
        self.lines.append(f"| 命名空间级自由函数 | {stats['functions']} |")
        self.lines.append(f"| 命名空间级常量 | {stats['constants']} |")
        self.lines.append(f"| 宏 | {stats['macros']} |")
        self.lines.append(f"| 解析退化警告 | {stats['warnings']} |")
        self.lines.append("")

        self.lines.append('<a id="rules"></a>')
        self.lines.append("## 阅读说明")
        self.lines.append("")
        self.lines.append(
            "- 按**模块分组**：每组开头一句话说明这一层负责什么，组内每个头文件一节；"
            "`class keel::X` / `struct keel::X` / `enum keel::X` 为一个条目，"
            "标题下给出**文件路径 + 行号**链接（可点击跳到源码）。"
        )
        self.lines.append(
            "- 类成员按「嵌套类型 → 类型别名 → 字段 → 方法」排列，方法保留源码中的顺序。"
        )
        self.lines.append(
            "- 模板类/结构体在标题、目录与索引里带模板形参（`class keel::ports::InputPort<T>`，"
            "形参名取自源码里的 `template <...>`）；模板成员函数保留 `template <...>` 前缀。"
        )
        self.lines.append(
            "- 注释取自紧邻声明的 `///` 块，或字段/枚举值同一行的 `//` / `///<` 注释，"
            "内容按原样保留（仅做 Markdown 转义）。"
        )
        self.lines.append(
            "- 不收录：`private:` / `protected:` 区段、`namespace detail` 与 `*_detail` "
            "命名空间、`internal` 命名空间、`detail/` 与 `test/` 目录下的私有头、"
            "`#include`、`static_assert`、前向声明、类外成员定义、类外嵌套类型定义。"
        )
        self.lines.append(
            "- 宏只收录带文档注释的宏，以及 `KEEL_` 前缀的取值宏（函数式宏按原样给出名字与形参，"
            "不展开宏体）；由宏**生成**的声明不在本文件的覆盖范围内（见文末说明）。"
        )
        self.lines.append(
            "- 解析采用正则 + 括号配对启发式，不使用 libclang；无法解析的片段会以 "
            "`cpp` 代码块原样保留（并在文件末尾列出警告）。"
        )
        self.lines.append("")
        self.render_toc()
        self.render_index()

        for group in self.groups:
            self.render_group(group)

        self.render_warnings()
        self.render_limits()

        return "\n".join(self.lines).rstrip() + "\n"

    # -- 目录 / 索引 -------------------------------------------------------

    def render_toc(self) -> None:
        self.lines.append("## 目录")
        self.lines.append("")
        self.lines.append("- [概览](#overview)")
        self.lines.append("- [阅读说明](#rules)")
        self.lines.append("- [API 索引](#index)")
        for group in self.groups:
            self.lines.append(f"- [{group.title}](#group-{group.key})")
            for header in group.headers:
                counts = self.header_counts(header)
                self.lines.append(f"  - [`{header.relpath}`](#{header.anchor}){counts}")
                for item in header.items:
                    self.render_toc_item(item, 2)
        self.lines.append("")

    def iter_items(self) -> list[tuple[Item, HeaderDoc]]:
        pairs: list[tuple[Item, HeaderDoc]] = []

        def visit(item: Item, header: HeaderDoc) -> None:
            if item.kind == "raw":
                return
            pairs.append((item, header))
            for child in item.children:
                visit(child, header)

        for header in self.headers:
            for item in header.items:
                visit(item, header)
        return pairs

    def render_index(self) -> None:
        self.lines.append('<a id="index"></a>')
        self.lines.append("## API 索引")
        self.lines.append("")
        self.lines.append(
            "按名字排序，用于从符号直接跳到定义；完整签名与说明在对应的类/头文件节里。"
        )
        self.lines.append("")

        pairs = self.iter_items()
        pairs.sort(
            key=lambda pair: (
                pair[0].qualname.casefold(),
                pair[0].qualname,
                pair[0].header,
                pair[0].line,
            )
        )
        self.lines.append(f"**类型索引（{len(pairs)}）**")
        self.lines.append("")
        self.lines.append("| 类型 | 种类 | 模块 | 位置 |")
        self.lines.append("| --- | --- | --- | --- |")
        for item, header in pairs:
            module = self.group_of.get(header.relpath, "")
            self.lines.append(
                f"| [`{item.display_qualname}`](#{item.anchor}) "
                f"| {item.kind} | {module} | {self.location(header, item.line)} |"
            )
        self.lines.append("")

        functions = [
            (entry, header) for header in self.headers for entry in header.functions
        ]
        functions.sort(
            key=lambda pair: (
                pair[0].name.casefold(),
                pair[0].name,
                pair[1].relpath,
                pair[0].line,
            )
        )
        if functions:
            self.lines.append(f"**自由函数索引（{len(functions)}）**")
            self.lines.append("")
            self.lines.append("| 函数 | 模块 | 位置 |")
            self.lines.append("| --- | --- | --- |")
            for entry, header in functions:
                module = self.group_of.get(header.relpath, "")
                self.lines.append(
                    f"| [`{entry.name}`](#{header.anchor}) | {module} "
                    f"| {self.location(header, entry.line)} |"
                )
            self.lines.append("")

        entries: list[tuple[SimpleItem, str, HeaderDoc]] = []
        for header in self.headers:
            for attr, title in (
                ("constants", "常量"),
                ("macros", "宏"),
                ("aliases", "类型别名"),
            ):
                for entry in getattr(header, attr):
                    entries.append((entry, title, header))
        entries.sort(
            key=lambda pair: (
                pair[0].name.casefold(),
                pair[0].name,
                pair[1],
                pair[2].relpath,
                pair[0].line,
            )
        )
        if entries:
            self.lines.append(f"**常量 / 宏 / 类型别名索引（{len(entries)}）**")
            self.lines.append("")
            self.lines.append("| 名称 | 种类 | 模块 | 位置 |")
            self.lines.append("| --- | --- | --- | --- |")
            for entry, title, header in entries:
                module = self.group_of.get(header.relpath, "")
                self.lines.append(
                    f"| [`{entry.name}`](#{header.anchor}) | {title} | {module} "
                    f"| {self.location(header, entry.line)} |"
                )
            self.lines.append("")

    # -- 分组 / 告警 / 局限 -------------------------------------------------

    def render_group(self, group: GroupPlan) -> None:
        self.lines.append(f'<a id="group-{group.key}"></a>')
        self.lines.append(f"## 模块：{group.title}")
        self.lines.append("")
        self.lines.append(f"> {escape_md(group.intro)}")
        self.lines.append("")
        for header in group.headers:
            self.render_header(header)

    def render_warnings(self) -> None:
        if not any(header.warnings for header in self.headers):
            return
        self.lines.append('<a id="warnings"></a>')
        self.lines.append("## 解析警告")
        self.lines.append("")
        for header in self.headers:
            for warning in header.warnings:
                self.lines.append(f"- {escape_md(warning)}")
        self.lines.append("")

    def render_limits(self) -> None:
        self.lines.append('<a id="limits"></a>')
        self.lines.append("## 已知边界（这份文档不可信的地方）")
        self.lines.append("")
        self.lines.append(
            "本文件不是编译器：它逐行扫头文件、用括号配对切声明，因此下面这些内容"
            "**只会少、不会多**，使用前请核对源码："
        )
        self.lines.append("")
        self.lines.append(
            "- 由宏展开产生的声明（`KEEL_*` 展开的类、函数、特化）不会出现——"
            "扫描器只看到宏名，看不到展开结果。"
        )
        self.lines.append(
            "- 模板参数名是从 `template <...>` 的形参里**猜**出来的（`typename T` → `T`，"
            "非类型形参取最后一个标识符）；依赖名、约束（`requires`）、默认实参只保留"
            "名字，不展开。显式特化（`template <>`）按源码里的名字收录，"
            "同一个模板的多个特化可能看起来是重复条目。"
        )
        self.lines.append(
            "- 模板成员函数的 `template <...>` 前缀保留；但**类外**定义的模板成员"
            "（`template <...> ... Class::Method`）不单独收录，以类内声明为准。"
        )
        self.lines.append(
            "- `#if` / `#ifdef` 两个分支里**签名不同**的声明会各出现一次（平台条件编译）；"
            "限定名与参数表都相同的重复声明（原型 + 定义、两个分支里的同一份声明）"
            "只收一条，位置取第一次出现处。"
        )
        self.lines.append(
            "- 默认实参、`noexcept`、`constexpr`、`[[attribute]]` 等按源码原样截取，"
            "跨行声明会被压成一行，可能损失可读性。"
        )
        self.lines.append(
            "- 文档注释仅取紧邻声明的 `///` 块或同行注释；写在声明中间、或与声明之间"
            "隔着其他注释的文档会丢失。"
        )
        self.lines.append(
            "- 私有头文件（`detail/`、`test/`）与 `private:` / `protected:` 区段整体不收录，"
            "所以类里被引用的私有类型不会出现在这里——这是有意的。"
        )
        self.lines.append(
            "- 注释里「右方括号紧跟左圆括号」的代码（例如对 lambda 的举例）会在两者之间插一个空格，"
            "否则 Markdown / `tools/check_docs.py` 会把它当成链接并报断链；"
            "这是唯一会改动注释字符的地方。"
        )
        self.lines.append(
            "- 类型别名/常量的「命名空间级」判定是启发式的，`using` 模板别名、"
            "依赖别名的函数指针可能落进别名表而不是自由函数表。"
        )
        self.lines.append("")

    def header_counts(self, header: HeaderDoc) -> str:
        parts = []
        enums = 0
        classes = 0
        methods = 0

        def visit(item: Item) -> None:
            nonlocal enums, classes, methods
            if item.kind == "enum":
                enums += 1
            elif item.kind != "raw":
                classes += 1
            for member in item.members:
                if member.kind == "method":
                    methods += 1
            for child in item.children:
                visit(child)

        for item in header.items:
            visit(item)
        if enums:
            parts.append(f"{enums} 枚举")
        if classes:
            parts.append(f"{classes} 类")
        if methods:
            parts.append(f"{methods} 方法")
        if header.functions:
            parts.append(f"{len(header.functions)} 函数")
        if header.constants:
            parts.append(f"{len(header.constants)} 常量")
        if header.macros:
            parts.append(f"{len(header.macros)} 宏")
        return " · " + " · ".join(parts) if parts else ""

    def render_toc_item(self, item: Item, depth: int) -> None:
        if item.kind == "raw":
            return
        indent = "  " * depth
        prefix = "class" if item.kind == "class" else item.kind
        self.lines.append(f"{indent}- [{prefix} `{item.display_qualname}`](#{item.anchor})")
        for child in item.children:
            self.render_toc_item(child, depth + 1)

    def render_header(self, header: HeaderDoc, level: int = 3) -> None:
        self.lines.append(f'<a id="{header.anchor}"></a>')
        self.lines.append(f"{'#' * min(level, 6)} {header.relpath}")
        self.lines.append("")
        link = rel_path_or_abs(str(header.abs_path), str(self.out_dir))
        counts = self.header_counts(header).lstrip(" ·").strip()
        meta = f"[`{header.relpath}`]({link}) · {header.line_count} 行"
        if counts:
            meta += " · " + counts
        self.lines.append(meta)
        self.lines.append("")
        self.lines.append(f"> {escape_md(header.summary)}")
        self.lines.append("")

        if not header.items and not header.functions and not header.constants and not header.macros and not header.aliases:
            self.lines.append("本文件没有新增公开声明。")
            if header.skipped_defs:
                self.lines.append("")
                self.lines.append(
                    f"（{header.skipped_defs} 个类外成员定义未单独收录；接口以对应类内的声明为准。）"
                )
            self.lines.append("")
            return

        for item in header.items:
            self.render_item(item, level + 1)
        if header.functions:
            self.render_simple_group(
                header, "functions", "自由函数", "fn-" + slugify(header.module_path), level + 1
            )
        if header.constants:
            self.render_simple_group(
                header, "constants", "常量", "const-" + slugify(header.module_path), level + 1
            )
        if header.aliases:
            self.render_simple_group(
                header, "aliases", "类型别名", "alias-" + slugify(header.module_path), level + 1
            )
        if header.macros:
            self.render_simple_group(
                header, "macros", "宏", "macro-" + slugify(header.module_path), level + 1
            )
        if header.skipped_defs:
            self.lines.append(
                f"（另有 {header.skipped_defs} 个类外成员定义未单独收录；接口以对应类内的声明为准。）"
            )
            self.lines.append("")

    def render_item(self, item: Item, level: int) -> None:
        if item.kind == "raw":
            self.lines.append(f'<a id="{item.anchor}"></a>')
            self.lines.append(
                f"{'#' * min(level, 6)} 无法解析的片段（`{item.qualname}`）"
            )
            self.lines.append("")
            if item.doc:
                self.lines.append(escape_md(item.doc[0]))
                self.lines.append("")
            self.lines.append("```cpp")
            self.lines.extend(item.signature.split("\n"))
            self.lines.append("```")
            self.lines.append("")
            return

        prefix = "class" if item.kind == "class" else item.kind
        self.lines.append(f'<a id="{item.anchor}"></a>')
        self.lines.append(
            f"{'#' * min(level, 6)} {prefix} {escape_md(item.display_qualname)}"
        )
        self.lines.append("")
        meta = (
            f"**位置**：[{self.loc_code(item.header, item.line)}]"
            f"({self.link(item.header, item.line)})"
        )
        if item.template:
            meta += f" · **模板**：`{code_inline(item.template)}`"
        if item.bases:
            meta += f" · **继承**：`{code_inline(item.bases)}`"
        if item.kind == "enum" and item.value_type:
            meta += f" · **底层类型**：`{code_inline(item.value_type)}`"
        self.lines.append(meta)
        self.lines.append("")
        doc = doc_to_markdown(item.doc)
        if doc:
            self.lines.append(doc)
            self.lines.append("")

        if item.kind == "enum":
            self.render_enum_values(item)
        else:
            self.render_members(item, min(level + 1, 6))

        for child in item.children:
            self.render_item(child, min(level + 1, 6))

    @staticmethod
    def loc_code(header: str, line: int) -> str:
        return f"`{header}:{line}`"

    def location(self, header: HeaderDoc, line: int) -> str:
        return f"[`{header.relpath}:{line}`]({self.link(header.relpath, line)})"

    def link(self, header: str, line: int) -> str:
        for h in self.headers:
            if h.relpath == header:
                target = rel_path_or_abs(str(h.abs_path), str(self.out_dir))
                return f"{target}#L{line}"
        return f"#{line}"

    def render_members(self, item: Item, level: int = 5) -> None:
        nested = [m for m in item.members if m.kind == "nested"]
        aliases = [m for m in item.members if m.kind == "alias"]
        fields = [m for m in item.members if m.kind == "field"]
        methods = [m for m in item.members if m.kind == "method"]
        raws = [m for m in item.members if m.kind == "raw"]

        if nested:
            self.lines.append("**嵌套类型**")
            self.lines.append("")
            self.lines.append("| 类型 | 位置 |")
            self.lines.append("| --- | --- |")
            for member in nested:
                self.lines.append(
                    f"| [`{member.type_kind} {member.type_name}`](#{member.anchor}) "
                    f"| [`L{member.line}`]({self.link(item.header, member.line)}) |"
                )
            self.lines.append("")

        if aliases:
            self.lines.append("**类型别名**")
            self.lines.append("")
            self.lines.append("| 声明 | 说明 | 位置 |")
            self.lines.append("| --- | --- | --- |")
            for member in aliases:
                self.lines.append(
                    f"| `{code_cell(member.signature)}` "
                    f"| {doc_to_cell(member.doc)} "
                    f"| [`L{member.line}`]({self.link(item.header, member.line)}) |"
                )
            self.lines.append("")

        if fields:
            self.lines.append("**字段**")
            self.lines.append("")
            self.lines.append("| 字段 | 说明 | 位置 |")
            self.lines.append("| --- | --- | --- |")
            for member in fields:
                self.lines.append(
                    f"| `{code_cell(member.signature)}` "
                    f"| {doc_to_cell(member.doc)} "
                    f"| [`L{member.line}`]({self.link(item.header, member.line)}) |"
                )
            self.lines.append("")

        if methods:
            self.lines.append("**方法**")
            self.lines.append("")
            for member in methods:
                self.lines.append(f"{'#' * min(level, 6)} `{code_inline(member.signature)}`")
                self.lines.append("")
                self.lines.append(
                    f"[`L{member.line}`]({self.link(item.header, member.line)})"
                )
                self.lines.append("")
                doc = doc_to_markdown(member.doc)
                if doc:
                    self.lines.append(doc)
                    self.lines.append("")

        for member in raws:
            self.lines.append("**无法解析的成员（原文）**")
            self.lines.append("")
            if member.doc:
                self.lines.append(escape_md(member.doc[0]))
                self.lines.append("")
            self.lines.append("```cpp")
            self.lines.extend(member.signature.split("\n"))
            self.lines.append("```")
            self.lines.append("")

    def render_enum_values(self, item: Item) -> None:
        if not item.values:
            self.lines.append("（无枚举值）")
            self.lines.append("")
            return
        if all(not value.doc for value in item.values):
            names = "、".join(f"`{code_inline(value.name)}`" for value in item.values)
            self.lines.append(f"**取值**：{names}")
            self.lines.append("")
            return
        self.lines.append("**取值**")
        self.lines.append("")
        self.lines.append("| 取值 | 说明 |")
        self.lines.append("| --- | --- |")
        for value in item.values:
            label = (
                f"`{code_cell(value.name)}`"
                if not value.value
                else f"`{code_cell(value.name)} = {code_cell(value.value)}`"
            )
            self.lines.append(f"| {label} | {doc_to_cell(value.doc)} |")
        self.lines.append("")

    def render_simple_group(
        self, header: HeaderDoc, attr: str, title: str, anchor: str, level: int = 4
    ) -> None:
        entries: list[SimpleItem] = getattr(header, attr)
        self.lines.append(f'<a id="{anchor}"></a>')
        self.lines.append(f"{'#' * min(level, 6)} {title}（{len(entries)}）")
        self.lines.append("")
        if attr in ("constants", "macros", "aliases"):
            self.lines.append("| 声明 | 说明 | 位置 |")
            self.lines.append("| --- | --- | --- |")
            for entry in entries:
                self.lines.append(
                    f"| `{code_cell(entry.signature)}` "
                    f"| {doc_to_cell(entry.doc)} "
                    f"| [`L{entry.line}`]({self.link(header.relpath, entry.line)}) |"
                )
            self.lines.append("")
            return

        for entry in entries:
            self.lines.append(
                f"{'#' * min(level + 1, 6)} `{code_inline(entry.signature)}`"
            )
            self.lines.append("")
            self.lines.append(f"[`L{entry.line}`]({self.link(header.relpath, entry.line)})")
            self.lines.append("")
            doc = doc_to_markdown(entry.doc)
            if doc:
                self.lines.append(doc)
                self.lines.append("")


# ---------------------------------------------------------------------------
# 入口
# ---------------------------------------------------------------------------


def collect_headers(
    include_dir: Path,
    root: Path,
    out_dir: Path,
    exclude_dirs: set[str] | None = None,
) -> list[HeaderDoc]:
    files = sorted(include_dir.rglob("*.h"), key=lambda p: p.relative_to(include_dir).as_posix())
    headers: list[HeaderDoc] = []
    excluded = exclude_dirs or set()
    for path in files:
        module_rel = path.relative_to(include_dir).as_posix()
        parts = module_rel.split("/")[:-1]
        if any(part in excluded for part in parts):
            continue
        try:
            rel = path.relative_to(root).as_posix()
        except ValueError:
            rel = path.as_posix()
        parser = HeaderParser(path, rel, out_dir, module_rel)
        headers.append(parser.parse())
    return headers


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="从 include/keel 的 C++ 头文件生成 Markdown API 参考。"
    )
    parser.add_argument("--include", default="include/keel", help="头文件目录（默认 include/keel）")
    parser.add_argument(
        "--out", default="docs/23-api-reference.md", help="输出 Markdown 路径"
    )
    parser.add_argument(
        "--root", default=".", help="用于展示相对路径的仓库根目录（默认当前目录）"
    )
    parser.add_argument(
        "--quiet", action="store_true", help="只输出统计，不输出警告明细"
    )
    parser.add_argument(
        "--exclude-dir",
        action="append",
        default=None,
        metavar="NAME",
        help="按目录名排除私有头文件（可重复；默认 detail 与 test）。",
    )
    args = parser.parse_args(argv)

    root = Path(args.root).resolve()
    include_dir = Path(args.include)
    if not include_dir.is_absolute():
        include_dir = (root / include_dir).resolve()
    out_path = Path(args.out)
    if not out_path.is_absolute():
        out_path = (root / out_path).resolve()
    out_dir = out_path.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    if not include_dir.is_dir():
        print(f"error: include directory not found: {include_dir}", file=sys.stderr)
        return 2

    exclude_dirs = set(args.exclude_dir) if args.exclude_dir else {"detail", "test"}
    headers = collect_headers(include_dir, root, out_dir, exclude_dirs)
    writer = DocWriter(headers, out_dir)
    content = writer.build()
    with open(out_path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(content)

    stats = writer.stats()
    print(f"include      : {include_dir}")
    print(f"output       : {out_path}")
    print(f"module groups: {stats['groups']}")
    print(f"headers      : {stats['headers']}")
    print(f"classes      : {stats['classes']}")
    print(f"enums        : {stats['enums']}")
    print(f"methods      : {stats['methods']} (class methods)")
    print(f"free funcs   : {stats['functions']}")
    print(f"fields       : {stats['fields']}")
    print(f"aliases      : {stats['aliases']}")
    print(f"constants    : {stats['constants']}")
    print(f"macros       : {stats['macros']}")
    print(f"warnings     : {stats['warnings']}")
    print(f"output lines : {content.count(chr(10))}")
    if not args.quiet:
        for header in headers:
            for warning in header.warnings:
                print(f"  warning: {warning}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
