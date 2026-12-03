/**
 * @file Channel.hpp
 * @brief 协程间通信通道 Channel 的模板实现
 *
 * Channel 是面向协程的通信管道，用法与 Go 的 chan 几乎一致：
 *   - capacity 为 0 表示无缓冲（rendezvous 握手）：send 等到值被 recv 取走才返回；
 *     trySend 仅当有接收者正等待在 recv 时成功；recv 等待值；tryRecv 仅当有在途值时成功；
 *   - capacity > 0 表示有界缓冲：send/recv 阻塞式（满/空时让出协程），
 *     trySend/tryRecv 非阻塞尝试（满/空返回 false）；
 *   - timedSend/timedRecv 带超时：超时返回 false（不消费调用方的值），
 *     通道已关闭抛 ChannelClosedException（与超时竞争时 closed 优先）；
 *   - close 唤醒全部等待的发送方与接收方：send 抛异常（在途值丢弃），
 *     recv 在排空后抛异常。
 *
 * 内部用两个 Event（canSend_/canRecv_）做同步，配合 deque 缓冲队列实现。
 * 所有阻塞操作都通过 Event::wait(cond) 循环等待条件成立，是协程级阻塞，
 * 不会阻塞底层线程。
 */

#pragma once

#include "coro/Common.hpp"
#include "coro/Event.hpp"

namespace coro {

// 通道已关闭时抛出
class ChannelClosedException : public std::runtime_error {
public:
    ChannelClosedException() : std::runtime_error("channel is closed") {}
};

template <typename T>
class Channel {
public:
    explicit Channel(size_t capacity=0) : capacity_(capacity), closed_(false), recvWaiters_(0) {}

    // 阻塞发送：
    //   capacity_==0（rendezvous）：等待在途值被取走 → 放入值并通知接收者 →
    //     阻塞至该值真正被 recv 取走才返回；若通道先关闭且值未被取走，抛异常并丢弃值。
    //   capacity_>0（有界）：缓冲满则等待空位；已关闭抛异常。
    void send(T value) {
        if (capacity_ == 0) {
            canSend_.wait([&]() { return closed_ || queue_.empty(); });
            if (closed_) {
                throw ChannelClosedException();
            }
            queue_.push_back(std::move(value));
            canRecv_.notifyOne();                // 让一个等待中的接收者取走
            canSend_.wait([&]() { return closed_ || queue_.empty(); });
            if (!queue_.empty()) {               // 已关闭且值未被取走
                throw ChannelClosedException();
            }
            return;
        }
        while (!closed_ && queue_.size() >= capacity_) {
            canSend_.wait();                     // 缓冲满：等待有接收者腾出位置
        }
        if (closed_) {
            throw ChannelClosedException();
        }
        queue_.push_back(std::move(value));
        canRecv_.notifyOne();                    // 通知等待接收的协程
    }

    // 非阻塞发送：已关闭返回 false；
    //   capacity_==0：仅当此刻有接收者正等待在 recv（recvWaiters_>0 且无在途值）时成功；
    //   capacity_>0：缓冲满返回 false。成功后入队并通知。
    bool trySend(T value) {
        if (closed_) {
            return false;
        }
        if (capacity_ == 0) {
            if (recvWaiters_ == 0 || !queue_.empty()) {
                return false;
            }
            queue_.push_back(std::move(value));
            canRecv_.notifyOne();
            return true;
        }
        if (queue_.size() >= capacity_) {
            return false;
        }
        queue_.push_back(std::move(value));
        canRecv_.notifyOne();
        return true;
    }

    // 阻塞接收：等待队列非空或已关闭，取队首元素并通知发送方
    // （无缓冲模式下，该通知正是唤醒 rendezvous 中 send 的环节）
    T recv() {
        ++recvWaiters_;
        canRecv_.wait([&]() {
            return !queue_.empty() || closed_;   // 条件：有数据 或 通道已关闭
        });
        --recvWaiters_;
        if (queue_.empty()) {
            throw ChannelClosedException();   // 已关闭且无残留数据
        }
        T value = std::move(queue_.front());
        queue_.pop_front();
        canSend_.notifyOne();                 // 通知等待发送的协程
        return value;
    }

