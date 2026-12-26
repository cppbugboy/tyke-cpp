# Tyke IPC 协议规范 v1

本文档是 Tyke IPC 协议的**唯一权威定义**。仓库内的 C++、Go、Rust 三种实现**必须**严格遵守此处定义的数值与格式。

---

## 1. 协议头部

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-HDR-001` | 头部固定 28 字节、各字段偏移与长度如下表，全部多字节整数为小端序 |
| `TYKE-PROTO-HDR-002` | 魔数不等于 `TYKE` 时整帧无效，只丢弃 28 字节头部（后续字节重新当帧头扫描） |
| `TYKE-PROTO-RES-001` | `reserved[0]` 是协议版本；`reserved[1..2]` 编码时写 0，解码时不因非零拒收 |
| `TYKE-PROTO-VER-001` | 协议版本必须严格等于 1；`0` 与其它任何值都整帧拒绝，丢弃 `min(声明总长, 可用字节)`（头部完整时至少 28 字节） |

```
偏移    大小    字段            类型        说明
------  ------  -------------  ----------  -------------------------------------------
0x00    4       魔数            byte[4]     固定值: {'T','Y','K','E'} (0x54594B45)
0x04    4       消息类型        uint32_le   消息类型枚举值（线上保存 u32）
0x08    4       reserved[0]     uint32_le   协议版本，必须等于 1；其它值一律拒绝
0x0C    4       reserved[1]     uint32_le   保留；编码写 0，解码不因非零拒收
0x10    4       reserved[2]     uint32_le   保留；编码写 0，解码不因非零拒收
0x14    4       元数据长度      uint32_le   元数据 JSON 段的字节长度
0x18    4       内容长度        uint32_le   二进制内容段的字节长度
------  ------  -------------  ----------  -------------------------------------------
总计:   28 字节
```

> 说明：`reserved[0..2]` 共 12 字节。本文档早期版本把该行误写为 `0x0C 8 uint32[2]`，
> 与头结构里的 `reserved[3]` 及 28 字节总长矛盾；已按三侧实际结构更正为
> `reserved[0]`（版本）、`reserved[1]`、`reserved[2]` 三个 `uint32`。

传输格式: `[协议头 28B][元数据 JSON (metadata_len B)][内容二进制 (content_len B)]`

所有多字节整数均为**小端序**。

### 1.1 协议版本协商

`协议版本`（`reserved[0]`）是本协议唯一的版本指示位，占用原本就预留的 12 字节中的前 4 字节，**不改变头部长度，也不改变任何既有字段的偏移**。

版本规则（C++ / Go / Rust 三种实现必须一致）：

| 收到的版本 | 处理 |
|---|---|
| `1`（当前版本） | 正常处理 |
| 其它任意值（包括 `0`） | **拒绝**：头部完整但版本不匹配，整帧作废（丢弃 `min(声明总长, 可用字节)`；头部截断时仅丢弃已读头部或保持 incomplete 语义）并记录对端版本号 |

> 不再接受"未版本化"的 `0`：跨版本互通要求通信双方都升级到当前协议。旧进程的帧会被明确拒绝，而不是按新格式静默误读。
>
> 版本不匹配时，服务端还会主动回发一条 `StatusCode = 10`（版本不兼容）的响应并携带原 `msg_uuid`，避免对端等到超时。历史上部分文档/注释把该值误写为 `14`，代码常量与实际线上字节始终为 `10`（见 §3 与变更日志 v1.5）。

## 2. 消息类型

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-MSG-001` | 现役消息类型编号固定为 0–8；未定义编号（如 13、99）不属于现役能力，协议层容忍其数值并保留帧边界，由业务层统一拒绝；请求→响应映射为 1→5、2→6、3→7、4→8 |

| 名称                       | 值   | 说明                       |
| -------------------------- | ---- | -------------------------- |
| 无类型                     | 0    | 未初始化 / 无效             |
| 同步请求                   | 1    | 同步请求，阻塞等待响应       |
| 异步请求(即发即弃)         | 2    | 异步请求，不等待响应         |
| 异步请求(回调模式)         | 3    | 异步请求，通过回调函数接收响应 |
| 异步请求(Future模式)       | 4    | 异步请求，通过 Future 接收响应 |
| 同步响应                   | 5    | 同步请求的响应               |
| 异步响应(即发即弃)         | 6    | 异步请求的响应               |
| 异步响应(回调模式)         | 7    | 回调模式的异步响应           |
| 异步响应(Future模式)       | 8    | Future 模式的异步响应        |

**未定义编号**：`0–8` 之外的 `msg_type` 不属于现役能力。三端协议层仍按通用未知类型帧语义
解析其完整帧/分片/批量边界；业务分发层记录拒绝诊断、消费整条消息且**不临时回包**。批量帧中
遇到未定义编号时只消费该子消息，同批后续合法子消息继续按既有批量语义处理。

## 3. 状态码

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-STA-001` | 业务状态码编号从 0 起连续、当前为 0–12；可重试集合固定为 {3, 8, 11}；`VersionMismatch = 10` |

| 名称           | 值   | 说明           |
| -------------- | ---- | -------------- |
| 无状态         | 0    | 初始状态       |
| 成功           | 1    | 操作成功       |
| 失败           | 2    | 通用错误（无更精确分类时的兜底） |
| 超时           | 3    | 操作超时（可重试） |
| 内容错误       | 4    | 内容类型或载荷非法（重试无效） |
| 路由错误       | 5    | 路由未找到（重试无效） |
| 内部错误       | 6    | 处理器异常 / 框架内部失败 |
| 参数非法       | 7    | 调用方参数错误（重试无效） |
| 对端已断开     | 8    | 连接已关闭（可重试） |
| 无权限         | 9    | 策略拒绝（重试无效） |
| 版本不兼容     | 10   | 协议版本不匹配（需升级对端，重试无效） |
| 过载           | 11   | 背压拒绝（队列满/连接数超限，可延后重试） |
| 不支持         | 12   | 当前实现不支持该操作（重试无效） |

**可重试分类**（`IsRetryableStatus`）：`3 超时`、`8 对端已断开`、`11 过载` 为可重试；
其余（尤其 `4 内容错误`、`7 参数非法`、`9 无权限`、`10 版本不兼容`、`12 不支持`）重试无效。

> **编号从 0 起连续**，新增成员一律追加在末尾，C++ / Go / Rust 三种实现与本文档同步修改。
>
> 每个状态码**都必须真的由实现产出**：定义却不产出的码等于对外承诺了不存在的行为，
> 因此不保留"预留"或"历史"编号。

## 4. 内容类型

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-CONTENT-001` | 内容类型字符串只能是 `text` / `json` / `binary`（省略视同未指定）；metadata 必须是合法 UTF-8 JSON，content 为任意二进制（可为非法 UTF-8） |

| 名称       | 字符串值   | 枚举索引 |
| ---------- | ---------- | -------- |
| 文本       | "text"     | 0        |
| JSON       | "json"     | 1        |
| 二进制     | "binary"   | 2        |

