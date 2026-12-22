/**
 * @file data_proc.cpp
 * @brief 数据编解码实现，包含协议头序列化、请求/响应编码与解码。
 *
 * 协议格式（小端序）：
 * - 4 字节魔数 "TYKE"
 * - 4 字节消息类型
 * - 12 字节保留字段
 * - 4 字节元数据长度
 * - 4 字节内容长度
 * - [metadata_len] 字节 JSON 元数据
 * - [content_len] 字节二进制内容
 *
 * @author Nick
 * @date 2026/04/20
 */

#include "tyke/core/data_proc.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "tyke/common/log_def.h"

namespace tyke
{
    /** @brief 将 Request 对象编码为完整的协议帧并写入 data_vec。 */
    Status DataProc::EncodeRequest(Request &request, std::vector<uint8_t> &data_vec)
    {
        LOG_DEBUG("Encoding request, route={}", request.GetRoute());
        return Encode(request, data_vec);
    }

    /** @brief 从二进制数据解码 Request 对象（三态见 DecodeResult）。 */
    DecodeResult DataProc::DecodeRequest(const std::vector<uint8_t> &data_vec, Request &request)
    {
        LOG_DEBUG("Decoding request, size={}", data_vec.size());
        return Decode(data_vec, request);
    }

    /** @brief 将 Response 对象编码为完整的协议帧并写入 data_vec。 */
    Status DataProc::EncodeResponse(Response &response, std::vector<uint8_t> &data_vec)
    {
        LOG_DEBUG("Encoding response, route={}", response.GetRoute());
        return Encode(response, data_vec);
    }

    /** @brief 从二进制数据解码 Response 对象（三态见 DecodeResult）。 */
    DecodeResult DataProc::DecodeResponse(const std::vector<uint8_t> &data_vec, Response &response)
    {
        LOG_DEBUG("Decoding response, size={}", data_vec.size());
        return Decode(data_vec, response);
    }

    /**
     * @brief 从原始数据中提取协议头，不消费数据。
     *
     * @param data 原始数据指针
     * @param size 数据大小
     * @param header [out] 输出的协议头
     * @return true 提取成功（数据足够大），false 数据不足 sizeof(ProtocolHeader)。
     */
    bool DataProc::PeekHeader(const unsigned char *data, const size_t size, ProtocolHeader &header)
    {
        if (constexpr size_t header_size = sizeof(ProtocolHeader); size < header_size)
        {
            return false;
        }
        detail::deserialize_header(data, header);
        return true;
    }
} // namespace tyke
