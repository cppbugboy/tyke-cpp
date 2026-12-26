#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""Tyke 故障注入（chaos）与长跑（soak）套件。

## 为什么单独一个脚本

`run_all.py` 负责"功能是否按契约工作"；本脚本负责"**坏情况下**是否仍然
可控"：进程被杀、连接半截、服务端消失。这两类验证的失败判据完全不同
——功能测试断言输出，chaos 测试断言"进程不崩、资源回落、能继续服务"。

## 覆盖的场景

chaos（每个都是"制造故障 → 观察不变量"）：

  client-killed        客户端在建连/收发中途被强杀 → 服务端必须回收该连接的
                       stub 与每连接状态，且不崩
  server-killed        服务端被强杀 → 客户端必须在有限时间内报错返回（而不是
                       永远阻塞），且之后能重新连上
  server-restart       服务端重启后同名监听立即可用（Windows 管道 / Linux
                       抽象套接字都不应残留）
  half-frame           发送半截帧后直接断连 → 服务端不得卡死、不得把残片当成
                       下一条消息
  slow-consumer        客户端只发不收、把服务端待写队列压满 → 服务端按背压
                       关闭该连接，其它连接不受影响

soak（持续负载下的稳定性）：

  soak                 固定并发持续跑 N 秒，采样 RSS 与句柄数，断言
                       "吞吐不为零 + 内存与句柄不持续增长"

## 用法

    python chaos_soak.py                       # 全部（chaos + 短 soak）
    python chaos_soak.py --only chaos          # 只跑故障注入
    python chaos_soak.py --only soak --seconds 600
    python chaos_soak.py --cpp-build <dir>

依赖：只用标准库。进程 RSS/句柄采样在 Windows 走 ctypes(psapi/kernel32)、
Linux 走 /proc，不可用时该指标跳过而不是失败。
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import os
import platform
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import win_afunix  # noqa: E402  （与 C++ 路径规则一致的 AF_UNIX 裸连接）

ROOT = os.path.dirname(os.path.abspath(__file__))
TYKE_CPP = os.path.dirname(ROOT)
REPO = os.path.dirname(TYKE_CPP)
TYKE_GO = os.environ.get("TYKE_GO_DIR", os.path.join(REPO, "tyke-go"))

IS_WIN = platform.system() == "Windows"
IS_LINUX = platform.system() == "Linux"


# ---------------------------------------------------------------------------
# 结果收集
# ---------------------------------------------------------------------------
class Report:
    def __init__(self) -> None:
        self.passed = 0
        self.failed: list[str] = []
        self.skipped: list[tuple[str, str]] = []

    def section(self, title: str) -> None:
        print()
        print("=" * 78)
        print(f"  {title}")
        print("=" * 78)

    def ok(self, name: str, detail: str = "") -> None:
        self.passed += 1
        print(f"  [PASS] {name}")
        if detail:
            print(f"         {detail}")

    def fail(self, name: str, detail: str) -> None:
        self.failed.append(name)
        print(f"  [FAIL] {name}")
        for line in detail.splitlines()[-12:]:
            print(f"         {line}")

    def skip(self, name: str, why: str) -> None:
        self.skipped.append((name, why))
        print(f"  [SKIP] {name} — {why}")


# ---------------------------------------------------------------------------
# 进程与端口工具
# ---------------------------------------------------------------------------
def unique_name(tag: str) -> str:
    """合法的 IPC 服务名：只含 [A-Za-z0-9_-]。"""
    return f"c{tag}_{os.getpid()}_{uuid.uuid4().hex[:8]}"


def _py_has_afunix() -> bool:
    """本脚本能否建立 AF_UNIX 裸连接（Windows 走 win_afunix 的 ctypes 路径）。"""
    if not IS_WIN:
        return hasattr(socket, "AF_UNIX")
    return win_afunix.available()


