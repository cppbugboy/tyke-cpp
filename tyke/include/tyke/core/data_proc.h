/**
 * @file data_proc.h
 * @brief 数据编解码声明。提供请求/响应对象与协议字节流之间的序列化/反序列化功能。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <climits>
#include <cstring>

#include "tyke/common/log_def.h"
#include "tyke/common/protocol_limits.h"
#include "tyke/core/request.h"
#include "tyke/core/response_metadata.h"

namespace tyke
{
    /** @brief 解码结果的三态。 */
    enum class DecodeState : uint8_t
    {
        kOk,         ///< 一帧已完整解码
        kIncomplete, ///< 数据不完整，等待更多字节
        kInvalid,    ///< 数据已确认无效，应丢弃 `consumed` 字节
    };

    /**
     * @brief 解码结果：三态 + 可消费字节数 + 失败原因
     *
     * 替代 `optional<bool>`：后者把"不完整"与"无效"压成同一个空值，调用方
     * 只能靠 `data_size` 是否为 0 反推，容易把"等我更多数据"实现成"丢帧"。
     */
    struct DecodeResult
    {
        DecodeState state = DecodeState::kIncomplete;
        uint32_t consumed = 0;
        std::string message;

        /** @brief 整帧解码成功，`consumed` 为整帧长度。 */
        static DecodeResult Ok(const uint32_t consumed)
        {
            DecodeResult r;
            r.state    = DecodeState::kOk;
            r.consumed = consumed;
            return r;
        }

        /** @brief 数据不完整，调用方不得丢弃缓冲区。 */
        static DecodeResult Incomplete()
        {
            return DecodeResult{};
        }

        /** @brief 数据确认无效：调用方应丢弃 `discard_bytes` 字节。 */
        static DecodeResult Invalid(const uint32_t discard_bytes, std::string why)
        {
            DecodeResult r;
            r.state    = DecodeState::kInvalid;
            r.consumed = discard_bytes;
            r.message  = std::move(why);
            return r;
        }

        [[nodiscard]] bool ok() const noexcept { return state == DecodeState::kOk; }
        explicit operator bool() const noexcept { return ok(); }
    };

    /// @brief 元数据最大长度（256 KiB），来自 common 层的唯一协议定义。
    constexpr uint32_t kMaxMetadataLen = kProtocolMaxMetadataLen;
    /// @brief 内容最大长度（1 MiB），来自 common 层的唯一协议定义。
    constexpr uint32_t kMaxContentLen = kProtocolMaxContentLen;

    /// @brief 整条逻辑消息（头 + 元数据 + 内容）的上限。
    ///
    /// 与 `frame::kMaxMessageSize`（分片重组上限）是同一个数值，两者都引用
    /// common 层的 `kProtocolMaxMessageLen`，不各自定义。
    constexpr uint32_t kMaxMessageLenForEncode = kProtocolMaxMessageLen;

    namespace detail
    {
        /// @brief 以小端序写入 32 位无符号整数。
        inline void write_le32(unsigned char *buf, const uint32_t val)
        {
            buf[0] = static_cast<unsigned char>(val & 0xFF);
            buf[1] = static_cast<unsigned char>((val >> 8) & 0xFF);
            buf[2] = static_cast<unsigned char>((val >> 16) & 0xFF);
            buf[3] = static_cast<unsigned char>((val >> 24) & 0xFF);
        }

        /// @brief 以小端序读取 32 位无符号整数。
        inline uint32_t read_le32(const unsigned char *buf)
        {
            return static_cast<uint32_t>(buf[0]) | (static_cast<uint32_t>(buf[1]) << 8) |
                   (static_cast<uint32_t>(buf[2]) << 16) | (static_cast<uint32_t>(buf[3]) << 24);
        }

        /// @brief 将 ProtocolHeader 序列化为 28 字节二进制头。
        inline void serialize_header(const ProtocolHeader &hdr, unsigned char *out)
        {
            std::memcpy(out, hdr.magic, 4);
            write_le32(out + 4, static_cast<uint32_t>(hdr.msg_type));
            for (size_t i = 0; i < 3; ++i)
            {
                write_le32(out + 8 + i * 4, hdr.reserved[i]);
            }
            write_le32(out + 20, hdr.metadata_len);
            write_le32(out + 24, hdr.content_len);
        }

        /// @brief 从 28 字节二进制头反序列化 ProtocolHeader。
        inline void deserialize_header(const unsigned char *data, ProtocolHeader &hdr)
        {
            std::memcpy(hdr.magic, data, 4);
            hdr.msg_type     = static_cast<MessageType>(read_le32(data + 4));
            hdr.reserved[0]  = read_le32(data + 8);
            hdr.reserved[1]  = read_le32(data + 12);
            hdr.reserved[2]  = read_le32(data + 16);
            hdr.metadata_len = read_le32(data + 20);
            hdr.content_len  = read_le32(data + 24);
        }
    } // namespace detail

    /** @brief 数据编解码工具类。提供请求/响应对象与协议字节流之间的序列化/反序列化。 */
    class TYKE_API DataProc
    {
    public:
        DataProc()  = delete;
        ~DataProc() = delete;

        /** @brief 将请求对象编码为协议字节流。 */
        static Status EncodeRequest(Request &request, std::vector<uint8_t> &data_vec);

        /** @brief 从协议字节流解码为请求对象。
         * @param data_vec 输入的字节流。
         * @param request 输出解码后的请求。
         * @return 显式三态：`kOk`（携带整帧长度）/ `kIncomplete`（等更多数据）/
         *         `kInvalid`（携带应丢弃的字节数）。
         */
        static DecodeResult DecodeRequest(const std::vector<uint8_t> &data_vec, Request &request);

        /** @brief 将响应对象编码为协议字节流。 */
        static Status EncodeResponse(Response &response, std::vector<uint8_t> &data_vec);

        /** @brief 从协议字节流解码为响应对象。
         * @param data_vec 输入的字节流。
         * @param response 输出解码后的响应。
         * @return 显式三态，语义同 `DecodeRequest`。
         */
        static DecodeResult DecodeResponse(const std::vector<uint8_t> &data_vec, Response &response);

        /** @brief 从字节流中提取协议头，不消费数据。
         * @param data 数据指针。
         * @param size 数据长度。
         * @param header 输出解析后的协议头。
         * @return 解析成功返回 true。
         */
        static bool PeekHeader(const unsigned char *data, size_t size, ProtocolHeader &header);

        /** @brief 模板编码方法。将任意带 metadata_/content_ 的消息对象序列化为字节流。
         * @tparam T 消息类型（Request 或 Response）。
         * @param msg 待编码的消息对象。
         * @param data_vec 输出字节流。
         * @return 成功 `Status::Ok()`；失败携带原因：`kMessageTooLarge`（超出协议长度）、
         *         `kEncodeFailed`（元数据序列化失败）。
         */
        template<typename T>
        static Status Encode(T &msg, std::vector<uint8_t> &data_vec)
        {
            return EncodeWithContent(msg, msg.content_, data_vec);
        }

        /**
         * @brief 用外部内容缓冲编码消息，不把内容复制进消息对象。
         *
         * 发布订阅扇出（一个 kEvent 发给 N 个订阅者）时，各订阅者的
         * 帧只在元数据（async_uuid）上不同，内容完全相同。若每条事件都
         * 先 `SetContent()` 把内容复制进 Response、编码时再复制一次，就
         * 产生 N 次多余的大块拷贝；本接口让调用方保留一份内容，编码时
         * 只做协议层必需的那一次拷贝。
         *
         * @param msg 待编码的消息对象（其 content_ 不参与编码）。
         * @param content 作为帧内容写入的外部字节缓冲。
         * @param data_vec 输出字节流。
         * @return 同 `Encode`。
         */
        template<typename T>
        static Status EncodeWithContent(T &msg, const std::vector<uint8_t> &content, std::vector<uint8_t> &data_vec)
        {
            std::string metadata_string;
            const Status metadata_status = msg.metadata_.ToJsonString(metadata_string);
            if (!metadata_status)
            {
                LOG_ERROR("Failed to serialize metadata: {}", metadata_status.error());
                return Status::Err(InternalErrorCode::kEncodeFailed,
                                   "failed to serialize metadata: " + metadata_status.error().message());
            }

            constexpr size_t header_size = sizeof(ProtocolHeader);
            const size_t meta_size       = metadata_string.size();
            const size_t content_size    = content.size();

            // 编码侧必须做与解码侧一致的容量校验。
            if (meta_size > kMaxMetadataLen)
            {
                LOG_ERROR("Metadata too large to encode: {} > {}", meta_size, kMaxMetadataLen);
                return Status::Err(InternalErrorCode::kMessageTooLarge, "metadata exceeds protocol limit (256KiB)");
            }
            if (content_size > kMaxContentLen)
            {
                LOG_ERROR("Content too large to encode: {} > {}", content_size, kMaxContentLen);
                return Status::Err(InternalErrorCode::kMessageTooLarge, "content exceeds protocol limit (1MiB)");
            }
            if (header_size + meta_size + content_size > kMaxMessageLenForEncode)
            {
                LOG_ERROR("Whole message too large to encode: {} > {}", header_size + meta_size + content_size,
                          kMaxMessageLenForEncode);
                return Status::Err(InternalErrorCode::kMessageTooLarge,
                                   "message exceeds protocol limit (1MiB including header and metadata)");
            }

            const size_t total_size = header_size + meta_size + content_size;

            if (data_vec.capacity() < total_size)
            {
                data_vec.reserve(total_size);
            }
            data_vec.resize(total_size);

            msg.protocol_header_.metadata_len = static_cast<uint32_t>(meta_size);
            msg.protocol_header_.content_len  = static_cast<uint32_t>(content_size);
            msg.protocol_header_.reserved[0]  = kProtocolVersion;

            unsigned char *ptr = data_vec.data();

            detail::serialize_header(msg.protocol_header_, ptr);
            ptr += header_size;

            if (meta_size > 0)
            {
                // 目标是定长的协议缓冲区，不是 C 字符串：长度由协议头的
                // metadata_len 给出，不需要（也没有空间）写结束符。
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
                std::memcpy(ptr, metadata_string.data(), meta_size);
                ptr += meta_size;
            }

            if (content_size > 0)
            {
                std::memcpy(ptr, content.data(), content_size);
            }

            LOG_DEBUG("Encode completed: header={} bytes, metadata={} bytes, content={} bytes, total={} bytes",
                      header_size, meta_size, content_size, total_size);
            return Status::Ok();
        }

        /** @brief 模板解码方法。从字节流中还原消息对象。
         * @tparam T 消息类型（Request 或 Response）。
         * @param data_vec 输入的字节流。
         * @param msg 输出解码后的消息对象。
         * @return 显式三态，`consumed` 的语义约定：
         *    - `kOk`：整帧已消费，`consumed` = header + meta + content；
         *    - `kIncomplete`：数据不完整，等待更多数据（调用方**不能**丢弃缓冲区）；
         *    - `kInvalid`：数据已确认无效，调用方应丢弃 `consumed` 字节
         *      （>0；声明长度超过实际可用字节时按实际截断）。
         */
        template<typename T>
        static DecodeResult Decode(const std::vector<uint8_t> &data_vec, T &msg)
        {
            constexpr size_t header_size = sizeof(ProtocolHeader);
            const size_t vec_size        = data_vec.size();

            if (vec_size < header_size)
            {
                LOG_ERROR("Data too short for header: expected {} bytes, got {}", header_size, vec_size);
                return DecodeResult::Incomplete();
            }

            detail::deserialize_header(data_vec.data(), msg.protocol_header_);

            if (std::memcmp(msg.protocol_header_.magic, kProtocolMagic, sizeof(msg.protocol_header_.magic)) != 0)
            {
                LOG_ERROR("Protocol magic mismatch: expected TYKE");
                // 魔数错误时若报"不完整"，上层会反复等待更多数据（连接永久失步）。
                // 与 Go 侧 decode() 对齐：至少丢弃已解析的报头，让调用方重新同步。
                return DecodeResult::Invalid(static_cast<uint32_t>(header_size), "protocol magic mismatch");
            }

            const uint32_t peer_version = GetProtocolVersion(msg.protocol_header_.reserved);
            if (!IsAcceptableProtocolVersion(peer_version))
            {
                LOG_ERROR("Protocol version mismatch: peer=v{}, local=v{}", peer_version, kProtocolVersion);
                // 头部已完整且版本明确不兼容：整帧作废。
                //
                // 但声明长度来自**不可信输入**，可能远大于实际缓冲区。
                // `consumed` 的契约是"应丢弃的字节数"，调用方会据此推进
                // 读缓冲；返回超过 vec_size 的值会让调用方越界。因此按
                // 实际可用字节截断（与 Go 侧 decode() 对齐）。
                const uint64_t declared = static_cast<uint64_t>(header_size) +
                                          msg.protocol_header_.metadata_len + msg.protocol_header_.content_len;
                const auto discard = declared > static_cast<uint64_t>(vec_size)
                                         ? static_cast<uint32_t>(vec_size)
                                         : static_cast<uint32_t>(declared);
                return DecodeResult::Invalid(discard, "protocol version mismatch: peer v" +
                                                          std::to_string(peer_version) + ", local v" + std::to_string(kProtocolVersion));
            }

            const uint32_t meta_len = msg.protocol_header_.metadata_len;
            const uint32_t cont_len = msg.protocol_header_.content_len;

            if (meta_len > kMaxMetadataLen)
            {
                LOG_ERROR("Metadata length exceeds limit: {} > {}", meta_len, kMaxMetadataLen);
                return DecodeResult::Invalid(static_cast<uint32_t>(header_size), "metadata length exceeds limit");
            }

            if (cont_len > kMaxContentLen)
            {
                LOG_ERROR("Content length exceeds limit: {} > {}", cont_len, kMaxContentLen);
                return DecodeResult::Invalid(static_cast<uint32_t>(header_size), "content length exceeds limit");
            }

            // 防御性检查：防止 meta_len + cont_len 整数溢出
            if (static_cast<uint64_t>(meta_len) + static_cast<uint64_t>(cont_len) > static_cast<uint64_t>(UINT32_MAX))
            {
                LOG_ERROR("Metadata + content length overflow: {} + {}", meta_len, cont_len);
                return DecodeResult::Invalid(static_cast<uint32_t>(header_size), "metadata + content length overflow");
            }

            if (vec_size < header_size + meta_len + cont_len)
            {
                LOG_DEBUG("Data incomplete: expected {} bytes, got {}", header_size + meta_len + cont_len, vec_size);
                return DecodeResult::Incomplete();
            }

            msg.metadata_.Clear();

            if (meta_len > 0)
            {
                const std::string meta_str(reinterpret_cast<const char *>(data_vec.data() + header_size), meta_len);
                const Status result = msg.metadata_.FromJsonString(meta_str);
                if (!result)
                {
                    LOG_ERROR("Failed to parse metadata: {}", result.error());
                    // 元数据已完整但 JSON 解析失败：数据确定无效，整帧丢弃（与 Go 端一致）。
                    return DecodeResult::Invalid(static_cast<uint32_t>(header_size + meta_len + cont_len),
                                                 "metadata json parse failed: " + result.error().message());
                }
            }

            const unsigned char *content_start = data_vec.data() + header_size + meta_len;
            msg.content_.assign(content_start, content_start + cont_len);

            const auto consumed = static_cast<uint32_t>(header_size + meta_len + cont_len);
            LOG_DEBUG("Decode completed: header={} bytes, metadata={} bytes, content={} bytes, total={} bytes",
                      header_size, meta_len, cont_len, consumed);
            return DecodeResult::Ok(consumed);
        }
    };
}; // namespace tyke
