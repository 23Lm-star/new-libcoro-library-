#include <coro/Common.hpp>
#include <coro/coro.hpp>

#include <atomic>
#include <cassert>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int recursiveChecksum(int n) {
    if (n <= 1) {
        return 1;
    }
    return n + recursiveChecksum(n - 1);
}

std::string makeOrderId(int clientId, int orderIndex) {
    return "ORDER:C" + std::to_string(clientId) + "-" + std::to_string(orderIndex);
}

int parsePositiveArg(char* value, char const* name) {
    int parsed = std::stoi(value);
    if (parsed <= 0) {
        throw std::invalid_argument(std::string(name) + " must be > 0");
    }
    return parsed;
}

}

int main(int argc, char* argv[]) {
    using namespace coro;

    int clientCount = 4;
    int ordersPerClient = 12;
    int workerThreads = 2;

    if (argc >= 2) {
        clientCount = parsePositiveArg(argv[1], "clientCount");
    }
    if (argc >= 3) {
        ordersPerClient = parsePositiveArg(argv[2], "ordersPerClient");
    }
    if (argc >= 4) {
        workerThreads = parsePositiveArg(argv[3], "workerThreads");
    }

    std::cout << "========== Workflow Load Demo ==========" << std::endl;
    std::cout << "[LoadDemo] clientCount = " << clientCount
              << ", ordersPerClient = " << ordersPerClient
              << ", workerThreads = " << workerThreads << std::endl;

    const int totalOrders = clientCount * ordersPerClient;

    Event serverReady;
    Event reportEvent;
    Event idleEvent;

    Channel<std::string> incomingOrders(16);
    Channel<std::string> processedOrders(16);

    std::atomic<bool> serverListening{false};
    std::atomic<bool> allClientsFinished{false};
    std::atomic<bool> processorDone{false};
    std::atomic<bool> timeoutObserved{false};
    std::atomic<int> acceptedOrders{0};
    std::atomic<int> finishedOrders{0};
    std::atomic<int> firstWaveWakeups{0};
    std::atomic<int> finalWaveWakeups{0};
    std::atomic<int> workerThreadPasses{0};
    std::atomic<int> clientFinishedCount{0};

    std::vector<std::thread> workers;
    for (int i = 0; i < workerThreads; ++i) {
        workers.emplace_back([&workerThreadPasses]() {
            coro::main();
            int value = 0;
            coro::start([&]() {
                value += 1;
                coro::yield();
                value += 2;
            });
            coro::run();
            if (value == 3) {
                ++workerThreadPasses;
            }
            coro::cleanupHub();
        });
    }

    auto earlyReporter = start([&]() {
        reportEvent.wait([&]() {
            return finishedOrders.load() >= clientCount;
        });
        ++firstWaveWakeups;
        reportEvent.wait([&]() {
            return processorDone.load();
        });
        ++finalWaveWakeups;
    });

    auto finalReporter = start([&]() {
        reportEvent.wait([&]() {
            return processorDone.load();
        });
        ++finalWaveWakeups;
    });

    auto timeoutWatcher = start([&]() {
        bool signaled = idleEvent.timedWaitFor(Time::millisec(60));
        timeoutObserved = !signaled;
    });

    auto server = start([&]() {
        auto listener = std::make_shared<Socket>();
        listener->setsockopt(SOL_SOCKET, SO_REUSEADDR, 1);
        listener->bind(SocketAddr("127.0.0.1", 9494));
        listener->listen(8);

        serverListening = true;
        serverReady.notifyAll();

        for (int servedClients = 0; servedClients < clientCount; ++servedClients) {
            auto conn = listener->accept();
            char buf[256] = {0};
            std::string pending;

            while (true) {
                ssize_t bytes = 0;
                try {
                    bytes = conn->readWithTimeout(buf, sizeof(buf), Time::millisec(500));
                } catch (SocketTimeoutException const&) {
                    break;
                } catch (SocketCloseException const&) {
                    break;
                }

                if (bytes <= 0) {
                    break;
                }

                pending.append(buf, buf + bytes);
                for (;;) {
                    size_t pos = pending.find('\n');
                    if (pos == std::string::npos) {
                        break;
                    }

                    std::string line = pending.substr(0, pos);
                    pending.erase(0, pos + 1);
                    if (line == "END") {
                        break;
                    }

                    ++acceptedOrders;
                    incomingOrders.send(line);
                }

                if (pending.empty() && acceptedOrders.load() >= (servedClients + 1) * ordersPerClient) {
                    break;
                }
            }

            conn->close();
        }

        incomingOrders.close();
        listener->close();
    });

    for (int clientId = 0; clientId < clientCount; ++clientId) {
        start([&, clientId]() {
            serverReady.wait([&]() {
                return serverListening.load();
            });

            auto conn = std::make_shared<Socket>();
            conn->connect(SocketAddr("127.0.0.1", 9494));

            sleep_until(Time::now() + Time::millisec(10 * (clientId + 1)));
            for (int orderIndex = 0; orderIndex < ordersPerClient; ++orderIndex) {
                std::string line = makeOrderId(clientId, orderIndex) + "\n";
                conn->writeWithTimeout(line.c_str(), line.size(), Time::millisec(150));
                if (orderIndex % 3 == 0) {
                    coro::yield();
                }
                sleep(Time::millisec(4 + clientId));
            }

            conn->writeWithTimeout("END\n", 4, Time::millisec(150));
            conn->close();

            if (++clientFinishedCount == clientCount) {
                allClientsFinished = true;
            }
        });
    }

    auto processor = start([&]() {
        std::vector<Ptr<Coroutine>> tasks;

        try {
            while (true) {
                std::string order = incomingOrders.recv();
                tasks.push_back(start([&, order]() {
                    bool paymentReady = false;
                    bool inventoryReady = false;
                    Event paymentEvent;
                    Event inventoryEvent;

                    auto payment = start([&]() {
                        sleep(Time::millisec(8));
                        paymentReady = true;
                        paymentEvent.notifyAll();
                    });

                    auto inventory = start([&]() {
                        sleep(Time::millisec(10));
                        inventoryReady = true;
                        inventoryEvent.notifyAll();
                    });

                    while (!paymentReady || !inventoryReady) {
                        Selector()
                            .on(Ptr<Event>(&paymentEvent, [](Event*) {}), [&]() {})
                            .on(Ptr<Event>(&inventoryEvent, [](Event*) {}), [&]() {});
                    }

                    payment->join();
                    inventory->join();

                    int score = recursiveChecksum(10);
                    processedOrders.send(order + ":OK:" + std::to_string(score));
                }));
            }
        } catch (ChannelClosedException const&) {
        }

        for (auto& task : tasks) {
            task->join();
        }

        processedOrders.close();
        processorDone = true;
        reportEvent.notifyAll();
    });

    auto aggregator = start([&]() {
        try {
            while (true) {
                std::string result = processedOrders.recv();
                ++finishedOrders;
                std::cout << "[LoadDemo] Result #" << finishedOrders.load() << ": " << result << std::endl;

                if (finishedOrders.load() == clientCount) {
                    reportEvent.notifyOne();
                }
            }
        } catch (ChannelClosedException const&) {
        }

        while (!processorDone.load()) {
            sleep(Time::millisec(5));
        }
    });

    run();

    for (auto& worker : workers) {
        worker.join();
    }

    assert(serverListening.load());
    assert(allClientsFinished.load());
    assert(timeoutObserved.load());
    assert(acceptedOrders.load() == totalOrders);
    assert(finishedOrders.load() == totalOrders);
    assert(firstWaveWakeups.load() == 1);
    assert(finalWaveWakeups.load() == 2);
    assert(workerThreadPasses.load() == workerThreads);

    std::cout << "[LoadDemo] acceptedOrders = " << acceptedOrders.load() << std::endl;
    std::cout << "[LoadDemo] finishedOrders = " << finishedOrders.load() << std::endl;
    std::cout << "[LoadDemo] timeoutObserved = " << std::boolalpha << timeoutObserved.load() << std::endl;
    std::cout << "[LoadDemo] workerThreadPasses = " << workerThreadPasses.load() << std::endl;
    std::cout << "Workflow load demo passed" << std::endl;

    return 0;
}
