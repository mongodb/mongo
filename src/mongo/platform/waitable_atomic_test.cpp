// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/platform/waitable_atomic.h"

#include "mongo/logv2/log.h"
#include "mongo/platform/random.h"
#include "mongo/platform/source_location.h"
#include "mongo/unittest/barrier.h"
#include "mongo/unittest/join_thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#include <boost/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {
using unittest::JoinThread;

// Any waits with a timeout or deadline that expect to be woken by another thread should wait at
// least this long. This doesn't apply if the timeout is expected to expire, or if it is never
// expected to wait at all.
constexpr auto kTimeoutForRacyWait = Seconds(1);

/**
 * Runs a thread that, after `delay`, stores `value` into `waitable` and wakes waiters (with
 * `notifyOne` where the type supports it, otherwise `notifyAll`). The constructor returns only
 * once the thread is running. Joins on destruction.
 */
template <typename W, typename T>
class ModifierThread {
public:
    ModifierThread(W& waitable, T value, Milliseconds delay)
        : _thread([this, &waitable, value, delay] {
              _started.countDownAndWait();
              sleepFor(delay);
              waitable.store(value);
              if constexpr (requires { waitable.notifyOne(); }) {
                  waitable.notifyOne();
              } else {
                  waitable.notifyAll();
              }
          }) {
        // Don't return until the thread is running, so `delay` is measured from a live thread
        // rather than including thread-creation latency.
        _started.countDownAndWait();
    }

    void join() {
        _thread.join();
    }

private:
    unittest::Barrier _started{2};  // Outlives the thread's use of it, since _thread joins first.
    JoinThread _thread;             // Last, so it is joined before the other members are destroyed.
};

TEST(AtomicWaitableTests, WaitUntilValueChangedForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(10);
    ModifierThread modifierThread(sharedData, 42, Milliseconds(20));

    sharedData.wait(10);
    ASSERT_EQUALS(sharedData.load(), 42);
}

TEST(AtomicWaitableTests, WaitWithDeadlineForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(10);
    ModifierThread modifierThread(sharedData, 42, Milliseconds(10));

    ASSERT_EQUALS(sharedData.waitUntil(10, Date_t::now() + kTimeoutForRacyWait), 42);
}

TEST(AtomicWaitableTests, WaitWithDeadlineAfterValueChangedForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(42);
    ASSERT_EQUALS(sharedData.waitUntil(42, Date_t::now()), boost::none);
    ASSERT_EQUALS(sharedData.waitUntil(10, Date_t::now() + Milliseconds(10)), 42);
}

TEST(AtomicWaitableTests, WaitWithTimeoutForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(10);
    ModifierThread modifierThread(sharedData, 42, Milliseconds(10));

    ASSERT_EQUALS(sharedData.waitFor(10, kTimeoutForRacyWait), 42);
}

TEST(AtomicWaitableTests, WaitWithTimeoutAfterValueChangedForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(42);
    ASSERT_EQUALS(sharedData.waitFor(42, Nanoseconds(1)), boost::none);
    ASSERT_EQUALS(sharedData.waitFor(10, Milliseconds(10)), 42);
}

TEST(AtomicWaitableTests, WaitWithDifferentValueForAtomicInt) {
    BasicWaitableAtomic<int> sharedData(10);
    ASSERT_EQUALS(sharedData.wait(42), 10);
    ASSERT_EQUALS(sharedData.waitUntil(42, Date_t::now() + Milliseconds(1)), 10);
    ASSERT_EQUALS(sharedData.waitFor(42, Milliseconds(1)), 10);
}

TEST(AtomicWaitableTests, WaitWithTimeInPastForInt) {
    BasicWaitableAtomic<int> val(0);
    ASSERT_EQUALS(val.waitUntil(0, Date_t::now() - Milliseconds(10)), boost::none);
    ASSERT_EQUALS(val.waitFor(0, -Milliseconds(10)), boost::none);

    // Now is sort of in the past. Testing specially to make sure edge case of 0 is handled well.
    ASSERT_EQUALS(val.waitUntil(0, Date_t::now()), boost::none);
    ASSERT_EQUALS(val.waitFor(0, Milliseconds(0)), boost::none);
}

