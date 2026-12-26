# Tyke C++ — 本地进程间通信（IPC）框架

Tyke 是一个 **C++17** 的本地 IPC 框架：Linux 走 **Unix 域抽象套接字 + epoll**；
Windows 优先走 **AF_UNIX（Unix 域套接字，Windows 10 1803+）+ IOCP**，系统不支持时
自动回退到 **命名管道 + IOCP**。
提供同步请求-响应、即发即弃、回调、Future 四种发送模式，以及请求存根、过滤器链、连接池。

本目录是 **C++ 实现**；同一套二进制协议另有一份独立的 **Go 实现**
（单独仓库，模块路径 `github.com/cppbugboy/tyke-go`），两端可跨语言互通。

| | 本仓库（C++） | Go 实现 |
|---|---|---|
| 依赖 | 系统 IPC 原语 + 4 个 header-only 库（fmt/json/spdlog/expected） | 标准库 + `go-winio` + `lumberjack` |
| 传输（Windows） | AF_UNIX 优先，回退命名管道 | 同 |
| 并发模型 | 单队列线程池 + 多级时间轮 | 协程池 + 分层时间轮 |
| 适合 | 需要嵌入已有 C++ 进程、对延迟敏感 | 快速开发、GC 托管 |

---

## 1. 项目简介

- **定位**：同一台机器上多进程微服务之间的高速通信中间件。
- **协议**：`[28B 协议头][JSON 元数据][二进制内容]`，小端序；传输帧为 `[4B 总长][1B 类型][载荷]`。
  超过 64 KB 的消息自动分片（每片 64 KB），另支持批量帧（单帧最多 1024 条子消息）。
  完整定义见 [`../PROTOCOL.md`](../PROTOCOL.md)，**协议是唯一权威**，三套实现都以此为准。
- **四个长度上限（互不相同，别混用）**：元数据段 256 KB、内容段 1 MB、单帧载荷 1 MB、
  分片重组后的整条逻辑消息 1 MB。超出任一项都会被拒绝，详见 `../PROTOCOL.md` §8。
- **并发模型**：单队列线程池（FIFO + 自动扩缩容）、多级时间轮（O(1) 定时器）、
  Request/Response 对象池。
- **架构特性**：路由器 + 过滤器链（洋葱模型）、请求存根（异步回调 / Future 超时清理）、
  上下文体系（取消 / 超时 / 值传递）、可注入传输层（测试友好）。

---

## 2. 快速开始（5 分钟）

```bash
# 1. 构建
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. 起完整功能服务端（终端 A）
./build/examples/tyke_server -addr tyke_demo_server

# 3. 跑客户端（终端 B）：四种发送模式
./build/examples/tyke_client -addr tyke_demo_server -listener tyke_demo_client all

# 4. 跑测试（Linux / 单配置生成器）
(cd build/tests && ctest --output-on-failure)
```

Windows 用 `cmake --build build --config Release`，产物在 `build/examples/Release/` 与 `build/tests/Release/`；
跑测试要指定配置（Visual Studio 是多配置生成器，不指定会全部 `Not Run`）：

```bat
cd build\tests && ctest -C Release --output-on-failure
```

最小可运行片段（已随测试编译验证）：

```cpp
#include "tyke/tyke.h"

int main() {
    auto& framework = tyke::App();
    framework.SetThreadPoolCount(4);
    framework.SetLogConfig("./app.log", "debug", 1024, 5);

    if (auto r = framework.Start("1879b1d8-8ab0-4542-8421-8d845eca6587"); !r) {
        return 1;  // r.error() 里有原因
    }

    // 服务端：注册路由
    tyke::Framework::GetRequestRouter()
        .GetRoot()->AddSubGroup("/api/user")->AddRouteHandler("/login",
            [](const tyke::Request&, tyke::Response& resp) {
                resp.SetResult(tyke::StatusCode::kSuccess, "OK")
                    .SetContent(tyke::ContentType::kJson, R"({"ok":true})");
            });

    // 客户端：同步发送（阻塞到收到响应或超时）
    auto req = tyke::Request::Acquire();
    req->SetModule("user_service").SetRoute("/api/user/login");
    tyke::Response resp;
    if (auto r = req->Send("1879b1d8-8ab0-4542-8421-8d845eca6587", resp); !r) {
        tyke::LOG_ERROR("send failed: {}", r.error());
    }

    framework.Shutdown();
}
```

> 注意 `Request` 的 setter 返回的是**引用**（支持 `a.SetX().SetY()`），不是指针。
> `Request::Acquire()` 返回 `shared_ptr`，所以第一次调用要用 `->`，之后是 `.`。

---

## 3. 目录结构

