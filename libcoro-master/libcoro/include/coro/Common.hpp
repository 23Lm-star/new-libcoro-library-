/**
 * @file Common.hpp
 * @brief libcoro 的跨平台公共头文件
 *
 * 这里是整个协程库的“地基”，干三件事：
 *   1. 按目标平台引入系统头文件（Windows 的 winsock2/windows，OS X 的 kqueue 系列，
 *      Linux 的 epoll 系列），并把平台差异抹平（比如 SHUT_RD/SHUT_RW/SHUT_WR 宏、
 *      CORO_INVALID_SOCKET 等）。
 *   2. 汇集标准库头文件（容器、智能指针、线程、互斥锁等），供全库共用。
 *   3. 声明库内的核心前向声明、WaitOutcome 枚举，以及 Ptr/WeakPtr 别名。
 */

#ifndef CORO_COMMON_HPP
#define CORO_COMMON_HPP

// ====== Windows 平台：引入 Winsock2 与 Windows API，并做命名适配 ======
#ifdef _WIN32
#define VC_EXTRALEAN
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#undef ERROR                               // 避免与库内可能的 ERROR 宏冲突
#undef Ptr                                 // 避免与下方 Ptr 模板别名冲突
#define ssize_t SSIZE_T                    // 让 Unix 风格的 ssize_t 在 Windows 下可用
#define SHUT_RD SD_RECEIVE                 // 关闭读取方向 → Windows 的 SD_RECEIVE
#define SHUT_RW SD_BOTH                    // 关闭读写双向 → SD_BOTH
#define SHUT_WR SD_SEND                    // 关闭写入方向 → SD_SEND
#define CORO_INVALID_SOCKET INVALID_SOCKET // 无效 socket 句柄值
#endif

// ====== Apple 平台（OS X / iOS）：引入 kqueue、socket 等 BSD 系统头 ======
#ifdef __APPLE__
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/event.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#endif

// ====== Linux 平台：引入 epoll、socket 等 Linux 系统头 ======
#ifdef __linux__
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#define CORO_INVALID_SOCKET -1             // Linux 下无效 socket 句柄值为 -1
#endif

// ====== 标准库头文件汇集（全库共用）======
#include <iostream>
#include <memory>
#include <functional>
#include <cstdint>
#include <unordered_set>
#include <set>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <algorithm>
#include <deque>
#include <exception>
#include <queue>
#include <stdexcept>
#include <utility>
#include <vector>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <map>

#ifndef CORO_STACK_SIZE
#define CORO_STACK_SIZE 262144             // 单个协程默认栈大小：256KB
#endif

namespace coro {
class Coroutine;                           // 前向声明：协程
template <typename T>
class Channel;                             // 前向声明：通道（模板）
class Event;                               // 前向声明：事件
class Hub;                                 // 前向声明：调度器
class Selector;                            // 前向声明：选择器
class Socket;                              // 前向声明：套接字

// 协程等待某事件后的“结局”类型：
//   Pending  - 还在等待中，尚未被唤醒
//   Event    - 被事件（notify）唤醒
//   Timeout  - 被定时器超时唤醒
enum class WaitOutcome { Pending, Event, Timeout };

template <typename T>
using Ptr = std::shared_ptr<T>;            // 统一用 Ptr 表示 shared_ptr

template <typename T>
using WeakPtr = std::weak_ptr<T>;          // 统一用 WeakPtr 表示 weak_ptr

}

#endif
