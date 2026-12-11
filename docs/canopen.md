# CANopen

A CANopen slave (CiA 301) over the object dictionary of the EtherCAT stack: `include/rtos/canopen/`,
header-only. One dictionary, two buses: the generated tables that the CoE server serves over EtherCAT
(`ethercat/object_dictionary.hpp`) answer SDO requests on CAN too, with the same indexes, registers and
abort codes. Value access is shared (`ethercat/od_access.hpp`: `read_entry()`, `write_entry()`, the abort
codes, `may_read()`/`may_write()`).

| Part | Header | What |
|---|---|---|
| Value access | `ethercat/od_access.hpp` | one entry's value as bytes, from constants, strings or the application's `modbus::RegisterMap` (through its write filter and hook); SDO abort codes (CiA 301 7.2.4.3.17) |
| PDO defaults | `canopen/pdo.hpp` | `PdoDefault`: a PDO's communication and mapping parameters after power-on (COB-ID of the pre-defined set or not valid, transmission type, inhibit time, event timer, up to 8 mapped entries); `valid_pdos()`. Generated per device (universal_register_access `CanOpenGenerator`: `register_map_canopen.hpp` and the EDS) |
| Slave | `canopen/slave.hpp` | `Slave<TxDepth, SegmentBytes>`: NMT slave with boot-up, heartbeat producer (1017h), SDO server (expedited, segmented, block with CRC-16), own objects 1001h, 1017h, 1200h; `standard_objects()` (1000h-1018h without EtherCAT's 1C00h-1C13h), `valid_dictionary()` |

The slave is pure: `receive(frame, now_ms)`, `tick(now_ms)`, `pop(frame)`; the CAN driver
(`port/stm32*/fdcan.hpp`, `stm32/bxcan.hpp`) and the thread are the application's. During a block upload
`pop()` makes the next segment when its queue is empty, so the transmit queue stays small.

Access follows the NMT state: an entry's PRE-OP bits apply in PRE-OPERATIONAL, its OP bits in
OPERATIONAL; STOPPED serves no SDO. Reset communication restores 1017h, reset node also clears the error
register and returns `Event::reset_node` for the application's values.

Not yet: PDO (communication and mapping parameters 1400h/1600h/1800h/1A00h), SYNC, EMCY (1003h, 1014h),
heartbeat consumer (1016h), store/restore (1010h/1011h), LSS. The plan, and the FCU's choices (node 20h,
500 kbit/s): `firmware_factory_control_unit/docs/canopen-konzept.md` in the FCU repository.

Tests: `tests/canopen_test.cpp` (a scripted client: NMT, heartbeat timing, every SDO protocol with its
aborts, toggle errors, lost block segments, CRC errors, timeouts, the write filter).
