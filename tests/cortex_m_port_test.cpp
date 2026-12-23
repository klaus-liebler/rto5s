// SPDX-License-Identifier: MIT
//
// The computations of the Cortex-M ports' stack protection: the MPU stack guard of the ARMv7-M ports
// (cm4/stack_guard.hpp), its place in the kernel (Thread::stack_limit), and the fault record
// (cortex_m/fault_record.hpp). The mechanisms themselves: apps/selftest/cortex_m_faults.cpp.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "kernel_fixture.hpp"
#include "rtos/port/cm4/stack_guard.hpp"
#include "rtos/port/cm7/mpu.hpp"
#include "rtos/port/cortex_m/fault_record.hpp"

namespace {

namespace cm = rtos::port::cortex_m;
namespace fault = cm::fault;
using rtos::port::cm4::StackGuard;
using test::TestConfig;

TEST(StackGuard, LiesInTheStackAboveItsAlignedStart) {
    // an aligned stack: the guard is its first 32 bytes
    static_assert(StackGuard::stack_limit(0x2000'0000) == 0x2000'0020);
    // otherwise the first aligned address at or above the bottom: never below the stack
    static_assert(StackGuard::stack_limit(0x2000'0008) == 0x2000'0040);
    static_assert(StackGuard::stack_limit(0x2000'0018) == 0x2000'0040);
    for (std::uintptr_t bottom = 0x2400'8000; bottom < 0x2400'8040; bottom += 8) {
        const auto limit = StackGuard::stack_limit(bottom);
        EXPECT_EQ(limit % 32, 0u);
        EXPECT_GE(limit - StackGuard::bytes, bottom);
        EXPECT_LE(limit - bottom, StackGuard::max_stack_bytes);
    }
}

TEST(StackGuard, RegionRegisters) {
    // RBAR: the address of the guard, VALID (bit 4) and the region number
    static_assert(StackGuard::rbar(7, 0x2000'0040) == (0x2000'0020 | 0x10 | 7));
    static_assert(StackGuard::rbar(15, 0x2400'8020) == (0x2400'8000 | 0x10 | 15));
    // RASR: XN, AP 101 (privileged read-only), TEX 001 C 1 B 1 S 0 (write-back, write allocate), 32 bytes, on
    static_assert(StackGuard::rasr == ((1u << 28) | (5u << 24) | (1u << 19) | (1u << 17) | (1u << 16) | (4u << 1) | 1u));
    static_assert(StackGuard::bytes == fault::guard_bytes);
}

/// The kernel on a port with a guard: the thread's limit is the end of the guard.
struct GuardedPort : MockPort {
    static constexpr std::uintptr_t stack_limit(std::uintptr_t bottom) noexcept { return StackGuard::stack_limit(bottom); }
};
static_assert(rtos::CpuPort<GuardedPort> && rtos::StackGuardingPort<GuardedPort>);
static_assert(!rtos::StackGuardingPort<MockPort>);

template <class Port>
struct Threads {
    rtos::Kernel<Port, TestConfig> kernel;
    typename rtos::Kernel<Port, TestConfig>::Thread thread;
    alignas(32) std::array<std::byte, 512> stack{};

    Threads() {
        MockPort::reset();
        kernel.create_thread(thread, {.name = "t", .entry = [](void*) {}, .stack = stack, .priority = 3});
        kernel.prepare_start();
    }
};

TEST(StackGuard, KernelLimitIsTheEndOfTheGuard) {
    Threads<GuardedPort> guarded;
    EXPECT_EQ(guarded.thread.stack_limit, reinterpret_cast<std::uintptr_t>(guarded.stack.data()) + 32);
    Threads<MockPort> plain;
    EXPECT_EQ(plain.thread.stack_limit, reinterpret_cast<std::uintptr_t>(plain.stack.data()));
}

TEST(StackGuardDeathTest, SavedStackPointerInTheGuardIsAnOverflow) {
    Threads<GuardedPort> t;
    (void)t.kernel.switch_context(t.stack.data() + 32);  // the last usable address
    EXPECT_DEATH((void)t.kernel.switch_context(t.stack.data() + 24), "");
}

// ---- fault record ----------------------------------------------------------------------------------

constexpr std::uint32_t thread_psp = 0xFFFF'FFFD;  // thread mode, PSP, standard frame
constexpr std::uint32_t handler_msp = 0xFFFF'FFF1;
constexpr std::array<std::uint32_t, 8> frame{0, 1, 2, 3, 12, 0x0800'1235, 0x0800'2000, 0x0100'0000};

constexpr fault::State running(std::uint32_t psp) {
    return {.msp = 0x2000'7F00, .psp = psp, .exc_return = thread_psp, .exception = 4, .msp_limit = 0x2000'7000,
            .stack_limit = 0x2000'1020, .saved_sp = 0x2000'1300, .thread = {'n', 'e', 't'}};
}

TEST(FaultRecord, SurvivesOnlyUndamaged) {
    constexpr auto words = fault::sealed(fault::describe(running(0x2000'1200), frame.data()));
    static_assert(fault::parse(words).has_value());
    EXPECT_EQ(fault::parse(words)->name(), "net");
    for (std::size_t i = 0; i < words.size(); ++i) {  // each word is covered
        for (const std::uint32_t bit : {1u, 1u << 31}) {
            auto damaged = words;
            damaged[i] ^= bit;
            EXPECT_FALSE(fault::parse(damaged)) << "word " << i;
        }
    }
    EXPECT_FALSE(fault::parse(fault::RecordWords{}));  // cleared RAM
}

TEST(FaultRecord, NameWithoutTerminator) {
    cm::FaultRecord r;
    r.thread.fill('x');
    EXPECT_EQ(r.name().size(), 16u);
    EXPECT_EQ(cm::FaultRecord{}.name(), "");
}

TEST(FaultRecord, StackPointerBeforeTheFault) {
    auto s = running(0x2000'1200);
    static_assert(fault::describe(running(0x2000'1200), frame.data()).sp == 0x2000'1220);
    const auto r = fault::describe(s, frame.data());
    EXPECT_EQ(r.pc, 0x0800'2000u);
    EXPECT_EQ(r.lr, 0x0800'1235u);
    EXPECT_TRUE(r.frame_known());
    EXPECT_FALSE(r.stack_overflow());
    EXPECT_FALSE(r.in_interrupt());

    auto realigned = frame;  // xPSR bit 9: the entry skipped a word to align the frame
    realigned[7] |= 1u << 9;
    EXPECT_EQ(fault::describe(s, realigned.data()).sp, 0x2000'1224u);
    s.exc_return = 0xFFFF'FFED;  // with FPU registers: 26 words
    EXPECT_EQ(fault::describe(s, frame.data()).sp, 0x2000'1200u + 104);
    s.exc_return = handler_msp;
    EXPECT_EQ(fault::describe(s, frame.data()).sp, 0x2000'7F20u);
    EXPECT_TRUE(fault::describe(s, frame.data()).in_interrupt());
}

TEST(FaultRecord, FrameIsNotTrustedAfterFailedStacking) {
    auto s = running(0x2000'1200);
    EXPECT_TRUE(fault::frame_usable(s));
    s.cfsr = fault::cfsr_mstkerr;
    EXPECT_FALSE(fault::frame_usable(s));
    s.cfsr = fault::cfsr_stkerr;
    EXPECT_FALSE(fault::frame_usable(s));
    // STKOF: an instruction hit the limit and the frame still found room, or the entry set SP to it
    s.cfsr = fault::cfsr_stkof;
    EXPECT_TRUE(fault::frame_usable(s));
    s.psp = s.stack_limit;
    EXPECT_FALSE(fault::frame_usable(s));
    s.exc_return = handler_msp;
    EXPECT_TRUE(fault::frame_usable(s));
    s.msp = s.msp_limit;
    EXPECT_FALSE(fault::frame_usable(s));
    // without a frame: SP as found, no PC
    const auto r = fault::describe(running(0x2000'1010), nullptr);
    EXPECT_FALSE(r.frame_known());
    EXPECT_EQ(r.pc, 0u);
    EXPECT_EQ(r.sp, 0x2000'1010u);
}

TEST(FaultRecord, WhatCountsAsStackOverflow) {
    constexpr std::uint32_t write = fault::cfsr_daccviol | fault::cfsr_mmarvalid;
    auto s = running(0x2000'1200);
    EXPECT_FALSE(fault::stack_overflowed(s));
    s.cfsr = write;
    s.mmfar = 0x2000'1000;  // the guard: 0x2000'1000 .. 0x2000'101F
    EXPECT_TRUE(fault::stack_overflowed(s));
    s.mmfar = 0x2000'101C;
    EXPECT_TRUE(fault::stack_overflowed(s));
    s.mmfar = 0x2000'0FFC;
    EXPECT_FALSE(fault::stack_overflowed(s));
    s.mmfar = 0x2000'1020;
    EXPECT_FALSE(fault::stack_overflowed(s));
    s.mmfar = 0x2000'1000;
    s.cfsr = fault::cfsr_daccviol;  // MMFAR not valid: some older address
    EXPECT_FALSE(fault::stack_overflowed(s));

    EXPECT_TRUE(fault::stack_overflowed(running(0x2000'0F00)));  // SP below the limit: jumped over the guard
    s = running(0x2000'1200);
    s.saved_sp = 0x2000'1010;  // the kernel's check at the switch
    EXPECT_TRUE(fault::stack_overflowed(s));
    s = running(0x2000'1200);
    s.cfsr = fault::cfsr_stkof;  // ARMv8-M
    EXPECT_TRUE(fault::stack_overflowed(s));
    // before the first thread there is no limit to compare with
    EXPECT_FALSE(fault::stack_overflowed({.msp = 0x2000'7F00, .exc_return = 0xFFFF'FFF9, .exception = 3}));
}

TEST(FaultRecord, WhichStackOverflowed) {
    auto s = running(0x2000'1200);
    s.cfsr = fault::cfsr_stkof;
    EXPECT_FALSE(fault::describe(s, nullptr).interrupt_stack());  // PSPLIM
    s.exc_return = handler_msp;
    EXPECT_TRUE(fault::describe(s, nullptr).interrupt_stack());  // MSPLIM
    s.cfsr = 0;
    s.saved_sp = 0x2000'1010;  // the kernel's check runs in PendSV: the thread's stack
    EXPECT_TRUE(fault::describe(s, nullptr).stack_overflow());
    EXPECT_FALSE(fault::describe(s, nullptr).interrupt_stack());
}

TEST(FaultRecord, AddressesOnlyWhenTheProcessorKnowsThem) {
    cm::FaultRecord r{.mmfar = 0, .bfar = 0x6000'0000};
    EXPECT_FALSE(r.memory_address());
    EXPECT_FALSE(r.bus_address());
    r.cfsr = fault::cfsr_mmarvalid | fault::cfsr_bfarvalid;
    EXPECT_EQ(r.memory_address(), 0u);  // a null pointer is an address
    EXPECT_EQ(r.bus_address(), 0x6000'0000u);
}

}  // namespace
