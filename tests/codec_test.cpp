/**
 * @file codec_test.cpp
 *
 * 这一层的 bug 有个共同特点：**不会崩溃，只会静默丢数据或失去同步**。
 * 所以断言必须落到"字节数对不对"与"剩余缓冲区该剩多少"这种可计算的事实上，
 * 而不是"没抛异常就算过"。
 */

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/common/result.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"
#include "tyke/protocol/frame.h"
#include "tyke/protocol/frame_pipeline.h"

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

// =========================================================================
// 逻辑消息总长度边界（28B 头 + metadata + content ≤ 1 MiB）
// =========================================================================

namespace
{
    std::vector<uint8_t> MakeRawHeader(const uint32_t meta_len, const uint32_t cont_len)
    {
        std::vector<uint8_t> bytes(tyke::kProtocolHeaderSize, 0);
        std::memcpy(bytes.data(), tyke::kProtocolMagic, 4);
        const uint32_t version = tyke::kProtocolVersion;
        std::memcpy(bytes.data() + 8, &version, sizeof(version));
        std::memcpy(bytes.data() + 20, &meta_len, sizeof(meta_len));
        std::memcpy(bytes.data() + 24, &cont_len, sizeof(cont_len));
        return bytes;
    }
} // namespace

TEST_CASE("codec: total length above 1MiB is invalid even with a header-only buffer",
          "[codec][limits][bounds]")
{
    using namespace tyke;

    // metadata 取上限 256 KiB，content 恰好让 total = 1 MiB + 1
    const uint32_t meta       = kMaxMetadataLen;
    const uint32_t cont_exact = kProtocolMaxMessageLen - kProtocolHeaderSize - meta + 1;
    CHECK(meta + kProtocolHeaderSize + cont_exact == kProtocolMaxMessageLen + 1);

    auto bytes        = MakeRawHeader(meta, cont_exact);
    auto decoded      = Request::Acquire();
    const auto result = DataProc::DecodeRequest(bytes, *decoded);
    CHECK_FALSE(result.ok());
    // 头部完整且总长越界：确定无效，丢弃 28B 头（不能报 Incomplete 永远等待）
    CHECK(result.state == DecodeState::kInvalid);
    CHECK(result.consumed == kProtocolHeaderSize);

    // 同样适用于 Response 路径
    std::vector<uint8_t> rbytes = MakeRawHeader(0, kMaxContentLen);
    // content = 1 MiB 也超过 1 MiB - 28
    auto response = Response::Acquire();
    const auto r  = DataProc::DecodeResponse(rbytes, *response);
    CHECK(r.state == DecodeState::kInvalid);
    CHECK(r.consumed == kProtocolHeaderSize);
}

TEST_CASE("codec: total length exactly at 1MiB is accepted when complete and incomplete otherwise",
          "[codec][limits][bounds]")
{
    using namespace tyke;

    // 空 metadata + content = 1 MiB - 28：总长恰好 1 MiB。
    const uint32_t meta = 0;
    const uint32_t cont = kProtocolMaxMessageLen - kProtocolHeaderSize; // 1 MiB - 28
    CHECK(cont <= kMaxContentLen);

    auto bytes   = MakeRawHeader(meta, cont);
    auto decoded = Request::Acquire();
    // 缓冲区只有头：长度合法但数据不完整 → Incomplete, consumed=0
    const auto incomplete = DataProc::DecodeRequest(bytes, *decoded);
    CHECK(incomplete.state == DecodeState::kIncomplete);
    CHECK(incomplete.consumed == 0);

    // 补齐到恰好 1 MiB：Decode 应成功并通过 DecodeRequest 完成
    std::vector<uint8_t> full(bytes);
    full.resize(kProtocolMaxMessageLen, 0x41);
    auto full_decoded = Request::Acquire();
    // 0x41 不是合法 JSON 也没关系（元数据为空），内容为原始字节
    const auto ok = DataProc::DecodeRequest(full, *full_decoded);
    CHECK(ok.ok());
    CHECK(ok.consumed == kProtocolMaxMessageLen);
    std::string ct;
    std::vector<uint8_t> out;
    full_decoded->GetContent(ct, out);
    CHECK(out.size() == cont);

    // 多 1 字节声明（total = 1 MiB + 1）且完整缓冲区 → Invalid，丢弃 28B
    auto over = MakeRawHeader(meta, cont + 1);
    over.resize(kProtocolMaxMessageLen + 1, 0x41);
    auto over_decoded = Request::Acquire();
    const auto bad    = DataProc::DecodeRequest(over, *over_decoded);
    CHECK(bad.state == DecodeState::kInvalid);
    CHECK(bad.consumed == kProtocolHeaderSize);
}

