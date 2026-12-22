#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""tyke 全量测试驱动器（跨平台 / 跨语言）。

为什么不用 ctest 一个命令搞定：跨语言用例需要"起对端进程 → 等它就绪 →
跑本端 → 收尾"这种编排，而且 C++ 侧与 Go 侧的可执行文件由不同工具链产出。
用 ctest 的 -P 脚本管后台进程既不可移植，也容易留僵尸进程。

用法：
    python run_all.py                # 全部
    python run_all.py --only arch    # 只跑架构回归（静态检查）
    python run_all.py --only fmt     # 只跑 clang-format 格式门禁
    python run_all.py --only tidy    # 只跑 clang-tidy 静态分析门禁
    python run_all.py --only cpp     # 只跑 C++ 单元测试
    python run_all.py --only san     # 只跑 ASan 构建下的 C++ 单元测试
    python run_all.py --only go      # 只跑 Go（vet + 单测 + -race）
    python run_all.py --only rust    # 只跑 Rust 单元测试
    python run_all.py --only rust-lint  # 只跑 Rust 静态门禁（clippy + rustfmt）
    python run_all.py --only rust-san   # 只跑 Rust ASan（及可用时的 Miri）
    python run_all.py --only cross   # 只跑跨语言
    python run_all.py --only stress  # 只跑压测
    python run_all.py --only chaos   # 只跑故障注入
    python run_all.py --only soak    # 只跑长跑稳定性（默认 90s）