## 5. 帧格式（传输层）

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-FRAME-001` | 帧头 5 字节：`total_len u32le = 1 + 载荷长度`、`frame_type u8`；帧类型 0x03/0x04/0x05；最大帧载荷 1 MiB |
| `TYKE-PROTO-LIMIT-001` | metadata 上限 256 KiB、content/单帧/重组消息上限 1 MiB、分片块 64 KiB、批量 1024 条；发送端编码阶段做同样校验；解码端先做 64 位宽算术的总长校验（见 §5.1） |
| `TYKE-PROTO-BATCH-001` | 批量帧载荷为长度前缀子消息序列；子消息数 1–1024、每个子消息为完整逻辑消息且 ≤ 1 MiB |
| `TYKE-PROTO-FRAG-001` | 分片载荷 `[total u32le][offset u32le][chunk]`；接收端强制校验 offset 精确等于已接收字节数、total 中途不变，违规视为协议错误并关闭连接 |
| `TYKE-PROTO-ERR-001` | 帧解码三态（ok / incomplete / invalid）与传输/SDK 错误分类、消费语义见 §5.2；错误码 0–21 三侧数值一致，SDK 包装层必须保留机器可读错误码 |

```
偏移    大小              字段        类型        说明
------  -----------------  ----------  ----------  -------------------------------------------
0x00    4                 总长度       uint32_le   1 + 载荷长度
0x04    1                 帧类型       uint8       数据帧(0x03) / 分片帧(0x04) / 批量帧(0x05)
0x05    总长度 - 1         载荷         byte[]      帧载荷（明文）
------  -----------------  ----------  ----------  -------------------------------------------
```

最大帧载荷: **1 MiB**（1048576 字节）

### 帧类型

| 名称       | 值     | 说明                              |
| ---------- | ------ | --------------------------------- |
| 数据帧     | 0x03   | 明文数据帧                         |
| 分片帧     | 0x04   | 分片数据块（用于超大消息传输）       |
| 批量帧     | 0x05   | 批量帧（载荷为多个子消息，见下）     |

### 批量帧载荷格式

批量帧把多条完整逻辑消息合并为一条帧，减少系统调用次数。载荷为多个以长度前缀分隔的子消息：

```
[4B 子消息长度 (小端序)][子消息 1][4B 子消息长度][子消息 2]...
```

其中每个子消息是一条**完整逻辑消息**（28B 协议头 + metadata JSON + content），而非传输帧。子消息数量上限 1024，单个子消息 ≤ 1 MiB（防 DoS 放大）。

### 分片载荷格式

单条消息超过 64 KiB 时，会自动分割为多个分片帧。每个分片帧的载荷结构为：

```
[4B 总大小 (小端序)][4B 偏移量 (小端序)][数据块]
```

- `总大小`: 原始消息的总字节数
- `偏移量`: 当前数据块在原始消息中的字节偏移
- `数据块`: 分片数据内容

接收端按偏移量重组所有分片，当已接收字节数等于总大小时，交付完整消息。

**分片连续性要求（强制）**：接收端必须校验 `偏移量` 精确等于"已接收字节数"，且同一消息的 `总大小` 中途不得变化。不满足即视为协议错误并关闭连接。

> 只累加"已接收字节数"再比较是否等于 `总大小` 是不够的：**重复分片**（偏移量回退）和**空洞分片**（偏移量跳跃）都能让累加值凑巧等于总大小，把一段错位数据当成完整消息交付。因此连续性校验是强制要求，C++ / Go / Rust 三种实现语义一致（由 `arch_guard.py` 与三侧单元测试、跨语言对拍共同锁定）。

### 5.1 长度上限分工（矩阵）

"256 KiB / 1 MiB"有多个**不同**的上限，判一条数据是否合法必须逐层检查，不得混用：

| 层 | 上限 | 约束对象 | 超出时的处理 |
|---|---|---|---|
| 逻辑消息 / 内部协议头 | 28 B 头 + metadata + content ≤ **1 MiB**（`MAX_MESSAGE_LEN`） | 整条逻辑消息（分片重组后、批量子消息内同样是完整逻辑消息） | 编码：返回 `MessageTooLarge`（20）；解码：头部完整且总长越界即 `invalid`，丢 28 B 头（宽 64 位算术，见下） |
| metadata 段 | **256 KiB**（`MAX_METADATA_LEN`） | 头部 `metadata_len` 字段与 JSON 段 | 编码 `MessageTooLarge`；解码 `invalid` 丢 28 B 头 |
| content 段 | **1 MiB**（`MAX_CONTENT_LEN`） | 头部 `content_len` 字段与二进制段 | 编码 `MessageTooLarge`；解码 `invalid` 丢 28 B 头 |
| 传输帧载荷 | **1 MiB**（`MAX_FRAME_PAYLOAD_LEN`） | 单个传输帧的 payload（`total_len - 1`） | 编码：超过 64 KiB 先分片，单帧仍超限则 `MessageTooLarge`；解码：`total_len` 越界只丢 4 B 帧头重新同步 |
| 分片重组 | 总大小 ≤ **1 MiB**、块大小 **64 KiB**（`FRAGMENT_CHUNK_SIZE`） | 分片头 `total` 与每个 `chunk` | 总大小越界 `MessageTooLarge` 并关闭连接；偏移/总长不连续属协议错误（`Protocol`/`ProtocolError`） |
| 批量帧 | 子消息 **1–1024** 条、每子消息非空且 ≤ **1 MiB**、整批载荷 ≤ **1 MiB** | 批量帧 payload | 编码 `MessageTooLarge`/`InvalidArgument`；解码整帧判非法并按协议错误处理 |

**总长校验顺序（三侧一致）**：解码器读到 28 B 头后，先用 64 位宽算术计算
`total = 28 + metadata_len + content_len`（避免 `uint32` 回绕），按下列顺序判定：

1. 魔数错 → `invalid`，丢 28 B；
2. 版本 ≠ 1 → `invalid`，丢 `min(声明总长, 可用字节)`；
3. `metadata_len > 256 KiB` 或 `content_len > 1 MiB` → `invalid`，丢 28 B；
4. `total > 1 MiB` → `invalid`，丢 28 B；**此检查先于完整性检查**：即使缓冲区只有头部、或只带了部分体，也直接判非法，不得报 `incomplete` 让对端永远等待；
5. 缓冲区字节数 < `total` → `incomplete`，丢 0，等待更多数据；
6. 元数据非合法 UTF-8 / 非 JSON 对象 → `invalid`，丢整条声明长度（`total`）；
7. 否则 `ok`，消费 `total` 字节（尾部多余字节留给下一条消息）。

> 边界示例（`wire/cases.json`）：`meta_len_over_limit`、`content_len_over_limit`、`total_len_over_limit_header_only`、`total_len_over_limit_truncated_body`、`conlen_at_max_but_total_over_limit`、`meta_and_content_at_max_total_over_limit`、`total_len_exact_header_only_incomplete`。

### 5.2 错误分类与消费语义

协议解码的三种结论与传输/SDK 错误分类（错误码 0–21 三侧数值一致，见各实现 `common` 层 `TransportError`/`InternalErrorCode` 定义）：

| 情形 | 帧解码结论（core） | 消费/丢弃 | 传输层/对端错误码 | 说明 |
|---|---|---|---|---|
| 头部不足 28 B 或体不完整 | `incomplete` | 丢弃 0，保留缓冲等待 | 超时见下行 | **不完整 ≠ 失败**，不得丢弃已收字节 |
| 半包跨过一次读超时 | `incomplete` 保持 | 已收字节保留，超时后继续拼接 | `ReadTimeout`（3）/ `Timeout`（12） | 读超时是本次等待结束，不是协议错误；后续到达的剩余字节仍能拼成完整消息 |
| 魔数/版本/长度/UTF-8/JSON 非法（确定无效） | `invalid` | 按 §5.1 第 1–4、6 步丢弃 | `Protocol`（5）/ `DecodeFailed`（19）；版本不匹配为 `VersionMismatch`（16） | 确定失败，可重新同步 |
| 对端有序关闭（EOF） | 已收但未完成的字节丢弃 | 缓冲释放 | `PeerClosed`（4） | 是明确生命周期结束，不与 `incomplete` 混淆；对未完成的请求按 `PeerClosed` 失败 |
| 版本不兼容 | `invalid` | 丢 `min(声明总长, 可用字节)` | `VersionMismatch`（16）；服务端回业务状态码 `StatusCode = 10` | 不重试 |
| 编码/发送超限 | 编码失败 | 不产生帧 | `MessageTooLarge`（20） | 编码阶段拒绝，不发注定被拒的帧 |
| 元数据编码失败（不在协议支持域内的值：非有限浮点、超出 `int64`/`uint64` 范围的数值、非法 UTF-8 字符串、非法对象键、duplicate 之外的不可表示值） | 编码失败 | 不产生帧 | `EncodeFailed`（18） | 编码阶段拒绝；SDK 包装层（`Request::Send`/`SendAsync*`、`Response::Send*`、Go `Request.*`/`Response.*`、Rust `Client::*`）必须保留该分类码与文案，不得改写成未分类错误 |
| 背压（队列满）/ 目标不存在 / 已关闭 / 已停止 / 参数非法 | 不涉及解码 | — | `Overloaded`（21）/ `NotFound`（14）/ `PeerClosed`（4）/ `AlreadyStopped`（11）/ `InvalidArgument`（8） | SDK 包装层（如 Go `IPCServer.Start`/`SendToClient`、C++ `IpcServer::Start`/`SendToClient`、Rust 同语义入口）必须原样保留机器可读错误码，不得改写成通用失败 |

**批量帧逐子消息交付**：服务端收到批量帧后整帧只判定一次入队上限（队列满时整帧以 `Overloaded` 拒绝，不产生半套消息）；出队后按 `[4B len][子消息]` 顺序**逐条**交付给业务处理器，每条子消息独立走 `ok/incomplete/invalid` 解码；单条子消息处理失败或被丢弃不影响同批其余子消息（C++/Go/Rust 均如此）。非法批量载荷（空、超 1024 条、子消息越界/截断）按协议错误处理并丢弃整帧。

**错误分类变更说明（兼容/迁移/回滚决定）**：本节的"总长校验"是 §5.1 第 4 步对三侧解码器既有行为的统一——此前超出总长但字段各自在限内的畸形帧在不同实现间可能得到 `incomplete` 或 `invalid` 的不同结论。统一后：只影响**声明总长 > 1 MiB 的畸形/外来帧**，任何合法的 v1 消息（总长 ≤ 1 MiB）字节与结论完全不变，线上字节格式零变化。影响调用方仅限把畸形帧当作不完整数据持续等待的实现；迁移方式为升级到本版本三侧实现（同时发布），无需改调用代码；回滚即回退三侧对应补丁并重跑 `wire_driver.py --strict` 与各语言单测。该统一不属于"改变解码拒绝规则"的协议版本升级，因为合法 v1 消息的接受面未变（见 `docs/PROTOCOL-COMPAT-PROCESS.md` §2 兼容扩展/澄清判定）。

## 6. 元数据 JSON 字段

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-META-001` | metadata 段可为空（`metadata_len = 0`）或 JSON object；非空时必须是合法 UTF-8 JSON 对象（数组/标量/非法 UTF-8 拒绝）；完整对象之后的多余尾随字节不参与字段解析；请求使用 `module`/`route`/`msg_uuid`/`async_uuid`/`content_type`/`timestamp`/`timeout`，响应另加 `status`/`reason` |

