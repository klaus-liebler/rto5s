# CANopen

A CANopen slave (CiA 301) over the object dictionary of the EtherCAT stack: `include/rtos/canopen/`,
header-only. One dictionary, two buses: the generated tables that the CoE server serves over EtherCAT
(`ethercat/object_dictionary.hpp`) answer SDO requests on CAN too, with the same indexes, registers and
abort codes. Value access is shared (`ethercat/od_access.hpp`: `read_entry()`, `write_entry()`, the abort
codes, `may_read()`/`may_write()`).

| Part | Header | What |
|---|---|---|
| Value access | `ethercat/od_access.hpp` | one entry's value as bytes, from constants, strings or the application's `modbus::RegisterMap` (through its write filter and hook); SDO abort codes (CiA 301 7.2.4.3.17) |
| PDO defaults | `canopen/pdo.hpp` | `PdoTables`: the PDOs after power-on, in flash - per PDO a 10-byte `PdoDefault` (function code of the pre-defined set or not valid, transmission type, inhibit time, event timer, its entries in one shared mapping pool); `valid_pdos()`. Generated per device (universal_register_access `CanOpenGenerator`: `register_map_canopen.hpp` and the EDS) |
| Slave | `canopen/slave.hpp` | `Slave<TxDepth, SegmentBytes, Rpdos, Tpdos>`: NMT slave with boot-up, heartbeat producer (1017h) and consumer (1016h, error behaviour 1029h), SDO server (expedited, segmented, block with CRC-16), PDOs (1400h-1BFFh), SYNC consumer (1005h, 1006h), EMCY (1014h, history 1003h, 1001h), store/restore of the communication parameters (1010h/1011h); `standard_objects()` (1000h-1018h without EtherCAT's 1C00h-1C13h), `valid_dictionary()` |

The slave is pure: `receive(frame, now_ms)`, `tick(now_ms)`, `pop(frame)`; the CAN driver
(`port/stm32*/fdcan.hpp`, `stm32/bxcan.hpp`) and the thread are the application's. During a block upload
`pop()` makes the next segment when its queue is empty, so the transmit queue stays small.

Access follows the NMT state: an entry's PRE-OP bits apply in PRE-OPERATIONAL, its OP bits in
OPERATIONAL; STOPPED serves no SDO, PDO or SYNC. Reset communication restores the communication
parameters (the stored ones after 1010h "save", else the defaults), reset node also clears the error
register and history and returns `Event::reset_node` for the application's values.

PDOs (the rules of MatPerfekt's virtual FCU, which the FCU is tested against):
- The mapping (1600h/1A00h subs 1-8) changes only while the PDO is not valid (COB-ID bit 31), sub 0 at any
  time, checked against the dictionary (entry exists, `rxpdo`/`txpdo` access, length, at most 64 bits).
  The inhibit time changes only while the TPDO is not valid; the COB-ID only through "not valid".
- TPDOs of type 254/255 go out on a change once the inhibit time is over and when the event timer runs
  out, all of them once on entering OPERATIONAL; type 0 on SYNC when changed, 1..240 every n-th SYNC.
- RPDOs count in OPERATIONAL only; an entry whose bytes changed is written into the map (through its write
  filter); a short RPDO is EMCY 8210h. Synchronous RPDOs take effect at once, not at the next SYNC.
- Leaving OPERATIONAL (NMT, reset, heartbeat consumer timeout) puts every output of a valid RPDO to 0.
- RAM: the defaults stay in flash. A PDO's running parameters are 12 bytes; its mapping is read from the
  flash table until a master changes an entry, then it moves into one of `MapSlots` slots (32 bytes, a
  further PDO: abort 06040042) until the next reset. 1010h "save" keeps the same compact form. The FCU
  (23 RPDOs, 58 TPDOs, 8 slots): 4.5 KB instead of 12.8 KB with three full copies.

Heartbeat consumer: a node in 1016h is watched from its first heartbeat; silent for its time it is EMCY
8130h (1001h bits 0 and 4, its node in the first manufacturer byte), the outputs go to 0, then 1029h:01
decides (0 PRE-OPERATIONAL from OPERATIONAL, 1 stay, 2 STOPPED). Its next heartbeat is EMCY 0000h.

The heartbeat goes out at once on every NMT state change (when 1017h is not 0), not only on its period.
Not supported: RTR (node guarding, RTR-only transmission types 252/253: the FDCAN driver takes no remote
frames), SYNC producer, 29-bit COB-IDs, LSS. The FCU's choices (node 20h, 500 kbit/s):
`firmware_factory_control_unit/docs/canopen-konzept.md` in the FCU repository.

Tests: `tests/canopen_test.cpp` (a scripted client: NMT, heartbeat timing, every SDO protocol with its
aborts, toggle errors, lost block segments, CRC errors, timeouts, the write filter; PDO timing and
mapping rules, SYNC, EMCY, the heartbeat consumer, store/restore).
