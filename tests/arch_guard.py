#!/usr/bin/env python
"""架构回归检查（P2-4）。

把"分层方向"与"协议常量单一来源"这两条**结构约定**变成可执行断言，
防止后续重构悄悄把它们破坏掉（上一轮就出现过双轨结构被加回来的情况）。

检查项：
  1. C++ 依赖方向：`tyke/include/tyke/{common,component,ipc}/` 下不得出现
     `#include "tyke/core/..."`；`tyke/src/` 里只有 `src/tyke/core/` 与
     `src/tyke/ipc/` 可以引用 core（ipc 不得反向 include core）。
  2. Go 依赖方向：`common` 不得 import `component/ipc/core`；`component`
     不得 import `ipc/core`；`ipc` 不得 import `github.com/cppbugboy/tyke-go/core`。
  3. Rust 依赖方向：crate 之间只允许 common ← protocol ← transport ← core
     单向依赖（见各 `crates/*/Cargo.toml`），且源码里不得出现反向的
     `tyke_core` / `tyke_transport` 引用。
  4. 协议常量单一来源：C++ 的 `kMaxMetadataLen/kMaxContentLen/
     kMaxMessageLen` 必须来自 `common` 的 `kProtocolMax*`；Go 的 ipc 帧层
     必须引用 `common.Max*`；Rust 的 protocol crate 必须引用
     `tyke_common::MAX_*`——三者都不得写本地字面量。
  5. 三语言的状态码、传输错误码、消息类型张数与数值一致（防止一边加了枚举
     另一边没跟）；协议上限与 28B 头大小也按数值逐项比对。
  6. 传输层（C++/Go/Rust）不得自行切帧/重组分片/拆批量，只能经
     FrameConsumer 交给协议层。

用法：
  python tyke-cpp/tests/arch_guard.py            # 检查，失败时返回 1
  python tyke-cpp/tests/arch_guard.py -v         # 打印每个检查的细节

注意：只做**静态文本检查**，不解析 C++/Go/Rust 语法。规则都写成"禁止出现
某个具体 include/import 行"的形式，宁可漏报也不误报（误报会让人关掉它）。
"""

from __future__ import annotations

import argparse
import os
import re
import sys