TEST_CASE("codec: wide arithmetic keeps meta+content over 32-bit range out of overflow",
          "[codec][limits][bounds]")
{
    using namespace tyke;
    // 两项各自合法但相加远超 uint32：也必须被长度检查拒绝，而不是溢出成小值
    auto bytes   = MakeRawHeader(kMaxMetadataLen, kMaxContentLen);
    auto decoded = Request::Acquire();
    const auto r = DataProc::DecodeRequest(bytes, *decoded);
    CHECK(r.state == DecodeState::kInvalid);
    CHECK(r.consumed == kProtocolHeaderSize);
}

TEST_CASE("frame: BuildFrameChecked rejects payload over the 1MiB frame limit with kMessageTooLarge",
          "[frame][limits]")
{
    using namespace tyke;
    std::vector<uint8_t> payload(frame::kMaxFramePayloadLen + 1, 0x01);
    std::vector<uint8_t> frame_bytes;
    const auto result = frame::FrameParser::BuildFrameChecked(frame::kMsgData, payload, frame_bytes);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == InternalErrorCode::kMessageTooLarge);
    CHECK(frame_bytes.empty());
    // 兼容：BuildFrame 旧签名返回空
    CHECK(frame::FrameParser::BuildFrame(frame::kMsgData, payload).empty());

    // 恰好上限允许
    payload.resize(frame::kMaxFramePayloadLen);
    std::vector<uint8_t> ok_frame;
    REQUIRE(frame::FrameParser::BuildFrameChecked(frame::kMsgData, payload, ok_frame).has_value());
    CHECK(ok_frame.size() == frame::kFrameHeaderSize + frame::kMaxFramePayloadLen);
}

TEST_CASE("frame: client pipeline delivers each logical message separately",
          "[frame][pipeline]")
{
    using namespace tyke;
    using namespace tyke::protocol::detail;

    std::vector<uint8_t> raw;
    frame::FragmentReassembler reassembler;
    std::vector<uint8_t> plain;

    // 空 data 帧 → 一条空逻辑消息
    auto empty_frame = frame::FrameParser::BuildFrame(frame::kMsgData, {});
    raw.insert(raw.end(), empty_frame.begin(), empty_frame.end());
    auto out = ProcessClientFrames(raw, reassembler, plain);
    CHECK(out.got_message);
    CHECK_FALSE(out.failed);
    REQUIRE(out.messages.size() == 1);
    CHECK(out.messages[0].empty());
    CHECK(raw.empty());

    // 批量帧 → 子消息逐条列出
    std::vector<uint8_t> batch_payload;
    // 空子消息在批量编码阶段即被拒绝（整批失败）
    CHECK_FALSE(frame::FrameParser::BuildBatchPayload({{1, 2}, {}, {3}}, batch_payload));
    REQUIRE(frame::FrameParser::BuildBatchPayload({{1, 2}, {3}, {4, 5}}, batch_payload));
    auto batch = frame::FrameParser::BuildFrame(frame::kMsgBatch, batch_payload);
    raw.insert(raw.end(), batch.begin(), batch.end());
    out = ProcessClientFrames(raw, reassembler, plain);
    CHECK(out.got_message);
    REQUIRE(out.messages.size() == 3);
    CHECK(out.messages[0] == std::vector<uint8_t>({1, 2}));
    CHECK(out.messages[1] == std::vector<uint8_t>({3}));
    CHECK(out.messages[2] == std::vector<uint8_t>({4, 5}));

    // 半帧保留；分片未完成不交付；完成时整条交付
    plain.clear();
    auto frag = frame::FrameParser::BuildFrame(frame::kMsgDataFragment,
                                               [] {
                                                   std::vector<uint8_t> p{5, 0, 0, 0, 0, 0, 0, 0};
                                                   p.push_back(9);
                                                   return p;
                                               }());
    raw.assign(frag.begin(), frag.end() - 2);
    out = ProcessClientFrames(raw, reassembler, plain);
    CHECK_FALSE(out.got_message);
    CHECK_FALSE(out.failed);
    CHECK(out.messages.empty());
    CHECK(raw.size() == frag.size() - 2);
    raw.insert(raw.end(), frag.end() - 2, frag.end());
    out = ProcessClientFrames(raw, reassembler, plain);
    CHECK_FALSE(out.got_message);
    CHECK(out.messages.empty());
    // 上面 total=5 只给了 1 字节，需要补齐剩余 4 字节（offset=1 起一块）。
    std::vector<uint8_t> rest{5, 0, 0, 0, 1, 0, 0, 0, 6, 7, 8, 9};
    auto rest_frame = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, rest);
    raw.insert(raw.end(), rest_frame.begin(), rest_frame.end());
    out = ProcessClientFrames(raw, reassembler, plain);
    CHECK(out.got_message);
    REQUIRE(out.messages.size() == 1);
    CHECK(out.messages[0] == std::vector<uint8_t>({9, 6, 7, 8, 9}));

    // 有效 data 帧后跟未知帧类型：先交付有效消息，再报失败
    raw.clear();
    plain.clear();
    auto good = frame::FrameParser::BuildFrame(frame::kMsgData, {7});
    std::vector<uint8_t> bad{1, 0, 0, 0, 99};
    raw.insert(raw.end(), good.begin(), good.end());
    raw.insert(raw.end(), bad.begin(), bad.end());
    out = ProcessClientFrames(raw, reassembler, plain);
    CHECK(out.got_message);
    CHECK(out.failed);
    REQUIRE(out.messages.size() == 1);
    CHECK(out.messages[0] == std::vector<uint8_t>({7}));
}

