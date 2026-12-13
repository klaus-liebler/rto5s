# USB

rto5s has its own small USB device stack ([include/rtos/usb](../include/rtos/usb)) instead of USBX or TinyUSB. It runs as a service in the network thread, which the USB interrupt wakes. No class driver has its own thread.

> **Status:** the stack, the classes and the STM32H5 `USB_DRD_FS` driver are complete and tested on the host. Neither QEMU nor Renode models this controller, so the driver is tested against a simulation of its registers (below). It has not yet run on the board.
>
> The STM32H743's USB2_OTG_FS (Synopsys DWC2 core, full speed, embedded PHY, slave mode) has its own driver, [stm32/usb_otg_device.hpp](../port/stm32/include/rtos/port/stm32/usb_otg_device.hpp) with the H743 binding [stm32h7/usb_device.hpp](../port/stm32h743/include/rtos/port/stm32h7/usb_device.hpp) (`UsbOtgFs<hclk, cpu>`, `UsbOtgHardware::enable_clocks()`: VDD33USB detector, HSI48 + CRS on USB2's SOF, USBSEL, the ULPI clock off in sleep). Tested on the host ([usb_otg_fs_test.cpp](../tests/usb_otg_fs_test.cpp)) and in Renode (`usb_renode`: [h743_usb](../apps/stm32h743/usb_echo.cpp) against [STM32_OTG_FS.cs](../emulation/renode/STM32_OTG_FS.cs)); not yet on the board. The board packages name the controller: `board::UsbDevice`, `board::init_usb()`, `RTOS_BOARD_USB_IRQ_HANDLER`.

## STM32H5 controller: `UsbDrdFs`

[usb_device.hpp](../port/stm32h563/include/rtos/port/stm32h5/usb_device.hpp) is the `DeviceController` for the STM32H5's USB_DRD_FS:

```cpp
namespace h5 = rtos::port::stm32h5;
h5::UsbHardware::enable_clocks();   // VDDUSB, HSI48 + CRS (trimmed by the host's SOF), kernel clock
h5::UsbDrdFs<> usb_fs;
usb_fs.start();
rtos::usb::Device<h5::UsbDrdFs<>> device{usb_fs, descriptors, functions};
device.connect();                    // D+ pull-up
extern "C" void USB_DRD_FS_IRQHandler() noexcept { usb_fs.on_irq(); /* wake the network thread */ }
```

- **ISR:** the interrupt handler moves packets between the packet memory and the transfer buffers and re-arms the endpoint. It queues an event only for a SETUP, a completed transfer, a bus reset, suspend or resume.
- **Endpoint registers:** every write follows ST's toggle rules. STAT and DTOG toggle where a 1 is written, and VTRX/VTTX are cleared where a 0 is written. Thread-side changes run with interrupts masked, because the ISR writes the same register.
- **EP0 OUT** stays ready while idle. A data packet that arrives before the stack asks for it is kept and handed over by the next `transfer()`. The driver therefore works whether or not the controller accepts SETUP packets while STAT_RX is NAK. The tests run both behaviours.
- **Register access** goes through a policy type: `UsbHardware` on the target, a register simulation in the host tests.


