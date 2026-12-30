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

net::NetRuntime runtime{stack, net::service<"bacnet">(bip)};
if (!runtime.start<"bacnet">()) ...  // after every stack.attach(): binds 47808, announces the device (I-Am)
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

Levels as in the [test overview](test-overview.md). Host test cases (30.12.2026): codec 16, device 38, B/IP 11.

| Test | Covers |
|---|---|
| [bacnet_codec_test.cpp](../tests/bacnet_codec_test.cpp) | the encoding examples of Clause 20.2, shortest integers, extended tags and lengths, malformed input, NPDU routing fields, APDU headers, BVLC, BDT/FDT |
| [bacnet_device_test.cpp](../tests/bacnet_device_test.cpp) | ReadProperty (Annex F.3.5 byte for byte), errors and rejects, aborts, RPM ALL/REQUIRED, priority arrays and the write filter, multi-state mapping, out of service, WPM-Error, Who-Is/Who-Has, time synchronisation, DCC, ReinitializeDevice, COV (expiry, own increment), alarms (time delay, deadband, faults, acknowledgment, event information, enrollment summary), trend logs and ReadRange, every listed property readable, the Network Port objects, damaged requests |
| [bacnet_ip_test.cpp](../tests/bacnet_ip_test.cpp) | through the network stack: broadcasts on the subnet, unicast answers, routed requests, BBMD forwarding and FDT, two-hop re-broadcast, foreign device registration, BDT and FDT written, read and pruned |
| [tests/fuzz/bacnet.cpp](../tests/fuzz/bacnet.cpp) | AFL++: BVLC + NPDU + the device with alarms, trend logs and BBMD tables; a response longer than the maximum APDU is a finding |
| `net_renode` ([net_test.py](../emulation/net_test.py)) | `fcu_net` in Renode: Who-Is → I-Am broadcast, ReadProperty, RPM ALL, WriteProperty of the LED (Modbus reads it back), relinquish, an unknown object, SubscribeCOV |
| `bacnet_vts` ([vts.py](../emulation/conformance/vts/vts.py)) | the test scripts of the BACnet Visual Test Shell, see below |
| `tools/hwtest`, part `net` ([hwtest](hwtest.md)) | the real board over BACnet/IP with the runner's own client: Who-Is → I-Am, ReadProperty (Object_Name, an Analog Input), RPM ALL in one APDU, WriteProperty of the LED at priority 8 (Modbus reads it back), relinquish, an unknown object, SubscribeCOV with the notification; 13.12.2026: all passed |

### VTS scripts

The BACnet Visual Test Shell (VTS, NIST, public domain) is the tool of the BACnet Testing
Laboratories; its test scripts implement test cases of ASHRAE 135.1. Its 101 scripts (VTS 3.6.7,
[third_party/vts](../third_party/vts/README.md)) run here without VTS's window:

- [vtsscript.py](../emulation/conformance/vts/vtsscript.py) parses the script language (SETUP
  variables, INCLUDE, TEST, SEND/EXPECT with AND/OR, EXPECT NOT, WAIT, `>>`), as VTS 3.5.5's
  source defines it; [vts.py](../emulation/conformance/vts/vts.py) runs the scripts: a SEND
  builds the BVLC/NPDU/APDU, an EXPECT matches every field it names and the application data
  element by element, nothing left over; `{Property}` reads the value from the EPICS.
- The implementation under test is [bacnet_vts_iut.cpp](../tests/vts/bacnet_vts_iut.cpp): the
  network stack with `BacnetIpServer` and a `Device` with 17 points (all nine point types), a
  Notification Class and a Trend Log, in virtual time (a WAIT costs nothing; the full run takes
  a few seconds). Its EPICS is [iut.tpi](../tests/vts/iut.tpi) (read from the device with
  ReadPropertyMultiple ALL, dynamic values as `?`). ReinitializeDevice restarts it.
- [config.vts](../tests/vts/config.vts) replaces VTS's configuration include;
  [overrides.tsv](../tests/vts/overrides.tsv) sets script variables that name objects or
  passwords of one particular device to this IUT's (the scripts say "CHANGE" there).
- [catalog.tsv](../tests/vts/catalog.tsv) lists every test: `run` (must pass) or `na` with the
  reason. ctest `bacnet_vts` fails when a `run` test fails, a test is missing from the catalog, or
  an `na` test passes. Tests within a script build on each other as in VTS (one IUT per script),
  so `na` tests still run; only their result is ignored.

`vts.py --udp <ip>` runs the scripts against a device over BACnet/IP instead (with that
device's EPICS and overrides; not yet run against the FCU); `--only`, `--test` and `-v` narrow
and trace a run, `--write-catalog` writes the results in the catalog format.

Result (13.12.2026): 284 tests pass, 392 do not apply. 56 of the passing ones come from VTS's
decoder tests: 37 only send packets (the IUT must not trip over them), 19 check the comparison
operators of EXPECT against the IUT's answers. The reasons for the others, by number of tests:

| Reason | Tests |
|---|---|
| Schedule, Calendar, Loop, Event Enrollment (algorithmic reporting) not implemented | 229 |
| other features not implemented: confirmed COV notifications, CreateObject/DeleteObject, Add/RemoveListElement, Minimum_On/Off_Time, Elapsed_Active_Time, segmentation | 54 |
| scripts written for one device (its objects, services, property order, a device without password) | 50 |
| VTS's decoder self-tests, templates that need values from a captured notification, operator steps, remote networks | 33 |
| script errors (undefined variables, EXPECT instead of EXPECT NOT, an invalid date, malformed requests that the IUT rightly rejects) | 15 |
| properties that are read-only in rto5s (Location, Polarity, Event_Enable, Local_Time) | 6 |
| scripts older than 135-2020 (error class SERVICES instead of SECURITY for PASSWORD_FAILURE, an Error PDU instead of a ReadPropertyMultiple-ACK with access errors, PROPERTY_IS_NOT_AN_ARRAY) | 5 |

Found and fixed: an analog value on a decimal grid (scale 0.1) read back 0.90000004 after a
client wrote 0.9 (`BacnetDeviceTest.ScaledAnalogReadsBackTheDecimalWritten`).

[bacnet-stack](https://github.com/bacnet-stack/bacnet-stack) served as a reference for the encodings and the property lists; no code was taken from it.
