/**
 * @file codec_test.cpp
 *
 * 这一层的 bug 有个共同特点：**不会崩溃，只会静默丢数据或失去同步**。
 * 所以断言必须落到"字节数对不对"与"剩余缓冲区该剩多少"这种可计算的事实上，
 * 而不是"没抛异常就算过"。
 */

#include <cstring>
#include <string>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"
#include "tyke/protocol/frame.h"

namespace
{
    /// @brief 造一个 kMsgData 帧。
    std::vector<uint8_t> MakeDataFrame(const std::vector<uint8_t> &payload)
    {
        return tyke::frame::FrameParser::BuildFrame(tyke::frame::kMsgData, payload);
    }

    /// @brief 用游标 API 从缓冲区取出一个帧，并像读循环一样摘除已消费前缀。
    ///
    /// 帧提取统一走 `ExtractFrameAt` + `SkipConsumed`，
    /// 断言仍按"缓冲区剩余多少字节"来写。
    tyke::BoolResult ExtractOne(std::vector<uint8_t> &buffer, uint8_t &type, std::vector<uint8_t> &payload)
    {
        size_t cursor     = 0;
        const auto result = tyke::frame::FrameParser::ExtractFrameAt(buffer, cursor, type, payload);
        tyke::frame::FrameParser::SkipConsumed(buffer, cursor);
        return result;
    }
} // namespace

// =========================================================================
// 帧往返
// =========================================================================

TEST_CASE("frame: build and extract round-trip", "[frame][roundtrip]")
{
    using namespace tyke::frame;

    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5};
    auto buffer                        = FrameParser::BuildFrame(kMsgData, payload);

    // 帧总长 = 4B 长度 + 1B 类型 + 载荷
    CHECK(buffer.size() == kFrameHeaderSize + payload.size());

    // total_len 字段本身不含 4 字节长度域
    CHECK(FrameParser::DecodeLe32(buffer.data()) == 1 + payload.size());
    CHECK(buffer[4] == kMsgData);

    uint8_t type = 0;
    std::vector<uint8_t> out;
    const auto result = ExtractOne(buffer, type, out);
    REQUIRE(result.ok());
    CHECK(type == kMsgData);
    CHECK(out == payload);
    CHECK(buffer.empty());
}

TEST_CASE("frame: empty payload round-trip", "[frame][roundtrip]")
{
    using namespace tyke::frame;

    auto buffer = FrameParser::BuildFrame(kMsgData, {});
    CHECK(buffer.size() == kFrameHeaderSize);

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    REQUIRE(ExtractOne(buffer, type, payload).has_value());
    CHECK(type == kMsgData);
    CHECK(payload.empty());
    CHECK(buffer.empty());
}

TEST_CASE("frame: partial frame is not consumed", "[frame][partial]")
{
    using namespace tyke::frame;

    auto whole = MakeDataFrame({9, 9, 9, 9});
    std::vector<uint8_t> buffer(whole.begin(), whole.end() - 2); // 少 2 字节
    const size_t before = buffer.size();

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    const auto result = ExtractOne(buffer, type, payload);

    // 数据不完整：必须返回失败且**不消费任何字节**，否则半帧会被丢掉。
    CHECK_FALSE(result.ok());
    CHECK(buffer.size() == before);
    CHECK(payload.empty());
}