```
tyke-cpp/
├── CMakeLists.txt              # 顶层：C++17、项目信息、第三方头
├── tyke/                       # 库本体
│   ├── CMakeLists.txt          # 显式源文件列表 + 按平台条件编译 + 静态/共享库
│   ├── cmake/                  # tykeConfig.cmake.in / tyke.pc.in（find_package 与 pkg-config）
│   ├── include/tyke/
│   │   ├── tyke.h              # 伞头：一条 include 引入全部公开 API
│   │   ├── common/             # 跨层词汇：StatusCode/ClientId/ConsumeResult、
│   │   │                       # IFrameConsumer（传输↔协议的契约）、传输钩子、
│   │   │                       # 协议长度上限、日志宏
│   │   ├── component/          # 线程池、时间轮、对象池、Context
│   │   ├── protocol/           # 协议层：帧/分片/批量/帧消费者（字节 ↔ 逻辑消息）
│   │   ├── core/               # 业务层：路由/过滤/分发/stub/framework/编解码
│   │   └── ipc/                # 传输层 + 门面：客户端、服务端、连接池、平台 I/O
│   │                           # （ipc_internal_platform.h / ipc_dispatch_queue.h /
│   │                           #  protocol/frame_pipeline.h 是内部头，不随安装导出）
│   └── src/tyke/               # 实现，目录结构与 include 镜像
│       ├── protocol/           # frame.cpp / frame_consumer.cpp
│       └── ipc/                # ipc_platform_win.cpp / ipc_platform_win_afunix.cpp /
│                               # ipc_platform_linux.cpp（只搬字节，不解析协议）
├── examples/
│   ├── server/                 # 完整功能服务端（Framework + 路由 + 过滤器）
│   ├── client/                 # 完整功能客户端（四种发送模式）
│   ├── echo_server/            # ipc 层回显服务端
│   ├── echo_client/            # 回显客户端（长连接 / 短连接 / 大消息）
│   ├── common/                 # 参数解析、Ctrl+C、传输选择（transport.h）
│   ├── batch_server/ client/   # 批量帧
│   ├── pingpong_client/        # 同连接保序校验
│   ├── stress_client/          # 并发压测
│   └── pool_client/            # 连接池
├── tests/                      # Catch2 目标 + run_all.py 统一驱动器
│                               # （win_afunix.py 让测试脚本能直连 Windows AF_UNIX）
└── third_party/                # fmt / nlohmann-json / spdlog（header-only）
```

> `run_all.py` 把 Go 侧对拍程序编译到系统临时目录下的 `tyke_runall_gobin/`（不在仓库树内），
> 不产生仓库内构建产物；旧版文档提到的 `tests/_gobin/` 已废弃。

### 3.1 分层与依赖方向（单向，由 `tests/arch_guard.py` 上锁）

```
common  ──▶  protocol  ──▶  ipc(传输+门面)  ──▶  core(业务)
   （跨层词汇）   （字节↔消息）      （只搬字节）        （路由/存根）
```

- **传输层不再解析协议**：平台文件（IOCP/epoll/命名管道/AF_UNIX）只读写字节，
  帧边界、分片重组、批量帧原子性全部经过 `common::IFrameConsumer` 交给
  `protocol` 实现。想换一种编码，只需要换 `protocol/` 里的实现。
- **协议层可独立复用**：`tyke/protocol/` 不 include `ipc/` 或 `core/`，
  离线工具（日志重放、跨语言对拍）可以只用它。
- **业务层不认识传输实例**：`core` 的公开头只用 common 的词汇
  （`ClientId` / `ConsumeResult` / `ByteRecvCallback`），发送走 common 的
  传输钩子；唯一例外是 `core/framework.h`（它负责进程级服务端的启停）。
- 违反上述任一方向的改动会让 `arch_guard.py` 直接失败（当前检查项数见 `python tyke-cpp/tests/arch_guard.py` 输出的“架构回归检查通过（N 项）”，覆盖 C++ / Go / Rust 三套实现与 `PROTOCOL.md` 漂移检查）。

---

## 4. 核心模块

| 模块 | 目录 | 主要内容 |
|---|---|---|
| **common** | `tyke/common/` | 协议常量（魔数、消息类型 0–8、头大小 28B）、`ProtocolHeader`、**业务状态码** `StatusCode`（0–12，含 `IsRetryableStatus`，唯一上线路的错误码）、**内部错误码** `InternalErrorCode` + `Result<T>/Status`（见 §4.1）、UUID / 时间戳 / 服务名校验、日志宏 |
| **component** | `tyke/component/` | `ThreadPool`（单队列 FIFO + 自动扩缩容）、`TimingWheel`（多级时间轮）、`ObjectPool`/`PooledPtr`、`Context` 体系（`CancelContext` / `TimerContext` / `ValueContext`） |
| **core** | `tyke/core/` | `Framework`（生命周期）、`RequestRouter`/`ResponseRouter` + 过滤器链、`dispatcher`（洋葱模型分发）、`request_stub`（回调 / Future 与超时清理）、`DataProc`（编解码）、`transceiver`（可注入传输层） |
| **ipc** | `tyke/ipc/` | `IpcConnection`（单连接）、`IpcClient`（静态发送）、`IpcServer`（PIMPL，平台多态）、`frame::FrameParser`（帧 / 分片 / 批量）、`frame::FragmentReassembler`（分片重组，四端共用）、`ConnectionPool` |

**关键类型**

- `tyke::Framework` / `tyke::App()`：框架单例。`SetThreadPoolCount` → `SetLogConfig` → `Start(name)` → `Shutdown()`。
  `Shutdown` 原子防重入，关闭顺序固定：**定时器 → 时间轮 → 线程池 → IPC 服务端 → 连接池工厂 → 日志**（顺序不可调，见本 README §10 注意事项）。
- `tyke::Request`：`Acquire()` 从对象池取。四种发送模式：
  `Send`（同步）、`SendAsync`（即发即弃）、`SendAsyncWithFunc`（回调）、
  `SendAsyncWithFuture`（`std::future<Response>`）。
- `tyke::Response`：`SetResult` / `SetContent` / `Send`（经连接回写）/ `SendAsync`（发到 `async_uuid`）；
  `is_send` 原子标志防重复发送。
- `tyke::ReadLoopResult`：`ReadLoop` 的返回值，用 `status()` / `IsPeerClosed()` / `IsClosedByLocal()` /
  `StatusName()` 区分五种结束原因（回调停止 / 对端关闭 / 超时 / 本端关闭 / 协议错误）。