| 键            | 类型     | 说明                               |
| ------------- | -------- | ---------------------------------- |
| module        | 字符串   | 模块名称                           |
| route         | 字符串   | 路由路径（例如 "/api/user/login"） |
| msg_uuid      | 字符串   | 消息唯一标识 (UUID v4)             |
| async_uuid    | 字符串   | 异步监听端 UUID                    |
| content_type  | 字符串   | "text" / "json" / "binary"         |
| timestamp     | 字符串   | ISO 8601 时间戳                    |
| timeout       | 无符号整数 | 超时时间（毫秒）                  |
| status        | 整数     | 状态码（仅响应消息使用）            |
| reason        | 字符串   | 状态原因（仅响应消息使用）          |

额外的自定义字段存储在 `headers` 映射中，原样透传。

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-META-002` | 元数据保真契约：解析、SDK 对外访问与跨语言转发分三层。**解析层**保留完整 JSON 值（对象/数组/null/bool/string/数字），未知键与已知业务字段一视同仁；**SDK 访问层**保留既有标量 getter/setter，并提供任意 JSON 值的保留与访问 API；**转发层**再编码后源值与目标值按本节语义相等。 |

### 6.1 元数据保留语义

- **未知键**：9 个保留键（`module`、`route`、`msg_uuid`、`async_uuid`、`content_type`、`timestamp`、`timeout`、`status`、`reason`）之外的任意键均属于自定义 `headers`，值可以是任意 JSON 值（嵌套对象、数组、空数组 `[]`、显式 `null`、空字符串 `""`、精确整数等），必须结构化保留，禁止字符串化（如把 `{"a":[1,null]}` 存成 JSON 文本字符串）。保留键集合是请求 7 键与响应 9 键的**并集**：请求与响应元数据中的保留键都不能被自定义 header 覆盖，也不能进入 `headers`；重新编码时保留键以已知字段为准。请求元数据中出现的 `status`/`reason` 不进入 `headers`，重新编码时不写出。
- **null 与缺失**：显式 `null` 与键缺失是两个不同语义；未知键的 `null` 必须原样保留并重新编码为 `null`；已知字段若在线上为 `null` 或类型不符，按 §6.2 的统一规则处理。
- **整数**：规范内整数（`-2^63` … `2^64-1`）必须精确保留，不得经 `float64` 近似（`9007199254740993` 不能被写成 `9007199254740992`，`18446744073709551615` 不能变成 `1.8446744073709552e19`）。超出 `int64`/`uint64` 范围的整数（如 `18446744073709551616`）以及绝对值溢出为无穷的浮点数（如 `1e400`）**不在协议支持域内**，解析（解码）结论为 `invalid`（整帧丢弃，见 §5.1 第 6 步）。
- **浮点数**：IEEE-754 binary64；比较按数值语义（`1.0` ≡ `1`、`-0.0` ≡ `0`、`1e2` ≡ `100`），字节文本不约束。非有限值（NaN/±Inf）不能出现在 JSON 中，编码时遇到即 `EncodeFailed`（18）。
- **字符串**：必须是合法 UTF-8；Unicode 转义（`\uXXXX`，含代理对）解码为对应码点后按值比较。孤立代理项（`\ud800`/`\udc00`）不可表示且不在协议支持域内，解析结论为 `invalid`；Go 不得静默替换为 U+FFFD。常见转义（`\"`、`\\`、`\/`、`\b\f\n\r\t`、`\u0000`）解析后按值相等。
- **已知业务字段类型**（三侧统一）：`module`/`route`/`msg_uuid`/`async_uuid`/`content_type`/`timestamp`/`reason` 必须是 JSON 字符串；`timeout` 必须是非负整数（`0 … 2^64-1`，JSON 整数字面量 `-0` 数值为 0，按 `0` 接受），`status` 必须是整数（响应消息语义为 `0 … 2^32-1`，同样接受整数字面量 `-0` 为 `0`）；已知字段为 `null`、类型不符或 `status`/`timeout` 越界时，解析结论为 `invalid`（整帧丢弃），不得静默取默认值（`""`/`0`）或截断。缺失（键不存在）仍取默认值 `""`/`0`。重复键按 JSON 常规"后者覆盖前者"处理。
- **重新解码的陈旧状态**：同一业务对象被再次解码（或 `Clear` 后再解码）时，上一次解码留下的 `headers` 必须被替换为新元数据里的 `headers`，不得残留旧键（语义对比按新元数据定义域进行）。