// =========================================================================
// 元数据保真（PROTOCOL.md §6 / TYKE-PROTO-META-002）
// 区分协议解析（DecodeRequest/DecodeResponse）、SDK 访问（AddMetadataJson/GetMetadataJson，
// 兼容既有标量 AddMetadata/GetMetadata）与再编码。
// =========================================================================

namespace
{
    /// @brief 造一个带真实元数据/内容的原始帧（msg_type 默认 kRequest）。
    std::vector<uint8_t> MakeMetaFrame(const std::string &meta, const std::vector<uint8_t> &content,
                                       const tyke::MessageType msg_type = tyke::MessageType::kRequest)
    {
        std::vector<uint8_t> bytes = MakeRawHeader(static_cast<uint32_t>(meta.size()),
                                                   static_cast<uint32_t>(content.size()));
        const auto type            = static_cast<uint32_t>(msg_type);
        std::memcpy(bytes.data() + 4, &type, sizeof(type));
        bytes.insert(bytes.end(), meta.begin(), meta.end());
        bytes.insert(bytes.end(), content.begin(), content.end());
        return bytes;
    }

    /// @brief 从原始帧中取 metadata 段并解析为 nlohmann::json（不校验，仅用于断言）。
    nlohmann::json FrameMetaJson(const std::vector<uint8_t> &raw)
    {
        const uint32_t meta_len = *reinterpret_cast<const uint32_t *>(raw.data() + 20);
        return nlohmann::json::parse(raw.begin() + 28, raw.begin() + 28 + meta_len);
    }

    /// @brief §6.3 语义相等：对象键集递归、数组有序、整数精确、int/float 数值相等。
    bool SemEq(const nlohmann::json &a, const nlohmann::json &b)
    {
        if (a.is_object() && b.is_object())
        {
            if (a.size() != b.size())
                return false;
            for (auto it = a.begin(); it != a.end(); ++it)
            {
                if (!b.contains(it.key()) || !SemEq(it.value(), b.at(it.key())))
                    return false;
            }
            return true;
        }
        if (a.is_array() && b.is_array())
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                if (!SemEq(a[i], b[i]))
                    return false;
            }
            return true;
        }
        if (a.is_number() && b.is_number())
        {
            if (a.is_number_float() || b.is_number_float())
            {
                return a.get<double>() == b.get<double>();
            }
            if (a.is_number_unsigned() && b.is_number_unsigned())
                return a.get<uint64_t>() == b.get<uint64_t>();
            if (a.is_number_integer() && b.is_number_integer())
                return a.get<int64_t>() == b.get<int64_t>();
            // 有符号/无符号混合：非负的 unsigned 与 signed 比较
            const auto as_i = [](const nlohmann::json &j, int64_t &out) {
                if (j.is_number_unsigned())
                {
                    const uint64_t u = j.get<uint64_t>();
                    if (u > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
                        return false;
                    out = static_cast<int64_t>(u);
                    return true;
                }
                out = j.get<int64_t>();
                return true;
            };
            int64_t x = 0, y = 0;
            return as_i(a, x) && as_i(b, y) && x == y;
        }
        return a == b;
    }

    /// @brief 解码失败且丢弃长度等于整帧（§6.1：整帧作废）。
    bool RequestDecodeRejects(const std::vector<uint8_t> &frame)
    {
        auto req          = tyke::Request::Acquire();
        const auto result = tyke::DataProc::DecodeRequest(frame, *req);
        return result.state == tyke::DecodeState::kInvalid && result.consumed == frame.size();
    }

    bool ResponseDecodeRejects(const std::vector<uint8_t> &frame)
    {
        auto resp         = tyke::Response::Acquire();
        const auto result = tyke::DataProc::DecodeResponse(frame, *resp);
        return result.state == tyke::DecodeState::kInvalid && result.consumed == frame.size();
    }
} // namespace