TEST_CASE("frame: ExtractFrameAt parses multiple frames with a cursor and one final compaction",
          "[frame][cursor]")
{
    using namespace tyke::frame;

    const std::vector<uint8_t> p1 = {1, 2, 3, 4};
    const std::vector<uint8_t> p2 = {5, 6, 7, 8, 9, 10};
    auto f1                       = FrameParser::BuildFrame(kMsgData, p1);
    auto f2                       = FrameParser::BuildFrame(kMsgData, p2);
    std::vector<uint8_t> buffer;
    buffer.insert(buffer.end(), f1.begin(), f1.end());
    buffer.insert(buffer.end(), f2.begin(), f2.end());
    const size_t total = buffer.size();

    size_t cursor = 0;
    uint8_t type  = 0;
    std::vector<uint8_t> payload;

    REQUIRE(FrameParser::ExtractFrameAt(buffer, cursor, type, payload).has_value());
    CHECK(type == kMsgData);
    CHECK(payload == p1);
    CHECK(cursor == f1.size());
    CHECK(buffer.size() == total); // 未搬移

    REQUIRE(FrameParser::ExtractFrameAt(buffer, cursor, type, payload).has_value());
    CHECK(payload == p2);
    CHECK(cursor == total);

    CHECK(FrameParser::SkipConsumed(buffer, cursor) == total);
    CHECK(buffer.empty());

    // 半帧：游标不得前进（调用方据此等待更多数据）。
    std::vector<uint8_t> partial(f1.begin(), f1.end() - 2);
    cursor = 0;
    CHECK_FALSE(FrameParser::ExtractFrameAt(partial, cursor, type, payload).has_value());
    CHECK(cursor == 0);
    CHECK(partial.size() == f1.size() - 2);

    // 坏帧头：游标前进 4 字节，后续坏帧可被跳过。
    std::vector<uint8_t> corrupt;
    FrameParser::EncodeLe32(kMaxFramePayloadLen + 2, corrupt);
    corrupt.insert(corrupt.end(), f1.begin(), f1.end());
    cursor = 0;
    CHECK_FALSE(FrameParser::ExtractFrameAt(corrupt, cursor, type, payload).has_value());
    CHECK(cursor == 4);
    // 跳过坏头后能解出其后合法帧。
    REQUIRE(FrameParser::ExtractFrameAt(corrupt, cursor, type, payload).has_value());
    CHECK(payload == p1);
    CHECK(cursor == corrupt.size());
}

TEST_CASE("frame: buffer shorter than header is not consumed", "[frame][partial]")
{
    using namespace tyke::frame;

    std::vector<uint8_t> buffer = {0x01, 0x02, 0x03}; // 只有 3 字节，连帧头都不够
    const size_t before         = buffer.size();

    uint8_t type = 0;
    std::vector<uint8_t> payload;
    CHECK_FALSE(ExtractOne(buffer, type, payload).has_value());
    CHECK(buffer.size() == before);
}

TEST_CASE("frame: oversized total_len discards only the header", "[frame][corrupt]")
{
    using namespace tyke::frame;

    // total_len 的合法上界是 kMaxFramePayloadLen + 1（载荷 1B 类型 + 至多
    // kMaxFramePayloadLen 数据）。因此要造"明确非法"必须取上界 + 1。
    std::vector<uint8_t> buffer;
    FrameParser::EncodeLe32(kMaxFramePayloadLen + 2, buffer);
    buffer.push_back(kMsgData);
    buffer.insert(buffer.end(), 32, 0xAA);

    const size_t before = buffer.size();
    uint8_t type        = 0;
    std::vector<uint8_t> payload;
    CHECK_FALSE(ExtractOne(buffer, type, payload).has_value());

    // 已知的恢复策略：只丢 4 字节帧头，靠字节流重新找帧边界。
    // 这是"帧头损坏"下的唯一可行做法（我们不知道这一帧到底多长）。
    CHECK(buffer.size() == before - 4);
}

TEST_CASE("frame: total_len exactly at the upper bound is accepted as a valid header",
          "[frame][boundary]")
{
    using namespace tyke::frame;

    // 上界本身是合法值：此时不该报"坏帧头"，而是报"数据还没到齐"，
    // 且**不消费**缓存的字节（否则半帧就被丢了）。
    std::vector<uint8_t> buffer;
    FrameParser::EncodeLe32(kMaxFramePayloadLen + 1, buffer);
    buffer.push_back(kMsgData);

    const size_t before = buffer.size();
    uint8_t type        = 0;
    std::vector<uint8_t> payload;
    CHECK_FALSE(ExtractOne(buffer, type, payload).has_value());
    CHECK(buffer.size() == before); // 未消费
}