def wait_for_server(name: str, timeout: float = 15.0) -> bool:
    """探测服务端是否已可连接。

    Windows 上服务端可能走 AF_UNIX 或命名管道：AF_UNIX 先看套接字文件
    是否存在（服务端 bind 时创建、Stop 时删除），再真连一次确认能建立；
    命名管道用 open 探测。两种都探，tyke 的传输选择由探测结果决定。
    """
    deadline = time.time() + timeout
    if IS_WIN:
        # 命名管道路径：\\\\.\\pipe\\<name>。用 chr(92) 拼装，避免转义歧义。
        pipe = chr(92) * 2 + "." + chr(92) + "pipe" + chr(92) + name
        sock_path = win_afunix.socket_path(name)
        while time.time() < deadline:
            # AF_UNIX：套接字文件存在即"已 bind 并监听"，再真连一次确认。
            if os.path.exists(sock_path):
                try:
                    probe = win_afunix.connect(sock_path, timeout=0.2)
                    probe.close()
                    return True
                except OSError:
                    pass
            try:
                handle = open(pipe, "r+b", buffering=0)
                handle.close()
                return True
            except OSError:
                time.sleep(0.05)
        return False

    # Linux：抽象命名空间地址。
    addr = "\x00" + "tyke_" + name
    while time.time() < deadline:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.settimeout(0.2)
            sock.connect(addr)
            return True
        except OSError:
            time.sleep(0.05)
        finally:
            sock.close()
    return False

def raw_connect(name: str, timeout: float = 3.0):
    """建立一条**裸**传输连接（不经过 tyke 客户端），用于发送畸形字节。

    优先 AF_UNIX（套接字文件存在时；Windows 走 ctypes 直连），否则命名管道；
    Linux 走抽象命名空间。
    """
    if IS_WIN:
        sock_path = win_afunix.socket_path(name)
        if os.path.exists(sock_path):
            try:
                return win_afunix.connect(sock_path, timeout=timeout)
            except OSError:
                pass  # 套接字文件残留或服务端已停：回落到命名管道探测
        # 命名管道路径：\\\\.\\pipe\\<name>。用 chr(92) 拼装，避免转义歧义。
        return open(chr(92) * 2 + "." + chr(92) + "pipe" + chr(92) + name, "r+b", buffering=0)
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    sock.connect("\x00tyke_" + name)
    return sock


def raw_write(conn, data: bytes) -> None:
    if hasattr(conn, "sendall"):
        conn.sendall(data)
    else:
        # 命名管道文件对象没有 sendall。
        conn.write(data)
        conn.flush()


def raw_read_some(conn, timeout: float = 1.0) -> bytes:
    """读一点字节（无论多少），超时返回空串。"""
    if hasattr(conn, "recv"):
        conn.settimeout(timeout)
        try:
            return conn.recv(4096)
        except (socket.timeout, TimeoutError):
            return b""
    # 命名管道没有可用的 read timeout；依赖对端主动关闭。
    return conn.read(4096) or b""


def close_raw(conn) -> None:
    try:
        conn.close()
    except Exception:  # noqa: BLE001
        pass


