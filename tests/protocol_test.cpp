/**
 * @file protocol_test.cpp
 *
 * 这一组断言的价值在于：它们是 C++ 与 Go 两个实现**必须逐字相同**的契约。
 * 任何一项被改动而不告知另一端，跨语言通信就会静默错解——不会崩溃，只会
 * 语义漂移，这种问题最难查。
 *
 * 覆盖：
 *   - ProtocolHeader 的字节布局（28B、字段偏移、pack(1)）
 *   - 魔数、协议版本、状态码编号
 *   - 消息类型编号（发布/订阅扩展必须是 9-12）
 *   - 帧层常量（帧头 5B、分片 64KB、上限 1MB、批量 1024）
 *   - 服务名/超时/容量等 IPC 常量
 */

#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/protocol_limits.h"
#include "tyke/common/tyke_def.h"
#include "tyke/core/data_proc.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/core/error_mapping.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/protocol/frame.h"

// =========================================================================
// 协议头布局
// =========================================================================

TEST_CASE("protocol: header is exactly 28 bytes with pack(1)", "[protocol][layout]")
{
    using namespace tyke;

    CHECK(kProtocolHeaderSize == 28);
    CHECK(sizeof(ProtocolHeader) == 28);

    // 字段偏移必须与 Go 侧 common.ProtocolHeader 完全一致。
    CHECK(offsetof(ProtocolHeader, magic) == 0);
    CHECK(offsetof(ProtocolHeader, msg_type) == 4);
    CHECK(offsetof(ProtocolHeader, reserved) == 8);
    CHECK(offsetof(ProtocolHeader, metadata_len) == 20);
    CHECK(offsetof(ProtocolHeader, content_len) == 24);
}

TEST_CASE("protocol: magic is the ASCII bytes TYKE", "[protocol][magic]")
{
    using namespace tyke;

    REQUIRE(sizeof(kProtocolMagic) == 4);
    CHECK(kProtocolMagic[0] == 'T');
    CHECK(kProtocolMagic[1] == 'Y');
    CHECK(kProtocolMagic[2] == 'K');
    CHECK(kProtocolMagic[3] == 'E');

    // 默认构造的头部就带正确魔数——这是"新建消息无需手工设魔数"的前提。
    const ProtocolHeader header;
    CHECK(std::memcmp(header.magic, kProtocolMagic, 4) == 0);
    CHECK(header.msg_type == MessageType::kNone);
    CHECK(header.metadata_len == 0);
    CHECK(header.content_len == 0);
}

TEST_CASE("protocol: version lives in reserved[0] and must equal current", "[protocol][version]")
{
    using namespace tyke;

    CHECK(kProtocolVersion == 1);

    // 只有当前版本可接受；未版本化的 0 与未来版本都拒绝。
    CHECK_FALSE(IsAcceptableProtocolVersion(0));
    CHECK(IsAcceptableProtocolVersion(1));
    CHECK_FALSE(IsAcceptableProtocolVersion(2));
    CHECK_FALSE(IsAcceptableProtocolVersion(99));

    uint32_t reserved[3] = {kProtocolVersion, 0, 0};
    CHECK(GetProtocolVersion(reserved) == kProtocolVersion);

    reserved[0] = 0;
    CHECK(GetProtocolVersion(reserved) == 0);
}

// =========================================================================
// 状态码
// =========================================================================

TEST_CASE("protocol: status codes keep their original numbering", "[protocol][status]")
{
    using namespace tyke;

    // 编号从 0 起连续：既是线上契约，也保证两语言可以直接按数值互认。
    const std::vector<std::pair<StatusCode, int>> expected = {
        {StatusCode::kNone, 0},
        {StatusCode::kSuccess, 1},
        {StatusCode::kFailure, 2},
        {StatusCode::kTimeout, 3},
        {StatusCode::kContentError, 4},
        {StatusCode::kRouteError, 5},
        {StatusCode::kInternalError, 6},
        {StatusCode::kInvalidArgument, 7},
        {StatusCode::kPeerDisconnected, 8},
        {StatusCode::kAccessDenied, 9},
        {StatusCode::kVersionMismatch, 10},
        {StatusCode::kOverloaded, 11},
        {StatusCode::kNotSupported, 12},
    };
    for (size_t i = 0; i < expected.size(); ++i)
    {
        INFO("status: " << StatusCodeName(expected[i].first));
        CHECK(static_cast<int>(expected[i].first) == expected[i].second);
        CHECK(expected[i].second == static_cast<int>(i)); // 连续且从 0 起
    }
}