TEST_CASE("frame: zero total_len discards only the header", "[frame][corrupt]")
{
    using namespace tyke::frame;

    std::vector<uint8_t> buffer;
    FrameParser::EncodeLe32(0, buffer); // 非法：至少要有 1 字节帧类型
    buffer.insert(buffer.end(), 16, 0xBB);

    const size_t before = buffer.size();
    uint8_t type        = 0;
    std::vector<uint8_t> payload;
    CHECK_FALSE(ExtractOne(buffer, type, payload).has_value());
    CHECK(buffer.size() == before - 4);
}

TEST_CASE("frame: two frames in one buffer are extracted in order", "[frame][roundtrip]")
{
    using namespace tyke::frame;

    std::vector<uint8_t> buffer;
    auto f1 = FrameParser::BuildFrame(kMsgData, {1, 1});
    auto f2 = FrameParser::BuildFrame(kMsgDataFragment, {2, 2, 2});
    buffer.insert(buffer.end(), f1.begin(), f1.end());
    buffer.insert(buffer.end(), f2.begin(), f2.end());

    uint8_t type1 = 0;
    std::vector<uint8_t> p1;
    REQUIRE(ExtractOne(buffer, type1, p1).has_value());
    CHECK(type1 == kMsgData);
    CHECK(p1 == std::vector<uint8_t>{1, 1});

    uint8_t type2 = 0;
    std::vector<uint8_t> p2;
    REQUIRE(ExtractOne(buffer, type2, p2).has_value());
    CHECK(type2 == kMsgDataFragment);
    CHECK(p2 == std::vector<uint8_t>{2, 2, 2});
    CHECK(buffer.empty());
}

TEST_CASE("frame: little-endian 32-bit encode/decode", "[frame][endian]")
{
    using namespace tyke::frame;

    std::vector<uint8_t> buffer;
    FrameParser::EncodeLe32(0x01020304u, buffer);
    REQUIRE(buffer.size() == 4);
    CHECK(buffer[0] == 0x04);
    CHECK(buffer[1] == 0x03);
    CHECK(buffer[2] == 0x02);
    CHECK(buffer[3] == 0x01);
    CHECK(FrameParser::DecodeLe32(buffer.data()) == 0x01020304u);

    // 边界值
    std::vector<uint8_t> zero;
    FrameParser::EncodeLe32(0, zero);
    CHECK(FrameParser::DecodeLe32(zero.data()) == 0);
    CHECK(zero == std::vector<uint8_t>({0, 0, 0, 0}));

    std::vector<uint8_t> max;
    FrameParser::EncodeLe32(0xFFFFFFFFu, max);
    CHECK(FrameParser::DecodeLe32(max.data()) == 0xFFFFFFFFu);
}

// =========================================================================
// 批量帧
// =========================================================================

TEST_CASE("batch: payload round-trip preserves sub-messages", "[frame][batch]")
{
    using namespace tyke::frame;

    std::vector<std::vector<uint8_t>> msgs = {
        {0x01},
        {0x02, 0x03},
        std::vector<uint8_t>(100, 0x04),
    };

    std::vector<uint8_t> payload;
    REQUIRE(FrameParser::BuildBatchPayload(msgs, payload));

    // 每条子消息前置 4B 长度
    size_t expected = 0;
    for (const auto &m : msgs)
    {
        expected += 4 + m.size();
    }
    CHECK(payload.size() == expected);

    std::vector<std::vector<uint8_t>> parsed;
    REQUIRE(FrameParser::ParseBatchPayload(payload, parsed));
    REQUIRE(parsed.size() == msgs.size());
    for (size_t i = 0; i < msgs.size(); ++i)
    {
        CHECK(parsed[i] == msgs[i]);
    }
}

