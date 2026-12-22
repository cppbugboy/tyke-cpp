# 三方字节级对拍（C++ / Go / Rust）

协议契约由三套实现共同遵守，但"**同一段字节，三方是否给出相同结论**"这件事，
任何单一语言的测试都无法证明。真实 socket 的跨语言测试只能覆盖 happy path；
而"坏帧之后该丢多少字节"这类分支在 socket 上几乎无法稳定构造——它恰是
"一边丢弃、一边死等导致流永久失步"这类致命 bug 的温床。

本目录提供**字节层的三方差分测试**，零 I/O、毫秒级、完全可复现。

## 组成

| 文件 | 作用 |
|---|---|
| `wire/cases.json` | 用例集（人类可读，唯一来源） |
| `tests/wire_driver.py` | 驱动器：跑三个 runner，比对结论 |
| `tests/wire_runner.cpp` | C++ runner（判定来自 `DataProc::DecodeRequest`） |
| `tyke-go/cmd/wire_runner` | Go runner（判定来自 `core.DecodeRequest`） |
| `tyke-rust/crates/protocol/examples/wire_runner.rs` | Rust runner（判定来自 `tyke_protocol::Message::decode`） |

## CLI 契约（三个 runner 必须逐字一致）

```
wire_runner decode --hex <HEX>
```

输出单行 JSON：

```json
{"outcome":"ok","consumed":47,"discard":0,"msg_type":1,
 "metadata_len":17,"metadata_fnv":"0x…","content_len":10,"content_fnv":"0x…"}
{"outcome":"incomplete","consumed":0,"discard":0}
{"outcome":"invalid","consumed":0,"discard":28,"reason":"…"}
```

- `consumed`：成功时应消费的字节数；其它情况为 0。
- `discard`：非法时应丢弃的字节数；其它情况为 0。**这个字段最重要**：
  它决定坏数据之后能否重新同步。
- `*_fnv`：FNV-1a 64，算在**输入缓冲的原始切片**上（不做重新序列化）。
  这样 Go 的 JSON HTML 转义（`<>&` → `\u003c…`）、浮点格式化差异都不会干扰比对。
- `reason` 只给人看，**不参与比较**。

## 用法

```bash
# 三方对拍（run_all.py 里的 wire 套件会自动构建并调用）
python tyke-cpp/tests/wire_driver.py \
    --cpp tyke-cpp/build_msvc/tests/Release/tyke_wire_runner.exe \
    --go  tyke-cpp/tests/_gobin/wire_runner.exe \
    --rust tyke-rust/target/debug/examples/wire_runner.exe -v
```

单个用例失败时会打印三方的完整输出，便于一眼定位是谁跑偏。

## 用例格式

```json
{
  "name": "bad_magic",
  "kind": "bytes",
  "hex": "584b4554...",
  "expect": { "outcome": "invalid", "discard": 28 },
  "note": "魔数错只丢 28 字节，好让后续字节重新同步"
}
```

- `expect` 为对象 → 三方都必须满足；
- `expect` 为 `null` → **只要求三方一致**，不预设期望（用于"发现未知分歧"，
  发现后请把期望值回填，把一致性固化成契约）；
- `known_divergence` → 已确认的跨语言分歧，驱动器打印 `[KNOWN]` 且**不计失败**，
  修好后应删除该字段、回填 `expect`。

新增用例请覆盖三类：**正例**（各种元数据形态）、**负例**（魔数/版本/超限）、
**边界**（半帧、坏帧头、非法 UTF-8、多余尾部字节）。

## 已修复的跨语言分歧（保留记录，防止回退）

### 元数据含非法 UTF-8：Go 曾静默接受（已修）

发现于本工具初次运行时：

```
meta_invalid_utf8  →  C++: invalid(discard=37)   Rust: invalid(discard=37)   Go: ok(consumed=37)
```

原因：Go 的 `encoding/json` 对字符串里的非法字节**静默替换为 U+FFFD**（不报错），
而 nlohmann（C++）与 serde_json（Rust）都要求合法 UTF-8。按 RFC 8259 §8.1
（JSON 文本必须是 UTF-8），C++/Rust 的行为是对的；后果是一个 Go 客户端只要把非法
字节塞进元数据，就会"Go 服务端收、C++/Rust 服务端断连"。

修法（已合入 `tyke-go/core/data_proc.go`，位于元数据解析前）：

```go
if !utf8.Valid(metaBytes) {
    *dataSize = headerSize + metaLen + contLen   // 丢整帧，而不是等更多数据
    return false
}
```

同时补了两条**反向护栏**，防止"修过头"：

| 用例 | 期望 | 意义 |
|---|---|---|
| `ok_binary_content_invalid_utf8` | `ok` | **内容段是二进制**，非法 UTF-8 必须照收（只有元数据要求 UTF-8） |
| `meta_invalid_utf8_in_key` | `invalid`, discard 35 | 非法字节出现在**键名**上，同样拒收 |

现在 24 条用例三方结论完全一致，无 `known_divergence`。
`known_divergence` 机制仍保留：将来若再发现分歧，可先标注、不阻塞 CI，
但必须在修好后删除标注并回填 `expect`。
