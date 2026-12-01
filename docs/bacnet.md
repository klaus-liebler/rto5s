# BACnet

A BACnet device (ANSI/ASHRAE 135-2020, protocol revision 22) on BACnet/IP (Annex J). Its objects are register-backed points: the same `RegisterMap` that Modbus and OPC UA serve, so all protocols show the same values and a write from any of them goes through the register bank (write filter, write hook).

| Part | File | Contents |
|---|---|---|
| Types | [types.hpp](../include/rtos/bacnet/types.hpp) | enumerations (object types, properties, units, errors, services, states), `ObjectId`, `Date`/`Time`/`DateTime`, civil-date conversion, EU summer time |
| Tags | [codec.hpp](../include/rtos/bacnet/codec.hpp) | Clause 20.2: `Writer` (never writes past its buffer, `overflow()`), `Reader` (checks every length, `failed()`), application/context/opening/closing tags, `skip()`, `enclosed()` |
| Network layer | [npdu.hpp](../include/rtos/bacnet/npdu.hpp) | Clause 6 for a non-router: NPDU decode/encode, `Address` (link, data link address, DNET/DADR, SNET/SADR), What-Is-Network-Number |
| APDU | [apdu.hpp](../include/rtos/bacnet/apdu.hpp) | Clause 20.1 headers, max-APDU codes; `device_max_apdu` = 1024 |
| BVLL | [bvll.hpp](../include/rtos/bacnet/bvll.hpp) | Annex J: BVLC messages, `BbmdTables` (BDT, FDT with TTL + 30 s), BDT/FDT/HostNPort encodings of the Network Port |
| Objects | [objects.hpp](../include/rtos/bacnet/objects.hpp) | `PointDef`, `AlarmDef`, `NotificationClassDef`, `TrendLogDef` (constexpr, Flash), the run-time state and `DeviceStorage<...>` (RAM, `.bss`) |
| Application layer | [device.hpp](../include/rtos/bacnet/device.hpp), [src/bacnet](../src/bacnet) | `Device`: the services, properties, priority arrays, COV, intrinsic reporting, trend logs; library `rtos_bacnet` |
| BACnet/IP | [bacnet_ip.hpp](../include/rtos/net/bacnet_ip.hpp) | `BacnetIpServer<Stack>`: a `NetService` on UDP 47808, one port (Network Port object) per interface, BBMD and foreign device |

## Usage

```cpp
namespace bn = rtos::bacnet;
// the LED (holding 0) as a commandable Binary Output, the uptime (inputs 0..1) as an Analog Input
constexpr std::array<bn::PointDef, 2> points{{
    {.type = bn::ObjectType::BinaryOutput, .instance = 1, .name = "Led", .value = {Table::Holding, 0}},
    {.type = bn::ObjectType::AnalogInput, .instance = 1, .name = "Uptime", .value = {Table::Input, 0, 2, false},
     .units = bn::Units::Seconds, .cov_increment = 5},
}};
static_assert(bn::points_valid(points));  // unique identifiers and names, outputs on holding registers ...
bn::DeviceStorage<points.size(), 0, 0, 0> storage;  // points, classes, trend logs, trend records
bn::Device device{{.instance = 7, .name = "fcu"}, {points, {}, {}}, storage.view(), registers};
rtos::net::BacnetIpServer<Stack> bip{stack, device};

bip.start();                // after every stack.attach(): binds 47808, announces the device (I-Am)
runtime.add(bip, "bacnet");
```

The FCU firmware generates its tables from the register map schema (UniversalRegisterAccess `[BacnetObject]`, `[BacnetAlarm]`, `[BacnetTrend]` → `register_map_bacnet.hpp`) and adds a Notification Class, a wall clock (SNTP) and a reset hook (ReinitializeDevice).

## Objects