TEST(AtomicWaitableTests, WaitUntilValueChangedForAtomicBool) {
    WaitableAtomic<bool> flag(false);
    ModifierThread modifierThread(flag, true, Milliseconds(20));

    flag.wait(false);
    ASSERT_TRUE(flag.load());
}

TEST(AtomicWaitableTests, WaitWithDeadlineForAtomicBool) {
    WaitableAtomic<bool> flag(false);
    flag.store(false);
    ModifierThread modifierThread(flag, true, Milliseconds(10));

    ASSERT_TRUE(flag.waitUntil(false, Date_t::now() + kTimeoutForRacyWait));
}
TEST(AtomicWaitableTests, WaitWithTimeoutForAtomicBool) {
    WaitableAtomic<bool> flag(false);
    ASSERT_EQUALS(flag.waitFor(false, Milliseconds(10)), boost::none);
}

TEST(AtomicWaitableTests, WaitWithDifferentValueForAtomicBool) {
    WaitableAtomic<bool> flag(true);
    ASSERT(flag.wait(false));
    ASSERT(flag.waitUntil(false, Date_t::now() + Milliseconds(1)));
    ASSERT(flag.waitFor(false, Milliseconds(1)));
}

TEST(AtomicWaitableTests, WaitWithTimeInPastForBool) {
    WaitableAtomic<bool> flag(false);
    ASSERT_EQUALS(flag.waitUntil(false, Date_t::now() - Milliseconds(10)), boost::none);
    ASSERT_EQUALS(flag.waitFor(false, -Milliseconds(10)), boost::none);

    // Now is sort of in the past. Testing specially to make sure edge case of 0 is handled well.
    ASSERT_EQUALS(flag.waitUntil(0, Date_t::now()), boost::none);
    ASSERT_EQUALS(flag.waitFor(0, Milliseconds(0)), boost::none);
}

TEST(AtomicWaitableTests, WaitUntilChangedFor64Bit) {
    WaitableAtomic<uint64_t> uval(0);
    ModifierThread modifierThread(uval, uint64_t{1}, Milliseconds(10));
    JoinThread t1([&]() { uval.wait(0); });
    modifierThread.join();
    ASSERT_EQUALS(uval.load(), 1);
}

TEST(AtomicWaitableTests, FloatEdgeCases) {
    WaitableAtomic<float> atomic(0.0);
    ASSERT(!atomic.waitFor(-0.0, Nanoseconds(1)));  // 0.0 == -0.0

    atomic.wait(std::numeric_limits<float>::quiet_NaN());  // qNaN != 0.0 is false

    atomic.store(std::numeric_limits<float>::quiet_NaN());
    atomic.wait(std::numeric_limits<float>::quiet_NaN());      // qNaN == qNaN is false
    atomic.wait(std::numeric_limits<float>::signaling_NaN());  // qNaN == sNaN is false
}

TEST(AtomicWaitableTests, TestActiveWaiters) {
    auto atomic = WaitableAtomic<bool>(false);
    ASSERT(!hasWaiters_forTest(atomic));

    atomic.notifyAll();
    ASSERT(!hasWaiters_forTest(atomic));

    // Can't clear waiters flag on timeout because we don't know if we were the only waiter.
    atomic.waitFor(false, Nanoseconds(1));
    ASSERT(hasWaiters_forTest(atomic));

    atomic.notifyAll();
    ASSERT(!hasWaiters_forTest(atomic));
}