TEST_CASE("codec: metadata fidelity - request arbitrary JSON round-trip", "[codec][metadata][fidelity]")
{
    using namespace tyke;

    const std::string meta = R"({"module":"m","route":"/r","timeout":1500,)"
                             R"("x-obj":{"a":[1,null,"中文",[],{}],"b":{"c":true}},)"
                             R"("x-empty":"","x-arr":[],"x-null":null,)"
                             R"("x-s":"\"\\/\b\f\n\r\t\u0000"})";
    const auto src         = MakeMetaFrame(meta, {'b', 'o', 'd', 'y'});

    auto req          = Request::Acquire();
    const auto result = DataProc::DecodeRequest(src, *req);
    REQUIRE(result.state == DecodeState::kOk);
    CHECK(result.consumed == src.size());
    CHECK(req->GetModule() == "m");
    CHECK(req->GetRoute() == "/r");
    CHECK(req->GetTimeout() == 1500);

    const auto obj = req->GetMetadataJson("x-obj");
    REQUIRE(obj.has_value());
    CHECK(obj->is_object());
    const auto &a = obj->at("a");
    REQUIRE(a.is_array());
    REQUIRE(a.size() == 5);
    CHECK(a[0] == 1);
    CHECK(a[1].is_null());
    CHECK(a[2] == "中文");
    CHECK(a[3].is_array());
    CHECK(a[3].empty());
    CHECK(a[4].is_object());
    CHECK(a[4].empty());
    CHECK(obj->at("b").at("c") == true);

    // 合法嵌套值不得被字符串化；旧标量 getter 对非标量返回 nullopt 而不是 dump 字符串。
    CHECK_FALSE(req->GetMetadata("x-obj").has_value());

    const auto null_v = req->GetMetadataJson("x-null");
    REQUIRE(null_v.has_value());
    CHECK(null_v->is_null());
    CHECK(req->GetMetadata("x-null").has_value()); // 显式 null 与缺失可区分
    CHECK_FALSE(req->GetMetadata("x-missing").has_value());
    CHECK_FALSE(req->GetMetadataJson("x-missing").has_value());

    const auto empty_v = req->GetMetadataJson("x-empty");
    REQUIRE(empty_v.has_value());
    CHECK(empty_v->is_string());
    CHECK(empty_v->get<std::string>().empty());

    const auto arr_v = req->GetMetadataJson("x-arr");
    REQUIRE(arr_v.has_value());
    CHECK(arr_v->is_array());
    CHECK(arr_v->empty());

    const auto s_v = req->GetMetadataJson("x-s");
    REQUIRE(s_v.has_value());
    CHECK(s_v->get<std::string>() == std::string("\"\\/\b\f\n\r\t\0", 9));

    // 经 Request 再编码：源值与目标值在 §6.3 语义下相等。
    std::vector<uint8_t> reencoded;
    REQUIRE(DataProc::EncodeRequest(*req, reencoded).has_value());
    const auto meta_json = FrameMetaJson(reencoded);
    CHECK(meta_json.contains("x-obj"));
    CHECK(meta_json.at("x-obj").is_object());
    CHECK(meta_json.at("x-null").is_null());
    CHECK(meta_json.at("x-arr").is_array());
    CHECK(meta_json.at("x-arr").empty());
    CHECK(meta_json.at("x-empty") == "");
    CHECK(meta_json.at("module") == "m");
    CHECK(meta_json.at("route") == "/r");
    CHECK(meta_json.at("timeout") == 1500);

    auto dst      = Request::Acquire();
    const auto r2 = DataProc::DecodeRequest(reencoded, *dst);
    REQUIRE(r2.state == DecodeState::kOk);
    for (const std::string key : {"x-obj", "x-empty", "x-arr", "x-null", "x-s"})
    {
        const auto a_v = req->GetMetadataJson(key);
        const auto b_v = dst->GetMetadataJson(key);
        REQUIRE(a_v.has_value());
        REQUIRE(b_v.has_value());
        CHECK(SemEq(*a_v, *b_v));
    }
    CHECK_FALSE(dst->GetMetadataJson("x-missing").has_value());
    std::string dst_ct;
    std::string dst_content;
    dst->GetContent(dst_ct, dst_content);
    CHECK(dst_content == "body");
}

