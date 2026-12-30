# Storage: SD cards, FAT, a flash file system and settings in flash

[include/rtos/storage/sd_card.hpp](../include/rtos/storage/sd_card.hpp) implements the SD memory card protocol (SD Physical Layer Simplified Specification) over any host controller that satisfies the `SdHost` concept. [port/stm32h563/.../sdmmc.hpp](../port/stm32h563/include/rtos/port/stm32h5/sdmmc.hpp) is the STM32H5 host controller.

```cpp
using Host = h5::Sdmmc<h5::SdmmcId::Sdmmc1, {.kernel_hz = board::pll1_q_hz, .cpu_hz = board::sysclk_hz}>;
Host host;
rtos::storage::SdCard<Host> card{host};

board::init_sdcard();                         // FCU: SDMMC1 1-bit (D0 PA10, CK PC12, CMD PD2)
if (card.init() == rtos::storage::SdStatus::Ok) {
    card.read(block, buffer);                 // whole 512-byte blocks, word-aligned buffer
    card.write(block, data);                  // returns once the card has programmed the data
}
```

## Protocol

- **Initialisation:** CMD0, CMD8 (version 2 cards echo the check pattern, version 1 cards don't answer), ACMD41 with HCS until the card is ready (up to about 1 s), CMD2, CMD3, CMD9 (the CSD gives the capacity, CSD 1.0 and 2.0), CMD7, CMD16 for byte-addressed SDSC cards. After that the transfer clock is switched on.
- **Addressing:** block numbers for SDHC/SDXC, byte addresses for SDSC. The caller always uses block numbers.
- **Transfers:** CMD17/CMD24 for one block, CMD18/CMD25 plus CMD12 for several. After a write, CMD13 polls until the card is back in the transfer state.
- **Errors:** `SdStatus` (timeout, CRC error, card error, no card, unsupported card, not ready). Partial blocks and ranges beyond the card are rejected before anything is sent.

## STM32H5 host controller

- **Configuration at compile time:** the clock dividers for identification (≤ 400 kHz) and transfer (≤ 25 MHz, default speed) are computed and checked from the kernel clock (PLL1 Q). On the FCU this gives 400 kHz and 25 MHz.
- **Data by IDMA:** the SDMMC's internal DMA moves data directly between the card and the caller's buffer, with no CPU copy and no FIFO handling.
- **Busy:** after R1b responses the driver polls the D0 line (STAR.BUSYD0).
- **Polled:** commands and data wait on the DWT cycle counter. A 512-byte block at 25 MHz on a 1-bit bus takes about 0.2 ms.

## FlashFs: a power-fail-safe file system in the MCU's flash

[include/rtos/fs/flash_fs.hpp](../include/rtos/fs/flash_fs.hpp) is the project's own file system for raw NOR flash, header only, on any `FlashMemory` (the MCU's flash through `flash::Region`, an SPI NOR, the RAM fakes of the tests). It has the same interface as `Fat` (the `FileSystem` concept: `Result<T>`, `Path`, `File`/`Directory` handles, the same errors), so code written against one runs on the other. Use it for recipes, missions and PLC sources in the MCU's own flash:

```cpp
namespace flash = rtos::port::stm32h5::flash;
using DataFlash = flash::Region<0x081C'0000, 256 * 1024, board::sysclk_hz>;  // last 32 sectors of bank 2
DataFlash region;
rtos::fs::FlashFs<DataFlash> fs{region};                     // header only, no library to link
if (!fs.mount()) { fs.format(); fs.mount(); }
if (auto f = fs.open("/missions/pick.msn", rtos::fs::replace)) {
    f->write(std::as_bytes(std::span(steps)));
}                                                            // closed: committed, all or nothing
```