| Object | Present_Value | Notes |
|---|---|---|
| Analog Input/Output/Value | REAL = raw × `scale` + `offset` | 16 or 32 bit, signed or not; `min_value`/`max_value` bound writes |
| Binary Input/Output/Value | ENUMERATED, raw ≠ 0 → active | `active_text`/`inactive_text` |
| Multi-state Input/Output/Value | UNSIGNED state 1..N | `state_values[n-1]` is the raw value of state n (default n-1); an unknown raw value: Reliability MULTI_STATE_FAULT |
| Device | | object list, services and object types supported, local time (`utc_offset_min`, EU summer time), Device_Address_Binding (learned from I-Am), Active_COV_Subscriptions |
| Notification Class | | priorities, Ack_Required, Recipient_List (at most 4, written at run time) |
| Trend Log | | polled Present_Value of a point, ring buffer, ReadRange |
| Network Port | | one per B/IP port: IP address, mask, gateway, DHCP, link speed, BACnet_IP_Mode, BDT/FDT (BBMD), FD_BBMD_Address (foreign) |

- **Commandable outputs** (AO, BO, MSO): a priority array of 16 levels. A write (priority 1..16, default 16; 6 is reserved for minimum on/off) sets its level; the highest non-NULL level is written to the register, relinquishing the last one writes Relinquish_Default. A refused register write (the write filter, e.g. a PLC program owns the output) leaves the priority array unchanged: WRITE_ACCESS_DENIED. Present_Value reads the register, so a value that another protocol wrote shows as it is.
- **Values** of holding registers are written directly; inputs only while out of service.
- **Out_Of_Service** decouples the point: inputs and values keep a written Present_Value and Reliability, outputs take commands without touching the register; back in service an output gets its arbitrated value.
- **Reliability**: a fault register (`has_fault`, ≠ 0 → `fault_reliability`, e.g. NO_SENSOR for a ToF sensor that does not answer); Status_Flags follow (IN_ALARM, FAULT, OUT_OF_SERVICE).
- Writable configuration (COV increment, limits, Event_Enable, recipients, trend log settings, UTC_Offset) is RAM only: it starts from the definitions after every restart.

## Services