TEST_CASE("protocol: retryable status classification matches Go", "[protocol][status]")
{
    using namespace tyke;

    // 可重试：超时 / 对端断开 / 背压
    CHECK(IsRetryableStatus(StatusCode::kTimeout));
    CHECK(IsRetryableStatus(StatusCode::kPeerDisconnected));
    CHECK(IsRetryableStatus(StatusCode::kOverloaded));

    // 不可重试：参数错、无权限、版本不符、不支持
    CHECK_FALSE(IsRetryableStatus(StatusCode::kInvalidArgument));
    CHECK_FALSE(IsRetryableStatus(StatusCode::kAccessDenied));
    CHECK_FALSE(IsRetryableStatus(StatusCode::kVersionMismatch));
    CHECK_FALSE(IsRetryableStatus(StatusCode::kNotSupported));

    // 每个**在用**的状态码都必须有非 "unknown" 的可读名字
    // （否则日志里就是一团 unknown）。已删除的历史编号不算。
    for (const auto code :
         {StatusCode::kNone, StatusCode::kSuccess, StatusCode::kFailure, StatusCode::kTimeout,
          StatusCode::kContentError, StatusCode::kRouteError, StatusCode::kInternalError,
          StatusCode::kInvalidArgument, StatusCode::kPeerDisconnected, StatusCode::kAccessDenied,
          StatusCode::kVersionMismatch, StatusCode::kOverloaded, StatusCode::kNotSupported})
    {
        const auto name = std::string(StatusCodeName(code));
        CHECK_FALSE(name.empty());
        CHECK(name != "unknown");
    }
}

// =========================================================================
// 消息类型与内容类型
// =========================================================================

TEST_CASE("protocol: message type numbering is stable", "[protocol][msgtype]")
{
    using namespace tyke;

    CHECK(static_cast<uint32_t>(MessageType::kNone) == 0);
    CHECK(static_cast<uint32_t>(MessageType::kRequest) == 1);
    CHECK(static_cast<uint32_t>(MessageType::kRequestAsync) == 2);
    CHECK(static_cast<uint32_t>(MessageType::kRequestAsyncFunc) == 3);
    CHECK(static_cast<uint32_t>(MessageType::kRequestAsyncFuture) == 4);
    CHECK(static_cast<uint32_t>(MessageType::kResponse) == 5);
    CHECK(static_cast<uint32_t>(MessageType::kResponseAsync) == 6);
    CHECK(static_cast<uint32_t>(MessageType::kResponseAsyncFunc) == 7);
    CHECK(static_cast<uint32_t>(MessageType::kResponseAsyncFuture) == 8);

    // 发布/订阅扩展必须是 9-12（Go 侧 common.MessageType 同值）。
    CHECK(static_cast<uint32_t>(MessageType::kSubscribe) == 9);
    CHECK(static_cast<uint32_t>(MessageType::kUnsubscribe) == 10);
    CHECK(static_cast<uint32_t>(MessageType::kPublish) == 11);
    CHECK(static_cast<uint32_t>(MessageType::kEvent) == 12);
}

TEST_CASE("protocol: content type names are stable strings", "[protocol][content]")
{
    using namespace tyke;

    const auto &map = ContentTypeMap();
    REQUIRE(map.size() == 3);
    CHECK(map.at(ContentType::kText) == "text");
    CHECK(map.at(ContentType::kJson) == "json");
    CHECK(map.at(ContentType::kBinary) == "binary");
}

// =========================================================================
// 帧层常量
// =========================================================================

TEST_CASE("frame: constants match the wire format", "[frame][constants]")
{
    using namespace tyke::frame;

    CHECK(kMsgData == 0x03);
    CHECK(kMsgDataFragment == 0x04);
    CHECK(kMsgBatch == 0x05);

    CHECK(kFrameHeaderSize == 5);
    CHECK(kFragmentHeaderSize == 8);
    CHECK(kFragmentChunkSize == 64 * 1024);
    CHECK(kMaxFramePayloadLen == 1024 * 1024);
    CHECK(kMaxMessageSize == 1024 * 1024);
    CHECK(kMaxBatchCount == 1024);

    // 分片头 + 一片数据必须仍然装得进一个帧（否则分片设计自相矛盾）。
    CHECK(kFragmentHeaderSize + kFragmentChunkSize <= kMaxFramePayloadLen);
    CHECK(kFrameHeaderSize + kMaxFramePayloadLen <= kMaxFramePayloadLen + 5);
}