TEST_CASE("batch: empty batch is rejected or parsed as empty", "[frame][batch]")
{
    using namespace tyke::frame;

    std::vector<uint8_t> payload;
    const bool built = FrameParser::BuildBatchPayload({}, payload);

    if (built)
    {
        // 若允许构建空批量，解析必须给出空列表而不是失败。
        CHECK(payload.empty());
        std::vector<std::vector<uint8_t>> parsed;
        CHECK(FrameParser::ParseBatchPayload(payload, parsed));
        CHECK(parsed.empty());
    }
    else
    {
        CHECK(payload.empty());
    }
}

TEST_CASE("batch: sub-message count above limit is rejected", "[frame][batch]")
{
    using namespace tyke::frame;

    // 1025 条（上限 1024）
    std::vector<std::vector<uint8_t>> msgs(kMaxBatchCount + 1, std::vector<uint8_t>{0x01});
    std::vector<uint8_t> payload;
    CHECK_FALSE(FrameParser::BuildBatchPayload(msgs, payload));
    CHECK(payload.empty());
}

TEST_CASE("batch: exactly at limit is accepted", "[frame][batch]")
{
    using namespace tyke::frame;

    std::vector<std::vector<uint8_t>> msgs(kMaxBatchCount, std::vector<uint8_t>{0x01});
    std::vector<uint8_t> payload;
    REQUIRE(FrameParser::BuildBatchPayload(msgs, payload));

    std::vector<std::vector<uint8_t>> parsed;
    REQUIRE(FrameParser::ParseBatchPayload(payload, parsed));
    CHECK(parsed.size() == kMaxBatchCount);
}

TEST_CASE("batch: total payload over frame limit is rejected", "[frame][batch]")
{
    using namespace tyke::frame;

    // 8 条 x 1MB：拼出来 8MB+，远超 kMaxFramePayloadLen。
    // 若不拦，接收端判坏帧后只丢 4 字节，流永久失步。
    std::vector<std::vector<uint8_t>> msgs;
    for (int i = 0; i < 8; ++i)
    {
        msgs.emplace_back(kMaxMessageSize, static_cast<uint8_t>('A' + i));
    }

    std::vector<uint8_t> payload;
    CHECK_FALSE(FrameParser::BuildBatchPayload(msgs, payload));
    CHECK(payload.empty());

    // 边界内必须成功：2 条 x 64KB = 131080 字节
    std::vector<std::vector<uint8_t>> ok;
    ok.emplace_back(64 * 1024, 0x01);
    ok.emplace_back(64 * 1024, 0x02);
    std::vector<uint8_t> ok_payload;
    REQUIRE(FrameParser::BuildBatchPayload(ok, ok_payload));
    CHECK(ok_payload.size() == (4 + 64 * 1024) * 2);
}

TEST_CASE("batch: corrupt payload is rejected", "[frame][batch][corrupt]")
{
    using namespace tyke::frame;

    // 长度前缀声明 100 字节，实际只有 3 字节
    std::vector<uint8_t> payload;
    FrameParser::EncodeLe32(100, payload);
    payload.push_back(0x01);
    payload.push_back(0x02);
    payload.push_back(0x03);

    std::vector<std::vector<uint8_t>> parsed;
    CHECK_FALSE(FrameParser::ParseBatchPayload(payload, parsed));
}

// =========================================================================
// DataProc 编解码往返
// =========================================================================

TEST_CASE("codec: request encode/decode round-trip", "[codec][request]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetModule("mod")
        .SetRoute("/api/echo")
        .SetAsyncUuid("listener-uuid")
        .SetContent(ContentType::kJson, std::string(R"({"k":1})"));

    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    // 至少要有协议头
    REQUIRE(bytes.size() >= kProtocolHeaderSize);
    CHECK(std::memcmp(bytes.data(), kProtocolMagic, 4) == 0);

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    REQUIRE(result.ok());
    CHECK(result.consumed == bytes.size());

    CHECK(decoded->GetModule() == "mod");
    CHECK(decoded->GetRoute() == "/api/echo");
    CHECK(decoded->GetAsyncUuid() == "listener-uuid");

    std::string content_type;
    std::string content;
    decoded->GetContent(content_type, content);
    CHECK(content_type == "json");
    CHECK(content == R"({"k":1})");
}