- `tyke::context::ContextFactory`：上下文工厂，返回 `pair<ContextPtr, cancel_func>`，是**唯一**的创建入口。
- `tyke::IpcTransceiver` / `TransceiverProvider`：传输层抽象；生产默认 `DefaultTransceiver`，
  测试可 `Override()` 注入内存实现，无需真起线程池和 IPC 服务端。
- **健康检查**：`IpcServer::IsListening()`（服务端是否在监听）、
  `Framework::IsRunning()`（存活：框架未关闭）与 `Framework::IsReady()`
  （就绪：框架在跑 **且** 服务端在监听）。存活探针失败该重启进程，就绪探针失败
  只该摘流量——两者的区别见 `examples/server` 的「5. 健康检查」一节。

### 4.1 错误模型：两套错误码，严格分开

框架里有两套错误码，用途不同、**不可混用**：

| | 业务错误码 | 内部错误码 |
|---|---|---|
| 类型 | `tyke::StatusCode`（`common/tyke_def.h`） | `tyke::InternalErrorCode`（`common/result.h`） |
| 语义 | 一次**业务请求**的结果（成功 / 超时 / 路由缺失 / 无权限……） | 框架**内部**失败（连接、读写、编解码、生命周期、背压） |
| 是否上线路 | **是**，序列化进元数据 JSON（`status` 字段），跨语言契约 | **否**，只在本进程内用，不序列化、不出现在元数据 |
| 跨语言 | 与 Go 侧 `common.StatusCode` 同表，`arch_guard.py` 校验数值 | 0–7 与 Go 侧 `common.TransportErrorCode` 数值对齐，便于对读日志 |

- **公开 API 不抛异常**：失败用返回值表达。`Status`（无值结果）、`Result<T>`（成功值或
  `Error`）、`Result<bool>`（`FragmentReassembler::Append` 的"已收齐"）、以及显式三态
  `DecodeResult`（`kOk` / `kIncomplete` / `kInvalid`）与 `ConsumeResult`
  （`kIncomplete` / `kDiscard` / `kConsumed`）。库内部只在兜住第三方（nlohmann/spdlog）
  异常时使用 `try/catch`。
- **唯一的跨码转换**：`tyke::ToStatusCode(InternalErrorCode)`（`core/error_mapping.h`，单向）。
  只有在"内部失败要回一条业务错误响应"的边界才调用它：超时 → `kTimeout`、背压 →
  `kOverloaded`、超长/编解码失败 → `kContentError`、其余 → `kInternalError`。
  反向转换不存在，`Response::SetResult` 只接受 `StatusCode`，误传内部码编译期即失败。

```cpp
const tyke::Status started = server.Start(name, callback);
if (!started) {
    // started.error() 是 Error{InternalErrorCode, message}
    std::fprintf(stderr, "start failed: %s (%s)\n",
                 started.error().message().c_str(),
                 tyke::InternalErrorCodeName(started.error().code()));
}
```

---

## 5. 编译构建

### 5.1 依赖

- **CMake ≥ 3.16**（`ctest --test-dir` 需要 3.20+，见 §6 的测试说明）
- **C++17 编译器**：MSVC（VS 2022）或 GCC/Clang
- **第三方库**：fmt、nlohmann/json、spdlog，均为 header-only，随仓库放在 `third_party/include/`

### 5.2 构建

```bash
# Windows（VS 2022）
cmake -S . -B build_vs
cmake --build build_vs --config Release

# Linux
cmake -S . -B build_linux -DCMAKE_BUILD_TYPE=Release
cmake --build build_linux -j
```

产物：`build_vs/lib/Release/tyke.lib`（静态库）、`build_vs/examples/Release/`、`build_vs/tests/Release/`。

### 5.3 可选选项

| 选项 | 默认 | 说明 |
|---|---|---|
| `TYKE_BUILD_EXAMPLES` | 顶层构建时 ON | 构建 `examples/` |
| `TYKE_BUILD_TESTS` | 顶层构建时 ON | 构建 `tests/` 并注册 ctest |
| `BUILD_SHARED_LIBS` | OFF | 构建共享库 |
| `BUILD_BOTH_LIBS` | OFF | 同时产出静态库与共享库（Windows 上文件名 `tyke_static.lib` / `tyke_shared.lib` + `tyke_shared.dll`，避免同名冲突） |
| `TYKE_INSTALL_THIRD_PARTY_HEADERS` | ON | 安装时随包带上 fmt/nlohmann/spdlog/expected 头 |
| `CMAKE_INSTALL_INCLUDEDIR` / `CMAKE_INSTALL_LIBDIR` | GNUInstallDirs 默认 | 安装头文件/库目录；`install`、导出目标、`find_package` 与 `tyke.pc` 均使用同一组变量 |

支持平台：Windows（AF_UNIX 或命名管道）与 Linux（epoll）。其他平台在配置阶段直接报错；
`epoll` 实现仅在 `CMAKE_SYSTEM_NAME STREQUAL "Linux"` 时编译。

### 5.4 作为三方库接入

```bash
cmake --install build_vs --prefix /opt/tyke --config Release
```

```cmake
find_package(tyke 1.1 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE tyke::tyke)   # 自动带上 Threads 与第三方头路径
```

目标名与兼容安排：

| 构建形态 | 导入/导出 target | 说明 |
|---|---|---|
| 默认（单库） | `tyke::tyke` | `BUILD_SHARED_LIBS` 决定静态或共享 |
| `BUILD_BOTH_LIBS=ON` | `tyke::tyke_static`、`tyke::tyke_shared` | 稳定名，按形态区分；`tyke::tyke_shared` 带 `TYKE_USING_DLL` |
| `BUILD_BOTH_LIBS=ON` | `tyke::tyke` | 兼容转发到 `tyke::tyke_static`（INTERFACE IMPORTED），旧调用方无需改动 |