TEST_CASE("codec: metadata fidelity - big integers stay exact", "[codec][metadata][fidelity]")
{
    using namespace tyke;
    const std::string meta = R"({"big":9007199254740993,"max":18446744073709551615,)"
                             R"("min":-9223372036854775808,"ft":1.0,"fe":1e2,"neg0":-0.0})";
    auto req               = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame(meta, {}), *req).state == DecodeState::kOk);

    const auto big = req->GetMetadataJson("big");
    REQUIRE(big.has_value());
    CHECK(big->is_number_integer());
    CHECK(big->get<int64_t>() == 9007199254740993LL);
    const auto max = req->GetMetadataJson("max");
    REQUIRE(max.has_value());
    CHECK(max->is_number_unsigned());
    CHECK(max->get<uint64_t>() == 18446744073709551615ULL);
    const auto min = req->GetMetadataJson("min");
    REQUIRE(min.has_value());
    CHECK(min->get<int64_t>() == (std::numeric_limits<int64_t>::min)());

    std::vector<uint8_t> reencoded;
    REQUIRE(DataProc::EncodeRequest(*req, reencoded).has_value());
    const auto meta_len = *reinterpret_cast<const uint32_t *>(reencoded.data() + 20);
    const std::string body(reencoded.begin() + 28, reencoded.begin() + 28 + meta_len);
    CHECK(body.find("9007199254740993") != std::string::npos);
    CHECK(body.find("18446744073709551615") != std::string::npos);
    CHECK(body.find("-9223372036854775808") != std::string::npos);
    CHECK(body.find("9007199254740992") == std::string::npos); // 不得被 float64 近似
    const auto meta_json = FrameMetaJson(reencoded);
    // §6.3：1.0 ≡ 1, 1e2 ≡ 100, -0.0 ≡ 0（二进制 64 位浮点语义）
    CHECK(SemEq(meta_json.at("ft"), nlohmann::json(1)));
    CHECK(SemEq(meta_json.at("fe"), nlohmann::json(100)));
    CHECK(SemEq(meta_json.at("neg0"), nlohmann::json(0)));
}

TEST_CASE("codec: metadata fidelity - reserved keys union", "[codec][metadata][fidelity]")
{
    using namespace tyke;

    // 请求里的 status/reason 属于保留键并集：不进入自定义 headers，也不写出。
    const std::string req_meta = R"({"module":"m","status":7,"reason":"r","route":"/a","x":1})";
    auto req                   = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame(req_meta, {}), *req).state == DecodeState::kOk);
    CHECK_FALSE(req->GetMetadata("status").has_value());
    CHECK_FALSE(req->GetMetadataJson("status").has_value());
    CHECK_FALSE(req->GetMetadata("reason").has_value());
    CHECK_FALSE(req->GetMetadata("module").has_value());
    CHECK(req->GetMetadataJson("x")->get<int64_t>() == 1);

    // 自定义 header 尝试设置保留键：不覆盖已知字段，也不写出。
    CHECK(req->AddMetadata("module", JsonValue{std::string("evil")}).has_value());
    CHECK(req->AddMetadataJson("status", nlohmann::json(99)).has_value());
    CHECK(req->AddMetadataJson("reason", nlohmann::json("evil")).has_value());
    std::vector<uint8_t> raw;
    REQUIRE(DataProc::EncodeRequest(*req, raw).has_value());
    const auto m = FrameMetaJson(raw);
    CHECK(m.at("module") == "m");
    CHECK_FALSE(m.contains("status"));
    CHECK_FALSE(m.contains("reason"));

    // 响应：已知字段优先于同名 header。
    auto resp = Response::Acquire();
    resp->SetResult(StatusCode::kSuccess, "ok");
    CHECK(resp->AddMetadataJson("status", nlohmann::json(123)).has_value());
    CHECK(resp->AddMetadata("reason", JsonValue{std::string("nope")}).has_value());
    std::vector<uint8_t> rraw;
    REQUIRE(DataProc::EncodeResponse(*resp, rraw).has_value());
    const auto rm = FrameMetaJson(rraw);
    CHECK(rm.at("status") == 1);
    CHECK(rm.at("reason") == "ok");
}