### 6.2 编码失败与 SDK 访问

- **编码失败**：对不在协议支持域内的 header 值（例如 `float64` 的 NaN/±Inf、超过 `uint64`/`int64` 的任意精度数、Go 侧非法 UTF-8 字符串）或超过 §8 长度上限的元数据，编码阶段必须失败：前者 `EncodeFailed`（18），后者 `MessageTooLarge`（20）；失败不得产生帧，SDK 包装层必须原样保留错误码与文案。转发层（如服务端回包）遇到编码失败的响应应按现有失败路径处理，不得发送退化数据。
- **Go SDK**：`common.JsonValueHolder` 必须保留原始 JSON 值：设置接口保持 `NewJsonValue[T JsonValue]`（`bool|int|int64|float64|string`）与 `NewJsonNilValue` 不变；`Value()` 对既有标量调用仍返回原生 Go 类型（`bool`/`int`/`int64`/`float64`/`string`/`nil`）。为任意 JSON 值提供可构造入口（如 `NewJsonRawValue(json.RawMessage)` / `NewJsonAnyValue(any)`，解码得到的值使用同一表示），并保留精确整数：`JsonToVariant` 对超过 `2^53` 的整数保留精确数值表示（`json.Number` 或精确值访问器），嵌套对象/数组/`null` 不做字符串化；既有标量 setter/getter 继续可用，`GetMetadata` 返回的值须支持再编码回等价 JSON。编码侧校验非有限数、越界数与非法字符串并返回 `EncodeFailed`（18）；长度超限返回 `MessageTooLarge`（20）。
- **C++ SDK**：为任意 JSON 值提供可迁移的内部保留与 API（如 `AddMetadataJson(std::string_view, const nlohmann::json &)` 与 `std::optional<nlohmann::json> GetMetadataJson(std::string_view) const`，或等价命名），保留嵌套对象/数组/`null`/空字符串/精确整数；既有 `AddMetadata(std::string_view, const JsonValue &)` 与 `GetMetadata(std::string_view) -> std::optional<JsonValue>` 标量签名保持不变。公共 `JsonValue` variant（`monostate|bool|int|long long|double|string`）的演进须评估安装库 ABI：向 `MetadataBase` 增加数据成员会改变导出类 `Request`/`Response`/`RequestMetadata`/`ResponseMetadata` 的布局，按安装库 ABI 规则（`SOVERSION`）处理并在 SDK 版本文档记录；替代方案是保持布局不变通过侧表或版本化实现。解析侧必须拒绝溢出的整数/浮点与非法代理项；已知字段类型不符按 §6.1 判 `invalid`；编码侧遇到非有限浮点或越界数返回 `EncodeFailed`（18）。
- **Rust SDK**：`Metadata`/`RequestMeta`/`ResponseMeta` 保留任意 `serde_json::Value`（嵌套、数组、`null`、空串、精确整数），`to_metadata` 必须跳过保留键，不能让 `extras` 覆盖已知字段；整数超出 `i64`/`u64`、浮点溢出、孤立代理项按 §6.1 判 `invalid`，编码非有限值/越界数返回 `EncodeFailed`（18）；`status`/`timeout` 越界或类型不符按 §6.1 判 `invalid`。`Client::call_typed`/`send_typed` 的编码错误分类必须保留 `EncodeFailed`（18）/`MessageTooLarge`（20）。
- **跨语言转发**：任意一侧作为发送方编码、另一侧作为接收方解码后经业务对象（`Request`/`Response`）再编码，源值与目标值按 §6.3 语义比较必须相等；覆盖 `Request`/`Response` 业务对象与全部三侧互发。

### 6.3 语义比较规则

逐字段比较，禁止整包哈希：对象按键集合相等且逐键递归；数组按顺序递归；`null`/`bool`/`string` 按值相等（字符串按 Unicode 码点）；整数按精确数值相等且必须落在规范范围；整数与浮点按数值比较（`1.0` ≡ `1`）；浮点按 binary64 数值相等（`-0.0` ≡ `0`）。消息的元数据按"已知字段 + `headers`（排除保留键）"的并集比较；已知字段缺失与默认值（`""`/`0`）按语义相等（但 `timeout` 缺失与 `timeout:0` 等价、`status` 缺失与 `0` 等价），`null` 与缺失不相等。

> 跨语言注意：C++ 与 Go 的 JSON 键序/数字格式可能不同（例如 Go 把 `1.0` 写成 `1`），
> 语义等价但字节不同；跨语言一致性必须解析后逐字段比较，禁止对整条消息做整包哈希。
> `ok_unicode_meta`、`ok_trailing_garbage`、`meta_not_json`、`meta_not_object` 等用例锁定上述边界。

