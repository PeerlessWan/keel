"""Keel 官方 Python 包：ctypes 包一层稳定 C ABI。"""

from __future__ import annotations

import ctypes
import os
from ctypes import POINTER, c_char_p, c_int, c_size_t, c_uint64, c_void_p

_lib_name = os.environ.get("KEEL_C_LIB", "libkeel_c.so")
_lib = ctypes.CDLL(_lib_name)

_lib.keel_abi_version.restype = ctypes.c_uint32
_lib.keel_publisher_create.argtypes = [c_char_p, c_size_t, c_size_t, c_int, POINTER(c_void_p)]
_lib.keel_publisher_create.restype = c_int
_lib.keel_publish.argtypes = [c_void_p, c_void_p, c_size_t]
_lib.keel_publish.restype = c_int
_lib.keel_publisher_destroy.argtypes = [c_void_p]
_lib.keel_subscriber_open.argtypes = [c_char_p, c_size_t, c_size_t, c_int, POINTER(c_void_p)]
_lib.keel_subscriber_open.restype = c_int
_lib.keel_channel_options_init.argtypes = [c_void_p]
_lib.keel_publisher_create_v2.argtypes = [c_void_p, POINTER(c_void_p)]
_lib.keel_publisher_create_v2.restype = c_int
_lib.keel_subscriber_open_v2.argtypes = [c_void_p, POINTER(c_void_p)]
_lib.keel_subscriber_open_v2.restype = c_int
_lib.keel_subscriber_wait.argtypes = [c_void_p, c_uint64]
_lib.keel_subscriber_wait.restype = c_int


class ChannelOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", c_size_t),
        ("name", c_char_p),
        ("payload_bytes", c_size_t),
        ("depth", c_size_t),
        ("max_subscribers", c_size_t),
        ("delivery", c_int),
        ("lease_timeout_ns", c_uint64),
        ("header", c_int),
        ("notify", c_int),
        ("auth", c_int),
        ("integrity", c_int),
        ("encrypt", c_int),
        ("auth_key", c_void_p),
        ("auth_key_size", c_size_t),
        ("encrypt_key", c_void_p),
        ("encrypt_key_size", c_size_t),
    ]


def _make_options(name, payload_bytes, depth, delivery, notify=0, auth=0, integrity=0,
                  encrypt=0, auth_key=None, encrypt_key=None, header=0, max_subscribers=4):
    opts = ChannelOptions()
    _lib.keel_channel_options_init(ctypes.byref(opts))
    opts.name = name.encode()
    opts.payload_bytes = payload_bytes
    opts.depth = depth
    opts.max_subscribers = max_subscribers
    opts.delivery = delivery
    opts.header = header
    opts.notify = notify
    opts.auth = auth
    opts.integrity = integrity
    opts.encrypt = encrypt
    keep = []
    if auth_key is not None:
        buf = ctypes.create_string_buffer(bytes(auth_key), len(auth_key))
        keep.append(buf)
        opts.auth_key = ctypes.cast(buf, c_void_p)
        opts.auth_key_size = len(auth_key)
    if encrypt_key is not None:
        buf = ctypes.create_string_buffer(bytes(encrypt_key), len(encrypt_key))
        keep.append(buf)
        opts.encrypt_key = ctypes.cast(buf, c_void_p)
        opts.encrypt_key_size = len(encrypt_key)
    opts._keep = keep
    return opts