也可以 `add_subdirectory(tyke-cpp)` —— 两种方式拿到的 target 名一致（`tyke::tyke`，双库时另有
`tyke::tyke_static` / `tyke::tyke_shared`）。

`tyke.pc` 的 `prefix` 使用 `${pcfiledir}` 相对路径（默认 `${pcfiledir}/../..`），整个安装前缀
可以整体搬迁后直接使用，无需重新配置；自定义 `CMAKE_INSTALL_LIBDIR`（如 `lib64`）时
`libdir` 与 `includedir` 随安装导出保持一致，非默认 libdir 下的 `find_package` 需通过
`-Dtyke_DIR=<prefix>/<libdir>/cmake/tyke` 定位。`Cflags` 带有 `-DTYKE_VERSION_MAJOR/MINOR/PATCH`
供宿主 `tyke/common/version.h` 拼接 `TYKE_VERSION_STRING`；静态链接时 `pkg-config --static`
通过 `Libs.private: -pthread` 带上线程库（Windows/MSVC 下为空）。

`tyke` 不再把 `FMT_HEADER_ONLY` 作为 PUBLIC 定义传播给宿主——那是 tyke 自己的构建细节。
宿主若已使用 fmt/spdlog，请采用标准用法之一：定义 `FMT_HEADER_ONLY` 后先包含 `<fmt/...>` 再包含
spdlog（tyke 内部同样按 header-only 使用）；或先包含 spdlog 再包含 fmt。若宿主在未定义
`FMT_HEADER_ONLY` 时先包含顶格 `<fmt/format.h>`、后包含使用 bundled fmt 的 spdlog，
会出现 fmt 符号缺失（上游 spdlog/fmt 的头顺序限制，与是否链接 tyke 无关）。

---

> **上线部署**（守护进程、健康探针、容量、故障处置）见仓库根目录的
> [`DEPLOYMENT.md`](../DEPLOYMENT.md)。

## 6. 运行与测试

### 6.1 示例

每个示例对应 `examples/` 下的一个子目录，服务名/模式/条数都通过命令行参数
指定，C++ 与 Go 两个项目的参数形式保持一致。

每个示例的源文件顶部有「这个示例想说明什么 / 运行方式」两段说明，正文按
"1. 读请求 → 2. 写响应 → 3. 路由注册 → 4. 连接回调"这样的顺序分节，可以直接
当教程读。`examples/common/args.h` 只放与框架无关的琐事（参数解析、Ctrl+C
停止），让示例正文专注 tyke 本身的用法。

建议阅读顺序：`echo_server`/`echo_client`（ipc 层原语）→ `server`/`client`
（Framework 全能力）→ `batch_*` / `pingpong_client` / `stress_client` /
`pool_client`（各专项）。

| 程序 | 参数 | 说明 |
|---|---|---|
| `tyke_server` | `-addr <服务名>` | 完整功能服务端：路由分组 + 过滤器链、同步/异步/超时、响应路由器、连接回调与主动推送 |
| `tyke_client` | `-addr <服务名> -listener <本端监听名> [sync\|json\|missing\|timeout\|async\|callback\|future\|all]` | 客户端：四种发送模式 |
| `tyke_echo_server` | `-addr <服务名> -max-conn <N> -io-threshold <N> -io-max <N> -transport auto\|afunix\|pipe` | ipc 层回显服务端（连接/断开/身份回调），启动时打印实际传输与 worker 数 |
| `tyke_echo_client` | `-addr <服务名> -mode long\|short\|large -count <N> -transport auto\|afunix\|pipe` | 长连接 / 短连接 / 大消息（64 KiB 分片），启动时打印实际传输 |
| `tyke_batch_server` | `-addr <服务名>` | 批量帧服务端（逐条回调子消息） |
| `tyke_batch_client` | `-addr <服务名> -count <N>` | 批量帧客户端（1..1024 条子消息） |
| `tyke_pingpong_client` | `-addr <服务名> -count <N>` | 同一连接上的保序校验 |
| `tyke_stress_client` | `-addr <服务名> -clients <N> -messages <M>` | 并发压测 |
| `tyke_pool_client` | `-addr <服务名> -io <N> -min-idle <N> -idle-ms <N>` | 连接池获取/归还/空闲回收 |

```bash
# 完整功能（终端 A / B）
./build/examples/tyke_server -addr tyke_demo_server
./build/examples/tyke_client -addr tyke_demo_server -listener tyke_demo_client all

# ipc 层回显：长连接 / 短连接 / 大消息
./build/examples/tyke_echo_server -addr tyke_demo_echo
./build/examples/tyke_echo_client -addr tyke_demo_echo -mode long -count 20
./build/examples/tyke_echo_client -addr tyke_demo_echo -mode short -count 20
./build/examples/tyke_echo_client -addr tyke_demo_echo -mode large

# 批量帧
./build/examples/tyke_batch_server -addr tyke_demo_batch
./build/examples/tyke_batch_client -addr tyke_demo_batch -count 8

# 观察 AF_UNIX + IOCP 的 worker 按需扩容（阈值 2、上限 4）
./build/examples/tyke_echo_server -addr tyke_demo_echo -io-threshold 2 -io-max 4
./build/examples/tyke_echo_client -addr tyke_demo_echo -mode long -count 20

# 强制命名管道，对比回退路径（两端都要带）
./build/examples/tyke_echo_server -addr tyke_demo_echo -transport pipe
./build/examples/tyke_echo_client -addr tyke_demo_echo -transport pipe -mode short
```

### 6.2 单元测试

