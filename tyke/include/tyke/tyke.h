/**
 * @file tyke.h
 * @brief Tyke框架统一入口头文件。用户只需引入此文件即可使用全部公开API。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * 本文件按模块聚合所有公开头文件：
 * - core: 请求/响应处理、路由、过滤器、分发、stub、pubsub、framework
 * - common: 类型定义、工具函数、日志宏
 * - component: 线程池、时间轮、对象池、单例、上下文
 * - protocol: 帧/分片/批量/协议头的编解码，以及"字节流 → 逻辑消息"的消费者
 * - ipc: IPC 客户端/服务端/连接池（只搬字节，不解析协议）
 *
 * @note `ipc_internal_platform.h` 是平台实现的私有头，不在公开 API 内。
 */

#pragma once

// --- Core ---
#include "tyke/core/context_factory.h"
#include "tyke/core/data_handler.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/dispatcher.h"
#include "tyke/core/framework.h"
#include "tyke/core/log_config.h"
#include "tyke/core/metadata_base.h"
#include "tyke/core/metrics.h"
#include "tyke/core/pubsub.h"
#include "tyke/core/request.h"
#include "tyke/core/request_filter.h"
#include "tyke/core/request_metadata.h"
#include "tyke/core/request_router.h"
#include "tyke/core/request_router_group.h"
#include "tyke/core/request_stub.h"
#include "tyke/core/response.h"
#include "tyke/core/response_filter.h"
#include "tyke/core/response_metadata.h"
#include "tyke/core/response_router.h"
#include "tyke/core/response_router_group.h"
#include "tyke/core/router_base.h"
#include "tyke/core/router_group.h"
#include "tyke/core/transceiver.h"

// --- Common ---
#include "tyke/common/json_def.h"
#include "tyke/common/log_def.h"
#include "tyke/common/protocol_limits.h"
#include "tyke/common/tyke_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/common/version.h"

// --- Component ---
#include "tyke/component/context.h"
#include "tyke/component/object_pool.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"

// --- IPC ---
#include "tyke/ipc/connection_pool.h"
#include "tyke/ipc/connection_pool_factory.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/common/frame_consumer.h"
#include "tyke/protocol/frame.h"
#include "tyke/protocol/frame_consumer.h"
#include "tyke/ipc/ipc_server.h"