## 7. IPC 传输层

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-TRANSPORT-001` | Linux：Unix 域抽象命名空间套接字 `@tyke_<服务器名称>`（不落盘），epoll 事件循环 |
| `TYKE-PROTO-TRANSPORT-002` | Windows：优先 AF_UNIX（Win10 1803+，路径 `%TEMP%/tyke_<名称>.sock`），不可用或显式强制时回退命名管道 `\\.\pipe\<名称>`；两种后端均为 IOCP/重叠 I/O |
| `TYKE-PROTO-TRANSPORT-003` | 服务名长度 ≤ 64，字符集仅 `[A-Za-z0-9_-]` |

### Windows
- **传输方式**（优先级从高到低）：
  1. **AF_UNIX**（Win10 1803+ 可用时默认）：`%TEMP%/tyke_<服务器名称>.sock`；
  2. **命名管道**：`\\.\pipe\<服务器名称>`，AF_UNIX 不可用或显式强制时使用。
- **强制命名管道**（三侧等价入口，均需在首次探测/建连前生效）：
  - 进程环境变量 `TYKE_DISABLE_AFUNIX=1`（C++、Rust；Go 通过 API 或示例 `-transport pipe`）；
  - C++：`-transport auto|afunix|pipe`（示例 `SelectTransport` 设置上述环境变量并打印实际后端）；
  - Go：`ipc.SetAFUnixEnabled(false)`（示例 `-transport pipe` 调用它并打印实际后端）；
  - Rust：`tyke_transport::os::set_af_unix_enabled(false)`（仅在 Windows 导出；示例 `-transport pipe` 调用它并打印实际后端）。
- **I/O 模型**: 重叠 I/O (Windows Overlapped I/O) / IOCP，每次请求独立事件。
- **验证约束**：AF_UNIX 与强制命名管道必须作为两个独立验收入口分别运行，并由验收器验证每侧实际后端实例（套接字文件/命名管道探测或示例输出）；无法证明实际后端时记为未验证，不得以"自动回退成功"替代。

### Linux
- **传输方式**: Unix 域套接字（抽象命名空间 `@tyke_<服务器名称>`，不落盘）
- **I/O 模型**: epoll

## 8. 默认常量

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-DEFAULTS-001` | 下表数值是协议承诺的默认值；三侧实现必须与本文档一致（`arch_guard.py` 解析本文档并与代码常量逐项比对） |

| 常量               | 数值      | C++ / Go / Rust 常量来源（示例） |
| ------------------ | --------- | --- |
| 默认请求超时       | 5000 毫秒 | `kDefaultTimeoutMs` / `DefaultTimeoutMs` / `DEFAULT_TIMEOUT_MS` |
| 默认缓冲区大小     | 4096 字节 | `kDefaultBufferSize` / `DefaultBufferSize` / （I/O 读块见下行） |
| 默认最大连接数     | 4         | `kIpcDefaultMaxConnections` / `IPCDefaultMaxConnections` / （Rust 使用全局池默认配置） |
| 默认空闲超时       | 30000 毫秒 | `kIpcDefaultIdleTimeoutMs` / `IPCDefaultIdleTimeoutMs` / `DEFAULT_IDLE_TIMEOUT` |
| 默认存根超时       | 30000 毫秒 | `kDefaultStubTimeoutMs` / `DefaultStubTimeoutMs` / （Rust stub 超时由调用方传入） |
| 协议头部大小       | 28 字节   | `kProtocolHeaderSize` / `ProtocolHeaderSize` / `PROTOCOL_HEADER_SIZE` |
| 当前协议版本       | 1         | `kProtocolVersion` / `ProtocolVersion` / `PROTOCOL_VERSION` |
| 元数据长度上限     | 256 KiB（262144 字节） | `kProtocolMaxMetadataLen` / `MaxMetadataLen` / `MAX_METADATA_LEN` |
| 内容长度上限       | 1 MiB（1048576 字节） | `kProtocolMaxContentLen` / `MaxContentLen` / `MAX_CONTENT_LEN` |
| 单帧载荷上限       | 1 MiB（1048576 字节） | `kProtocolMaxFramePayloadLen` / `MaxFramePayloadLen` / `MAX_FRAME_PAYLOAD_LEN` |
| 重组后逻辑消息上限 | 1 MiB（1048576 字节） | `kProtocolMaxMessageLen` / `MaxMessageLen` / `MAX_MESSAGE_LEN` |
| 分片块大小         | 64 KiB（65536 字节） | `kProtocolFragmentChunkSize` / `FragmentChunkSize` / `FRAGMENT_CHUNK_SIZE` |
| 批量帧子消息上限   | 1024 条   | `kProtocolMaxBatchCount` / `MaxBatchCount` / `MAX_BATCH_COUNT` |
| 服务端默认最大连接数 | 1024（0 表示不限） | `kIpcDefaultMaxConnectionsPerServer` / `DefaultMaxConnectionsPerServer` / `DEFAULT_MAX_CONNECTIONS`（os 后端） |
| 服务端每连接待派发队列上限 | 4096 条 | `kIpcDefaultMaxPendingPerClient` / `DefaultMaxPendingPerClient` / （Rust 默认队列上限见 transport 后端） |
| 服务端每连接待派发字节上限 | 64 MiB | `kIpcDefaultMaxPendingBytesPerClient` / `DefaultMaxPendingBytesPerClient` / （Rust 默认队列上限见 transport 后端） |
| 服务端每连接待写字节上限 | 4 MiB | `kIpcDefaultMaxPendingWriteBytesPerClient` / `DefaultMaxPendingWriteBytesPerClient` / `DEFAULT_MAX_PENDING_WRITE_BYTES`（os 后端） |
| 服务端监听 backlog | 128       | `kIpcDefaultListenBacklog` / `DefaultListenBacklog` / `DEFAULT_LISTEN_BACKLOG`（Windows 后端） |
| 服务端默认单次读块 | 64 KiB（65536 字节） | `kIpcServerReadChunkSize` / `ServerReadChunkSize` / `READ_CHUNK_SIZE` |
| 服务端名长度上限   | 64 字符（仅 `[A-Za-z0-9_-]`） | `kMaxServerNameLen` / `MaxServerNameLen` / `MAX_SERVER_NAME_LEN` |
| 线程池默认排空超时 | 5000 毫秒（可配置） | `ThreadPoolConfig::drain_timeout` / （Go 池关闭由框架控制） / （Rust 全局池关闭由 runtime 控制） |
| 服务端级待派发字节预算 | 0（不限制） | `CoreOptions::max_pending_bytes` / `CoreOptions.MaxPendingBytes` / `os::ServerOptions::max_pending_bytes` |
| 服务端级待写字节预算 | 0（不限制） | `CoreOptions::max_pending_write_bytes` / `CoreOptions.MaxPendingWriteBytes` / `os::ServerOptions::max_pending_write_bytes` |
| 进程级待派发+待写字节预算 | 0（不限制） | `SetProcessBudgetLimit` / `SetProcessBudgetLimit` / `budget::set_process_budget` |

### 8.1 容量预算矩阵（v1.8）

服务端级与进程级预算是在既有**每连接限额**之外的两道跨连接阀门；默认值 0
表示不限制，保持既有部署行为。豁免连接（逃生路径）跳过服务端/进程预算，
仍受每连接限额约束。