- **Power loss:** every operation is atomic, and a file's changes become visible together at `File::sync()` or `close()` (the commit). Until then a power loss keeps the file exactly as it was committed last: no torn file, no tmp file and rename. `rename()` over an existing file replaces it atomically. A `close()` that fails (full volume, flash error) leaves the file as committed last.
- **Layout:** the volume is a log of records in a ring of erase blocks. A block starts with a header (magic `RFS1`, sequence number, oldest block in use); records are appended behind it, each with its own CRC-32 and padded to the program unit (16 bytes on the H5, 32 on the H7), so every unit is programmed once. Records: `Node` (a file or directory: parent, name, size, time stamp; the newest one of an id counts), `Data` (one chunk of a file, `FlashFsConfig::chunk_bytes`), `Epoch` (staged data before it can never be committed any more) and `Retire` (the oldest block is free).
- **Cleaning and wear levelling:** before the head reaches the tail, the tail's live records are copied to the head and the tail is retired. The blocks are used as a ring, so each one is erased once per round, whatever the application rewrites. Copies are idempotent: a power loss while cleaning only leaves duplicates. Two blocks stay free for the cleaner; a volume that is mostly full is cleaned often, so keep it below about three quarters.
- **RAM:** `mount()` scans the volume once and builds an index: per file or directory its newest record (`max_entries`), per chunk its committed and staged location (`max_chunks`), plus one chunk buffer per open file (`max_open_files`). Nothing is cached from the flash: reads go to the flash, which the MCU maps anyway. The defaults (512-byte chunks, 64 entries, 1024 chunks, 4 open files) take about 16 KB.
- **Limits:** names are case-sensitive; one thread per volume, no locks, no heap; a write may erase a block (about 2 ms for 8 KB on the H5; the CPU stalls if it runs from the same bank).

- **Flash programming** ([flash_program.hpp](../port/stm32h563/include/rtos/port/stm32h5/flash_program.hpp)): `flash::Writer` unlocks the flash for its lifetime. It erases 8 KB sectors and programs quad-words (16 bytes, once per erase), and invalidates the ICACHE afterwards. It refuses to work when the banks are swapped (SWAP_BANK). Erasing or programming the bank the CPU runs from stalls the CPU; a region in bank 2 keeps code in bank 1 running.
- **`flash::Region<Base, Bytes, CpuHz>`:** a data area checked at compile time to be whole sectors, inside one bank and inside the flash. Keep the image out of it with `rtos_add_firmware(... FLASH_DATA_START <Base>)`: the link fails if the code reaches into the area.

## Settings (NVS)

[include/rtos/storage/nvs.hpp](../include/rtos/storage/nvs.hpp) stores settings as `namespace.name` = value in the MCU's flash, like the NVS library of the ESP-IDF. The key carries the type and the default:

```cpp
inline constexpr storage::NvsKey<std::uint16_t>    mqtt_port{"mqtt.port", 1883};
inline constexpr storage::NvsKey<std::string_view> mqtt_host{"mqtt.host"};

flash::Region<0x0814'0000, 2 * flash::sector_bytes, board::sysclk_hz> region;   // two sectors or more
storage::Nvs nvs{region};
nvs.mount();
std::uint16_t port = nvs.get(mqtt_port);                  // the default until something was stored
std::array<char, 64> buffer;
std::string_view host = nvs.get(mqtt_host, buffer);
nvs.set(mqtt_port, 8883);                                 // NvsStatus::Ok, Full or Flash
nvs.erase(mqtt_port);                                     // back to the default
nvs.erase_namespace("mqtt");
```

- **Types:** integers, `bool`, enumerations, floating point, strings, and trivially copyable structs without padding. Another type for a key does not compile; a value that an older firmware stored with another type counts as not there.
- **Power loss:** every `set()` is atomic. Settings that must change together go into one struct.
- **Flash:** two areas, records are appended; a full area is erased after its newest values moved to the other one. Keep the image out of it with `FLASH_DATA_START`.
- **One thread** uses an `Nvs`. `set()` blocks while the flash programs, and sometimes erases (up to seconds on the STM32H7): not from the network thread.

Use `FlashFs` for files, `Nvs` for single values.

## File system: rtos::fs::Fat (FAT12/16/32 with long names)

[include/rtos/fs/fat.hpp](../include/rtos/fs/fat.hpp) is the project's own FAT, header only, on any `BlockDevice` ([block_device.hpp](../include/rtos/storage/block_device.hpp): an `SdCard`, a `FlashDisk`, a RAM disk). A PC reads and writes its cards and it reads theirs:

```cpp
rtos::fs::Fat<rtos::storage::SdCard<Host>> fs{card};
if (!fs.mount()) { /* a card is the user's to format; a fixed volume: */ fs.format(); fs.mount(); }
if (auto f = fs.open("/LOGS/Measurement 2026-12-02.csv", OpenMode::write | OpenMode::create | OpenMode::append)) {
    f->write(std::as_bytes(std::span(line)));
}                                              // closed (and synced) here
for (auto d = fs.open_directory("/LOGS"); d;) {
    auto e = d->next();
    if (!e || !*e) break;
    use((*e)->name(), (*e)->size);
}
```