```bash
# 12 个测试目标（Windows 多一条命名管道回退用例），170 个 TEST_CASE
(cd build/tests && ctest --output-on-failure)                 # Linux
(cd build/tests && ctest -C Release --output-on-failure)      # Windows（多配置必须指定 -C）

# 单个目标，带详细输出 / 按 tag 过滤
./build/tests/tyke_ipc_test -s
./build/tests/tyke_ipc_test "[ipc]"
```

> **两个坑，都会让测试"看起来绿但没跑"**：
> 1. **`ctest --test-dir` 是 CMake 3.20 才有的参数**。更老的 ctest 会忽略它、打印
>    `No tests were found!!!` 却**返回 0**；
> 2. **Windows 的多配置生成器必须传 `-C <Config>`**，否则每个用例都显示 `Not Run`。
>
> 所以推荐写成 `(cd build/tests && ctest ...)`；`run_all.py` 里已经自动处理了这两点。

| 目标 | 覆盖 |
|---|---|
| `tyke_protocol_test` | 协议常量与结构体布局（偏移即跨语言契约） |
| `tyke_codec_test` | 帧、分片、批量、编解码三态语义、编码侧上限拒绝 |
| `tyke_utils_test` | UUID / 时间戳 / 临时目录 / 服务名校验 |
| `tyke_component_test` | 对象池 / 线程池 / 时间轮 |
| `tyke_core_test` | Request/Response / 路由 / stub / Context / 日志 |
| `tyke_ipc_test` | 真实传输上的端到端（含 ReadLoop 五态、坏帧恢复、空消息、分片校验） |
| `tyke_pool_test` | 连接池（上限口径、空闲回收、并发） |
| `tyke_arch_test` | 架构约束（Context 单例、协议布局、池化） |
| `tyke_threading_knobs_test` | 线程数配置、回调线程上限、阻塞回调下的停止 |
| `tyke_io_worker_mode_test` | I/O worker 按需扩容（阈值语义、上限、并发 accept、停机） |
| `tyke_dispatch_test` | 线程池锁序/指标门控、派发器生命周期/回滚/字节账本 |
| `tyke_perf_test` | 吞吐、延迟、长短连接、背压 |

### 6.3 全量测试（含 Go 侧与跨语言）

```bash
python tyke-cpp/tests/run_all.py                  # 全部套件（本地分组模式）
python tyke-cpp/tests/run_all.py --only cpp       # 只跑 C++ 单测
python tyke-cpp/tests/run_all.py --only cross     # 只跑跨语言（需 tyke-go 侧可编译）
python tyke-cpp/tests/run_all.py --only examples  # 只跑示例冒烟
```

`--only` 可选（可重复）：`arch` / `fmt` / `tidy` / `cpp` / `san` / `cpp-ubsan` / `cpp-tsan` /
`go` / `rust` / `rust-lint` / `rust-san` / `examples` / `cross` / `wire` / `rust-cross` /
`matrix` / `fuzz-smoke` / `perf-baseline` / `stress` / `chaos` / `soak` / `soak-long` /
`win-afunix` / `win-pipe`。

脚本会等待对端真正可连接（而不是固定 sleep）；Go 对拍/示例程序编译到系统临时目录
（`tyke_runall_gobin`），不污染仓库。

#### 6.3.1 内网联合验收入口（三侧源码目录或产物路径）

```bash
# 三侧源码目录：按"当前另一侧支持版本 + 候选侧"跑完整计划矩阵并输出报告
python tyke-cpp/tests/run_all.py --joint --strict \
    --cpp-dir ../tyke-cpp --go-dir ../tyke-go --rust-dir ../tyke-rust \
    --candidate rust-0.2.0 --report-dir /tmp/tyke-accept

# 只给某一侧产物路径（该侧任务内部要求/版本由产物自身证明；源码级门禁记 blocked）
python tyke-cpp/tests/run_all.py --joint --strict \
    --cpp-artifacts /path/to/tyke-cpp-build --go-artifacts /path/to/go-bins \
    --rust-artifacts /path/to/rust-target --report-dir /tmp/tyke-accept

# 带豁免（只能豁免"必测未运行"，不能豁免失败/wire 分歧）
python tyke-cpp/tests/run_all.py --joint --strict --exemptions exemptions.json ...
```

- **模式**：不带 `--strict/--joint` 是本地分组模式（只有失败返回非零，缺工具按跳过）。
  带 `--strict`（或 `--joint`）是严格/发布模式：当前平台的必测组必须全部产生结果，
  必测项未运行、wire 三方 runner 不齐或出现分歧、豁免无效、必测驱动脚本被移除都会返回 `1`。
- **区分四类结果**：`failed`（失败，不可豁免）→ 非零；`required_not_run`（必测未运行/被
  blocked 且组内无 pass）→ 非零，除非有有效豁免；`optional_skipped`（可选工具缺失，如
  `clang-format`/`cargo-fmt`）→ 不判失败；`blocked`（平台/产物路径不满足，如仅给产物的
  sanitizer、非 Linux 的 UBSan/TSan）→ 报告显式列出，严格模式下必测组只有 blocked 视为未运行。
- **平台必测组**：
  - 两平台：`arch` `cpp` `san` `go` `rust` `rust-lint` `rust-san` `examples` `cross`
    `rust-cross` `wire` `matrix` `fuzz-smoke` `perf-baseline` `stress` `chaos` `soak-long`；
  - 仅 Linux：`cpp-ubsan` `cpp-tsan`（Windows/MSVC 记 not_applicable）；
  - 仅 Windows：`win-afunix` `win-pipe`（Linux 记 not_applicable）；
  - 可选组（缺工具可跳过）：`fmt` `tidy`（缺 clang-format/clang-tidy）；
    `soak` 保留 90s 本地快跑，必测长跑用 `soak-long`（默认 600s，可用 `--long-soak-seconds` 覆盖）。
