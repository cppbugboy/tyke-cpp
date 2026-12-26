/**
 * @file ipc_internal_platform.h
 * @brief IPC平台内部抽象接口。声明平台无关的连接实现类和服务端实现类的纯虚接口，
 *        通过工厂函数创建平台相关实例（Windows命名管道 / Linux Unix域套接字）。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * 本文件定义了IPC模块的平台抽象层（PIMPL模式）：
 * - IClientConnectionImpl: 客户端连接实现的纯虚接口
 * - IServerImpl: 服务端实现的纯虚接口
 * - 工厂函数根据编译平台返回对应的实现实例
 *
 * @note IServerImpl的工厂返回shared_ptr以支持实现类通过shared_from_this
 *       在异步IOCP/epoll回调中安全延长生命周期，避免Shutdown后use-after-free。
 */

#pragma once

#include <memory>
#include <string_view>

#include "tyke/common/frame_consumer.h"
#include "tyke/common/tyke_export.h"
#include "tyke/common/tyke_def.h"
#include "tyke/ipc/ipc_def.h"

namespace tyke
{
    /**
     * @brief 客户端连接实现接口（PIMPL模式）
     *
     * 定义平台无关的客户端连接操作，由平台相关子类实现。
     * Windows下基于命名管道，Linux下基于Unix域套接字。
     *
     * @note 所有方法均为纯虚函数，调用者不感知平台差异。
     */
    class IClientConnectionImpl
    {
    public:
        virtual ~IClientConnectionImpl() = default;

        /**
         * @brief 连接到指定名称的IPC服务端
         * @param server_name 服务名称
         * @param timeout_ms 连接超时（毫秒）
         * @param rw_timeout_ms 读写超时（毫秒）
         * @return BoolResult 成功返回true，失败返回错误信息
         */
        [[nodiscard]] virtual BoolResult Connect(std::string_view server_name, uint32_t timeout_ms, uint32_t rw_timeout_ms) = 0;

        /**
         * @brief 发送明文数据到服务端
         * @param data 数据指针
         * @param size 数据大小（字节）
         * @param timeout_ms 发送超时（毫秒）
         * @return BoolResult 成功返回true
         * @note 大于64KB的数据会自动分片发送
         */
        [[nodiscard]] virtual BoolResult Write(const void *data, size_t size, uint32_t timeout_ms) = 0;

        /**
         * @brief 写入一段已构建好的传输帧，不再封帧。
         * @param data 帧字节（含帧头+帧类型+载荷）
         * @param size 数据大小（字节）
         * @param timeout_ms 发送超时（毫秒）
         * @return BoolResult 成功返回true
         * @note 用于批量帧（kMsgBatch）等已有帧格式的原始传输，避免 Write 的再封帧。
         */
        [[nodiscard]] virtual BoolResult WriteFrame(const void *data, size_t size, uint32_t timeout_ms) = 0;

        /**
         * @brief 启动阻塞式读取循环
         * @param callback 数据接收回调，返回true停止读取
         * @param timeout_ms 单次读取超时（毫秒）
         * @param frames 帧消费器（协议层实现）：平台层只搬字节，不解析协议
         * @return ReadLoopResult —— 带结束原因的结果类型：
         *         "回调主动停止" / "对端正常关闭(EOF)" / "读超时" /
         *         "本端 Close 打断" / "协议或 IO 错误"，调用方用 `status()`
         *         分支、用 `error()` 取描述。
         * @note 分片消息自动重组后调用回调
         */
        [[nodiscard]] virtual ReadLoopResult ReadLoop(const ClientRecvDataCallback &callback,
                                                      uint32_t timeout_ms,
                                                      IFrameConsumer *frames) = 0;

        /**
         * @brief 关闭连接并释放平台资源
         */
        virtual void Close() = 0;

        /**
         * @brief 查询连接是否有效
         * @return true 连接已建立且可通信；false 未连接或已断开
         */
        [[nodiscard]] virtual bool IsValid() const = 0;
    };

    /**
     * @brief 服务端实现接口（PIMPL模式）
     *
     * 定义平台无关的服务端操作，由平台相关子类实现。
     * Windows下使用IOCP + 命名管道，Linux下使用epoll + Unix域套接字。
     */
    class IServerImpl
    {
    public:
        virtual ~IServerImpl() = default;

        /**
         * @brief 启动IPC服务，开始监听客户端连接
         * @param server_name 服务名称，客户端通过此名称连接
         * @param callback 数据接收回调，在工作线程中调用
         * @param frames 帧消费器（协议层实现）：平台层只搬字节，不解析协议
         * @return BoolResult 成功返回true
         */
        [[nodiscard]] virtual BoolResult Start(std::string_view server_name, ServerRecvDataCallback callback,
                                               IFrameConsumer *frames) = 0;

        /**
         * @brief 停止服务，关闭所有客户端连接并释放资源
         */
        virtual void Stop() = 0;

