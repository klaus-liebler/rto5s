// SPDX-License-Identifier: EUPL-1.2
//
// Host tests for the kernel objects foreign code needs (the ESP32-S3 Wi-Fi blobs' OS adapter):
// recursive mutex, event group (its one queue is a MessageQueue). Fixture: kernel_fixture.hpp.
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "kernel_fixture.hpp"
#include "rtos/sync/event_group.hpp"
#include "rtos/sync/recursive_mutex.hpp"

namespace {

using namespace test;
using rtos::ThreadState;
using rtos::WaitResult;

// ---------------------------------------------------------------------------
// RecursiveMutex
// ---------------------------------------------------------------------------

class RecursiveMutexTest : public KernelTest {
protected:
    rtos::RecursiveMutex<Kernel> mutex{k};
};

TEST_F(RecursiveMutexTest, OwnerLocksAgainAndUnlocksAsOften) {
    create(a, 5);
    start();
    EXPECT_TRUE(mutex.try_lock());
    EXPECT_TRUE(mutex.try_lock());
    EXPECT_TRUE(mutex.owned_by_current());
    EXPECT_TRUE(mutex.unlock());
    EXPECT_TRUE(mutex.owned_by_current());
    EXPECT_TRUE(mutex.unlock());
    EXPECT_FALSE(mutex.owned_by_current());
    EXPECT_FALSE(mutex.unlock());  // not the owner
}

TEST_F(RecursiveMutexTest, LastUnlockHandsItToTheFirstWaiter) {
    create(a, 5);
    create(b, 10);
    start();
    ASSERT_TRUE(mutex.try_lock());
    ASSERT_TRUE(mutex.try_lock());
    k.sleep(5);  // on the mock the switch happens at run_pendsv(): b runs and blocks on the mutex
    run_pendsv();
    ASSERT_EQ(k.current(), &b.tcb);
    EXPECT_FALSE(mutex.try_lock());
    EXPECT_FALSE(mutex.lock_begin(rtos::wait_forever).has_value());  // b blocks
    run_pendsv();
    tick(5);
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_TRUE(mutex.unlock());
    EXPECT_EQ(b.tcb.state, ThreadState::Waiting);  // still held once
    EXPECT_TRUE(mutex.unlock());                   // handed to b
    EXPECT_EQ(b.tcb.state, ThreadState::Ready);
    EXPECT_FALSE(mutex.owned_by_current());
    EXPECT_FALSE(mutex.try_lock());  // b owns it
}

TEST_F(RecursiveMutexTest, LockTimesOut) {
    create(a, 5);
    create(b, 10);
    start();
    k.sleep(2);
    run_pendsv();
    ASSERT_EQ(k.current(), &b.tcb);
    ASSERT_TRUE(mutex.try_lock());  // b owns it
    tick(2);
    ASSERT_EQ(k.current(), &a.tcb);
    (void)mutex.lock_begin(3);
    run_pendsv();
    tick(3);
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(k.wait_end().result, WaitResult::Timeout);
}

// ---------------------------------------------------------------------------
// EventGroup
// ---------------------------------------------------------------------------

class EventGroupTest : public KernelTest {
protected:
    rtos::EventGroup<Kernel> events{k};
};

TEST_F(EventGroupTest, WaitReturnsAtOnceWhenTheBitsAreSet) {
    create(a, 5);
    start();
    events.set(0b0110);
    EXPECT_EQ(events.wait(0b0010, false, false, rtos::no_wait), 0b0110u);
    EXPECT_EQ(events.wait(0b0011, true, false, rtos::no_wait), 0b0110u);  // not all: current bits
    EXPECT_EQ(events.wait(0b0110, true, true, rtos::no_wait), 0b0110u);   // all: cleared on exit
    EXPECT_EQ(events.bits(), 0u);
}

TEST_F(EventGroupTest, SetWakesEveryWaiterWhoseConditionHolds) {
    create(a, 5);
    create(b, 6);
    create(c, 20);
    start();
    rtos::EventGroup<Kernel>::Request ra{.bits = 0b0011, .all = true, .clear_on_exit = true};
    EXPECT_FALSE(events.wait_begin(ra, rtos::wait_forever).has_value());  // a: all of 0b11
    run_pendsv();
    ASSERT_EQ(k.current(), &b.tcb);
    rtos::EventGroup<Kernel>::Request rb{.bits = 0b0001, .all = false, .clear_on_exit = false};
    EXPECT_FALSE(events.wait_begin(rb, rtos::wait_forever).has_value());  // b: any of 0b01
    run_pendsv();
    ASSERT_EQ(k.current(), &c.tcb);

    EXPECT_EQ(events.set(0b0001), 0b0001u);  // b only
    EXPECT_EQ(a.tcb.state, ThreadState::Waiting);
    EXPECT_EQ(b.tcb.state, ThreadState::Ready);
    EXPECT_EQ(rb.result, 0b0001u);

    EXPECT_EQ(events.set(0b0010), 0u);  // a, clears 0b11 after the wake
    EXPECT_EQ(a.tcb.state, ThreadState::Ready);
    EXPECT_EQ(ra.result, 0b0011u);
    run_pendsv();
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(k.wait_end().result, WaitResult::Ok);
}

TEST_F(EventGroupTest, WaitTimesOutWithTheCurrentBits) {
    create(a, 5);
    create(b, 10);
    start();
    rtos::EventGroup<Kernel>::Request r{.bits = 0b0100, .all = false, .clear_on_exit = false};
    (void)events.wait_begin(r, 2);
    run_pendsv();
    EXPECT_EQ(events.set(0b0001), 0b0001u);
    tick(2);
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(k.wait_end().result, WaitResult::Timeout);
}

TEST_F(EventGroupTest, SetFromIsrWakesTheWaiter) {
    create(a, 5);
    create(b, 10);
    start();
    rtos::EventGroup<Kernel>::Request r{.bits = 0b1000, .all = false, .clear_on_exit = true};
    (void)events.wait_begin(r, rtos::wait_forever);
    run_pendsv();
    {
        IsrScope isr;
        EXPECT_EQ(events.set_from_isr(0b1000), 0u);
    }
    run_pendsv();
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(r.result, 0b1000u);
}

}  // namespace