- **豁免文件**（JSON 列表或 `{"exemptions":[...]}`）每条必须有 `group`/`owner`/`ticket`/`expires`
  （`YYYY-MM-DD`，UTC，过期或格式错即无效）；未知分组、重复豁免、对 `wire` 的豁免都是错误；
  `items` 可选（仅用于说明范围）。只对当前平台必测组的 `required_not_run` 生效。
- **报告**（`--report-dir`）：`report.json`（逐项状态、分组汇总、版本/工具链/制品指纹、
  wire 摘要、后端证明、性能基线、豁免与判定）、`report.md`（验收摘要）、`logs/`（失败项
  完整日志）、`wire_report.json`、`wire_summary.json`、`backend_proofs.json`、
  `perf_baseline.json`、`versions.json`。每侧版本记录 SDK 版本（C++ `CMakeLists.txt`、
  Go 构建注入的 `TYKE_VERSION`、Rust workspace version）、协议版本常量、编译器/工具链
  版本与关键产物 sha256；取不到的写 `blocked:...` 不猜测。
- **性能基线回归阈值**：`--perf-baseline-file baseline.json`（格式即 `perf_baseline.json`，
  可加 `min_ratio` 默认 0.5），任一指标低于 `value * ratio` 判定失败。
- **Windows 后端实例证明**：`win-afunix` / `win-pipe` 对 C++/Go/Rust 逐侧启动真实服务端，
  用 `-transport afunix|pipe` 强制后端，读取服务端/客户端 `transport=` 行并核对内核对象
  （AF_UNIX 套接字文件存在且可裸连接、无管道；pipe 管道存在、无套接字文件）；本机 Winsock
  不支持 AF_UNIX 时记 `unverified`（blocked），不伪装通过。

新增/修订套件一览：

| 套件 | 内容 |
|---|---|
| `cpp-ubsan` / `cpp-tsan` | Linux 上 `-DTYKE_SANITIZE=undefined|thread` 独立构建 + ctest（不含 perf）；Windows MSVC 记 N/A |
| `san` / `cpp-ubsan` / `cpp-tsan` 构建参数 | Linux 上额外传 `-DCMAKE_C_FLAGS_RELEASE=-O1 -DNDEBUG`、`-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG`（gcc 9 在 `-O3` + sanitizer 下编译大量 fmt 模板 TU 单文件可耗十几分钟；`-O1` 不改变检测语义）；Windows/MSVC 保持默认 |
| `fuzz-smoke` | C++ `TYKE_BUILD_FUZZERS_SMOKE=ON` 三个固定种子目标 + Go `go test -run ^Fuzz` 种子 + Rust `fuzz_smoke` 示例 2048 输入 |
| `perf-baseline` | 采集 C++ `tyke_perf_test` 指标、Go 4 个 Benchmark（ns/op）、Rust echo 200 条墙钟；写 `perf_baseline.json` 并可做阈值回归 |
| `matrix` | C++/Go/Rust 服务端 × 客户端共 9 组长连接 echo（Rust 客户端无 `-count`，固定 20 条） |
| `win-afunix` / `win-pipe` | Windows 强制后端的逐侧实例证明 + 该后端上的 9 组矩阵 |
| `soak-long` | `chaos_soak.py --only soak --seconds <N>`（默认 600s） |

C++ 侧的三个质量门禁各自可以单独跑，工具不在 PATH 上时按"跳过"处理而不是失败：

```bash
python tyke-cpp/tests/format_check.py   # clang-format --dry-run --Werror（111 个文件）
python tyke-cpp/tests/tidy_check.py     # clang-tidy，规则见 tyke-cpp/.clang-tidy
python tyke-cpp/tests/run_all.py --only san   # -DTYKE_SANITIZE=address 构建 + ctest
```

| 套件 | 内容 | 工具缺失时 |
|---|---|---|
| `fmt` | `clang-format -i` 后的格式是否仍然合规 | 跳过（`TYKE_CLANG_FORMAT` 可指定路径） |
| `tidy` | `bugprone-*` + `clang-analyzer-*`，31 个编译单元并行 | 跳过（`TYKE_CLANG_TIDY` 可指定路径） |
| `san` | 独立 `build_test/asan` 目录，ASan 下跑除 `tyke_perf_test` 外的全部 ctest | 工具链不支持时构建即失败 |
| `rust-lint` | `cargo clippy --workspace --all-targets -D warnings` + `cargo fmt --all -- --check`；`undocumented_unsafe_blocks = "deny"` 要求每个 `unsafe` 块带 `// SAFETY:` 注释 | 跳过（无 cargo 时） |
| `rust-san` | `RUSTC_BOOTSTRAP=1 RUSTFLAGS="-Zsanitizer=address"` 下 `cargo test --workspace`（含泄漏检测），随后 `cargo miri test` 跑 `tyke-common` / `tyke-protocol` | ASan 需要工具链自带运行时（Windows 自动拼 MSVC 运行时 PATH）；Miri 未安装时跳过并写明原因 |

> Linux 上 sanitizer 构建（`asan` / `cpp-ubsan` / `cpp-tsan`）自动加
> `-DCMAKE_C_FLAGS_RELEASE=-O1 -DNDEBUG`、`-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG`
> （gcc 9 在 `-O3` + 插桩下编译大量 fmt 模板 TU 可耗十几分钟，`-O1` 不改变检测语义），
> 并把 `cmake --build --parallel` 限制为 `min(4, cpu//2)`（可用 `TYKE_CMAKE_JOBS` 覆盖）。
> 若 host 的 `/etc/ld.so.preload` 注入了系统库（如麒麟 V10 的 `libzfsxpreload.so`），
> ASan 运行时会因加载顺序直接 abort，驱动器检测到后自动把本工具链的 `libasan.so`
> 前置到 `LD_PRELOAD`；`cpp-tsan` 若因 host 工具链缺少 `libtsan_preinit.o`
> （libtsan 与 gcc 版本不匹配）无法链接，该项显式记 `blocked`（环境限制，未验证）。

