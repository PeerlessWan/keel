# 非官方脚本示例：用 C ABI 对一条已有通道读一帧。没有官方 Python 包。
import ctypes
import sys
import time

if len(sys.argv) < 4:
    raise SystemExit("用法: cabi_frame.py libkeel_c.so 通道名 payload_bytes")

lib = ctypes.CDLL(sys.argv[1])
lib.keel_subscriber_open.argtypes = [
    ctypes.c_char_p,
    ctypes.c_size_t,
    ctypes.c_size_t,
    ctypes.c_int,
    ctypes.POINTER(ctypes.c_void_p),
]
lib.keel_subscriber_open.restype = ctypes.c_int
lib.keel_subscribe.argtypes = [
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_uint64),
]
lib.keel_subscribe.restype = ctypes.c_int
lib.keel_subscriber_destroy.argtypes = [ctypes.c_void_p]

handle = ctypes.c_void_p()
payload = int(sys.argv[3])
rc = lib.keel_subscriber_open(sys.argv[2].encode(), payload, 4, 1, ctypes.byref(handle))
if rc != 0:
    raise SystemExit("打不开段，退出码 %d" % rc)
buf = ctypes.create_string_buffer(payload)
seq = ctypes.c_uint64()
deadline = time.monotonic() + 2.0
rc = -1
while time.monotonic() < deadline:
    rc = lib.keel_subscribe(handle, buf, payload, ctypes.byref(seq))
    if rc >= 0:
        break
    time.sleep(0.01)
lib.keel_subscriber_destroy(handle)
if rc < 0:
    raise SystemExit("没有读到帧，退出码 %d" % rc)
sys.stdout.buffer.write(buf.raw[:payload])