    // 非阻塞接收：队列为空（含无缓冲且无在途值）返回 false，否则取出队首
    bool tryRecv(T& out) {
        if (queue_.empty()) {
            return false;
        }
        out = std::move(queue_.front());
        queue_.pop_front();
        canSend_.notifyOne();
        return true;
    }

    // 带超时发送：超时返回 false（不丢失 value——无缓冲模式把在途值取回）；
    //   已关闭抛 ChannelClosedException；timeout<=0 退化为非阻塞尝试。
    //   醒来后一律按 queue_/closed_ 实际状态重判，不信任唤醒来源（虚假唤醒被谓词循环吸收）。
    bool timedSend(T& value, const Time& timeout) {
        const Time deadline = Time::now() + timeout;
        if (capacity_ == 0) {
            // 阶段1：等待在途槽位空
            while (true) {
                if (closed_) {
                    throw ChannelClosedException();
                }
                if (queue_.empty()) {
                    break;
                }
                const Time remaining = deadline - Time::now();
                if (remaining.microsec() <= 0) {
                    return false;
                }
                canSend_.timedWaitFor(remaining);
            }
            // 阶段2：等待值被取走；空槽→push→notifyOne 间无挂起点，在途值必属本次调用
            queue_.push_back(std::move(value));
            canRecv_.notifyOne();
            while (true) {
                if (queue_.empty()) {
                    return true;                      // 值已被取走，成功优先于 closed/超时
                }
                if (closed_) {
                    throw ChannelClosedException();   // 已关闭且未被取走，丢弃在途值（与 send 一致）
                }
                const Time remaining = deadline - Time::now();
                if (remaining.microsec() <= 0) {
                    value = std::move(queue_.front()); // 超时：取回在途值
                    queue_.pop_front();
                    canSend_.notifyOne();              // 槽位重新空出：唤醒阶段1等待的发送方（防丢失唤醒）
                    return false;
                }
                canSend_.timedWaitFor(remaining);
            }
        }
        while (true) {
            if (closed_) {
                throw ChannelClosedException();
            }
            if (queue_.size() < capacity_) {
                break;
            }
            const Time remaining = deadline - Time::now();
            if (remaining.microsec() <= 0) {
                return false;
            }
            canSend_.timedWaitFor(remaining);
        }
        queue_.push_back(std::move(value));
        canRecv_.notifyOne();
        return true;
    }

    // 带超时接收：超时返回 false（不写 out）；数据优先于 closed（close 后仍可收缓冲残留，
    //   与 recv 的 drain 语义一致）；已关闭且队列空抛 ChannelClosedException；timeout<=0 退化为非阻塞尝试。
    bool timedRecv(T& out, const Time& timeout) {
        const Time deadline = Time::now() + timeout;
        ++recvWaiters_;
        bool taken = false;
        while (true) {
            if (!queue_.empty()) {
                out = std::move(queue_.front());
                queue_.pop_front();
                taken = true;
                break;
            }
            if (closed_) {
                break;                      // 已关闭且无残留数据：出循环后抛异常
            }
            const Time remaining = deadline - Time::now();
            if (remaining.microsec() <= 0) {
                break;                      // 超时
            }
            canRecv_.timedWaitFor(remaining);
        }
        --recvWaiters_;
        if (taken) {
            canSend_.notifyOne();           // 通知等待发送的协程（无缓冲模式即 rendezvous 握手环节）
            return true;
        }
        if (closed_) {
            throw ChannelClosedException();
        }
        return false;
    }

    // 关闭通道：通知所有阻塞的发送方与接收方（它们会检查 closed_ 决定抛异常或返回）
    void close() {
        if (closed_) {
            return;
        }
        closed_ = true;
        canSend_.notifyAll();
        canRecv_.notifyAll();
    }

    bool closed() const { return closed_; }       // 是否已关闭
    size_t size() const { return queue_.size(); } // 当前缓冲元素数
    size_t capacity() const { return capacity_; } // 缓冲容量（0 表示无缓冲）

private:
    std::deque<T> queue_;   // 缓冲队列
    size_t capacity_;       // 缓冲容量
    bool closed_;           // 是否已关闭
    Event canSend_;         // 可发送事件（缓冲未满/有接收者）
    Event canRecv_;         // 可接收事件（缓冲非空）
    int recvWaiters_;       // 正阻塞在 recv 中的接收者数量（无缓冲 trySend 判据；协程单线程调度下无需原子）
};

}
