// SPDX-License-Identifier: EUPL-1.2
//
// WebUSB over the simulated host: the descriptors a browser and Windows read (BOS with
// the WebUSB and Microsoft OS 2.0 platform capabilities, the MS OS 2.0 descriptor set
// with WinUSB and DeviceInterfaceGUIDs, also before SET_CONFIGURATION), and packets in
// both directions with their boundaries, flow control and zero-length packets.
#include <gtest/gtest.h>

#include <string_view>

#include "rtos/usb/cdc_acm.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/webusb.hpp"
#include "usb_fixture.hpp"

namespace {

using namespace usbtest;

constexpr char guid[] = "{6B1E0561-3C7A-4E2B-9B31-5A7C02DE4F1A}";
constexpr WebUsbInfo webusb_info{.interface = 0, .out_ep = 0x01, .in_ep = 0x81, .string = 4};
constexpr auto device_desc = device_descriptor({.usb_version = 0x0210});
constexpr auto config_desc = configuration_descriptor({}, webusb_function(webusb_info));
constexpr auto winusb = ms_os_20_winusb(guid);
constexpr auto bos = webusb_bos(winusb);
static_assert(config_desc.size() == 9 + 23 && config_desc[4] == 1);
static_assert(device_desc[2] == 0x10 && device_desc[3] == 0x02);  // bcdUSB 2.10: the host asks for the BOS
static_assert(winusb.size() == 162 && winusb[8] == 162 && winusb[9] == 0);  // wTotalLength
static_assert(bos[2] == bos.size() && bos[4] == 2);
static_assert(bos[5 + 24 + 24] == winusb.size() && bos[5 + 24 + 26] == vendor_request::ms_os_20);
constexpr std::string_view strings[] = {"rto5s", "FCU", "0001", "rto5s WebUSB"};

using Web = WebUsb<4, 4>;
using Dev = Device<MockController>;

Bytes utf16(std::string_view s) {
    Bytes b;
    for (char c : s) {
        b.push_back(static_cast<std::byte>(c));
        b.push_back(std::byte{0});
    }
    return b;
}
template <std::size_t N>
Bytes as_bytes(const Descriptor<N>& d) {
    Bytes b;
    for (std::uint8_t v : d) {
        b.push_back(static_cast<std::byte>(v));
    }
    return b;
}
Bytes slice(const Bytes& b, std::size_t at, std::size_t n) {
    return {b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + n)};
}

class UsbWebUsbTest : public ::testing::Test {
protected:
    MockController hw;
    Web web{webusb_info};
    std::array<Function*, 1> functions{&web};
    Dev dev{hw, {.device = device_desc, .configuration = config_desc, .strings = strings, .bos = bos, .ms_os_20 = winusb},
            functions};
    Host<Dev> host{hw, dev};

    void SetUp() override { host.enumerate(); }

    std::string received() {
        std::string out;
        while (const auto p = web.receive()) {
            out.append(reinterpret_cast<const char*>(p->data.data()), p->length);
            out += '|';
        }
        return out;
    }
    static Bytes text(std::string_view s) {
        Bytes b;
        for (char c : s) {
            b.push_back(static_cast<std::byte>(c));
        }
        return b;
    }
};

TEST_F(UsbWebUsbTest, PacketsKeepTheirBoundaries) {
    ASSERT_TRUE(host.out(0x01, text("ab")));
    ASSERT_TRUE(host.out(0x01, Bytes(64, std::byte{'x'})));
    ASSERT_TRUE(host.out(0x01, {}));  // a zero-length packet is a packet too
    EXPECT_EQ(received(), "ab|" + std::string(64, 'x') + "||");
    ASSERT_TRUE(web.send(text("one")));
    ASSERT_TRUE(web.send(Bytes(64, std::byte{'y'})));
    host.run();
    EXPECT_EQ(*host.in(0x81), text("one"));
    EXPECT_FALSE(host.in_zlp(0x81));
    EXPECT_EQ(host.in(0x81)->size(), 64u);  // a transfer of its own: no ZLP, no merging
    EXPECT_FALSE(host.in(0x81).has_value());
}

