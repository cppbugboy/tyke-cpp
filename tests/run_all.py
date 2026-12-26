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
    python run_all.py --joint --cpp-dir <dir> --go-dir <dir> --rust-dir <dir> \
        --strict --report-dir <out>   # 内网联合验收（三侧源码目录或产物路径）

新增套件：
    --only cpp-ubsan   # C++ UBSan 构建 + ctest（Linux 必测；MSVC 不支持时记未运行）
    --only cpp-tsan    # C++ 独立 TSan 构建 + ctest（Linux 必测；MSVC 不支持时记未运行）
    --only fuzz-smoke  # 定长 fuzz 冒烟（C++ fuzz smoke + Go Fuzz 种子 + Rust fuzz_smoke）
    --only perf-baseline  # 性能基线（C++ perf_test + Go Benchmark）
    --only soak-long   # 长时 soak（默认 600s，可用 --long-soak-seconds 覆盖）
    --only win-afunix  # Windows AF_UNIX 后端逐侧实例证明（仅 Windows）
    --only win-pipe    # Windows 强制命名管道后端逐侧实例证明（仅 Windows）

严格模式（--strict，用于发布验收）：
  - 区分失败（failed）、必测未运行（required_not_run）、可选跳过（optional_skipped）；
  - 必须运行当前平台的全部必测组，wire 对拍必须同时提供三侧 runner；
  - --exemptions <JSON> 只能豁免 required_not_run（需要 owner / ticket / expires，
    过期或缺少字段无效；wire 分歧不可豁免）；
  - 任一失败、必测未运行、wire 分歧或豁免无效时返回非零；
  - --report-dir 输出 report.json / report.md、各套件日志、wire 报告与后端证明。

退出码：0 = 全部通过（严格模式下还要无 required_not_run / 无豁免错误）；1 = 失败或门禁未满足。
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import locale
import os
import platform
import re
import shutil
import signal
import subprocess
import tempfile
import sys
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import win_afunix  # noqa: E402  （Windows AF_UNIX 裸连接，仅标准库）

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
ROOT = SCRIPT_DIR
TYKE_CPP = os.path.dirname(ROOT)
REPO = os.path.dirname(TYKE_CPP)
# Go 实现是独立仓库（module 根就是该目录），默认按"C++ 仓库的兄弟目录"定位；
# 布局不同时可用环境变量 TYKE_GO_DIR 覆盖，或用 --go-dir / --go-artifacts。
TYKE_GO = os.environ.get("TYKE_GO_DIR", os.path.join(REPO, "tyke-go"))
# Rust 实现同样默认按"兄弟目录"定位，可用环境变量或 --rust-dir 覆盖。
TYKE_RUST = os.environ.get("TYKE_RUST_DIR", os.path.join(REPO, "tyke-rust"))
PROTOCOL_MD = os.environ.get("TYKE_PROTOCOL_MD", os.path.join(REPO, "PROTOCOL.md"))

# 联合验收 / 报告相关全局（由 main 根据命令行设置）。
CPP_ARTIFACTS = ""
GO_ARTIFACTS = ""
RUST_ARTIFACTS = ""
REPORT_DIR = ""
STRICT = False
JOINT = False
CANDIDATE = ""
LONG_SOAK_SECONDS = 600
EXEMPTIONS_PATH = ""
EXEMPTIONS: list[dict] = []
EXEMPTIONS_BY_GROUP: dict[str, dict] = {}
EXEMPTION_ERRORS: list[str] = []
EXEMPTION_WARNINGS: list[str] = []
WIRE_REPORT: dict = {}
WIRE_REPORT_PATH = ""
WIRE_SEMANTIC_REPORT: dict = {}
WIRE_SEMANTIC_REPORT_PATH = ""
BACKEND_PROOFS: dict = {}
PERF_BASELINE: dict = {}
PERF_BASELINE_FILE = ""
MATRIX_RESULTS: list[dict] = []
TEST_COUNTS: dict[str, dict] = {}
REMOVED_REQUIRED: list[str] = []
RUNTIME_INFO: dict = {}
SHARED_RUST_TARGET_SUB = "tyke-rust-runall-shared-target"

# 各侧源码是否可做源码级门禁（联合验收时只给产物路径则不可做，显式记 blocked）。
CPP_SOURCE_AVAILABLE = True
GO_SOURCE_AVAILABLE = True
RUST_SOURCE_AVAILABLE = True

IS_WIN = platform.system() == "Windows"


def _utc_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _have_cpp_source() -> bool:
    return bool(CPP_SOURCE_AVAILABLE and TYKE_CPP and
                os.path.isfile(os.path.join(TYKE_CPP, "CMakeLists.txt")))


def _have_go_source() -> bool:
    return bool(GO_SOURCE_AVAILABLE and TYKE_GO and
                os.path.isfile(os.path.join(TYKE_GO, "go.mod")))