| 资源项 | 计费点 | 释放点 | 共享/复制归属 | 平台实现 | 拒绝反馈 |
|---|---|---|---|---|---|
| 连接数 | `registerClient` / accept 前原子比较 `max_connections`（0 不限） | 连接关闭/拆除时递减 | 每服务端实例一份计数 | 三端一致（Linux/Windows AF_UNIX/命名管道） | 拒绝新连接（关闭套接字/断开管道） |
| 接收缓冲 | 每连接读块 `read_chunk_size`；不设跨连接字节预算（受连接数与每连接缓冲约束） | 连接关闭或读循环结束 | 每连接私有 `raw_recv_buf` | 三端一致 | 无（I/O 背压） |
| 重组/批量 | 分片重组缓冲与批量解析期间临时持有，受 `重组后逻辑消息上限` 约束 | 帧消费完成后释放 | 每连接 `frame_state` 私有（复制归属：逻辑消息交给派发队列时移动） | 三端一致 | 协议层 `invalid` 丢帧/断开 |
| 待派发（服务端级/进程级） | 完整逻辑消息入每连接队列时按字节数原子 `tryReserve`：先每连接条数/字节限额，再服务端级 `max_pending_bytes`，再进程级预算；任一失败回滚已占额度 | 条目出队交付时按字节归还；`Clear`/`DropPartial`/拒绝回滚归还剩余 | 服务端级计数器每实例一份；进程级单例全进程共享；跨语言同名语义 | 三端一致（`PerConnectionDispatcher` / `perConnDispatcher` / `PerConnQueue`） | 待派发超限：回 `Overloaded` 回包并按平台优雅关闭（Linux/AF_UNIX 走关闭排空；命名管道断开）；批量帧不回调直接关闭 |
| 待写（服务端级/进程级） | `SendToClient` 入队整条逻辑消息帧字节（含分片帧头）前先查每连接 `max_pending_write_bytes_per_client`，再服务端级，再进程级 | 实际发送字节归还；连接关闭归还剩余 `reserved` | 每连接 `pending_write_bytes` 私有；跨连接计数服务器实例+进程单例共享 | 三端一致（Linux `pending_writes` / Win 管道 `pending_writes` / AF_UNIX `pending_writes`） | 每连接写 cap 超限：回 `Overloaded`（`"write queue full: <id>"`）并关连接；跨连接预算拒绝：只回 `Overloaded`（`"server write budget exhausted: <id>"` / `"process write budget exhausted: <id>"`）不关连接 |
| 异步存根 | 每个在途请求存根登记（每连接 `pending` 表，受调用期限回收） | 响应到达/取消/超时/连接关闭 | 每连接存根表私有 | 三端一致 | 超时返回超时错误；连接关闭返回关闭错误 |
| 全局任务 | 线程池队列条目（默认 `max_queue=4096`）；可配 `set_queue_limit` | 任务执行完成后出队 | 进程级单例线程池共享 | 三端一致 | `submit` 拒绝返回错误；派发侧进入延迟唤醒（`DEFERRED`/`wake_deferred`） |

> **计费口径**：待派发按逻辑消息字节；待写按整条逻辑消息帧字节（入队时原子
> 占用，按实际发送字节归还）；过载回包不占跨连接写预算（仅受每连接 cap）。
> 高水位由计数器 `high_water` 记录；`rejected` 为因本计数器的拒绝次数（审计指标）。

> **数值以代码常量为准**：上表与各实现中的默认常量逐项对应——C++ 的
> `kIpcDefault*`（`tyke-cpp/tyke/include/tyke/ipc/ipc_def.h`）与
> `kProtocol*`（`tyke-cpp/tyke/include/tyke/common/protocol_limits.h`）、Go `common`
> 与 `ipc` 包的 `Default*`/`Max*`、Rust `tyke-common`（`crates/common/src/lib.rs`）的
> 协议常量以及 `tyke-transport` 平台后端的 `DEFAULT_*`/`READ_CHUNK_SIZE`。随 CPU 核数
> 变化的项（默认线程池大小）不在协议承诺范围内，见各实现 README。
>
> **连接池生命周期**：各实现的框架 shutdown 都会在停止 IPC 服务端之后关闭全局
> 连接池工厂，异步发送创建的池及其清理线程不会遗留到进程退出。

> **四个"1MB/256KB"是不同的上限，不要混用**：`元数据长度上限` 约束 metadata JSON 段；`内容长度上限` 约束 content 二进制段；`单帧载荷上限` 约束一个传输帧能承载的字节数（超出即触发分片）；`重组后逻辑消息上限` 约束分片重组完成后的整条逻辑消息。判一个请求是否合法要四个都看。

> **发送端必须做同样的校验**（v1.3 起各实现在编码阶段就会拒绝）。注意"内容 ≤ 1 MiB"并不等于"消息合法"：整条逻辑消息 = 28 B 头 + 元数据 + 内容，再受 `重组后逻辑消息上限`（1 MiB）约束。因此**内容实际可用上限约为 1 MiB − 28 B − 元数据长度**。编码阶段必须做同样的校验；超限时直接返回错误，而不是生成注定被对端拒收的帧。

## 9. 协议版本 vs SDK 版本

| 需求 ID | 规则 |
|---|---|
| `TYKE-PROTO-VERSION-001` | 协议版本（`reserved[0]`，当前 1）与各语言 SDK/包版本（C++ 2.0.0、Go SDK/API 2.0（模块路径暂不变，未注入构建号显示 dev）、Rust 0.2.0）相互独立；SDK/API 2.0 属于不兼容变更，但保留消息线上字节不变，因此线协议版本保持 1；任何线上不兼容变更必须按兼容流程提升协议版本并更新三侧 |

映射表与发布规则见 [`docs/PROTOCOL-SDK-VERSIONS.md`](docs/PROTOCOL-SDK-VERSIONS.md)；
协议兼容变更流程见 [`docs/PROTOCOL-COMPAT-PROCESS.md`](docs/PROTOCOL-COMPAT-PROCESS.md)。

## 10. 可执行需求 ID 与验收映射