TEST_F(UsbWebUsbTest, BosNamesWebUsbAndMicrosoftOs20) {
    const auto head = host.control(0x80, request::get_descriptor, 0x0F00, 0, 5);
    ASSERT_EQ(head.data, bytes({5, 15, 57, 0, 2}));
    const auto all = host.control(0x80, request::get_descriptor, 0x0F00, 0, 57).data;
    ASSERT_EQ(all, as_bytes(bos));
    EXPECT_EQ(slice(all, 5, 4), bytes({24, 16, 5, 0}));  // platform capability
    EXPECT_EQ(slice(all, 9, 16), bytes({0x38, 0xB6, 0x08, 0x34, 0xA9, 0x09, 0xA0, 0x47, 0x8B, 0xFD, 0xA0, 0x76, 0x88,
                                        0x15, 0xB6, 0x65}));  // WebUSB {3408B638-09A9-47A0-8BFD-A0768815B665}
    EXPECT_EQ(slice(all, 25, 4), bytes({0x00, 0x01, vendor_request::webusb, 0}));  // version 1.0, no landing page
    EXPECT_EQ(slice(all, 33, 16), bytes({0xDF, 0x60, 0xDD, 0xD8, 0x89, 0x45, 0xC7, 0x4C, 0x9C, 0xD2, 0x65, 0x9D, 0x9E,
                                         0x64, 0x8A, 0x9F}));  // MS OS 2.0 {D8DD60DF-4589-4CC7-9CD2-659D9E648A9F}
}