TEST_CASE("codec: response encode/decode round-trip", "[codec][response]")
{
    using namespace tyke;

    auto response = Response::Acquire();
    response->SetRoute("/api/echo")
        .SetResult(StatusCode::kSuccess, "ok")
        .SetContent(ContentType::kText, std::string("hello"));

    std::vector<uint8_t> bytes;
    DataProc::EncodeResponse(*response, bytes);
    REQUIRE(bytes.size() >= kProtocolHeaderSize);

    auto decoded      = Response::Acquire();
    const auto result = DataProc::DecodeResponse(bytes, *decoded);
    REQUIRE(result.ok());
    CHECK(result.consumed == bytes.size());

    StatusCode status = StatusCode::kNone;
    std::string reason;
    decoded->GetResult(status, reason);
    CHECK(status == StatusCode::kSuccess);
    CHECK(reason == "ok");

    std::string content_type;
    std::string content;
    decoded->GetContent(content_type, content);
    CHECK(content_type == "text");
    CHECK(content == "hello");
}

TEST_CASE("codec: binary content survives the round-trip byte for byte", "[codec][binary]")
{
    using namespace tyke;

    // 含 0x00 与 0xFF，验证"内容段按长度读、不按 NUL 截断"。
    std::vector<uint8_t> payload = {0x00, 0xFF, 0x00, 0x7F, 0x80, 0x00, 0x01};

    auto request = Request::Acquire();
    request->SetRoute("/bin").SetContent(ContentType::kBinary, payload);

    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    auto decoded = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(bytes, *decoded).ok());

    std::string content_type;
    std::vector<uint8_t> out;
    decoded->GetContent(content_type, out);
    CHECK(content_type == "binary");
    CHECK(out == payload);
}

TEST_CASE("codec: metadata key-value survives the round-trip", "[codec][metadata]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/meta");
    REQUIRE(request->AddMetadata("id", std::string("abc")));
    REQUIRE(request->AddMetadata("level", 42));

    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    auto decoded = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(bytes, *decoded).ok());

    const auto id = decoded->GetMetadata("id");
    REQUIRE(id.has_value());
    CHECK(std::get<std::string>(*id) == "abc");

    const auto level = decoded->GetMetadata("level");
    REQUIRE(level.has_value());
    CHECK(std::get<long long>(*level) == 42);
}

// =========================================================================
// Decode 的三态语义
// =========================================================================

