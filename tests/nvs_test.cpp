// SPDX-License-Identifier: EUPL-1.2
//
// Settings in flash (rtos/storage/nvs.hpp): types and defaults, areas that fill up, and power loss at
// every flash operation - afterwards the old or the new value is there. Program units of
// the STM32H5 and H7; small areas, so that they fill up quickly.
#include "rtos/storage/nvs.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>

#include "nor_flash.hpp"

namespace {

using namespace rtos::storage;
using test::Nor;

enum class Color : std::uint8_t { Red, Green };
struct Address {
    std::uint32_t ip;
    std::uint16_t port;
    std::uint16_t flags;
    friend bool operator==(const Address&, const Address&) = default;
};
struct Padded {
    std::uint8_t a;
    std::uint32_t b;
};
static_assert(!NvsValue<Padded> && !NvsValue<const char*> && NvsValue<Address>);

constexpr NvsKey<std::uint16_t> port{"mqtt.port", 1883};
constexpr NvsKey<std::int16_t> port_signed{"mqtt.port", -1};
constexpr NvsKey<std::uint32_t> port_wide{"mqtt.port", 7};
constexpr NvsKey<std::string_view> host{"mqtt.host", "none"};
constexpr NvsKey<bool> enabled{"mqtt.enabled", true};
constexpr NvsKey<float> gain{"pid.gain", 0.5f};
constexpr NvsKey<Color> color{"led.color", Color::Green};
constexpr NvsKey<Address> address{"net.address"};
constexpr NvsKey<std::uint32_t> counter{"test.counter"};

template <class F>
class NvsTest : public testing::Test {
protected:
    F flash;
    Nvs<F> nvs{flash};
    std::array<char, 600> text{};

