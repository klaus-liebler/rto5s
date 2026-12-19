// SPDX-License-Identifier: MIT
//
// Compile check of the STM32H5 chip drivers: instantiates every driver template with the
// FCU's clocks, so the compile-time configuration checks and the register code are built
// even before an application uses them. Not linked into any firmware.
#include <array>
#include <cstddef>
#include <cstdint>

#include "board/fcu.hpp"
#include "rtos/port/stm32h5/onewire.hpp"
#include "rtos/devices/can.hpp"
#include "rtos/devices/i2c_target.hpp"
#include "rtos/devices/ads1115.hpp"
#include "rtos/devices/aht2x.hpp"
#include "rtos/devices/bh1750.hpp"
#include "rtos/devices/ccs811.hpp"
#include "rtos/devices/ds18b20.hpp"
#include "rtos/devices/ds2482.hpp"
#include "rtos/devices/hdc1080.hpp"
#include "rtos/audio/rtttl.hpp"
#include "rtos/control/pid.hpp"
#include "rtos/usb_pd/fusb302.hpp"
#include "rtos/devices/hx711.hpp"
#include "rtos/devices/lsm6ds3.hpp"
#include "rtos/devices/mpu6050.hpp"
#include "rtos/devices/ms4525do.hpp"
#include "rtos/devices/nau88c22.hpp"
#include "rtos/devices/pca9555.hpp"
#include "rtos/devices/pca9685.hpp"
#include "rtos/devices/tas5805m.hpp"
#include "rtos/devices/ina226.hpp"
#include "rtos/devices/lan9253.hpp"
#include "rtos/devices/ssd1306.hpp"
#include "rtos/devices/st7789.hpp"
#include "rtos/devices/tcs34725.hpp"
#include "rtos/devices/tofsense_f.hpp"
#include "rtos/devices/vl53l0x.hpp"
#include "rtos/motion/timer_stepper.hpp"
#include "rtos/port/stm32h5/adc.hpp"
#include "rtos/port/stm32h5/cache.hpp"
#include "rtos/port/stm32h5/dts.hpp"
#include "rtos/port/stm32h5/exti.hpp"
#include "rtos/port/stm32h5/fdcan.hpp"
#include "rtos/port/stm32h5/gpdma.hpp"
#include "rtos/port/stm32h5/i2c.hpp"
#include "rtos/port/stm32h5/spi.hpp"
#include "rtos/port/stm32h5/timer.hpp"
#include "rtos/port/stm32h5/ucpd.hpp"
#include "rtos/port/stm32h5/usart.hpp"
#include "rtos/port/stm32h5/usb_device.hpp"
#include "rtos/port/stm32h5/flash_program.hpp"
#include "rtos/plc/slot_store.hpp"
#include "rtos/storage/nvs.hpp"

namespace h5 = rtos::port::stm32h5;

