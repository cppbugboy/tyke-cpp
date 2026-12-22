#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""三方（C++ / Go / Rust）字节级对拍驱动器。

## 它解决什么问题

协议契约由三套实现共同遵守，但"同一段字节，三方是否给出相同结论"没有任何
单一语言的测试能证明。真实 socket 的跨语言测试只能覆盖 happy path——
"坏帧之后丢多少字节"这类分支在 socket 上几乎无法稳定构造，而它恰恰是
"一边丢弃、一边死等"这类致命 bug 的温床。

本驱动把同一批字节喂给三个 runner，要求 **outcome / discard / consumed /
msg_type / 元数据与内容的指纹** 完全一致。

## 契约（三个 runner 必须逐字一致）

    wire_runner decode --hex <HEX>

输出单行 JSON：

    {"outcome":"ok","consumed":47,"discard":0,"msg_type":1,
     "metadata_len":17,"metadata_fnv":"0x…","content_len":10,"content_fnv":"0x…"}
    {"outcome":"incomplete","consumed":0,"discard":0}
    {"outcome":"invalid","consumed":0,"discard":28,"reason":"…"}

指纹是 FNV-1a 64，算在**输入缓冲的原始切片**上（不做重新序列化），
因此不受 Go 的 JSON HTML 转义、浮点格式化差异影响。

## 用例

`wire/cases.json`：`expect` 为对象时按它断言；为 `null` 时只要求三方一致
（用于发现未知分歧——这类用例最有价值，发现后应把期望值补上）。

用法：

    python wire_driver.py --cpp <exe> --go <exe> --rust <exe> [-v]
    python wire_driver.py --rust <exe> -v          # 只跑已就绪的 runner
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_CASES = os.path.join(HERE, "wire", "cases.json")

# 参与比对的字段：全部是"行为"字段，reason 只给人看、不参与比较。
COMPARE_FIELDS = (
    "outcome",
    "consumed",
    "discard",
    "msg_type",
    "metadata_len",
    "metadata_fnv",
    "content_len",
    "content_fnv",
)

# 断言 expect 时只看这些字段（指纹随编码方不同而不同，不适合写进用例）。
EXPECT_CHECKED = ("outcome", "consumed", "discard", "msg_type", "metadata_len", "content_len")


class RunnerFailure(Exception):
    pass


def echo(line: str) -> None:
    """打印一行，遇到控制台编码不支持的字符时替换而不是崩溃。"""
    try:
        print(line)
    except UnicodeEncodeError:
        encoding = sys.stdout.encoding or "utf-8"
        print(line.encode(encoding, "replace").decode(encoding))


def run_decode(exe: str, hex_str: str, timeout: float = 20.0) -> dict:
    """跑一个 runner 的 decode，返回解析好的 JSON。"""
    try:
        proc = subprocess.run(
            [exe, "decode", "--hex", hex_str],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
        )
    except FileNotFoundError as exc:
        raise RunnerFailure(f"找不到 runner：{exe}") from exc
    except subprocess.TimeoutExpired as exc:
        raise RunnerFailure(f"runner 超时：{exe}") from exc

    out = proc.stdout.decode("utf-8", "replace").strip()
    err = proc.stderr.decode("utf-8", "replace").strip()
    if proc.returncode != 0:
        raise RunnerFailure(f"runner 退出码 {proc.returncode}：{err or out}")
    line = out.splitlines()[-1] if out else ""
    try:
        return json.loads(line)
    except json.JSONDecodeError as exc:
        raise RunnerFailure(f"runner 输出不是 JSON：{line!r}（stderr={err!r}）") from exc


def field(result: dict, name: str):
    """缺字段一律当作 0/空（incomplete/invalid 结果本来就不带指纹字段）。"""
    return result.get(name, 0)