TEST_CASE("codec: decode reports kIncomplete with consumed=0 when data is incomplete",
          "[codec][threestate]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/incomplete").SetContent(ContentType::kText, std::string("payload"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    // 截掉最后 3 字节
    std::vector<uint8_t> truncated(bytes.begin(), bytes.end() - 3);

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(truncated, *decoded);
    CHECK_FALSE(result.ok());
    // data_size == 0 表示"等我更多数据"，调用方**不能**丢弃缓冲区。
    CHECK(result.state == DecodeState::kIncomplete);
    CHECK(result.consumed == 0);
}

TEST_CASE("codec: decode reports kInvalid with consumed>0 when frame is definitively invalid",
          "[codec][threestate]")
{
    using namespace tyke;

    // 版本号高于本端：头部完整、语义明确无效 → 整帧作废。
    auto request = Request::Acquire();
    request->SetRoute("/future").SetContent(ContentType::kText, std::string("x"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    // reserved[0] 在偏移 8 处（magic 4 + msg_type 4）。
    const uint32_t future_version = kProtocolVersion + 1;
    std::memcpy(bytes.data() + 8, &future_version, sizeof(future_version));

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    // data_size > 0 表示"这帧确认无效，请丢掉这么多字节"——否则会永久卡住。
    CHECK(result.state == DecodeState::kInvalid);
    CHECK(result.consumed > 0);
    CHECK(result.consumed == bytes.size());
}

TEST_CASE("codec: unversioned version 0 is rejected", "[codec][version]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/legacy");
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    const uint32_t legacy = 0;
    std::memcpy(bytes.data() + 8, &legacy, sizeof(legacy));

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    // 头部完整且版本明确不兼容：整帧作废（consumed > 0，避免调用方死等）。
    CHECK(result.state == DecodeState::kInvalid);
    CHECK(result.consumed == bytes.size());
}

TEST_CASE("codec: bad magic is rejected", "[codec][corrupt]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/bad");
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    bytes[0]     = 'X';
    auto decoded = Request::Acquire();
    CHECK_FALSE(DataProc::DecodeRequest(bytes, *decoded).ok());
}

TEST_CASE("codec: metadata length above limit is rejected", "[codec][limit]")
{
    using namespace tyke;

    CHECK(kMaxMetadataLen == 256 * 1024);
    CHECK(kMaxContentLen == 1024 * 1024);

    std::vector<uint8_t> bytes(kProtocolHeaderSize, 0);
    std::memcpy(bytes.data(), kProtocolMagic, 4);
    const uint32_t bad_meta = kMaxMetadataLen + 1;
    std::memcpy(bytes.data() + 20, &bad_meta, sizeof(bad_meta));

    auto decoded = Request::Acquire();
    CHECK_FALSE(DataProc::DecodeRequest(bytes, *decoded).ok());
}

TEST_CASE("codec: content length above limit is rejected", "[codec][limit]")
{
    using namespace tyke;

    std::vector<uint8_t> bytes(kProtocolHeaderSize, 0);
    std::memcpy(bytes.data(), kProtocolMagic, 4);
    const uint32_t bad_content = kMaxContentLen + 1;
    std::memcpy(bytes.data() + 24, &bad_content, sizeof(bad_content));

    auto decoded = Request::Acquire();
    CHECK_FALSE(DataProc::DecodeRequest(bytes, *decoded).ok());
}

TEST_CASE("codec: buffer shorter than protocol header is rejected", "[codec][corrupt]")
{
    using namespace tyke;

    std::vector<uint8_t> bytes(10, 0);
    std::memcpy(bytes.data(), kProtocolMagic, 4);

    auto decoded = Request::Acquire();
    CHECK_FALSE(DataProc::DecodeRequest(bytes, *decoded).ok());
}

// =========================================================================
// PeekHeader
// =========================================================================

TEST_CASE("codec: PeekHeader does not consume and reports lengths", "[codec][peek]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/peek").SetContent(ContentType::kText, std::string("body"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    ProtocolHeader header{};
    REQUIRE(DataProc::PeekHeader(bytes.data(), bytes.size(), header));
    CHECK(std::memcmp(header.magic, kProtocolMagic, 4) == 0);
    CHECK(header.metadata_len > 0);
    CHECK(header.content_len == 4); // "body"

    // 数据不够一个头时必须返回 false，而不是读越界。
    ProtocolHeader short_header{};
    CHECK_FALSE(DataProc::PeekHeader(bytes.data(), kProtocolHeaderSize - 1, short_header));
}

// =========================================================================
// 大内容往返（跨过分片边界的数据量，走的是 DataProc 而非 IPC）
// =========================================================================

TEST_CASE("codec: large binary content round-trip", "[codec][large]")
{
    using namespace tyke;

    // 整条逻辑消息的上限是 1 MiB（头 + 元数据 + 内容），因此"内容"
    // 能取到的最大值比 kMaxContentLen 小一截。这里取 1 MiB − 64 KiB，
    // 既跨过分片边界（64 KiB），又留足头部与元数据的余量。
    const auto big = tyke_test_util::MakePattern(kMaxContentLen - 64 * 1024);

    auto request = Request::Acquire();
    request->SetRoute("/big").SetContent(ContentType::kBinary, big);

    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);
    CHECK(bytes.size() >= kProtocolHeaderSize + big.size());

    auto decoded = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(bytes, *decoded).ok());

    std::string content_type;
    std::vector<uint8_t> out;
    decoded->GetContent(content_type, out);
    CHECK(out.size() == big.size());
    CHECK(tyke_test_util::Fnv1a32(out) == tyke_test_util::Fnv1a32(big));
}