> `tidy_check.py` 用**合成的编译 flags**（与 `tyke/CMakeLists.txt` 的宏一致）而不是
> `compile_commands.json`：Windows 默认的 Visual Studio 多配置生成器不产出编译数据库，
> 而本仓库的 third_party 全是头文件库，flags 少且稳定。
> 已知的平台性误报（`__declspec(dllexport)` 让 clang 把隐式特殊成员当 `noexcept`，
> 进而对含 `unordered_map` 的元数据类型报 `bugprone-exception-escape`）就地用
> `NOLINTNEXTLINE` 加理由屏蔽。

**跨语言对拍**（手工跑）：两侧的示例程序参数一致，任一侧作服务端、另一侧作客户端即可：

```bash
# C++ 服务端 + Go 客户端（大消息）
./build/examples/tyke_echo_server -addr tyke_cross                        # 终端 A
(cd ../tyke-go && go run ./examples/echo_client -addr tyke_cross -mode large)  # 终端 B（Go 仓库并排放置时）

# Go 服务端 + C++ 客户端（批量帧）
(cd ../tyke-go && go run ./examples/batch_server -addr tyke_cross)        # 终端 A（Go 仓库并排放置时）
./build/examples/tyke_batch_client -addr tyke_cross -count 8              # 终端 B
```

---

## 7. 服务端可调参数

通过 `IpcServer::SetOptions()`（或 `FrameworkOptions::server_options`）在 `Start()` 前设置。
**两个平台的字段集合完全相同**，跨平台代码不必写 `#ifdef`；不生效的字段会明确标注。

| 字段 | 默认 | 说明 | 平台 |
|---|---|---|---|
| `max_connections` | `1024` | 最大并发连接数，0 = 不限制；在 accept 处判定 | 两平台 |
| `max_pending_per_client` | `4096` | 每连接待派发**条数**上限，超限关闭该连接（只影响慢消费者） | 两平台 |
| `max_pending_bytes_per_client` | `64 MB` | 每连接待派发**字节**上限。只数条数时 4096 × 1 MB = 最坏 4 GB/连接 | 两平台 |
| `max_pending_write_bytes_per_client` | `4 MB` | 每连接**待写**字节上限。对端不读时超限关闭该连接 | 两平台 |
| `read_chunk_size` | `64 KB` | 单次读缓冲大小 | 两平台 |
| `io_worker_threshold` | `16` | **每个 worker 承载的连接数阈值**（不是连接上限）。worker 数 = `ceil(已建立连接数 / N)`，再夹到 `[min, max]`。事件密集网关调小（8～16），大量空闲长连接可调大 | 两平台 |
| `io_worker_max_workers` | `0`（CPU 核数） | worker 数量上限。手动配置优先，不会被 CPU 核数改小；硬上限 64 | 两平台 |
| `io_worker_min_workers` | `1` | 启动时先创建的 worker 数 | 两平台 |
| `raise_fd_limit` | `true` | 启动时把 `RLIMIT_NOFILE` 的 soft 抬到 hard | 仅 Linux |
| `clamp_max_connections_to_fd_budget` | `true` | fd 预算不足时把**有效**上限夹到 `soft - 16` 并 WARN；`GetOptions()` 仍返回原值 | 仅 Linux |
| `validate_fd_budget` | `false` | fd 预算不足时是否让 `Start()` 直接失败 | 仅 Linux |
| `listen_backlog` | `128` | 并发监听实例数：命名管道后端为预创建的空闲管道数，AF_UNIX 后端为并发 `AcceptEx` 上限 | 仅 Windows；Linux 由 `listen()` backlog 承担 |

### `FrameworkOptions`

```cpp
tyke::FrameworkOptions options;
options.allow_non_uuid_name = true;   // 允许可读服务名（默认只接受 36 字符 UUID）
options.server_options.max_connections = 256;
tyke::App().SetOptions(options);
```

> **一个进程只有一个 IPC 服务端**：`Framework::Server()` 固定返回进程级
> `GetGlobalIpcServer()`，与 Go 侧 `App().Server()` 同一模型。需要多个监听地址时，
> 请绕过 Framework 直接创建独立的 `IpcServer` 实例并自行管理它们的生命周期——
> 不要指望用多个 Framework 实例来做到这一点。

> **`listen_backlog` 为什么必须存在**：命名管道没有内核 backlog，`WaitNamedPipe` 只在
> **存在空闲实例**时成功。服务端按 `listen_backlog` 预建实例，并在每个实例被连上后
> 立即补建，使空闲实例数维持在配置水位（默认 128），短连接风暴下不会耗尽实例。
> AF_UNIX 后端用同一个水位维持**并发 `AcceptEx` 数量**：短连接风暴时，已经就绪的
> 连接不会因为"下一次 accept 还没投递"而积压在 backlog 里。

> **Linux 的 `ulimit -n` 默认已经能自理**：每条连接占 1 个 fd，而不少发行版 soft 上限
> 正好是 1024，与 `max_connections` 撞车。tyke 的默认顺序是：先尝试把 soft 抬到 hard
> （非特权进程的合法操作）；
> 抬不动就按 `clamp_max_connections_to_fd_budget` 把有效上限夹到 `soft - 16` 并打 WARN；
> 想让预算不足直接失败，设 `validate_fd_budget = true`。宿主若刻意收紧 fd 预算，
> 把 `raise_fd_limit` 设为 `false` 即可，tyke 不会去碰 rlimit。