    void SetUp() override { nvs.mount(); }
    void TearDown() override { EXPECT_EQ(flash.double_programs, 0); }
    /// What a restart finds.
    template <class T>
    T stored(const NvsKey<T>& key) {
        Nvs<F> again{flash};
        again.mount();
        return again.get(key);
    }
};
using Geometries = testing::Types<Nor<8192, 2, 16>, Nor<8192, 4, 16>, Nor<16384, 2, 32>>;
TYPED_TEST_SUITE(NvsTest, Geometries);

TYPED_TEST(NvsTest, DefaultsUntilSomethingIsStored) {
    auto& nvs = this->nvs;
    EXPECT_EQ(nvs.get(port), 1883);
    EXPECT_EQ(nvs.get(host, this->text), "none");
    EXPECT_EQ(nvs.get(address), Address{});
    EXPECT_EQ(nvs.erase(port), NvsStatus::Ok);
    EXPECT_EQ(this->flash.ops, 0);
}

TYPED_TEST(NvsTest, EveryTypeSurvivesARestart) {
    auto& nvs = this->nvs;
    const std::string long_text(500, 'x');
    EXPECT_EQ(nvs.set(port, 8883), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(enabled, false), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(gain, -1.25f), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(color, Color::Red), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(address, {1, 2, 3}), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(host, long_text), NvsStatus::Ok);
    Nvs again{this->flash};
    again.mount();
    EXPECT_EQ(again.get(port), 8883);
    EXPECT_EQ(again.get(enabled), false);
    EXPECT_EQ(again.get(gain), -1.25f);
    EXPECT_EQ(again.get(color), Color::Red);
    EXPECT_EQ(again.get(address), (Address{1, 2, 3}));
    EXPECT_EQ(again.get(host, this->text), long_text);
    EXPECT_EQ(again.get(host, std::span(this->text).first(499)), "none");
    EXPECT_EQ(again.set(host, ""), NvsStatus::Ok);
    EXPECT_EQ(again.get(host, this->text), "");
}

TYPED_TEST(NvsTest, AnotherTypeIsNotThere) {
    EXPECT_EQ(this->nvs.set(port, 5), NvsStatus::Ok);
    EXPECT_EQ(this->nvs.get(port_signed), -1);
    EXPECT_EQ(this->nvs.get(port_wide), 7u);
    EXPECT_EQ(this->nvs.set(port_wide, 5), NvsStatus::Ok);  // replaces it
    EXPECT_EQ(this->nvs.get(port), 1883);
}

TYPED_TEST(NvsTest, AnUnchangedValueIsNotWritten) {
    EXPECT_EQ(this->nvs.set(port, 5), NvsStatus::Ok);
    const long before = this->flash.ops;
    EXPECT_EQ(this->nvs.set(port, 5), NvsStatus::Ok);
    EXPECT_EQ(this->flash.ops, before);
}

TYPED_TEST(NvsTest, Erase) {
    auto& nvs = this->nvs;
    EXPECT_EQ(nvs.set(port, 5), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(host, "a"), NvsStatus::Ok);
    EXPECT_EQ(nvs.set(gain, 2), NvsStatus::Ok);
    EXPECT_EQ(nvs.erase(port), NvsStatus::Ok);
    EXPECT_EQ(this->stored(port), 1883);
    EXPECT_EQ(nvs.set(port, 6), NvsStatus::Ok);
    EXPECT_EQ(nvs.erase_namespace("mqt"), NvsStatus::Ok);  // another namespace
    EXPECT_EQ(nvs.get(port), 6);
    EXPECT_EQ(nvs.erase_namespace("mqtt"), NvsStatus::Ok);
    std::map<std::string, std::size_t> left;
    nvs.for_each([&](std::string_view name, std::size_t size) { left.emplace(name, size); });
    EXPECT_EQ(left, (std::map<std::string, std::size_t>{{"pid.gain", 4}}));
}

TYPED_TEST(NvsTest, ManyWritesMoveBetweenTheAreas) {
    EXPECT_EQ(this->nvs.set(host, "stays"), NvsStatus::Ok);
    for (std::uint32_t i = 1; i <= 3'000; ++i) {
        ASSERT_EQ(this->nvs.set(counter, i), NvsStatus::Ok);
    }
    EXPECT_EQ(this->stored(counter), 3'000u);
    EXPECT_EQ(this->nvs.get(host, this->text), "stays");
    EXPECT_GT(this->flash.erases[0], 0);
    EXPECT_LE(this->flash.erases[0], 25);
}

// Every power loss leaves the old or the new value, all other settings, and a store that works on.
TYPED_TEST(NvsTest, PowerLossAtEveryOperation) {
    using F = TypeParam;
    EXPECT_EQ(this->nvs.set(host, "a text of more than one unit, 40 bytes"), NvsStatus::Ok);
    const auto run = [&](std::uint32_t last, long ops_left) {
        F flash = this->flash;
        Nvs<F> nvs{flash};
        nvs.mount();
        flash.ops_left = ops_left;
        const bool done = nvs.set(counter, last + 1) == NvsStatus::Ok;
        flash.ops_left = -1;
        Nvs<F> again{flash};
        again.mount();
        const std::uint32_t value = again.get(counter);
        EXPECT_TRUE(value == last + 1 || (!done && value == last)) << value << " after " << ops_left;
        EXPECT_EQ(again.get(host, this->text), "a text of more than one unit, 40 bytes");
        EXPECT_EQ(again.set(counter, last + 2), NvsStatus::Ok);
        Nvs<F> third{flash};
        third.mount();
        EXPECT_EQ(third.get(counter), last + 2);
        EXPECT_EQ(flash.double_programs, 0);
        return done;
    };
    // an append
    for (long n = 0; !run(0, n); ++n) {
        ASSERT_LT(n, 100);
    }
    // a move to the other area: the first write that erases
    std::uint32_t i = 0;
    for (F before = this->flash;; before = this->flash) {
        const int erases = this->flash.total_erases();
        ASSERT_EQ(this->nvs.set(counter, ++i), NvsStatus::Ok);
        if (this->flash.total_erases() != erases) {
            this->flash = before;
            break;
        }
    }
    for (long n = 0; !run(i - 1, n); ++n) {
        ASSERT_LT(n, 100);
    }
}

TYPED_TEST(NvsTest, FullKeepsWhatIsThere) {
    static constexpr std::array<NvsKey<std::string_view>, 4> keys{{{"a.a"}, {"a.b"}, {"a.c"}, {"a.d"}}};
    const std::string big(std::min<std::size_t>(Nvs<TypeParam>::area_bytes / 3, 60'000), 'x');
    EXPECT_EQ(this->nvs.set(port, 5), NvsStatus::Ok);
    std::size_t stored = 0;
    while (stored < keys.size() && this->nvs.set(keys[stored], big) == NvsStatus::Ok) {
        ++stored;
    }
    EXPECT_EQ(stored, 2u);
    EXPECT_EQ(this->nvs.get(port), 5);
    EXPECT_EQ(this->nvs.set(keys[0], big + "y"), NvsStatus::Ok);  // replacing needs no extra room
    EXPECT_EQ(this->nvs.erase(keys[0]), NvsStatus::Ok);
    EXPECT_EQ(this->nvs.set(keys[2], big), NvsStatus::Ok);
    EXPECT_EQ(this->stored(port), 5);
}

TYPED_TEST(NvsTest, ForeignContentIsAnEmptyStore) {
    std::ranges::fill(this->flash.cells, std::uint8_t{0xA5});
    std::fill(this->flash.programmed.begin(), this->flash.programmed.end(), true);
    this->nvs.mount();
    EXPECT_EQ(this->nvs.get(port), 1883);
    EXPECT_EQ(this->nvs.set(port, 5), NvsStatus::Ok);
    EXPECT_EQ(this->stored(port), 5);
}

}  // namespace