        /**
         * @brief 向指定客户端发送明文数据
         * @param id 客户端标识（由回调提供）
         * @param data 要发送的数据
         * @return BoolResult 成功返回true
         * @note 大于64KB的数据自动分片发送
         */
        [[nodiscard]] virtual BoolResult SendToClient(ClientId id, const std::vector<uint8_t> &data) = 0;

        // 以下四个 Set* 方法提供默认空实现：它们是**扩展点**，不是兼容残留。
        // 新增一个平台后端时，可以只实现 Start/Stop/SendToClient 三个纯虚函数
        // 就先跑起来，再按需补上生命周期回调与参数支持。
        // 注意：默认空实现意味着"该后端不支持此能力"，调用 SetOptions 不会有
        // 任何效果且不会报错——需要这些能力的调用方应先确认后端实现了它们。

        /**
         * @brief 注册连接断开回调。
         *
         * 平台实现在连接销毁后调用该回调。上层据此清理与连接绑定的会话状态。
         * @param callback 断开回调，可为空。
         */
        virtual void SetDisconnectedCallback(ClientDisconnectedCallback callback)
        {
            (void) callback;
        }

        /**
         * @brief 注册连接建立回调。
         *
         * 平台实现在连接被接受后、收到任何数据前调用。
         * @param callback 建立回调，可为空。
         */
        virtual void SetConnectedCallback(ClientConnectedCallback callback)
        {
            (void) callback;
        }

        /**
         * @brief 设置服务端参数。
         *
         * 必须在 `Start()` 之前调用才生效。
         * @param options 参数集合。
         */
        virtual void SetOptions(const ServerOptions &options)
        {
            (void) options;
        }

        /**
         * @brief 注册对端身份回调。
         *
         * 平台实现在连接建立时查询并上报对端 pid/uid/gid。
         * @param callback 身份回调，可为空。
         */
        virtual void SetCredentialsCallback(ClientCredentialsCallback callback)
        {
            (void) callback;
        }

        /**
         * @brief 注册背压回调（队列超限时上报原始消息）。
         *
         * 默认空实现：未注册时平台层直接关闭被压连接（旧行为）。
         */
        virtual void SetOverloadCallback(ClientOverloadCallback callback)
        {
            (void) callback;
        }

        /**
         * @brief 读取当前已启动的 I/O worker 数量
         *
         * 默认返回 0（"该后端不暴露此信息"）。Windows / Linux 两个内置后端
         * 都实现它，供 `IpcServer::GetIoWorkerCount()` 透传给上层。
         */
        [[nodiscard]] virtual uint32_t GetIoWorkerCount() const
        {
            return 0;
        }

        /**
         * @brief 读取当前已建立（尚未断开）的连接数
         *
         * 默认返回 0（"该后端不暴露此信息"）。Windows / Linux 两个内置后端
         * 都实现它，供 `IpcServer::GetConnectedClientCount()` 透传给上层。
         *
         * @note 计数口径是"已建立连接数"，不是"监听实例数"：Windows 下
         *       预创建但尚未被客户端连上的管道不计入。
         */
        [[nodiscard]] virtual size_t GetConnectedClientCount() const
        {
            return 0;
        }

        /**
         * @brief 服务端当前是否处于监听状态（Start 成功且尚未 Stop）
         *
         * 默认返回 false（"该后端不暴露此信息"）。Windows / Linux 两个内置
         * 后端都实现它，供 `IpcServer::IsListening()` 与上层健康检查使用。
         *
         * @note 这只回答"监听是否活着"，不保证对端能连上（例如系统 fd 耗尽、
         *       管道实例被抽干）；需要端到端探测请从客户端真发一条请求。
         */
        [[nodiscard]] virtual bool IsRunning() const
        {
            return false;
        }

        /**
         * @brief 设置某条连接是否豁免跨连接预算（服务端级与进程级），仍受每连接限额约束。
         *
         * 默认返回 false（"该后端不支持此能力"）；三个内置后端均实现它。
         */
        virtual bool SetConnectionExempt(ClientId id, bool exempt)
        {
            (void) id;
            (void) exempt;
            return false;
        }

        /**
         * @brief 读取本服务端实例的跨连接预算快照（待派发 + 待写）。
         *
         * 默认返回全零快照（"该后端不支持此能力"）；三个内置后端均实现它。
         */
        [[nodiscard]] virtual ServerBudgetSnapshot GetBudgetSnapshot() const
        {
            return ServerBudgetSnapshot{};
        }
    };

    /**
     * @brief 创建平台相关的客户端连接实现
     * @return std::unique_ptr<IClientConnectionImpl> 平台相关实现实例
     */
    TYKE_API std::unique_ptr<IClientConnectionImpl> CreateClientConnectionImpl();

    /**
     * @brief 创建平台相关的服务端实现
     * @return std::shared_ptr<IServerImpl> 平台相关实现实例
     * @note 返回shared_ptr以支持实现类在异步IOCP/epoll回调中
     *       通过shared_from_this安全延长生命周期，避免Shutdown后
     *       回调访问已释放对象（use-after-free）。
     */
    TYKE_API std::shared_ptr<IServerImpl> CreateServerImpl();
} // namespace tyke
