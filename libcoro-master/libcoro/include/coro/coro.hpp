/**
 * @file coro.hpp
 * @brief libcoro 协程库的总入口头文件
 *
 * 这里把库内所有核心模块一次性打包引入，使用者只需 #include "coro/coro.hpp"
 * 就能把协程、调度器、事件、通道、选择器、Socket、时间等组件全抱回家。
 * 下面每个子头文件各司其职，组合起来构成完整的协作式协程运行时。
 */

#include "Common.hpp"       // 跨平台公共定义、前向声明与标准库头文件汇集
#include "Channel.hpp"      // 协程间通信的通道（带缓冲队列，类似 Go 的 chan）
#include "Coroutine.hpp"    // 协程对象本身：栈、状态机、上下文切换接口
#include "Error.hpp"        // 系统错误封装，把 errno/GetLastError 包成可读消息
#include "Event.hpp"        // 事件同步原语：notifyOne/notifyAll/wait
#include "Hub.hpp"          // 调度器（Hub）：管理就绪队列、定时器、IO 多路复用
#include "Selector.hpp"     // 多路事件选择器：同时等待多个 Event（类似 select）
#include "Socket.hpp"       // 协程化的 TCP Socket，阻塞式 API 但不阻塞线程

#include "Time.hpp"         // 时间表示与高精度计时工具