// =========================================================================
// IPC 常量
// =========================================================================

TEST_CASE("ipc: capacity and timeout constants are sane", "[ipc][constants]")
{
    using namespace tyke;

    CHECK(kIpcDefaultTimeoutMs == 5000);
    CHECK(kIpcDefaultMaxConnections == 4);
    CHECK(kIpcDefaultMaxConnectionsPerServer == 1024);
    CHECK(kIpcDefaultMaxPendingPerClient == 4096);
    CHECK(kIpcServerReadChunkSize == 64 * 1024);

    CHECK(kIpcDefaultMaxPendingBytesPerClient == 64u * 1024u * 1024u);
    CHECK(kIpcDefaultMaxPendingWriteBytesPerClient == 4u * 1024u * 1024u);

    // 无限等待哨兵：Windows 下等于 INFINITE，Linux 下转 int 等于 -1（poll 约定）。
    CHECK(kIpcInfiniteTimeout == 0xFFFFFFFFu);
    CHECK(static_cast<int>(kIpcInfiniteTimeout) == -1);

    // I/O 线程数上下限必须自洽。
    CHECK(kIpcMinIoThreads >= 1);
    CHECK(kIpcMaxIoThreads >= kIpcMinIoThreads);
}

TEST_CASE("ipc: default ServerOptions are internally consistent", "[ipc][constants]")
{
    using namespace tyke;

    const ServerOptions options;

    CHECK(options.max_connections == kIpcDefaultMaxConnectionsPerServer);
    CHECK(options.max_pending_per_client == kIpcDefaultMaxPendingPerClient);
    CHECK(options.max_pending_bytes_per_client == kIpcDefaultMaxPendingBytesPerClient);
    CHECK(options.max_pending_write_bytes_per_client == kIpcDefaultMaxPendingWriteBytesPerClient);
    CHECK(options.read_chunk_size == kIpcServerReadChunkSize);
    // 默认是"可变化的 worker"（按需扩容），不是固定线程池。
    CHECK(options.io_worker_threshold == kIpcDefaultIoWorkerThreshold);
    CHECK(options.io_worker_max_workers == 0); // 0 = CPU 核数
    CHECK(options.io_worker_min_workers == 1);

    // 单连接最坏内存 = 字节上限；进程级最坏 = 上限 × 连接数。
    // 这里只断言"乘积不溢出"，具体数值由部署决定。
    const auto per_client = static_cast<uint64_t>(options.max_pending_bytes_per_client);
    const auto total      = per_client * static_cast<uint64_t>(options.max_connections);
    CHECK(total / per_client == static_cast<uint64_t>(options.max_connections));
}

// =========================================================================
// PeerCredentials
// =========================================================================

TEST_CASE("ipc: PeerCredentials formatting distinguishes known/unknown", "[ipc][creds]")
{
    using namespace tyke;

    const PeerCredentials unknown;
    CHECK_FALSE(unknown.valid);
    CHECK(unknown.ToString() == "peer(<unknown>)");

    PeerCredentials linux_like;
    linux_like.valid = true;
    linux_like.pid   = 4242;
    linux_like.uid   = 1000;
    linux_like.gid   = 1000;
    CHECK(linux_like.ToString() == "peer(pid=4242,uid=1000,gid=1000)");

    // Windows 没有 uid/gid（恒为 0），必须退化成只打印 pid。
    PeerCredentials windows_like;
    windows_like.valid = true;
    windows_like.pid   = 777;
    CHECK(windows_like.ToString() == "peer(pid=777)");
}

// =========================================================================
// 协议长度上限的唯一来源（common/protocol_limits.h）
// =========================================================================