| Part | File | Contents |
|---|---|---|
| Port | [usb.hpp](../include/rtos/usb/usb.hpp) | `DeviceController` concept: open endpoints, transfers, stall, address. The USB interrupt puts events into a lock-free ring ([spsc_ring.hpp](../include/rtos/sync/spsc_ring.hpp)) and wakes the network thread. |
| Core | [device.hpp](../include/rtos/usb/device.hpp) | `usb::Device`: enumeration, all standard requests of USB 2.0 chapter 9 (direction and data stage checked), control transfer stages with the ZLP rule, SET_ADDRESS after the status stage, dispatch to the functions |
| Descriptors | [descriptors.hpp](../include/rtos/usb/descriptors.hpp) | built at compile time (`constexpr`); total length and interface count are computed |
| CDC-ACM | [cdc_acm.hpp](../include/rtos/usb/cdc_acm.hpp) | virtual serial port: line coding, DTR/RTS, ring buffers with flow control, ZLP after a full last packet |
| CDC-NCM | [cdc_ncm.hpp](../include/rtos/usb/cdc_ncm.hpp) | Ethernet to the PC, and a `NetDriver` for the IP stack: NTB16 with validated receive (including chained NDPs, no loops), bundled transmit with 4-byte alignment (divisor 4, which Windows' usbncm.sys requires since KB5124008), notifications |
| WebUSB | [webusb.hpp](../include/rtos/usb/webusb.hpp) | vendor interface with a bulk pair for the browser (`navigator.usb`): packets of up to 64 bytes in both directions, boundaries kept, flow control; BOS with the WebUSB and Microsoft OS 2.0 capabilities, WinUSB without a driver |
| Modbus RTU | [rtu_service.hpp](../include/rtos/modbus/rtu_service.hpp) | Modbus RTU over any byte channel, e.g. CDC-ACM; end of frame by silence |

## Composition

A composite device with a serial port (Modbus RTU) and an Ethernet link:

```cpp
rtos::usb::CdcAcm<> acm;                                    // serial port
rtos::usb::CdcNcm<Pool> ncm{ncm_info, packet_pool, device_mac};
std::array<rtos::usb::Function*, 2> functions{&ncm, &acm};
rtos::usb::Device<UsbController> usb{controller, descriptors, functions};

// in the network thread
const auto usb_if = stack.attach(ncm, {192.168.7.1/24, no gateway});
rtos::net::DhcpServer<Stack> dhcpd{stack, usb_if, {.first = 192.168.7.10, .count = 2}};
dhcpd.start();
rtos::modbus::RtuService<rtos::usb::CdcAcm<>, Stack> rtu{acm, stack, registers, 1, 5};
runtime.add(usb, "usb");      // first: drains the controller's events
runtime.add(dhcpd, "dhcpd");
runtime.add(rtu, "rtu");
```

Once the NCM interface is attached, mDNS answers on it, and HTTPS, Modbus TCP and OPC UA are reachable over USB, all without further code (see [Networking: interfaces](networking.md#interfaces)).

Application threads can read and write the CDC-ACM port directly (`acm.read()`, `acm.write()`, `write_space()`) if they don't use Modbus RTU on it.

## WebUSB

A browser (Chromium: Chrome, Edge) talks to the device directly, without a driver or a serial port in between, as MatPerfekt does on the ESP32-S3. The device has a vendor interface with one bulk OUT and one bulk IN endpoint; every USB packet (up to 64 bytes) is one message and arrives as sent. Windows reads a Microsoft OS 2.0 descriptor set and binds WinUSB, so neither Windows nor the browser needs an INF; Linux needs a udev rule that gives the user access to the VID/PID.

```cpp
namespace usb = rtos::usb;
constexpr auto device = usb::device_descriptor({.vendor = 0x1209, .product = 0x0001, .usb_version = 0x0210});  // 2.10: has a BOS
constexpr auto config = usb::configuration_descriptor({}, usb::webusb_function({.interface = 0, .string = 4}));
constexpr auto winusb = usb::ms_os_20_winusb("{6B1E0561-3C7A-4E2B-9B31-5A7C02DE4F1A}");  // your own DeviceInterfaceGUID
constexpr auto bos = usb::webusb_bos(winusb);

usb::WebUsb<> web{{.interface = 0}};
std::array<usb::Function*, 1> functions{&web};
usb::Device<Controller> device{controller, {.device = device, .configuration = config, .strings = strings,
                                            .bos = bos, .ms_os_20 = winusb}, functions};

while (const auto p = web.receive()) {   // in the USB thread or one other thread
    web.send(p->bytes());                // echo: one packet back
}
```

- **Composite devices:** next to CDC-ACM or CDC-NCM the WebUSB interface needs no IAD; the descriptor set then names the function: `usb::ms_os_20_winusb(guid, interface)` (configuration and function subset headers). Windows binds WinUSB to that interface only.
- **Device requests:** `usb::Device` answers GET_DESCRIPTOR(BOS) and the vendor request `MS_OS_20_DESCRIPTOR_INDEX` (`bRequest` 2, `wIndex` 7) in every state, because Windows asks before SET_CONFIGURATION. There is no landing page (`iLandingPage` 0), so WebUSB's GET_URL stalls.
- **Flow:** `receive()` returns the oldest packet; while the receive queue is full the host's OUT is NAKed. `send()` queues one packet (false when full); each goes out as a transfer of its own, also a full 64-byte one without a ZLP. Packets queued before configuration go out once the host has configured the device.

The browser side:

```js
const dev = await navigator.usb.requestDevice({ filters: [{ vendorId: 0x1209, productId: 0x0001 }] });
await dev.open();
if (!dev.configuration) await dev.selectConfiguration(1);
const itf = dev.configuration.interfaces.find(i => i.alternate.interfaceClass === 0xff);
await dev.claimInterface(itf.interfaceNumber);
const ep = dir => itf.alternate.endpoints.find(e => e.direction === dir).endpointNumber;
await dev.transferOut(ep('out'), new Uint8Array([1, 2, 3]));   // one packet (<= 64 bytes)
const r = await dev.transferIn(ep('in'), 64);                    // exactly one packet
```

Pages need a secure context (https or localhost); the user picks the device once, after that `navigator.usb.getDevices()` opens it without asking.

## USB Power Delivery sink

[include/rtos/usb_pd](../include/rtos/usb_pd) makes the board a USB PD sink: it asks a USB-C power supply for a voltage (fixed or PPS) and keeps the contract. It is ported from Manuel Bleichenbacher's [USB Power Delivery for Arduino](https://github.com/manuelbl/usb-pd-arduino) (MIT License), without heap, `std::function`, busy waits or a global instance.

| Part | File | Contents |
|---|---|---|
| Messages | [message.hpp](../include/rtos/usb_pd/message.hpp) | header fields, data objects, wire bytes |
| Capabilities | [source_capability.hpp](../include/rtos/usb_pd/source_capability.hpp) | parse Source_Capabilities (fixed, variable, battery, SPR PPS), build the Request data object |
| Sink | [sink.hpp](../include/rtos/usb_pd/sink.hpp) | protocol layer (message IDs, GoodCRC, `nRetryCount` retries after `tReceive`) and policy: request the wanted voltage, fall back to 5 V, ask with Get_Source_Cap and finally a Hard Reset if the source stays silent, answer Wait, Soft Reset and unsupported requests, refresh PPS contracts every 8 s |
| PHY | [ucpd.hpp](../port/stm32h563/include/rtos/port/stm32h5/ucpd.hpp) | UCPD1 with GPDMA (RX channel 0, TX channel 1); dividers computed and checked at compile time from the kernel clock (HSI / 4 = 16 MHz) |
| Deadlines | `MicrosecondTimer` in [timer.hpp](../port/stm32h563/include/rtos/port/stm32h5/timer.hpp) | free-running 1 MHz 32-bit timer (TIM2 or TIM5) with a compare interrupt |

```cpp
namespace h5 = rtos::port::stm32h5;
using PdClock = h5::MicrosecondTimer<h5::TimerId::Tim5, board::clocks.timer1_hz()>;
PdClock pd_clock;
RTOS_DMA_BUFFER h5::Ucpd<{.kernel_hz = board::clocks.ucpd_hz()}> ucpd;   // DMA buffers inside
rtos::usb_pd::Sink<decltype(ucpd), PdClock, Kernel::Lock> sink{ucpd, pd_clock};

extern "C" void UCPD1_IRQHandler() noexcept { ucpd.on_irq(sink); }
extern "C" void TIM5_IRQHandler() noexcept { if (PdClock::take()) sink.on_timer(); }

PdClock::init();
sink.request_power(12'000);      // remembered until a source offers it
ucpd.start();                    // Rd on CC1/CC2; then enable both IRQs at the same priority
// in a thread:
sink.poll([](rtos::usb_pd::SinkEvent e) { /* capabilities, voltage changed, rejected */ });
const auto s = sink.status();    // attached, connected, active_mv, active_ma, capabilities
```

The UCPD and timer interrupts must have the same priority: the protocol runs in both and they must not preempt each other. Application calls run under the `Guard` (`Kernel::Lock` masks kernel-aware interrupts). The CC pins (PB13, PB14) go into the board's pin list as analog pins.

## Tests

The tests follow the USBX regression tests: a simulated host ([usb_fixture.hpp](../tests/usb_fixture.hpp)) drives the real stack through a mock controller.

- **Core** ([usb_device_test.cpp](../tests/usb_device_test.cpp)): enumeration, standard requests, ZLP and overrun cases from TinyUSB's `test_usbd.c`.
- **CDC-ACM** ([usb_cdc_test.cpp](../tests/usb_cdc_test.cpp)): line coding, DTR reset on bus reset, flow control, Modbus RTU over the port.
- **WebUSB** ([usb_webusb_test.cpp](../tests/usb_webusb_test.cpp)): BOS and Microsoft OS 2.0 descriptor set byte by byte (also before configuration, and the composite form), stalls for other device requests, packet boundaries and zero-length packets, flow control in both directions.
- **CDC-NCM** ([usb_ncm_test.cpp](../tests/usb_ncm_test.cpp)): a table of malformed NTBs, the host's NTB size, and the full path with the IP stack: ARP, ping, a DHCP lease over USB.
- **Fuzzer** ([usb_fuzz_test.cpp](../tests/usb_fuzz_test.cpp)): SETUP packets against an NCM+ACM composite device, and mutated NTBs.
- **Controller** ([usb_drd_fs_test.cpp](../tests/usb_drd_fs_test.cpp)): the driver against a simulated USB_DRD_FS with the hardware's register semantics (toggle and clear-on-0 bits, NAK and toggle after each transaction, packet memory with buffer descriptors), driven by a simulated host at token level. It covers bus reset, SETUP, IN with a zero-length packet, OUT ending with a short packet or a full buffer, data toggles, STALL and CLEAR_FEATURE, early EP0 OUT data, packet memory allocation, and a full enumeration with bulk echo through `usb::Device`.
- **Controller, STM32H743** ([usb_otg_fs_test.cpp](../tests/usb_otg_fs_test.cpp)): the USB2_OTG_FS driver against a simulated DWC2 core: core start, bus reset, SETUP and IN with a zero-length packet (the erratum sequence of ES0392 2.25.7), bulk OUT, data toggles, STALL, SET_ADDRESS before the status stage, an enumeration with echo.
- **Serial framing** ([serial_frame_test.cpp](../tests/serial_frame_test.cpp)): the COBS frames with CRC-16 ([frame.hpp](../include/rtos/serial/frame.hpp)): all lengths around the block size, garbled and overlong frames, resynchronisation.
- **Emulator** (`usb_renode`, [usb_test.py](../emulation/usb_test.py)): the H743 firmware `h743_usb` against the own USB2_OTG_FS model with a scripted host ([STM32_OTG_FS.cs](../emulation/renode/STM32_OTG_FS.cs)): enumeration, SET_ADDRESS, SET_CONFIGURATION, a CDC-ACM echo and a Modbus RTU request.
- **Hardware** (`tools/hwtest`, part `usb`, [hwtest](hwtest.md)): the board enumerated by Windows' own USB stack, the CDC-ACM port (VID 1209, PID 0002) and an echo across the packet boundaries 63/64/65 and 4 KB; 13.12.2026: passed.
- **USB Power Delivery** ([usb_pd_test.cpp](../tests/usb_pd_test.cpp)): the sink against a simulated source that plays its protocol layer and policy: negotiation, 5 V fallback, retries without GoodCRC, repeated message IDs, Reject, Wait, Get_Source_Cap with Hard Reset escalation, a request deferred while the transmitter is busy, PPS refresh, Soft Reset, a lost GoodCRC, detach. The UCPD dividers are checked in [port_config_test.cpp](../tests/port_config_test.cpp). Neither emulator models the UCPD, so the PHY has not run outside the board yet.

Host test cases (13.12.2026): core 22, CDC-ACM 12, WebUSB 16, CDC-NCM 13, fuzzer 2, USB_DRD_FS 15, USB2_OTG_FS 12, Power Delivery 15. Levels as in the [test overview](test-overview.md).

Bugs these tests found and that are fixed: standard requests with the wrong direction or a forbidden data stage; IN requests with `wLength 0`; NDP loops that delivered datagrams several times.
