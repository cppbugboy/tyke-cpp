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
    python wire_driver.py --cpp ... --go ... --rust ... --strict --report out.json

严格模式（--strict，用于发布验收）：
  - 必须同时提供三个 runner（缺任一侧直接失败）；
  - 每条用例必须有 expect 对象与合法 requirement 字段；
  - 任何已知分歧（known_divergence）、仅一致但无期望（expect=null）都算失败；
  - 任何三方不一致/期望不符/runner 运行失败都返回非零；
  - --report 输出含每用例需求 ID、运行结果与失败明细的 JSON 报告。
"""
from __future__ import annotations

import argparse
import json
import math
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_CASES = os.path.join(HERE, "wire", "cases.json")
DEFAULT_SEMANTIC_CASES = os.path.join(HERE, "wire", "semantic_cases.json")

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
    return _parse_runner_json(out, err)


def _parse_runner_json(out: str, err: str) -> dict:
    """从 runner 的 stdout 中提取结果 JSON 对象。

    正常情况 stdout 只有一行 JSON。但若被测库向 stdout 打了日志（例如 C++ 侧
    未关闭日志时的 spdlog 行），日志行可能与 JSON 行交错、甚至带原始非 UTF-8
    字节；因此从末尾逐行向前找第一个能解析为 JSON 对象（含 outcome 字段）的行，
    而不是盲目取最后一行。找不到才报错，并把最后一行附在错误里。
    """
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    for line in reversed(lines):
        try:
            parsed = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(parsed, dict) and "outcome" in parsed:
            return parsed
    last = lines[-1] if lines else ""
    raise RunnerFailure(f"runner 输出不是 JSON：{last!r}（stderr={err!r}）")


def field(result: dict, name: str):
    """缺字段一律当作 0/空（incomplete/invalid 结果本来就不带指纹字段）。"""
    return result.get(name, 0)


# ---------------------------------------------------------------------------
# 语义对拍（--semantic）：encode/decode/re-encode 往返与跨实现互发（§6.3）
# ---------------------------------------------------------------------------
HEADER_SIZE = 28
FRAME_MAGIC = b"TYKE"
PROTOCOL_VERSION = 1
INT64_MIN = -(1 << 63)
INT64_MAX = (1 << 63) - 1
UINT64_MAX = (1 << 64) - 1
UINT32_MAX = (1 << 32) - 1
RESERVED_KEYS = (
    "module", "route", "msg_uuid", "async_uuid", "content_type",
    "timestamp", "timeout", "status", "reason",
)
STRING_KEYS = ("module", "route", "msg_uuid", "async_uuid", "content_type", "timestamp")
RESPONSE_ONLY_STRING_KEYS = ("reason",)
SEMANTIC_IMPLS = ("cpp", "go", "rust")
SEMANTIC_PAIR_COVERAGE = (
    frozenset(("cpp", "go")),
    frozenset(("cpp", "rust")),
    frozenset(("go", "rust")),
)


class DomainError(Exception):
    """JSON 值不在 PROTOCOL.md §6.1 定义的协议支持域内。"""


class JsonInt:
    """解析得到的 JSON 整数，保留原始 token 与精确 Python int 值。"""

    __slots__ = ("raw", "value")

    def __init__(self, raw: str, value: int):
        self.raw = raw
        self.value = value


class JsonFloat:
    """解析得到的 JSON 浮点（有限 binary64）。"""

    __slots__ = ("raw", "value")

    def __init__(self, raw: str, value: float):
        self.raw = raw
        self.value = value


def _parse_int_token(raw: str) -> JsonInt:
    try:
        value = int(raw, 10)
    except ValueError as exc:
        raise DomainError(f"invalid integer token {raw!r}") from exc
    if value < INT64_MIN or value > UINT64_MAX:
        raise DomainError(f"integer {raw} is out of canonical range [-2^63, 2^64-1]")
    return JsonInt(raw, value)


def _parse_float_token(raw: str) -> JsonFloat:
    try:
        value = float(raw)
    except (ValueError, OverflowError) as exc:
        raise DomainError(f"invalid float token {raw!r}") from exc
    if not math.isfinite(value):
        raise DomainError(f"float {raw} is not a finite binary64")
    return JsonFloat(raw, value)


def _reject_json_constant(raw: str):
    raise DomainError(f"non-finite JSON constant {raw!r} is outside the protocol domain")


def _has_surrogate(text: str) -> bool:
    return any(0xD800 <= ord(ch) <= 0xDFFF for ch in text)


def _walk_domain(value, path: str) -> None:
    """检查解析后的 JSON 树：拒绝孤立代理项与非法结构。"""
    if isinstance(value, str):
        if _has_surrogate(value):
            raise DomainError(f"string at {path} contains a lone surrogate")
        return
    if isinstance(value, (JsonInt, JsonFloat, bool)) or value is None:
        return
    if isinstance(value, list):
        for idx, item in enumerate(value):
            _walk_domain(item, f"{path}[{idx}]")
        return
    if isinstance(value, dict):
        for key, item in value.items():
            if not isinstance(key, str):
                raise DomainError(f"object key at {path} is not a string")
            if _has_surrogate(key):
                raise DomainError(f"object key at {path} contains a lone surrogate")
            _walk_domain(item, f"{path}.{key}")
        return
    raise DomainError(f"unsupported JSON value at {path}")


def parse_metadata_bytes(data: bytes) -> dict:
    """严格解析一帧的元数据段为 JSON 对象；空段等价于 {}。"""
    if not data:
        return {}
    try:
        text = data.decode("utf-8", "strict")
    except UnicodeDecodeError as exc:
        raise DomainError(f"metadata is not valid UTF-8: {exc}") from exc
    try:
        value = json.loads(
            text,
            parse_int=_parse_int_token,
            parse_float=_parse_float_token,
            parse_constant=_reject_json_constant,
        )
    except json.JSONDecodeError as exc:
        raise DomainError(f"metadata is not valid JSON: {exc}") from exc
    if not isinstance(value, dict):
        raise DomainError("metadata JSON is not an object")
    _walk_domain(value, "$")
    return value


def is_response_wire_type(msg_type: int) -> bool:
    return 5 <= msg_type <= 8


def _describe(value) -> str:
    if isinstance(value, JsonInt):
        return f"int({value.raw})"
    if isinstance(value, JsonFloat):
        return f"float({value.raw})"
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, str):
        return json.dumps(value, ensure_ascii=True)
    if isinstance(value, list):
        return "[" + ",".join(_describe(v) for v in value) + "]"
    if isinstance(value, dict):
        return "{" + ",".join(f"{json.dumps(k, ensure_ascii=True)}:{_describe(v)}" for k, v in sorted(value.items())) + "}"
    return repr(value)


def value_equal(a, b) -> bool:
    """§6.3 值比较：对象/数组递归、null/bool/string 按值、整数精确、整数↔浮点数值、浮点 binary64。"""
    a_num = isinstance(a, (JsonInt, JsonFloat))
    b_num = isinstance(b, (JsonInt, JsonFloat))
    if a_num and b_num:
        # Python 的 int/float 比较对 binary64 是无损的（大整数不会被先转成 float）。
        return a.value == b.value
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, bool) or isinstance(b, bool):
        return isinstance(a, bool) and isinstance(b, bool) and a == b
    if isinstance(a, str) or isinstance(b, str):
        return isinstance(a, str) and isinstance(b, str) and a == b
    if isinstance(a, list) or isinstance(b, list):
        if not (isinstance(a, list) and isinstance(b, list)) or len(a) != len(b):
            return False
        return all(value_equal(x, y) for x, y in zip(a, b))
    if isinstance(a, dict) or isinstance(b, dict):
        if not (isinstance(a, dict) and isinstance(b, dict)) or set(a) != set(b):
            return False
        return all(value_equal(a[k], b[k]) for k in a)
    return False


def _known_string(meta: dict, key: str, who: str, diffs: list[str]) -> str:
    if key not in meta:
        return ""
    value = meta[key]
    if not isinstance(value, str):
        diffs.append(f'{who} known field "{key}" is not a JSON string: {_describe(value)}')
        return ""
    return value


def _known_uint(meta: dict, key: str, maximum: int, who: str, diffs: list[str]) -> int:
    if key not in meta:
        return 0
    value = meta[key]
    if not isinstance(value, JsonInt):
        diffs.append(f'{who} known field "{key}" is not a JSON integer: {_describe(value)}')
        return 0
    if value.value < 0 or value.value > maximum:
        diffs.append(f'{who} known field "{key}" out of range [0, {maximum}]: {value.raw}')
        return 0
    return value.value


def compare_metadata(source: dict, target: dict, is_response: bool) -> list[str]:
    """按 §6.3 比较源/目标元数据（已知字段 + headers；请求 status/reason 不出现在目标）。"""
    diffs: list[str] = []
    if not is_response:
        for key in ("status", "reason"):
            if key in target:
                diffs.append(f'request re-encode must not emit reserved key "{key}"')

    string_keys = STRING_KEYS + (RESPONSE_ONLY_STRING_KEYS if is_response else ())
    for key in string_keys:
        sv = _known_string(source, key, "source", diffs)
        tv = _known_string(target, key, "target", diffs)
        if sv != tv:
            diffs.append(f'known field "{key}" differs: source={_describe(sv)} target={_describe(tv)}')

    uint_fields = [("timeout", UINT64_MAX)]
    if is_response:
        uint_fields.append(("status", UINT32_MAX))
    for key, maximum in uint_fields:
        sv = _known_uint(source, key, maximum, "source", diffs)
        tv = _known_uint(target, key, maximum, "target", diffs)
        if sv != tv:
            diffs.append(f'known field "{key}" differs: source={sv} target={tv}')

    s_headers = {k: v for k, v in source.items() if k not in RESERVED_KEYS}
    t_headers = {k: v for k, v in target.items() if k not in RESERVED_KEYS}
    if set(s_headers) != set(t_headers):
        only_s = sorted(set(s_headers) - set(t_headers))
        only_t = sorted(set(t_headers) - set(s_headers))
        diffs.append(f"headers key set differs: only in source={only_s!r}, only in target={only_t!r}")
    else:
        for key in sorted(s_headers):
            if not value_equal(s_headers[key], t_headers[key]):
                diffs.append(
                    f"header {json.dumps(key, ensure_ascii=True)} differs: "
                    f"source={_describe(s_headers[key])} target={_describe(t_headers[key])}"
                )
    return diffs


def compare_frames(source: bytes, target: bytes) -> list[str]:
    """比较源帧与再编码目标帧：头消息类型、content 字节、metadata 语义（§6.3）。"""
    diffs: list[str] = []
    for label, data in (("source", source), ("target", target)):
        if len(data) < HEADER_SIZE:
            diffs.append(f"{label} frame is shorter than {HEADER_SIZE} bytes")
    if diffs:
        return diffs
    if source[:4] != FRAME_MAGIC:
        diffs.append("source magic is not TYKE")
    if target[:4] != FRAME_MAGIC:
        diffs.append("target magic is not TYKE")
    for label, data in (("source", source), ("target", target)):
        version = int.from_bytes(data[8:12], "little")
        if version != PROTOCOL_VERSION:
            diffs.append(f"{label} version is {version}, expected {PROTOCOL_VERSION}")
    s_type = int.from_bytes(source[4:8], "little")
    t_type = int.from_bytes(target[4:8], "little")
    if s_type != t_type:
        diffs.append(f"msg_type differs: source={s_type} target={t_type}")
    s_meta_len = int.from_bytes(source[20:24], "little")
    s_content_len = int.from_bytes(source[24:28], "little")
    t_meta_len = int.from_bytes(target[20:24], "little")
    t_content_len = int.from_bytes(target[24:28], "little")
    if len(source) != HEADER_SIZE + s_meta_len + s_content_len:
        diffs.append(f"source frame length {len(source)} != header declared {HEADER_SIZE + s_meta_len + s_content_len}")
    if len(target) != HEADER_SIZE + t_meta_len + t_content_len:
        diffs.append(f"target frame length {len(target)} != header declared {HEADER_SIZE + t_meta_len + t_content_len}")
    if diffs:
        return diffs
    s_content = source[HEADER_SIZE + s_meta_len:]
    t_content = target[HEADER_SIZE + t_meta_len:]
    if s_content != t_content:
        diffs.append(f"content differs: source {len(s_content)} bytes vs target {len(t_content)} bytes")
    try:
        s_meta = parse_metadata_bytes(source[HEADER_SIZE:HEADER_SIZE + s_meta_len])
    except DomainError as exc:
        diffs.append(f"source metadata outside protocol domain: {exc}")
        return diffs
    try:
        t_meta = parse_metadata_bytes(target[HEADER_SIZE:HEADER_SIZE + t_meta_len])
    except DomainError as exc:
        diffs.append(f"target metadata outside protocol domain: {exc}")
        return diffs
    diffs.extend(compare_metadata(s_meta, t_meta, is_response_wire_type(s_type)))
    return diffs


def run_semantic(exe: str, hex_str: str, timeout: float = 20.0) -> dict:
    """跑一个 runner 的 semantic 子命令，返回解析好的 JSON。

    stdout 的 JSON 行通过 `_parse_runner_json` 从末尾向前定位，兼容日志行交错。
    """
    try:
        proc = subprocess.run(
            [exe, "semantic", "--hex", hex_str],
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
    return _parse_runner_json(out, err)


def _wire_type_of(frame: bytes) -> int:
    return int.from_bytes(frame[4:8], "little") if len(frame) >= 8 else 0


def _decode_hex(value, who: str) -> bytes:
    try:
        return bytes.fromhex(value)
    except (TypeError, ValueError) as exc:
        raise RunnerFailure(f"{who} reencoded_hex 不是合法十六进制：{exc}") from exc


def _check_semantic_structure(cases: list) -> list[str]:
    """严格模式下对 semantic_cases.json 的结构校验。"""
    errors: list[str] = []
    seen = set()
    pairs: set[frozenset] = set()
    for case in cases:
        n = case.get("name", "<unnamed>")
        if n in seen:
            errors.append(f"{n}: 用例名重复")
        seen.add(n)
        if not isinstance(case.get("expect"), dict):
            errors.append(f"{n}: 严格模式要求 expect 为对象")
        elif "outcome" not in case["expect"]:
            errors.append(f"{n}: 严格模式要求 expect 含 outcome")
        req = case.get("requirement")
        if not isinstance(req, str) or not req.startswith("TYKE-PROTO-"):
            errors.append(f"{n}: 缺少合法 requirement 字段（TYKE-PROTO-*）")
        kind = case.get("kind")
        if kind not in ("roundtrip", "reject"):
            errors.append(f"{n}: kind 必须是 roundtrip 或 reject（当前 {kind!r}）")
        hex_str = case.get("hex")
        if not isinstance(hex_str, str) or not hex_str:
            errors.append(f"{n}: hex 必须是非空字符串")
        else:
            try:
                bytes.fromhex(hex_str)
            except ValueError:
                errors.append(f"{n}: hex 不是合法十六进制")
        pair = case.get("pair")
        if pair is not None:
            if (not isinstance(pair, list) or len(pair) != 2
                    or any(p not in SEMANTIC_IMPLS for p in pair) or pair[0] == pair[1]):
                errors.append(f"{n}: pair 必须是两个不同的实现名（cpp/go/rust）")
            elif kind == "roundtrip":
                pairs.add(frozenset(pair))
        elif kind == "roundtrip":
            errors.append(f"{n}: roundtrip 用例必须给出 pair（互为收发方）")
        if kind == "roundtrip" and isinstance(case.get("expect"), dict):
            if case["expect"].get("outcome") != "ok":
                errors.append(f"{n}: roundtrip 用例 expect.outcome 必须为 ok")
        if kind == "reject" and isinstance(case.get("expect"), dict):
            if case["expect"].get("outcome") != "invalid":
                errors.append(f"{n}: reject 用例 expect.outcome 必须为 invalid")
    for required in SEMANTIC_PAIR_COVERAGE:
        if required not in pairs:
            a, b = sorted(required)
            errors.append(f"roundtrip 用例未覆盖互为收发方组合：{a}-{b}")
    return errors


def semantic_main(args, runners: dict[str, str]) -> int:
    try:
        with open(args.semantic_cases, encoding="utf-8") as f:
            doc = json.load(f)
    except (OSError, ValueError) as exc:
        print(f"!! 无法读取语义用例：{args.semantic_cases}：{exc}", file=sys.stderr)
        return 1
    cases = doc.get("cases") if isinstance(doc, dict) else None
    if not isinstance(cases, list) or not cases:
        print(f"!! 语义用例文件缺少非空 cases 列表：{args.semantic_cases}", file=sys.stderr)
        return 1

    if args.strict:
        strict_errors = _check_semantic_structure(cases)
        if strict_errors:
            for item in strict_errors:
                print(f"!! {item}", file=sys.stderr)
            return 1

    print(f"语义对拍用例：{os.path.relpath(args.semantic_cases)}（{len(cases)} 条）")
    print(f"参与实现：{', '.join(sorted(runners))}")
    print()

    failures: list[str] = []
    case_reports: list[dict] = []
    pair_keys: set[str] = set()

    for case in cases:
        name = case.get("name", "<unnamed>")
        kind = case.get("kind")
        req = case.get("requirement", "")
        hex_str = case.get("hex", "")
        expect = case.get("expect") if isinstance(case.get("expect"), dict) else {}
        pair = case.get("pair")
        case_failures: list[str] = []
        results: dict[str, dict] = {}
        pair_results: list[dict] = []

        try:
            source_bytes = bytes.fromhex(hex_str)
        except (TypeError, ValueError) as exc:
            msg = f"{name}: hex 非法：{exc}"
            echo(f"  [FAIL] {name:<34} {msg}")
            failures.append(msg)
            case_reports.append({"name": name, "requirement": req, "kind": kind,
                                 "status": "fail", "failures": [msg], "results": {}})
            continue
        header_type = _wire_type_of(source_bytes)

        # ---- 1) 各实现在原始帧上的语义结论 ----
        for impl in sorted(runners):
            try:
                results[impl] = run_semantic(runners[impl], hex_str)
            except RunnerFailure as exc:
                case_failures.append(f"{impl} 运行失败：{exc}")
                results[impl] = {"outcome": "<error>"}

        impls = sorted(results)
        base = impls[0]
        compare_fields = ("outcome", "consumed", "discard", "msg_type")
        for impl in impls[1:]:
            for f in compare_fields:
                a, b = field(results[base], f), field(results[impl], f)
                if a != b:
                    case_failures.append(f"三方不一致 {f}: {base}={a!r} vs {impl}={b!r}")

        # ---- 2) 与用例期望比较 ----
        for impl in impls:
            got = results[impl]
            for f in ("outcome", "msg_type", "discard", "consumed"):
                if f in expect and field(got, f) != expect[f]:
                    case_failures.append(f"{impl}.{f}={field(got, f)!r} 期望 {expect[f]!r}")

        if kind == "reject":
            for impl in impls:
                got = results[impl]
                if got.get("outcome") != "invalid":
                    case_failures.append(f"{impl}.outcome={got.get('outcome')!r} 期望 invalid")
        elif kind == "roundtrip":
            target_frames: dict[str, bytes] = {}
            for impl in impls:
                got = results[impl]
                if got.get("outcome") != "ok":
                    case_failures.append(f"{impl}.outcome={got.get('outcome')!r} 期望 ok")
                    continue
                if field(got, "consumed") != len(source_bytes):
                    case_failures.append(
                        f"{impl}.consumed={field(got, 'consumed')!r} 期望整帧 {len(source_bytes)}")
                if field(got, "discard") != 0:
                    case_failures.append(f"{impl}.discard={field(got, 'discard')!r} 期望 0")
                if field(got, "msg_type") != header_type:
                    case_failures.append(
                        f"{impl}.msg_type={field(got, 'msg_type')!r} 期望线类型 {header_type}")
                reencoded = got.get("reencoded_hex")
                if not isinstance(reencoded, str) or not reencoded:
                    case_failures.append(f"{impl} ok 结果缺少 reencoded_hex")
                    continue
                try:
                    target_bytes = _decode_hex(reencoded, impl)
                except RunnerFailure as exc:
                    case_failures.append(f"{impl}: {exc}")
                    continue
                target_frames[impl] = target_bytes
                diffs = compare_frames(source_bytes, target_bytes)
                # 请求元数据中的 status/reason 不得被重新写出（§6.1）。
                absent = case.get("absent_keys") or []
                if isinstance(absent, list) and absent:
                    try:
                        t_meta_len = int.from_bytes(target_bytes[20:24], "little")
                        t_meta = parse_metadata_bytes(target_bytes[28:28 + t_meta_len])
                        for key in absent:
                            if isinstance(key, str) and key in t_meta:
                                diffs.append(f'forbidden key "{key}" present in re-encoded metadata')
                    except (DomainError, IndexError) as exc:
                        diffs.append(f"target metadata unreadable: {exc}")
                for d in diffs:
                    case_failures.append(f"{impl} 源→目标不一致：{d}")

            # ---- 3) 互为收发方：sender 编码结果交 receiver 解码并再编码 ----
            if isinstance(pair, list) and len(pair) == 2 and pair[0] != pair[1]:
                if kind == "roundtrip":
                    pair_keys.add("-".join(sorted(pair)))
                for sender, receiver in ((pair[0], pair[1]), (pair[1], pair[0])):
                    direction = f"{sender}->{receiver}"
                    if sender not in runners or receiver not in runners:
                        pair_results.append({"pair": direction, "status": "skipped",
                                             "failures": ["runner 未提供"]})
                        continue
                    sender_bytes = target_frames.get(sender)
                    if sender_bytes is None:
                        pair_results.append({"pair": direction, "status": "skipped",
                                             "failures": ["sender 未产出目标帧"]})
                        continue
                    rec_hex = sender_bytes.hex()
                    try:
                        rec = run_semantic(runners[receiver], rec_hex)
                    except RunnerFailure as exc:
                        msg = f"{direction}: receiver 运行失败：{exc}"
                        case_failures.append(msg)
                        pair_results.append({"pair": direction, "status": "fail", "failures": [msg]})
                        continue
                    pdiffs: list[str] = []
                    if rec.get("outcome") != "ok":
                        pdiffs.append(f"outcome={rec.get('outcome')!r} 期望 ok")
                    else:
                        if field(rec, "consumed") != len(sender_bytes):
                            pdiffs.append(
                                f"consumed={field(rec, 'consumed')!r} 期望 {len(sender_bytes)}")
                        if field(rec, "discard") != 0:
                            pdiffs.append(f"discard={field(rec, 'discard')!r} 期望 0")
                        if field(rec, "msg_type") != header_type:
                            pdiffs.append(f"msg_type={field(rec, 'msg_type')!r} 期望 {header_type}")
                        rec_hex_out = rec.get("reencoded_hex")
                        if not isinstance(rec_hex_out, str) or not rec_hex_out:
                            pdiffs.append("ok 结果缺少 reencoded_hex")
                        else:
                            try:
                                rec_target = _decode_hex(rec_hex_out, receiver)
                                pdiffs.extend(compare_frames(source_bytes, rec_target))
                                pdiffs.extend(compare_frames(sender_bytes, rec_target))
                            except RunnerFailure as exc:
                                pdiffs.append(str(exc))
                    for d in pdiffs:
                        case_failures.append(f"{direction} 转发不一致：{d}")
                    pair_results.append({"pair": direction,
                                         "status": "fail" if pdiffs else "pass",
                                         "failures": pdiffs})
        else:
            case_failures.append(f"未知 kind={kind!r}")

        if case_failures:
            echo(f"  [FAIL] {name:<34} {'; '.join(case_failures[:3])}")
            for extra in case_failures:
                failures.append(f"{name}: {extra}")
            case_reports.append({
                "name": name, "requirement": req, "kind": kind,
                "pair": pair, "status": "fail", "failures": case_failures,
                "results": results, "pair_results": pair_results,
            })
        else:
            summary = f"outcome={results[base].get('outcome')}"
            if results[base].get("outcome") == "invalid":
                summary += f" msg_type={field(results[base], 'msg_type')} discard={field(results[base], 'discard')}"
            elif kind == "roundtrip":
                summary += (f" msg_type={field(results[base], 'msg_type')} consumed={field(results[base], 'consumed')}"
                            f" pair={'-'.join(pair) if isinstance(pair, list) else '(无)'}")
            echo(f"  [PASS] {name:<34} {summary}")
            case_reports.append({
                "name": name, "requirement": req, "kind": kind,
                "pair": pair, "status": "pass", "summary": summary,
                "results": results, "pair_results": pair_results,
            })

    print()
    if args.report:
        report = {
            "tool": "wire_driver.py",
            "mode": "semantic",
            "strict": bool(args.strict),
            "cases_path": os.path.abspath(args.semantic_cases),
            "runners": {k: os.path.abspath(v) for k, v in sorted(runners.items())},
            "case_count": len(cases),
            "passed": sum(1 for c in case_reports if c["status"] == "pass"),
            "failed": len(failures),
            "pair_coverage": sorted(pair_keys),
            "ok": not failures,
            "failures": failures,
            "cases": case_reports,
        }
        report_dir = os.path.dirname(os.path.abspath(args.report))
        if report_dir and not os.path.isdir(report_dir):
            os.makedirs(report_dir, exist_ok=True)
        with open(args.report, "w", encoding="utf-8") as f:
            json.dump(report, f, ensure_ascii=False, indent=2)

    if failures:
        print(f"对拍失败：{len(failures)} 条")
        return 1

    if args.strict:
        print(f"语义对拍通过（严格模式）：{len(cases)} 条用例，{len(runners)} 个实现互为收发方一致")
    else:
        print(f"语义对拍通过：{len(cases)} 条用例，{len(runners)} 个实现互为收发方一致")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="tyke 三方字节级对拍")
    parser.add_argument("--cpp", default="", help="C++ wire_runner 可执行文件")
    parser.add_argument("--go", default="", help="Go wire_runner 可执行文件")
    parser.add_argument("--rust", default="", help="Rust wire_runner 可执行文件")
    parser.add_argument("--cases", default=DEFAULT_CASES)
    parser.add_argument("--semantic", action="store_true",
                        help="语义对拍模式：encode/decode/re-encode 往返与互为收发方（PROTOCOL.md §6.3）")
    parser.add_argument("--semantic-cases", default=DEFAULT_SEMANTIC_CASES,
                        help="语义对拍用例文件（--semantic 时使用）")
    parser.add_argument("-v", "--verbose", action="store_true")
    parser.add_argument("--strict", action="store_true",
                        help="严格模式：要求三侧 runner、全部用例有 expect/requirement，已知分歧与无期望用例均失败")
    parser.add_argument("--report", default="", help="写出 JSON 报告路径（严格模式建议使用）")
    args = parser.parse_args()

    runners: dict[str, str] = {}
    for name, path in (("cpp", args.cpp), ("go", args.go), ("rust", args.rust)):
        if path:
            if not os.path.isfile(path):
                print(f"!! {name} runner 不存在：{path}", file=sys.stderr)
                return 1
            # Windows 的 CreateProcess 不解析正斜杠相对路径（如
            # tyke-cpp/build_test/.../x.exe），统一转成绝对路径再调用。
            runners[name] = os.path.abspath(path)
    required_impls = ("cpp", "go", "rust")
    if args.strict:
        missing = [name for name in required_impls if name not in runners]
        if missing:
            print(f"!! 严格模式要求三侧 runner，缺少：{', '.join(missing)}", file=sys.stderr)
            return 1
        if len(runners) != 3:
            print(f"!! 严格模式只接受三个 runner，当前 {len(runners)} 个", file=sys.stderr)
            return 1
    elif len(runners) < 2:
        print("!! 至少需要两个 runner 才能对拍（可用 --cpp/--go/--rust 指定）", file=sys.stderr)
        return 1

    if args.semantic:
        return semantic_main(args, runners)

    with open(args.cases, encoding="utf-8") as f:
        doc = json.load(f)
    cases = doc["cases"]
    strict_errors: list[str] = []
    if args.strict:
        seen_names = set()
        for case in cases:
            n = case.get("name", "<unnamed>")
            if n in seen_names:
                strict_errors.append(f"{n}: 用例名重复")
            seen_names.add(n)
            if not isinstance(case.get("expect"), dict):
                strict_errors.append(f"{n}: 严格模式要求 expect 为对象（禁止 expect=null）")
            req = case.get("requirement")
            if not isinstance(req, str) or not req.startswith("TYKE-PROTO-"):
                strict_errors.append(f"{n}: 缺少合法 requirement 字段（TYKE-PROTO-*）")
        if strict_errors:
            for item in strict_errors:
                print(f"!! {item}", file=sys.stderr)
            return 1

    print(f"对拍用例：{os.path.relpath(args.cases)}（{len(cases)} 条）")
    print(f"参与实现：{', '.join(sorted(runners))}")
    print()

    failures: list[str] = []
    agreements_only: list[str] = []
    known_divergences: list[str] = []
    case_reports: list[dict] = []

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
            if args.strict:
                echo(f"  [FAIL] {label} 严格模式不允许 known_divergence：{known}")
                for m in mismatch + expect_mismatch:
                    echo(f"         分歧：{m}")
                failures.append(f"{name}: strict 模式禁止 known_divergence（{known}）")
                case_reports.append({
                    "name": name, "requirement": case.get("requirement", ""),
                    "status": "fail", "known_divergence": known,
                    "failures": mismatch + expect_mismatch, "results": results,
                })
                continue
            print(f"  [KNOWN] {label} {known}")
            for m in mismatch + expect_mismatch:
                print(f"         分歧：{m}")
            known_divergences.append(f"{name}: {known}")
            case_reports.append({
                "name": name, "requirement": case.get("requirement", ""),
                "status": "known_divergence", "known_divergence": known,
                "failures": mismatch + expect_mismatch, "results": results,
            })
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
            case_reports.append({
                "name": name, "requirement": case.get("requirement", ""),
                "status": "fail", "failures": mismatch + expect_mismatch, "results": results,
            })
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
                if args.strict:
                    failures.append(f"{name}: 严格模式要求显式 expect（当前 expect=null）")
                    case_reports.append({
                        "name": name, "requirement": case.get("requirement", ""),
                        "status": "fail", "failures": ["expect=null 在严格模式不允许"],
                        "results": results,
                    })
                    continue
            case_reports.append({
                "name": name, "requirement": case.get("requirement", ""),
                "status": "pass", "summary": summary, "results": results,
            })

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

    if args.strict and known_divergences:
        failures.extend(f"known_divergence: {item}" for item in known_divergences)
    if args.strict and agreements_only:
        for item in agreements_only:
            msg = f"{item}: 严格模式要求显式 expect"
            if msg not in failures:
                failures.append(msg)

    if args.report:
        report = {
            "tool": "wire_driver.py",
            "strict": bool(args.strict),
            "cases_path": os.path.abspath(args.cases),
            "runners": {k: os.path.abspath(v) for k, v in sorted(runners.items())},
            "case_count": len(cases),
            "passed": sum(1 for c in case_reports if c["status"] == "pass"),
            "failed": len(failures),
            "known_divergences": known_divergences,
            "agreements_only": agreements_only,
            "ok": not failures,
            "failures": failures,
            "cases": case_reports,
        }
        report_dir = os.path.dirname(os.path.abspath(args.report))
        if report_dir and not os.path.isdir(report_dir):
            os.makedirs(report_dir, exist_ok=True)
        with open(args.report, "w", encoding="utf-8") as f:
            json.dump(report, f, ensure_ascii=False, indent=2)

    if failures:
        print(f"对拍失败：{len(failures)} 条")
        return 1

    if args.strict:
        print(f"对拍通过（严格模式）：{len(cases)} 条用例，{len(runners)} 个实现结论完全一致")
    else:
        print(f"对拍通过：{len(cases)} 条用例，{len(runners)} 个实现结论完全一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