TEST_F(UsbWebUsbTest, MicrosoftOs20SetBindsWinUsb) {
    const auto set = host.control(0xC0, vendor_request::ms_os_20, 0, vendor_request::ms_os_20_descriptor, 162).data;
    ASSERT_EQ(set.size(), 162u);
    EXPECT_EQ(slice(set, 0, 10), bytes({10, 0, 0, 0, 0x00, 0x00, 0x03, 0x06, 162, 0}));  // set header, Windows 8.1
    EXPECT_EQ(slice(set, 10, 20), bytes({20, 0, 3, 0, 'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(slice(set, 30, 8), bytes({132, 0, 4, 0, 7, 0, 42, 0}));  // registry property, REG_MULTI_SZ
    EXPECT_EQ(slice(set, 38, 42), utf16(std::string_view("DeviceInterfaceGUIDs\0", 21)));
    EXPECT_EQ(slice(set, 80, 2), bytes({80, 0}));
    EXPECT_EQ(slice(set, 82, 80), utf16(std::string(guid) + std::string(2, '\0')));
}

TEST_F(UsbWebUsbTest, WindowsAsksForTheSetBeforeConfiguration) {
    host.reset();
    host.control(0x00, request::set_address, 9, 0, 0);
    EXPECT_EQ(host.control(0x80, request::get_descriptor, 0x0F00, 0, 255).data.size(), 57u);
    EXPECT_EQ(host.control(0xC0, vendor_request::ms_os_20, 0, 7, 0xFFFF).data, as_bytes(winusb));
    EXPECT_FALSE(dev.configured());
}

TEST_F(UsbWebUsbTest, OtherDeviceRequestsStall) {
    EXPECT_TRUE(host.control(0xC0, vendor_request::ms_os_20, 0, 6, 162).stalled);  // wIndex 6: not the set
    EXPECT_TRUE(host.control(0xC0, vendor_request::webusb, 1, 2, 255).stalled);      // GET_URL: no landing page
    EXPECT_TRUE(host.control(0x40, vendor_request::ms_os_20, 0, 7, 0).stalled);      // OUT
    EXPECT_TRUE(host.control(0xA0, vendor_request::ms_os_20, 0, 7, 162).stalled);    // class, not vendor
    EXPECT_FALSE(host.control(0x80, request::get_configuration, 0, 0, 1).stalled);
}

TEST_F(UsbWebUsbTest, FullReceiveQueuePausesTheHostUntilReceive) {
    int accepted = 0;
    while (accepted < 10 && host.out(0x01, bytes({accepted}))) {
        ++accepted;
    }
    EXPECT_EQ(accepted, 4);  // four packets queued: the fifth is NAKed
    EXPECT_EQ(web.available(), 4u);
    EXPECT_EQ(web.receive()->bytes()[0], std::byte{0});
    host.run();  // service(): room again
    EXPECT_TRUE(host.out(0x01, bytes({4})));
    EXPECT_EQ(web.available(), 4u);
}

TEST_F(UsbWebUsbTest, SendQueueIsBounded) {
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(web.send(bytes({i})));
    }
    EXPECT_FALSE(web.send(bytes({4})));
    EXPECT_EQ(web.send_space(), 0u);
    host.run();
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(*host.in(0x81), bytes({i}));
    }
    EXPECT_EQ(web.send_space(), 4u);
}

TEST_F(UsbWebUsbTest, QueuedPacketsGoOutOnceConfigured) {
    host.reset();
    EXPECT_FALSE(web.configured());
    web.send(text("early"));
    host.run();
    EXPECT_FALSE(host.in(0x81).has_value());
    host.enumerate();
    EXPECT_EQ(*host.in(0x81), text("early"));
}

TEST_F(UsbWebUsbTest, UsbTwoDeviceHasNoBos) {
    MockController hw2;
    Dev plain{hw2, {device_desc, config_desc, strings}, functions};
    Host<Dev> host2{hw2, plain};
    host2.enumerate();
    EXPECT_TRUE(host2.control(0x80, request::get_descriptor, 0x0F00, 0, 5).stalled);
    EXPECT_TRUE(host2.control(0xC0, vendor_request::ms_os_20, 0, 7, 162).stalled);
}

// ---- stream endpoints: blocks of several packets on a second bulk pair ----------------------------

constexpr WebUsbInfo stream_info{.interface = 0, .out_ep = 0x01, .in_ep = 0x81, .string = 4, .stream_out_ep = 0x02,
                                 .stream_in_ep = 0x82};
constexpr auto stream_config = configuration_descriptor({}, webusb_stream_function(stream_info));
static_assert(stream_config.size() == 9 + 37 && stream_config[9 + 4] == 4);  // one interface, four endpoints
static_assert(stream_config[9 + 9 + 3 * 7 + 2] == 0x82 && stream_config[9 + 9 + 3 * 7 + 3] == 2);  // bulk IN 0x82
static_assert(stream_config[9 + 9 + 3 * 7 + 4] == 64);

class UsbWebUsbStreamTest : public ::testing::Test {
protected:
    MockController hw;
    Web web{stream_info};
    std::array<Function*, 1> functions{&web};
    Dev dev{hw, {.device = device_desc, .configuration = stream_config, .strings = strings, .bos = bos, .ms_os_20 = winusb},
            functions};
    Host<Dev> host{hw, dev};

    void SetUp() override { host.enumerate(); }
};

TEST_F(UsbWebUsbStreamTest, BlocksGoOutWholeAndAreCounted) {
    Bytes big(512);
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<std::byte>(i);
    }
    const Bytes tail(100, std::byte{7});
    ASSERT_TRUE(web.stream_send(big));
    ASSERT_TRUE(web.stream_send(tail));
    EXPECT_EQ(web.stream_in_done(), 0u);
    host.run();
    EXPECT_EQ(*host.in(0x82), big);  // one transfer of eight packets
    EXPECT_FALSE(host.in_zlp(0x82));  // a multiple of 64: the host asked for exactly this much
    EXPECT_EQ(web.stream_in_done(), 1u);
    EXPECT_EQ(*host.in(0x82), tail);
    EXPECT_EQ(web.stream_in_done(), 2u);
    EXPECT_FALSE(host.in(0x82).has_value());
    EXPECT_FALSE(host.in(0x81).has_value());  // the message endpoint stays quiet
}