def main() -> int:
    parser = argparse.ArgumentParser(description="tyke 三方字节级对拍")
    parser.add_argument("--cpp", default="", help="C++ wire_runner 可执行文件")
    parser.add_argument("--go", default="", help="Go wire_runner 可执行文件")
    parser.add_argument("--rust", default="", help="Rust wire_runner 可执行文件")
    parser.add_argument("--cases", default=DEFAULT_CASES)
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    runners: dict[str, str] = {}
    for name, path in (("cpp", args.cpp), ("go", args.go), ("rust", args.rust)):
        if path:
            if not os.path.isfile(path):
                print(f"!! {name} runner 不存在：{path}", file=sys.stderr)
                return 1
            runners[name] = path
    if len(runners) < 2:
        print("!! 至少需要两个 runner 才能对拍（可用 --cpp/--go/--rust 指定）", file=sys.stderr)
        return 1

    with open(args.cases, encoding="utf-8") as f:
        doc = json.load(f)
    cases = doc["cases"]

    print(f"对拍用例：{os.path.relpath(args.cases)}（{len(cases)} 条）")
    print(f"参与实现：{', '.join(sorted(runners))}")
    print()

    failures: list[str] = []
    agreements_only: list[str] = []
    known_divergences: list[str] = []

    for case in cases:
        name = case["name"]
        hex_str = case["hex"]
        expect = case.get("expect")

        results: dict[str, dict] = {}
        for impl, exe in runners.items():
            try:
                results[impl] = run_decode(exe, hex_str)
            except RunnerFailure as exc:
                failures.append(f"{name}: {impl} 运行失败：{exc}")
                results[impl] = {"outcome": "<error>"}

        # ---- 1) 三方一致性 ----
        impls = sorted(results)
        base = impls[0]
        mismatch = []
        for impl in impls[1:]:
            for f in COMPARE_FIELDS:
                a, b = field(results[base], f), field(results[impl], f)
                if a != b:
                    mismatch.append(f"{f}: {base}={a!r} vs {impl}={b!r}")

        # ---- 2) 与用例期望比较 ----
        expect_mismatch = []
        if isinstance(expect, dict):
            for impl in impls:
                for f in EXPECT_CHECKED:
                    if f in expect:
                        got = field(results[impl], f)
                        if got != expect[f]:
                            expect_mismatch.append(f"{impl}.{f}={got!r} 期望 {expect[f]!r}")

        label = f"{name:<34}"
        known = case.get("known_divergence")
        if (mismatch or expect_mismatch) and known:
            print(f"  [KNOWN] {label} {known}")
            for m in mismatch + expect_mismatch:
                print(f"         分歧：{m}")
            known_divergences.append(f"{name}: {known}")
            continue
        if mismatch or expect_mismatch:
            echo(f"  [FAIL] {label}")
            for m in mismatch:
                echo(f"         三方不一致 → {m}")
            for m in expect_mismatch:
                echo(f"         与用例不符 → {m}")
            if args.verbose:
                for impl in impls:
                    echo(f"         {impl:<5} {json.dumps(results[impl], ensure_ascii=False)}")
            failures.append(f"{name}: {'; '.join(mismatch + expect_mismatch)}")
        else:
            got = results[base]
            summary = f"outcome={got.get('outcome')}"
            if got.get("outcome") == "ok":
                summary += f" consumed={got.get('consumed')} msg_type={got.get('msg_type')}"
            elif got.get("outcome") == "invalid":
                summary += f" discard={got.get('discard')}"
            echo(f"  [PASS] {label} {summary}")
            if expect is None:
                agreements_only.append(f"{name}: 三方一致但未设期望值（{summary}）→ 建议回填 expect")

    print()
    if known_divergences:
        echo(f"已知分歧（带 known_divergence 标注，不计失败）：{len(known_divergences)} 条")
        for item in known_divergences:
            echo(f"  - {item}")
        print()

    if agreements_only:
        print("提示：以下用例只验证了一致性、尚未固化期望值（建议把它们补进 cases.json）：")
        for item in agreements_only:
            print(f"  - {item}")
        print()

    if failures:
        print(f"对拍失败：{len(failures)} 条")
        return 1

    print(f"对拍通过：{len(cases)} 条用例，{len(runners)} 个实现结论完全一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
