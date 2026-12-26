/**
 * @file frame_consumer.h
 * @brief 传输层与协议层之间的契约：字节流 → 逻辑消息（依赖倒置）。
 *
 * @section why 为什么需要这一层
 *
 * 传输层的职责只有"把字节搬来搬去"：accept/connect、read/write、超时、背压。
 * 但历史上的实现里，平台文件（`ipc_platform_*.cpp`）直接调用了协议管线，
 * 于是传输层知道了"5 字节帧头、64KB 分片、批量帧拆包"这些**协议语义**，
 * 换一种编码就得改三个平台后端。
 *
 * 这里把方向倒过来：接口声明在 common（双方都能看见、都不依赖对方），
 * 协议层提供实现，传输层只持有 `IFrameConsumer*` 并调用它。
 *
 * ```
 *   transport (I/O)  ──push 字节──▶  IFrameConsumer  ◀──impl──  protocol (帧/分片/批量)
 *                                        │
 *                                        └──push 逻辑消息──▶  IMessageDispatch (业务/派发队列)
 * ```
 *
 * 传输层因此**零协议知识**：它既不知道帧头格式，也不知道分片语义。
 *
 * @section state 每连接状态
 *
 * 分片重组是**每连接**状态，但它的具体内容属于协议层私有。传输层只持有
 * `std::unique_ptr<IFrameState>`（不透明句柄），由 `NewConnection()` 创建，
 * 连接销毁时随之释放——传输层既不认识也不需要认识里面的东西。
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "tyke/common/conn_id.h"

namespace tyke
{
    /**
     * @brief 帧边界描述（传输层唯一需要的"协议知识"，且由协议层注入）。
     *
     * 长度前缀是**所有**长度分隔帧协议的共同点（tyke 是 4B LE + 1B type）。
     * 把它抽象成三个数值，传输层就能为任意此类协议搬运字节。
     */
    class IFrameCodec
    {
    public:
        virtual ~IFrameCodec() = default;

        /// @brief 长度前缀字节数（本协议为 4）。
        [[nodiscard]] virtual size_t PrefixSize() const noexcept = 0;

        /// @brief 从长度前缀算出"整帧字节数"（含前缀）。
        /// @param prefix 至少 PrefixSize() 字节
        /// @param available 缓冲区里实际可读字节数（用于识别坏帧/超长帧）
        /// @param total_len [out] 整帧字节数
        /// @return 前缀合法返回 true；格式非法返回 false（调用方按协议错误处理）
        [[nodiscard]] virtual bool PeekFrameLen(const uint8_t *prefix, size_t available,
                                                uint32_t &total_len) const noexcept = 0;

        /// @brief 单帧允许的最大字节数（超长即断连，防 DoS）。
        [[nodiscard]] virtual uint32_t MaxFrameLen() const noexcept = 0;
    };

    /**
     * @brief 已完整的逻辑消息的投递出口。
     *
     * 由传输层实现（它持有每连接派发队列/背压策略），或由测试直接实现。
     * 返回 false 表示"别再喂了"（队列满/停机），传输层应关闭该连接。
     */
    class IMessageDispatch
    {
    public:
        virtual ~IMessageDispatch() = default;

        /// @brief 一条完整逻辑消息（协议字节：28B 头 + 元数据 + 内容）。
        [[nodiscard]] virtual bool OnMessage(ClientId client_id, std::vector<uint8_t> &&message) = 0;

        /**
         * @brief 一整条批量帧载荷（**未拆分**）。
         *
         * 批量帧必须整帧交给派发器：队列上限只按整帧判定一次，拆成子消息
         * 逐条入队会出现"前几条进队、最后一条超限"的半套消息。
         */
        [[nodiscard]] virtual bool OnBatch(ClientId client_id, std::vector<uint8_t> &&batch_payload) = 0;
    };

    /// @brief 每连接协议状态的不透明句柄（内容由协议层定义）。
    class IFrameState
    {
    public:
        virtual ~IFrameState() = default;
    };

    /// @brief 客户端侧消费结果（与 `ReadLoopResult` 的判定对齐）。
    struct ClientConsumeOutcome
    {
        /// @brief 本轮是否解析出过完整逻辑消息（空消息也算）。
        bool got_message = false;
        /// @brief 是否遇到协议错误；true 时 error 给出原因。
        bool failed = false;
        std::string error;
        /// @brief 按到达顺序列出的每条逻辑消息（批量帧的子消息逐条列出）。
        std::vector<std::vector<uint8_t>> messages;
    };

    /**
     * @brief 把"读缓冲里的字节"变成"逻辑消息"的唯一入口。
     *
     * 实现方：`tyke/protocol/frame_consumer.h`（`ServerFrameConsumer` /
     * `ClientFrameConsumer`）。传输层只认这个接口。
     */
    class IFrameConsumer
    {
    public:
        virtual ~IFrameConsumer() = default;

        /// @brief 为一条新连接创建协议私有状态（分片重组等）。
        [[nodiscard]] virtual std::unique_ptr<IFrameState> NewConnection() = 0;

        /**
         * @brief 服务端：处理读缓冲里所有完整帧，把逻辑消息交给 `dispatch`。
         *
         * @param state 该连接的协议状态（`NewConnection()` 创建）
         * @param client_id 连接标识（仅用于日志）
         * @param raw_buffer 读缓冲；已消费前缀在返回前被摘除，半帧保留
         * @param dispatch 逻辑消息出口
         * @return true 处理完毕；false 协议错误或投递失败（调用方应关连接）
         */
        [[nodiscard]] virtual bool ConsumeServer(IFrameState &state, ClientId client_id,
                                                 std::vector<uint8_t> &raw_buffer,
                                                 IMessageDispatch &dispatch) = 0;

        /**
         * @brief 客户端：处理读缓冲里所有完整帧，逻辑消息**追加**进 `out`。
         *
         * 追加而不是覆盖：调用方可能在一次读里拿到多条逻辑消息，由它决定
         * 何时回调、回调后何时清空（与既有 ReadLoop 语义一致）。
         */
        [[nodiscard]] virtual ClientConsumeOutcome ConsumeClient(IFrameState &state,
                                                                 std::vector<uint8_t> &raw_buffer,
                                                                 std::vector<uint8_t> &out) = 0;
    };
} // namespace tyke