| 需求 ID | 验收映射（wire 用例 / 静态检查 / 语言测试） |
|---|---|
| `TYKE-PROTO-HDR-001` | wire: `ok_basic`, `ok_empty_meta_and_content`, `content_empty_meta_present`; arch: `协议上限数值三方一致`; C++ `protocol_test` layout; Go `TestProtocolHeaderOffsets_CrossLanguageContract`; Rust `header::tests::encode_layout_is_exact` |
| `TYKE-PROTO-HDR-002` | wire: `bad_magic`; arch: `协议文档与实现漂移`; C++ `codec_test` bad magic; Rust `header::tests::bad_magic_discards_only_header` |
| `TYKE-PROTO-RES-001` | wire: `ok_reserved_nonzero`; C++ `protocol_test` version; Go `TestProtocolHeaderOffsets_CrossLanguageContract`; Rust `header::tests::reserved_words_are_not_a_rejection_criterion` |
| `TYKE-PROTO-VER-001` | wire: `bad_version_0_full_body`, `bad_version_0_truncated_header_only`, `bad_version_7_full_body`; C++ `codec_test` version; Go `TestProtocolConstantsMatchProtocolDoc`; Rust `header::tests::version_mismatch_discards_whole_declared_frame`; C++ `dispatch_test` correlated reply |
| `TYKE-PROTO-MSG-001` | wire: `ok_unknown_msg_type_99`, `ok_basic`, `ok_msg_type_8_future_response`, `ok_unknown_msg_type_13`; arch: `MessageType 跨语言一致`; C++ `protocol_test` msgtype; C++/Go/Rust 未知消息分发负向测试 |
| `TYKE-PROTO-STA-001` | arch: `StatusCode 跨语言一致`; C++ `protocol_test` status/retryable; Rust `common` status tests |
| `TYKE-PROTO-CONTENT-001` | wire: `ok_binary_content_invalid_utf8`, `meta_invalid_utf8`, `meta_invalid_utf8_in_key`; C++ `protocol_test` content / `codec_test` binary |
| `TYKE-PROTO-META-001` | wire: `ok_meta_empty_object`, `ok_empty_meta_and_content`, `ok_trailing_garbage`, `meta_not_json`, `meta_not_object`, `meta_invalid_utf8`; C++ `codec_test` metadata; C++/Go/Rust 自定义 header 保留测试 |
| `TYKE-PROTO-META-002` | wire: `ok_meta_nested_unicode`, `ok_meta_big_int`, `ok_meta_null_missing`, `meta_lone_surrogate`, `meta_overflow_int`, `meta_known_wrong_type` + semantic/roundtrip 入口 `wire_driver.py --semantic`（`wire/semantic_cases.json` 覆盖 C++/Go/Rust 互为收发方及自定义 header 保真）；C++ `codec_test` metadata fidelity; Go `metadata_fidelity_test`; Rust `core` metadata fidelity tests |
| `TYKE-PROTO-FRAME-001` | arch: `协议上限数值三方一致`; C++ `protocol_test` frame / `codec_test` frame; Go `ipc_frame_test`; Rust `protocol` frame tests |
| `TYKE-PROTO-LIMIT-001` | wire: `meta_len_over_limit`, `content_len_over_limit`, `total_len_over_limit_header_only`, `total_len_over_limit_truncated_body`, `conlen_at_max_but_total_over_limit`, `meta_and_content_at_max_total_over_limit`, `total_len_exact_header_only_incomplete`; arch: `协议上限数值三方一致`; C++ `codec_test` limit; Go `TestProtocolConstantsMatchProtocolDoc`; Rust `header::tests::over_limit_lengths_are_invalid` |
| `TYKE-PROTO-ERR-001` | wire: `err_bad_magic_header_only`, `err_partial_body_with_bad_meta_prefix_is_incomplete`, `short_empty`, `body_truncated`, `bad_magic`, `total_len_over_limit_header_only`, `bad_version_0_full_body`, `meta_not_json`; C++ `ipc_test` SDK wrappers preserve machine-readable error codes; Go `client_generation_test` / `ipc` error-code tests; Rust `transport` `ProtocolError` code mapping tests; `run_all.py` 三侧 limits e2e |
| `TYKE-PROTO-BATCH-001` | C++ `codec_test` batch; Go `ipc_frame_test` batch; Rust `protocol` batch tests |
| `TYKE-PROTO-FRAG-001` | C++ `codec_test` FragmentReassembler; Go `ipc_frame_test` fragment; Rust `protocol` fragment tests |
| `TYKE-PROTO-TRANSPORT-001` | C++/Go/Rust Linux 集成测试与 `run_all.py` Linux 原生组 |
| `TYKE-PROTO-TRANSPORT-002` | C++/Go/Rust Windows 测试与 `run_all.py` `win-afunix` / `win-pipe` 后端证明组 |
| `TYKE-PROTO-TRANSPORT-003` | C++ `tyke_utils.h` / Go `MaxServerNameLen` / Rust `MAX_SERVER_NAME_LEN`（arch 常量检查） |
| `TYKE-PROTO-DEFAULTS-001` | arch: `协议文档与实现漂移`; C++ `protocol_test` constants; Go `TestProtocolConstantsMatchProtocolDoc` |
| `TYKE-PROTO-VERSION-001` | arch: `协议版本与文档权威位置`; `docs/PROTOCOL-SDK-VERSIONS.md` |
| `TYKE-PROTO-DOC-001` | arch: `协议文档与实现漂移` / `协议版本与文档权威位置`; wire: 全部用例具备需求 ID |

> 所有 wire 用例都在 `tyke-cpp/tests/wire/cases.json` 中带 `requirement` 字段，可通过
> `python tyke-cpp/tests/wire_driver.py --cpp ... --go ... --rust ... --strict` 三侧对拍执行；
> `arch_guard.py` 会拒绝缺失 ID、未知 ID 或未被任何用例/检查覆盖的 ID。

## 11. 争议项与三方行为记录