| Service | Notes |
|---|---|
| Who-Is / I-Am, Who-Has / I-Have | I-Am at `start()` and after an address change; answers as broadcast (global if the request came through a router) |
| ReadProperty, ReadPropertyMultiple | ALL, REQUIRED, OPTIONAL (Property_List is not part of ALL/REQUIRED, 15.7.3.1.2); errors per property |
| WriteProperty, WritePropertyMultiple | WritePropertyMultiple-Error names the first failed write; the writes before it stay |
| SubscribeCOV, SubscribeCOVProperty | Present_Value or Status_Flags, own COV increment; lifetime (0: indefinite); the notification right after the subscription (13.14.2); UnconfirmedCOVNotification |
| intrinsic reporting | OUT_OF_RANGE (analog), CHANGE_OF_STATE (binary, multi-state), CHANGE_OF_RELIABILITY (faults, immediate, wins over the algorithm); Time_Delay, Deadband, Limit_Enable, Event_Enable, Acked_Transitions, Event_Time_Stamps; UnconfirmedEventNotification to the recipients whose days, time window and transitions match |
| AcknowledgeAlarm | the time stamp must match the transition's; sends the ACK_NOTIFICATION |
| GetEventInformation, GetAlarmSummary, GetEnrollmentSummary | continuation (last object identifier, moreEvents); all filters of GetEnrollmentSummary |
| ReadRange | Trend Log buffers: by position, by sequence number, by time, or all; as many records as fit, MORE_ITEMS for the rest |
| DeviceCommunicationControl | enable, disable (only DCC and ReinitializeDevice are processed), disable-initiation (only I-Am answers to Who-Is); duration in minutes; password |
| ReinitializeDevice | coldstart/warmstart through the hook after the SimpleACK has left; activate-changes acknowledged; backup/restore not supported |
| TimeSynchronization, UTCTimeSynchronization | set the clock only if the `Clock` has a setter (the FCU keeps SNTP's time) |

Not supported, on purpose: segmentation (a segmented request or a response longer than the requester accepts is answered with Abort SEGMENTATION_NOT_SUPPORTED), confirmed notifications (they need a client transaction state machine: a subscription or a recipient asking for them is refused with OPTIONAL_FUNCTIONALITY_NOT_SUPPORTED), object creation and deletion, files, routing.

### APDU size

BACnet/IP allows 1476-octet APDUs (Table 6-1); with the BVLC and NPDU headers they are longer than an Ethernet frame's 1472 UDP octets and need IP fragmentation, which the rto5s stack does not do. The device therefore accepts and sends at most 1024 octets (max-APDU code 4, `device_max_apdu`), and announces that in I-Am and Max_APDU_Length_Accepted. A ReadPropertyMultiple ALL of a large object list may not fit: the client gets the Abort and reads the list per index (most clients do that on their own).

## BACnet/IP

`BacnetIpConfig`:

| Field | Meaning |
|---|---|
| `port`, `on` | UDP port (47808) and the interfaces (`InterfaceSet`, default all); every interface is a port and a Network Port object, in interface order |
| `mode`, `mode_interface` | BACnet_IP_Mode of one port: NORMAL, BBMD or FOREIGN; the other ports are NORMAL |
| `bdt`, `accept_fd_registrations` | BBMD: the initial BDT (including the BBMD's own entry), foreign device registrations on/off |
| `fd_bbmd`, `fd_bbmd_port`, `fd_ttl_s` | foreign device: the BBMD to register with and the time to live (registration at start, after an address change and every TTL/2) |
| `network_number` | the network number, if known (What-Is-Network-Number is answered then) |
| `port_names`, `link_speed`, `dhcp` | what the Network Port objects show |

The BVLC rules (J.4, J.5): a BBMD forwards a local broadcast to its BDT peers (directed broadcast for a one-hop mask, unicast for an all-ones mask) and to its foreign devices; it accepts Forwarded-NPDUs only from BDT peers and re-broadcasts one on its subnet only if it arrived by unicast; Distribute-Broadcast-To-Network only from a registered foreign device. A NORMAL port answers the BBMD messages with their NAK.

## Tests

| Test | Covers |
|---|---|
| [bacnet_codec_test.cpp](../tests/bacnet_codec_test.cpp) | the encoding examples of Clause 20.2, shortest integers, extended tags and lengths, malformed input, NPDU routing fields, APDU headers, BVLC, BDT/FDT |
| [bacnet_device_test.cpp](../tests/bacnet_device_test.cpp) | ReadProperty (Annex F.3.5 byte for byte), errors and rejects, aborts, RPM ALL/REQUIRED, priority arrays and the write filter, multi-state mapping, out of service, WPM-Error, Who-Is/Who-Has, time synchronisation, DCC, ReinitializeDevice, COV (expiry, own increment), alarms (time delay, deadband, faults, acknowledgment, event information, enrollment summary), trend logs and ReadRange |
| [bacnet_ip_test.cpp](../tests/bacnet_ip_test.cpp) | through the network stack: broadcasts on the subnet, unicast answers, routed requests, BBMD forwarding and FDT, two-hop re-broadcast, foreign device registration |
| [tests/fuzz/bacnet.cpp](../tests/fuzz/bacnet.cpp) | AFL++: BVLC + NPDU + the device with alarms, trend logs and BBMD tables; a response longer than the maximum APDU is a finding |
| `net_renode` ([net_test.py](../emulation/net_test.py)) | `fcu_net` in Renode: Who-Is → I-Am broadcast, ReadProperty, RPM ALL, WriteProperty of the LED (Modbus reads it back), relinquish, an unknown object, SubscribeCOV |

[bacnet-stack](https://github.com/bacnet-stack/bacnet-stack) served as a reference for the encodings and the property lists; no code was taken from it.