退出码：0 = 全部通过；1 = 有失败。
"""
from __future__ import annotations

import argparse
import locale
import os
import platform
import shutil
import signal
import subprocess
import tempfile
import sys
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import win_afunix  # noqa: E402  （Windows AF_UNIX 裸连接，仅标准库）

ROOT = os.path.dirname(os.path.abspath(__file__))
TYKE_CPP = os.path.dirname(ROOT)
REPO = os.path.dirname(TYKE_CPP)
# Go 实现是独立仓库（module 根就是该目录），默认按"C++ 仓库的兄弟目录"定位；
# 布局不同时可用环境变量 TYKE_GO_DIR 覆盖。
TYKE_GO = os.environ.get("TYKE_GO_DIR", os.path.join(REPO, "tyke-go"))
# Rust 实现同样默认按"兄弟目录"定位，可用环境变量覆盖。
TYKE_RUST = os.environ.get("TYKE_RUST_DIR", os.path.join(REPO, "tyke-rust"))

IS_WIN = platform.system() == "Windows"


# ---------------------------------------------------------------------------
# 基础设施
# ---------------------------------------------------------------------------
class Runner:
    def __init__(self, cpp_build: str, go_bin: str):
        self.cpp_build = cpp_build
        self.go_bin = go_bin
        self.passed = 0
        self.failed: list[str] = []
        self.skipped: list[tuple[str, str]] = []

    def section(self, title: str) -> None:
        print()
        print("=" * 78)
        print(f"  {title}")
        print("=" * 78)

    def report(self, name: str, ok: bool, detail: str = "") -> None:
        if ok:
            self.passed += 1
            print(f"  [PASS] {name}")
        else:
            self.failed.append(name)
            print(f"  [FAIL] {name}")
            if detail:
                for line in detail.rstrip().splitlines()[-25:]:
                    self._echo(line)

    @staticmethod
    def _echo(line: str) -> None:
        """打印一行子进程输出，遇到控制台编码不支持的字符时替换而不是崩溃。

        用例输出里可能混入其它语言/编码的字节（被解码成替换字符），
        Windows 控制台默认 GBK 时直接 print 会抛 UnicodeEncodeError，
        把一次"用例失败"变成"驱动器崩溃"，掩盖真正的失败原因。
        """
        try:
            print(f"         {line}")
        except UnicodeEncodeError:
            encoding = sys.stdout.encoding or "utf-8"
            print(f"         {line.encode(encoding, 'replace').decode(encoding)}")

    def skip(self, name: str, reason: str) -> None:
        self.skipped.append((name, reason))
        print(f"  [SKIP] {name} — {reason}")


def unique_name(tag: str) -> str:
    """生成合法的 IPC 服务名：只含 [A-Za-z0-9_-]。"""
    return f"t{tag}_{os.getpid()}_{uuid.uuid4().hex[:8]}"


def cpp_exe(build: str, name: str, subdir: str = "") -> str:
    """定位 C++ 可执行文件（兼容单配置与多配置生成器）。"""
    base = os.path.join(build, subdir) if subdir else build
    candidates = [
        os.path.join(base, "Release", name + ".exe"),
        os.path.join(base, name + ".exe"),
        os.path.join(base, "Release", name),
        os.path.join(base, name),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    return ""


def wait_for_server(name: str, timeout: float = 15.0) -> bool:
    r"""等待 IPC 服务端真正可连接，替代固定 sleep。

    固定 sleep 在机器慢或首次启动要走时间轮/协程池初始化时并不可靠，
    表现为 `WaitNamedPipe failed ... error 2`（管道尚未创建）的随机失败。

    这里直接探对端：
      - Windows：AF_UNIX 套接字文件存在时真连一次；否则轮询命名管道
        `\\\\.\pipe\<name>`；
      - Linux：轮询能否连上抽象命名空间 `\0tyke_<name>`。
    探测连接会立刻关闭，服务端侧表现为一次"连上即断"，不影响后续用例。
    """
    deadline = time.time() + timeout
    if IS_WIN:
        pipe = "\\\\.\\pipe\\" + name
        sock_path = win_afunix.socket_path(name)
        # 注意：Windows 的命名管道不是文件系统对象，os.path.exists() 对它恒为
        # False，用 open() 探测；AF_UNIX 则是普通文件，存在即已 bind，再真连
        # 一次确认监听已经就绪。
        while time.time() < deadline:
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
                # FileNotFoundError / PermissionError / ERROR_PIPE_BUSY(231) /
                # ERROR_PIPE_NOT_CONNECTED(232) 都只是"还没就绪"，继续等。
                time.sleep(0.05)
        return False

    import socket

    while time.time() < deadline:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.settimeout(0.2)
            sock.connect("\0tyke_" + name)
            return True
        except OSError:
            time.sleep(0.05)
        finally:
            sock.close()
    return False


def _decode_output(raw: bytes) -> str:
    """把子进程输出解成文本。

    子进程的 stdout 被重定向成管道时，Python 子脚本会按**系统区域编码**
    （Windows 上是 GBK/cp936）输出中文；直接按 UTF-8 解码会得到一堆替换
    字符，随后打印时又会因控制台编码而抛 UnicodeEncodeError。这里先按
    UTF-8 严格解码，失败再回落到本地编码。
    """
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        return raw.decode(locale.getpreferredencoding(False), "replace")


def run(cmd, cwd=None, timeout=600, env=None):
    """跑一个命令，返回 (exit_code, 合并输出)。"""
    e = os.environ.copy()
    # 让 Python 子脚本无论 stdout 是否是管道都按 UTF-8 输出，
    # 与 _decode_output 的优先解码方式一致。
    e.setdefault("PYTHONIOENCODING", "utf-8")
    if env:
        e.update(env)
    try:
        p = subprocess.run(
            cmd,
            cwd=cwd,
            timeout=timeout,
            env=e,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        return p.returncode, _decode_output(p.stdout)
    except subprocess.TimeoutExpired as exc:
        out = _decode_output(exc.stdout) if exc.stdout else ""
        return 124, out + f"\n<timeout {timeout}s>"


_BG_LOG_DIR = tempfile.mkdtemp(prefix="tyke_bg_")
_BG_LOGS: list[str] = []


def spawn_bg(cmd, cwd=None, env=None):
    """启动后台进程，返回 Popen。输出重定向到临时文件，避免管道塞满阻塞。

    日志写到系统临时目录而不是仓库内，进程结束后由 Runner 统一清理。
    """
    e = os.environ.copy()
    if env:
        e.update(env)
    log_path = os.path.join(_BG_LOG_DIR, f"bg_{uuid.uuid4().hex[:8]}.log")
    _BG_LOGS.append(log_path)
    log = open(log_path, "wb")
    kwargs = dict(cwd=cwd, env=e, stdout=log, stderr=subprocess.STDOUT)
    if IS_WIN:
        kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        kwargs["start_new_session"] = True
    return subprocess.Popen(cmd, **kwargs)


def kill_bg(proc) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        if IS_WIN:
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
            )
        else:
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


# ---------------------------------------------------------------------------
# 套件 1：C++ 单元测试（ctest）
# ---------------------------------------------------------------------------
def run_ctest(build_dir: str, timeout: int = 1800):
    """跑 ctest，兼容 `--test-dir` 存在前的 CMake。

    `ctest --test-dir` 是 CMake **3.20** 才有的参数。银河麒麟 V10 自带的是
    3.16.3：该参数不存在时 ctest 会打印 "No tests were found!!!" 并以 **0**
    退出——调用方看到"全绿"，实际一个用例都没跑。这是最坏的一种假绿。

    因此这里：
      1. 先用 `--test-dir`（新版本）；
      2. 若输出里出现 "No tests were found"，退回"在构建目录内直接跑 ctest"；
      3. 两次都"没找到测试"时，把这次调用判为失败（返回非零）。
    """
    rc, out = run(["ctest", "--test-dir", build_dir, "-C", "Release", "--output-on-failure"],
                  timeout=timeout)
    if rc == 0 and "No tests were found" not in out:
        return rc, out
    rc2, out2 = run(["ctest", "-C", "Release", "--output-on-failure"],
                    cwd=build_dir, timeout=timeout)
    if "No tests were found" in out2:
        return 1, out2 + "\n(ctest found no tests in either invocation mode)"
    return rc2, out2


# ---------------------------------------------------------------------------
# 套件 0：架构回归（静态检查）
# ---------------------------------------------------------------------------
def suite_arch_guard(r: Runner) -> None:
    r.section("架构回归检查（分层方向 / 协议常量单一来源）")
    script = os.path.join(ROOT, "arch_guard.py")
    rc, out = run([sys.executable, script], timeout=120)
    r.report("arch_guard.py", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.strip():
            print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 0b：C++ 格式与静态分析门禁
# ---------------------------------------------------------------------------
def _run_gate(r: Runner, script: str, label: str, skip_reason: str, timeout: int) -> None:
    """跑 tests/ 下的辅助门禁脚本：返回 2 表示工具缺失，跳过而不是失败。"""
    rc, out = run([sys.executable, os.path.join(ROOT, script)], timeout=timeout)
    if rc == 2:
        r.skip(label, skip_reason)
        return
    r.report(label, rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.strip():
            print(f"         {line.strip()}")


def suite_format(r: Runner) -> None:
    r.section("C++ 格式门禁（clang-format --dry-run --Werror）")
    _run_gate(r, "format_check.py", "clang-format", "未找到 clang-format", 300)


def suite_tidy(r: Runner) -> None:
    r.section("C++ 静态分析门禁（clang-tidy，规则见 .clang-tidy）")
    _run_gate(r, "tidy_check.py", "clang-tidy", "未找到 clang-tidy", 1800)


def _asan_runtime_path(build_dir: str) -> dict:
    """返回让 ASan 运行时可被加载的环境变量。

    MSVC 版 ASan 运行时（clang_rt.asan_dynamic-x86_64.dll）不在构建目录里，
    也不在 PATH 上；ctest 起测试进程时找不到它就会直接 0xc0000135 退出。
    这里把 MSVC 的 Hostx64/x64 目录补进 PATH。
    """
    env = {}
    if not IS_WIN:
        return env
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    roots = []
    if os.path.isfile(vswhere):
        rc, out = run([vswhere, "-latest", "-property", "installationPath"], timeout=60)
        if rc == 0 and out.strip():
            roots.append(os.path.join(out.strip(), "VC", "Tools", "MSVC"))
    if not roots:
        roots.append(r"C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\MSVC")
    for root in roots:
        if not os.path.isdir(root):
            continue
        versions = sorted(os.listdir(root))
        for version in reversed(versions):
            dll_dir = os.path.join(root, version, "bin", "Hostx64", "x64")
            if os.path.isfile(os.path.join(dll_dir, "clang_rt.asan_dynamic-x86_64.dll")):
                env["PATH"] = dll_dir + os.pathsep + os.environ.get("PATH", "")
                return env
    return env


def suite_sanitize(r: Runner) -> None:
    r.section("C++ 内存安全（ASan 构建 + ctest）")
    build_dir = os.path.join(r.cpp_build, "asan")
    rc, out = run(
        ["cmake", "-S", TYKE_CPP, "-B", build_dir, "-DTYKE_BUILD_TESTS=ON",
         "-DTYKE_SANITIZE=address", "-DCMAKE_BUILD_TYPE=Release"], timeout=600)
    if rc != 0:
        r.report("ASan 构建配置", False, out)
        return
    rc, out = run(["cmake", "--build", build_dir, "--config", "Release", "--parallel"],
                  timeout=3600)
    if rc != 0:
        r.report("ASan 构建", False, out)
        return
    r.report("ASan 构建", True)

    env = _asan_runtime_path(build_dir)
    # 压测用例在 ASan 下必然跑不到吞吐下限（插桩开销）；它检验的是性能，
    # 内存安全由其余用例覆盖。
    rc, out = run(["ctest", "-C", "Release", "-E", "tyke_perf_test", "--output-on-failure"],
                  cwd=os.path.join(build_dir, "tests"), timeout=3600, env=env)
    if "No tests were found" in out:
        # CMake 3.16 没有 --test-dir，直接在该目录跑已经是最稳妥的形式；
        # 找不到测试说明构建产物不全，按失败处理而不是假绿。
        r.report("ASan ctest", False, out)
        return
    r.report("ASan ctest（不含 perf）", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if "tests passed" in line or "tests failed" in line:
            print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 1：C++ 单元测试
# ---------------------------------------------------------------------------
def suite_cpp_unit(r: Runner) -> None:
    r.section("C++ 单元测试（ctest）")
    # ctest 只在"注册测试的那一层"找得到用例。CMake 3.16（麒麟 V10）不会
    # 从构建根目录自动下沉到 tests/ 子目录，因此优先在 <build>/tests 里跑。
    tests_dir = os.path.join(r.cpp_build, "tests")
    target = tests_dir if os.path.isfile(os.path.join(tests_dir, "CTestTestfile.cmake")) else r.cpp_build
    rc, out = run_ctest(target)
    summary = [ln.strip() for ln in out.splitlines() if "tests passed" in ln or "tests failed" in ln]
    r.report("ctest 全量", rc == 0, out if rc != 0 else "")
    for line in summary:
        print(f"         {line}")


# ---------------------------------------------------------------------------
# 套件 2：Go 单元测试
# ---------------------------------------------------------------------------
def suite_go_vet(r: Runner) -> None:
    r.section("Go 静态检查（go vet）")
    rc, out = run([r.go_bin, "vet", "./..."], cwd=TYKE_GO, timeout=600)
    r.report("go vet ./...", rc == 0, out if rc != 0 else "")


def suite_go_unit(r: Runner) -> None:
    r.section("Go 单元测试")
    env = {}
    rc, out = run([r.go_bin, "test", "./...", "-count=1", "-timeout", "600s"],
                  cwd=TYKE_GO, timeout=1800, env=env)
    r.report("go test ./...", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("ok ") or line.startswith("FAIL"):
            print(f"         {line.strip()}")


def suite_go_race(r: Runner) -> None:
    r.section("Go 竞态检测（-race）")

    # Windows 上的 -race 需要 cgo，而 cgo 需要一个 C 工具链（gcc/clang）。
    # 本机只有 MSVC，go test -race 会直接报
    #   cgo: C compiler "gcc" not found
    # 与其让它"失败"，不如明确跳过并在 Linux 上真跑 —— 见 run_all 的 Linux 输出。
    if IS_WIN and not (shutil.which("gcc") or shutil.which("clang")):
        r.skip("go test -race", "Windows 缺 C 工具链（-race 需要 cgo）；Linux 上会真跑")
        return

    env = {}
    rc, out = run([r.go_bin, "test", "./component/", "./core/", "./ipc/", "-count=1", "-race",
                   "-timeout", "1800s"], cwd=TYKE_GO, timeout=2700, env=env)
    r.report("go test -race", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("ok ") or line.startswith("FAIL") or "DATA RACE" in line:
            print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 3：示例冒烟（完整功能 + ipc 层回显）
# ---------------------------------------------------------------------------
def suite_examples(r: Runner) -> None:
    r.section("示例冒烟（server/client + echo_server/echo_client）")
    server = cpp_exe(r.cpp_build, "tyke_server", "examples")
    client = cpp_exe(r.cpp_build, "tyke_client", "examples")
    echo_server = cpp_exe(r.cpp_build, "tyke_echo_server", "examples")
    echo_client = cpp_exe(r.cpp_build, "tyke_echo_client", "examples")
    if not (server and client and echo_server and echo_client):
        r.skip("示例冒烟", "未构建（需要 -DTYKE_BUILD_EXAMPLES=ON）")
        return

    # 完整功能：服务端 + 客户端（四种发送模式 + 发布订阅）
    name = unique_name("ex")
    listener = unique_name("excli")
    proc = spawn_bg([server, "-addr", name])
    try:
        if not wait_for_server(name):
            print(f"         (warning) server {name} not reachable within 15s")
        rc, out = run([client, "-addr", name, "-listener", listener, "all"], timeout=180)
        r.report("完整功能 server/client", rc == 0, out if rc != 0 else "")
        for line in out.splitlines():
            if line.startswith("[sync]") or line.startswith("[future]") or line.startswith("[pubsub]"):
                print(f"         {line.strip()}")
    finally:
        kill_bg(proc)

    # ipc 层回显：长连接 / 短连接 / 大消息
    name = unique_name("echo")
    proc = spawn_bg([echo_server, "-addr", name])
    try:
        if not wait_for_server(name):
            print(f"         (warning) server {name} not reachable within 15s")
        for mode, label in (("long", "长连接"), ("short", "短连接"), ("large", "大消息")):
            rc, out = run([echo_client, "-addr", name, "-mode", mode], timeout=180)
            r.report(f"echo {label}", rc == 0, out if rc != 0 else "")
            for line in out.splitlines():
                if line.startswith("[long]") or line.startswith("[short]") or line.startswith("[large]"):
                    print(f"         {line.strip()}")
    finally:
        kill_bg(proc)

# ---------------------------------------------------------------------------
# 套件 3b：Rust 自身的门禁与单元测试
# ---------------------------------------------------------------------------
def _rust_env(target_sub: str, extra: dict | None = None) -> dict:
    """Rust 门禁命令的环境：未显式指定 CARGO_TARGET_DIR 时把构建目录放到
    系统临时目录，避开 Windows 本机仓库树内构建产物的目录项问题
    （见 tyke-rust/docs/ARCHITECTURE.md §5）。"""
    env = {}
    if not os.environ.get("CARGO_TARGET_DIR"):
        env["CARGO_TARGET_DIR"] = os.path.join(tempfile.gettempdir(), target_sub)
    if extra:
        env.update(extra)
    return env


def rust_target_dir() -> str:
    """cargo 实际使用的构建目录（跟随 CARGO_TARGET_DIR，否则 tyke-rust/target）。"""
    return os.environ.get("CARGO_TARGET_DIR") or os.path.join(TYKE_RUST, "target")


def suite_rust_lint(r: Runner) -> None:
    r.section("Rust 静态门禁（clippy + rustfmt）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("cargo clippy", "未安装 cargo")
        return
    if not os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")):
        r.skip("cargo clippy", f"找不到 Rust 工程：{TYKE_RUST}")
        return
    # workspace lints 里 `undocumented_unsafe_blocks = "deny"` 强制每处 unsafe
    # （块或 unsafe impl）紧邻上一行写 `// SAFETY:`；`-D warnings` 再把其余
    # 告警一并当失败，保持零告警基线。
    rc, out = run(
        [cargo, "clippy", "--offline", "--workspace", "--all-targets", "--", "-D", "warnings"],
        cwd=TYKE_RUST, timeout=1800, env=_rust_env("tyke-rust-lint-target"))
    r.report("cargo clippy（--workspace --all-targets -D warnings）", rc == 0, out if rc != 0 else "")

    if not shutil.which("cargo-fmt"):
        r.skip("cargo fmt --check", "未安装 cargo-fmt")
        return
    rc, out = run([cargo, "fmt", "--all", "--", "--check"], cwd=TYKE_RUST, timeout=300)
    r.report("cargo fmt --all -- --check", rc == 0, out if rc != 0 else "")


def suite_rust_san(r: Runner) -> None:
    r.section("Rust 内存安全（ASan 下 cargo test；Miri 可用时跑纯 Rust crate）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("Rust ASan", "未安装 cargo")
        return
    if not os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")):
        r.skip("Rust ASan", f"找不到 Rust 工程：{TYKE_RUST}")
        return
    # rustc 的 ASan 仍是 unstable 开关，稳定工具链上经 RUSTC_BOOTSTRAP=1 启用；
    # 泄漏检测默认开启。
    extra = {"RUSTC_BOOTSTRAP": "1", "RUSTFLAGS": "-Zsanitizer=address"}
    if IS_WIN:
        asan_path = _asan_runtime_path("").get("PATH")
        if asan_path:
            extra["PATH"] = asan_path
    rc, out = run([cargo, "test", "--offline", "--workspace"],
                  cwd=TYKE_RUST, timeout=1800, env=_rust_env("tyke-rust-asan-target", extra))
    r.report("cargo test --workspace（-Zsanitizer=address）", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("test result:"):
            print(f"         {line.strip()}")

    # 传输层是 Win32/libc FFI，Miri 无法执行；能跑 Miri 的只有纯 Rust 的
    # common / protocol。先探测组件是否真的可用（rustup 的 cargo-miri shim
    # 在未安装组件时也存在，直接 which 会误判），不可用则明确跳过并给出原因。
    miri_ok = False
    if shutil.which("cargo-miri"):
        rc, _ = run([cargo, "miri", "--version"], cwd=TYKE_RUST, timeout=120)
        miri_ok = rc == 0
    if not miri_ok:
        r.skip("cargo miri test（tyke-common / tyke-protocol）",
               "未安装 cargo-miri（离线环境无法 rustup component add miri）")
        return
    rc, out = run([cargo, "miri", "test", "--offline", "-p", "tyke-common", "-p", "tyke-protocol"],
                  cwd=TYKE_RUST, timeout=1800, env=_rust_env("tyke-rust-miri-target"))
    r.report("cargo miri test（tyke-common / tyke-protocol）", rc == 0, out if rc != 0 else "")


def suite_rust_unit(r: Runner) -> None:
    r.section("Rust 实现单元测试（cargo test）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("cargo test", "未安装 cargo")
        return
    if not os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")):
        r.skip("cargo test", f"找不到 Rust 工程：{TYKE_RUST}")
        return
    rc, out = run([cargo, "test", "--offline"], cwd=TYKE_RUST, timeout=1800)
    r.report("cargo test（tyke-common / protocol / transport）", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("test result:") or line.startswith("running "):
            print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 4：跨语言（C++ <-> Go <-> Rust 双向互操作）
# ---------------------------------------------------------------------------
_GO_BIN_CACHE: dict[str, str] = {}


def go_tool(r: Runner, pkg: str) -> str:
    """把 Go 的示例包编译成可执行文件并缓存路径。

    为什么不直接 `go run`：`go run` 每次都要先编译，而跨语言用例依赖
    "服务端先就绪、客户端再连"的时序；用固定 sleep 猜编译时间既慢又不可靠。
    先 `go build` 一次，后续直接拉起二进制，启动是毫秒级。
    """
    if pkg in _GO_BIN_CACHE:
        return _GO_BIN_CACHE[pkg]

    name = os.path.basename(pkg)
    out_dir = os.path.join(ROOT, "_gobin")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, name + (".exe" if IS_WIN else ""))
    rc, log = run([r.go_bin, "build", "-o", out, pkg], cwd=TYKE_GO, timeout=900)
    if rc != 0:
        raise RuntimeError(f"go build {pkg} failed:\n{log}")
    _GO_BIN_CACHE[pkg] = out
    return out


def _cross_run(r: Runner, label: str, *, go_server: str = "", cpp_server: list | None = None,
               rust_server: str = "", cpp_client: list | None = None, go_client: list | None = None,
               rust_client: list | None = None, timeout: int = 300) -> None:
    """起一侧服务端，跑另一侧客户端，断言退出码。

    go_server 为 Go 示例包路径（如 "./examples/echo_server"）；
    cpp_server 为 C++ 服务端可执行文件参数列表（含 -addr 之前的参数）。
    客户端二选一：cpp_client（含 -addr 之前的参数）或 go_client（含参数）。
    """
    env = {}
    name = unique_name("x")
    if go_server:
        srv = spawn_bg([go_tool(r, go_server), "-addr", name], cwd=TYKE_GO, env=env)
    elif rust_server:
        srv = spawn_bg([rust_server, "-addr", name], env=env)
    else:
        srv = spawn_bg((cpp_server or []) + ["-addr", name])
    try:
        if not wait_for_server(name):
            print(f"         (warning) server {name} not reachable within 15s")
        if cpp_client is not None:
            cmd, cwd = cpp_client + ["-addr", name], None
        elif rust_client is not None:
            cmd, cwd = rust_client + ["-addr", name], None
        else:
            cmd, cwd = [go_tool(r, go_client[0])] + go_client[1:] + ["-addr", name], TYKE_GO
        rc, out = run(cmd, cwd=cwd, timeout=timeout, env=env)
        r.report(label, rc == 0, out if rc != 0 else "")
        for line in out.splitlines():
            if line.startswith(("[long]", "[large]", "[short]", "[pingpong]", "[stress]", "[batch_client]")):
                print(f"         {line.strip()}")
    finally:
        kill_bg(srv)


def suite_crosslang(r: Runner) -> None:
    r.section("跨语言互操作（C++ <-> Go <-> Rust）")
    cpp_echo_server = cpp_exe(r.cpp_build, "tyke_echo_server", "examples")
    cpp_echo_client = cpp_exe(r.cpp_build, "tyke_echo_client", "examples")
    cpp_batch_server = cpp_exe(r.cpp_build, "tyke_batch_server", "examples")
    cpp_batch_client = cpp_exe(r.cpp_build, "tyke_batch_client", "examples")
    cpp_pingpong = cpp_exe(r.cpp_build, "tyke_pingpong_client", "examples")
    cpp_stress = cpp_exe(r.cpp_build, "tyke_stress_client", "examples")
    if not (cpp_echo_server and cpp_echo_client and cpp_batch_server
            and cpp_batch_client and cpp_pingpong and cpp_stress):
        r.skip("跨语言", "C++ 示例未构建")
        return

    # Go 服务端 <- C++ 客户端
    _cross_run(r, "C++ 客户端 -> Go 服务端（大消息）",
               go_server="./examples/echo_server", cpp_client=[cpp_echo_client, "-mode", "large"])
    _cross_run(r, "C++ 客户端 -> Go 服务端（批量帧）",
               go_server="./examples/batch_server", cpp_client=[cpp_batch_client, "-count", "8"])
    _cross_run(r, "C++ 客户端 -> Go 服务端（1000 条保序）",
               go_server="./examples/echo_server", cpp_client=[cpp_pingpong, "-count", "1000"])
    _cross_run(r, "C++ 客户端 -> Go 服务端（并发压测）",
               go_server="./examples/echo_server",
               cpp_client=[cpp_stress, "-clients", "32", "-messages", "200"], timeout=900)

    # C++ 服务端 <- Go 客户端
    _cross_run(r, "Go 客户端 -> C++ 服务端（大消息）",
               cpp_server=[cpp_echo_server], go_client=["./examples/echo_client", "-mode", "large"])
    # ---- Rust 参与的三方互操作（Linux 与 Windows 后端均已就绪） ----
    try:
        rust_echo_server = rust_example("echo_server")
        rust_echo_client = rust_example("echo_client")
    except RuntimeError as exc:
        r.report("构建 Rust echo 示例", False, str(exc))
        rust_echo_server = rust_echo_client = ""

    if rust_echo_server and rust_echo_client:
        # Rust 服务端 <- C++ / Go 客户端
        _cross_run(r, "C++ 客户端 -> Rust 服务端（长连接）",
                   rust_server=rust_echo_server, cpp_client=[cpp_echo_client, "-mode", "long"])
        _cross_run(r, "C++ 客户端 -> Rust 服务端（大消息）",
                   rust_server=rust_echo_server, cpp_client=[cpp_echo_client, "-mode", "large"])
        _cross_run(r, "Go 客户端 -> Rust 服务端（长连接）",
                   rust_server=rust_echo_server, go_client=["./examples/echo_client", "-mode", "long"])
        _cross_run(r, "Go 客户端 -> Rust 服务端（大消息）",
                   rust_server=rust_echo_server, go_client=["./examples/echo_client", "-mode", "large"])
        # Rust 客户端 -> C++ / Go 服务端
        _cross_run(r, "Rust 客户端 -> C++ 服务端（长连接）",
                   cpp_server=[cpp_echo_server], rust_client=[rust_echo_client, "-mode", "long"])
        _cross_run(r, "Rust 客户端 -> C++ 服务端（大消息）",
                   cpp_server=[cpp_echo_server], rust_client=[rust_echo_client, "-mode", "large"])
        _cross_run(r, "Rust 客户端 -> Go 服务端（长连接）",
                   go_server="./examples/echo_server", rust_client=[rust_echo_client, "-mode", "long"])
        _cross_run(r, "Rust 客户端 -> Go 服务端（大消息）",
                   go_server="./examples/echo_server", rust_client=[rust_echo_client, "-mode", "large"])

    _cross_run(r, "Go 客户端 -> C++ 服务端（批量帧）",
               cpp_server=[cpp_batch_server], go_client=["./examples/batch_client", "-count", "8"])
    _cross_run(r, "Go 客户端 -> C++ 服务端（1000 条保序）",
               cpp_server=[cpp_echo_server], go_client=["./examples/pingpong_client", "-count", "1000"])
    _cross_run(r, "Go 客户端 -> C++ 服务端（并发压测）",
               cpp_server=[cpp_echo_server],
               go_client=["./examples/stress_client", "-clients", "32", "-messages", "200"], timeout=900)


# ---------------------------------------------------------------------------
# 套件 4b：协议字节级对拍（C++ / Go / Rust）
# ---------------------------------------------------------------------------
def rust_wire_runner() -> str:
    """构建并定位 Rust 侧 wire_runner（cargo --offline，依赖来自 vendor/）。"""
    cargo = shutil.which("cargo") or "cargo"
    rc, log = run([cargo, "build", "--offline", "--example", "wire_runner"], cwd=TYKE_RUST, timeout=1800)
    if rc != 0:
        raise RuntimeError(f"cargo build --example wire_runner 失败:\n{log}")
    path = os.path.join(rust_target_dir(), "debug", "examples",
                        "wire_runner" + (".exe" if IS_WIN else ""))
    if not os.path.isfile(path):
        raise RuntimeError(f"找不到 Rust runner：{path}")
    return path


def suite_wire(r: Runner) -> None:
    r.section("协议字节级对拍（C++ / Go / Rust 三方）")
    cpp_runner = cpp_exe(r.cpp_build, "tyke_wire_runner", "tests")
    if not cpp_runner:
        r.skip("wire 对拍", "C++ 侧未构建 tyke_wire_runner（需要 TYKE_BUILD_TESTS=ON）")
        return
    try:
        go_runner = go_tool(r, "./cmd/wire_runner")
        rust_runner = rust_wire_runner()
    except RuntimeError as exc:
        r.report("wire runner 构建", False, str(exc))
        return

    driver = os.path.join(ROOT, "wire_driver.py")
    rc, out = run([sys.executable, driver, "--cpp", cpp_runner, "--go", go_runner,
                   "--rust", rust_runner], timeout=1800)
    r.report("wire 对拍（C++/Go/Rust）", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        stripped = line.strip()
        if stripped.startswith("[FAIL]") or stripped.startswith("[KNOWN]") or stripped.startswith("对拍"):
            print(f"         {stripped}")


# ---------------------------------------------------------------------------
# 套件 4c：Rust core 客户端 → C++/Go 核心服务端（跨语言验证**业务层**语义）
# ---------------------------------------------------------------------------
_RUST_EXAMPLES: dict[str, str] = {}


# 示例名 → 所属包（cargo 要求指定包名，否则虚拟 workspace 找不到 example）
_RUST_EXAMPLE_PKG = {
    "core_client": "tyke-core",
    "echo_server": "tyke-transport",
    "echo_client": "tyke-transport",
}


def rust_example(name: str) -> str:
    """编译并定位 Rust 侧的示例可执行文件（cargo build --example）。"""
    if name in _RUST_EXAMPLES:
        return _RUST_EXAMPLES[name]
    cargo = shutil.which("cargo") or "cargo"
    pkg = _RUST_EXAMPLE_PKG.get(name, "tyke-transport")
    rc, log = run([cargo, "build", "--offline", "--example", name, "-p", pkg],
                  cwd=TYKE_RUST, timeout=1800)
    if rc != 0:
        raise RuntimeError(f"cargo build --example {name} 失败:\n{log}")
    path = os.path.join(rust_target_dir(), "debug", "examples", name + (".exe" if IS_WIN else ""))
    if not os.path.isfile(path):
        raise RuntimeError(f"找不到 Rust 示例：{path}")
    _RUST_EXAMPLES[name] = path
    return path


# 每种 core 模式对应示例服务端的一个路由。
#   - sync/async/callback/future 都用 demo 的异步路由（服务端按请求类型回 5/6/7/8）；
#   - pubsub 用示例客户端约定的 topic，走 9/10/11 类（发布不回包）。
_RUST_CROSS_MODES = (
    ("sync", "/api/demo/echo"),
    ("async", "/api/demo/async"),
    ("callback", "/api/demo/async"),
    ("future", "/api/demo/async"),
)


def _rust_cross_run(r: Runner, client: str, label: str, name: str) -> None:
    """对同一个已就绪的服务端跑全部 core 模式（每项独立 report）。"""
    for mode, route in _RUST_CROSS_MODES:
        rc, out = run([client, "-addr", name, "-mode", mode,
                       "-listener", unique_name("rlst"),
                       "-route", route, "-content", f"rust->{mode}",
                       "-timeout-ms", "5000"], timeout=120)
        r.report(f"{label} / {mode}", rc == 0, out if rc != 0 else "")
        for line in out.splitlines():
            if line.startswith("[core_client]"):
                print(f"         {line.strip()}")

    rc, out = run([client, "-addr", name, "-mode", "pubsub",
                   "-listener", unique_name("rlst"),
                   "-topic", "/demo/orders", "-content", '{"order":1}',
                   "-timeout-ms", "5000"], timeout=120)
    r.report(f"{label} / pubsub", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("[core_client]"):
            print(f"         {line.strip()}")


def suite_rust_cross(r: Runner) -> None:
    r.section("Rust core 客户端 → C++/Go 核心服务端（core 层跨语言）")
    try:
        client = rust_example("core_client")
    except RuntimeError as exc:
        r.report("构建 Rust core_client", False, str(exc))
        return

    cpp_server = cpp_exe(r.cpp_build, "tyke_server", "examples")
    if cpp_server:
        label = "Rust core 客户端 -> C++ 核心服务端"
        name = unique_name("rustx")
        proc = spawn_bg([cpp_server, "-addr", name])
        try:
            if not wait_for_server(name):
                r.report(label, False, f"服务端 {name} 15s 内未就绪")
            else:
                _rust_cross_run(r, client, label, name)
        finally:
            kill_bg(proc)
    else:
        r.skip("Rust -> C++ 核心服务端", "C++ 示例未构建")

    # Go 侧：用 go_test 的示例包
    try:
        go_server = go_tool(r, "./examples/server")
    except RuntimeError as exc:
        r.report("构建 Go 核心服务端", False, str(exc))
        return
    label = "Rust core 客户端 -> Go 核心服务端"
    name = unique_name("rustxg")
    proc = spawn_bg([go_server, "-addr", name], cwd=TYKE_GO)
    try:
        if not wait_for_server(name):
            r.report(label, False, "15s 内未就绪")
        else:
            _rust_cross_run(r, client, label, name)
    finally:
        kill_bg(proc)


# ---------------------------------------------------------------------------
# 套件 5：压力与长跑
# ---------------------------------------------------------------------------
def suite_stress(r: Runner) -> None:
    r.section("压力与长跑")
    env = {}

    # C++ 侧的 perf_test 本身就含长连接/短连接/并发/大消息/背压，已在 ctest 里跑过。
    # 这里补 Go 侧与跨语言的压测。
    # Go 侧的吞吐/延迟用 Benchmark 采集（Go 仓库的 ipc/perf_bench_test.go）。
    # 注意 benchtime 用 -benchtime=200x 而不是默认的时间制：本机 IPC 太快，
    # 时间制下样本数过多，单跑要几分钟。
    rc, out = run([r.go_bin, "test", "./ipc/", "-bench", ".", "-benchtime", "200x",
                   "-count=1", "-timeout", "900s"], cwd=TYKE_GO, timeout=1200, env=env)
    r.report("Go ipc 基准（Benchmark）", rc == 0, out if rc != 0 else "")
    # 日志与 benchmark 结果混在同一个 stream 里（Go 默认把 log 写 stderr），
    # 只挑出带 ns/op 的行，否则输出会被"INFO IPC server starting"淹掉。
    for line in out.splitlines():
        if "ns/op" in line or line.startswith("ok "):
            print(f"         {line.strip()}")

    # 跨语言压测：C++ 服务端 + Go 客户端高并发
    cpp_echo_server = cpp_exe(r.cpp_build, "tyke_echo_server", "examples")
    if cpp_echo_server:
        name = unique_name("xst")
        srv = spawn_bg([cpp_echo_server, "-addr", name])
        try:
            if not wait_for_server(name):
                print(f"         (warning) server {name} not reachable within 15s")
            rc, out = run([go_tool(r, "./examples/stress_client"), "-addr", name, "-clients", "32", "-messages", "200"], cwd=TYKE_GO, timeout=900, env=env)
            r.report("跨语言压测（32 客户端 x 200 条）", rc == 0, out)
            for line in out.splitlines():
                if "STRESS:" in line:
                    print(f"         {line.strip()}")
        finally:
            kill_bg(srv)


# ---------------------------------------------------------------------------
# 套件 6：故障注入与长跑（由 chaos_soak.py 实现）
# ---------------------------------------------------------------------------
def _chaos_script(r: Runner, args: list[str], label: str) -> None:
    script = os.path.join(ROOT, "chaos_soak.py")
    if not os.path.isfile(script):
        r.skip(label, "chaos_soak.py 不存在")
        return
    rc, out = run([sys.executable, script, "--cpp-build", r.cpp_build] + args, timeout=3600)
    r.report(label, rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.strip().startswith(("[PASS]", "[FAIL]", "[SKIP]")) or line.strip().startswith("结果"):
            print(f"         {line.strip()}")


def suite_chaos(r: Runner) -> None:
    r.section("故障注入（chaos）：进程被强杀 / 半截帧 / 慢消费者")
    _chaos_script(r, ["--only", "chaos"], "故障注入")


def suite_soak(r: Runner) -> None:
    r.section("长跑稳定性（soak）：持续负载下的内存与句柄")
    # 默认 90 秒：足够跑出上百轮并覆盖"后半段 vs 前半段"的资源对比，
    # 又不至于把本地全量验证拖到十几分钟。
    _chaos_script(r, ["--only", "soak", "--seconds", "90"], "长跑稳定性")


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------
SUITES = {
    "arch": [suite_arch_guard],
    "fmt": [suite_format],
    "tidy": [suite_tidy],
    "cpp": [suite_cpp_unit],
    "san": [suite_sanitize],
    "go": [suite_go_vet, suite_go_unit, suite_go_race],
    "examples": [suite_examples],
    "rust-lint": [suite_rust_lint],
    "rust": [suite_rust_unit],
    "rust-san": [suite_rust_san],
    "cross": [suite_crosslang],
    "wire": [suite_wire],
    "rust-cross": [suite_rust_cross],
    "stress": [suite_stress],
    "chaos": [suite_chaos],
    "soak": [suite_soak],
}


def main() -> int:
    # 输出被重定向到文件时，Windows 的 Python 默认按区域编码（GBK）写，
    # 中文日志在他处按 UTF-8 打开就是乱码。统一成 UTF-8。
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except Exception:  # noqa: BLE001
            pass

    parser = argparse.ArgumentParser(description="tyke 全量测试驱动器")
    parser.add_argument("--only", choices=sorted(SUITES), action="append",
                        help="只跑指定套件（可重复）")
    parser.add_argument("--cpp-build", default=os.path.join(TYKE_CPP, "build_test"),
                        help="C++ 构建目录")
    parser.add_argument("--go", default=shutil.which("go") or "go", help="go 可执行文件")
    args = parser.parse_args()

    selected = args.only if args.only else list(SUITES)
    if not args.only:
        # 默认顺序：先跑静态检查（最快、失败时能立刻定位结构问题），再跑各实现。
        selected = ["arch"] + [k for k in SUITES if k != "arch"]
    r = Runner(args.cpp_build, args.go)

    print(f"仓库: {REPO}")
    print(f"C++ 构建目录: {r.cpp_build}")
    print(f"Go: {r.go_bin}")
    print(f"平台: {platform.system()} {platform.release()}")
    print(f"套件: {', '.join(selected)}")

    started = time.time()
    for key in selected:
        for suite in SUITES[key]:
            try:
                suite(r)
            except Exception as exc:  # noqa: BLE001
                r.report(f"{suite.__name__} 异常", False, repr(exc))

    elapsed = time.time() - started
    print()
    print("=" * 78)
    print(f"  结果：通过 {r.passed}，失败 {len(r.failed)}，跳过 {len(r.skipped)}"
          f"，耗时 {elapsed:.1f}s")
    if r.failed:
        for name in r.failed:
            print(f"    失败: {name}")
    if r.skipped:
        for name, reason in r.skipped:
            print(f"    跳过: {name} — {reason}")
    print("=" * 78)

    # 后台进程日志是排查用的临时产物，正常退出后清理。
    shutil.rmtree(_BG_LOG_DIR, ignore_errors=True)
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