- **API** ([error.hpp](../include/rtos/fs/error.hpp), [path.hpp](../include/rtos/fs/path.hpp), [types.hpp](../include/rtos/fs/types.hpp)): results are `rtos::fs::Result<T>` (`std::expected<T, Error>`); `File` and `Directory` are RAII handles (closing syncs); paths are absolute and normalized (`rtos::fs::Path`), a literal is checked at compile time - an invalid one does not compile. No current directory. The `FileSystem` concept describes the interface every rtos file system keeps.
- **Layout** ([fat_layout.hpp](../include/rtos/fs/fat_layout.hpp), all `constexpr`): FAT12/16/32 by cluster count; the first FAT partition of an MBR or a volume from sector 0; long names (VFAT, 255 UTF-16 units) and generated short names with `~n` tails and the NT lower-case bits (a lower-case 8.3 name needs no long entries); both FAT copies written; FSInfo (FAT32). `format()` follows Microsoft's cluster sizes and, from 64 MB, writes a partition table with the volume at 4 MB and the data region on a 4 MB boundary (as PCs format SD cards).
- **Caching:** `FatConfig::cache_sectors` sectors, write-back, least recently used. Whole sectors of a file go straight between the device and the caller's buffer, several blocks per command where clusters are contiguous, if the buffer is word-aligned and the device's DMA reaches it (`dma_reachable`); everything else goes through the cache. Nothing reaches the medium before `sync()`, `File::sync()`/`close()`, `unmount()` or an eviction.
- **Time stamps:** a `Clock` (`static DateTime now()`) as template argument; `from_unix_seconds()` converts UTC (SNTP).
- **One thread per volume**, no locks, no heap. FAT has no journal: a power loss can lose what was not synced; write a new file and `rename()` it over the old one (rename replaces), then `sync()`.
- **No exFAT:** SDXC cards (over 32 GB, exFAT from the factory) must be formatted as FAT32.

## Tests

- **Host** ([nvs_test.cpp](../tests/nvs_test.cpp)): every type across a restart, areas that fill up, a power loss at every flash operation.

- **Host** ([sd_card_test.cpp](../tests/sd_card_test.cpp)): the protocol against a simulated card. It covers SDHC, SDSC v2 and v1, a missing card, a card that never gets ready, programming polls after a write, multi-block transfers with CMD12, rejected ranges and CSD capacity.
- **Host** ([fat_test.cpp](../tests/fat_test.cpp), [fs_path_test.cpp](../tests/fs_path_test.cpp)): 
tos::fs::Fat on a RAM disk, every case for FAT12, FAT16 and FAT32: files across a remount, long and short names (8.3 with the NT lower-case bits, `~n` tails for many similar names), directories beyond one cluster, rename and move (also of directories), append/seek/truncate, large aligned and unaligned files with multi-block transfers, a full volume, open-file rules, handles after a remount, a full fixed root directory, MBR and label, a pulled card, an unformatted disk, every single failing disk command (reported by the call that met it), and 200 rounds of random corruption (every operation fails cleanly). Paths, the format plan per size, the name rules and DOS time are checked at compile time (`static_assert`).
- **Host** ([flash_disk_test.cpp](../tests/flash_disk_test.cpp)): `FlashDisk` on a simulated NOR flash, and FAT on it (sync reaches the flash, no unit programmed twice).
- **Renode** ([sdcard_test.py](../emulation/sdcard_test.py)): driver, protocol and file system against the SDMMC + card model with real image files ([Testing](testing.md#sd-card-test-renode)).
- **Host** ([flash_fs_test.cpp](../tests/flash_fs_test.cpp)): `FlashFs` on simulated NOR flash with the H5's and the H7's rules (erase to 0xFF, each program unit programmed once). It checks files and directories across a remount, every error, seek/truncate/append against a model, that changes appear only at the commit, rename-replace, wear levelling (every block erased within one of the others), a full volume, and a power loss after every single flash operation during rewrites, renames, removes and cleaning, also several in a row; every single read, program or erase that fails (reported, the other files stay intact); then random operations with power losses against a model on small volumes. Afterwards the volume always mounts, every file is as committed last, and the free space adds up.
- **Renode** (`ctest -R flashfs_renode`): [`fcu_flashfs`](../apps/flashfs/main.cpp) formats `FlashFs` in the last 256 KB of bank 2, writes a mission file and 200 counter rewrites (the ring goes round, sectors are cleaned and erased), remounts, reads back, and finds a block header in every sector of the flash.