_lib.keel_subscribe.argtypes = [c_void_p, c_void_p, c_size_t, POINTER(c_uint64)]
_lib.keel_subscribe.restype = c_int
_lib.keel_subscriber_destroy.argtypes = [c_void_p]
_lib.keel_publisher_loan.argtypes = [
    c_void_p,
    c_size_t,
    POINTER(c_void_p),
    POINTER(c_size_t),
    POINTER(c_void_p),
]
_lib.keel_publisher_loan.restype = c_int
_lib.keel_loan_commit.argtypes = [c_void_p]
_lib.keel_loan_commit.restype = c_int
_lib.keel_subscriber_borrow.argtypes = [
    c_void_p,
    POINTER(c_void_p),
    POINTER(c_size_t),
    POINTER(c_uint64),
]
_lib.keel_subscriber_borrow.restype = c_int
_lib.keel_subscriber_release.argtypes = [c_void_p]
_lib.keel_loan_discard.argtypes = [c_void_p]
_lib.keel_paramset_create.argtypes = [c_char_p, POINTER(c_void_p)]
_lib.keel_paramset_create.restype = c_int
_lib.keel_paramset_declare.argtypes = [c_void_p, c_char_p, ctypes.c_double]
_lib.keel_paramset_declare.restype = c_int
_lib.keel_paramset_get.argtypes = [c_void_p, c_char_p, ctypes.c_double, POINTER(ctypes.c_double)]
_lib.keel_paramset_get.restype = c_int
_lib.keel_paramset_destroy.argtypes = [c_void_p]
_STEP = ctypes.CFUNCTYPE(c_int, c_void_p)
_lib.keel_scheduler_create.argtypes = [c_size_t, POINTER(c_void_p)]
_lib.keel_scheduler_create.restype = c_int
_lib.keel_scheduler_configure.argtypes = [
    c_void_p,
    c_size_t,
    c_char_p,
    ctypes.c_double,
    c_int,
    c_int,
    c_uint64,
]
_lib.keel_scheduler_configure.restype = c_int
_lib.keel_scheduler_set_component.argtypes = [c_void_p, c_size_t, _STEP, c_void_p]
_lib.keel_scheduler_set_component.restype = c_int
_lib.keel_scheduler_start.argtypes = [c_void_p]
_lib.keel_scheduler_start.restype = c_int
_lib.keel_scheduler_stop.argtypes = [c_void_p]
_lib.keel_scheduler_stop.restype = c_int
_lib.keel_scheduler_destroy.argtypes = [c_void_p]


def abi_version() -> int:
    return int(_lib.keel_abi_version())


class Publisher:
    def __init__(self, name: str, payload_bytes: int, depth: int = 4, delivery: int = 1,
                 notify: int = 0, auth: int = 0, integrity: int = 0, encrypt: int = 0,
                 auth_key=None, encrypt_key=None, header: int = 0):
        handle = c_void_p()
        if notify or auth or integrity or encrypt or header or auth_key or encrypt_key:
            opts = _make_options(name, payload_bytes, depth, delivery, notify, auth, integrity,
                                 encrypt, auth_key, encrypt_key, header)
            self._opts = opts
            self._name = opts.name
            rc = _lib.keel_publisher_create_v2(ctypes.byref(opts), handle)
        else:
            rc = _lib.keel_publisher_create(name.encode(), payload_bytes, depth, delivery, handle)
        if rc != 0:
            raise RuntimeError(f"publisher create failed: {rc}")
        self._handle = handle
        self.payload_bytes = payload_bytes

    def publish(self, data: bytes) -> None:
        if len(data) > self.payload_bytes:
            raise RuntimeError(f"publish failed: payload too large")
        if len(data) < self.payload_bytes:
            data = data + bytes(self.payload_bytes - len(data))
        buf = ctypes.create_string_buffer(data, len(data))
        rc = _lib.keel_publish(self._handle, buf, len(data))
        if rc != 0:
            raise RuntimeError(f"publish failed: {rc}")

    def loan(self, size: int):
        data = c_void_p()
        capacity = c_size_t()
        loan = c_void_p()
        rc = _lib.keel_publisher_loan(self._handle, size, data, capacity, loan)
        if rc != 0:
            raise RuntimeError(f"loan failed: {rc}")
        return data, int(capacity.value), loan

    def commit_loan(self, loan) -> None:
        rc = _lib.keel_loan_commit(loan)
        if rc != 0:
            raise RuntimeError(f"loan commit failed: {rc}")

    def close(self) -> None:
        if self._handle:
            _lib.keel_publisher_destroy(self._handle)
            self._handle = None


