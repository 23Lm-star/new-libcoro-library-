/**
 * @file Protocol.hpp
 * @brief 基准测试固定长度回显协议。
 *
 * 每条消息固定 msgSize 字节，头部含序号、客户端发送时间戳与魔数。
 * 服务端原样回显整条消息，客户端在收到回显后计算 RTT。
 * 不引入长度前缀：固定长度让服务端/客户端都能用一次 WSARecv 收完整条消息，
 * 把每请求成本压到最接近裸 socket。
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>

namespace bench {

static constexpr uint64_t kMagic = 0x314C4556454C4D42ULL; // "BMLEVEL1"
static constexpr uint32_t kHeaderSize = 32;
static constexpr uint32_t kMinMsgSize = 64;
static constexpr uint32_t kMaxMsgSize = 65536;

struct MsgHeader {
    uint64_t magic;
    uint64_t seq;
    uint64_t sendTsNs;
    uint64_t check;   // seq ^ sendTsNs，用于检出串包/错位
};
static_assert(sizeof(MsgHeader) == kHeaderSize, "header layout");

inline void fillMessage(char* buf, uint32_t size, uint64_t seq, uint64_t tsNs) {
    MsgHeader h{kMagic, seq, tsNs, seq ^ tsNs};
    std::memcpy(buf, &h, sizeof(h));
    // 剩余载荷写入与 seq 相关的固定模式，避免全零缓冲被内核压缩/缓存友好度失真
    uint8_t pattern = static_cast<uint8_t>(seq);
    std::memset(buf + sizeof(h), pattern, size - sizeof(h));
}

inline bool parseMessage(const char* buf, uint32_t size, MsgHeader& out) {
    if (size < sizeof(MsgHeader)) return false;
    std::memcpy(&out, buf, sizeof(out));
    return out.magic == kMagic && out.check == (out.seq ^ out.sendTsNs);
}

inline uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace bench