template <typename TypeToTest>
void tryToInduceRaces() {
    auto keepGoing = Atomic<bool>(true);
    auto atomic = TypeToTest(false);
    auto waitingForNot = WaitableAtomic<int>();

    auto t2 = JoinThread([&] {
        auto prng = PseudoRandom(0);
        volatile auto spinner = uint32_t(0);  // NOLINT: don't want compiler to optimize out
        for (auto next = true; keepGoing.load(); next = !next) {
            const auto mainThreadWaitingForNot = waitingForNot.load();
            atomic.store(next);
            atomic.notifyAll();

            // Now wait a random small amount to induce races.
            for (int spins = prng.nextInt32(100); spins--;) {
                spinner = spinner + prng.nextUInt32();
            }

            // 1% of the time, if the other thread is waiting for our notification,
            // don't do anything else until they have been notified. This is an attempt
            // to detect bugs which could cause missed notifications.
            if (mainThreadWaitingForNot == !next && prng.nextInt32(100) == 0) {
                LOGV2_DEBUG(8179701, 1, "Spinning thread waiting");
                while (!waitingForNot.waitFor(!next, Seconds(1))) {
                    LOGV2(8179700, "Spinning thread waited 1 second. Probable bug?");
                    if (!keepGoing.load())
                        return;
                }
            }
        }
    });

    ON_BLOCK_EXIT([&] {
        keepGoing.store(false);
        waitingForNot.store(2);  // 2 will never be passed to waitingForNot.wait()
        waitingForNot.notifyAll();
    });

    auto runs = 100'000;  // About 100ms in opt builds.
    auto last = false;
    while (runs--) {
        auto next = atomic.waitFor(last, Seconds(10));
        ASSERT(!!next) << "Main thread waiting more than 10 seconds is probably a bug";
        ASSERT_NE(!!last, !!*next);  // MSVC doesn't like bool != int, so boolify both.
        last = *next;
        waitingForNot.store(last);
        waitingForNot.notifyAll();
    }
}

TEST(AtomicWaitableTests, TryToInduceRaces_BasicWaitableAtomic) {
    tryToInduceRaces<BasicWaitableAtomic<int>>();
}
TEST(AtomicWaitableTests, TryToInduceRaces_WaitableAtomic) {
    tryToInduceRaces<WaitableAtomic<bool>>();
}

TEST(AtomicWaitableNotifyOneTest, NotifyOneOnlyWakesOneThread) {
    // We don't guarantee this in part because it is impossible to distinguish from spurious wakeup
    // and races. But it should generally be the case that notifyOne only wakes one thread. This
    // test is mostly to ensure that we are passing the right flags to the OS. It uses sleeps
    // because it isn't possible to reliably wait for threads to reach the blocking point or know
    // when all accidentally woken threads would have woken. Since it has some risk of failing,
    // retry a bit. If this can pass, even if it takes a few tries, then we are very likely passing
    // the right flags to the OS.
    static constexpr int numAttempts = 10;
    static constexpr size_t numThreads = 10;
    static constexpr Milliseconds initialPause{100};
    static constexpr Milliseconds notifyWakeTimeout{100};
    static constexpr Milliseconds pollPeriod{1};

    for (int attempt = 0; attempt < numAttempts; ++attempt) {
        struct FailedAttempt : std::logic_error {
            FailedAttempt() : std::logic_error{""} {}
        };
        try {
            Atomic<int> wakes(0);

            BasicWaitableAtomic<int> stop{0};

            std::vector<JoinThread> threads;
            ScopeGuard unblockStragglers = [&] {
                stop.store(1);
                stop.notifyAll();
            };

            unittest::Barrier allThreadsStarted{numThreads + 1};
            for (auto i = numThreads; i--;) {
                threads.emplace_back([&] {
                    allThreadsStarted.countDownAndWait();
                    stop.wait(0);
                    wakes.fetchAndAdd(1);
                });
            }
            allThreadsStarted.countDownAndWait();
            sleepFor(initialPause);  // Let all threads enter wait.

            stop.store(1);

            // Polls until `wakes != from` or `notifyWakeTimeout` passes, whichever happens first.
            // After that, if the `wakes` value is anything other than `to`, throws
            // `FailedAttempt`.
            auto expectTransition =
                [&](int from, int to, SourceLocation loc = MONGO_SOURCE_LOCATION()) {
                    Milliseconds napTotal{0};
                    int w;

                    for (;;) {
                        if ((w = wakes.load()) != from || napTotal >= notifyWakeTimeout)
                            break;
                        sleepFor(pollPeriod);
                        napTotal += pollPeriod;
                    }

                    if (w != to) {
                        LOGV2_ERROR(8179702,
                                    "Unexpected wakes",
                                    "from"_attr = from,
                                    "to"_attr = to,
                                    "wakes"_attr = w,
                                    "loc"_attr = loc);
                        throw FailedAttempt{};
                    }
                };

            int sent = 0;
            expectTransition(sent, sent);
            for (auto&& _ : threads) {
                stop.notifyOne();
                ++sent;
                expectTransition(sent - 1, sent);
            }
            expectTransition(sent, sent);
            return;
        } catch (const FailedAttempt&) {
        }
    }
    FAIL("Out of retries.");
}

}  // namespace
}  // namespace mongo