class Subscriber:
    def __init__(self, name: str, payload_bytes: int, depth: int = 4, delivery: int = 1,
                 notify: int = 0, auth: int = 0, integrity: int = 0, encrypt: int = 0,
                 auth_key=None, encrypt_key=None, header: int = 0):
        handle = c_void_p()
        if notify or auth or integrity or encrypt or header or auth_key or encrypt_key:
            opts = _make_options(name, payload_bytes, depth, delivery, notify, auth, integrity,
                                 encrypt, auth_key, encrypt_key, header)
            self._opts = opts
            self._name = opts.name
            rc = _lib.keel_subscriber_open_v2(ctypes.byref(opts), handle)
        else:
            rc = _lib.keel_subscriber_open(name.encode(), payload_bytes, depth, delivery, handle)
        if rc != 0:
            raise RuntimeError(f"subscriber open failed: {rc}")
        self._handle = handle
        self.payload_bytes = payload_bytes

    def read(self) -> tuple[bytes, int] | None:
        buf = ctypes.create_string_buffer(self.payload_bytes)
        seq = c_uint64()
        rc = _lib.keel_subscribe(self._handle, buf, self.payload_bytes, seq)
        if rc < 0:
            return None
        return buf.raw, int(seq.value)

    def borrow(self):
        data = c_void_p()
        length = c_size_t()
        seq = c_uint64()
        rc = _lib.keel_subscriber_borrow(self._handle, data, length, seq)
        if rc < 0:
            return None
        return data, int(length.value), int(seq.value)

    def wait(self, timeout_ns: int = 0) -> bool:
        return _lib.keel_subscriber_wait(self._handle, timeout_ns) == 0

    def release(self) -> None:
        _lib.keel_subscriber_release(self._handle)

    def close(self) -> None:
        if self._handle:
            _lib.keel_subscriber_destroy(self._handle)
            self._handle = None


class ParamSet:
    def __init__(self, name: str):
        handle = c_void_p()
        rc = _lib.keel_paramset_create(name.encode(), handle)
        if rc != 0:
            raise RuntimeError(f"paramset create failed: {rc}")
        self._handle = handle

    def declare(self, key: str, default_value: float) -> None:
        rc = _lib.keel_paramset_declare(self._handle, key.encode(), float(default_value))
        if rc != 0:
            raise RuntimeError(f"paramset declare failed: {rc}")

    def get(self, key: str, fallback: float = 0.0) -> float:
        out = ctypes.c_double()
        rc = _lib.keel_paramset_get(self._handle, key.encode(), float(fallback), out)
        if rc != 0:
            raise RuntimeError(f"paramset get failed: {rc}")
        return float(out.value)

    def close(self) -> None:
        if self._handle:
            _lib.keel_paramset_destroy(self._handle)
            self._handle = None


class Scheduler:
    def __init__(self, count: int):
        handle = c_void_p()
        rc = _lib.keel_scheduler_create(count, handle)
        if rc != 0:
            raise RuntimeError(f"scheduler create failed: {rc}")
        self._handle = handle
        self._callbacks = []

    def configure(self, index: int, name: str, rate_hz: float) -> None:
        rc = _lib.keel_scheduler_configure(
            self._handle, index, name.encode(), float(rate_hz), -1, 0, 0
        )
        if rc != 0:
            raise RuntimeError(f"scheduler configure failed: {rc}")

    def set_component(self, index: int, step) -> None:
        cb = _STEP(step)
        self._callbacks.append(cb)
        rc = _lib.keel_scheduler_set_component(self._handle, index, cb, None)
        if rc != 0:
            raise RuntimeError(f"scheduler set_component failed: {rc}")

    def start(self) -> None:
        rc = _lib.keel_scheduler_start(self._handle)
        if rc != 0:
            raise RuntimeError(f"scheduler start failed: {rc}")

    def stop(self) -> None:
        rc = _lib.keel_scheduler_stop(self._handle)
        if rc != 0:
            raise RuntimeError(f"scheduler stop failed: {rc}")

    def close(self) -> None:
        if self._handle:
            _lib.keel_scheduler_destroy(self._handle)
            self._handle = None