TEST_CASE("codec: metadata fidelity - stale headers and content cleared on re-decode",
          "[codec][metadata][fidelity]")
{
    using namespace tyke;
    auto req = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame(R"({"old":1,"keep":"a"})", {'b', 'o', 'd', 'y'}), *req).state ==
            DecodeState::kOk);
    CHECK(req->GetMetadata("old").has_value());
    CHECK(req->GetMetadata("keep").has_value());

    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame(R"({"fresh":2})", {}), *req).state == DecodeState::kOk);
    CHECK_FALSE(req->GetMetadata("old").has_value());
    CHECK_FALSE(req->GetMetadata("keep").has_value());
    REQUIRE(req->GetMetadata("fresh").has_value());
    CHECK(std::get<long long>(*req->GetMetadata("fresh")) == 2);
    std::string stale_type;
    std::string stale_content;
    req->GetContent(stale_type, stale_content);
    CHECK(stale_content.empty());

    // 空 metadata（meta_len == 0）也清空旧 headers。
    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame("", {}), *req).state == DecodeState::kOk);
    CHECK_FALSE(req->GetMetadata("fresh").has_value());
    CHECK_FALSE(req->GetMetadataJson("fresh").has_value());

    // 请求再编码时，前一次解码遗留的 status/reason 也不得被带出。
    auto resp = Response::Acquire();
    REQUIRE(DataProc::DecodeResponse(MakeMetaFrame(R"({"status":7,"reason":"r","x":1})", {}, MessageType::kResponse),
                                     *resp)
                .state == DecodeState::kOk);
    {
        StatusCode st = StatusCode::kNone;
        std::string reason;
        resp->GetResult(st, reason);
        CHECK(static_cast<uint32_t>(st) == 7U);
        CHECK(reason == "r");
    }
    CHECK_FALSE(resp->GetMetadata("status").has_value());
    CHECK(resp->GetMetadataJson("x")->get<int64_t>() == 1);
}

TEST_CASE("codec: metadata fidelity - known field wrong type or out of range is invalid",
          "[codec][metadata][fidelity]")
{
    using namespace tyke;
    const std::vector<std::string> req_metas = {
        R"({"module":123})",
        R"({"module":null})",
        R"({"route":true})",
        R"({"msg_uuid":[]})",
        R"({"async_uuid":{}})",
        R"({"content_type":1.5})",
        R"({"timestamp":0})",
        R"({"timeout":-1})",
        R"({"timeout":1.5})",
        R"({"timeout":"100"})",
        R"({"timeout":1e2})",
        R"({"timeout":null})",
        R"({"timeout":18446744073709551616})",
    };
    for (const auto &meta : req_metas)
    {
        INFO("request metadata: " << meta);
        CHECK(RequestDecodeRejects(MakeMetaFrame(meta, {'a', 'b', 'c'})));
    }
    const std::vector<std::string> resp_metas = {
        R"({"status":-1})",
        R"({"status":4294967296})",
        R"({"status":1.0})",
        R"({"status":"0"})",
        R"({"status":null})",
        R"({"reason":123})",
        R"({"reason":null})",
    };
    for (const auto &meta : resp_metas)
    {
        INFO("response metadata: " << meta);
        CHECK(ResponseDecodeRejects(MakeMetaFrame(meta, {}, MessageType::kResponse)));
    }
    const std::vector<std::string> ok_metas = {
        R"({"timeout":0,"status":0})",
        R"({"timeout":18446744073709551615})",
        R"({"status":4294967295})",
        R"({"module":"","route":""})",
        // JSON 整数字面量 -0 的数值为 0（§6.1/§6.3）：与 Go/Rust 一致按 0 接受。
        R"({"timeout":-0})",
        R"({"status":-0})",
    };
    for (const auto &meta : ok_metas)
    {
        INFO("response metadata should be accepted: " << meta);
        auto resp = Response::Acquire();
        CHECK(DataProc::DecodeResponse(MakeMetaFrame(meta, {}, MessageType::kResponse), *resp).state ==
              DecodeState::kOk);
    }
    // 最大值字段读出精确值。
    auto big = Response::Acquire();
    REQUIRE(DataProc::DecodeResponse(
                MakeMetaFrame(R"({"timeout":18446744073709551615,"status":4294967295})", {}, MessageType::kResponse),
                *big)
                .state == DecodeState::kOk);
    CHECK(big->GetTimeout() == 18446744073709551615ULL);
    {
        StatusCode st = StatusCode::kNone;
        std::string reason;
        big->GetResult(st, reason);
        CHECK(static_cast<uint32_t>(st) == 4294967295U);
    }
}

