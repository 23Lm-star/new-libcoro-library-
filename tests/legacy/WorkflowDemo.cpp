#include <coro/Common.hpp>
#include <coro/coro.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iostream>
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

}

int main() {
    using namespace coro;

    std::cout << "========== Workflow Integration Demo ==========" << std::endl;

    Event serverReady;
    Event reportEvent;
    Event lateEvent;

    Channel<std::string> incomingOrders(8);
    Channel<std::string> processedOrders(8);

    std::atomic<int> acceptedOrders{0};
    std::atomic<int> finishedOrders{0};
    std::atomic<int> firstReportWakeups{0};
    std::atomic<int> finalReportWakeups{0};
    std::atomic<bool> timeoutObserved{false};
    std::atomic<bool> socketClosedObserved{false};
    std::atomic<bool> workerThreadOk{false};
    std::atomic<bool> processorDone{false};
    std::atomic<bool> serverListening{false};
    std::atomic<bool> firstResultReady{false};

    auto worker = std::thread([&]() {
        coro::main();
        int workerValue = 0;
        coro::start([&]() {
            workerValue += 3;
            coro::yield();
            workerValue += 4;
        });
        coro::run();
        workerThreadOk = (workerValue == 7);
        coro::cleanupHub();
    });

    auto reporterA = start([&]() {
        reportEvent.wait([&]() {
            return firstResultReady.load();
        });
        ++firstReportWakeups;
        reportEvent.wait([&]() {
            return processorDone.load();
        });
        ++finalReportWakeups;
    });

    auto reporterB = start([&]() {
        reportEvent.wait([&]() {
            return processorDone.load();
        });
        ++finalReportWakeups;
    });

    auto timeoutWatcher = start([&]() {
        bool signaled = lateEvent.timedWaitFor(Time::millisec(40));
        timeoutObserved = !signaled;
    });

    auto server = start([&]() {
        auto listener = std::make_shared<Socket>();
        listener->setsockopt(SOL_SOCKET, SO_REUSEADDR, 1);
        listener->bind(SocketAddr("127.0.0.1", 9393));
        listener->listen(4);
        serverListening = true;
        serverReady.notifyAll();

        auto conn = listener->accept();
        char buf[128] = {0};
        std::string pending;

        while (true) {
            ssize_t bytes = 0;
            try {
                bytes = conn->readWithTimeout(buf, sizeof(buf), Time::millisec(200));
            } catch (SocketTimeoutException const&) {
                break;
            } catch (SocketCloseException const&) {
                socketClosedObserved = true;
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
                    incomingOrders.close();
                    conn->close();
                    listener->close();
                    return;
                }

                ++acceptedOrders;
                incomingOrders.send(line);
            }
        }

        incomingOrders.close();
        conn->close();
        listener->close();
    });

    auto client = start([&]() {
        serverReady.wait([&]() {
            return serverListening.load();
        });

        auto conn = std::make_shared<Socket>();
        conn->connect(SocketAddr("127.0.0.1", 9393));

        auto sendAt = Time::now() + Time::millisec(20);
        sleep_until(sendAt);
        conn->writeWithTimeout("ORDER:1001\n", 11, Time::millisec(100));
        coro::yield();

        sleep(Time::millisec(20));
        conn->writeWithTimeout("ORDER:1002\n", 11, Time::millisec(100));

        sleep(Time::millisec(20));
        conn->writeWithTimeout("END\n", 4, Time::millisec(100));
        conn->close();
    });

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
                        sleep(Time::millisec(15));
                        paymentReady = true;
                        paymentEvent.notifyAll();
                    });

                    auto inventory = start([&, order]() {
                        sleep(Time::millisec(order == "ORDER:1001" ? 10 : 25));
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

                    int score = recursiveChecksum(8);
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
        int firstPhaseReports = 0;

        try {
            while (true) {
                std::string result = processedOrders.recv();
                std::cout << "[Workflow] Result: " << result << std::endl;
                ++finishedOrders;

                if (firstPhaseReports == 0) {
                    firstResultReady = true;
                    reportEvent.notifyOne();
                    ++firstPhaseReports;
                }
            }
        } catch (ChannelClosedException const&) {
        }

        while (!processorDone.load()) {
            sleep(Time::millisec(5));
        }
    });

    run();

    worker.join();

    assert(acceptedOrders.load() == 2);
    assert(finishedOrders.load() == 2);
    assert(firstReportWakeups.load() == 1);
    assert(finalReportWakeups.load() == 2);
    assert(timeoutObserved.load());
    assert(workerThreadOk.load());

    std::cout << "[Workflow] acceptedOrders = " << acceptedOrders.load() << std::endl;
    std::cout << "[Workflow] finishedOrders = " << finishedOrders.load() << std::endl;
    std::cout << "[Workflow] timeoutObserved = " << std::boolalpha << timeoutObserved.load() << std::endl;
    std::cout << "[Workflow] workerThreadOk = " << std::boolalpha << workerThreadOk.load() << std::endl;
    std::cout << "[Workflow] socketClosedObserved = " << std::boolalpha << socketClosedObserved.load() << std::endl;
    std::cout << "Workflow integration demo passed" << std::endl;

    return 0;
}