---

## 8. 依赖与跨语言

- **Windows 传输选择**：默认优先 AF_UNIX（`AfUnixAvailable()` 在进程内探测一次并
  缓存），不可用时回退命名管道；两种传输都是 IOCP + 重叠 I/O，`ServerOptions` 的
  `io_worker_*` / `listen_backlog` 语义一致。进程环境变量
  `TYKE_DISABLE_AFUNIX=1` 可强制回退（必须在第一次创建 `IpcServer` / `IpcConnection`
  之前设置），示例见 `examples/common/transport.h`。
- **运行期依赖**：只有操作系统的 IPC 原语，不加载任何外部动态库。
- **Linux 系统库**：`pthread`。`tyke/CMakeLists.txt` 用 `find_package(Threads REQUIRED)` +
  `PUBLIC Threads::Threads` 声明，`tykeConfig.cmake` 里用 `find_dependency(Threads)` 传递。
  静态库不会把 `libpthread` 打进体内，必须由 tyke 自己声明，否则使用方链接期会报
  `undefined reference to 'pthread_create'`。
- **编译期依赖**：`third_party/include/` 下的 fmt、nlohmann/json、spdlog（header-only）。
  `tykeConfig.cmake` 会把它们一并带进 `INTERFACE` 头路径；若改宿主已提供同版本头，
  用 `TYKE_INSTALL_THIRD_PARTY_HEADERS=OFF` 关掉。
- **协议版本**：`ProtocolHeader::reserved[0]` 承载版本号（当前 `1`），必须**严格等于**当前版本；
  其它值（包括未版本化的 `0`）由服务端主动回 `StatusCode::kVersionMismatch(10)`（版本不兼容；详见根目录 `PROTOCOL.md` §3），而不是静默丢帧让对端超时。
- **跨语言**：与 Go 实现（`github.com/cppbugboy/tyke-go`）逐字节兼容（28B 头、魔数、消息类型、分片/批量帧、
  严格的分片连续性校验全部同步）。元数据 JSON 的**键序**两端不同（C++ 按字母序、Go 按声明序），
  语义等价——所以**不要用整条消息的哈希做跨语言一致性校验**，要解析后逐字段比。

---

## 9. 四种发送模式

```cpp
// 1. 同步：阻塞到收到响应或超时
tyke::Response resp;
req->Send(server_uuid, resp, /*timeout_ms=*/5000);

// 2. 即发即弃：不等待响应
req->SendAsync(server_uuid);

// 3. 回调：响应到达时在回调里处理
req->SendAsyncWithFunc(server_uuid, [](const tyke::Response& r) {
    // r.GetResult(status, reason); r.GetContent(ct, bytes);
});

// 4. Future：自己决定什么时候等
auto future = req->SendAsyncWithFuture(server_uuid);
if (future) {
    auto resp = future->get();   // std::future<Response>
}
```

运行指标导出（回调式，不绑定后端；框架每 5 秒推送一次）：

```cpp
tyke::SetMetricsSink([](const tyke::MetricsSnapshot& s) {
    std::printf("tasks=%llu queue=%d active=%d conns=%lld stubs=%lld\n",
                (unsigned long long)s.tasks_completed, s.queue_size, s.active_workers,
                (long long)s.connected_clients, (long long)s.pending_stubs);
});
// 也可以按需采集一次：auto s = tyke::CollectMetrics(&framework.Server());
// 连接数也可单独读取：framework.Server().GetConnectedClientCount()
```

---

## 10. 注意事项

- **传输是明文**（自 2026-06 起不再加密，也没有对端身份校验）。信任边界是"同机的所有进程"，
  **不得跨安全域暴露**；敏感数据请在业务层做端到端加密。需要按进程做策略时，服务端可用
  `SetCredentialsCallback` 拿到对端 pid/uid/gid（Linux `SO_PEERCRED`、Windows `GetNamedPipeClientProcessId`）。
- **单个 `IpcConnection` 非线程安全**：同一连接不可被多线程并发 `Write` / `ReadLoop` / `Connect` / `Close`；
  并发收发请用独立连接。`ReadLoop` 内部另有并发读守卫，误用时会返回 `kError` 而不是静默错乱。
- **关闭顺序不可调**：`Framework::Shutdown()` 固定为 定时器 → 时间轮 → 线程池 → IPC 服务端 → 连接池工厂 → 日志，
  否则可能 use-after-free 或日志丢失。
- **对象池**：`Request::Acquire()` / `Response::Acquire()` 返回池化 `shared_ptr`，引用归零自动
  `Reset()` 并归还；不要保存裸指针跨作用域（`GetMagic()` 已改为返回值拷贝，不再暴露内部缓冲区）。
- **超时语义**：请求元数据里的 `timeout` 为 0 时按默认 5000 ms 处理（与 Go 实现一致）；
  服务端处理超时会自动回一条 `StatusCode::kTimeout`。
- **平台支持**：仅 **Windows** 与 **Linux**。Linux 实现使用 `epoll` / `eventfd` / `accept4`，
  **不支持 macOS**（CMake 的 `UNIX` 分支会尝试编译它，但那些系统调用在 macOS 上不存在）。
- **协议变更记录**：见 `../PROTOCOL.md` 末尾的变更日志；任何改动都必须同步到 Go 与 Rust 实现。

---

相关文档：[`../PROTOCOL.md`](../PROTOCOL.md)（线协议，仓库根目录，三实现共有）。