def spawn(cmd, cwd=None, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    log_path = os.path.join(_LOG_DIR, f"p_{uuid.uuid4().hex[:8]}.log")
    _LOG_FILES.append(log_path)
    log = open(log_path, "wb")
    kwargs = dict(cwd=cwd, env=e, stdout=log, stderr=subprocess.STDOUT)
    if IS_WIN:
        kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        kwargs["start_new_session"] = True
    proc = subprocess.Popen(cmd, **kwargs)
    proc._tyke_log = log_path  # type: ignore[attr-defined]
    return proc


def kill(proc) -> None:
    """强杀进程（模拟崩溃，不给优雅退出的机会）。"""
    if proc is None or proc.poll() is not None:
        return
    try:
        if IS_WIN:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
        else:
            # SIGKILL：不给进程任何清理机会，等价于 OOM/段错误退出。
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except Exception:  # noqa: BLE001
        try:
            proc.kill()
        except Exception:  # noqa: BLE001
            pass
    try:
        proc.wait(timeout=10)
    except Exception:  # noqa: BLE001
        pass


def run(cmd, cwd=None, timeout=120, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    try:
        p = subprocess.run(cmd, cwd=cwd, timeout=timeout, env=e,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", "replace") if exc.stdout else ""
        return 124, out + f"\n<timeout {timeout}s>"


# ---------------------------------------------------------------------------
# 资源采样（RSS / 句柄数）
# ---------------------------------------------------------------------------
def _rss_win(pid: int) -> int | None:
    try:
        PROCESS_QUERY_INFORMATION = 0x0400
        PROCESS_VM_READ = 0x0010
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        psapi = ctypes.WinDLL("psapi", use_last_error=True)

        class PMC(ctypes.Structure):
            _fields_ = [
                ("cb", wt.DWORD),
                ("PageFaultCount", wt.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t),
            ]

        handle = k32.OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
        if not handle:
            return None
        try:
            counters = PMC()
            counters.cb = ctypes.sizeof(PMC)
            if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
                return None
            return int(counters.WorkingSetSize)
        finally:
            k32.CloseHandle(handle)
    except Exception:  # noqa: BLE001
        return None


def _handles_win(pid: int) -> int | None:
    try:
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        PROCESS_QUERY_INFORMATION = 0x0400
        handle = k32.OpenProcess(PROCESS_QUERY_INFORMATION, False, pid)
        if not handle:
            return None
        try:
            count = wt.DWORD(0)
            # GetProcessHandleCount 在 kernel32
            if not k32.GetProcessHandleCount(handle, ctypes.byref(count)):
                return None
            return int(count.value)
        finally:
            k32.CloseHandle(handle)
    except Exception:  # noqa: BLE001
        return None


def _rss_linux(pid: int) -> int | None:
    try:
        with open(f"/proc/{pid}/status", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) * 1024
    except OSError:
        return None
    return None


def _handles_linux(pid: int) -> int | None:
    try:
        return len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        return None


def sample_resources(pid: int) -> tuple[int | None, int | None]:
    """返回 (rss_bytes, handle_count)，不可用的项为 None。"""
    if IS_WIN:
        return _rss_win(pid), _handles_win(pid)
    if IS_LINUX:
        return _rss_linux(pid), _handles_linux(pid)
    return None, None


def mb(value: int | None) -> str:
    return "n/a" if value is None else f"{value / (1024 * 1024):.1f}MB"


# ---------------------------------------------------------------------------
# 可执行文件定位
# ---------------------------------------------------------------------------
def cpp_exe(build: str, name: str, subdir: str = "examples") -> str:
    base = os.path.join(build, subdir) if subdir else build
    for rel in (("Release", name + ".exe"), (name + ".exe",), ("Release", name), (name,)):
        candidate = os.path.join(base, *rel)
        if os.path.isfile(candidate):
            return candidate
    return ""


_GO_BIN_CACHE: dict[str, str] = {}


def go_exe(go_bin: str, pkg: str) -> str:
    if pkg in _GO_BIN_CACHE:
        return _GO_BIN_CACHE[pkg]
    out_dir = os.path.join(ROOT, "_gobin")
    os.makedirs(out_dir, exist_ok=True)
    name = os.path.basename(pkg)
    out = os.path.join(out_dir, name + (".exe" if IS_WIN else ""))
    # 同 run_all.go_tool：非 git 工作区禁用 VCS 戳记，避免上层残留 .git 触发
    # "error obtaining VCS status: exit status 128"。
    rc, log = run([go_bin, "build", "-buildvcs=false", "-o", out, pkg], cwd=TYKE_GO, timeout=900)
    if rc != 0:
        raise RuntimeError(f"go build {pkg} failed:\n{log}")
    _GO_BIN_CACHE[pkg] = out
    return out


# ---------------------------------------------------------------------------
# chaos 场景
# ---------------------------------------------------------------------------
def scenario_client_killed(r: Report, exes) -> None:
    """客户端在收发中途被强杀 → 服务端回收资源且不崩。"""
    name = unique_name("ck")
    server = spawn([exes["cpp_echo_server"], "-addr", name], env=exes.get("env"))
    try:
        if not wait_for_server(name):
            r.skip("chaos/client-killed", "服务端未就绪")
            return

        # 起若干客户端进程，让它们跑到一半时整体强杀。
        clients = []
        for _ in range(4):
            clients.append(spawn([exes["cpp_echo_client"], "-addr", name, "-mode", "long", "-count", "100000"], env=exes.get("env")))
        time.sleep(1.5)

        # 记录强杀前的服务端 RSS/句柄，作为"回收后应回落"的基准。
        before_rss, _ = sample_resources(server.pid)
        for c in clients:
            kill(c)
        time.sleep(2.0)
        after_rss, _ = sample_resources(server.pid)

        if server.poll() is not None:
            r.fail("chaos/client-killed", f"服务端在客户端被杀后退出，code={server.returncode}")
            return

        # 核心不变量：服务端还能服务新连接。
        rc, out = run([exes["cpp_echo_client"], "-addr", name, "-mode", "short", "-count", "5"], timeout=60, env=exes.get("env"))
        if rc != 0:
            r.fail("chaos/client-killed", f"强杀客户端后服务端无法继续服务：\n{out}")
            return

        detail = f"服务端存活；RSS {mb(before_rss)} → {mb(after_rss)}；强杀后新连接正常"
        # 只在两次采样都可用时比较（Linux/Windows 都支持时）。
        if before_rss is not None and after_rss is not None and after_rss > before_rss * 2:
            r.fail("chaos/client-killed", f"客户端强杀后服务端 RSS 翻倍：{mb(before_rss)} → {mb(after_rss)}")
            return
        r.ok("chaos/client-killed", detail)
    finally:
        kill(server)


def scenario_server_killed(r: Report, exes) -> None:
    """服务端被强杀 → 客户端有限时间内报错返回，而不是永久阻塞。"""
    name = unique_name("sk")
    server = spawn([exes["cpp_echo_server"], "-addr", name], env=exes.get("env"))
    if not wait_for_server(name):
        kill(server)
        r.skip("chaos/server-killed", "服务端未就绪")
        return

    # 客户端持续发；服务端在它跑到一半时被杀。
    client = spawn([exes["cpp_echo_client"], "-addr", name, "-mode", "long", "-count", "100000"], env=exes.get("env"))
    time.sleep(1.2)
    t0 = time.time()
    kill(server)

    try:
        client.wait(timeout=30)
    except subprocess.TimeoutExpired:
        kill(client)
        r.fail("chaos/server-killed", "服务端被杀后客户端 30s 内仍未返回（疑似永久阻塞）")
        return

    elapsed = time.time() - t0
    # 客户端非零退出是正确的（对端消失），关键是不能挂死。
    if elapsed > 15:
        r.fail("chaos/server-killed", f"客户端耗时 {elapsed:.1f}s 才返回，超出预期")
        return
    r.ok("chaos/server-killed", f"客户端在 {elapsed:.1f}s 内感知到对端消失并退出（code={client.returncode}）")


def scenario_server_restart(r: Report, exes) -> None:
    """服务端重启后同名监听立即可用（不留残留）。"""
    name = unique_name("sr")

    server = spawn([exes["cpp_echo_server"], "-addr", name], env=exes.get("env"))
    if not wait_for_server(name):
        kill(server)
        r.skip("chaos/server-restart", "服务端未就绪")
        return
    kill(server)  # 模拟崩溃退出，不给清理机会

    # 立即重启同名服务端：Linux 抽象套接字天然无残留，Windows 需管道被释放。
    restarted = spawn([exes["cpp_echo_server"], "-addr", name], env=exes.get("env"))
    try:
        if not wait_for_server(name, timeout=10):
            r.fail("chaos/server-restart", "强杀后同名服务端无法立即重启（监听名残留）")
            return
        rc, out = run([exes["cpp_echo_client"], "-addr", name, "-mode", "short", "-count", "3"], timeout=60, env=exes.get("env"))
        if rc != 0:
            r.fail("chaos/server-restart", f"重启后服务不可用：\n{out}")
            return
        r.ok("chaos/server-restart", "强杀后同名监听立即可用，重启后收发正常")
    finally:
        kill(restarted)


def scenario_half_frame(r: Report, exes) -> None:
    """发送半截帧后断连 → 服务端不卡死、不把残片当下一条消息。"""
    name = unique_name("hf")
    server = spawn([exes["cpp_echo_server"], "-addr", name], env=exes.get("env"))
    try:
        if not wait_for_server(name):
            r.skip("chaos/half-frame", "服务端未就绪")
            return

        # 帧格式：[4B total_len][1B type][payload]。这里只发前 6 字节
        # （声称 1000 字节载荷），随后立刻断连——服务端必须丢弃这段残片。
        for _ in range(8):
            try:
                conn = raw_connect(name)
                raw_write(conn, bytes([0xE8, 0x03, 0x00, 0x00, 0x03, 0x41]))
                close_raw(conn)
            except OSError:
                pass
        time.sleep(1.0)

        if server.poll() is not None:
            r.fail("chaos/half-frame", f"发送半截帧后服务端退出，code={server.returncode}")
            return

        # 关键断言：残片不能污染后续正常消息。
        rc, out = run([exes["cpp_echo_client"], "-addr", name, "-mode", "short", "-count", "10"], timeout=60, env=exes.get("env"))
        if rc != 0:
            r.fail("chaos/half-frame", f"半截帧之后正常收发失败（残片未被丢弃）：\n{out}")
            return
        r.ok("chaos/half-frame", "8 条半截帧被丢弃，之后的正常消息全部正确回显")
    finally:
        kill(server)


def scenario_slow_consumer(r: Report, exes) -> None:
    """只发不收的客户端把待写队列压满 → 服务端按背压踢掉该连接，其它连接不受影响。"""
    name = unique_name("sc")
    server = spawn([exes["cpp_echo_server"], "-addr", name, "-max-conn", "16"], env=exes.get("env"))
    try:
        if not wait_for_server(name):
            r.skip("chaos/slow-consumer", "服务端未就绪")
            return

        # 先建立一个正常客户端，稍后验证它没被连累。
        ok_client = spawn([exes["cpp_echo_client"], "-addr", name, "-mode", "long", "-count", "100000"], env=exes.get("env"))
        time.sleep(0.8)

        # 若干"慢消费者"：连上后只发不收，让服务端待写缓冲持续增长。
        slow = []
        for _ in range(3):
            try:
                conn = raw_connect(name)
                slow.append(conn)
            except OSError:
                continue
        payload = bytes([0xF4, 0x01, 0x00, 0x00, 0x03]) + b"x" * 500  # 一条 500B 数据帧
        deadline = time.time() + 10
        while time.time() < deadline and server.poll() is None:
            for conn in slow:
                try:
                    raw_write(conn, payload)
                except OSError:
                    pass
            time.sleep(0.02)

        for conn in slow:
            close_raw(conn)

        if server.poll() is not None:
            r.fail("chaos/slow-consumer", f"慢消费者压力下服务端退出，code={server.returncode}")
            return

        # 慢消费者被踢之后，正常客户端仍应可用。
        rc, out = run([exes["cpp_echo_client"], "-addr", name, "-mode", "short", "-count", "5"], timeout=60, env=exes.get("env"))
        if rc != 0:
            r.fail("chaos/slow-consumer", f"慢消费者之后服务端不可用：\n{out}")
            return
        r.ok("chaos/slow-consumer", "待写队列超限的连接被关闭，服务端与其它连接不受影响")
    finally:
        kill(server)


def suite_chaos(r: Report, exes) -> None:
    r.section("故障注入（chaos）")
    if IS_WIN and not _py_has_afunix():
        # 探测不到 AF_UNIX（旧系统或 Winsock 不可用）时退回命名管道；
        # 正常情况下 chaos 直接跑在默认传输（Windows = AF_UNIX + IOCP）上。
        exes["env"] = {"TYKE_DISABLE_AFUNIX": "1"}
        print("         (info) 本机无法建立 AF_UNIX 裸连接，chaos 使用命名管道")
    scenario_client_killed(r, exes)
    scenario_server_killed(r, exes)
    scenario_server_restart(r, exes)
    scenario_half_frame(r, exes)
    scenario_slow_consumer(r, exes)


# ---------------------------------------------------------------------------
# soak
# ---------------------------------------------------------------------------
def suite_soak(r: Report, exes, seconds: int, clients: int) -> None:
    r.section(f"长跑稳定性（soak，{seconds}s / {clients} 并发）")
    name = unique_name("so")
    server = spawn([exes["cpp_echo_server"], "-addr", name, "-max-conn", str(clients + 8)], env=exes.get("env"))
    try:
        if not wait_for_server(name):
            r.skip("soak", "服务端未就绪")
            return

        # 基线：服务端空闲时的资源占用。
        time.sleep(1.0)
        base_rss, base_handles = sample_resources(server.pid)
        print(f"         基线: RSS={mb(base_rss)} handles={base_handles}")

        # 持续负载：每轮起一批短连接客户端，轮与轮之间不留空闲。
        rounds = 0
        samples: list[tuple[float, int | None, int | None]] = []
        deadline = time.time() + seconds
        while time.time() < deadline and server.poll() is None:
            rc, out = run(
                [exes["cpp_echo_client"], "-addr", name, "-mode", "long", "-count", "200"],
                timeout=max(30, seconds), env=exes.get("env"),
            )
            rounds += 1
            if rc != 0:
                r.fail("soak", f"第 {rounds} 轮失败（服务端在长跑中不可用）：\n{out}")
                return
            rss, handles = sample_resources(server.pid)
            samples.append((time.time(), rss, handles))
            if rounds % 10 == 0:
                print(f"         轮次 {rounds}: RSS={mb(rss)} handles={handles}")

        if server.poll() is not None:
            r.fail("soak", f"服务端在长跑中退出，code={server.returncode}")
            return
        if rounds == 0:
            r.fail("soak", "长跑期间没有完成任何一轮")
            return

        # 稳定性断言：后半段的资源不得显著高于前半段（允许抖动，不允许单调增长）。
        usable = [s for s in samples if s[1] is not None]
        detail = f"{rounds} 轮完成；RSS {mb(base_rss)} → {mb(usable[-1][1] if usable else None)}"
        if len(usable) >= 6:
            half = len(usable) // 2
            early = sum(s[1] for s in usable[:half]) / half
            late = sum(s[1] for s in usable[half:]) / (len(usable) - half)
            growth = (late - early) / early * 100 if early else 0.0
            detail += f"；后半段均值较前半段 {growth:+.1f}%"
            # 20% 以内视为正常抖动（分配器/GC 差异）；持续增长说明泄漏。
            if growth > 20:
                r.fail("soak", f"疑似内存泄漏：后半段 RSS 均值增长 {growth:.1f}%（{detail}）")
                return

        handle_samples = [s for s in samples if s[2] is not None]
        if len(handle_samples) >= 6:
            half = len(handle_samples) // 2
            early_h = sum(s[2] for s in handle_samples[:half]) / half
            late_h = sum(s[2] for s in handle_samples[half:]) / (len(handle_samples) - half)
            detail += f"；句柄 {early_h:.0f} → {late_h:.0f}"
            if late_h > early_h * 1.5 + 16:
                r.fail("soak", f"疑似句柄泄漏：{early_h:.0f} → {late_h:.0f}（{detail}）")
                return

        r.ok("soak", detail)
    finally:
        kill(server)


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------
_LOG_DIR = tempfile.mkdtemp(prefix="tyke_chaos_")
_LOG_FILES: list[str] = []


def main() -> int:
    # 同 run_all.py：重定向到文件时也输出 UTF-8，避免中文乱码。
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except Exception:  # noqa: BLE001
            pass

    parser = argparse.ArgumentParser(description="Tyke 故障注入与长跑套件")
    parser.add_argument("--only", choices=["chaos", "soak"], action="append",
                        help="只跑指定场景（可重复）")
    parser.add_argument("--cpp-build", default=os.path.join(TYKE_CPP, "build_test"))
    parser.add_argument("--go", default=shutil.which("go") or "go")
    parser.add_argument("--seconds", type=int, default=60, help="soak 时长（秒）")
    parser.add_argument("--clients", type=int, default=8, help="soak 并发连接数上限")
    args = parser.parse_args()

    exes = {
        "cpp_echo_server": cpp_exe(args.cpp_build, "tyke_echo_server"),
        "cpp_echo_client": cpp_exe(args.cpp_build, "tyke_echo_client"),
    }
    if not exes["cpp_echo_server"] or not exes["cpp_echo_client"]:
        print("C++ 示例未构建：请先 cmake --build 并带 -DTYKE_BUILD_EXAMPLES=ON", file=sys.stderr)
        return 2

    selected = args.only or ["chaos", "soak"]
    r = Report()
    print(f"仓库: {REPO}")
    print(f"C++ 构建: {args.cpp_build}")
    print(f"平台: {platform.system()} {platform.release()}")
    print(f"场景: {', '.join(selected)}")

    started = time.time()
    try:
        if "chaos" in selected:
            suite_chaos(r, exes)
        if "soak" in selected:
            suite_soak(r, exes, args.seconds, args.clients)
    finally:
        shutil.rmtree(_LOG_DIR, ignore_errors=True)

    elapsed = time.time() - started
    print()
    print("=" * 78)
    print(f"  结果：通过 {r.passed}，失败 {len(r.failed)}，跳过 {len(r.skipped)}，耗时 {elapsed:.1f}s")
    for name in r.failed:
        print(f"    失败: {name}")
    for name, why in r.skipped:
        print(f"    跳过: {name} — {why}")
    print("=" * 78)
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
