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
(`port/stm32*/fdcan.hpp`, `stm32/bxcan.hpp`, `esp32s3/twai.hpp`) and the thread are the application's. During a block upload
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

## Tests

Levels as in the [test overview](test-overview.md); counts are host test cases (13.12.2026).

| Level | Test | What it checks |
|---|---|---|
| Host | [canopen_test.cpp](../tests/canopen_test.cpp) (37), a scripted client | NMT (boot-up, commands to this node or all, STOPPED serves no SDO, resets), heartbeat timing; SDO expedited, segmented (toggle, wrong toggle, length check), block up and down (CRC, a lost segment repeated, the switch to expedited, client abort), aborts and access per NMT state, the write filter, timeouts; PDO defaults and their invariants, TPDO on entering OPERATIONAL, on change after the inhibit time and by the event timer, synchronous TPDOs, RPDO only in OPERATIONAL and zero outputs when leaving it, EMCY 8210h, the mapping rules, remapping slots; the heartbeat consumer (EMCY 8130h, error behaviour); store/restore; the trace |
| Interop | ctest `canopen_python`: python-canopen as the master | 14 checks, see below |
| Interop | ctest `canopen_lely`: lely-core's `coctl` as the master | 6 checks, see below |
| EDS check | lely's `dcfchk` | the FCU's generated EDS: no finding |

The fuzzers do not cover CANopen yet (an AFL++ harness after the `ethercat` one would be the next
step), and no test has run on the CAN bus of a board yet.

### Independent masters

The scripted client above is our own reading of CiA 301. Two masters written by others check it:
the implementation under test [canopen_iut.cpp](../tests/canopen_interop/canopen_iut.cpp) is the
slave over a test dictionary with every value source and data type it serves (RPDO1, TPDO1 on
change, TPDO2 on SYNC, TPDO3 free for the master), in virtual time that runs with the real time the
master waits.

| Master | Test | Checks |
|---|---|---|
| [python-canopen](https://pypi.org/project/canopen/) 2.4.1 (MIT), through a python-can bus over the IUT's stdin/stdout | ctest `canopen_python` ([python_canopen_interop.py](../emulation/conformance/canopen/python_canopen_interop.py)) | boot-up, NMT and heartbeat; SDO expedited, segmented and block (with CRC) up and down; abort codes (no object, no sub-index, read-only, too short, NMT state); the PDO configuration read over SDO, a TPDO the master maps itself (`tpdo.save()`), RPDO into the registers and zero outputs when leaving OPERATIONAL, TPDO on change and on SYNC, the event timer; EMCY 8210h (short RPDO), the heartbeat consumer (EMCY 8130h, then PRE-OPERATIONAL); reset node |
| [lely-core](https://gitlab.com/lely_industries/lely-core) 3.2.0 (Apache-2.0): `coctl`, the CiA 309-3 gateway on lely's master stack, over vcan | ctest `canopen_lely` ([lely_interop.py](../emulation/conformance/canopen/lely_interop.py), image `rto5s-canopen` from [tools/canopen/Dockerfile](../tools/canopen/Dockerfile)) | SDO of every data type, strings and octet strings segmented, abort codes; NMT start/stop/pre-operational with heartbeat; lely's heartbeat consumer (heartbeat lost); reset node and lely's boot-slave procedure (CiA 302-2) after the boot-up |

Both report themselves skipped without their tools (python-canopen: `pip install canopen`; lely: Docker
and `docker build -t rto5s-canopen tools/canopen`). lely's `dcfchk` (pip: lely-core's
`python/dcf-tools`) finds nothing in the FCU's generated EDS (`FactoryControlUnit.eds`, checked
13.12.2026).

Result (13.12.2026): 14 of 14 and 6 of 6, no finding in the slave. One bug in a master: lely-core
3.2.0's `coctl` sends nothing at all (its send callback lacks the `bus_id` parameter of
`can_send_func_t`, so it takes the bus ID for its CAN handle; GCC 14 and later refuse to build it, the
Dockerfile adds the parameter). For python-canopen the PDO mapping parameters must be RECORDs in its
dictionary, as CiA 301 defines them: as ARRAYs, `tpdo.save()` reads the entry count back after
setting it to 0 and maps nothing.

The official conformance test (CiA's CANopen conformance test tool, CiA 310-1) is not freely
available.
