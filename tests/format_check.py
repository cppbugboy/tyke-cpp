#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""clang-format 门禁（C++ 侧格式检查）。

只做检查（`--dry-run --Werror`），不修改文件；格式化本身用
`clang-format -i <files>`。规则来自仓库根目录的 `.clang-format`。

退出码：0 = 全部符合；1 = 有文件需要格式化；2 = 找不到 clang-format。
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tidy_check import TYKE_CPP, find_tool  # noqa: E402  （共用工具定位逻辑）

SOURCE_DIRS = ["tyke/include", "tyke/src", "tests", "examples", "fuzz"]


def source_files() -> list[str]:
    files = []
    for rel in SOURCE_DIRS:
        base = os.path.join(TYKE_CPP, rel)
        if not os.path.isdir(base):
            continue
        for dirpath, _dirnames, filenames in os.walk(base):
            for name in filenames:
                if name.endswith((".h", ".hpp", ".cpp")):
                    files.append(os.path.join(dirpath, name))
    return sorted(files)


def main() -> int:
    parser = argparse.ArgumentParser(description="clang-format 门禁")
    parser.add_argument("--show", type=int, default=40)
    args = parser.parse_args()

    tool = find_tool("clang-format", "TYKE_CLANG_FORMAT")
    if not tool:
        print("clang-format not found (set TYKE_CLANG_FORMAT or put it on PATH)")
        return 2

    files = source_files()
    # 一次调用传全部文件：clang-format 会按 .clang-format 逐文件处理，
    # 输出里每个不合规文件一行 "file:line:col: error: ..."。
    proc = subprocess.run(
        [tool, "--dry-run", "--Werror", *files],
        cwd=TYKE_CPP,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    out = proc.stdout.decode("utf-8", "replace")
    lines = [ln for ln in out.splitlines() if ": error: " in ln]
    for line in lines[: args.show]:
        print(line)
    print(f"clang-format: {len(files)} 个文件，{len(lines)} 处需要格式化")
    return 0 if proc.returncode == 0 and not lines else 1


if __name__ == "__main__":
    sys.exit(main())