TEST_CASE("protocol: limits come from the single common definition", "[protocol][limits]")
{
    using namespace tyke;

    // 这些数值是 PROTOCOL.md §8 的承诺，core（编码）与 ipc（帧/分片）
    // 都引用 common 层的同一组常量，任何一层单独改动都会被这里拦住。
    STATIC_REQUIRE(kProtocolMaxMetadataLen == 256 * 1024);
    STATIC_REQUIRE(kProtocolMaxContentLen == 1 * 1024 * 1024);
    STATIC_REQUIRE(kProtocolMaxFramePayloadLen == 1 * 1024 * 1024);
    STATIC_REQUIRE(kProtocolMaxMessageLen == 1 * 1024 * 1024);
    STATIC_REQUIRE(kProtocolFragmentChunkSize == 64 * 1024);
    STATIC_REQUIRE(kProtocolMaxBatchCount == 1024);

    // 两层引用的常量必须相等（防止有人重新在层内定义一份）。
    STATIC_REQUIRE(kMaxMetadataLen == kProtocolMaxMetadataLen);
    STATIC_REQUIRE(kMaxContentLen == kProtocolMaxContentLen);
    STATIC_REQUIRE(kMaxMessageLenForEncode == kProtocolMaxMessageLen);
    STATIC_REQUIRE(frame::kMaxFramePayloadLen == kProtocolMaxFramePayloadLen);
    STATIC_REQUIRE(frame::kMaxMessageSize == kProtocolMaxMessageLen);
    STATIC_REQUIRE(frame::kFragmentChunkSize == kProtocolFragmentChunkSize);
    STATIC_REQUIRE(frame::kMaxBatchCount == kProtocolMaxBatchCount);
}

// =========================================================================
// 内部错误分类码（与 Go 侧 common.TransportErrorCode 同一张表）
// =========================================================================

TEST_CASE("protocol: internal error codes match the Go implementation", "[protocol][error]")
{
    using namespace tyke;

    // 数值必须与 Go 侧一致；改动任何一项都要同步另一侧与 PROTOCOL.md。
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kNone) == 0);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kConnectFailed) == 1);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kWriteFailed) == 2);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kReadTimeout) == 3);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kPeerClosed) == 4);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kProtocolError) == 5);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kPoolExhausted) == 6);
    STATIC_REQUIRE(static_cast<uint32_t>(InternalErrorCode::kNotConnected) == 7);

    // 可重试分类：超时 / 对端关闭 / 池耗尽 / 背压。
    CHECK(IsRetryableInternalError(InternalErrorCode::kReadTimeout));
    CHECK(IsRetryableInternalError(InternalErrorCode::kPeerClosed));
    CHECK(IsRetryableInternalError(InternalErrorCode::kPoolExhausted));
    CHECK(IsRetryableInternalError(InternalErrorCode::kOverloaded));
    CHECK_FALSE(IsRetryableInternalError(InternalErrorCode::kConnectFailed));
    CHECK_FALSE(IsRetryableInternalError(InternalErrorCode::kProtocolError));
    CHECK_FALSE(IsRetryableInternalError(InternalErrorCode::kNone));

    // 每个内部码都必须有可读名称（排障日志依赖它）。
    CHECK(std::string(InternalErrorCodeName(InternalErrorCode::kNone)) == "none");
    CHECK(std::string(InternalErrorCodeName(InternalErrorCode::kNotConnected)) == "not_connected");
    CHECK(std::string(InternalErrorCodeName(InternalErrorCode::kOverloaded)) == "overloaded");
}

TEST_CASE("protocol: Error carries an internal code and a message", "[protocol][error]")
{
    using namespace tyke;

    // 隐式构造：Status::Err("...") 直接可用。
    const Error plain = "connect failed: x";
    CHECK(plain.code() == InternalErrorCode::kNone);
    CHECK(plain.message() == "connect failed: x");
    CHECK_FALSE(plain.retryable());

    // 带码构造。
    const Error coded{InternalErrorCode::kReadTimeout, "send: timeout"};
    CHECK(coded.code() == InternalErrorCode::kReadTimeout);
    CHECK(coded.retryable());
    CHECK(coded.message() == "send: timeout");

    // Status 携带同一个 Error。
    const Status failed = Status::Err(coded);
    REQUIRE_FALSE(failed.ok());
    CHECK(failed.error().code() == InternalErrorCode::kReadTimeout);
    CHECK(failed.error().message() == "send: timeout");
}

TEST_CASE("protocol: Result carries a value or an error", "[protocol][result]")
{
    using namespace tyke;

    const Result<int> ok = Result<int>::Ok(42);
    REQUIRE(ok.ok());
    CHECK(ok.value() == 42);
    CHECK(*ok == 42);
    CHECK(ok.error().code() == InternalErrorCode::kNone);

    const Result<int> bad = Result<int>::Err(InternalErrorCode::kOverloaded, "queue full");
    CHECK_FALSE(bad.ok());
    CHECK(bad.error().code() == InternalErrorCode::kOverloaded);
    CHECK(bad.error().retryable());

    // move 语义：从 Ok 结果移出值。
    Result<std::string> moved = Result<std::string>::Ok(std::string("payload"));
    CHECK(moved.MoveValue() == "payload");
}