TEST_F(UsbWebUsbStreamTest, MessagesAndStreamRunSideBySide) {
    const Bytes block(256, std::byte{1});
    ASSERT_TRUE(web.stream_send(block));
    ASSERT_TRUE(web.send(bytes({0xA5})));
    host.run();
    EXPECT_EQ(*host.in(0x81), bytes({0xA5}));
    EXPECT_EQ(*host.in(0x82), block);
    ASSERT_TRUE(host.out(0x01, bytes({1, 2})));
    EXPECT_EQ(web.receive()->length, 2u);
}

TEST_F(UsbWebUsbStreamTest, SendQueueIsBounded) {
    const Bytes block(64, std::byte{3});
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(web.stream_send(block));
    }
    EXPECT_FALSE(web.stream_send(block));
    EXPECT_EQ(web.stream_send_space(), 0u);
    host.run();  // one in flight: room for one more
    EXPECT_EQ(web.stream_send_space(), 1u);
}

TEST_F(UsbWebUsbStreamTest, OutTransfersFillTheQueuedBuffersInOrder) {
    std::array<std::byte, 512> a{}, b{};
    ASSERT_TRUE(web.stream_receive_into(a));
    ASSERT_TRUE(web.stream_receive_into(b));
    EXPECT_FALSE(host.out(0x02, Bytes(10)));  // armed only in the next pass of the stack
    host.run();
    ASSERT_TRUE(host.out(0x02, Bytes(300, std::byte{9})));
    ASSERT_TRUE(host.out(0x02, Bytes(512, std::byte{8})));
    EXPECT_FALSE(host.out(0x02, Bytes(1)));  // no buffer left: NAK
    const auto first = web.stream_received();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->data(), a.data());
    EXPECT_EQ(first->size(), 300u);
    EXPECT_EQ(a[299], std::byte{9});
    const auto second = web.stream_received();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->data(), b.data());
    EXPECT_EQ(second->size(), 512u);
    EXPECT_FALSE(web.stream_received().has_value());
}

TEST_F(UsbWebUsbStreamTest, BusResetHandsEverythingBack) {
    const Bytes block(128, std::byte{5});
    std::array<std::byte, 64> buf{};
    ASSERT_TRUE(web.stream_send(block));
    ASSERT_TRUE(web.stream_send(block));
    ASSERT_TRUE(web.stream_receive_into(buf));
    host.run();  // one IN block and the OUT buffer in flight
    host.reset();
    EXPECT_EQ(web.stream_in_done(), 2u);  // in flight and queued: both free again
    const auto back = web.stream_received();
    ASSERT_TRUE(back.has_value());
    EXPECT_TRUE(back->empty());
    host.enumerate();
    EXPECT_FALSE(host.in(0x82).has_value());  // nothing stale after the new configuration
}

TEST_F(UsbWebUsbTest, NoStreamWithoutStreamEndpoints) {
    std::array<std::byte, 64> buf{};
    EXPECT_FALSE(web.stream_send(buf));
    EXPECT_FALSE(web.stream_receive_into(buf));
}

// A composite device: CDC-ACM on interfaces 0/1, WebUSB on 2. The set names the function.
TEST(UsbWebUsbComposite, SetHasConfigurationAndFunctionSubsets) {
    constexpr auto set = ms_os_20_winusb(guid, 2);
    static_assert(set.size() == 178 && set[8] == 178);
    constexpr auto config = configuration_descriptor({}, cdc_acm_function({.interface = 0}),
                                                     webusb_function({.interface = 2, .out_ep = 0x03, .in_ep = 0x83}));
    static_assert(config[4] == 3);
    const Bytes b = as_bytes(set);
    EXPECT_EQ(slice(b, 10, 8), bytes({8, 0, 1, 0, 0, 0, 168, 0}));  // configuration subset: index 0, rest of the set
    EXPECT_EQ(slice(b, 18, 8), bytes({8, 0, 2, 0, 2, 0, 160, 0}));  // function subset: interface 2
    EXPECT_EQ(slice(b, 26, 152), slice(as_bytes(ms_os_20_winusb(guid)), 10, 152));
}

}  // namespace