# arch_guard.py 位于 <tyke-cpp>/tests/ 下；C++ 仓库根是它的上两级。
# Go / Rust 实现是独立仓库，默认按"C++ 仓库的兄弟目录"定位，
# 可用环境变量 TYKE_GO_DIR / TYKE_RUST_DIR 覆盖（例如放在别处时）。
TYKE_CPP = os.environ.get("TYKE_CPP_DIR",
                         os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TYKE_GO = os.environ.get("TYKE_GO_DIR", os.path.join(os.path.dirname(TYKE_CPP), "tyke-go"))
TYKE_RUST = os.environ.get("TYKE_RUST_DIR", os.path.join(os.path.dirname(TYKE_CPP), "tyke-rust"))
PROTOCOL_MD = os.environ.get("TYKE_PROTOCOL_MD",
                             os.path.join(os.path.dirname(TYKE_CPP), "PROTOCOL.md"))

failures: list[str] = []


def fail(msg: str) -> None:
    failures.append(msg)


def iter_files(root: str, exts: tuple[str, ...], skip_dirs: tuple[str, ...] = ()) -> list[str]:
    out: list[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in skip_dirs]
        for name in filenames:
            if name.endswith(exts):
                out.append(os.path.join(dirpath, name))
    return out


def rel(path: str) -> str:
    """尽量给出"相对某个仓库根"的路径，便于阅读；三个仓库都可能命中。"""
    for root in (TYKE_CPP, TYKE_GO, TYKE_RUST):
        try:
            candidate = os.path.relpath(path, root)
        except ValueError:  # Windows 上跨盘符
            continue
        if not candidate.startswith(".."):
            return candidate.replace(os.sep, "/")
    return path.replace(os.sep, "/")


def check_cpp_include_direction() -> None:
    """低层（common/component/ipc）不得 include 高层（core）。"""
    include_root = os.path.join(TYKE_CPP, "tyke", "include", "tyke")
    for layer in ("common", "component", "ipc"):
        layer_dir = os.path.join(include_root, layer)
        for path in iter_files(layer_dir, (".h", ".hpp")):
            with open(path, encoding="utf-8", errors="replace") as f:
                for lineno, line in enumerate(f, 1):
                    # 只认真正的预处理指令行：注释里出现的 `#include "tyke/core/..."`
                    # 是文档示例（例如 context.h 顶部），不是依赖。
                    if not line.lstrip().startswith("#"):
                        continue
                    if re.search(r'#\s*include\s+"tyke/core/', line):
                        fail(f"{rel(path)}:{lineno}: {layer} 层不得 include core（依赖方向 inverted）")


def check_cpp_src_direction() -> None:
    """src 侧：ipc 实现不得 include core；core 可以 include ipc。"""
    src_root = os.path.join(TYKE_CPP, "tyke", "src", "tyke")
    for path in iter_files(os.path.join(src_root, "ipc"), (".h", ".cpp")):
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if not line.lstrip().startswith("#"):
                    continue
                if re.search(r'#\s*include\s+"tyke/core/', line):
                    fail(f"{rel(path)}:{lineno}: ipc 实现不得 include core（只剩 core → ipc 单向）")


def check_go_import_direction() -> None:
    common_dir = os.path.join(TYKE_GO, "common")
    component_dir = os.path.join(TYKE_GO, "component")
    ipc_dir = os.path.join(TYKE_GO, "ipc")

    # 模块路径是 github.com/cppbugboy/tyke-go，禁止的是"低层 import 高层"。
    module = "github.com/cppbugboy/tyke-go"
    for path in iter_files(common_dir, (".go",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for forbidden in (f"{module}/component", f"{module}/ipc", f"{module}/core"):
            if f'"{forbidden}"' in text:
                fail(f"{rel(path)}: common 层不得 import {forbidden}")

    for path in iter_files(component_dir, (".go",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for forbidden in (f"{module}/ipc", f"{module}/core"):
            if f'"{forbidden}"' in text:
                fail(f"{rel(path)}: component 层不得 import {forbidden}")

    for path in iter_files(ipc_dir, (".go",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        if f'"{module}/core"' in text:
            fail(f"{rel(path)}: ipc 层不得 import core（只剩 core → ipc 单向）")


def check_cpp_protocol_limits() -> None:
    """协议上限只能来自 common，不能在 core/ipc 各写一份。"""
    data_proc = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "core", "data_proc.h")
    with open(data_proc, encoding="utf-8", errors="replace") as f:
        text = f.read()
    for name in ("kMaxMetadataLen", "kMaxContentLen"):
        # 必须定义为 kProtocolMax* 的别名，而不是字面量。
        pattern = re.compile(rf"constexpr\s+uint32_t\s+{name}\s*=\s*kProtocolMax")
        if not pattern.search(text):
            fail(f"{rel(data_proc)}: {name} 必须来源于 common 的 kProtocolMax*（不得写本地字面量）")

    frame_header = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "protocol", "frame.h")
    with open(frame_header, encoding="utf-8", errors="replace") as f:
        text = f.read()
    if "kProtocolMaxFramePayloadLen" not in text:
        fail(f"{rel(frame_header)}: 帧层上限必须引用 common 的 kProtocolMaxFramePayloadLen")


def check_go_protocol_limits() -> None:
    """Go：ipc 帧层不得自己写字面量 1024 * 1024。"""
    for name in ("protocol/frame.go",):
        path = os.path.join(TYKE_GO, name)
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if re.search(r"=\s*1024\s*\*\s*1024\b", line) and not line.strip().startswith("//"):
                    fail(f"{rel(path)}:{lineno}: 帧层上限必须引用 common.Max*，不得写字面量")


def count_enum(text: str, typename: str, member_prefix: str) -> int:
    """粗略统计某个枚举里以某前缀开头成员的数量。"""
    match = re.search(rf"enum\s+(?:class\s+)?{typename}[^{{]*{{(.*?)}}", text, re.S)
    if not match:
        return -1
    body = match.group(1)
    return len(re.findall(rf"\b{member_prefix}[A-Za-z0-9_]+", body))


def rust_enum_pairs(text: str, typename: str) -> list[tuple[str, int]] | None:
    """读 Rust 枚举 `enum Name { A = 0, ... }` 的 (成员, 数值)。

    Rust 侧要求显式写数值（与 C++/Go 的"编号即契约"一致），隐式递增视为错误，
    由调用方判断 len 是否与成员数相符。
    """
    match = re.search(rf"enum\s+{typename}\s*\{{(.*?)\n\}}", text, re.S)
    if not match:
        return None
    return [(n, int(v)) for n, v in re.findall(r"\b([A-Z][A-Za-z0-9_]*)\s*=\s*(\d+)", match.group(1))]


def rust_non_test_text(text: str) -> str:
    """去掉 Rust 文件末尾的 `#[cfg(test)]` 模块。

    协议上限这类常量在测试里写成字面量（构造"刚好超限"的输入）是合理的，
    所以"不得写字面量"的规则只针对非测试代码。
    """
    idx = text.find("#[cfg(test)]")
    return text if idx < 0 else text[:idx]


def eval_int_expr(expr: str) -> int | None:
    """求值只含整数与 * + / ( ) 的常量表达式；不安全或解析失败返回 None。"""
    if not re.fullmatch(r"[0-9\s*+()/]+", expr):
        return None
    try:
        return int(eval(expr, {"__builtins__": {}}, {}))  # noqa: S307 —— 已用正则限定字符集
    except Exception:
        return None


def check_rust_crate_direction() -> None:
    """Rust 依赖方向：common ← protocol ← transport ← core，只允许单向。

    直接读各 crate 的 `Cargo.toml`：低层 crate 一旦依赖高层 crate，Cargo
    本身会接受（只要没有循环），但分层就烂了。源码侧再补一条：低层不得
    `use tyke_<高层>`。
    """
    crates_dir = os.path.join(TYKE_RUST, "crates")
    allowed = {
        "common": set(),
        "protocol": {"tyke-common"},
        "transport": {"tyke-common", "tyke-protocol"},
        "core": {"tyke-common", "tyke-protocol", "tyke-transport"},
    }
    for name, permitted in allowed.items():
        manifest = os.path.join(crates_dir, name, "Cargo.toml")
        with open(manifest, encoding="utf-8", errors="replace") as f:
            text = f.read()
        # 依赖行形如 `tyke-common.workspace = true`；只在 [dependencies] 及其
        # target 分节里出现，[package]/[lints] 不会写这些名字。
        deps = set(re.findall(r"^\s*(tyke-[a-z]+)\s*(?:\.workspace)?\s*=", text, re.M))
        for dep in deps - permitted:
            fail(f"{rel(manifest)}: {name} 不得依赖 {dep}（依赖方向必须单向）")

    # 源码侧：低层 crate 的代码里不得出现高层 crate 的名字。
    forbidden_uses = {
        "common": ("tyke_protocol", "tyke_transport", "tyke_core"),
        "protocol": ("tyke_transport", "tyke_core"),
        "transport": ("tyke_core",),
    }
    for name, tokens in forbidden_uses.items():
        for path in iter_files(os.path.join(crates_dir, name, "src"), (".rs",)):
            with open(path, encoding="utf-8", errors="replace") as f:
                for lineno, line in enumerate(f, 1):
                    stripped = line.strip()
                    if stripped.startswith("//"):
                        continue
                    for token in tokens:
                        if token in line:
                            fail(f"{rel(path)}:{lineno}: {name} 层不得引用 {token}（依赖方向 inverted）")


def check_rust_protocol_limits() -> None:
    """Rust：协议上限只能定义在 common，protocol/transport/core 不得写本地字面量。"""
    common_lib = os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs")
    with open(common_lib, encoding="utf-8", errors="replace") as f:
        common_text = f.read()
    for name in ("MAX_METADATA_LEN", "MAX_CONTENT_LEN", "MAX_FRAME_PAYLOAD_LEN",
                 "MAX_MESSAGE_LEN", "FRAGMENT_CHUNK_SIZE", "MAX_BATCH_COUNT",
                 "PROTOCOL_HEADER_SIZE", "PROTOCOL_VERSION", "DEFAULT_TIMEOUT_MS"):
        if not re.search(rf"pub\s+const\s+{name}\b", common_text):
            fail(f"{rel(common_lib)}: 缺少跨语言常量 {name}")

    # protocol crate 是"字节 ↔ 消息"的唯一定义处，它的上限必须来自 common。
    for path in iter_files(os.path.join(TYKE_RUST, "crates", "protocol", "src"), (".rs",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = rust_non_test_text(f.read())
        for lineno, line in enumerate(text.splitlines(), 1):
            if line.strip().startswith("//"):
                continue
            if re.search(r"\b(1024|256)\s*\*\s*1024\b", line):
                fail(f"{rel(path)}:{lineno}: protocol 层不得写字面量上限（改用 tyke_common::MAX_*）")


def check_status_code_parity() -> None:
    """三语言 StatusCode 成员数、数值与连续性一致。"""
    cpp_def = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "tyke_def.h")
    go_def = os.path.join(TYKE_GO, "common", "tyke_def.go")
    rust_def = os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs")
    with open(cpp_def, encoding="utf-8", errors="replace") as f:
        cpp_text = f.read()
    with open(go_def, encoding="utf-8", errors="replace") as f:
        go_text = f.read()
    with open(rust_def, encoding="utf-8", errors="replace") as f:
        rust_text = f.read()

    cpp_count = count_enum(cpp_text, "StatusCode", "k")
    # Go 侧是显式取值的 const 列表（`StatusXxx StatusCode = N`），
    # 按"至少出现一次该形状"统计，不依赖是否存在 `const (` 块。
    go_count = len(re.findall(r"\bStatus[A-Za-z0-9]+\s+StatusCode\s*=", go_text))
    # Rust 侧的枚举成员没有 k/Status 前缀，只能按"成员 = 数值"统计。
    rust_pairs = rust_enum_pairs(rust_text, "StatusCode")
    if cpp_count < 0 or go_count <= 0 or rust_pairs is None:
        fail("无法统计 StatusCode 成员数（枚举格式变化？请更新 arch_guard.py）")
        return
    rust_count = len(rust_pairs)
    if cpp_count != go_count or cpp_count != rust_count:
        fail(f"StatusCode 成员数不一致：C++ {cpp_count} 个 vs Go {go_count} 个 vs Rust {rust_count} 个")

    # 数值也必须一一对应：枚举编号是线上契约，三语言按数值直接互认。
    # 只在 StatusCode 枚举体内部取，避免匹配到 TransportErrorCode / MessageType 的 kNone。
    cpp_body = re.search(r"enum\s+class\s+StatusCode[^{]*\{(.*?)\}", cpp_text, re.S)
    cpp_pairs = re.findall(r"\b(k[A-Za-z0-9]+)\s*=\s*(\d+)", cpp_body.group(1)) if cpp_body else []
    go_pairs = re.findall(r"\b(Status[A-Za-z0-9]+)\s+StatusCode\s*=\s*(\d+)", go_text)
    if len(cpp_pairs) != cpp_count or len(go_pairs) != go_count or len(rust_pairs) != rust_count:
        fail("StatusCode 成员必须显式写出数值（隐式递增无法做跨语言校验）")
        return
    cpp_vals = [int(v) for _, v in cpp_pairs]
    go_vals = [int(v) for _, v in go_pairs]
    rust_vals = [v for _, v in rust_pairs]
    if cpp_vals != go_vals or cpp_vals != rust_vals:
        fail(f"StatusCode 数值序列不一致：C++ {cpp_vals} vs Go {go_vals} vs Rust {rust_vals}")
    if cpp_vals != list(range(len(cpp_vals))):
        fail(f"StatusCode 编号必须从 0 起连续，实际 {cpp_vals}")


def check_message_type_parity() -> None:
    """三语言 MessageType 的 0–8 逐项一致，不定义其他成员。"""
    cpp_def = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "tyke_def.h")
    go_def = os.path.join(TYKE_GO, "common", "tyke_def.go")
    rust_def = os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs")
    with open(cpp_def, encoding="utf-8", errors="replace") as f:
        cpp_text = f.read()
    with open(go_def, encoding="utf-8", errors="replace") as f:
        go_text = f.read()
    with open(rust_def, encoding="utf-8", errors="replace") as f:
        rust_text = f.read()

    cpp_body = re.search(r"enum\s+class\s+MessageType[^{]*\{(.*?)\}", cpp_text, re.S)
    rust_pairs = rust_enum_pairs(rust_text, "MessageType")
    if not cpp_body or rust_pairs is None:
        fail("无法解析 MessageType 枚举（格式变化？请更新 arch_guard.py）")
        return
    cpp_vals = [int(v) for _, v in re.findall(r"\b(k[A-Za-z0-9]+)\s*=\s*(\d+)", cpp_body.group(1))]
    go_vals = [int(v) for v in re.findall(r"\bMessageType[A-Za-z0-9]+\s+MessageType\s*=\s*(\d+)", go_text)]
    rust_vals = [v for _, v in rust_pairs]
    if cpp_vals != list(range(9)):
        fail(f"C++ MessageType 必须是 0..8，实际 {cpp_vals}")
    if go_vals != cpp_vals or rust_vals != cpp_vals:
        fail(f"MessageType 数值序列不一致：C++ {cpp_vals} vs Go {go_vals} vs Rust {rust_vals}")


def check_protocol_limit_values() -> None:
    """三语言 Protocol 上限按**数值**逐项比对（不只看是否引用常量）。

    两边都引用各自的 common 常量也可能把数值改乱，这里直接求值比对。
    C++/Go/Rust 的名字不同，用同一组 (含义, 各语言名字) 表对齐。
    """
    cpp_limits = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "protocol_limits.h")
    cpp_def = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "tyke_def.h")
    go_limits = os.path.join(TYKE_GO, "common", "protocol_limits.go")
    go_def = os.path.join(TYKE_GO, "common", "tyke_def.go")
    rust_def = os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs")

    texts = {}
    for key, path in (("cpp_limits", cpp_limits), ("cpp_def", cpp_def),
                      ("go_limits", go_limits), ("go_def", go_def), ("rust", rust_def)):
        with open(path, encoding="utf-8", errors="replace") as f:
            texts[key] = f.read()

    def cpp_const(name: str) -> int | None:
        m = re.search(rf"\b{name}\s*=\s*([0-9\s*+()/]+);", texts["cpp_limits"] + texts["cpp_def"])
        return eval_int_expr(m.group(1)) if m else None

    def go_const(name: str) -> int | None:
        # `\s` 会跨行吃掉换行符，导致表达式把下一行吞进来；这里只允许行内空白。
        m = re.search(rf"^[ \t]*{name}[ \t]*=[ \t]*([0-9][0-9 \t*+()/]*?)[ \t]*$",
                      texts["go_limits"] + texts["go_def"], re.M)
        return eval_int_expr(m.group(1)) if m else None

    def rust_const(name: str) -> int | None:
        m = re.search(rf"pub\s+const\s+{name}\s*:\s*\w+\s*=\s*([0-9\s*+()/]+);", texts["rust"])
        return eval_int_expr(m.group(1)) if m else None

    rows = [
        ("元数据上限", cpp_const("kProtocolMaxMetadataLen"), go_const("MaxMetadataLen"), rust_const("MAX_METADATA_LEN")),
        ("内容上限", cpp_const("kProtocolMaxContentLen"), go_const("MaxContentLen"), rust_const("MAX_CONTENT_LEN")),
        ("单帧载荷上限", cpp_const("kProtocolMaxFramePayloadLen"), go_const("MaxFramePayloadLen"), rust_const("MAX_FRAME_PAYLOAD_LEN")),
        ("逻辑消息上限", cpp_const("kProtocolMaxMessageLen"), go_const("MaxMessageLen"), rust_const("MAX_MESSAGE_LEN")),
        ("分片块大小", cpp_const("kProtocolFragmentChunkSize"), go_const("FragmentChunkSize"), rust_const("FRAGMENT_CHUNK_SIZE")),
        ("批量子消息上限", cpp_const("kProtocolMaxBatchCount"), go_const("MaxBatchCount"), rust_const("MAX_BATCH_COUNT")),
        ("协议头大小", cpp_const("kProtocolHeaderSize"), go_const("ProtocolHeaderSize"), rust_const("PROTOCOL_HEADER_SIZE")),
    ]
    for label, cpp_v, go_v, rust_v in rows:
        if None in (cpp_v, go_v, rust_v):
            fail(f"{label}: 三语言中至少一侧找不到常量定义（C++ {cpp_v} / Go {go_v} / Rust {rust_v}）")
        elif not (cpp_v == go_v == rust_v):
            fail(f"{label} 数值不一致：C++ {cpp_v} vs Go {go_v} vs Rust {rust_v}")


def check_rust_protocol_layer() -> None:
    """Rust：protocol crate 必须自洽——不依赖 transport，也不做 I/O。"""
    proto_dir = os.path.join(TYKE_RUST, "crates", "protocol", "src")
    for path in iter_files(proto_dir, (".rs",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for token in ("tyke_transport", "std::net::", "std::fs::"):
            if token in rust_non_test_text(text):
                fail(f"{rel(path)}: protocol 层不得出现 `{token}`（协议必须可离线复用）")


def check_rust_transport_has_no_protocol_logic() -> None:
    """Rust：传输层后端不得自行切帧、重组分片、拆批量。

    与 C++/Go 同一条约束：`os/*.rs` 与 `lib.rs` 只搬字节，边界判定一律经
    `FrameConsumer` 交给 protocol 层。`dispatch.rs` 是显式豁免——批量帧必须
    整帧入队、排空时才拆分（与 Go 的 `dispatch_policy.go` 同一语义）。
    """
    transport_src = os.path.join(TYKE_RUST, "crates", "transport", "src")
    forbidden = ("FragmentReassembler", "extract_frame_at", "parse_fragment_header",
                 "ProtocolHeader", "HeaderOutcome", "parse_batch_payload")
    targets = [os.path.join(transport_src, "lib.rs")]
    targets.extend(iter_files(os.path.join(transport_src, "os"), (".rs",)))
    for path in targets:
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                stripped = line.strip()
                if stripped.startswith(("*", "//", "/*")):
                    continue
                for token in forbidden:
                    if token in line:
                        fail(f"{rel(path)}:{lineno}: 传输层不得出现协议逻辑 `{token}`"
                             f"（应通过 FrameConsumer 交给 protocol 层）")


def check_rust_single_global_pool() -> None:
    """Rust：进程内只有一个业务线程池，且只能经 `global()` 取用。"""
    pool_rs = os.path.join(TYKE_RUST, "crates", "transport", "src", "pool.rs")
    with open(pool_rs, encoding="utf-8", errors="replace") as f:
        text = f.read()
    if not re.search(r"static\s+GLOBAL_POOL\s*:\s*OnceLock<ThreadPool>", text):
        fail(f"{rel(pool_rs)}: 必须用 `static GLOBAL_POOL: OnceLock<ThreadPool>` 持有进程级池")
    if "pub fn global()" not in text:
        fail(f"{rel(pool_rs)}: 必须提供 `pub fn global()`")
    # 构造函数不得公开：公开就会有人自建第二个池。
    if re.search(r"pub\s+fn\s+new\b", text):
        fail(f"{rel(pool_rs)}: ThreadPool::new 不得公开（进程内只允许 global() 一个池）")
    if "pub fn with_threads" in text or "pub struct WorkerPool" in text:
        fail(f"{rel(pool_rs)}: 不得提供按服务端/按 worker 自建线程池的入口")

    for path in iter_files(os.path.join(TYKE_RUST, "crates"), (".rs",)):
        if os.path.abspath(path) == os.path.abspath(pool_rs):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if re.search(r"\bThreadPool::new\b", line):
                    fail(f"{rel(path)}:{lineno}: 业务线程池只能经 pool::global() 取用")


def check_rust_unsafe_contained() -> None:
    """Rust：unsafe 只允许出现在传输层平台后端；其余 crate 必须 forbid。

    FFI（Win32/epoll）绕不开 unsafe，但它必须被压在最薄的一层；协议、业务、
    公共词汇层一旦出现 unsafe，就说明抽象漏了。
    """
    for crate in ("common", "protocol", "core"):
        lib_rs = os.path.join(TYKE_RUST, "crates", crate, "src", "lib.rs")
        with open(lib_rs, encoding="utf-8", errors="replace") as f:
            if "#![forbid(unsafe_code)]" not in f.read():
                fail(f"{rel(lib_rs)}: {crate} crate 必须 `#![forbid(unsafe_code)]`")

    os_dir = os.path.join(TYKE_RUST, "crates", "transport", "src", "os")
    for path in iter_files(os.path.join(TYKE_RUST, "crates"), (".rs",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        if not re.search(r"\bunsafe\b", text):
            continue
        r = os.path.abspath(path)
        if not r.startswith(os.path.abspath(os_dir) + os.sep):
            fail(f"{rel(path)}: unsafe 只允许出现在 transport/src/os/ 平台后端")


def check_websocket_placeholders() -> None:
    """占位检查：确保关键公开头仍在伞头里（防止"加了 API 但没导出"）。"""
    umbrella = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "tyke.h")
    with open(umbrella, encoding="utf-8", errors="replace") as f:
        text = f.read()
    for header in ("tyke/core/metrics.h", "tyke/core/data_handler.h"):
        if header not in text:
            fail(f"{rel(umbrella)}: 缺少 {header}")


def check_single_global_server() -> None:
    """一个进程只有一个 IPC 服务端（单实例约束）。

    两语言的 Framework 都固定使用进程级服务端；"自持 IpcServer"的开关
    不应再出现——它是多实例陷阱的来源。
    """
    cpp_framework = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "core", "framework.h")
    with open(cpp_framework, encoding="utf-8", errors="replace") as f:
        text = f.read()
    if "use_global_server" in text:
        # 允许出现在注释里解释"为什么移除"，但不允许是实际成员。
        for lineno, line in enumerate(text.splitlines(), 1):
            stripped = line.strip()
            if "use_global_server" in line and not stripped.startswith(("*", "//", "/*", "*/")):
                fail(f"{rel(cpp_framework)}:{lineno}: use_global_server 开关不得存在（会诱导多实例用法）")

    cpp_impl = os.path.join(TYKE_CPP, "tyke", "src", "tyke", "core", "framework.cpp")
    with open(cpp_impl, encoding="utf-8", errors="replace") as f:
        impl = f.read()
    if "owned_server_" in impl:
        fail(f"{rel(cpp_impl)}: 不应再有自持服务端（Framework::Server 固定返回全局实例）")
    if "return GetGlobalIpcServer();" not in impl:
        fail(f"{rel(cpp_impl)}: Framework::Server() 必须返回 GetGlobalIpcServer()")

    go_framework = os.path.join(TYKE_GO, "core", "framework.go")
    with open(go_framework, encoding="utf-8", errors="replace") as f:
        go_lines = f.read().splitlines()
    # 只检查代码行：注释里解释"为什么不该自建实例"是允许的。
    code = [line for line in go_lines if not line.strip().startswith("//")]
    code_text = os.linesep.join(code)
    if "ipc.NewIPCServer()" in code_text:
        fail(f"{rel(go_framework)}: Framework 必须持有 ipc.GetGlobalIPCServer()，不得自建实例")
    if "ipc.GetGlobalIPCServer()" not in code_text:
        fail(f"{rel(go_framework)}: 缺少 ipc.GetGlobalIPCServer()")


def check_cpp_header_source_layout() -> None:
    """头文件只在 include/、源文件只在 src/，且私有头不随安装导出。

    目录布局是"哪些头是公开 API"的第一层约定：头文件出现在 src/ 下会让
    使用方以为它是实现细节而错过，源文件出现在 include/ 下则会把实现暴露给
    使用方的 include 路径。私有头（ipc_internal_platform.h 等）放在
    include/tyke/ipc/ 下，但必须被 install 规则排除。
    """
    tyke_dir = os.path.join(TYKE_CPP, "tyke")
    include_dir = os.path.join(tyke_dir, "include")
    src_dir = os.path.join(tyke_dir, "src")

    for path in iter_files(src_dir, (".h", ".hpp")):
        fail(f"{rel(path)}: 头文件必须放在 include/ 下，src/ 只放源文件")

    for path in iter_files(include_dir, (".cpp", ".c")):
        fail(f"{rel(path)}: 源文件必须放在 src/ 下，include/ 只放头文件")

    cmake = os.path.join(tyke_dir, "CMakeLists.txt")
    with open(cmake, encoding="utf-8", errors="replace") as f:
        text = f.read()
    for header in ("ipc_internal_platform.h", "ipc_dispatch_queue.h", "ipc_budget.h", "frame_pipeline.h"):
        if f'PATTERN "{header}" EXCLUDE' not in text:
            fail(f"{rel(cmake)}: 私有头 {header} 必须在 install 规则里排除")


def _iter_repo_text_files() -> list[str]:
    """C++ 仓库里需要遵守"错误模型"约定的文本文件（排除 third_party）。"""
    out: list[str] = []
    for sub in ("tyke/include", "tyke/src", "tests", "examples", "fuzz"):
        out.extend(iter_files(os.path.join(TYKE_CPP, sub), (".h", ".hpp", ".cpp", ".c")))
    return out


def check_no_nonstd() -> None:
    """nonstd 已移除：目录不得存在，代码/CMake 不得再引用它。"""
    vendored = os.path.join(TYKE_CPP, "third_party", "include", "nonstd")
    if os.path.isdir(vendored):
        fail(f"{rel(vendored)}: nonstd 头文件目录必须删除（已用自研 result.h 取代）")
    for path in _iter_repo_text_files():
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if "nonstd" in line:
                    fail(f"{rel(path)}:{lineno}: 不得再引用 nonstd（改用 tyke/common/result.h）")
    cmake = os.path.join(TYKE_CPP, "tyke", "CMakeLists.txt")
    with open(cmake, encoding="utf-8", errors="replace") as f:
        if "nonstd" in f.read():
            fail(f"{rel(cmake)}: CMake 不得再安装/引用 nonstd")


def check_internal_error_parity() -> None:
    """InternalErrorCode / TransportErrorCode / TransportError 的 0–7 三语言对齐。"""
    cpp_def = os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "result.h")
    go_def = os.path.join(TYKE_GO, "common", "tyke_result.go")
    rust_def = os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs")
    with open(cpp_def, encoding="utf-8", errors="replace") as f:
        cpp_text = f.read()
    with open(go_def, encoding="utf-8", errors="replace") as f:
        go_text = f.read()
    with open(rust_def, encoding="utf-8", errors="replace") as f:
        rust_text = f.read()

    cpp_body = re.search(r"enum\s+class\s+InternalErrorCode[^{]*\{(.*?)\}", cpp_text, re.S)
    if not cpp_body:
        fail(f"{rel(cpp_def)}: 找不到 InternalErrorCode 枚举")
        return
    # 前 8 个成员必须是显式数值 0..7。
    cpp_pairs = re.findall(r"\b(k[A-Za-z0-9]+)\s*=\s*(\d+)", cpp_body.group(1))
    head = [(n, int(v)) for n, v in cpp_pairs][:8]
    expected = ["kNone", "kConnectFailed", "kWriteFailed", "kReadTimeout",
                "kPeerClosed", "kProtocolError", "kPoolExhausted", "kNotConnected"]
    if [n for n, _ in head] != expected or [v for _, v in head] != list(range(8)):
        fail(f"{rel(cpp_def)}: InternalErrorCode 前 8 个成员必须是 {expected} = 0..7，实际 {head}")

    go_pairs = re.findall(r"\bTransportError[A-Za-z0-9]+\s+TransportErrorCode\s*=\s*(\d+)", go_text)
    if [int(v) for v in go_pairs][:8] != list(range(8)):
        fail(f"{rel(go_def)}: Go TransportErrorCode 数值必须从 0 起连续，实际 {go_pairs}")

    rust_pairs = rust_enum_pairs(rust_text, "TransportError")
    expected_rust = ["None", "ConnectFailed", "WriteFailed", "ReadTimeout",
                     "PeerClosed", "ProtocolError", "PoolExhausted", "NotConnected"]
    if rust_pairs is None:
        fail(f"{rel(rust_def)}: 找不到 TransportError 枚举")
    elif [n for n, _ in rust_pairs][:8] != expected_rust or [v for _, v in rust_pairs][:8] != list(range(8)):
        fail(f"{rel(rust_def)}: TransportError 前 8 个成员必须是 {expected_rust} = 0..7，实际 {rust_pairs}")


def check_business_internal_split() -> None:
    """两套错误码不越界：业务码只在 core 边界转成内部码，内部码不进元数据。"""
    include_root = os.path.join(TYKE_CPP, "tyke", "include", "tyke")
    src_root = os.path.join(TYKE_CPP, "tyke", "src", "tyke")

    # 1) result.h 不得引用业务码 StatusCode（分层：common 不依赖 core 语义）。
    result_h = os.path.join(include_root, "common", "result.h")
    with open(result_h, encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            stripped = line.strip()
            if stripped.startswith(("*", "//", "/*")):
                continue  # 注释里解释两套码的分工是允许的
            if "StatusCode" in line:
                fail(f"{rel(result_h)}:{lineno}: result.h 不得引用业务码 StatusCode（两套码必须分开）")

    # 2) ToStatusCode( 只允许出现在映射实现与 core 边界（回包）代码里。
    allowed = (
        "core/error_mapping.cpp",
        "core/data_handler.cpp",
        "core/request.cpp",
        "core/response.cpp",
        "core/request_stub.cpp",
        "core/framework.cpp",
    )
    for path in iter_files(src_root, (".cpp", ".h")):
        r = rel(path)
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        if "ToStatusCode(" in text and not any(r.endswith(a) for a in allowed):
            fail(f"{r}: ToStatusCode() 只允许在错误映射与回包边界使用")

    # 3) 元数据序列化层不得出现内部码（内部码不序列化、不上线路）。
    for name in ("request_metadata.cpp", "response_metadata.cpp", "request_metadata.h", "response_metadata.h"):
        path = os.path.join(src_root, "core", name)
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            if "InternalErrorCode" in f.read():
                fail(f"{rel(path)}: 元数据序列化不得携带内部错误码")


def check_no_throw_in_library() -> None:
    """公开 API 不抛异常：库内不得出现 throw（try/catch 仍允许，用于兜住第三方异常）。"""
    for root in (os.path.join(TYKE_CPP, "tyke", "include"), os.path.join(TYKE_CPP, "tyke", "src")):
        for path in iter_files(root, (".h", ".hpp", ".cpp")):
            with open(path, encoding="utf-8", errors="replace") as f:
                for lineno, line in enumerate(f, 1):
                    stripped = line.strip()
                    if stripped.startswith(("*", "//", "/*")):
                        continue
                    if re.search(r"\bthrow\b", line):
                        fail(f"{rel(path)}:{lineno}: 库内不得 throw（失败请用 Status/Result 返回）")



def check_protocol_layer() -> None:
    """协议层必须自洽且可复用：不得依赖传输层或业务层。

    `tyke/protocol/` 是"字节 ↔ 逻辑消息"的唯一定义处（帧、分片、批量、协议头）。
    它要能被离线工具（日志重放、对拍脚本）单独用，因此不能反向依赖 I/O 或路由。
    """
    include_root = os.path.join(TYKE_CPP, "tyke", "include", "tyke")
    src_root = os.path.join(TYKE_CPP, "tyke", "src", "tyke")
    for root in (os.path.join(include_root, "protocol"), os.path.join(src_root, "protocol")):
        for path in iter_files(root, (".h", ".hpp", ".cpp")):
            with open(path, encoding="utf-8", errors="replace") as f:
                for lineno, line in enumerate(f, 1):
                    if not line.lstrip().startswith("#"):
                        continue
                    if re.search(r'#\s*include\s+"tyke/(ipc|core)/', line):
                        fail(f"{rel(path)}:{lineno}: protocol 层不得 include ipc/core（协议必须可独立复用）")


def check_core_does_not_depend_on_transport_details() -> None:
    """业务层公开头不得依赖传输层类型（唯一例外：framework.h 管服务端生命周期）。

    依赖方向必须保持 common → protocol → ipc → core 的**单向**链：
      - core 的公开头里只有 framework.h 允许 include ipc（它负责进程级服务端的启停）；
      - 其他 core 头（request/response/data_handler/transceiver/metrics/...）必须
        用 common 的词汇（ClientId / ConsumeResult / ByteRecvCallback）表达。
    """
    include_root = os.path.join(TYKE_CPP, "tyke", "include", "tyke")
    allowed = {"tyke/include/tyke/core/framework.h"}
    for path in iter_files(os.path.join(include_root, "core"), (".h", ".hpp")):
        r = rel(path)
        if r in allowed:
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if not line.lstrip().startswith("#"):
                    continue
                if re.search(r'#\s*include\s+"tyke/ipc/', line):
                    fail(f"{r}:{lineno}: core 公开头不得 include 传输层头（改用 common 词汇；"
                         f"仅 framework.h 例外）")


def check_transport_has_no_protocol_logic() -> None:
    """传输层平台实现不得解析协议：帧/分片/批量只能通过 IFrameConsumer。

    这是本层的**核心约束**：平台文件（IOCP/epoll 两套 I/O）只搬字节；
    一旦它们再次出现"从字节流里切帧/重组分片/拆批量帧"的逻辑，说明协议语义
    又渗回 I/O 层了——换一种编码就得改三个后端。
    """
    src_root = os.path.join(TYKE_CPP, "tyke", "src", "tyke", "ipc")
    # 只约束**读方向**（消息边界、分片重组、批量原子性都在这里，语义最重）。
    # 写方向的封帧（加 5B 帧头 + 按 64KB 切片）目前仍在传输层，见下面的说明；
    # 允许它不违反本规则，但必须集中在 Write/SendToClient 两个入口附近。
    forbidden = ("FrameParser::ExtractFrameAt", "FragmentReassembler",
                 "ProcessServerFrames", "ProcessClientFrames", "ParseBatchPayload")
    for path in iter_files(src_root, (".cpp",)):
        name = os.path.basename(path)
        if not (name.startswith("ipc_platform_") or name in ("ipc_server.cpp", "ipc_client.cpp")):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                stripped = line.strip()
                if stripped.startswith(("*", "//", "/*")):
                    continue
                for token in forbidden:
                    if token in line:
                        fail(f"{rel(path)}:{lineno}: 传输层不得出现协议逻辑 `{token}`"
                             f"（应通过 IFrameConsumer 交给 protocol 层）")


def check_go_protocol_layer() -> None:
    """Go：protocol 包不得 import ipc/core；core 不得 import ipc。

    Go 侧与 C++ 同构：`protocol` 是字节↔消息，`ipc` 是传输+门面，`core` 是业务。
    """
    module = "github.com/cppbugboy/tyke-go"
    proto_dir = os.path.join(TYKE_GO, "protocol")
    for path in iter_files(proto_dir, (".go",)):
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for forbidden in (f"{module}/ipc", f"{module}/core"):
            if f'"{forbidden}"' in text:
                fail(f"{rel(path)}: protocol 层不得 import {forbidden}")

    core_dir = os.path.join(TYKE_GO, "core")
    for path in iter_files(core_dir, (".go",)):
        r = rel(path)
        # framework.go 负责进程级服务端的启停，与 C++ 的 framework.h 同属例外。
        # *_test.go 是集成测试，跑真实传输是它们的职责，不受本规则约束。
        if r.endswith("core/framework.go") or r.endswith("_test.go"):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        if f'"{module}/ipc"' in text:
            fail(f"{r}: core 不得 import ipc（改用 common 词汇 / Channel 接口；"
                 f"仅 framework.go 例外）")


def check_go_transport_has_no_protocol_logic() -> None:
    """Go：ipc 的平台/读循环文件不得直接解析帧与分片（只能经 FrameConsumer）。

    与 C++ 同一条约束：传输层只搬字节。允许发送侧封帧（加帧头/切片），
    禁止接收侧切帧、重组分片、拆批量。
    """
    ipc_dir = os.path.join(TYKE_GO, "ipc")
    forbidden = ("ExtractFrame(", "FragmentReassembly", "ParseFragmentHeader(",
                 "ParseBatchPayload(", "ApplyFragment(")
    # dispatch_policy.go 是本规则的**显式豁免**：批量帧必须整帧入队、排空时才
    # 拆分（否则会出现半套消息），这条语义天然需要协议解析。除它之外，任何
    # 传输/读循环文件都不得自行解析。
    targets = ("ipc_platform_common.go", "ipc_client_common.go", "ipc_platform_linux.go",
               "ipc_platform_unix.go", "ipc_platform_win.go", "ipc_platform_win_afunix.go",
               "ipc_platform_win_pipe.go")
    for name in targets:
        path = os.path.join(ipc_dir, name)
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                stripped = line.strip()
                if stripped.startswith("//"):
                    continue
                for token in forbidden:
                    if token in line:
                        fail(f"{rel(path)}:{lineno}: 传输层不得出现协议解析 `{token}`"
                             f"（应通过 common.FrameConsumer 交给 protocol 层）")

# ---------------------------------------------------------------------------
# PROTOCOL.md 权威规范漂移检查（Item 1 / Item 2 验收入口）
# ---------------------------------------------------------------------------

# §10 映射中要求存在的稳定需求 ID（协议头、版本、消息、状态、内容、帧、分片、批量、限额、元数据、传输、默认值、版本分离、文档自身）。
REQUIRED_PROTOCOL_IDS = (
    "TYKE-PROTO-HDR-001",
    "TYKE-PROTO-HDR-002",
    "TYKE-PROTO-RES-001",
    "TYKE-PROTO-VER-001",
    "TYKE-PROTO-MSG-001",
    "TYKE-PROTO-STA-001",
    "TYKE-PROTO-CONTENT-001",
    "TYKE-PROTO-FRAME-001",
    "TYKE-PROTO-LIMIT-001",
    "TYKE-PROTO-BATCH-001",
    "TYKE-PROTO-FRAG-001",
    "TYKE-PROTO-META-001",
    "TYKE-PROTO-META-002",
    "TYKE-PROTO-TRANSPORT-001",
    "TYKE-PROTO-TRANSPORT-002",
    "TYKE-PROTO-TRANSPORT-003",
    "TYKE-PROTO-DEFAULTS-001",
    "TYKE-PROTO-VERSION-001",
    "TYKE-PROTO-DOC-001",
    "TYKE-PROTO-ERR-001",
)


def _read(path: str) -> str:
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def _protocol_text() -> str:
    return _read(PROTOCOL_MD)


def _proto_section(text: str, title: str) -> str:
    """取 `## ... title` 到下一个 `## ` 之间的正文（标题按前缀匹配）。"""
    m = re.search(rf"^##\s+[^\n]*{re.escape(title)}[^\n]*\n(.*?)(?=^##\s+|\Z)", text, re.M | re.S)
    return m.group(1) if m else ""


def _proto_status_table(text: str) -> dict[int, str]:
    """解析 §3 状态码表：数值 -> 名称（中文名或标识符）。"""
    sec = _proto_section(text, "状态码")
    rows: dict[int, str] = {}
    for line in sec.splitlines():
        m = re.match(r"^\|\s*([^|]+)\|\s*(\d+)\s*\|", line)
        if m:
            name = m.group(1).strip()
            if name in ("名称", "---") or name.startswith("-"):
                continue
            rows[int(m.group(2))] = name
    return rows


def _proto_retryable(text: str) -> set[int]:
    """从 §3 可重试分类行提取可重试状态码集合（只取“为可重试”之前的部分）。"""
    sec = _proto_section(text, "状态码")
    for line in sec.splitlines():
        if "可重试分类" in line and "为可重试" in line:
            head = line.split("为可重试", 1)[0]
            return {int(x) for x in re.findall(r"`(\d+)\s+[^`]+`", head)}
    return set()


def _proto_defaults_table(text: str) -> dict[str, str]:
    """解析 §8 常量表的 常量名 -> 数值文本（去掉空白）。"""
    sec = _proto_section(text, "默认常量")
    rows: dict[str, str] = {}
    for line in sec.splitlines():
        if not line.startswith("|"):
            continue
        cols = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cols) < 2:
            continue
        if cols[0] in ("常量", "------------------") or cols[0].startswith("-"):
            continue
        rows[cols[0]] = cols[1]
    return rows


def _proto_messages(text: str) -> dict[int, str]:
    sec = _proto_section(text, "消息类型")
    rows: dict[int, str] = {}
    for line in sec.splitlines():
        m = re.match(r"^\|\s*([^|]+)\|\s*(\d+)\s*\|", line)
        if m and m.group(1).strip() not in ("名称",):
            rows[int(m.group(2))] = m.group(1).strip()
    return rows


def check_protocol_doc_location() -> None:
    """权威规范必须位于仓库根 PROTOCOL.md，且三侧不得有副本；三侧 README 引用它。"""
    if not os.path.isfile(PROTOCOL_MD):
        fail(f"权威规范缺失：{PROTOCOL_MD}")
        return
    # 三侧目录里不得出现第二份 PROTOCOL*.md（vendor/target 除外）
    for root in (TYKE_CPP, TYKE_GO, TYKE_RUST):
        if not os.path.isdir(root):
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if d not in ("vendor", "target", ".git", "out")]
            for name in filenames:
                if re.match(r"^PROTOCOL.*\.md$", name, re.I):
                    fail(f"{rel(os.path.join(dirpath, name))}: 三侧目录内不得有协议规范副本（唯一权威在仓库根 PROTOCOL.md）")
    for root, label in ((TYKE_CPP, "tyke-cpp"), (TYKE_GO, "tyke-go"), (TYKE_RUST, "tyke-rust")):
        readme = os.path.join(root, "README.md")
        if not os.path.isfile(readme):
            fail(f"{label}: 缺少 README.md")
            continue
        text = _read(readme)
        if "PROTOCOL.md" not in text:
            fail(f"{rel(readme)}: README 必须链接/引用根目录 PROTOCOL.md")
    # 头部表格禁止再出现旧的 0x0C 8 uint32[2] 错误布局
    proto = _protocol_text()
    if "0x0C    8" in proto or "uint32[2]" in proto.replace("`uint32[2]`", ""):
        # 仅允许在变更日志/说明段落中以被标注的历史错误形式出现
        for lineno, line in enumerate(proto.splitlines(), 1):
            if re.search(r"0x0C\s+8|uint32\[2\]", line) and "误写" not in line and "早期版本" not in line:
                fail(f"PROTOCOL.md:{lineno}: 仍残留旧的 reserved[2] 布局描述（应为 reserved[0..2] 三个 uint32）")
    if "reserved[0..2]" not in proto and "reserved[0]" not in proto:
        fail("PROTOCOL.md: 缺少 reserved[0] 版本字段说明")


def check_protocol_doc_drift() -> None:
    """PROTOCOL.md 与三侧代码常量/枚举逐项比对（版本、上限、状态码、消息类型、默认值）。"""
    if not os.path.isfile(PROTOCOL_MD):
        fail(f"无法读取权威规范：{PROTOCOL_MD}")
        return
    proto = _protocol_text()
    cpp_def = _read(os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "tyke_def.h"))
    cpp_limits = _read(os.path.join(TYKE_CPP, "tyke", "include", "tyke", "common", "protocol_limits.h"))
    cpp_ipc = _read(os.path.join(TYKE_CPP, "tyke", "include", "tyke", "ipc", "ipc_def.h")) if os.path.isfile(
        os.path.join(TYKE_CPP, "tyke", "include", "tyke", "ipc", "ipc_def.h")) else ""
    go_def = _read(os.path.join(TYKE_GO, "common", "tyke_def.go"))
    go_limits = _read(os.path.join(TYKE_GO, "common", "protocol_limits.go"))
    rust_common = _read(os.path.join(TYKE_RUST, "crates", "common", "src", "lib.rs"))
    rust_frame = _read(os.path.join(TYKE_RUST, "crates", "protocol", "src", "frame.rs"))
    rust_frag = _read(os.path.join(TYKE_RUST, "crates", "protocol", "src", "fragment.rs"))

    def cpp_val(pattern_source: str, name: str) -> int | None:
        m = re.search(rf"\b{name}\s*=\s*([0-9\s*+()/]+);", pattern_source)
        return eval_int_expr(m.group(1)) if m else None

    def go_val(name: str) -> int | None:
        m = re.search(rf"^[ \t]*{name}[ \t]*=[ \t]*([0-9][0-9 \t*+()/]*?)[ \t]*$", go_limits + go_def, re.M)
        return eval_int_expr(m.group(1)) if m else None

    def rust_val(name: str) -> int | None:
        m = re.search(rf"pub\s+const\s+{name}\s*:\s*\w+\s*=\s*([0-9\s*+()/]+);", rust_common)
        return eval_int_expr(m.group(1)) if m else None

    # --- 协议版本：文档 §8 "当前协议版本" 与三侧常量一致 ---
    defaults = _proto_defaults_table(proto)
    if not defaults:
        fail("PROTOCOL.md: 无法解析 §8 默认常量表")
    else:
        ver_cell = defaults.get("当前协议版本", "")
        m = re.search(r"(\d+)", ver_cell)
        doc_ver = int(m.group(1)) if m else None
        versions = {
            "C++": cpp_val(cpp_def + cpp_limits, "kProtocolVersion"),
            "Go": go_val("ProtocolVersion"),
            "Rust": rust_val("PROTOCOL_VERSION"),
        }
        if doc_ver is None:
            fail("PROTOCOL.md §8: 缺少/无法解析 当前协议版本")
        for impl, val in versions.items():
            if val is None:
                fail(f"无法读取 {impl} 协议版本常量")
            elif val != doc_ver:
                fail(f"协议版本漂移：PROTOCOL.md={doc_ver} vs {impl}={val}")
        # 状态码 VersionMismatch 必须存在且数值为 10（文档 §3、三侧枚举）
        status_rows = _proto_status_table(proto)
        vm = [code for code, name in status_rows.items() if "版本不兼容" in name]
        if vm != [10]:
            fail(f"PROTOCOL.md §3: 版本不兼容状态码应为 10，实际 {vm}")
        for impl, text, ident in (
            ("C++", cpp_def, r"kVersionMismatch\s*=\s*10"),
            ("Go", go_def, r"StatusVersionMismatch\s+StatusCode\s*=\s*10"),
            ("Rust", rust_common, r"VersionIncompatible\s*=\s*10"),
        ):
            if not re.search(ident, text):
                fail(f"{impl}: 缺少/错误 VersionMismatch/VersionIncompatible=10 定义")

    # --- §8 常量表逐项数值 vs 三侧代码（仅比对可解析的数值项） ---
    def doc_int(label: str) -> int | None:
        cell = defaults.get(label, "")
        # 允许 "5000 毫秒" / "256 KiB（262144 字节）" / "1024 条" / "64 字符（仅...）"
        m = re.search(r"（(\d+)\s*字节）", cell)
        if m:
            return int(m.group(1))
        m = re.search(r"(\d+)", cell)
        return int(m.group(1)) if m else None

    const_rows = [
        ("默认请求超时", "kDefaultTimeoutMs", "DefaultTimeoutMs", "DEFAULT_TIMEOUT_MS"),
        ("默认缓冲区大小", "kDefaultBufferSize", "DefaultBufferSize", None),
        ("协议头部大小", "kProtocolHeaderSize", "ProtocolHeaderSize", "PROTOCOL_HEADER_SIZE"),
        ("当前协议版本", "kProtocolVersion", "ProtocolVersion", "PROTOCOL_VERSION"),
        ("元数据长度上限", "kProtocolMaxMetadataLen", "MaxMetadataLen", "MAX_METADATA_LEN"),
        ("内容长度上限", "kProtocolMaxContentLen", "MaxContentLen", "MAX_CONTENT_LEN"),
        ("单帧载荷上限", "kProtocolMaxFramePayloadLen", "MaxFramePayloadLen", "MAX_FRAME_PAYLOAD_LEN"),
        ("重组后逻辑消息上限", "kProtocolMaxMessageLen", "MaxMessageLen", "MAX_MESSAGE_LEN"),
        ("分片块大小", "kProtocolFragmentChunkSize", "FragmentChunkSize", "FRAGMENT_CHUNK_SIZE"),
        ("批量帧子消息上限", "kProtocolMaxBatchCount", "MaxBatchCount", "MAX_BATCH_COUNT"),
    ]
    for label, cpp_name, go_name, rust_name in const_rows:
        want = doc_int(label)
        if want is None:
            fail(f"PROTOCOL.md §8: 无法解析常量 {label}")
            continue
        c = cpp_val(cpp_def + cpp_limits, cpp_name)
        g = go_val(go_name)
        r = rust_val(rust_name) if rust_name else None
        if c is None:
            fail(f"无法读取 C++ 常量 {cpp_name}（文档 {label}={want}）")
        elif c != want:
            fail(f"PROTOCOL.md 漂移：{label} 文档={want} vs C++ {cpp_name}={c}")
        if g is None:
            fail(f"无法读取 Go 常量 {go_name}（文档 {label}={want}）")
        elif g != want:
            fail(f"PROTOCOL.md 漂移：{label} 文档={want} vs Go {go_name}={g}")
        if rust_name:
            if r is None:
                fail(f"无法读取 Rust 常量 {rust_name}（文档 {label}={want}）")
            elif r != want:
                fail(f"PROTOCOL.md 漂移：{label} 文档={want} vs Rust {rust_name}={r}")

    # --- §3 状态码表 vs 三侧枚举 ---
    doc_status = _proto_status_table(proto)
    cpp_enum = re.search(r"enum\s+class\s+StatusCode[^{]*\{(.*?)\}", cpp_def, re.S)
    cpp_status = {int(v): n for n, v in re.findall(r"\b(k[A-Za-z0-9]+)\s*=\s*(\d+)", cpp_enum.group(1))} if cpp_enum else {}
    rust_status = {v: n for n, v in (rust_enum_pairs(rust_common, "StatusCode") or [])}
    go_status = {int(v): n for n, v in re.findall(r"\b(Status[A-Za-z0-9]+)\s+StatusCode\s*=\s*(\d+)", go_def)}
    for impl, got in (("C++", cpp_status), ("Go", go_status), ("Rust", rust_status)):
        if set(got) != set(doc_status):
            fail(f"PROTOCOL.md §3 状态码集合与 {impl} 不一致：文档 {sorted(doc_status)} vs {impl} {sorted(got)}")
    # 文档可重试集合 vs Rust is_retryable（三侧由已有 parity 检查约束）
    doc_retry = _proto_retryable(proto)
    if doc_retry != {3, 8, 11}:
        fail(f"PROTOCOL.md §3: 可重试集合解析为 {sorted(doc_retry)}，期望 {{3, 8, 11}}")
    m_retry = re.search(r"matches!\(self,\s*([^)]+)\)", rust_common)
    if m_retry:
        rust_retry = {int(x) for x in re.findall(r"StatusCode::[A-Za-z]+\s*=>\s*(\d+)", rust_common)}
        # fallback: 若 matches 写的是成员名而不是数值，则按 rust 状态码表解析
        if not rust_retry:
            members = set(re.findall(r"StatusCode::([A-Za-z0-9_]+)", m_retry.group(1)))
            by_name = {n: v for v, n in rust_status.items()}
            rust_retry = {by_name[n] for n in members if n in by_name}
        if rust_retry and rust_retry != doc_retry:
            fail(f"PROTOCOL.md §3 可重试集合 {sorted(doc_retry)} vs Rust is_retryable {sorted(rust_retry)}")

    # --- §2 消息类型表 vs 三侧 ---
    doc_msgs = _proto_messages(proto)
    cpp_msg_enum = re.search(r"enum\s+class\s+MessageType[^{]*\{(.*?)\}", cpp_def, re.S)
    cpp_msgs = {int(v) for _, v in re.findall(r"\b(k[A-Za-z0-9]+)\s*=\s*(\d+)", cpp_msg_enum.group(1))} if cpp_msg_enum else set()
    go_msgs = {int(v) for v in re.findall(r"\bMessageType[A-Za-z0-9]+\s+MessageType\s*=\s*(\d+)", go_def)}
    rust_msgs = {v for _, v in (rust_enum_pairs(rust_common, "MessageType") or [])}
    for impl, got in (("C++", cpp_msgs), ("Go", go_msgs), ("Rust", rust_msgs)):
        if got != set(doc_msgs):
            fail(f"PROTOCOL.md §2 消息类型集合与 {impl} 不一致：文档 {sorted(doc_msgs)} vs {impl} {sorted(got)}")

    # --- 帧类型常量 vs 文档 §5 ---
    frame_doc_types = set()
    sec5 = _proto_section(proto, "帧格式")
    for m in re.finditer(r"\|\s*(数据帧|分片帧|批量帧)\s*\|\s*(0x[0-9A-Fa-f]+)", sec5):
        frame_doc_types.add(int(m.group(2), 16))
    rust_frame_types = set()
    for m in re.finditer(r"pub\s+const\s+FRAME_TYPE_[A-Z]+\s*:\s*u8\s*=\s*(0x[0-9A-Fa-f]+)", rust_frame):
        rust_frame_types.add(int(m.group(1), 16))
    if rust_frame_types and frame_doc_types and rust_frame_types != frame_doc_types:
        fail(f"PROTOCOL.md §5 帧类型 {sorted(frame_doc_types)} vs Rust FRAME_TYPE_* {sorted(rust_frame_types)}")
    if "FRAGMENT_HEADER_SIZE" in rust_frag and not re.search(r"FRAGMENT_HEADER_SIZE\s*:\s*usize\s*=\s*8", rust_frag):
        fail("Rust fragment.rs: FRAGMENT_HEADER_SIZE 应为 8")
    # 文档头部 28B 与 reserved 三个 uint32 的说明
    if "reserved[0]" not in proto or "reserved[2]" not in proto:
        fail("PROTOCOL.md §1: 头部说明必须覆盖 reserved[0]（版本）到 reserved[2]")
    # 文档里不应再出现 "两侧实现"/"两个实现" 之类的旧措辞（本行之外）
    for lineno, line in enumerate(proto.splitlines(), 1):
        if ("两侧实现必须一致" in line) or ("两个实现与本文档同步修改" in line):
            fail(f"PROTOCOL.md:{lineno}: 仍使用旧的两侧实现措辞（三侧同步）")


def check_protocol_case_coverage() -> None:
    """§10 需求 ID 与 wire/cases.json 一一映射：所有 ID 存在、每条用例有合法 ID、无未映射 ID。"""
    if not os.path.isfile(PROTOCOL_MD):
        fail(f"无法读取权威规范：{PROTOCOL_MD}")
        return
    proto = _protocol_text()
    sec10 = _proto_section(proto, "可执行需求 ID")
    mapped_ids = set(re.findall(r"TYKE-PROTO-[A-Z]+-\d+", sec10))
    if not mapped_ids:
        fail("PROTOCOL.md §10: 未找到需求 ID 映射表")
        return
    missing_required = [i for i in REQUIRED_PROTOCOL_IDS if i not in mapped_ids]
    if missing_required:
        fail(f"PROTOCOL.md §10: 缺少稳定需求 ID：{', '.join(missing_required)}")
    cases_path = os.path.join(TYKE_CPP, "tests", "wire", "cases.json")
    if not os.path.isfile(cases_path):
        fail(f"缺少 wire 用例：{cases_path}")
        return
    import json
    try:
        doc = json.loads(_read(cases_path))
    except Exception as exc:
        fail(f"wire/cases.json 解析失败：{exc}")
        return
    cases = doc.get("cases", [])
    case_ids = set()
    names = set()
    for case in cases:
        name = case.get("name", "<unnamed>")
        if name in names:
            fail(f"wire/cases.json: 用例名重复 {name}")
        names.add(name)
        req = case.get("requirement")
        if not isinstance(req, str) or not req.startswith("TYKE-PROTO-"):
            fail(f"wire/cases.json: 用例 {name} 缺少合法 requirement（TYKE-PROTO-*）")
            continue
        case_ids.add(req)
        if req not in mapped_ids:
            fail(f"wire/cases.json: 用例 {name} 的 requirement {req} 不在 PROTOCOL.md §10 映射表中")
        if not isinstance(case.get("expect"), dict):
            fail(f"wire/cases.json: 用例 {name} 的 expect 必须为对象（严格模式禁止 null）")
    # 每个映射 ID 至少有一条 wire 用例或 arch 检查/语言测试标记覆盖；纯静态 ID 在 §10 中写明验收项
    wire_expected_ids = {
        "TYKE-PROTO-HDR-001", "TYKE-PROTO-HDR-002", "TYKE-PROTO-RES-001", "TYKE-PROTO-VER-001",
        "TYKE-PROTO-MSG-001", "TYKE-PROTO-CONTENT-001", "TYKE-PROTO-META-001",
        "TYKE-PROTO-META-002",
        "TYKE-PROTO-LIMIT-001", "TYKE-PROTO-ERR-001",
    }
    missing_cases = sorted(wire_expected_ids - case_ids)
    if missing_cases:
        fail(f"wire/cases.json: 缺少需求 ID 对应的可执行用例：{', '.join(missing_cases)}")
    # §10 表格里的每个 ID 必须在正文/用例中可追踪（已由 mapped_ids 保证）
    # 文档 §10 不能漏掉正文出现的任何 TYKE-PROTO-* ID
    body_ids = set(re.findall(r"TYKE-PROTO-[A-Z]+-\d+", proto)) - mapped_ids
    # 正文里出现的 ID 必须都在映射表（允许变更日志历史提及除外）
    for lineno, line in enumerate(proto.splitlines(), 1):
        if "变更日志" in line:
            continue
        for rid in re.findall(r"TYKE-PROTO-[A-Z]+-\d+", line):
            if rid not in mapped_ids and "v1.5" not in line:
                fail(f"PROTOCOL.md:{lineno}: 需求 ID {rid} 未出现在 §10 映射表")

    # 语义/往返用例（encode/decode/re-encode）与解码对拍解耦，但同样受需求 ID 与命名唯一性约束。
    semantic_path = os.path.join(TYKE_CPP, "tests", "wire", "semantic_cases.json")
    if os.path.isfile(semantic_path):
        try:
            semantic_doc = json.loads(_read(semantic_path))
        except Exception as exc:
            fail(f"wire/semantic_cases.json 解析失败：{exc}")
            return
        semantic_cases = semantic_doc.get("cases", [])
        if not isinstance(semantic_cases, list) or not semantic_cases:
            fail("wire/semantic_cases.json: cases 必须为非空数组")
            return
        seen = set()
        covered = set()
        for case in semantic_cases:
            name = case.get("name", "<unnamed>")
            if name in seen:
                fail(f"wire/semantic_cases.json: 用例名重复 {name}")
            seen.add(name)
            req = case.get("requirement")
            if not isinstance(req, str) or not req.startswith("TYKE-PROTO-"):
                fail(f"wire/semantic_cases.json: 用例 {name} 缺少合法 requirement（TYKE-PROTO-*）")
                continue
            covered.add(req)
            if req not in mapped_ids:
                fail(f"wire/semantic_cases.json: 用例 {name} 的 requirement {req} 不在 PROTOCOL.md §10 映射表中")
            if not isinstance(case.get("expect"), dict):
                fail(f"wire/semantic_cases.json: 用例 {name} 的 expect 必须为对象")
            if case.get("kind") not in ("roundtrip", "reject"):
                fail(f"wire/semantic_cases.json: 用例 {name} 的 kind 必须为 roundtrip 或 reject")
            if not isinstance(case.get("hex"), str) or not case.get("hex"):
                fail(f"wire/semantic_cases.json: 用例 {name} 缺少 hex")
        if "TYKE-PROTO-META-002" not in covered:
            fail("wire/semantic_cases.json: 缺少 TYKE-PROTO-META-002 用例")
        # 互为收发方必须覆盖三对方向（cpp/go/rust 两两）
        dirs = {tuple(sorted(c.get("pair", []))) for c in semantic_cases if isinstance(c.get("pair"), list)}
        for a, b in (("cpp", "go"), ("cpp", "rust"), ("go", "rust")):
            if (a, b) not in dirs:
                fail(f"wire/semantic_cases.json: 缺少 {a} ↔ {b} 收发方向用例")


CHECKS = [
    ("C++ 头文件依赖方向", check_cpp_include_direction),
    ("C++ 实现依赖方向", check_cpp_src_direction),
    ("C++ 头/源文件布局", check_cpp_header_source_layout),
    ("Go import 方向", check_go_import_direction),
    ("Rust crate 依赖方向", check_rust_crate_direction),
    ("C++ 协议上限单一来源", check_cpp_protocol_limits),
    ("Go 协议上限单一来源", check_go_protocol_limits),
    ("Rust 协议上限单一来源", check_rust_protocol_limits),
    ("协议上限数值三方一致", check_protocol_limit_values),
    ("StatusCode 跨语言一致", check_status_code_parity),
    ("MessageType 跨语言一致", check_message_type_parity),
    ("公开头文件已聚合", check_websocket_placeholders),
    ("单进程单 IPC 服务端", check_single_global_server),
    ("无 nonstd 依赖", check_no_nonstd),
    ("内部错误码三语言一致", check_internal_error_parity),
    ("业务码/内部码不越界", check_business_internal_split),
    ("库内不抛异常", check_no_throw_in_library),
    ("protocol 层自洽（不依赖 ipc/core）", check_protocol_layer),
    ("core 不依赖传输层类型", check_core_does_not_depend_on_transport_details),
    ("传输层无协议逻辑", check_transport_has_no_protocol_logic),
    ("Go protocol 层自洽", check_go_protocol_layer),
    ("Go 传输层无协议逻辑", check_go_transport_has_no_protocol_logic),
    ("Rust protocol 层自洽", check_rust_protocol_layer),
    ("Rust 传输层无协议逻辑", check_rust_transport_has_no_protocol_logic),
    ("Rust 单进程单业务线程池", check_rust_single_global_pool),
    ("Rust unsafe 仅在平台后端", check_rust_unsafe_contained),
    ("协议版本与文档权威位置", check_protocol_doc_location),
    ("协议文档与实现漂移", check_protocol_doc_drift),
    ("协议需求 ID 与 wire 用例覆盖", check_protocol_case_coverage),
]


def main() -> int:
    parser = argparse.ArgumentParser(description="Tyke 架构回归检查")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    for name, check in CHECKS:
        before = len(failures)
        try:
            check()
        except FileNotFoundError as exc:
            fail(f"{name}: 文件缺失 {exc}")
        if args.verbose:
            status = "OK" if len(failures) == before else f"FAIL ({len(failures) - before})"
            print(f"[{status}] {name}")

    if failures:
        print("\n架构回归检查失败：", file=sys.stderr)
        for item in failures:
            print(f"  - {item}", file=sys.stderr)
        return 1

    print(f"架构回归检查通过（{len(CHECKS)} 项）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