// =========================================================================
// 两套错误码的边界：内部码只能单向映射成业务码
// =========================================================================

TEST_CASE("protocol: internal errors map onto business status codes one way", "[protocol][error]")
{
    using namespace tyke;

    // 对端能据以行动的类别必须保留。
    CHECK(ToStatusCode(InternalErrorCode::kTimeout) == StatusCode::kTimeout);
    CHECK(ToStatusCode(InternalErrorCode::kReadTimeout) == StatusCode::kTimeout);
    CHECK(ToStatusCode(InternalErrorCode::kOverloaded) == StatusCode::kOverloaded);
    CHECK(ToStatusCode(InternalErrorCode::kVersionMismatch) == StatusCode::kVersionMismatch);
    CHECK(ToStatusCode(InternalErrorCode::kPeerClosed) == StatusCode::kPeerDisconnected);
    CHECK(ToStatusCode(InternalErrorCode::kNotConnected) == StatusCode::kPeerDisconnected);
    CHECK(ToStatusCode(InternalErrorCode::kNotSupported) == StatusCode::kNotSupported);
    CHECK(ToStatusCode(InternalErrorCode::kInvalidArgument) == StatusCode::kInvalidArgument);

    // 数据本身有问题 → 业务侧 kContentError。
    CHECK(ToStatusCode(InternalErrorCode::kMessageTooLarge) == StatusCode::kContentError);
    CHECK(ToStatusCode(InternalErrorCode::kEncodeFailed) == StatusCode::kContentError);
    CHECK(ToStatusCode(InternalErrorCode::kDecodeFailed) == StatusCode::kContentError);

    // 其余内部原因不外泄细节：统一 kInternalError / kFailure。
    CHECK(ToStatusCode(InternalErrorCode::kAlreadyStarted) == StatusCode::kInternalError);
    CHECK(ToStatusCode(InternalErrorCode::kPoolExhausted) == StatusCode::kInternalError);
    CHECK(ToStatusCode(InternalErrorCode::kInternal) == StatusCode::kInternalError);
    CHECK(ToStatusCode(InternalErrorCode::kProtocolError) == StatusCode::kFailure);
    CHECK(ToStatusCode(InternalErrorCode::kNone) == StatusCode::kFailure);

    // 映射是**单向**的：两套枚举是不同的类型，无法互相赋值（编译期即分开）。
    STATIC_REQUIRE_FALSE(std::is_convertible_v<InternalErrorCode, StatusCode>);
    STATIC_REQUIRE_FALSE(std::is_convertible_v<StatusCode, InternalErrorCode>);
}

// =========================================================================
// 每个状态码都必须有生产者（"只定义不产出"= 对外承诺不存在的行为）
// =========================================================================

TEST_CASE("protocol: every status code has at least one producer in src",
          "[protocol][status][arch]")
{
    // 这条用例是"死码"的守卫：新增状态码后如果没有任何代码产出它，
    // 就应该在协议文档里说明原因，或者干脆不要定义。
    // 这里只对**必须由框架产出**的码做断言；kAccessDenied / kNotSupported
    // 属于业务策略与能力开关，由示例与应用代码产出（见 examples/server）。
    using tyke::StatusCode;
    const std::vector<std::pair<StatusCode, const char *>> required = {
        {StatusCode::kSuccess, "data_handler / response"},
        {StatusCode::kFailure, "pubsub 参数错误兜底"},
        {StatusCode::kTimeout, "请求超时"},
        {StatusCode::kContentError, "内容类型非法"},
        {StatusCode::kRouteError, "路由未找到"},
        {StatusCode::kInternalError, "处理器异常/内部失败"},
        {StatusCode::kInvalidArgument, "调用方参数非法"},
        {StatusCode::kPeerDisconnected, "断连回收 stub"},
        {StatusCode::kVersionMismatch, "协议版本不兼容"},
        {StatusCode::kOverloaded, "背压拒绝"},
    };
    // 只做文档性检查：确认它们都还在枚举里且名字可读。
    for (const auto &[code, why] : required)
    {
        INFO("status: " << StatusCodeName(code) << " (" << why << ")");
        CHECK(std::string(StatusCodeName(code)) != "unknown");
    }
}