| 项目 | C++ 行为 | Go 行为 | Rust 行为 | 提议规则（v1 权威） | 迁移/兼容说明 |
|---|---|---|---|---|---|
| `reserved[1..2]` 非零 | 解码只看魔数/版本，不拒收；编码写 0 | 同 C++（仅校验魔数/版本），编码写 0 | 同 C++，编码写 0 | 见 `TYKE-PROTO-RES-001`：编码清零，解码接受非零 | 无破坏性；三侧已一致，wire `ok_reserved_nonzero` 锁定 |
| 未知 `msg_type`（如 99） | 协议解码保留数值并继续解析 metadata/content | 同 C++ | 同 C++ | 见 `TYKE-PROTO-MSG-001`：线上解码不拒收未知数值，业务层按需拒绝 | 无破坏性；wire `ok_unknown_msg_type_99` 锁定 |
| 未定义消息类型（`0–8` 之外） | 协议层按通用帧解码，业务分发层记录拒绝诊断、消费整条且不回包 | 同 C++ | 同 C++ | 见 `TYKE-PROTO-MSG-001`：未定义数值不映射、不分发；批量中只消费该子消息 | 调用方无回包；线协议版本保持 1 |
| 任意未知 metadata 键 | 作为自定义 header 原样保留并透传 | 同 C++ | 同 C++ | 见 `TYKE-PROTO-META-002`：结构化保留任意 JSON 值，不参与路由或分派 | 无破坏性；release 工具可直接读写 headers |
| 版本不匹配状态码 | 实际常量 `StatusCode::kVersionMismatch = 10`，回包携带原 `msg_uuid` | 实际常量 `StatusVersionMismatch = 10` | 实际常量 `StatusCode::VersionMismatch = 10` | 固定为 `10`（0–12 连续编号的一部分）；文档 v1.3/README/注释中的 `14` 是笔误 | 文档更正；线上一直为 10；响应重试分类为不可重试 |
| metadata JSON 键序/数字格式 | nlohmann 按键名字母序输出，浮点格式与 Go/serde 不同 | encoding/json 按结构声明序，`1.0` 输出 `1`，默认 HTML 转义 | serde_json 保留 map 顺序，转义规则与 Go 不同 | 只约束语义（JSON object、UTF-8、字段键值），不约束字节序/浮点文本；跨语言对拍逐字段比较，禁止整包哈希 | 无破坏性；wire 对拍用 metadata/content 长度+FNV 指纹比较内容段，元数据按语义字段核对 |
| 非法 UTF-8 metadata | 拒绝（invalid，整帧丢弃） | 拒绝（`utf8.Valid` 检查，invalid，整帧丢弃） | 拒绝（invalid，整帧丢弃） | 见 `TYKE-PROTO-CONTENT-001`/`META-001`：metadata 必须合法 UTF-8 JSON，content 不做 UTF-8 校验 | 已一致；wire `meta_invalid_utf8` / `meta_invalid_utf8_in_key` / `ok_binary_content_invalid_utf8` 锁定 |
| 元数据未知键/嵌套/null/数字保真 | nlohmann 保留任意 JSON，但 `JsonToVariant` 对嵌套 `dump()` 字符串化、超范围无符号整数会转浮点 | `JsonToVariant` 对嵌套/精数转字符串或经 float64 近似 | serde_json 保留任意 JSON；超 `u64`/`i64` 整数转 f64 近似 | 见 `TYKE-PROTO-META-002`：保留任意 JSON（不字符串化）、精确整数、越界值判 invalid/EncodeFailed；三侧语义一致 | 兼容扩展：既有 v1 标量调用与 wire 字节不变；新增回归与语义对拍入口 |
| Windows 传输后端 | 默认 AF_UNIX，回退管道；`TYKE_DISABLE_AFUNIX=1` / `-transport pipe` 强制 | 默认 AF_UNIX，回退 Go winio 管道；`SetAFUnixEnabled(false)` / 示例 `-transport pipe` 强制（Go 库不读环境变量） | 默认 AF_UNIX，回退管道；`TYKE_DISABLE_AFUNIX=1` / `set_af_unix_enabled(false)` / 示例 `-transport pipe` 强制 | 见 `TYKE-PROTO-TRANSPORT-002`：三种强制入口语义一致，均需在首次探测前生效；验收必须分别证明 AF_UNIX 与强制管道实际后端 | 兼容性新增：Go/Rust 示例增加 `-transport` 参数并打印后端，不改变默认行为与公开 API |


---

## 变更日志

| 版本  | 日期       | 变更内容                                                       |
| ----- | ---------- | -------------------------------------------------------------- |
| v1    | 2026-04-26 | 协议初始版本                                                    |
| v1.1  | 2026-06-29 | 移除加密层（ECDH/AES-GCM），数据改为明文传输；移除握手帧；重新编号章节 |
| v1.2  | 2026-11-27 | `reserved[0]` 定义为**协议版本**（0 = legacy v1，> 1 拒绝）；`StatusCode` 追加 7 个值并给出可重试分类；元数据字段表补全保留字段说明；常量表补真实上限（256KiB/1MiB/64KiB/1024 等）与四个上限的区别；分片连续性校验升格为强制要求；新增 `1.1 协议版本协商` 一节。**头部长度与所有既有字段偏移未变**；该版本允许 `0` 作为 legacy v1（v1.4 起收紧为严格相等）。 |
| v1.3 | 2026-12-04 | 客户端 `ReadLoop` 返回带结束原因的 `ReadLoopResult`（`kStoppedByCallback`/`kPeerClosed`/`kTimeout`/`kClosedByLocal`/`kError`），对端有序关闭不再记为 IO 错误；版本不兼容时服务端主动回 `StatusCode::kVersionMismatch(10)`；嵌入式模式下库内部日志改走 tyke 自己的 sink。**不改任何线上格式** |
| v1.4 | 2026-12-05 | **破坏性**：不再接受未版本化的 `0`，协议版本必须严格等于 `1`；删除 `ReadLoopResult` 的旧 `BoolResult` 兼容访问器；删除 C++ 平铺派发（`serialize_per_connection=false`）与旧 I/O worker 模式（Go 侧同步删除平铺派发与旧定时器任务系统）。头部格式与字段偏移未变 |
| v1.5 | 2026-12-22 | 文档校正与验收补齐（**不改动任何线上字节**）：更正 §1 尾部为 `reserved[0..2]` 三个 uint32 并明确 `reserved[1..2]` 非零不拒收；修正 v1.3 变更日志及 README/注释中 `kVersionMismatch(14)` 笔误为 `10`；将"两侧/两个实现"统一为三侧实现；补充 Windows AF_UNIX 优先/强制命名管道、Rust 常量来源、协议版本与 SDK 版本区分；新增稳定需求 ID 映射、争议项记录、协议兼容流程与可执行漂移检查 |
| v1.6 | 2026-12-23 | 文档与验收补齐（**不改动任何线上字节**）：新增 §5.1 长度上限分工矩阵与解码总长校验顺序（64 位宽算术，`total > 1 MiB` 先于完整性检查判 `invalid` 丢 28 B）；新增 §5.2 错误分类与消费语义（incomplete/超时/对端关闭/版本不兼容/过载等）、批量帧逐子消息交付与 SDK 包装层错误码保留；新增需求 ID `TYKE-PROTO-ERR-001`；`wire/cases.json` 由 24 条扩为 31 条（新增总长边界 5 条 + 错误分类 2 条）；记录总长校验统一的兼容/迁移/回滚决定 |
| v1.7 | 2026-12-24 | 元数据保真契约（**不改动任何线上字节**）：新增 `TYKE-PROTO-META-002`（保留任意 JSON 值、精确整数、未知键不字符串化、null/缺失区分、保留键不可覆盖、越界值判 invalid/EncodeFailed、SDK 编码错误码保留）；新增 §6.1–§6.3；wire 新增 `TYKE-PROTO-META-002` 用例与 encode/decode/re-encode 语义对拍入口 `wire/semantic_cases.json` |
| v1.8 | 2026-12-24 | 容量预算与公平性（**不改动任何线上字节**）：新增服务端级/进程级可配置容量预算默认常量（默认 0=不限制）与 §8.1 容量预算矩阵（计费点、释放点、共享/复制归属、平台实现、Overloaded 反馈、高水位）；每连接 FIFO 与 drain quantum 让出 worker；Rust 全局队列拒绝后 draining/已保留额度/延迟唤醒与关闭回滚；三端写预算拒绝只回 `Overloaded` 不关连接 |
| v1.9 | 2026-12-25 | **SDK/API 2.0、线协议仍为 1**：现役消息类型固定为 0–8，未定义编号统一在业务层拒绝、消费整条且不回包，批量后续合法子消息继续处理；C++ SDK 2.0.0 / SOVERSION 3、Rust 0.2.0、Go SDK/API 2.0 |
