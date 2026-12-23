"""Decode the base64 tar emitted by .rks/dump.sh into .rks/data/ (scratch, not shipped)."""

import base64
import io
import pathlib
import re
import sys
import tarfile

root = pathlib.Path(__file__).resolve().parent
raw = (root / "raw.txt").read_text(encoding="ascii", errors="ignore")
# 只从 "H4sI"（gzip 的 1f 8b 08 在 base64 里就是它）起算：ssh 的输出里
# "dump.shH4sI..." 会被前一行粘连，按前缀切会整体错位 2 个字符。
start = raw.find("H4sI")
if start < 0:
    sys.exit("no H4sI (gzip) marker found in raw.txt")
chunk = raw[start:].strip()
chunk = "".join(re.findall(r"[A-Za-z0-9+/=]", chunk))
blob = base64.b64decode(chunk + "=" * (-len(chunk) % 4))
out = root / "data"
out.mkdir(exist_ok=True)
with tarfile.open(fileobj=io.BytesIO(blob)) as tar:
    tar.extractall(out)
for p in sorted(out.iterdir()):
    print(f"{p.name:24s} {p.stat().st_size:8d} B")
