#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""Windows 上直接建立 AF_UNIX 裸连接的辅助模块（仅标准库）。

## 为什么需要它

Windows 10 1803 起 Winsock 支持 `AF_UNIX`，但 Windows 版 Python 的
`socket` 模块**没有** `AF_UNIX` 常量，`socket.socket(socket.AF_UNIX, ...)`
会直接报 `bad family`。测试驱动（`run_all.py` / `chaos_soak.py`）需要一个
"不经过 tyke 客户端"的裸连接来：

- 探测服务端是否已经可连接（代替固定 sleep）；
- 向服务端发送畸形字节（半截帧、慢消费者压测）。

这里用 ctypes 调用 `ws2_32` 建套接字并 `connect`，再把句柄交给
`socket.socket(fileno=...)` 包装：读写与超时都走 Python 标准接口。

Windows 的 AF_UNIX 只支持文件系统路径（无抽象命名空间），路径规则与
C++/Go 实现一致：`%TEMP%/tyke_<name>.sock`，必须是正斜杠。
"""

from __future__ import annotations

import ctypes
import os
import socket
import tempfile

# Winsock 的 AF_UNIX 数值（afunix.h）与 WSASocket 的 overlapped 标志。
WIN_AF_UNIX = 1
WSA_FLAG_OVERLAPPED = 1


class _WsaData(ctypes.Structure):
    _fields_ = [
        ("wVersion", ctypes.c_ushort),
        ("wHighVersion", ctypes.c_ushort),
        ("szDescription", ctypes.c_char * 257),
        ("szSystemStatus", ctypes.c_char * 129),
        ("iMaxSockets", ctypes.c_ushort),
        ("iMaxUdpDg", ctypes.c_ushort),
        ("lpVendorInfo", ctypes.c_char_p),
    ]


class _SockaddrUn(ctypes.Structure):
    _fields_ = [("sun_family", ctypes.c_ushort), ("sun_path", ctypes.c_char * 108)]


_winsock = None
_winsock_probed = False


def _ws2():
    """惰性初始化 ws2_32；不可用时返回 None（调用方回退命名管道）。"""
    global _winsock, _winsock_probed
    if _winsock_probed:
        return _winsock
    _winsock_probed = True
    try:
        ws2 = ctypes.WinDLL("ws2_32", use_last_error=True)
        ws2.WSASocketW.restype = ctypes.c_void_p
        ws2.WSASocketW.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                   ctypes.c_void_p, ctypes.c_uint, ctypes.c_ulong]
        ws2.connect.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
        ws2.connect.restype = ctypes.c_int
        ws2.closesocket.argtypes = [ctypes.c_void_p]
        ws2.WSAGetLastError.restype = ctypes.c_int
        data = _WsaData()
        if ws2.WSAStartup(0x202, ctypes.byref(data)) != 0:
            raise OSError("WSAStartup failed")
        _winsock = ws2
    except Exception:  # noqa: BLE001
        _winsock = None
    return _winsock


def socket_path(name: str) -> str:
    """与 C++/Go 实现一致的 AF_UNIX 套接字文件路径。"""
    return os.path.join(tempfile.gettempdir(), "tyke_" + name + ".sock")


def available() -> bool:
    """Winsock 是否能创建 AF_UNIX 套接字（不 bind，不留文件）。"""
    ws2 = _ws2()
    if ws2 is None:
        return False
    handle = ws2.WSASocketW(WIN_AF_UNIX, socket.SOCK_STREAM, 0, None, 0, WSA_FLAG_OVERLAPPED)
    if not handle or handle == ctypes.c_void_p(-1).value:
        return False
    ws2.closesocket(ctypes.c_void_p(handle))
    return True


def connect(path: str, timeout: float = 3.0) -> socket.socket:
    """连接一个 AF_UNIX 路径，返回包装后的 Python socket（读写按 timeout 超时）。"""
    ws2 = _ws2()
    if ws2 is None:
        raise OSError("winsock unavailable")
    raw = path.replace("\\", "/").encode("utf-8")
    if len(raw) >= 108:
        raise OSError(f"AF_UNIX path too long: {path}")
    addr = _SockaddrUn()
    addr.sun_family = WIN_AF_UNIX
    addr.sun_path = raw
    addr_len = 2 + len(raw) + 1  # offsetof(sun_path) + 路径 + NUL

    handle = ws2.WSASocketW(WIN_AF_UNIX, socket.SOCK_STREAM, 0, None, 0, WSA_FLAG_OVERLAPPED)
    if not handle or handle == ctypes.c_void_p(-1).value:
        raise OSError(f"WSASocket(AF_UNIX) failed: {ws2.WSAGetLastError()}")
    if ws2.connect(ctypes.c_void_p(handle), ctypes.byref(addr), addr_len) != 0:
        err = ws2.WSAGetLastError()
        ws2.closesocket(ctypes.c_void_p(handle))
        raise OSError(err, f"connect({path}) failed")
    sock = socket.socket(fileno=handle)
    sock.settimeout(timeout)
    return sock
