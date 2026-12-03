#include <coro/Common.hpp>
#include <coro/coro.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>

namespace {

constexpr short kStressPort = 18421;
constexpr int kGoodClients = 8;
constexpr int kOrdersPerClient = 24;
constexpr int kBadClients = 12;
constexpr int kClientWriters = 4;
constexpr int kClientReaders = 4;
constexpr int kExpectedOrders = kGoodClients * kOrdersPerClient;
constexpr int kExpectedConnections = kGoodClients + kBadClients;

std::mutex gLogMutex;

void log(std::string const& message) {
    std::lock_guard<std::mutex> lock(gLogMutex);
    std::cout << "[SocketStress] " << message << std::endl;
}

struct Metrics {
    std::atomic<int> acceptTimeouts{0};
    std::atomic<int> accepted{0};
    std::atomic<int> handlersDone{0};
    std::atomic<int> ordersReceived{0};
    std::atomic<int> acksReceived{0};
    std::atomic<int> malformedClosed{0};
    std::atomic<int> oversizeRejected{0};
    std::atomic<int> partialTimedOut{0};
    std::atomic<int> clientFailures{0};
};

void check(bool condition, char const* message) {
    if (!condition) {
        std::cerr << "[SocketStress] assertion failed: " << message << std::endl;
        assert(condition);
    }
}

coro::SocketAddr stressAddr() {
    return coro::SocketAddr("127.0.0.1", kStressPort);
}

std::shared_ptr<coro::Socket> makeListener() {
    log("creating listener");
    auto listener = std::make_shared<coro::Socket>();
    listener->setsockopt(SOL_SOCKET, SO_REUSEADDR, 1);
    listener->bind(stressAddr());
    listener->listen(64);
    log("listener ready on 127.0.0.1:" + std::to_string(kStressPort));
    return listener;
}

std::string makeOrder(int clientId, int orderId) {
    std::ostringstream out;
    out << "ORDER:" << clientId << ":" << orderId << ":";
    for (int i = 0; i < 256; ++i) {
        out << char('a' + ((clientId + orderId + i) % 26));
    }
    return out.str();
}

bool parseOrder(std::string const& message, int& clientId, int& orderId) {
    if (message.find("ORDER:") != 0) {
        return false;
    }
    size_t p1 = message.find(':', 6);
    if (p1 == std::string::npos) {
        return false;
    }
    size_t p2 = message.find(':', p1 + 1);
    if (p2 == std::string::npos) {
        return false;
    }
    clientId = std::stoi(message.substr(6, p1 - 6));
    orderId = std::stoi(message.substr(p1 + 1, p2 - p1 - 1));
    return clientId >= 0 && clientId < kGoodClients &&
           orderId >= 0 && orderId < kOrdersPerClient;
}

void runServer(std::shared_ptr<coro::Socket> listener, Metrics& metrics,
               std::set<std::string>& uniqueOrders, std::mutex& uniqueMutex) {
    log("server accept loop started");
    int accepted = 0;
    while (accepted < kExpectedConnections) {
        try {
            auto socket = listener->acceptWithTimeout(coro::Time::millisec(5));
            ++accepted;
            metrics.accepted.fetch_add(1);
            log("accepted connection " + std::to_string(accepted) + "/" +
                std::to_string(kExpectedConnections));

            coro::start([socket, &metrics, &uniqueOrders, &uniqueMutex]() {
                int messagesOnConnection = 0;
                try {
                    while (true) {
                        auto message = socket->readMessageWithTimeout(
                            coro::Time::millisec(80),
                            coro::Time::millisec(250),
                            16 * 1024);

                        int clientId = -1;
                        int orderId = -1;
                        if (!parseOrder(message, clientId, orderId)) {
                            metrics.malformedClosed.fetch_add(1);
                            break;
                        }

                        std::string key = std::to_string(clientId) + ":" + std::to_string(orderId);
                        {
                            std::lock_guard<std::mutex> lock(uniqueMutex);
                            check(uniqueOrders.insert(key).second, "duplicate order detected");
                        }
                        ++messagesOnConnection;
                        metrics.ordersReceived.fetch_add(1);

                        socket->writeMessageWithTimeout("ACK:" + key,
                                                        coro::Time::millisec(300));
                    }
                } catch (coro::SocketTimeoutException const&) {
                    if (messagesOnConnection == 0) {
                        metrics.partialTimedOut.fetch_add(1);
                    }
                } catch (std::runtime_error const& ex) {
                    if (std::string(ex.what()) == "socket message too large") {
                        metrics.oversizeRejected.fetch_add(1);
                    } else {
                        metrics.malformedClosed.fetch_add(1);
                    }
                } catch (coro::SocketCloseException const&) {
                    if (messagesOnConnection == 0) {
                        metrics.malformedClosed.fetch_add(1);
                    }
                } catch (...) {
                    metrics.malformedClosed.fetch_add(1);
                }
                socket->close();
                metrics.handlersDone.fetch_add(1);
                if (metrics.handlersDone.load() % 4 == 0) {
                    log("handlers done=" + std::to_string(metrics.handlersDone.load()));
                }
            });
        } catch (coro::SocketTimeoutException const&) {
            metrics.acceptTimeouts.fetch_add(1);
            if (metrics.acceptTimeouts.load() <= 5 ||
                metrics.acceptTimeouts.load() % 50 == 0) {
                log("accept timeout count=" + std::to_string(metrics.acceptTimeouts.load()));
            }
        } catch (coro::SocketCloseException const&) {
            log("server listener closed during accept");
            break;
        } catch (std::exception const& ex) {
            log(std::string("server accept exception: ") + ex.what());
            throw;
        }
    }
    listener->close();
    log("server accept loop finished");
}

void runGoodClient(int clientId, Metrics& metrics) {
    try {
        coro::main();
        coro::hub();
        std::this_thread::sleep_for(std::chrono::milliseconds(50 + clientId));
        log("good client " + std::to_string(clientId) + " starting");
        coro::start([clientId, &metrics]() {
            auto socket = std::make_shared<coro::Socket>();
            socket->connectWithTimeout(stressAddr(), coro::Time::millisec(1000));

            std::set<std::string> expected;
            std::set<std::string> received;
            std::mutex receivedMutex;

            for (int orderId = 0; orderId < kOrdersPerClient; ++orderId) {
                expected.insert(std::to_string(clientId) + ":" + std::to_string(orderId));
            }

            for (int writer = 0; writer < kClientWriters; ++writer) {
                coro::start([socket, clientId, writer]() {
                    for (int orderId = writer; orderId < kOrdersPerClient;
                         orderId += kClientWriters) {
                        socket->writeMessage(makeOrder(clientId, orderId));
                        if ((orderId % 8) == 0) {
                            coro::yield();
                        }
                    }
                });
            }

            for (int reader = 0; reader < kClientReaders; ++reader) {
                int readCount = kOrdersPerClient / kClientReaders;
                if (reader < (kOrdersPerClient % kClientReaders)) {
                    ++readCount;
                }
                coro::start([socket, &metrics, &received, &receivedMutex, readCount]() {
                    for (int i = 0; i < readCount; ++i) {
                        auto ack = socket->readMessageWithTimeout(
                            coro::Time::millisec(1000),
                            coro::Time::millisec(3000),
                            1024);
                        check(ack.find("ACK:") == 0, "bad ack frame");
                        {
                            std::lock_guard<std::mutex> lock(receivedMutex);
                            received.insert(ack.substr(4));
                        }
                        metrics.acksReceived.fetch_add(1);
                    }
                });
            }

            auto deadline = coro::Time::now() + coro::Time::sec(5);
            while (true) {
                {
                    std::lock_guard<std::mutex> lock(receivedMutex);
                    if (received.size() == expected.size()) {
                        break;
                    }
                }
                check(coro::Time::now() < deadline, "client ack wait deadline exceeded");
                coro::sleep(coro::Time::millisec(5));
            }
            socket->close();
            {
                std::lock_guard<std::mutex> lock(receivedMutex);
                check(received == expected, "client did not receive every ack");
            }
            log("good client " + std::to_string(clientId) + " completed");
        });
        coro::run();
    } catch (std::exception const& ex) {
        log("good client " + std::to_string(clientId) + " exception: " + ex.what());
        metrics.clientFailures.fetch_add(1);
    } catch (...) {
        log("good client " + std::to_string(clientId) + " unknown exception");
        metrics.clientFailures.fetch_add(1);
    }
}

void runPartialClient(int id, Metrics& metrics) {
    try {
        coro::main();
        coro::hub();
        std::this_thread::sleep_for(std::chrono::milliseconds(50 + id));
        log("partial client " + std::to_string(id) + " starting");
        coro::start([id]() {
            auto socket = std::make_shared<coro::Socket>();
            socket->connectWithTimeout(stressAddr(), coro::Time::millisec(1000));
            uint32_t len = htonl(2048 + uint32_t(id));
            socket->writeAll(reinterpret_cast<char const*>(&len), sizeof(len));
            socket->writeAll("partial", 7);
            coro::sleep(coro::Time::sec(3));
            socket->close();
        });
        coro::run();
        log("partial client " + std::to_string(id) + " completed");
    } catch (std::exception const& ex) {
        log("partial client " + std::to_string(id) + " exception: " + ex.what());
        metrics.clientFailures.fetch_add(1);
    } catch (...) {
        log("partial client " + std::to_string(id) + " unknown exception");
        metrics.clientFailures.fetch_add(1);
    }
}

void runOversizeClient(Metrics& metrics) {
    try {
        coro::main();
        coro::hub();
        std::this_thread::sleep_for(std::chrono::milliseconds(55));
        log("oversize client starting");
        coro::start([]() {
            auto socket = std::make_shared<coro::Socket>();
            socket->connectWithTimeout(stressAddr(), coro::Time::millisec(1000));
            uint32_t len = htonl(128 * 1024);
            socket->writeAll(reinterpret_cast<char const*>(&len), sizeof(len));
            coro::sleep(coro::Time::millisec(20));
            socket->close();
        });
        coro::run();
        log("oversize client completed");
    } catch (std::exception const& ex) {
        log(std::string("oversize client exception: ") + ex.what());
        metrics.clientFailures.fetch_add(1);
    } catch (...) {
        log("oversize client unknown exception");
        metrics.clientFailures.fetch_add(1);
    }
}

void runMalformedClient(int id, Metrics& metrics) {
    try {
        coro::main();
        coro::hub();
        std::this_thread::sleep_for(std::chrono::milliseconds(60 + id));
        log("malformed client " + std::to_string(id) + " starting");
        coro::start([id]() {
            auto socket = std::make_shared<coro::Socket>();
            socket->connectWithTimeout(stressAddr(), coro::Time::millisec(1000));
            socket->writeMessage("BAD:" + std::to_string(id));
            socket->close();
        });
        coro::run();
        log("malformed client " + std::to_string(id) + " completed");
    } catch (std::exception const& ex) {
        log("malformed client " + std::to_string(id) + " exception: " + ex.what());
        metrics.clientFailures.fetch_add(1);
    } catch (...) {
        log("malformed client " + std::to_string(id) + " unknown exception");
        metrics.clientFailures.fetch_add(1);
    }
}

void runStress() {
    coro::main();
    coro::hub();
    log("runStress entered");
    log("config goodClients=" + std::to_string(kGoodClients) +
        " ordersPerClient=" + std::to_string(kOrdersPerClient) +
        " badClients=" + std::to_string(kBadClients) +
        " clientWriters=" + std::to_string(kClientWriters) +
        " clientReaders=" + std::to_string(kClientReaders));
    Metrics metrics;
    std::set<std::string> uniqueOrders;
    std::mutex uniqueMutex;
    auto listener = makeListener();

    log("scheduling server coroutine");
    coro::start([listener, &metrics, &uniqueOrders, &uniqueMutex]() {
        runServer(listener, metrics, uniqueOrders, uniqueMutex);
    });

    std::vector<std::thread> clients;
    log("spawning client threads");
    for (int i = 0; i < kGoodClients; ++i) {
        clients.emplace_back([i, &metrics]() {
            runGoodClient(i, metrics);
        });
    }
    for (int i = 0; i < 4; ++i) {
        clients.emplace_back([i, &metrics]() {
            runPartialClient(i, metrics);
        });
    }
    for (int i = 0; i < 4; ++i) {
        clients.emplace_back([&metrics]() {
            runOversizeClient(metrics);
        });
    }
    for (int i = 0; i < 4; ++i) {
        clients.emplace_back([i, &metrics]() {
            runMalformedClient(i, metrics);
        });
    }

    log("starting main event loop");
    auto started = std::chrono::steady_clock::now();
    coro::run();
    log("main event loop returned");
    for (auto& client : clients) {
        client.join();
    }
    log("all client threads joined");
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    std::cout << "[SocketStress] elapsedMs=" << elapsed.count() << std::endl;
    std::cout << "[SocketStress] accepted=" << metrics.accepted.load()
              << " acceptTimeouts=" << metrics.acceptTimeouts.load()
              << " handlersDone=" << metrics.handlersDone.load() << std::endl;
    std::cout << "[SocketStress] ordersReceived=" << metrics.ordersReceived.load()
              << " acksReceived=" << metrics.acksReceived.load()
              << " uniqueOrders=" << uniqueOrders.size() << std::endl;
    std::cout << "[SocketStress] partialTimedOut=" << metrics.partialTimedOut.load()
              << " oversizeRejected=" << metrics.oversizeRejected.load()
              << " malformedClosed=" << metrics.malformedClosed.load()
              << " clientFailures=" << metrics.clientFailures.load() << std::endl;

    check(metrics.acceptTimeouts.load() > 0, "acceptWithTimeout did not timeout under load");
    check(metrics.accepted.load() == kExpectedConnections, "not all clients were accepted");
    check(metrics.handlersDone.load() == kExpectedConnections, "not all handlers completed");
    check(metrics.ordersReceived.load() == kExpectedOrders, "missing normal orders");
    check(metrics.acksReceived.load() == kExpectedOrders, "missing acks");
    check(int(uniqueOrders.size()) == kExpectedOrders, "unique order count mismatch");
    check(metrics.partialTimedOut.load() >= 4, "partial clients did not timeout");
    check(metrics.oversizeRejected.load() >= 4, "oversize clients were not rejected");
    check(metrics.malformedClosed.load() >= 4, "malformed clients were not closed");
    check(metrics.clientFailures.load() == 0, "client thread failure");
}

}

int main() {
    std::cout << "========== Socket Stress Business Test ==========" << std::endl;
    try {
        runStress();
        std::cout << "[SocketStress] All stress checks passed" << std::endl;
    } catch (std::exception const& ex) {
        std::cerr << "[SocketStress] fatal exception: " << ex.what() << std::endl;
        return 1;
    } catch (...) {
        std::cerr << "[SocketStress] fatal unknown exception" << std::endl;
        return 1;
    }
    return 0;
}