TEST_CASE("codec: metadata fidelity - out-of-domain values are invalid whole frame",
          "[codec][metadata][fidelity]")
{
    using namespace tyke;
    const std::vector<std::string> metas = {
        R"({"x":18446744073709551616})",
        R"({"x":-9223372036854775809})",
        R"({"x":1e400})",
        R"({"x":-1e400})",
        R"({"x":"\ud800"})",
        R"({"x":"\udc00"})",
        R"({"x":"\ud800\ud800"})",
        R"({"x":"\udc00\ud800"})",
        std::string("{\"") + "\xED\xA0\x80" + "\":1}", // 孤立代理项出现在键中（原始非法 UTF-8 字节 \xED\xA0\x80）
        R"({"x":{"y":[1,2,18446744073709551616]}})",
        "{\"x\":\"\xff\"}",      // 非法 UTF-8 字节
        "\xEF\xBB\xBF{\"x\":1}", // UTF-8 BOM 不属于 JSON 空白
        R"({"x":1}{)",
        R"({"x":1} )x)",
    };
    for (const auto &meta : metas)
    {
        INFO("metadata: " << meta);
        CHECK(RequestDecodeRejects(MakeMetaFrame(meta, {'z'})));
        CHECK(ResponseDecodeRejects(MakeMetaFrame(meta, {}, MessageType::kResponse)));
    }
    // 合法的嵌套与转义值（作为对照）。
    auto req = Request::Acquire();
    const std::string ok =
        "{\"x\":{\"y\":[1,-9223372036854775808,18446744073709551615,1.5,null,\"\\u00e9\\ud83d\\ude00\"]}}";
    REQUIRE(DataProc::DecodeRequest(MakeMetaFrame(ok, {}), *req).state == DecodeState::kOk);
    const auto x = req->GetMetadataJson("x");
    REQUIRE(x.has_value());
    CHECK(x->at("y")[0] == 1);
    CHECK(x->at("y")[1].get<int64_t>() == (std::numeric_limits<int64_t>::min)());
    CHECK(x->at("y")[2].get<uint64_t>() == 18446744073709551615ULL);
    CHECK(x->at("y")[3].get<double>() == 1.5);
    CHECK(x->at("y")[4].is_null());
    CHECK(x->at("y")[5].get<std::string>() == "\xC3\xA9\xF0\x9F\x98\x80");
}

TEST_CASE("codec: metadata fidelity - encode failures classified as EncodeFailed or MessageTooLarge",
          "[codec][metadata][fidelity]")
{
    using namespace tyke;
    const auto encode_code = [](Request &req) -> std::optional<InternalErrorCode> {
        std::vector<uint8_t> raw;
        const auto status = DataProc::EncodeRequest(req, raw);
        if (status.has_value())
            return std::nullopt;
        CHECK(raw.empty()); // 失败不得产生帧
        return status.error().code();
    };
    const auto encode_resp_code = [](Response &resp) -> std::optional<InternalErrorCode> {
        std::vector<uint8_t> raw;
        const auto status = DataProc::EncodeResponse(resp, raw);
        if (status.has_value())
            return std::nullopt;
        CHECK(raw.empty());
        return status.error().code();
    };

    {
        auto req = Request::Acquire();
        req->AddMetadata("bad", JsonValue{std::numeric_limits<double>::quiet_NaN()});
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto req = Request::Acquire();
        req->AddMetadataJson("bad", nlohmann::json(std::numeric_limits<double>::infinity()));
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto req = Request::Acquire();
        req->AddMetadataJson("nested", nlohmann::json{{"a", nlohmann::json::array({1.0, -std::numeric_limits<double>::infinity()})}});
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto req = Request::Acquire();
        req->AddMetadata("utf8", JsonValue{std::string("\xff", 1)});
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto req = Request::Acquire();
        req->AddMetadataJson("\xff", nlohmann::json(1));
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto req = Request::Acquire();
        req->SetRoute(std::string("\xff", 1));
        CHECK(encode_code(*req) == InternalErrorCode::kEncodeFailed);
    }
    {
        auto resp = Response::Acquire();
        resp->AddMetadata("bad", JsonValue{-std::numeric_limits<double>::infinity()});
        CHECK(encode_resp_code(*resp) == InternalErrorCode::kEncodeFailed);
    }
    // 注：StatusCode 的底层类型是 uint32_t，越界状态码无法经公共类型表达；
    // 线上越界 status 在解码侧判 invalid（见上一条用例）。
    {
        auto resp = Response::Acquire();
        resp->SetResult(StatusCode::kFailure, std::string("\xc3", 1));
        CHECK(encode_resp_code(*resp) == InternalErrorCode::kEncodeFailed);
    }
    // 超限：元数据 > 256 KiB、内容 > 1 MiB、整帧 > 1 MiB → MessageTooLarge(20)。
    {
        auto req = Request::Acquire();
        req->AddMetadata("blob", JsonValue{std::string(kMaxMetadataLen, 'x')});
        CHECK(encode_code(*req) == InternalErrorCode::kMessageTooLarge);
    }
    {
        auto req = Request::Acquire();
        req->SetContent(ContentType::kBinary, std::vector<uint8_t>(kMaxContentLen + 1, 0));
        CHECK(encode_code(*req) == InternalErrorCode::kMessageTooLarge);
    }
    {
        auto req = Request::Acquire();
        req->SetContent(ContentType::kBinary, std::vector<uint8_t>(kMaxContentLen, 0));
        CHECK(encode_code(*req) == InternalErrorCode::kMessageTooLarge); // 1 MiB 内容 + 28B 头 > 1 MiB
    }
}