def _have_rust_source() -> bool:
    return bool(RUST_SOURCE_AVAILABLE and TYKE_RUST and
                os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")))


def _run_text(cmd, cwd=None, timeout: int = 60) -> str:
    """运行版本探测类命令，返回单行输出（失败返回空串）。"""
    try:
        rc, out = run(cmd, cwd=cwd, timeout=timeout)
    except Exception:  # noqa: BLE001
        return ""
    if rc != 0:
        return ""
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    return lines[0] if lines else ""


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
        self.blocked_list: list[tuple[str, str]] = []
        self.items: list[dict] = []
        self.current_group = ""
        self.selected_groups: list[str] = []
        self.group_seen: dict[str, int] = {}

    def enter_group(self, key: str) -> None:
        self.current_group = key
        self.group_seen.setdefault(key, 0)

    def ensure_group_item(self) -> None:
        """本组至少有一个报告项（避免"套件运行了但什么都没记录"被当成通过）。"""
        self.group_seen.setdefault(self.current_group, 0)

    def section(self, title: str) -> None:
        print()
        print("=" * 78)
        print(f"  {title}")
        print("=" * 78)

    def _record(self, name: str, status: str, detail: str, reason: str = "") -> None:
        self.group_seen[self.current_group] = self.group_seen.get(self.current_group, 0) + 1
        # detail 可能很长（完整子进程输出）：JSON 里保留尾部，完整日志写入 report-dir。
        self.items.append({
            "group": self.current_group,
            "name": name,
            "status": status,
            "detail": detail[-4000:] if detail else "",
            "full_detail": detail or "",
            "reason": reason,
            "at": _utc_now(),
        })

    def report(self, name: str, ok: bool, detail: str = "") -> None:
        if ok:
            self.passed += 1
            self._record(name, "pass", detail)
            print(f"  [PASS] {name}")
        else:
            self.failed.append(name)
            self._record(name, "fail", detail)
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

    def not_applicable(self, name: str, reason: str) -> None:
        """当前平台/路由不适用该组（不算失败，也不算未运行）。"""
        self._record(name, "not_applicable", "", reason)
        print(f"  [N/A] {name} — {reason}")

    def skip(self, name: str, reason: str, optional: bool = False, blocked: bool = False) -> None:
        """记录未运行项。

        optional=True：可选跳过（工具缺失等），严格模式记 optional_skipped；
        blocked=True：平台/工具链不支持，严格模式记 blocked（非失败，但报告可见）；
        默认：必测项未运行，严格模式记 required_not_run（可用豁免覆盖）。
        """
        if blocked:
            self.blocked_list.append((name, reason))
            self._record(name, "blocked", "", reason)
            print(f"  [BLOCKED] {name} — {reason}")
            return
        self.skipped.append((name, reason))
        self._record(name, "optional_skipped" if optional else "not_run", "", reason)
        print(f"  [SKIP] {name} — {reason}")


def unique_name(tag: str) -> str:
    """生成合法的 IPC 服务名：只含 [A-Za-z0-9_-]。"""
    return f"t{tag}_{os.getpid()}_{uuid.uuid4().hex[:8]}"


def strict_or_joint() -> bool:
    return STRICT or JOINT


def _find_artifact(root: str, names: list[str]) -> str:
    """在路径（可执行文件或构建产物目录）里查找某个可执行文件。

    联合验收允许只给"产物路径"：目录时在有限深度内按名字找（含 .exe 与
    Release/debug 等配置子目录）；文件时基名必须匹配。找不到返回空串，
    由调用方按"未找到/未运行"显式记录，而不是猜测路径。
    """
    if not root:
        return ""
    root = os.path.abspath(root)
    wanted = set()
    for n in names:
        wanted.add(n)
        wanted.add(n + ".exe")
    if os.path.isfile(root):
        base = os.path.basename(root)
        if base in wanted or any(base == n for n in names):
            return root
        return ""
    if not os.path.isdir(root):
        return ""
    for dirpath, dirnames, filenames in os.walk(root):
        rel = os.path.relpath(dirpath, root)
        depth = 0 if rel == "." else rel.count(os.sep) + 1
        if depth >= 4:
            dirnames[:] = []
            continue
        # 跳过与产物无关的大目录，避免扫到源码/依赖树深处。
        dirnames[:] = [d for d in dirnames
                       if d not in ("vendor", "target", "third_party", ".git",
                                    "__pycache__", "CMakeFiles")]
        for f in filenames:
            if f in wanted:
                return os.path.join(dirpath, f)
    return ""


def cpp_exe(build: str, name: str, subdir: str = "", allow_artifacts: bool = True) -> str:
    """定位 C++ 可执行文件（兼容单配置与多配置生成器）。

    联合验收只给 --cpp-artifacts 时，在产物路径下按名字查找。
    """
    base = os.path.join(build, subdir) if (subdir and build) else build
    if base:
        candidates = [
            os.path.join(base, "Release", name + ".exe"),
            os.path.join(base, name + ".exe"),
            os.path.join(base, "Release", name),
            os.path.join(base, name),
        ]
        for c in candidates:
            if os.path.isfile(c):
                return c
    if allow_artifacts and CPP_ARTIFACTS:
        return _find_artifact(CPP_ARTIFACTS, [name])
    if allow_artifacts and not CPP_ARTIFACTS and name.startswith("tyke_"):
        # 联合验收可能把制品直接放在 --cpp-artifacts 之外的标准构建目录；
        # 无 C++ 源码时不在源码树里猜，保持显式。
        pass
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
    except OSError as exc:
        # 可执行文件不存在/不可执行时（例如 go 不在 PATH 上）不要抛出异常
        # 中断整个套件，而是返回 127 让该项记为失败并保留可读原因。
        return 127, f"<无法启动 {cmd[0]!r}: {exc}>"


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
    proc = subprocess.Popen(cmd, **kwargs)
    # 父进程关闭自己的写端句柄；子进程仍持有继承的句柄，日志可持续读取。
    try:
        log.close()
    except OSError:
        pass
    proc._tyke_log_path = log_path
    return proc


def read_bg_log(proc, tail_chars: int = 0) -> str:
    """读取后台进程日志文件（文本）；文件尚不存在时返回空串。"""
    path = getattr(proc, "_tyke_log_path", "")
    if not path or not os.path.isfile(path):
        return ""
    try:
        with open(path, "rb") as f:
            raw = f.read()
        text = _decode_output(raw)
    except OSError:
        return ""
    return text[-tail_chars:] if tail_chars else text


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


def _parse_ctest_counts(out: str) -> dict:
    """解析 ctest 汇总：'100% tests passed, 0 tests failed out of 13'。"""
    m = re.search(r"(\d+)% tests passed,\s*(\d+) tests failed out of (\d+)", out)
    if not m:
        return {}
    total = int(m.group(3))
    failed = int(m.group(2))
    return {"total": total, "passed": total - failed, "failed": failed}


def _parse_go_test_counts(out: str) -> dict:
    """解析 go test 输出中的 ok/FAIL 行与顶层 --- PASS。"""
    ok_lines = 0
    fail_lines = 0
    pass_cases = 0
    fail_cases = 0
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("ok "):
            ok_lines += 1
        elif s.startswith("FAIL"):
            fail_lines += 1
        elif s.startswith("--- PASS:"):
            pass_cases += 1
        elif s.startswith("--- FAIL:"):
            fail_cases += 1
    return {"packages_ok": ok_lines, "packages_failed": fail_lines,
            "cases_passed": pass_cases, "cases_failed": fail_cases}


def _parse_cargo_test_counts(out: str) -> dict:
    """汇总 cargo test 的 'test result: ok. N passed; M failed; ...' 行。"""
    passed = failed = ignored = 0
    suites = 0
    for m in re.finditer(r"test result:\s*\w+\.\s*(\d+) passed;\s*(\d+) failed;\s*(\d+) ignored", out):
        suites += 1
        passed += int(m.group(1))
        failed += int(m.group(2))
        ignored += int(m.group(3))
    return {"suites": suites, "passed": passed, "failed": failed, "ignored": ignored}


# ---------------------------------------------------------------------------
# 套件 0：架构回归（静态检查）
# ---------------------------------------------------------------------------
def suite_arch_guard(r: Runner) -> None:
    r.section("架构回归检查（分层方向 / 协议常量单一来源）")
    if not (_have_cpp_source() and _have_go_source() and _have_rust_source()):
        r.skip("arch_guard.py", "联合验收仅提供部分/全部产物路径，缺少三侧源码，静态架构检查无法执行",
               blocked=True)
        return
    script = os.path.join(TYKE_CPP, "tests", "arch_guard.py")
    if not os.path.isfile(script):
        script = os.path.join(ROOT, "arch_guard.py")
    env = {
        "TYKE_CPP_DIR": TYKE_CPP,
        "TYKE_GO_DIR": TYKE_GO,
        "TYKE_RUST_DIR": TYKE_RUST,
        "TYKE_PROTOCOL_MD": PROTOCOL_MD,
    }
    rc, out = run([sys.executable, script], timeout=120, env=env)
    r.report("arch_guard.py", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.strip():
            print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 0b：C++ 格式与静态分析门禁
# ---------------------------------------------------------------------------
def _run_gate(r: Runner, script: str, label: str, skip_reason: str, timeout: int) -> None:
    """跑 tests/ 下的辅助门禁脚本：返回 2 表示工具缺失，按可选跳过记录。"""
    if not _have_cpp_source():
        r.skip(label, "联合验收仅提供 C++ 产物路径，缺少 C++ 源码", blocked=True)
        return
    cand = os.path.join(TYKE_CPP, "tests", script)
    path = cand if os.path.isfile(cand) else os.path.join(ROOT, script)
    rc, out = run([sys.executable, path], timeout=timeout,
                  env={"TYKE_CPP_DIR": TYKE_CPP})
    if rc == 2:
        r.skip(label, skip_reason, optional=True)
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
        # Linux 主机可能通过 /etc/ld.so.preload 注入系统库（例如麒麟 V10 宿主机
        # 注入的 libzfsxpreload.so）。预加载库排在 ASan 运行时之前，ASan 会以
        # "ASan runtime does not come first in initial library list" 直接 abort。
        # 检测到 preload 时把本工具链的 libasan.so 放到 LD_PRELOAD 最前面，
        # ASan 运行时得以最先加载；没有 preload 的普通主机不改变行为。
        try:
            preload_conf = "/etc/ld.so.preload"
            has_preload = False
            if os.path.isfile(preload_conf):
                with open(preload_conf, "r", encoding="utf-8", errors="replace") as fh:
                    has_preload = any(ln.strip() and not ln.strip().startswith("#")
                                      for ln in fh)
            if has_preload:
                compilers = ["gcc", "cc", "clang"]
                libasan = ""
                for cc in compilers:
                    if not shutil.which(cc):
                        continue
                    rc, p = run([cc, "-print-file-name=libasan.so"], timeout=30)
                    p = p.strip()
                    if rc == 0 and p and os.path.isabs(p) and os.path.isfile(p):
                        libasan = p
                        break
                if libasan:
                    prev = os.environ.get("LD_PRELOAD", "")
                    env["LD_PRELOAD"] = libasan + ((":" + prev) if prev else "")
                    print(f"         (note) 检测到 {preload_conf}，LD_PRELOAD 前置 {libasan}")
                else:
                    env["ASAN_OPTIONS"] = "verify_asan_link_order=0"
                    print("         (note) 检测到 ld.so.preload 但未找到 libasan.so，"
                          "改用 ASAN_OPTIONS=verify_asan_link_order=0")
        except OSError:
            pass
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


def _go_bench_run(r: Runner, timeout: int = 1200):
    """运行 Go ipc Benchmark；Windows 上 go 工具链偶发 CreateProcess 0xC0000005 崩溃，
    仅对此类瞬时异常重试一次，并把重试情况写进日志。"""
    cmd = [r.go_bin, "test", "./ipc/", "-bench", ".", "-benchtime", "200x",
           "-count=1", "-timeout", "900s"]
    rc, out = run(cmd, cwd=TYKE_GO, timeout=timeout)
    if rc != 0 and _go_transient_crash(out):
        rc2, out2 = run(cmd, cwd=TYKE_GO, timeout=timeout)
        if rc2 == 0:
            print("         (note) Go Benchmark 首次失败（go 工具链 CreateProcess 崩溃），重试通过")
            return rc2, out2
        return rc2, out + "\n--- retry ---\n" + out2
    return rc, out


def _sanitize_cmake_opt_args() -> list:
    """Linux 上 sanitizer 构建用 -O1 覆盖 Release 默认的 -O3。

    gcc 9.x 在 -O3 + ASan/UBSan/TSan 下编译包含大量 fmt 模板的测试翻译单元时
    单文件可耗十几分钟（-O3 内联 + 插桩使内存占用暴涨）；-O1 数十秒完成且不改变
    sanitizer 的检测语义。Windows/MSVC 保持默认，不传额外参数。
    """
    if not IS_LINUX:
        return []
    return ["-DCMAKE_C_FLAGS_RELEASE=-O1 -DNDEBUG", "-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG"]


def _cmake_build_retry(build_dir: str, timeout: int = 3600):
    """构建（失败重试一次）。

    Windows 上 MSBuild 的自定义生成步骤偶发以 -1073741819 (0xC0000005) 退出
    （并行构建时的瞬时崩溃，重跑即过）；这类基础设施抖动不应记为代码失败，
    但若重试仍失败则照常返回失败输出。

    Linux 上显式限制并行度（默认 min(4, cpu//2)，可用环境变量
    TYKE_CMAKE_JOBS 覆盖）：`cmake --build --parallel` 不带数字时 GNU make
    会以无上限 -j 启动几十个 cc1plus（sanitizer 构建单进程可占 0.5–0.8 GB），
    在 8 核 / 12 GB 的机器上把内存打满后陷入 swap 抖动，反而比 -j4 慢一个量级。
    """
    jobs = []
    if IS_LINUX:
        env_jobs = os.environ.get("TYKE_CMAKE_JOBS", "").strip()
        if env_jobs.isdigit() and int(env_jobs) > 0:
            n = int(env_jobs)
        else:
            n = max(1, min(4, (os.cpu_count() or 4) // 2))
        jobs = ["--parallel", str(n)]
    return run(["cmake", "--build", build_dir, "--config", "Release"] + (jobs or ["--parallel"]),
               timeout=timeout)


def suite_sanitize(r: Runner) -> None:
    r.section("C++ 内存安全（ASan 构建 + ctest）")
    if not _have_cpp_source():
        r.skip("ASan 构建", "联合验收仅提供 C++ 产物路径，缺少 C++ 源码；ASan 需从源码重建", blocked=True)
        return
    build_dir = os.path.join(r.cpp_build, "asan")
    rc, out = run(
        ["cmake", "-S", TYKE_CPP, "-B", build_dir, "-DTYKE_BUILD_TESTS=ON",
         "-DTYKE_SANITIZE=address", "-DCMAKE_BUILD_TYPE=Release"] + _sanitize_cmake_opt_args(),
        timeout=600)
    if rc != 0:
        r.report("ASan 构建配置", False, out)
        return
    rc, out = _cmake_build_retry(build_dir)
    if rc != 0:
        rc2, out2 = _cmake_build_retry(build_dir)
        if rc2 != 0:
            r.report("ASan 构建", False, out + "\n--- retry ---\n" + out2)
            return
        print("         (note) ASan 构建首次失败，重试通过（疑似 MSBuild 瞬时崩溃）")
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
    counts = _parse_ctest_counts(out)
    TEST_COUNTS.setdefault("cpp", {}).update(counts)
    # 防止"注册用例被删掉"导致 ctest 仍然全绿：按平台校验最小注册数。
    expected_min = 13 if IS_WIN else 12
    if counts and counts.get("total", 0) < expected_min:
        r.report("ctest 注册用例数", False,
                 f"注册用例数 {counts.get('total')} 少于基线 {expected_min}（疑似删除了必测用例）")


# ---------------------------------------------------------------------------
# 套件 2：Go 单元测试
# ---------------------------------------------------------------------------
def _go_transient_crash(out: str) -> bool:
    """go 工具链在 Windows 上偶发 CreateProcess 0xC0000005 崩溃（cmd/go 内部
    toolID/exec 进程创建时访问冲突，与被检查的源码无关）。"""
    return "Exception 0xc0000005" in out or "CreateProcess" in out


def suite_go_vet(r: Runner) -> None:
    r.section("Go 静态检查（go vet）")
    if not _have_go_source():
        r.skip("go vet ./...", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)
        return
    cmd = [r.go_bin, "vet", "./..."]
    rc, out = run(cmd, cwd=TYKE_GO, timeout=600)
    if rc != 0 and _go_transient_crash(out):
        # 与 _go_bench_run 相同的处理：仅对工具链自身的瞬时崩溃重试一次，
        # 真正的 vet 告警不会带该特征，重试后仍失败照常判 FAIL。
        rc2, out2 = run(cmd, cwd=TYKE_GO, timeout=600)
        if rc2 == 0:
            print("         (note) go vet 首次失败（go 工具链 CreateProcess 崩溃），重试通过")
            rc, out = rc2, out2
        else:
            rc, out = rc2, out + "\n--- retry ---\n" + out2
    r.report("go vet ./...", rc == 0, out if rc != 0 else "")


def suite_go_unit(r: Runner) -> None:
    r.section("Go 单元测试")
    if not _have_go_source():
        r.skip("go test ./...", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)
        return
    env = {}
    rc, out = run([r.go_bin, "test", "./...", "-count=1", "-timeout", "600s"],
                  cwd=TYKE_GO, timeout=1800, env=env)
    r.report("go test ./...", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("ok ") or line.startswith("FAIL"):
            print(f"         {line.strip()}")
    TEST_COUNTS["go"] = _parse_go_test_counts(out)


def suite_go_race(r: Runner) -> None:
    r.section("Go 竞态检测（-race）")
    if not _have_go_source():
        r.skip("go test -race", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)
        return

    # Windows 上的 -race 需要 cgo，而 cgo 需要一个 C 工具链（gcc/clang）。
    # 本机只有 MSVC，go test -race 会直接报
    #   cgo: C compiler "gcc" not found
    # 与其让它"失败"，不如明确跳过并在 Linux 上真跑 —— 见 run_all 的 Linux 输出。
    if IS_WIN and not (shutil.which("gcc") or shutil.which("clang")):
        r.skip("go test -race", "Windows 缺 C 工具链（-race 需要 cgo）；Linux 上会真跑",
               blocked=True)
        return

    env = {}
    rc, out = run([r.go_bin, "test", "./component/", "./core/", "./ipc/", "-count=1", "-race",
                   "-timeout", "1800s"], cwd=TYKE_GO, timeout=2700, env=env)
    r.report("go test -race", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("ok ") or line.startswith("FAIL") or "DATA RACE" in line:
            print(f"         {line.strip()}")
    TEST_COUNTS["go_race"] = _parse_go_test_counts(out)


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

    # 完整功能：服务端 + 客户端（四种发送模式）
    name = unique_name("ex")
    listener = unique_name("excli")
    proc = spawn_bg([server, "-addr", name])
    try:
        if not wait_for_server(name):
            print(f"         (warning) server {name} not reachable within 15s")
        rc, out = run([client, "-addr", name, "-listener", listener, "all"], timeout=180)
        r.report("完整功能 server/client", rc == 0, out if rc != 0 else "")
        for line in out.splitlines():
            if line.startswith("[sync]") or line.startswith("[future]"):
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


def rust_target_dir(env: dict | None = None) -> str:
    """cargo 实际使用的构建目录（显式 env → CARGO_TARGET_DIR → tyke-rust/target）。"""
    if env and env.get("CARGO_TARGET_DIR"):
        return env["CARGO_TARGET_DIR"]
    return os.environ.get("CARGO_TARGET_DIR") or os.path.join(TYKE_RUST, "target")


def suite_rust_lint(r: Runner) -> None:
    r.section("Rust 静态门禁（clippy + rustfmt）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("cargo clippy", "未安装 cargo", blocked=True)
        return
    if not _have_rust_source():
        r.skip("cargo clippy", f"找不到 Rust 源码工程：{TYKE_RUST}", blocked=True)
        return
    # workspace lints 里 `undocumented_unsafe_blocks = "deny"` 强制每处 unsafe
    # （块或 unsafe impl）紧邻上一行写 `// SAFETY:`；`-D warnings` 再把其余
    # 告警一并当失败，保持零告警基线。
    rc, out = run(
        [cargo, "clippy", "--offline", "--workspace", "--all-targets", "--", "-D", "warnings"],
        cwd=TYKE_RUST, timeout=1800, env=_rust_env("tyke-rust-lint-target"))
    r.report("cargo clippy（--workspace --all-targets -D warnings）", rc == 0, out if rc != 0 else "")

    if not shutil.which("cargo-fmt"):
        r.skip("cargo fmt --check", "未安装 cargo-fmt", optional=True)
        return
    rc, out = run([cargo, "fmt", "--all", "--", "--check"], cwd=TYKE_RUST, timeout=300)
    r.report("cargo fmt --all -- --check", rc == 0, out if rc != 0 else "")


def suite_rust_san(r: Runner) -> None:
    r.section("Rust 内存安全（ASan 下 cargo test；Miri 可用时跑纯 Rust crate）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("Rust ASan", "未安装 cargo", blocked=True)
        return
    if not _have_rust_source():
        r.skip("Rust ASan", f"找不到 Rust 源码工程：{TYKE_RUST}", blocked=True)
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
               "未安装 cargo-miri（离线环境无法 rustup component add miri）", blocked=True)
        return
    rc, out = run([cargo, "miri", "test", "--offline", "-p", "tyke-common", "-p", "tyke-protocol"],
                  cwd=TYKE_RUST, timeout=1800, env=_rust_env("tyke-rust-miri-target"))
    r.report("cargo miri test（tyke-common / tyke-protocol）", rc == 0, out if rc != 0 else "")


def suite_rust_unit(r: Runner) -> None:
    r.section("Rust 实现单元测试（cargo test --workspace --locked --offline）")
    cargo = shutil.which("cargo")
    if not cargo:
        r.skip("cargo test", "未安装 cargo", blocked=True)
        return
    if not _have_rust_source():
        r.skip("cargo test", f"找不到 Rust 源码工程：{TYKE_RUST}", blocked=True)
        return
    # 与离线可构建验证保持同一口径：全 workspace、锁定依赖、离线、全部目标。
    rc, out = run([cargo, "test", "--offline", "--workspace", "--all-targets", "--locked"],
                  cwd=TYKE_RUST, timeout=1800)
    r.report("cargo test --workspace --all-targets --locked --offline", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if line.startswith("test result:") or line.startswith("running "):
            print(f"         {line.strip()}")
    TEST_COUNTS["rust"] = _parse_cargo_test_counts(out)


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
    if GO_ARTIFACTS:
        art = _find_artifact(GO_ARTIFACTS, [name])
        if art:
            _GO_BIN_CACHE[pkg] = art
            return art
    if not _have_go_source():
        raise RuntimeError(f"找不到 Go 源码工程：{TYKE_GO}（联合验收仅提供产物时无法现场构建示例）")
    out_dir = os.path.join(tempfile.gettempdir(), "tyke_runall_gobin")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, name + (".exe" if IS_WIN else ""))
    version_flags = (
        "-X github.com/cppbugboy/tyke-go/common.VersionMajor=1 "
        "-X github.com/cppbugboy/tyke-go/common.VersionMinor=0 "
        "-X github.com/cppbugboy/tyke-go/common.VersionPatch=0"
    ) if os.environ.get("TYKE_GO_VERSION_FLAGS") is None else os.environ["TYKE_GO_VERSION_FLAGS"]
    ldflags = ["-ldflags", version_flags] if version_flags else []
    # 明确关闭 VCS 戳记：本工程在非 git 工作区里构建，若上层目录（如 /tmp）
    # 恰好存在一个不完整的 .git，Go 默认的 -buildvcs=auto 会执行 git status 并
    # 以 "error obtaining VCS status: exit status 128" 失败。
    rc, log = run(
        [r.go_bin, "build", "-buildvcs=false"] + ldflags + ["-o", out, pkg],
        cwd=TYKE_GO,
        timeout=900,
    )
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
    """构建并定位 Rust 侧 wire_runner（cargo --locked --offline，依赖来自 vendor/）。

    构建与定位必须使用同一份 _rust_env：否则 cargo 把产物放在临时目标目录，
    而这里却去 tyke-rust/target 下找，Windows 上表现为"找不到 Rust runner"。
    """
    if not _have_rust_source() or not os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")):
        raise RuntimeError(f"找不到 Rust 源码工程：{TYKE_RUST}")
    cargo = shutil.which("cargo") or "cargo"
    env = _rust_env(SHARED_RUST_TARGET_SUB)
    rc, log = run([cargo, "build", "--offline", "--locked", "--example", "wire_runner"],
                  cwd=TYKE_RUST, timeout=1800, env=env)
    if rc != 0:
        raise RuntimeError(f"cargo build --example wire_runner 失败:\n{log}")
    path = os.path.join(rust_target_dir(env), "debug", "examples",
                        "wire_runner" + (".exe" if IS_WIN else ""))
    if not os.path.isfile(path):
        raise RuntimeError(f"找不到 Rust runner：{path}")
    return path


def suite_wire(r: Runner) -> None:
    global WIRE_REPORT, WIRE_REPORT_PATH, WIRE_SEMANTIC_REPORT, WIRE_SEMANTIC_REPORT_PATH
    r.section("协议字节级对拍（C++ / Go / Rust 三方）")

    # 收集三侧 runner：优先使用显式 --*-artifacts 提供的 runner，其次从源码构建。
    runners: dict[str, str] = {}
    cpp_runner = ""
    if CPP_ARTIFACTS:
        cpp_runner = _find_artifact(CPP_ARTIFACTS, ["tyke_wire_runner"])
    if not cpp_runner:
        cpp_runner = cpp_exe(r.cpp_build, "tyke_wire_runner", "tests")
    if cpp_runner:
        runners["cpp"] = cpp_runner

    go_runner = ""
    if GO_ARTIFACTS:
        go_runner = _find_artifact(GO_ARTIFACTS, ["wire_runner"])
    if not go_runner:
        try:
            go_runner = go_tool(r, "./cmd/wire_runner")
        except RuntimeError as exc:
            print(f"         (warning) {exc}")
    if go_runner:
        runners["go"] = go_runner

    rust_runner = ""
    if RUST_ARTIFACTS:
        rust_runner = _find_artifact(RUST_ARTIFACTS, ["wire_runner"])
    if not rust_runner:
        try:
            rust_runner = rust_wire_runner()
        except RuntimeError as exc:
            print(f"         (warning) {exc}")
    if rust_runner:
        runners["rust"] = rust_runner

    if strict_or_joint():
        missing = [n for n in ("cpp", "go", "rust") if n not in runners]
        if missing:
            r.report("wire runner 三方齐全", False,
                     f"严格/联合验收要求三侧 runner，缺失：{', '.join(missing)}；"
                     f"已找到：{', '.join(sorted(runners)) or '(无)'}")
            return
    elif len(runners) < 2:
        r.skip("wire 对拍", f"可用 runner 少于两个（已有：{', '.join(sorted(runners)) or '无'}）")
        return

    driver = os.path.join(ROOT, "wire_driver.py")
    cand_driver = os.path.join(TYKE_CPP, "tests", "wire_driver.py")
    if _have_cpp_source() and os.path.isfile(cand_driver):
        driver = cand_driver
    cmd = [sys.executable, driver]
    for impl in ("cpp", "go", "rust"):
        if impl in runners:
            cmd += [f"--{impl}", runners[impl]]
    report_path = ""
    if REPORT_DIR or strict_or_joint():
        if REPORT_DIR:
            os.makedirs(REPORT_DIR, exist_ok=True)
            report_path = os.path.join(REPORT_DIR, "wire_report.json")
        else:
            # 严格/联合模式即使不落盘报告目录，也要校验 wire 报告的 runner/分歧字段。
            report_path = os.path.join(tempfile.mkdtemp(prefix="tyke_wire_rep_"), "wire_report.json")
    if strict_or_joint():
        cmd.append("--strict")
    if report_path:
        cmd += ["--report", report_path]
    cand_cases = os.path.join(TYKE_CPP, "tests", "wire", "cases.json")
    if _have_cpp_source() and os.path.isfile(cand_cases):
        cmd += ["--cases", cand_cases]
    rc, out = run(cmd, timeout=1800)
    r.report("wire 对拍（" + "/".join({"cpp": "C++", "go": "Go", "rust": "Rust"}[k]
                                       for k in ("cpp", "go", "rust") if k in runners) + "）",
             rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        stripped = line.strip()
        if stripped.startswith("[FAIL]") or stripped.startswith("[KNOWN]") or stripped.startswith("对拍"):
            print(f"         {stripped}")
    if report_path:
        WIRE_REPORT_PATH = report_path
        try:
            with open(report_path, encoding="utf-8") as f:
                WIRE_REPORT = json.load(f)
        except (OSError, ValueError) as exc:
            WIRE_REPORT = {"ok": False, "error": f"无法读取 wire 报告：{exc}"}
        # 严格模式额外判定：报告必须记录 3 个 runner、无失败/已知分歧/无期望项。
        if strict_or_joint() and isinstance(WIRE_REPORT, dict):
            problems = []
            if not WIRE_REPORT.get("ok"):
                problems.append("wire 报告 ok=false")
            if len(WIRE_REPORT.get("runners", {})) != 3:
                problems.append(f"wire 报告 runner 数={len(WIRE_REPORT.get('runners', {}))}（要求 3）")
            if WIRE_REPORT.get("known_divergences"):
                problems.append(f"存在已知分歧 {len(WIRE_REPORT['known_divergences'])} 条")
            if WIRE_REPORT.get("agreements_only"):
                problems.append(f"存在无期望用例 {len(WIRE_REPORT['agreements_only'])} 条")
            if not WIRE_REPORT.get("case_count"):
                problems.append("wire 报告无任何用例")
            if problems:
                r.report("wire 报告校验", False, "；".join(problems))

    # ---- 语义对拍（encode/decode/re-encode 往返与互为收发方，PROTOCOL.md §6.3） ----
    semantic_runner = ""
    if RUST_ARTIFACTS:
        semantic_runner = _find_artifact(RUST_ARTIFACTS, ["semantic_runner"])
    if not semantic_runner:
        try:
            semantic_runner = rust_example("semantic_runner")
        except RuntimeError as exc:
            print(f"         (warning) {exc}")
    sem_runners = dict(runners)
    if semantic_runner:
        sem_runners["rust"] = semantic_runner
    else:
        sem_runners.pop("rust", None)

    if strict_or_joint():
        missing_sem = [n for n in ("cpp", "go", "rust") if n not in sem_runners]
        if missing_sem:
            r.report("语义对拍 runner 三方齐全", False,
                     f"严格/联合验收要求三侧语义 runner，缺失：{', '.join(missing_sem)}；"
                     f"已找到：{', '.join(sorted(sem_runners)) or '(无)'}")
            return
    elif len(sem_runners) < 3:
        # 非严格模式：decode 对拍已完成；语义对拍只在三侧 runner 都可用时运行。
        print("         (skip) 语义对拍需要三侧 runner（C++/Go/Rust）")
        return

    sem_cmd = [sys.executable, driver, "--semantic"]
    for impl in ("cpp", "go", "rust"):
        if impl in sem_runners:
            sem_cmd += [f"--{impl}", sem_runners[impl]]
    sem_report_path = ""
    if REPORT_DIR or strict_or_joint():
        if REPORT_DIR:
            os.makedirs(REPORT_DIR, exist_ok=True)
            sem_report_path = os.path.join(REPORT_DIR, "semantic_report.json")
        else:
            sem_report_path = os.path.join(
                tempfile.mkdtemp(prefix="tyke_semantic_rep_"), "semantic_report.json")
    if strict_or_joint():
        sem_cmd.append("--strict")
    if sem_report_path:
        sem_cmd += ["--report", sem_report_path]
    cand_sem_cases = os.path.join(TYKE_CPP, "tests", "wire", "semantic_cases.json")
    if _have_cpp_source() and os.path.isfile(cand_sem_cases):
        sem_cmd += ["--semantic-cases", cand_sem_cases]
    sem_rc, sem_out = run(sem_cmd, timeout=1800)
    r.report("语义对拍（C++/Go/Rust 互为收发方）", sem_rc == 0, sem_out if sem_rc != 0 else "")
    for line in sem_out.splitlines():
        stripped = line.strip()
        if stripped.startswith("[FAIL]") or stripped.startswith("对拍") or stripped.startswith("语义对拍"):
            print(f"         {stripped}")
    if sem_report_path:
        WIRE_SEMANTIC_REPORT_PATH = sem_report_path
        try:
            with open(sem_report_path, encoding="utf-8") as f:
                WIRE_SEMANTIC_REPORT = json.load(f)
        except (OSError, ValueError) as exc:
            WIRE_SEMANTIC_REPORT = {"ok": False, "error": f"无法读取语义对拍报告：{exc}"}
        if strict_or_joint() and isinstance(WIRE_SEMANTIC_REPORT, dict):
            problems = []
            if not WIRE_SEMANTIC_REPORT.get("ok"):
                problems.append("语义对拍报告 ok=false")
            if len(WIRE_SEMANTIC_REPORT.get("runners", {})) != 3:
                problems.append(
                    f"语义对拍报告 runner 数={len(WIRE_SEMANTIC_REPORT.get('runners', {}))}（要求 3）")
            if WIRE_SEMANTIC_REPORT.get("failed"):
                problems.append(f"语义对拍失败 {WIRE_SEMANTIC_REPORT.get('failed')} 条")
            if not WIRE_SEMANTIC_REPORT.get("case_count"):
                problems.append("语义对拍报告无任何用例")
            pairs = set(WIRE_SEMANTIC_REPORT.get("pair_coverage") or [])
            for a, b in (("cpp", "go"), ("cpp", "rust"), ("go", "rust")):
                if f"{a}-{b}" not in pairs:
                    problems.append(f"缺少互为收发方组合 {a}-{b}")
            if problems:
                r.report("语义对拍报告校验", False, "；".join(problems))


# ---------------------------------------------------------------------------
# 套件 4c：Rust core 客户端 → C++/Go 核心服务端（跨语言验证**业务层**语义）
# ---------------------------------------------------------------------------
_RUST_EXAMPLES: dict[str, str] = {}


# 示例名 → 所属包（cargo 要求指定包名，否则虚拟 workspace 找不到 example）
_RUST_EXAMPLE_PKG = {
    "core_client": "tyke-core",
    "semantic_runner": "tyke-core",
    "echo_server": "tyke-transport",
    "echo_client": "tyke-transport",
    "fuzz_smoke": "tyke-protocol",
}


def rust_example(name: str) -> str:
    """编译并定位 Rust 侧的示例可执行文件（cargo build --example）。

    构建与定位共用 _rust_env，避免目标目录不一致（见 rust_wire_runner）。
    """
    if name in _RUST_EXAMPLES:
        return _RUST_EXAMPLES[name]
    if RUST_ARTIFACTS:
        art = _find_artifact(RUST_ARTIFACTS, [name])
        if art:
            _RUST_EXAMPLES[name] = art
            return art
    if not _have_rust_source():
        raise RuntimeError(f"找不到 Rust 源码工程：{TYKE_RUST}")
    cargo = shutil.which("cargo") or "cargo"
    pkg = _RUST_EXAMPLE_PKG.get(name, "tyke-transport")
    env = _rust_env(SHARED_RUST_TARGET_SUB)
    rc, log = run([cargo, "build", "--offline", "--locked", "--example", name, "-p", pkg],
                  cwd=TYKE_RUST, timeout=1800, env=env)
    if rc != 0:
        raise RuntimeError(f"cargo build --example {name} 失败:\n{log}")
    path = os.path.join(rust_target_dir(env), "debug", "examples", name + (".exe" if IS_WIN else ""))
    if not os.path.isfile(path):
        raise RuntimeError(f"找不到 Rust 示例：{path}")
    _RUST_EXAMPLES[name] = path
    return path


# 每种 core 模式对应示例服务端的一个路由。
#   - sync/async/callback/future 都用 demo 的异步路由（服务端按请求类型回 5/6/7/8）。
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
    if _have_go_source():
        rc, out = _go_bench_run(r, timeout=1200)
        r.report("Go ipc 基准（Benchmark）", rc == 0, out if rc != 0 else "")
        # 日志与 benchmark 结果混在同一个 stream 里（Go 默认把 log 写 stderr），
        # 只挑出带 ns/op 的行，否则输出会被"INFO IPC server starting"淹掉。
        for line in out.splitlines():
            if "ns/op" in line or line.startswith("ok "):
                print(f"         {line.strip()}")
    else:
        r.skip("Go ipc 基准（Benchmark）", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)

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
    cand_script = os.path.join(TYKE_CPP, "tests", "chaos_soak.py")
    if _have_cpp_source() and os.path.isfile(cand_script):
        script = cand_script
    if not os.path.isfile(script):
        r.skip(label, "chaos_soak.py 不存在")
        return
    # 只给产物路径且 C++ 示例不在标准 build 目录时，chaos_soak 找不到 exe。
    if not _have_cpp_source() and not (cpp_exe(r.cpp_build, "tyke_echo_server", "examples") and
                                       cpp_exe(r.cpp_build, "tyke_echo_client", "examples")):
        r.skip(label, "联合验收未提供 C++ 示例产物（tyke_echo_server/tyke_echo_client），"
                      "chaos/soak 依赖真实服务端进程", blocked=True)
        return
    env = {"TYKE_GO_DIR": TYKE_GO, "TYKE_RUST_DIR": TYKE_RUST, "TYKE_CPP_DIR": TYKE_CPP}
    rc, out = run([sys.executable, script, "--cpp-build", r.cpp_build] + args, timeout=3600, env=env)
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


def suite_soak_long(r: Runner) -> None:
    r.section(f"长时稳定性（soak-long，{LONG_SOAK_SECONDS}s）：持续负载下的内存与句柄")
    _chaos_script(r, ["--only", "soak", "--seconds", str(LONG_SOAK_SECONDS)], "长时稳定性")


# ---------------------------------------------------------------------------
# 套件 7：C++ UBSan / 独立 TSan（Linux 必测；MSVC 不支持时记不适用）
# ---------------------------------------------------------------------------
def _cpp_san_variant(r: Runner, kind: str, label: str, env: dict) -> None:
    if not _have_cpp_source():
        r.skip(label, "联合验收仅提供 C++ 产物路径，缺少 C++ 源码；sanitizer 需从源码重建",
               blocked=True)
        return
    if IS_WIN:
        r.not_applicable(label, "MSVC 仅支持 ASan；UBSan/TSan 在 Linux 上必测")
        return
    build_dir = os.path.join(r.cpp_build, kind)
    rc, out = run(["cmake", "-S", TYKE_CPP, "-B", build_dir, "-DTYKE_BUILD_TESTS=ON",
                   "-DTYKE_BUILD_EXAMPLES=OFF", f"-DTYKE_SANITIZE={kind}",
                   "-DCMAKE_BUILD_TYPE=Release"] + _sanitize_cmake_opt_args(), timeout=600)
    if rc != 0:
        r.report(f"{label} 构建配置", False, out)
        return
    rc, out = _cmake_build_retry(build_dir)
    if rc != 0:
        rc2, out2 = _cmake_build_retry(build_dir)
        if rc2 != 0:
            # libtsan 链接需要同版本工具链的 libtsan_preinit.o；某些发行版把
            # gcc 与 libtsan0 分开打包、版本不一致时该对象缺失（host 工具链缺陷，
            # 非代码问题）。命中则显式记 blocked（环境限制未验证）。
            if kind == "thread" and "libtsan_preinit.o" in (out + out2):
                r.skip(label, "主机工具链缺少 libtsan_preinit.o（libtsan 与编译器版本不匹配），"
                              "无法链接 -fsanitize=thread 可执行文件；环境限制未验证",
                       blocked=True)
                return
            r.report(f"{label} 构建", False, out + "\n--- retry ---\n" + out2)
            return
        print(f"         (note) {label} 构建首次失败，重试通过（疑似 MSBuild 瞬时崩溃）")
    r.report(f"{label} 构建", True)
    tests_dir = os.path.join(build_dir, "tests")
    rc, out = run(["ctest", "-C", "Release", "-E", "tyke_perf_test", "--output-on-failure"],
                  cwd=tests_dir, timeout=3600, env=env)
    if "No tests were found" in out or rc == 0 and "tests passed" not in out:
        r.report(f"{label} ctest", False, out + "\n(ctest 未实际执行任何用例)")
        return
    r.report(f"{label} ctest（不含 perf）", rc == 0, out if rc != 0 else "")
    for line in out.splitlines():
        if "tests passed" in line or "tests failed" in line:
            print(f"         {line.strip()}")
    TEST_COUNTS.setdefault(kind, {}).update(_parse_ctest_counts(out))


def suite_cpp_ubsan(r: Runner) -> None:
    r.section("C++ UBSan（-fsanitize=undefined 构建 + ctest）")
    _cpp_san_variant(r, "undefined", "UBSan",
                     {"UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


def suite_cpp_tsan(r: Runner) -> None:
    r.section("C++ 独立 TSan（-fsanitize=thread 构建 + ctest）")
    _cpp_san_variant(r, "thread", "TSan",
                     {"TSAN_OPTIONS": "halt_on_error=1:second_deadlock_stack=1"})


# ---------------------------------------------------------------------------
# 套件 8：定长 fuzz 冒烟（C++ fuzz smoke / Go Fuzz 种子 / Rust fuzz_smoke）
# ---------------------------------------------------------------------------
def suite_fuzz_smoke(r: Runner) -> None:
    r.section("定长 fuzz 冒烟（固定种子，不替代覆盖引导 fuzz）")

    # --- C++：TYKE_BUILD_FUZZERS_SMOKE=ON 的三个普通可执行目标 ---
    if not _have_cpp_source():
        r.skip("C++ fuzz smoke", "联合验收仅提供 C++ 产物路径，缺少 C++ 源码", blocked=True)
    else:
        build_dir = os.path.join(r.cpp_build, "fuzzsmoke")
        rc, out = run(["cmake", "-S", TYKE_CPP, "-B", build_dir,
                       "-DTYKE_BUILD_FUZZERS_SMOKE=ON", "-DTYKE_BUILD_TESTS=OFF",
                       "-DTYKE_BUILD_EXAMPLES=OFF", "-DCMAKE_BUILD_TYPE=Release"], timeout=600)
        if rc != 0:
            r.report("C++ fuzz smoke 构建配置", False, out)
        else:
            rc, out = run(["cmake", "--build", build_dir, "--config", "Release", "--parallel"],
                          timeout=1800)
            if rc != 0:
                r.report("C++ fuzz smoke 构建", False, out)
            else:
                r.report("C++ fuzz smoke 构建", True)
                for target in ("tyke_fuzz_decode", "tyke_fuzz_frame", "tyke_fuzz_datacb"):
                    exe = cpp_exe(build_dir, target, "fuzz", allow_artifacts=False)
                    if not exe:
                        r.report(f"C++ fuzz smoke {target}", False,
                                 f"构建成功但找不到 {target}（{build_dir}/fuzz）")
                        continue
                    rc, out = run([exe], timeout=300)
                    r.report(f"C++ fuzz smoke {target}", rc == 0, out if rc != 0 else "")
                    for line in out.splitlines():
                        if line.strip():
                            print(f"         {line.strip()}")

    # --- Go：既有 Fuzz* 的种子语料 ---
    if not _have_go_source():
        r.skip("Go fuzz 种子", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)
    else:
        cmd = [r.go_bin, "test", "./core", "./ipc", "-run", "^Fuzz", "-count=1", "-v"]
        rc, out = run(cmd, cwd=TYKE_GO, timeout=900)
        if rc != 0 and _go_transient_crash(out):
            # 与 _go_bench_run 相同：go 工具链在 Windows 上偶发 CreateProcess
            # 0xC0000005 崩溃（本次表现为崩溃后挂起到超时）；只对工具链自身的
            # 瞬时崩溃重试一次。
            rc2, out2 = run(cmd, cwd=TYKE_GO, timeout=900)
            if rc2 == 0:
                print("         (note) Go fuzz 种子首次失败（go 工具链 CreateProcess 崩溃），重试通过")
                rc, out = rc2, out2
            else:
                rc, out = rc2, out + "\n--- retry ---\n" + out2
        seed_passes = sum(1 for ln in out.splitlines() if ln.strip().startswith("--- PASS: Fuzz"))
        ok = rc == 0 and seed_passes >= 4
        detail = "" if ok else (out + f"\n(rc={rc}, Fuzz 种子通过项={seed_passes}, 期望 >= 4)")
        r.report(f"Go fuzz 种子（{seed_passes} 项）", ok, detail)
        for line in out.splitlines():
            s2 = line.strip()
            if s2.startswith("--- PASS: Fuzz") or s2.startswith("ok ") or s2.startswith("FAIL"):
                print(f"         {s2}")

    # --- Rust：fuzz_smoke 示例（确定性 xorshift64*，固定迭代次数） ---
    if not _have_rust_source():
        r.skip("Rust fuzz_smoke", "找不到 Rust 源码工程或联合验收仅提供产物路径", blocked=True)
    else:
        try:
            exe = rust_example("fuzz_smoke")
        except RuntimeError as exc:
            r.report("Rust fuzz_smoke 构建", False, str(exc))
        else:
            rc, out = run([exe, "--iterations", "2048"], timeout=300)
            ok = rc == 0 and "fuzz_smoke: 2048 inputs ok (Rust)" in out
            r.report("Rust fuzz_smoke（2048 输入）", ok, out if not ok else "")
            for line in out.splitlines():
                if line.strip():
                    print(f"         {line.strip()}")


# ---------------------------------------------------------------------------
# 套件 9：性能基线（C++ perf_test + Go Benchmark + Rust echo 冒烟计时）
# ---------------------------------------------------------------------------
def _measure_rust_echo_wall_ms(r: Runner) -> float | None:
    try:
        server = rust_example("echo_server")
        client = rust_example("echo_client")
    except RuntimeError:
        return None
    name = unique_name("rperf")
    proc = spawn_bg([server, "-addr", name])
    try:
        if not wait_for_server(name, timeout=10.0):
            return None
        t0 = time.time()
        rc, _ = run([client, "-addr", name, "-mode", "long", "-count", "200"], timeout=120)
        elapsed_ms = (time.time() - t0) * 1000.0
        if rc != 0:
            return None
        return round(elapsed_ms, 2)
    finally:
        kill_bg(proc)


def suite_perf_baseline(r: Runner) -> None:
    global PERF_BASELINE
    r.section("性能基线（记录实测值；可选 --perf-baseline-file 做回归阈值）")
    measured: dict[str, float] = {}

    # --- C++ perf_test 输出 ---
    cpp_perf = cpp_exe(r.cpp_build, "tyke_perf_test", "tests")
    if not cpp_perf:
        r.skip("C++ perf_test", "未构建 tyke_perf_test（需要 TYKE_BUILD_TESTS=ON）")
    else:
        rc, out = run([cpp_perf], timeout=900)
        r.report("C++ perf_test", rc == 0, out if rc != 0 else "")
        patterns = {
            "cpp_codec_encode_ops": r"\[perf\] codec encode:.*=\s*([\d.]+)\s*ops/s",
            "cpp_codec_decode_ops": r"\[perf\] codec decode:.*=\s*([\d.]+)\s*ops/s",
            "cpp_frame_build_ops": r"\[perf\] frame build:.*=\s*([\d.]+)\s*ops/s",
            "cpp_frame_extract_ops": r"\[perf\] frame extract:.*=\s*([\d.]+)\s*ops/s",
            "cpp_long_conn_write_msg_s": r"\[perf\]   写入耗时.*=\s*([\d.]+)\s*msg/s",
            "cpp_long_conn_e2e_msg_s": r"\[perf\]   端到端.*=\s*([\d.]+)\s*msg/s",
            "cpp_concurrent_msg_s": r"\[perf\] 并发:.*\n.*=\s*([\d.]+)\s*msg/s",
            "cpp_large_mb_s": r"\[perf\] 大消息:.*\n.*=\s*([\d.]+)\s*MB/s",
            "cpp_short_conn_avg_ms": r"总耗时 (?:[\d.]+) ms，平均 ([\d.]+) ms/次",
        }
        missing = []
        for key, pat in patterns.items():
            m = re.search(pat, out)
            if m:
                try:
                    val = float(m.group(1))
                except ValueError:
                    val = None
                if val is not None:
                    measured[key] = val
                    if key != "cpp_short_conn_avg_ms":
                        print(f"         {key} = {val}")
            else:
                missing.append(key)
        for line in out.splitlines():
            if line.startswith("[perf]"):
                print(f"         {line.strip()}")
        if missing:
            r.report("C++ perf 指标完整", False, f"缺少指标：{', '.join(missing)}")
        else:
            r.report("C++ perf 指标完整", True)
        zero = [k for k, v in measured.items() if k != "cpp_short_conn_avg_ms" and v <= 0]
        if zero:
            r.report("C++ perf 吞吐非零", False, f"非正吞吐：{', '.join(zero)}")

    # --- Go Benchmark ---
    if not _have_go_source():
        r.skip("Go ipc Benchmark", "找不到 Go 源码工程或联合验收仅提供产物路径", blocked=True)
    else:
        rc, out = _go_bench_run(r, timeout=1200)
        r.report("Go ipc Benchmark", rc == 0, out if rc != 0 else "")
        # Go 的 slog INFO 日志会插在 "BenchmarkX-12" 与结果行之间
        # （格式：BenchmarkX-12 <log...>\n  200  12345 ns/op ...），
        # 不能假设结果和名字在同一行：按出现顺序配对。
        bench = {}
        pending = None
        for line in out.splitlines():
            m_name = re.match(r"^(Benchmark\w+)-\d+", line)
            if m_name:
                pending = m_name.group(1)
            m_res = re.match(r"^\s*\d+\s+([\d.]+)\s+ns/op", line)
            if m_res and pending:
                bench[pending] = float(m_res.group(1))
                pending = None
        for name_b, ns in bench.items():
            measured[f"go_{name_b}_ns_op"] = ns
        for k in sorted(bench):
            print(f"         {k}: {bench[k]} ns/op")
        if len(bench) < 4:
            r.report("Go Benchmark 指标完整", False,
                     f"只解析到 {len(bench)} 个 Benchmark（期望 >= 4）：{sorted(bench)}")
        else:
            r.report("Go Benchmark 指标完整", True)

    # --- Rust：现有 echo 示例长连接 200 条墙钟计时（无专用 bench harness） ---
    rust_ms = _measure_rust_echo_wall_ms(r)
    if rust_ms is None:
        r.skip("Rust echo 200 条计时", "Rust 示例不可用或未源码构建，无法计时", blocked=True)
    else:
        measured["rust_echo_long_200_ms"] = rust_ms
        print(f"         rust_echo_long_200_ms = {rust_ms}")
        r.report("Rust echo 200 条计时", True)

    PERF_BASELINE = {"platform": platform.system(), "metrics": measured,
                     "captured_at": _utc_now()}

    # --- 可选回归阈值：--perf-baseline-file 中的每个指标不得低于 value * ratio ---
    baseline_file = globals().get("PERF_BASELINE_FILE", "")
    if baseline_file:
        try:
            with open(baseline_file, encoding="utf-8") as f:
                doc = json.load(f)
            base_metrics = doc.get("metrics", doc)
            ratio = float(doc.get("min_ratio", 0.5)) if isinstance(doc, dict) else 0.5
            problems = []
            if not isinstance(base_metrics, dict) or not base_metrics:
                problems.append("baseline 文件没有 metrics")
            else:
                for key, base_val in base_metrics.items():
                    if not isinstance(base_val, (int, float)) or base_val <= 0:
                        continue
                    if key not in measured:
                        problems.append(f"缺少基线指标 {key}")
                    elif measured[key] < base_val * ratio:
                        problems.append(f"{key}: {measured[key]} < {base_val} * {ratio}")
            r.report(f"性能回归阈值（{os.path.basename(baseline_file)}, ratio={ratio}）",
                     not problems, "\n".join(problems))
        except (OSError, ValueError, TypeError) as exc:
            r.report("性能回归阈值文件", False, f"无法读取 baseline：{exc}")


# ---------------------------------------------------------------------------
# 套件 10：完整三侧矩阵 + Windows 后端实例证明（AF_UNIX / 强制命名管道）
# ---------------------------------------------------------------------------
_SIDE_LABEL = {"cpp": "C++", "go": "Go", "rust": "Rust"}


def _echo_programs(r: Runner) -> tuple[dict, list[str]]:
    """解析三侧的 echo 服务端/客户端可执行文件，返回 (programs, errors)。"""
    progs: dict[str, dict] = {}
    errors: list[str] = []
    cpp_s = cpp_exe(r.cpp_build, "tyke_echo_server", "examples")
    cpp_c = cpp_exe(r.cpp_build, "tyke_echo_client", "examples")
    if cpp_s and cpp_c:
        progs["cpp"] = {"server": cpp_s, "client": cpp_c}
    else:
        errors.append("C++ echo 示例未找到（需要构建产物或 --cpp-artifacts 提供 tyke_echo_server/tyke_echo_client）")
    try:
        progs["go"] = {"server": go_tool(r, "./examples/echo_server"),
                       "client": go_tool(r, "./examples/echo_client")}
    except RuntimeError as exc:
        errors.append(f"Go echo 示例不可用：{exc}")
    try:
        progs["rust"] = {"server": rust_example("echo_server"),
                         "client": rust_example("echo_client")}
    except RuntimeError as exc:
        errors.append(f"Rust echo 示例不可用：{exc}")
    return progs, errors


def _transport_args(transport: str) -> list[str]:
    if transport in ("", "auto"):
        return []
    return ["-transport", transport]


def _expected_transport_line(transport: str) -> str:
    if IS_WIN:
        return {"afunix": "AF_UNIX (IOCP)", "pipe": "named pipe (IOCP)"}.get(transport, "")
    return "unix domain socket (epoll)"


def _run_matrix(r: Runner, progs: dict, transport: str, label: str) -> None:
    """三侧两两组合（服务端×客户端 共 9 组）在指定传输上做 echo 长连接。"""
    t_args = _transport_args(transport)
    for srv_side in ("cpp", "go", "rust"):
        if srv_side not in progs:
            for cli_side in ("cpp", "go", "rust"):
                r.skip(f"{label}: {_SIDE_LABEL[srv_side]} 服务端 <- {_SIDE_LABEL[cli_side]} 客户端",
                       "服务端侧示例不可用")
            continue
        r.ensure_group_item()
        srv_prog = progs[srv_side]["server"]
        name = unique_name("mx")
        env = {}
        srv = spawn_bg([srv_prog, "-addr", name] + t_args, env=env)
        try:
            ready = _wait_backend(name, transport)[0]
            if not ready:
                detail = f"服务端 {name} 15s 内未就绪；日志：\n{read_bg_log(srv, 2000)}"
                for cli_side in ("cpp", "go", "rust"):
                    r.report(f"{label}: {_SIDE_LABEL[srv_side]} 服务端 <- {_SIDE_LABEL[cli_side]} 客户端",
                             False, detail)
                continue
            for cli_side in ("cpp", "go", "rust"):
                item = f"{label}: {_SIDE_LABEL[srv_side]} 服务端 <- {_SIDE_LABEL[cli_side]} 客户端"
                if cli_side not in progs:
                    r.skip(item, f"{_SIDE_LABEL[cli_side]} 客户端示例不可用")
                    continue
                cli = progs[cli_side]["client"]
                # Rust 的 echo_client 没有 -count（long 固定 20 条）；C++/Go 支持 -count。
                if cli_side == "rust":
                    cli_cmd = [cli, "-addr", name, "-mode", "long"] + t_args
                    want_verified = "[long] verified 20/20"
                    n_msg = 20
                else:
                    cli_cmd = [cli, "-addr", name, "-mode", "long", "-count", "5"] + t_args
                    want_verified = "[long] verified 5/5"
                    n_msg = 5
                rc, out = run(cli_cmd,
                              cwd=(TYKE_GO if cli_side == "go" else None),
                              timeout=120, env=env)
                ok = rc == 0 and want_verified in out
                r.report(item, ok, out if not ok else "")
                exp = _expected_transport_line(transport)
                if exp:
                    lines = [ln.strip() for ln in out.splitlines()
                             if ln.strip().startswith("[echo_client] transport=")]
                    if not lines or exp not in lines[0]:
                        r.report(item + "（客户端传输行）", False,
                                 f"期望 transport={exp}，实际：{lines!r}")
                MATRIX_RESULTS.append({
                    "platform": platform.system(), "transport": transport or "auto",
                    "server": srv_side, "client": cli_side, "ok": ok, "messages": n_msg,
                    "verified_line": want_verified if ok else "",
                    "client_transport_line": next(
                        (ln.strip() for ln in out.splitlines()
                         if ln.strip().startswith("[echo_client] transport=")), ""),
                    "server_log_transport": next(
                        (ln.strip() for ln in read_bg_log(srv).splitlines()
                         if "transport=" in ln), ""),
                })
        finally:
            kill_bg(srv)
            if IS_WIN and os.path.exists(win_afunix.socket_path(name)):
                try:
                    os.remove(win_afunix.socket_path(name))
                except OSError:
                    pass


def suite_matrix(r: Runner) -> None:
    r.section("三侧完整矩阵（C++/Go/Rust 服务端 × 客户端，共 9 组）")
    progs, errors = _echo_programs(r)
    if errors:
        for e in errors:
            print(f"         (warning) {e}")
    if not progs:
        r.skip("三侧矩阵", "；".join(errors))
        return
    if len(progs) < 3:
        r.report("三侧矩阵：三个实现均可用", False, "；".join(errors))
        return
    _run_matrix(r, progs, "", "默认传输")


def _wait_backend(name: str, backend: str, timeout: float = 15.0) -> tuple[bool, dict]:
    """等待指定后端就绪，同时收集"后端真的是它"的证据。

    返回 (ready, proof)。backend 为空/auto 时与 wait_for_server 相同，只返回 ready。
    """
    proof: dict = {}
    if not IS_WIN or backend in ("", "auto"):
        ready = wait_for_server(name, timeout=timeout)
        return ready, proof
    sock_path = win_afunix.socket_path(name)
    pipe = "\\\\.\\pipe\\" + name
    deadline = time.time() + timeout
    while time.time() < deadline:
        sock_exists = os.path.exists(sock_path)
        pipe_ok = False
        try:
            h = open(pipe, "r+b", buffering=0)
            h.close()
            pipe_ok = True
        except OSError:
            pipe_ok = False
        raw_connect = False
        if sock_exists:
            try:
                probe = win_afunix.connect(sock_path, timeout=0.2)
                probe.close()
                raw_connect = True
            except OSError:
                raw_connect = False
        proof = {"socket_path": sock_path, "socket_exists": sock_exists,
                 "raw_afunix_connect": raw_connect, "named_pipe_present": pipe_ok}
        if backend == "afunix" and sock_exists and raw_connect and not pipe_ok:
            return True, proof
        if backend == "pipe" and pipe_ok and not sock_exists:
            return True, proof
        time.sleep(0.05)
    return False, proof


def suite_backend_proof(r: Runner, backend: str) -> None:
    """Windows：在强制后端上逐侧证明实例实际使用的传输 + 完整 3×3 矩阵。"""
    title = {"afunix": "Windows AF_UNIX 后端实例证明", "pipe": "Windows 强制命名管道后端实例证明"}[backend]
    r.section(title)
    if not IS_WIN:
        r.not_applicable(title, "Windows 专属后端；Linux 固定 Unix 域套接字（epoll）")
        return

    expected = _expected_transport_line(backend)
    progs, errors = _echo_programs(r)
    for e in errors:
        print(f"         (warning) {e}")

    # 逐侧实例证明：只起本侧服务端 + 本侧客户端，检查真实内核对象与日志行。
    for side in ("cpp", "go", "rust"):
        label = f"{_SIDE_LABEL[side]} 实例（{backend}）"
        if side not in progs:
            r.skip(label, "该侧示例不可用")
            continue
        name = unique_name("bk" if backend == "afunix" else "bp")
        env = {}
        srv = spawn_bg([progs[side]["server"], "-addr", name] + _transport_args(backend), env=env)
        try:
            ready, proof = _wait_backend(name, backend)
            server_log = read_bg_log(srv, 4000)
            srv_line = next((ln.strip() for ln in server_log.splitlines()
                             if ln.strip().startswith("[echo_server] transport=")), "")
            proof.update({
                "side": side, "backend": backend, "platform": platform.system(),
                "server_rc_alive": srv.poll() is None,
                "server_transport_line": srv_line,
                "server_log_tail": server_log[-1500:],
            })
            if not ready:
                proof["verified"] = False
                proof["reason"] = ("AF_UNIX 不可用或未绑定（unverified）" if backend == "afunix"
                                   else "命名管道未出现或套接字文件仍存在")
                BACKEND_PROOFS[f"{backend}:{side}"] = proof
                # AF_UNIX 在旧系统上不可用属于环境不满足 -> blocked/unverified；
                # 强制 pipe 失败属于实现问题 -> fail。
                if backend == "afunix" and not win_afunix.available():
                    r.skip(label, "本机 Winsock 不支持 AF_UNIX（unverified）", blocked=True)
                else:
                    r.report(label, False, f"后端就绪证明失败：{proof}\n{server_log[-1500:]}")
                continue
            line_ok = expected in srv_line
            if side == "rust":
                cli_cmd = [progs[side]["client"], "-addr", name, "-mode", "long"] + _transport_args(backend)
                want_verified = "[long] verified 20/20"
            else:
                cli_cmd = ([progs[side]["client"], "-addr", name, "-mode", "long", "-count", "5"]
                           + _transport_args(backend))
                want_verified = "[long] verified 5/5"
            rc, out = run(cli_cmd,
                          cwd=(TYKE_GO if side == "go" else None), timeout=120, env=env)
            cli_line = next((ln.strip() for ln in out.splitlines()
                             if ln.strip().startswith("[echo_client] transport=")), "")
            cli_line_ok = expected in cli_line
            ok = rc == 0 and want_verified in out and line_ok and cli_line_ok
            proof.update({
                "client_transport_line": cli_line, "client_rc": rc,
                "expected_verified_line": want_verified,
                "server_line_ok": line_ok, "client_line_ok": cli_line_ok,
                "verified": ok,
            })
            BACKEND_PROOFS[f"{backend}:{side}"] = proof
            detail = ""
            if not ok:
                detail = (f"server_line={srv_line!r} client_line={cli_line!r} rc={rc}\n{out}\n"
                          f"{server_log[-1500:]}")
            r.report(label, ok, detail)
            if ok:
                print(f"         proof: {json.dumps({k: proof[k] for k in ('socket_exists', 'raw_afunix_connect', 'named_pipe_present', 'server_transport_line')}, ensure_ascii=False)}")
        finally:
            kill_bg(srv)
            if os.path.exists(win_afunix.socket_path(name)):
                try:
                    os.remove(win_afunix.socket_path(name))
                except OSError:
                    pass

    if len(progs) == 3:
        _run_matrix(r, progs, backend, f"{backend} 强制后端矩阵")
    else:
        r.skip(f"{backend} 强制后端矩阵", "三侧示例未全部可用")


def suite_win_afunix(r: Runner) -> None:
    suite_backend_proof(r, "afunix")


def suite_win_pipe(r: Runner) -> None:
    suite_backend_proof(r, "pipe")


# ---------------------------------------------------------------------------
# 套件表、平台必测分组、严格模式与联合验收报告
# ---------------------------------------------------------------------------
SUITES = {
    "arch": [suite_arch_guard],
    "fmt": [suite_format],
    "tidy": [suite_tidy],
    "cpp": [suite_cpp_unit],
    "san": [suite_sanitize],
    "cpp-ubsan": [suite_cpp_ubsan],
    "cpp-tsan": [suite_cpp_tsan],
    "go": [suite_go_vet, suite_go_unit, suite_go_race],
    "examples": [suite_examples],
    "rust-lint": [suite_rust_lint],
    "rust": [suite_rust_unit],
    "rust-san": [suite_rust_san],
    "fuzz-smoke": [suite_fuzz_smoke],
    "perf-baseline": [suite_perf_baseline],
    "cross": [suite_crosslang],
    "wire": [suite_wire],
    "rust-cross": [suite_rust_cross],
    "matrix": [suite_matrix],
    "stress": [suite_stress],
    "chaos": [suite_chaos],
    "soak": [suite_soak],
    "soak-long": [suite_soak_long],
    "win-afunix": [suite_win_afunix],
    "win-pipe": [suite_win_pipe],
}

# 组的性质：
#   required  — 严格模式必须跑出至少一个 pass，失败/未运行（未被有效豁免）→ 非零；
#   optional  — 缺失工具时允许 optional_skipped，不算未运行；
#   platform  — 仅在某平台必测，其它平台必须显式记 not_applicable。
GROUP_META = {
    "arch": {"required": True, "platform": "any"},
    "fmt": {"required": False, "platform": "any"},
    "tidy": {"required": False, "platform": "any"},
    "cpp": {"required": True, "platform": "any"},
    "san": {"required": True, "platform": "any"},
    "cpp-ubsan": {"required": True, "platform": "linux"},
    "cpp-tsan": {"required": True, "platform": "linux"},
    "go": {"required": True, "platform": "any"},
    "examples": {"required": True, "platform": "any"},
    "rust-lint": {"required": True, "platform": "any"},
    "rust": {"required": True, "platform": "any"},
    "rust-san": {"required": True, "platform": "any"},
    "fuzz-smoke": {"required": True, "platform": "any"},
    "perf-baseline": {"required": True, "platform": "any"},
    "cross": {"required": True, "platform": "any"},
    "wire": {"required": True, "platform": "any"},
    "rust-cross": {"required": True, "platform": "any"},
    "matrix": {"required": True, "platform": "any"},
    "stress": {"required": True, "platform": "any"},
    "chaos": {"required": True, "platform": "any"},
    "soak": {"required": False, "platform": "any"},
    "soak-long": {"required": True, "platform": "any"},
    "win-afunix": {"required": True, "platform": "windows"},
    "win-pipe": {"required": True, "platform": "windows"},
}

# 内网验收入口依赖的 runner / 驱动脚本：被删除或改名时严格模式必须非零。
REQUIRED_RUNNERS = {
    "arch_guard.py": "arch",
    "wire_driver.py": "wire",
    "chaos_soak.py": "chaos",
}

IS_LINUX = platform.system() == "Linux"


def _group_required(key: str) -> bool:
    meta = GROUP_META.get(key)
    if not meta or not meta.get("required"):
        return False
    plat = meta.get("platform", "any")
    if plat == "linux":
        return IS_LINUX
    if plat == "windows":
        return IS_WIN
    return True


def _group_applicable(key: str) -> bool:
    meta = GROUP_META.get(key)
    plat = (meta or {}).get("platform", "any")
    if plat == "linux":
        return IS_LINUX
    if plat == "windows":
        return IS_WIN
    return True


def _safe_name(name: str) -> str:
    out = re.sub(r"[^A-Za-z0-9_.-]+", "_", name).strip("_")
    return out[:80] or "item"


# ---------------------------------------------------------------------------
# 豁免文件
# ---------------------------------------------------------------------------
def load_exemptions(path: str) -> None:
    global EXEMPTIONS, EXEMPTIONS_BY_GROUP, EXEMPTION_ERRORS, EXEMPTION_WARNINGS
    EXEMPTIONS = []
    EXEMPTIONS_BY_GROUP = {}
    EXEMPTION_ERRORS = []
    EXEMPTION_WARNINGS = []
    if not path:
        return
    try:
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
    except (OSError, ValueError) as exc:
        EXEMPTION_ERRORS.append(f"无法读取豁免文件 {path}: {exc}")
        return
    entries = doc.get("exemptions") if isinstance(doc, dict) else doc
    if not isinstance(entries, list):
        EXEMPTION_ERRORS.append("豁免文件必须是列表或 {\"exemptions\": [...]}")
        return
    today = datetime.datetime.now(datetime.timezone.utc).date()
    seen: set[str] = set()
    for i, e in enumerate(entries):
        tag = f"exemptions[{i}]"
        if not isinstance(e, dict):
            EXEMPTION_ERRORS.append(f"{tag}: 必须是对象")
            continue
        group = e.get("group")
        if not isinstance(group, str) or group not in SUITES:
            EXEMPTION_ERRORS.append(f"{tag}: 未知分组 {group!r}（可用：{', '.join(sorted(SUITES))}）")
            continue
        if group == "wire":
            EXEMPTION_ERRORS.append(f"{tag}: wire 对拍分歧/未运行不可豁免（三侧 runner 必须齐全）")
            continue
        if group in seen:
            EXEMPTION_ERRORS.append(f"{tag}: 分组 {group} 重复豁免")
            continue
        seen.add(group)
        missing = [k for k in ("owner", "ticket", "expires") if not isinstance(e.get(k), str) or not e.get(k).strip()]
        if missing:
            EXEMPTION_ERRORS.append(f"{tag}（{group}）: 缺少字段 {', '.join(missing)}（owner/ticket/expires 必填）")
            continue
        exp_raw = e["expires"].strip()
        try:
            exp = datetime.date.fromisoformat(exp_raw)
        except ValueError:
            EXEMPTION_ERRORS.append(f"{tag}（{group}）: expires={exp_raw!r} 不是 YYYY-MM-DD")
            continue
        if exp < today:
            EXEMPTION_ERRORS.append(f"{tag}（{group}）: 豁免已于 {exp_raw} 过期（今天 {today.isoformat()}）")
            continue
        if not _group_required(group):
            EXEMPTION_WARNINGS.append(f"{tag}（{group}）: 该组不是当前平台必测组，豁免无效但无害")
            continue
        if exp > today + datetime.timedelta(days=180):
            EXEMPTION_WARNINGS.append(f"{tag}（{group}）: 有效期超过 180 天，请确认排期")
        EXEMPTIONS.append({
            "group": group, "owner": e["owner"].strip(), "ticket": e["ticket"].strip(),
            "expires": exp_raw, "reason": str(e.get("reason", "")).strip(),
            "items": e.get("items") if isinstance(e.get("items"), list) else [],
        })
        EXEMPTIONS_BY_GROUP[group] = EXEMPTIONS[-1]


# ---------------------------------------------------------------------------
# 版本 / 工具链 / 制品指纹
# ---------------------------------------------------------------------------
def _first_version_from_file(path: str, pattern: str) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return ""
    m = re.search(pattern, text)
    return m.group(1) if m else ""


def _sha256_file(path: str) -> str:
    try:
        h = hashlib.sha256()
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        return h.hexdigest()
    except OSError:
        return ""


def collect_versions(r: Runner) -> dict:
    """采集三侧 SDK 版本、协议版本常量、工具链版本、构建号/制品指纹。

    取不到的值写 "blocked:<原因>"，不猜测。
    """
    info: dict = {
        "platform": platform.platform(),
        "system": platform.system(),
        "release": platform.release(),
        "machine": platform.machine(),
        "python": platform.python_version(),
        "captured_at": _utc_now(),
        "sides": {},
        "tools": {},
        "gates": {},
    }

    # --- C++ ---
    cpp: dict = {"source_dir": TYKE_CPP, "artifacts": CPP_ARTIFACTS,
                 "build_dir": r.cpp_build, "source_available": _have_cpp_source()}
    if _have_cpp_source():
        cpp["sdk_version"] = _first_version_from_file(
            os.path.join(TYKE_CPP, "CMakeLists.txt"), r"project\s*\(\s*tyke-cpp\s+VERSION\s+([0-9.]+)")
        proto = _first_version_from_file(
            os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "tyke_def.h"),
            r"kProtocolVersion\s*=\s*(\d+)")
        cpp["protocol_version"] = int(proto) if proto.isdigit() else "blocked:源码中未找到 kProtocolVersion"
        compiler_file = os.path.join(r.cpp_build, "CMakeFiles",
                                     "3.31.6", "CMakeCXXCompiler.cmake")
        cxx_ver = ""
        if not os.path.isfile(compiler_file):
            base = os.path.join(r.cpp_build, "CMakeFiles")
            if os.path.isdir(base):
                for d in sorted(os.listdir(base)):
                    cand = os.path.join(base, d, "CMakeCXXCompiler.cmake")
                    if os.path.isfile(cand):
                        compiler_file = cand
                        break
        if os.path.isfile(compiler_file):
            cxx_ver = _first_version_from_file(compiler_file, r'CMAKE_CXX_COMPILER_VERSION\s+"([^"]+)"')
            cxx_id = _first_version_from_file(compiler_file, r'set\(CMAKE_CXX_COMPILER_ID\s+"?([^"\s)]+)"?\)')
            if cxx_id:
                cpp["compiler"] = f"{cxx_id} {cxx_ver}".strip()
        if "compiler" not in cpp:
            cpp["compiler"] = _run_text(["c++", "--version"]) or "blocked:未找到 C++ 编译器版本"
        cmake_cache = os.path.join(r.cpp_build, "CMakeCache.txt")
        if os.path.isfile(cmake_cache):
            gen = _first_version_from_file(cmake_cache, r"CMAKE_GENERATOR:INTERNAL=(.+)")
            if gen:
                cpp["generator"] = gen.strip()
    else:
        cpp["sdk_version"] = "blocked:仅提供产物路径，无法读取源码版本"
        cpp["protocol_version"] = "blocked:仅提供产物路径"
        cpp["compiler"] = "blocked:仅提供产物路径"
    cpp_runners = {}
    for name, sub in (("wire_runner", "tests"), ("echo_server", "examples"), ("echo_client", "examples")):
        exe = cpp_exe(r.cpp_build, "tyke_wire_runner" if name == "wire_runner" else "tyke_" + name, sub)
        if exe:
            cpp_runners[name] = {"path": exe, "sha256": _sha256_file(exe), "size": os.path.getsize(exe)}
    cpp["artifacts_found"] = cpp_runners
    info["sides"]["cpp"] = cpp

    # --- Go ---
    go: dict = {"source_dir": TYKE_GO, "artifacts": GO_ARTIFACTS, "source_available": _have_go_source()}
    go["tool_version"] = _run_text([r.go_bin, "version"]) or "blocked:go 不可用"
    if _have_go_source():
        go["sdk_version"] = os.environ.get("TYKE_GO_SDK_VERSION", "1.0.0 (build.py 默认注入；未注入时裸构建显示 dev)")
        proto = _first_version_from_file(os.path.join(TYKE_GO, "common", "tyke_def.go"),
                                         r"ProtocolVersion\s*=\s*(\d+)")
        go["protocol_version"] = int(proto) if proto.isdigit() else "blocked:源码中未找到 ProtocolVersion"
    else:
        go["sdk_version"] = "blocked:仅提供产物路径，无法读取源码版本"
        go["protocol_version"] = "blocked:仅提供产物路径"
    go_bins = {}
    for pkg in ("./cmd/wire_runner", "./examples/echo_server", "./examples/echo_client"):
        try:
            path = go_tool(r, pkg)
            go_bins[os.path.basename(pkg)] = {"path": path, "sha256": _sha256_file(path),
                                              "size": os.path.getsize(path)}
        except RuntimeError:
            pass
    go["artifacts_found"] = go_bins
    info["sides"]["go"] = go

    # --- Rust ---
    rust: dict = {"source_dir": TYKE_RUST, "artifacts": RUST_ARTIFACTS, "source_available": _have_rust_source()}
    rust["cargo"] = _run_text(["cargo", "--version"]) or "blocked:cargo 不可用"
    rust["rustc"] = _run_text(["rustc", "--version"]) or "blocked:rustc 不可用"
    rust["rustfmt"] = _run_text(["rustfmt", "--version"]) or "blocked:rustfmt 不可用"
    if _have_rust_source():
        ws = os.path.join(TYKE_RUST, "Cargo.toml")
        rust["sdk_version"] = _first_version_from_file(ws, r'(?m)^version\s*=\s*"([^"]+)"') or "blocked"
        rust["rust_version_msrv"] = _first_version_from_file(ws, r'rust-version\s*=\s*"([^"]+)"') or "blocked"
        proto = _first_version_from_file(os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs"),
                                         r"PROTOCOL_VERSION:\s*u32\s*=\s*(\d+)")
        rust["protocol_version"] = int(proto) if proto.isdigit() else "blocked:源码中未找到 PROTOCOL_VERSION"
    else:
        rust["sdk_version"] = "blocked:仅提供产物路径，无法读取源码版本"
        rust["protocol_version"] = "blocked:仅提供产物路径"
    rust_bins = {}
    for name in ("wire_runner", "semantic_runner", "echo_server", "echo_client", "fuzz_smoke"):
        try:
            path = rust_example(name)
            rust_bins[name] = {"path": path, "sha256": _sha256_file(path),
                               "size": os.path.getsize(path)}
        except RuntimeError:
            pass
    rust["artifacts_found"] = rust_bins
    info["sides"]["rust"] = rust

    # --- 工具链 ---
    tools = {
        "cmake": _run_text(["cmake", "--version"]),
        "ctest": _run_text(["ctest", "--version"]),
        "gcc": _run_text(["gcc", "--version"]),
        "g++": _run_text(["g++", "--version"]),
        "clang-format": _run_text(["clang-format", "--version"]),
        "clang-tidy": _run_text(["clang-tidy", "--version"]),
    }
    for k, v in tools.items():
        info["tools"][k] = v or "blocked:未安装"
    wire_report_file = ""
    if REPORT_DIR:
        wire_report_file = os.path.join(REPORT_DIR, "wire_report.json")
    elif WIRE_REPORT_PATH:
        wire_report_file = WIRE_REPORT_PATH
    semantic_report_file = ""
    if REPORT_DIR:
        semantic_report_file = os.path.join(REPORT_DIR, "semantic_report.json")
    elif WIRE_SEMANTIC_REPORT_PATH:
        semantic_report_file = WIRE_SEMANTIC_REPORT_PATH
    info["gates"] = {
        "wire_report": wire_report_file if wire_report_file and os.path.isfile(wire_report_file)
        else "blocked:未生成",
        "semantic_report": semantic_report_file
        if semantic_report_file and os.path.isfile(semantic_report_file) else "blocked:未生成",
        "arch_guard": os.path.isfile(os.path.join(TYKE_CPP, "tests", "arch_guard.py")
                                     if _have_cpp_source() else
                                     os.path.join(ROOT, "arch_guard.py")),
    }
    if wire_report_file and os.path.isfile(wire_report_file):
        info["gates"]["wire_report_ok"] = bool(WIRE_REPORT.get("ok")) if WIRE_REPORT else None
    if semantic_report_file and os.path.isfile(semantic_report_file):
        info["gates"]["semantic_report_ok"] = (bool(WIRE_SEMANTIC_REPORT.get("ok"))
                                               if WIRE_SEMANTIC_REPORT else None)
    return info


# ---------------------------------------------------------------------------
# 报告输出
# ---------------------------------------------------------------------------
def _write_reports(r: Runner, selected: list[str], elapsed: float, decision: dict) -> str:
    if not REPORT_DIR:
        return ""
    os.makedirs(REPORT_DIR, exist_ok=True)
    logs_dir = os.path.join(REPORT_DIR, "logs")
    os.makedirs(logs_dir, exist_ok=True)

    items_out = []
    for it in r.items:
        entry = {k: v for k, v in it.items() if k != "full_detail"}
        full = it.get("full_detail") or ""
        if full:
            fname = f"{it['group'] or 'misc'}_{_safe_name(it['name'])}_{_sha256_file_text(full)[:8]}.log"
            with open(os.path.join(logs_dir, fname), "w", encoding="utf-8") as f:
                f.write(full)
            entry["log_file"] = f"logs/{fname}"
        items_out.append(entry)

    def _items_with(status: str) -> list[dict]:
        return [{"group": i["group"], "name": i["name"], "reason": i["reason"]}
                for i in r.items if i["status"] == status]

    report = {
        "tool": "tyke-cpp/tests/run_all.py",
        "schema": 1,
        "strict": STRICT,
        "joint": JOINT,
        "candidate": CANDIDATE,
        "platform": platform.platform(),
        "started_at": RUNTIME_INFO.get("started_at", ""),
        "finished_at": _utc_now(),
        "elapsed_seconds": round(elapsed, 1),
        "selected_groups": selected,
        "sides": {
            "cpp": {"dir": TYKE_CPP, "build": r.cpp_build, "artifacts": CPP_ARTIFACTS},
            "go": {"dir": TYKE_GO, "artifacts": GO_ARTIFACTS},
            "rust": {"dir": TYKE_RUST, "artifacts": RUST_ARTIFACTS},
        },
        "versions": RUNTIME_INFO.get("versions", {}),
        "test_counts": TEST_COUNTS,
        "summary": {
            "passed_items": r.passed,
            "failed_items": len(r.failed),
            "failed": list(r.failed),
            "required_not_run": decision.get("required_not_run", []),
            "optional_skipped": _items_with("optional_skipped"),
            "blocked": _items_with("blocked"),
            "not_applicable": _items_with("not_applicable"),
            "exemptions_applied": decision.get("exempted", []),
            "exemption_errors": EXEMPTION_ERRORS,
            "exemption_warnings": EXEMPTION_WARNINGS,
            "removed_required": REMOVED_REQUIRED,
            "groups": decision.get("groups", {}),
            "group_seen": {k: v for k, v in r.group_seen.items() if k in selected},
        },
        "wire": {
            "report_path": WIRE_REPORT_PATH,
            "ok": WIRE_REPORT.get("ok") if isinstance(WIRE_REPORT, dict) else None,
            "case_count": WIRE_REPORT.get("case_count") if isinstance(WIRE_REPORT, dict) else None,
            "passed": WIRE_REPORT.get("passed") if isinstance(WIRE_REPORT, dict) else None,
            "failed": WIRE_REPORT.get("failed") if isinstance(WIRE_REPORT, dict) else None,
            "runners": WIRE_REPORT.get("runners") if isinstance(WIRE_REPORT, dict) else None,
            "known_divergences": WIRE_REPORT.get("known_divergences") if isinstance(WIRE_REPORT, dict) else None,
            "agreements_only": WIRE_REPORT.get("agreements_only") if isinstance(WIRE_REPORT, dict) else None,
        },
        "wire_semantic": {
            "report_path": WIRE_SEMANTIC_REPORT_PATH,
            "ok": WIRE_SEMANTIC_REPORT.get("ok") if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
            "case_count": WIRE_SEMANTIC_REPORT.get("case_count")
            if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
            "passed": WIRE_SEMANTIC_REPORT.get("passed")
            if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
            "failed": WIRE_SEMANTIC_REPORT.get("failed")
            if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
            "runners": WIRE_SEMANTIC_REPORT.get("runners")
            if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
            "pair_coverage": WIRE_SEMANTIC_REPORT.get("pair_coverage")
            if isinstance(WIRE_SEMANTIC_REPORT, dict) else None,
        },
        "matrix": MATRIX_RESULTS,
        "backend_proofs": BACKEND_PROOFS,
        "perf_baseline": PERF_BASELINE,
        "exemptions_file": EXEMPTIONS_PATH,
        "exemptions_effective": EXEMPTIONS,
        "ok": decision.get("ok", False),
        "exit_code": decision.get("exit_code", 1),
        "items": items_out,
    }
    with open(os.path.join(REPORT_DIR, "report.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)

    # Markdown 摘要（便于贴进发布单/验收单）
    md: list[str] = []
    md.append(f"# Tyke 联合验收报告（{'严格模式' if STRICT else '本地模式'}{' / 联合' if JOINT else ''}）")
    md.append("")
    md.append(f"- 时间：{report['started_at']} → {report['finished_at']}（{report['elapsed_seconds']}s）")
    md.append(f"- 平台：{report['platform']}")
    md.append(f"- 结论：`{'PASS' if report['ok'] else 'FAIL'}`（退出码 {report['exit_code']}）")
    md.append(f"- 分组：{', '.join(selected)}")
    md.append(f"- 候选：{CANDIDATE or '全部三侧（本地源码）'}")
    md.append("")
    md.append("## 版本与工具链")
    md.append("")
    md.append("| 侧 | SDK 版本 | 协议版本 | 编译器/工具链 | 源码可用 |")
    md.append("|---|---|---|---|---|")
    for side in ("cpp", "go", "rust"):
        d = report["versions"].get("sides", {}).get(side, {})
        tool = d.get("compiler") or d.get("tool_version") or ""
        if side == "go":
            tool = f"go {d.get('tool_version', '')}"
        if side == "rust":
            tool = f"{d.get('cargo', '')}; {d.get('rustc', '')}"
        md.append(f"| {side} | {d.get('sdk_version', '')} | {d.get('protocol_version', '')} | "
                  f"{tool} | {d.get('source_available')} |")
    md.append("")
    md.append("工具：" + "；".join(f"{k}={v}" for k, v in report["versions"].get("tools", {}).items()))
    md.append("")
    md.append("## 结果汇总")
    md.append("")
    md.append(f"- 通过项：{r.passed}")
    md.append(f"- 失败项：{len(r.failed)}")
    md.append(f"- 必测未运行：{len(decision.get('required_not_run', []))}")
    md.append(f"- 可选跳过：{len(report['summary']['optional_skipped'])}")
    md.append(f"- blocked：{len(report['summary']['blocked'])}")
    md.append(f"- 不适用：{len(report['summary']['not_applicable'])}")
    md.append(f"- 有效豁免：{len(decision.get('exempted', []))}")
    md.append(f"- 豁免错误：{len(EXEMPTION_ERRORS)}")
    md.append("")
    if r.failed:
        md.append("### 失败")
        md.append("")
        for name in r.failed:
            md.append(f"- {name}")
        md.append("")
    if decision.get("required_not_run"):
        md.append("### 必测未运行")
        md.append("")
        for item in decision["required_not_run"]:
            md.append(f"- [{item['group']}] {item['name']} — {item.get('reason', '')}")
        md.append("")
    if report["summary"]["blocked"]:
        md.append("### blocked（环境/平台限制，未验证）")
        md.append("")
        for item in report["summary"]["blocked"]:
            md.append(f"- [{item['group']}] {item['name']} — {item['reason']}")
        md.append("")
    if report["summary"]["optional_skipped"]:
        md.append("### 可选跳过")
        md.append("")
        for item in report["summary"]["optional_skipped"]:
            md.append(f"- [{item['group']}] {item['name']} — {item['reason']}")
        md.append("")
    md.append("## 分组")
    md.append("")
    md.append("| 分组 | 状态 | 通过 | 失败 | 必测未运行 | 可选跳过 | blocked | 不适用 |")
    md.append("|---|---|---|---|---|---|---|---|")
    for g in selected:
        gs = decision.get("groups", {}).get(g, {})
        md.append(f"| {g} | {gs.get('status', '')} | {gs.get('pass', 0)} | {gs.get('fail', 0)} | "
                  f"{gs.get('not_run', 0)} | {gs.get('optional_skipped', 0)} | {gs.get('blocked', 0)} | "
                  f"{gs.get('not_applicable', 0)} |")
    md.append("")
    md.append("## 协议对拍")
    md.append("")
    w = report["wire"]
    md.append(f"- 报告：{w.get('report_path') or '(未生成)'}")
    md.append(f"- ok={w.get('ok')} cases={w.get('case_count')} passed={w.get('passed')} "
              f"failed={w.get('failed')}")
    md.append(f"- runners={w.get('runners')}")
    md.append("")
    ws = report["wire_semantic"]
    md.append("### 语义对拍（encode/decode/re-encode 往返与互为收发方）")
    md.append("")
    md.append(f"- 报告：{ws.get('report_path') or '(未生成)'}")
    md.append(f"- ok={ws.get('ok')} cases={ws.get('case_count')} passed={ws.get('passed')} "
              f"failed={ws.get('failed')}")
    md.append(f"- runners={ws.get('runners')}")
    md.append(f"- pair_coverage={ws.get('pair_coverage')}")
    md.append("")
    md.append("## 三侧矩阵")
    md.append("")
    md.append("| 平台 | 传输 | 服务端 | 客户端 | 结果 |")
    md.append("|---|---|---|---|---|")
    for m in MATRIX_RESULTS:
        md.append(f"| {m.get('platform')} | {m.get('transport')} | {m.get('server')} | "
                  f"{m.get('client')} | {'PASS' if m.get('ok') else 'FAIL'} |")
    md.append("")
    md.append("## 后端实例证明")
    md.append("")
    if BACKEND_PROOFS:
        for k, p in sorted(BACKEND_PROOFS.items()):
            md.append(f"- `{k}`：verified={p.get('verified')} server_line={p.get('server_transport_line', '')!r} "
                      f"socket_exists={p.get('socket_exists')} raw_connect={p.get('raw_afunix_connect')} "
                      f"pipe={p.get('named_pipe_present')}")
    else:
        md.append("（本平台无 Windows 后端证明项）")
    md.append("")
    md.append("## 性能基线")
    md.append("")
    md.append("```json")
    md.append(json.dumps(PERF_BASELINE, ensure_ascii=False, indent=2))
    md.append("```")
    md.append("")
    md.append("## 逐项结果")
    md.append("")
    md.append("| 分组 | 用例 | 状态 | 日志 |")
    md.append("|---|---|---|---|")
    for it in items_out:
        md.append(f"| {it['group']} | {it['name']} | {it['status']} | {it.get('log_file', '')} |")
    md.append("")
    with open(os.path.join(REPORT_DIR, "report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(md) + "\n")

    # 独立 JSON 便于自动化消费
    with open(os.path.join(REPORT_DIR, "versions.json"), "w", encoding="utf-8") as f:
        json.dump(RUNTIME_INFO.get("versions", {}), f, ensure_ascii=False, indent=2)
    with open(os.path.join(REPORT_DIR, "backend_proofs.json"), "w", encoding="utf-8") as f:
        json.dump(BACKEND_PROOFS, f, ensure_ascii=False, indent=2)
    with open(os.path.join(REPORT_DIR, "perf_baseline.json"), "w", encoding="utf-8") as f:
        json.dump(PERF_BASELINE, f, ensure_ascii=False, indent=2)
    if WIRE_REPORT:
        with open(os.path.join(REPORT_DIR, "wire_summary.json"), "w", encoding="utf-8") as f:
            json.dump(WIRE_REPORT, f, ensure_ascii=False, indent=2)
    if WIRE_SEMANTIC_REPORT:
        with open(os.path.join(REPORT_DIR, "semantic_summary.json"), "w", encoding="utf-8") as f:
            json.dump(WIRE_SEMANTIC_REPORT, f, ensure_ascii=False, indent=2)
    return os.path.join(REPORT_DIR, "report.json")


def _sha256_file_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8", "replace")).hexdigest()


# ---------------------------------------------------------------------------
# 判定：把逐项状态映射为 通过/失败/必测未运行/可选跳过/blocked/不适用
# ---------------------------------------------------------------------------
def evaluate(r: Runner, selected: list[str]) -> dict:
    groups: dict[str, dict] = {}
    for g in selected:
        items = [it for it in r.items if it["group"] == g]
        counts = {k: 0 for k in ("pass", "fail", "not_run", "optional_skipped", "blocked", "not_applicable")}
        for it in items:
            st = it["status"]
            if st == "skipped":  # 兼容旧记录
                st = "not_run"
            if st not in counts:
                continue
            counts[st] += 1
        if not _group_applicable(g):
            status = "not_applicable"
        elif not items:
            status = "required_not_run" if _group_required(g) else "not_selected_or_empty"
        elif counts["fail"]:
            status = "failed"
        elif counts["not_run"]:
            status = "required_not_run"
        elif counts["blocked"] and not counts["pass"]:
            # 必测组只有 blocked（环境/平台无法验证）：严格口径视为未运行（可解释、可豁免但不可静默通过）。
            status = "required_not_run" if _group_required(g) else "blocked"
        elif counts["pass"]:
            status = "passed"
        elif counts["optional_skipped"]:
            status = "optional_skipped"
        elif counts["not_applicable"]:
            status = "not_applicable"
        else:
            status = "required_not_run" if _group_required(g) else "empty"
        groups[g] = {"status": status, "required": _group_required(g), "items": len(items), **counts}

    required_not_run: list[dict] = []
    # 1) 必测组未被选择（严格模式）
    for g in sorted(SUITES):
        if not _group_required(g) or g in selected:
            continue
        if not _group_applicable(g):
            continue
        if STRICT or JOINT:
            required_not_run.append({"group": g, "name": f"分组 {g}", "reason": "严格/联合验收必须运行该必测组（未包含在 --only 中）"})
    # 2) 已运行的必测组：未运行项 / 空组 / 缺失驱动脚本 / 缺失 runner
    for g in selected:
        if not _group_required(g) or not _group_applicable(g):
            continue
        gs = groups[g]
        if gs["status"] == "required_not_run":
            if gs["items"] == 0:
                required_not_run.append({"group": g, "name": f"分组 {g}", "reason": "套件没有产生任何结果项（疑似被移除或提前返回）"})
            for it in r.items:
                if it["group"] == g and it["status"] in ("not_run", "skipped", "blocked"):
                    if gs["pass"] == 0 or it["status"] == "not_run":
                        reason = it["reason"] or "未运行"
                        if it["status"] == "blocked":
                            reason = "blocked（未验证）: " + reason
                        required_not_run.append({"group": g, "name": it["name"], "reason": reason})
        # 豁免项里点名 items 时仍可细粒度保留其它未运行项，这里按组豁免统一覆盖。
        # 组内 blocked + 有 pass 的情况视为已验证（blocked 项在报告中显式可见）。

    # 3) 驱动脚本 / runner 被移除
    removed: list[str] = []
    for script, group in REQUIRED_RUNNERS.items():
        if not _group_required(group):
            continue
        base = os.path.join(TYKE_CPP, "tests", script) if _have_cpp_source() else os.path.join(ROOT, script)
        if not os.path.isfile(base):
            removed.append(f"缺少驱动脚本 {script}（组 {group}）")
            required_not_run.append({"group": group, "name": script,
                                     "reason": f"必测 runner 脚本不存在：{base}"})
    # 必测组对应的 suite 函数是否还在
    for g in sorted(SUITES):
        if _group_required(g) and g not in SUITES:
            removed.append(f"缺少必测组 {g}")
            required_not_run.append({"group": g, "name": g, "reason": "SUITES 中缺少该必测组"})
    REMOVED_REQUIRED[:] = removed

    # 4) 应用豁免（只作用于必测组 required_not_run，不覆盖失败/分歧/wire）
    exempted: list[dict] = []
    remaining: list[dict] = []
    if STRICT or JOINT:
        for item in required_not_run:
            ex = EXEMPTIONS_BY_GROUP.get(item["group"])
            if ex:
                item2 = dict(item)
                item2["exemption"] = {k: ex[k] for k in ("owner", "ticket", "expires", "reason")}
                exempted.append(item2)
            else:
                remaining.append(item)
    else:
        remaining = required_not_run

    wire_fail = False
    if (STRICT or JOINT) and WIRE_REPORT:
        wire_fail = not bool(WIRE_REPORT.get("ok")) or bool(WIRE_REPORT.get("known_divergences")) or bool(WIRE_REPORT.get("agreements_only"))
    elif (STRICT or JOINT) and not WIRE_REPORT:
        # wire 没生成报告（例如组未跑或 runner 缺失）
        wire_fail = any(g == "wire" for g in selected)
    if (STRICT or JOINT) and any(g == "wire" for g in selected):
        if not WIRE_SEMANTIC_REPORT:
            wire_fail = True
        else:
            sem_pairs = set(WIRE_SEMANTIC_REPORT.get("pair_coverage") or [])
            need_pairs = {f"{a}-{b}" for a, b in (("cpp", "go"), ("cpp", "rust"), ("go", "rust"))}
            if (not bool(WIRE_SEMANTIC_REPORT.get("ok"))
                    or bool(WIRE_SEMANTIC_REPORT.get("failed"))
                    or len(WIRE_SEMANTIC_REPORT.get("runners", {})) != 3
                    or not WIRE_SEMANTIC_REPORT.get("case_count")
                    or not need_pairs.issubset(sem_pairs)):
                wire_fail = True

    ok = not r.failed and not EXEMPTION_ERRORS and not removed and not wire_fail
    if STRICT or JOINT:
        ok = ok and not remaining
    else:
        # 本地模式：保持既有语义（只有 failed 决定退出码），但把可选组空跑也报出来
        ok = not r.failed

    decision = {
        "groups": groups,
        "required_not_run": remaining,
        "exempted": exempted,
        "removed": removed,
        "wire_fail": wire_fail,
        "ok": ok,
        "exit_code": 0 if ok else 1,
    }
    return decision


def _split_side_dirs(args) -> None:
    """把 --cpp-dir/--go-dir/--rust-dir（及别名 --*-src）应用到全局路径。"""
    global TYKE_CPP, TYKE_GO, TYKE_RUST, PROTOCOL_MD
    global CPP_SOURCE_AVAILABLE, GO_SOURCE_AVAILABLE, RUST_SOURCE_AVAILABLE
    global CPP_ARTIFACTS, GO_ARTIFACTS, RUST_ARTIFACTS, CANDIDATE, LONG_SOAK_SECONDS, PERF_BASELINE_FILE, REPORT_DIR, EXEMPTIONS_PATH

    global ROOT
    if args.cpp_dir:
        TYKE_CPP = os.path.abspath(args.cpp_dir)
        # 驱动脚本（wire_driver.py/chaos_soak.py/arch_guard.py/win_afunix.py）优先
        # 取候选 C++ 目录自带的 tests/；候选源码树没有脚本时，回落到本驱动所在目录
        # （本工具所在仓库）。这样"只给候选源码目录"也能跑，且不会误用旧版脚本。
        cand_tests = os.path.join(TYKE_CPP, "tests")
        if os.path.isdir(cand_tests):
            ROOT = cand_tests
    if args.go_dir:
        TYKE_GO = os.path.abspath(args.go_dir)
    if args.rust_dir:
        TYKE_RUST = os.path.abspath(args.rust_dir)
    if args.protocol_md:
        PROTOCOL_MD = os.path.abspath(args.protocol_md)
    elif args.cpp_dir or args.go_dir or args.rust_dir:
        # 联合验收：协议规范优先取候选目录的公共父目录（候选源码树自带 PROTOCOL.md）；
        # 候选树未携带时回落到本仓库根目录的 PROTOCOL.md（仍缺则让 arch_guard 明确报错）。
        if os.environ.get("TYKE_PROTOCOL_MD"):
            PROTOCOL_MD = os.environ["TYKE_PROTOCOL_MD"]
        else:
            common = os.path.dirname(os.path.abspath(args.cpp_dir or args.go_dir or args.rust_dir))
            cand_md = os.path.join(common, "PROTOCOL.md")
            repo_md = os.path.join(REPO, "PROTOCOL.md")
            PROTOCOL_MD = cand_md if os.path.isfile(cand_md) else (repo_md if os.path.isfile(repo_md) else cand_md)

    CPP_ARTIFACTS = os.path.abspath(args.cpp_artifacts) if args.cpp_artifacts else ""
    GO_ARTIFACTS = os.path.abspath(args.go_artifacts) if args.go_artifacts else ""
    RUST_ARTIFACTS = os.path.abspath(args.rust_artifacts) if args.rust_artifacts else ""
    CANDIDATE = args.candidate or ""
    LONG_SOAK_SECONDS = int(args.long_soak_seconds)
    PERF_BASELINE_FILE = args.perf_baseline_file or ""
    EXEMPTIONS_PATH = args.exemptions or ""
    REPORT_DIR = os.path.abspath(args.report_dir) if args.report_dir else ""

    # 源码可用性：显式目录存在（且没有只给产物）才可做源码级门禁。
    CPP_SOURCE_AVAILABLE = bool(os.path.isfile(os.path.join(TYKE_CPP, "CMakeLists.txt")))
    GO_SOURCE_AVAILABLE = bool(os.path.isfile(os.path.join(TYKE_GO, "go.mod")))
    RUST_SOURCE_AVAILABLE = bool(os.path.isfile(os.path.join(TYKE_RUST, "Cargo.toml")))


def main() -> int:
    global STRICT, JOINT, RUNTIME_INFO, REPORT_DIR, PROTOCOL_MD
    # 输出被重定向到文件时，Windows 的 Python 默认按区域编码（GBK）写，
    # 中文日志在他处按 UTF-8 打开就是乱码。统一成 UTF-8。
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except Exception:  # noqa: BLE001
            pass

    parser = argparse.ArgumentParser(description="tyke 全量测试驱动器 / 内网联合验收入口")
    parser.add_argument("--only", choices=sorted(SUITES), action="append",
                        help="只跑指定套件（可重复）")
    parser.add_argument("--cpp-build", default="",
                        help="C++ 构建目录（默认 <cpp-dir>/build_test）")
    parser.add_argument("--go", default=shutil.which("go") or "go", help="go 可执行文件")
    parser.add_argument("--joint", action="store_true",
                        help="内网联合验收模式：接受三侧源码目录或产物路径，按严格口径判定并输出完整矩阵/版本")
    parser.add_argument("--strict", action="store_true",
                        help="严格/发布模式：必测未运行、移除 runner、wire 分歧、豁免无效均返回非零")
    parser.add_argument("--cpp-dir", "--cpp-src", dest="cpp_dir", default="",
                        help="C++ 源码目录（联合验收）")
    parser.add_argument("--go-dir", "--go-src", dest="go_dir", default="",
                        help="Go 源码目录（联合验收）")
    parser.add_argument("--rust-dir", "--rust-src", dest="rust_dir", default="",
                        help="Rust 源码目录（联合验收）")
    parser.add_argument("--cpp-artifacts", default="",
                        help="C++ 产物路径（可执行文件或构建产物目录）")
    parser.add_argument("--go-artifacts", default="",
                        help="Go 产物路径（目录：包含 wire_runner/echo_server/echo_client 等）")
    parser.add_argument("--rust-artifacts", default="",
                        help="Rust 产物路径（目录：包含 wire_runner/echo_server/echo_client 等）")
    parser.add_argument("--candidate", default="",
                        help="候选侧标识（如 cpp/go/rust 或版本字符串；缺省为三侧本地源码）")
    parser.add_argument("--protocol-md", default="", help="PROTOCOL.md 路径（arch_guard 用）")
    parser.add_argument("--report-dir", default="",
                        help="输出 report.json / report.md / 日志 / wire 报告 / 后端证明")
    parser.add_argument("--exemptions", default="", help="豁免 JSON（仅严格/联合模式生效）")
    parser.add_argument("--long-soak-seconds", type=int, default=600,
                        help="soak-long 时长（秒，默认 600）")
    parser.add_argument("--perf-baseline-file", default="",
                        help="性能基线 JSON（与本次实测比较，低于 baseline*min_ratio 判失败）")
    parser.add_argument("--fuzz-iterations", type=int, default=2048, help="保留参数（fuzz smoke）")
    args = parser.parse_args()

    STRICT = bool(args.strict)
    JOINT = bool(args.joint)
    _split_side_dirs(args)

    if not args.cpp_build:
        if CPP_ARTIFACTS and not _have_cpp_source():
            args.cpp_build = CPP_ARTIFACTS
        else:
            args.cpp_build = os.path.join(TYKE_CPP, "build_test")
        # 若仍不存在而 --cpp-artifacts 存在，则用产物路径
        if not os.path.isdir(args.cpp_build) and CPP_ARTIFACTS:
            args.cpp_build = CPP_ARTIFACTS

    if EXEMPTIONS_PATH:
        load_exemptions(EXEMPTIONS_PATH)

    selected = args.only if args.only else list(SUITES)
    if not args.only:
        # 默认顺序：先跑静态检查（最快、失败时能立刻定位结构问题），再跑各实现。
        selected = ["arch"] + [k for k in SUITES if k != "arch"]
    elif JOINT or STRICT:
        # 严格/联合模式下显式 --only 也允许，但未选择的必测组会在判定里记为必测未运行。
        pass

    r = Runner(args.cpp_build, args.go)

    print(f"仓库: {REPO}")
    print(f"C++ 源码: {TYKE_CPP}（可用={_have_cpp_source()}） 构建/产物: {r.cpp_build}")
    print(f"Go 源码: {TYKE_GO}（可用={_have_go_source()}） 产物: {GO_ARTIFACTS or '(源码构建)'}")
    print(f"Rust 源码: {TYKE_RUST}（可用={_have_rust_source()}） 产物: {RUST_ARTIFACTS or '(源码构建)'}")
    print(f"Go: {r.go_bin}")
    print(f"平台: {platform.system()} {platform.release()}")
    print(f"套件: {', '.join(selected)}")
    print(f"模式: {'严格' if STRICT else '本地'}{' / 联合验收' if JOINT else ''}")
    if EXEMPTIONS_PATH:
        print(f"豁免文件: {EXEMPTIONS_PATH}（有效 {len(EXEMPTIONS)} 条，错误 {len(EXEMPTION_ERRORS)} 条）")
    if REPORT_DIR:
        print(f"报告目录: {REPORT_DIR}")

    RUNTIME_INFO["started_at"] = _utc_now()
    started = time.time()
    for key in selected:
        r.enter_group(key)
        for suite in SUITES[key]:
            try:
                suite(r)
            except Exception as exc:  # noqa: BLE001
                r.report(f"{suite.__name__} 异常", False, repr(exc))

    elapsed = time.time() - started
    # 版本/工具链采集必须在 wire runner 与示例构建之后（此时产物指纹可算）。
    # 本地单套件调试不强制构建其它语言的产物；严格/联合或输出报告时全量采集。
    if REPORT_DIR or strict_or_joint():
        try:
            RUNTIME_INFO["versions"] = collect_versions(r)
        except Exception as exc:  # noqa: BLE001
            RUNTIME_INFO["versions"] = {"error": f"版本采集异常：{exc!r}"}
    else:
        RUNTIME_INFO["versions"] = {"platform": platform.platform(), "python": platform.python_version()}
    decision = evaluate(r, selected)
    report_path = ""
    try:
        report_path = _write_reports(r, selected, elapsed, decision)
    except Exception as exc:  # noqa: BLE001
        print(f"!! 写出报告失败：{exc!r}")
        decision["ok"] = False
        decision["exit_code"] = 1

    print()
    print("=" * 78)
    print(f"  结果：通过 {r.passed}，失败 {len(r.failed)}，跳过 {len(r.skipped)}，"
          f"blocked {len(r.blocked_list)}，耗时 {elapsed:.1f}s")
    if r.failed:
        for name in r.failed:
            print(f"    失败: {name}")
    if r.skipped:
        for name, reason in r.skipped:
            print(f"    跳过: {name} — {reason}")
    if r.blocked_list:
        for name, reason in r.blocked_list:
            print(f"    blocked: {name} — {reason}")
    if STRICT or JOINT:
        print(f"  严格判定：必测未运行 {len(decision['required_not_run'])}，"
              f"有效豁免 {len(decision['exempted'])}，"
              f"豁免错误 {len(EXEMPTION_ERRORS)}，"
              f"移除必测 runner {len(REMOVED_REQUIRED)}，"
              f"wire 分歧/未通过 {decision['wire_fail']}")
        for item in decision["required_not_run"]:
            print(f"    必测未运行: [{item['group']}] {item['name']} — {item.get('reason', '')}")
        for item in decision["exempted"]:
            ex = item.get("exemption", {})
            print(f"    豁免: [{item['group']}] {item['name']} — {ex.get('ticket')} / "
                  f"{ex.get('owner')} / 到期 {ex.get('expires')}")
        for err in EXEMPTION_ERRORS:
            print(f"    豁免无效: {err}")
        for w in EXEMPTION_WARNINGS:
            print(f"    豁免提醒: {w}")
        for rem in REMOVED_REQUIRED:
            print(f"    移除必测: {rem}")
        print(f"  结论：{'PASS' if decision['ok'] else 'FAIL'}（退出码 {decision['exit_code']}）")
    if report_path:
        print(f"  报告: {report_path}（同目录 report.md / logs/ / wire_report.json / semantic_report.json / backend_proofs.json）")
    print("=" * 78)

    # 后台进程日志是排查用的临时产物，正常退出后清理。
    shutil.rmtree(_BG_LOG_DIR, ignore_errors=True)
    return int(decision["exit_code"])


if __name__ == "__main__":
    sys.exit(main())
