/**
 * @file conn_id.h
 * @brief 连接标识符（跨层词汇）。
 *
 * @details
 * `ClientId` 是"一条已建立连接"的身份，协议层、传输层、业务层都要用它，
 * 因此它必须住在最底层（common），而不是传输层的实现头里。
 *
 * 自 v1.1 起从 `tyke/ipc/ipc_def.h` 迁到这里：业务层（core）的公开头只要
 * 用到 `ClientId` 就 include 本文件，不再被迫 include 传输层头文件。
 */

#pragma once

#include <cstdint>

namespace tyke
{
    /// @brief 客户端连接的唯一标识符，由服务端在客户端连接时分配。
    using ClientId = uint64_t;
} // namespace tyke