TEST_CASE("codec: metadata fidelity - response round-trip", "[codec][metadata][fidelity]")
{
    using namespace tyke;
    const std::string meta =
        "{\"module\":\"m\",\"status\":200,\"reason\":\"OK\",\"timeout\":50,"
        "\"x-deep\":{\"list\":[{\"k\":[]},null]},\"x-big\":18446744073709551615,\"x\":\"\"}";
    const auto src = MakeMetaFrame(meta, {0x00, 0x01}, MessageType::kResponse);
    auto resp      = Response::Acquire();
    const auto r   = DataProc::DecodeResponse(src, *resp);
    REQUIRE(r.state == DecodeState::kOk);
    CHECK(r.consumed == src.size());
    {
        StatusCode st = StatusCode::kNone;
        std::string reason;
        resp->GetResult(st, reason);
        CHECK(static_cast<uint32_t>(st) == 200U);
        CHECK(reason == "OK");
    }

    std::vector<uint8_t> raw;
    REQUIRE(DataProc::EncodeResponse(*resp, raw).has_value());
    auto dst = Response::Acquire();
    REQUIRE(DataProc::DecodeResponse(raw, *dst).state == DecodeState::kOk);
    for (const std::string key : {"x-deep", "x-big", "x"})
    {
        const auto a = resp->GetMetadataJson(key);
        const auto b = dst->GetMetadataJson(key);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        CHECK(SemEq(*a, *b));
    }
    const auto xbig = dst->GetMetadataJson("x-big");
    REQUIRE(xbig.has_value());
    CHECK(xbig->is_number_unsigned());
    CHECK(xbig->get<uint64_t>() == 18446744073709551615ULL);
    CHECK(dst->GetMetadataJson("x")->get<std::string>().empty());
    {
        StatusCode st = StatusCode::kNone;
        std::string reason;
        dst->GetResult(st, reason);
        CHECK(static_cast<uint32_t>(st) == 200U);
        CHECK(reason == "OK");
    }
}

TEST_CASE("codec: metadata fidelity - legacy scalar API stays wire-stable", "[codec][metadata][fidelity]")
{
    using namespace tyke;
    auto req = Request::Acquire();
    req->SetModule("m").SetRoute("/r").SetTimeout(100).SetMsgUuid("u");
    CHECK(req->AddMetadata("id", JsonValue{std::string("abc")}).has_value());
    CHECK(req->AddMetadata("level", JsonValue{42}).has_value());
    std::vector<uint8_t> raw;
    REQUIRE(DataProc::EncodeRequest(*req, raw).has_value());
    const auto m = FrameMetaJson(raw);
    CHECK(m.size() == 9); // 7 known fields + 2 custom headers
    CHECK(m.at("module") == "m");
    CHECK(m.at("route") == "/r");
    CHECK(m.at("timeout") == 100);
    CHECK(m.at("msg_uuid") == "u");
    CHECK(m.at("id") == "abc");
    CHECK(m.at("level") == 42);
    CHECK(m.at("level").is_number_integer());

    auto dec = Request::Acquire();
    REQUIRE(DataProc::DecodeRequest(raw, *dec).state == DecodeState::kOk);
    const auto id = dec->GetMetadata("id");
    REQUIRE(id.has_value());
    CHECK(std::holds_alternative<std::string>(*id));
    CHECK(std::get<std::string>(*id) == "abc");
    const auto level = dec->GetMetadata("level");
    REQUIRE(level.has_value());
    CHECK(std::holds_alternative<long long>(*level));
    CHECK(std::get<long long>(*level) == 42);
    // 旧 getter 与 JSON getter 一致。
    CHECK(dec->GetMetadataJson("id") == nlohmann::json("abc"));
    CHECK(dec->GetMetadataJson("level") == nlohmann::json(42));
}