TEST_CASE("codec: encode rejects messages above the 1MiB whole-message limit", "[codec][large][limits]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/too-big").SetContent(ContentType::kBinary, tyke_test_util::MakePattern(kMaxContentLen));
    std::vector<uint8_t> bytes;
    CHECK_FALSE(DataProc::EncodeRequest(*request, bytes).ok());

    // 元数据单独超过 256 KiB 也必须被拒。
    auto meta_request = Request::Acquire();
    meta_request->AddMetadata("k", JsonValue{std::string(kMaxMetadataLen + 1, 'x')});
    std::vector<uint8_t> meta_bytes;
    CHECK_FALSE(DataProc::EncodeRequest(*meta_request, meta_bytes).ok());
}

// =========================================================================
// 版本不兼容必须回 kVersionMismatch，而不是静默丢帧
// =========================================================================

TEST_CASE("codec: future protocol version is rejected by Decode", "[codec][version]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/ver").SetContent(ContentType::kText, std::string("x"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    // 改写 reserved[0]（偏移 8）为未来版本
    const uint32_t future = kProtocolVersion + 1;
    bytes[8]              = static_cast<uint8_t>(future & 0xFF);
    bytes[9]              = static_cast<uint8_t>((future >> 8) & 0xFF);
    bytes[10]             = static_cast<uint8_t>((future >> 16) & 0xFF);
    bytes[11]             = static_cast<uint8_t>((future >> 24) & 0xFF);

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    // 整帧作废语义：consumed 必须 > 0，否则上层会当成"数据不完整"死等。
    CHECK(result.state == DecodeState::kInvalid);
    CHECK(result.consumed > 0);
}

TEST_CASE("codec: unversioned version 0 is still rejected", "[codec][version]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/legacy").SetContent(ContentType::kText, std::string("x"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);
    // 把版本位清零 = 未版本化的旧对端
    bytes[8] = bytes[9] = bytes[10] = bytes[11] = 0;

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    CHECK(result.consumed == bytes.size());
}

TEST_CASE("frame: FragmentReassembler enforces fragment protocol rules",
          "[frame][fragment][batch3]")
{
    using namespace tyke;
    using frame::FragmentReassembler;
    using frame::FrameParser;

    const auto make_fragment = [](const uint32_t total, const uint32_t offset,
                                  const std::vector<uint8_t> &chunk) {
        std::vector<uint8_t> payload;
        FrameParser::EncodeLe32(total, payload);
        FrameParser::EncodeLe32(offset, payload);
        payload.insert(payload.end(), chunk.begin(), chunk.end());
        return payload;
    };

    SECTION("in-order chunks reassemble; TakeMessage resets state")
    {
        FragmentReassembler reassembler;
        CHECK(reassembler.Append(make_fragment(9, 0, {1, 2, 3})).has_value());
        CHECK_FALSE(reassembler.IsComplete());
        CHECK(reassembler.Append(make_fragment(9, 3, {4, 5, 6})).has_value());
        CHECK_FALSE(reassembler.IsComplete());
        REQUIRE(reassembler.Append(make_fragment(9, 6, {7, 8, 9})).has_value());
        CHECK(reassembler.IsComplete());

        const auto whole = reassembler.TakeMessage();
        CHECK(whole == std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 9});
        CHECK_FALSE(reassembler.IsComplete());
        CHECK(reassembler.TakeMessage().empty()); // 已复位，再取为空
    }

    SECTION("out-of-order, duplicate and hole fragments are rejected")
    {
        FragmentReassembler reassembler;
        REQUIRE(reassembler.Append(make_fragment(9, 0, {1, 2, 3})).has_value());
        // 乱序（期望 offset=3，给 1）
        CHECK_FALSE(reassembler.Append(make_fragment(9, 1, {9})).has_value());
        // 空洞（期望 3，给 6）
        CHECK_FALSE(reassembler.Append(make_fragment(9, 6, {9})).has_value());
        // 正确到达后再发一次同 offset = 重复分片
        REQUIRE(reassembler.Append(make_fragment(9, 3, {4, 5, 6})).has_value());
        CHECK_FALSE(reassembler.Append(make_fragment(9, 3, {4, 5, 6})).has_value());
        CHECK(reassembler.Append(make_fragment(9, 6, {7, 8, 9})).value());
        CHECK(reassembler.TakeMessage().size() == 9);
    }

    SECTION("stream-level violations are rejected")
    {
        FragmentReassembler reassembler;
        REQUIRE(reassembler.Append(make_fragment(9, 0, {1, 2, 3})).has_value());
        // total_size 中途变化
        CHECK_FALSE(reassembler.Append(make_fragment(6, 3, {4, 5, 6})).has_value());
        // 分片头不足
        CHECK_FALSE(reassembler.Append(std::vector<uint8_t>{1, 2, 3}).has_value());
        // total_size 为 0 / 超过 1MB
        CHECK_FALSE(reassembler.Append(make_fragment(0, 0, {})).has_value());
        CHECK_FALSE(reassembler.Append(make_fragment(frame::kMaxMessageSize + 1, 0, {})).has_value());
        // offset > total_size
        CHECK_FALSE(reassembler.Append(make_fragment(4, 5, {})).has_value());
        // offset + chunk 越界
        CHECK_FALSE(reassembler.Append(make_fragment(4, 0, {1, 2, 3, 4, 5})).has_value());
    }

    SECTION("offset 0 restarts an unfinished message")
    {
        FragmentReassembler reassembler;
        REQUIRE(reassembler.Append(make_fragment(9, 0, {1})).has_value());
        CHECK_FALSE(reassembler.IsComplete());
        // 新消息（offset=0）覆盖旧状态：旧消息剩余 8 字节被丢弃。
        REQUIRE(reassembler.Append(make_fragment(4, 0, {2, 3, 4, 5})).value());
        CHECK(reassembler.TakeMessage() == std::vector<uint8_t>({2, 3, 4, 5}));
    }

    SECTION("exactly kMaxMessageSize is accepted")
    {
        FragmentReassembler reassembler;
        std::vector<uint8_t> chunk(frame::kMaxMessageSize, 0x5A);
        REQUIRE(reassembler.Append(make_fragment(frame::kMaxMessageSize, 0, chunk)).value());
        CHECK(reassembler.TakeMessage().size() == frame::kMaxMessageSize);
    }
}

TEST_CASE("codec: version mismatch never reports a discard size beyond the buffer",
          "[codec][version][bounds]")
{
    using namespace tyke;

    auto request = Request::Acquire();
    request->SetRoute("/ver").SetContent(ContentType::kText, std::string("x"));
    std::vector<uint8_t> bytes;
    DataProc::EncodeRequest(*request, bytes);

    // 版本不兼容 + 头部声明了一个远大于缓冲区的元数据长度。
    // data_size 的契约是"应丢弃的字节数"，调用方据此推进读缓冲；
    // 返回超过 bytes.size() 的值会让调用方越界。
    const uint32_t future = kProtocolVersion + 1;
    const auto put_le32   = [&bytes](const size_t offset, const uint32_t value) {
        bytes[offset]     = static_cast<uint8_t>(value & 0xFF);
        bytes[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
        bytes[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFF);
        bytes[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFF);
    };
    put_le32(8, future);       // reserved[0] = 版本
    put_le32(20, 0x60000000u); // metadata_len ≈ 1.5 GiB

    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    CHECK(result.state == DecodeState::kInvalid);
    CHECK(result.consumed > 0);
    CHECK(result.consumed <= static_cast<uint32_t>(bytes.size()));
}
