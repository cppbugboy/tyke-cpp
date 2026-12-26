#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""clang-tidy 静态检查驱动（C++ 侧质量门禁）。

为什么需要单独一个脚本，而不是让 ctest 或 CMake 跑 clang-tidy：

- 本仓库的 Windows 默认生成器是多配置的 Visual Studio，不会产出
  `compile_commands.json`；而 clang-tidy 只认编译数据库或命令行 flags。
- 本仓库只依赖头文件形式的 third_party（spdlog / nlohmann），编译选项
  很少，可以稳定地"合成" flags 而不必为此切到 Ninja。

于是这里用合成的 flags 逐编译单元并行跑 clang-tidy，规则来自仓库根目录的
`.clang-tidy`（`--config-file` 显式指定，不依赖当前工作目录）。退出码：

    0  没有发现（或全部被 NOLINT 带理由屏蔽）
    1  有未处理的告警或编译错误
    2  找不到 clang-tidy（调用方据此跳过而不是判失败）
"""
from __future__ import annotations

import argparse
import concurrent.futures
import glob
import os
import platform
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
TYKE_CPP = os.path.dirname(ROOT)
SRC = os.path.join(TYKE_CPP, "tyke", "src")
CONFIG = os.path.join(TYKE_CPP, ".clang-tidy")

IS_WIN = platform.system() == "Windows"


def find_tool(name: str, env_key: str) -> str:
    """按"环境变量 → PATH → Visual Studio / 发行版自带 LLVM"的顺序找工具。"""
    if os.environ.get(env_key):
        return os.environ[env_key]
    found = shutil.which(name)
    if found:
        return found
    exe = name + ".exe" if IS_WIN else name
    patterns = [
        "C:/Program Files/Microsoft Visual Studio/*/*/VC/Tools/Llvm/x64/bin/" + exe,
        "C:/Program Files (x86)/Microsoft Visual Studio/*/*/VC/Tools/Llvm/x64/bin/" + exe,
        "/usr/lib/llvm-*/bin/" + exe,
    ]
    for pattern in patterns:
        hits = sorted(glob.glob(pattern))
        if hits:
            return hits[-1]
    return ""


def compile_flags() -> list[str]:
    """合成的编译 flags：与 tyke/CMakeLists.txt 里的编译期定义保持一致。"""
    flags = [
        "-std=c++17",
        "-DFMT_HEADER_ONLY",
        "-DTYKE_VERSION_MAJOR=1",
        "-DTYKE_VERSION_MINOR=1",
        "-DTYKE_VERSION_PATCH=0",
        "-I" + os.path.join(TYKE_CPP, "tyke", "include"),
        "-I" + os.path.join(TYKE_CPP, "third_party", "include"),
    ]
    if IS_WIN:
        # TYKE_BUILDING_DLL 只在 Windows 上把 TYKE_API 展开成 dllexport，
        # 缺了它头文件的告警集与真实构建不一致。
        flags += ["-D_WIN32_WINNT=0x0A00", "-DTYKE_BUILDING_DLL", "-fms-extensions"]
    return flags


def source_files() -> list[str]:
    files = []
    for dirpath, _dirnames, filenames in os.walk(SRC):
        for name in filenames:
            if name.endswith(".cpp"):
                files.append(os.path.join(dirpath, name).replace("\\", "/"))
    return sorted(files)


def tidy_one(tool: str, flags: list[str], path: str) -> tuple[str, str]:
    proc = subprocess.run(
        [tool, path, "--config-file=" + CONFIG, "--", *flags],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    return path, proc.stdout.decode("utf-8", "replace")


def main() -> int:
    parser = argparse.ArgumentParser(description="clang-tidy 门禁")
    parser.add_argument("--jobs", type=int, default=min(12, os.cpu_count() or 4))
    parser.add_argument("--show", type=int, default=40, help="最多打印多少条发现")
    args = parser.parse_args()

    tool = find_tool("clang-tidy", "TYKE_CLANG_TIDY")
    if not tool:
        print("clang-tidy not found (set TYKE_CLANG_TIDY or put it on PATH)")
        return 2
    if not os.path.isfile(CONFIG):
        print(f"missing config: {CONFIG}")
        return 1

    files = source_files()
    flags = compile_flags()
    print(f"clang-tidy: {tool}")
    print(f"编译单元: {len(files)}，并行度 {args.jobs}")

    findings: list[str] = []
    errors: list[str] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for _path, out in pool.map(lambda f: tidy_one(tool, flags, f), files):
            for line in out.splitlines():
                if "third_party" in line:
                    # third_party 是头文件依赖，不在本仓库的整改范围内。
                    continue
                if ": warning: " in line:
                    findings.append(line)
                elif ": error: " in line:
                    errors.append(line)

    for line in findings[: args.show]:
        print(line)
    for line in errors[: args.show]:
        print(line)
    if len(findings) > args.show or len(errors) > args.show:
        print(f"... ({len(findings)} findings, {len(errors)} errors in total)")

    print(f"结果: {len(findings)} findings, {len(errors)} errors")
    return 0 if not findings and not errors else 1


if __name__ == "__main__":
    sys.exit(main())