namespace {
constexpr h5::UartConfig single_wire{.kernel_hz = board::clocks.pclk1_hz(), .baud = 115'200, .half_duplex = true};
h5::BufferedUart<h5::UsartId::Uart5, single_wire> uart5;

using I2c4 = h5::I2cMaster<h5::I2cId::I2c4, {.kernel_hz = board::clocks.pclk3_hz(), .cpu_hz = board::sysclk_hz}>;
struct CheckWait {  // interrupt-driven I2C: a waiting policy (here without a kernel)
    static inline volatile bool done = false;
    static void reset() noexcept { done = false; }
    static bool wait(std::uint32_t) noexcept { return done; }
    static void signal() noexcept { done = true; }
};
using I2c4Irq = h5::I2cMaster<h5::I2cId::I2c4, {.kernel_hz = board::clocks.pclk3_hz(), .cpu_hz = board::sysclk_hz}, CheckWait>;
using I2c1 = h5::I2cMaster<h5::I2cId::I2c1,
                           {.kernel_hz = board::clocks.pclk1_hz(), .cpu_hz = board::sysclk_hz, .bus_hz = 400'000}>;
static_assert(rtos::devices::I2cController<I2c4> && rtos::devices::I2cController<I2c4Irq> &&
              rtos::devices::I2cController<I2c1>);
using EepromTarget = rtos::devices::EepromTarget<128, 1>;
using I2cTargetCheck = h5::I2cTarget<h5::I2cId::I2c2, {.kernel_hz = board::clocks.pclk1_hz(), .address = 0x50, .bus_hz = 400'000}, EepromTarget>;
static_assert(rtos::devices::I2cTargetDriver<I2cTargetCheck, EepromTarget>);
using Spi2 = h5::SpiMaster<h5::SpiId::Spi2, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = 1'000'000,
                                             .cpu_hz = board::sysclk_hz}>;
using Pwm = h5::Timer<h5::TimerId::Tim4, {.kernel_hz = board::clocks.timer1_hz(), .update_hz = 20'000, .min_steps = 1000}>;
using Steps = h5::Timer<h5::TimerId::Tim16, {.kernel_hz = board::clocks.timer2_hz(), .tick_hz = 1'000'000}>;
using Leds = h5::Timer<h5::TimerId::Tim15, {.kernel_hz = board::clocks.timer2_hz(), .update_hz = 800'000}>;
using Pressure = h5::Adc<h5::AdcId::Adc1, {.kernel_hz = board::clocks.hclk_hz(), .cpu_hz = board::sysclk_hz,
                                           .channel = 18, .sample = h5::AdcSample::Cycles2_5}>;
using CpuTemperature = h5::Dts<{.pclk_hz = board::clocks.pclk1_hz()}>;
using Can = h5::Fdcan<{.kernel_hz = board::pll1_q_hz, .cpu_hz = board::sysclk_hz, .bitrate = 500'000}>;
static_assert(rtos::devices::CanController<Can>);
using Wide = h5::Timer<h5::TimerId::Tim2, {.kernel_hz = board::clocks.timer1_hz(), .tick_hz = 250'000'000}>;
h5::UsbDrdFs<> usb_fs;
using LedDma = h5::DmaChannel<{.channel = 2, .request = h5::DmaRequest::Tim15Ch1,
                                .direction = h5::DmaDirection::MemoryToPeripheral, .memory_bytes = 2, .peripheral_bytes = 2}>;
std::array<std::uint16_t, 24> led_bits{};
// hardware stepper: TIM2 (32 bit) and TIM3 (16 bit), ARR fed by GPDMA
constexpr rtos::motion::SigmoidRamp step_ramp{.tick_hz = 1'000'000, .start_hz = 100, .cruise_hz = 1000, .ramp_us = 500'000};
using StepTim2 = h5::Timer<h5::TimerId::Tim2, {.kernel_hz = board::clocks.timer1_hz(), .tick_hz = 1'000'000}>;
using StepTim3 = h5::Timer<h5::TimerId::Tim3, {.kernel_hz = board::clocks.timer1_hz(), .tick_hz = 1'000'000}>;
using StepDma4 = h5::DmaChannel<{.channel = 4, .request = h5::DmaRequest::Tim2Up, .direction = h5::DmaDirection::MemoryToPeripheral,
                                 .memory_bytes = 4, .peripheral_bytes = 4}>;
using StepDma5 = h5::DmaChannel<{.channel = 5, .request = h5::DmaRequest::Tim3Up, .direction = h5::DmaDirection::MemoryToPeripheral,
                                 .memory_bytes = 2, .peripheral_bytes = 4}>;
RTOS_DMA_BUFFER rtos::motion::TimerStepper<StepTim2, 1, StepDma4, step_ramp> stepper_a;
RTOS_DMA_BUFFER rtos::motion::TimerStepper<StepTim3, 1, StepDma5, step_ramp> stepper_b;
// external chips on the chip's buses (rtos/devices)
using Supply = rtos::devices::Ina226<I2c4, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>;
using Tof = rtos::devices::Vl53l0x<I2c1>;
using TofSense = rtos::devices::TofSense<I2c4, rtos::devices::tofsense::address(1)>;
using Color = rtos::devices::Tcs34725<I2c1, {.integration_ms = 154}>;
bool scale_ready() noexcept { return !h5::gpio::read({h5::gpio::GpioPort::C, 2}); }
using Scale = rtos::devices::Hx711<Spi2, &scale_ready>;
using PdClock = h5::MicrosecondTimer<h5::TimerId::Tim5, board::clocks.timer1_hz()>;
PdClock pd_clock;
RTOS_DMA_BUFFER h5::Ucpd<{.kernel_hz = board::clocks.ucpd_hz()}> ucpd;
rtos::usb_pd::Sink<decltype(ucpd), PdClock> pd_sink{ucpd, pd_clock};

// 1-Wire on UART7: search, DS18B20s with a supply and parasite-powered
struct OneWireWait {
    static void reset() noexcept {}
    static bool wait(std::uint32_t) noexcept { return true; }
    static void signal() noexcept {}
};
RTOS_DMA_BUFFER h5::OneWireBuffer onewire_buffer;
using OneWireTxDma = h5::DmaChannel<{.channel = 6, .request = h5::DmaRequest::Uart7Tx, .direction = h5::DmaDirection::MemoryToPeripheral}>;
using OneWireRxDma = h5::DmaChannel<{.channel = 7, .request = h5::DmaRequest::Uart7Rx, .direction = h5::DmaDirection::PeripheralToMemory}>;
using OneWire = h5::OneWireUart<h5::UsartId::Uart7, {.kernel_hz = board::clocks.pclk1_hz(), .pin = {h5::gpio::GpioPort::E, 8}},
                                OneWireTxDma, OneWireRxDma, onewire_buffer, OneWireWait>;
static_assert(rtos::devices::onewire::OneWireMaster<OneWire>);
rtos::devices::Ds18b20Bus<OneWire, 4, {.parasite_power = true}> onewire_sensors;
}  // namespace

void drivers_check() noexcept {
    uart5.start();
    uart5.set_baud<1'000'000>();
    std::array<std::byte, 4> b{};
    (void)uart5.write(b);
    (void)uart5.read(b);
    uart5.on_irq();
    (void)uart5.tx_idle();

    {
        static EepromTarget eeprom;
        I2cTargetCheck::init(eeprom);
        I2cTargetCheck::on_interrupt();
        I2cTargetCheck::on_error_irq();
        I2cTargetCheck::disable();
    }
    I2c4::init();
    (void)I2c4::read_register(0x40, 0x02, b);
    (void)I2c4::write_register(0x40, 0x00, b);
    (void)I2c4::probe(0x29);
    I2c4::recover();
    I2c1::init();

    Pwm::init();
    Pwm::configure_pwm<3>();
    Pwm::configure_pwm<4>(true);
    Pwm::set_duty_permille<3>(500);
    Pwm::start();
    Steps::init();
    Steps::set_period(250);
    Steps::enable_update_irq();
    (void)Steps::take_update();
    Leds::init();
    Leds::configure_pwm<2>();
    Leds::enable_update_dma();
    Leds::configure_dma_burst(0x38, 1, 1);
    Wide::init();
    Wide::set_period(1'000'000'000);

    (void)Pressure::init();
    Pressure::start_continuous();
    (void)Pressure::read();
    Pressure::stop();
    std::uint16_t v = 0;
    (void)Pressure::convert(v);
    CpuTemperature::init();
    if (CpuTemperature::ready()) {
        CpuTemperature::start();
    }
    (void)CpuTemperature::centi_celsius();

    (void)Can::init();
    (void)Can::send({.id = 0x123, .length = 2, .data = {1, 2}});
    h5::CanFrame frame;
    (void)Can::receive(frame);
    (void)Can::status();
    (void)Can::rx_overflowed();

    h5::UsbHardware::enable_clocks();
    usb_fs.start();
    usb_fs.connect();
    usb_fs.on_irq();
    (void)usb_fs.poll();
    (void)usb_fs.open({0x81, rtos::usb::TransferType::Bulk, 64});
    (void)usb_fs.transfer(0x81, b, true);
    usb_fs.stall(0x81);
    usb_fs.clear_stall(0x81);
    usb_fs.set_address(5);
    usb_fs.close_all();

    using Line = h5::ExtiLine<{h5::gpio::GpioPort::C, 2}, h5::ExtiEdge::Falling>;
    Line::init();
    Line::enable();
    (void)Line::take();
    Line::trigger();
    Line::disable();
    (void)Scale::start_read();
    (void)Scale::complete();
    (void)Scale::readings();
    (void)rtos::devices::Ina226<I2c4Irq, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>::enable_conversion_ready_alert();
    (void)rtos::devices::Ina226<I2c4Irq, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>::acknowledge();
    I2c4Irq::init();
    (void)I2c4Irq::probe(0x40);
    I2c4Irq::on_event_irq();
    I2c4Irq::on_error_irq();
    (void)rtos::devices::Ina226<I2c4Irq, {.shunt_micro_ohm = 10'000, .max_current_ma = 8'000}>::read();
    {
        // the I2C sensors (i2c_sensor.hpp) through their runner, the actuators directly
        namespace dev = rtos::devices;
        static dev::SensorRunner<dev::Aht2x<I2c1>> aht;
        static dev::SensorRunner<dev::Bh1750<I2c1>> light;
        static dev::SensorRunner<dev::Hdc1080<I2c4>> hdc;
        static dev::SensorRunner<dev::Ccs811<I2c4Irq>> air;
        static dev::SensorRunner<dev::Ads1115<I2c1, {.channels = 0b0011}>> adc;
        static dev::SensorRunner<dev::Ms4525do<I2c1>> pitot;
        static dev::SensorRunner<dev::Mpu6050<I2c4>> imu;
        static dev::SensorRunner<dev::Lsm6ds3<I2c4>> imu2;
        (void)(aht.poll(0) || light.poll(0) || hdc.poll(0) || air.poll(0) || adc.poll(0) || pitot.poll(0) || imu.poll(0) || imu2.poll(0));
        (void)dev::Ccs811<I2c4Irq>::set_environment(2'000, 5'000);
        using Io = dev::Pca9555<I2c1, {.inputs = 0x00FF}>;
        (void)(Io::init() && Io::read_inputs() && Io::modify_outputs(1, 0));
        using Pwm = dev::Pca9685<I2c1, {.frequency_hz = 200}>;
        Pwm::set(0, 0x8000);
        (void)(Pwm::init() && Pwm::flush() && Pwm::reset_all());
        using Amp = dev::Tas5805m<I2c4, {.mono_mix = true}>;
        static constexpr std::array<dev::tas5805m::RegisterWrite, 2> tuning{{{0x00, 0x00}, {0x7F, 0x00}}};
        (void)(Amp::enter_hiz() && Amp::apply(tuning, [](std::uint32_t) {}) && Amp::play() && Amp::set_volume(100) &&
               Amp::mute(false) && Amp::power(true) && Amp::faults() && Amp::power_state() && Amp::shutdown());
        // 1-Wire over the DS2482, DS18B20s on it
        using Ow = dev::Ds2482<I2c1>;
        static dev::Ds18b20Bus<Ow, 4> temps;
        (void)(Ow::init() && temps.discover() && temps.poll(0));
        // the codec, the PD controller as the sink's PHY (polled in a thread)
        using Codec = dev::Nau88c22<I2c4, {.mclk_hz = 12'288'000, .sample_hz = 48'000}>;
        (void)(Codec::init([](std::uint32_t) {}) && Codec::set_volume(100) && Codec::shutdown());
        static rtos::usb_pd::Fusb302<I2c1> pd_phy;
        static rtos::usb_pd::PollTimer pd_timer;
        static rtos::usb_pd::Sink<rtos::usb_pd::Fusb302<I2c1>, rtos::usb_pd::PollTimer> pd_sink{pd_phy, pd_timer};
        if (pd_phy.init()) {
            pd_phy.poll(pd_sink);
            if (pd_timer.take(0)) pd_sink.on_timer();
        }
        // a controller and a melody
        static rtos::control::Pid<float> pid{{.out_min = 0, .out_max = 100, .cycle_ms = 100}};
        (void)pid.set_parameters(2.0f, 30'000, 0);
        pid.set_mode(rtos::control::Mode::closed_loop, 20.0f, 18.0f);
        (void)pid.update(0, 20.0f, 18.0f);
        struct Silent {
            void tone(std::uint32_t) noexcept {}
            void silence() noexcept {}
        };
        static Silent buzzer;
        static rtos::audio::MelodyPlayer<Silent> melody{buzzer};
        static constexpr auto jingle = rtos::audio::rtttl::melody<"j:d=8,o=5,b=140:c,e,g,c6">;
        melody.play(jingle);
        melody.poll(0);
    }
    {
        using Oled = rtos::devices::Ssd1306<I2c4, {.height = 64, .rotate180 = true}>;
        static Oled::Framebuffer fb;
        rtos::display::Canvas<Oled::Framebuffer, rtos::display::Rotation::R0> canvas{fb};
        canvas.fill_rect(0, 0, 8, 8);
        (void)Oled::probe();
        (void)Oled::init();
        (void)Oled::flush(fb);
        (void)Oled::power(true);
        (void)Oled::contrast(0x40);
        (void)Oled::invert(false);
        (void)Oled::scroll_to(8);
    }
    {
        struct LcdPins {
            static void dc(bool) noexcept {}
            static void reset(bool) noexcept {}
            static void delay_ms(std::uint32_t) noexcept {}
        };
        using LcdSpi = h5::SpiMaster<h5::SpiId::Spi1, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = 15'000'000,
                                                       .cpu_hz = board::sysclk_hz, .mode = 3}>;
        using Lcd = rtos::devices::St7789<LcdSpi, LcdPins, {.width = 240, .height = 240}>;
        static Lcd::Framebuffer fb;
        LcdSpi::init();
        (void)Lcd::init();
        (void)Lcd::flush(fb, {.foreground = rtos::devices::rgb565(255, 255, 255)});
        (void)Lcd::display(true);
        (void)Lcd::define_scroll(0, 80);
        (void)Lcd::scroll_to(8);
        // pixel rows by DMA, the end by the SPI's EOT interrupt
        using LcdDma = h5::DmaChannel<{.channel = 0, .request = h5::DmaRequest::Spi1Tx,
                                       .direction = h5::DmaDirection::MemoryToPeripheral}>;
        struct LcdBus {
            static bool write(std::span<const std::byte> tx) noexcept { return LcdSpi::write(tx); }
            static bool start_write(std::span<const std::byte> tx) noexcept { return LcdSpi::start_dma_write<LcdDma>(tx); }
            static bool wait_write() noexcept {
                while (!LcdSpi::finish_dma_write()) {
                }
                return true;
            }
        };
        using AsyncLcd = rtos::devices::St7789<LcdBus, LcdPins, {.width = 240, .height = 240}>;
        static std::array<std::byte, 2 * 240 * 10> rows{};
        LcdDma::init();
        (void)AsyncLcd::write_rows(0, 10, rows);
        (void)AsyncLcd::wait();
        LcdSpi::abort_dma_write<LcdDma>();
        // the blocking calls with the thread asleep
        using SpiTx = h5::DmaChannel<{.channel = 4, .request = h5::DmaRequest::Spi2Tx,
                                      .direction = h5::DmaDirection::MemoryToPeripheral}>;
        using SpiRx = h5::DmaChannel<{.channel = 5, .request = h5::DmaRequest::Spi2Rx,
                                      .direction = h5::DmaDirection::PeripheralToMemory, .priority = 1}>;
        using Spi2Dma = h5::SpiDmaMaster<Spi2, SpiTx, SpiRx, OneWireWait, 64>;
        static_assert(rtos::devices::SpiBus<Spi2Dma>);
        Spi2Dma::init();
        (void)Spi2Dma::transfer(rows, rows);
        (void)Spi2Dma::write(rows);
        (void)Spi2Dma::read(rows);
        Spi2Dma::on_irq();
    }
    stepper_a.init();
    (void)stepper_a.start(100);
    stepper_a.on_dma_irq();
    (void)stepper_a.on_timer_irq();
    stepper_a.stop();
    (void)stepper_a.position();
    stepper_b.init();
    (void)stepper_b.start(-100);
    LedDma::init();
    (void)LedDma::start(Leds::compare_address<1>(), led_bits.data(), led_bits.size());
    (void)LedDma::done();
    LedDma::stop();

    PdClock::init();
    ucpd.start();
    (void)pd_sink.request_power(12'000);
    ucpd.on_irq(pd_sink);
    if (PdClock::take()) {
        pd_sink.on_timer();
    }
    pd_sink.poll([](rtos::usb_pd::SinkEvent) {});

    if (Supply::probe() && Supply::init()) {
        (void)Supply::read();
    }
    (void)Tof::start();
    (void)Tof::poll();
    if (TofSense::probe()) {
        (void)TofSense::read();
    }
    (void)Color::power_on();
    (void)Color::read();
    (void)Scale::init();
    (void)Scale::poll();
    (void)Scale::average();

    Spi2::init();
    (void)Spi2::transfer(b, b);
    (void)Spi2::write(b);
    (void)Spi2::read(b);
    OneWire::init();
    (void)onewire_sensors.discover();
    (void)onewire_sensors.poll(0);
    OneWire::on_usart_irq();
    OneWire::on_dma_irq();
}

// the PLC's program slots in the FCU's flash: the last 256 KB of bank 2 (docs/plc.md)
template class rtos::plc::SlotStore<h5::flash::Region<0x081C'0000, 256 * 1024, board::sysclk_hz>>;
template class rtos::storage::Nvs<h5::flash::Region<0x081C'0000, 256 * 1024, board::sysclk_hz>>;

// the LAN9253 EtherCAT slave controller on a bus of the application's (the FCU: SPI by GPIO)
struct EscBus {
    static void select(bool) noexcept {}
    static std::uint8_t transfer(std::uint8_t b) noexcept { return b; }
    static void wait_ns(std::uint32_t) noexcept {}
};
template class rtos::devices::Lan9253<EscBus>;
