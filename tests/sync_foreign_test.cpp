// SPDX-License-Identifier: MIT
//
// Host tests for the kernel objects foreign code needs (the ESP32-S3 Wi-Fi blobs' OS adapter):
// recursive mutex, event group, queue of run-time-sized items. Fixture: kernel_fixture.hpp.
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "kernel_fixture.hpp"
#include "rtos/sync/byte_queue.hpp"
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

// ---------------------------------------------------------------------------
// ByteQueue
// ---------------------------------------------------------------------------

struct Item {
    std::uint32_t a;
    std::uint8_t b;
};

class ByteQueueTest : public KernelTest {
protected:
    std::array<std::byte, 3 * sizeof(Item)> storage{};
    rtos::ByteQueue<Kernel> queue{k, storage, 3, sizeof(Item)};
};

TEST_F(ByteQueueTest, FifoAndSendToFront) {
    create(a, 5);
    start();
    const Item i1{1, 10}, i2{2, 20}, i3{3, 30};
    EXPECT_TRUE(queue.send(&i1, rtos::no_wait));
    EXPECT_TRUE(queue.send(&i2, rtos::no_wait));
    EXPECT_TRUE(queue.send(&i3, rtos::no_wait, /*front=*/true));
    EXPECT_FALSE(queue.send(&i1, rtos::no_wait));  // full
    EXPECT_EQ(queue.size(), 3u);
    Item out{};
    ASSERT_TRUE(queue.receive(&out, rtos::no_wait));
    EXPECT_EQ(out.a, 3u);
    ASSERT_TRUE(queue.receive(&out, rtos::no_wait));
    EXPECT_EQ(out.a, 1u);
    ASSERT_TRUE(queue.receive(&out, rtos::no_wait));
    EXPECT_EQ(out.b, 20u);
    EXPECT_FALSE(queue.receive(&out, rtos::no_wait));
}

TEST_F(ByteQueueTest, SenderHandsItemToBlockedReceiver) {
    create(a, 5);
    create(b, 10);
    start();
    Item out{};
    EXPECT_FALSE(queue.receive_begin(&out, rtos::wait_forever).has_value());
    run_pendsv();
    ASSERT_EQ(k.current(), &b.tcb);
    const Item i{7, 70};
    EXPECT_TRUE(queue.send(&i, rtos::no_wait));
    run_pendsv();
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(k.wait_end().result, WaitResult::Ok);
    EXPECT_EQ(out.a, 7u);
    EXPECT_EQ(queue.size(), 0u);
}

TEST_F(ByteQueueTest, ReceiverMovesBlockedSendersItemIntoTheRing) {
    create(a, 5);
    create(b, 10);
    start();
    const Item i1{1, 0}, i2{2, 0}, i3{3, 0}, i4{4, 0};
    ASSERT_TRUE(queue.send(&i1, rtos::no_wait));
    ASSERT_TRUE(queue.send(&i2, rtos::no_wait));
    ASSERT_TRUE(queue.send(&i3, rtos::no_wait));
    rtos::ByteQueue<Kernel>::Pending p{&i4, false};
    EXPECT_FALSE(queue.send_begin(p, rtos::wait_forever).has_value());  // full: a blocks
    run_pendsv();
    ASSERT_EQ(k.current(), &b.tcb);
    Item out{};
    ASSERT_TRUE(queue.receive(&out, rtos::no_wait));
    EXPECT_EQ(out.a, 1u);
    EXPECT_EQ(queue.size(), 3u);  // i4 moved in
    for (std::uint32_t expect : {2u, 3u, 4u}) {
        ASSERT_TRUE(queue.receive(&out, rtos::no_wait));
        EXPECT_EQ(out.a, expect);
    }
    run_pendsv();
    ASSERT_EQ(k.current(), &a.tcb);
    EXPECT_EQ(k.wait_end().result, WaitResult::Ok);
}

TEST_F(ByteQueueTest, IsrSendAndReceive) {
    create(a, 5);
    start();
    const Item i{9, 90};
    Item out{};
    {
        IsrScope isr;
        EXPECT_TRUE(queue.try_send_from_isr(&i));
        EXPECT_TRUE(queue.try_receive_from_isr(&out));
        EXPECT_FALSE(queue.try_receive_from_isr(&out));
    }
    EXPECT_EQ(out.b, 90u);
}

}  // namespace
