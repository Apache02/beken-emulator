# AGENTS.md

Guidance for coding agents working in this repository. `README.md` is the user
manual (options, profiles, WiFi, eFuse); this file covers how to work on the
code. Read both before a change.

## What this is

An emulator of the Beken BK7252 SoC family (ARM968E-S) in C++20 on top of
Unicorn. It runs unmodified firmware: a bootloader and an application from
flash, or images loaded to RAM. Chips are described by TOML profiles in
`profiles/`; peripherals are C++ modules wired up by the profile.

## Build and test

```
cmake -S . -B build
cmake --build build -j
ctest --test-dir build                       # unit tests (+ firmware checks, skipped without BKLOADER)
build/unit_tests -tc='*gdma*'                # one group of doctest cases
BKLOADER=/path/to/bkloader tests/firmware/run_all.sh
```

- Dependencies (Unicorn, toml++, doctest) come from CMake FetchContent
  (`cmake/deps.cmake`), never from system packages.
- Any build directory works (`build/`, `cmake-build-release/`, ...). A stale
  one is not a problem to report.
- Every change keeps `ctest` green. A behaviour change comes with a unit test in
  `tests/unit/test_<module>.cpp`; a new test file is added to `unit_tests` in
  `CMakeLists.txt`, a new source to `bk_core`.
- Tests assert on state and on what the firmware sees, not on log text.

## Layout

| Path | Contents |
| ---- | -------- |
| `src/core/` | machine, scheduler (device time), profile loader, image loader, logging, `Module` interface (`module.h`) |
| `src/cpu/`, `src/bus/` | Unicorn wrapper; address decoding to modules, RAM and XIP |
| `src/periph/` | one module per hardware block; chip variants as `<block>_<chip>.cpp` (e.g. `saradc_bk7238`) |
| `src/periph/wifi/` | WiFi MAC and frame engine |
| `src/i2c/` | I2C devices (sensors) attached with `--i2c` |
| `src/net/` | virtual station, IP stack, port forwarding, pcap; `router/` is the virtual access point, DHCP/DNS and NAT |
| `src/debug/` | stop conditions, watches, dumps (`debugger`), GDB remote stub (`gdb`), call/pc tracing and block counts (`tracer`) |
| `src/app/` | CLI, module registry (`registry.cpp` maps a profile `type` to a class), `--print-config`, stop report |
| `profiles/` | chip profiles; `BK72XX` is the shared base, chips `extends` it and list only what differs |
| `tests/unit/` | doctest unit tests |
| `tests/firmware/` | acceptance checks that drive real firmware over UART2 |
| `firmware/` | ready-to-run images used by the README and the checks |
| `docs/` | `hardware-questions.md` (open questions for the real chip), hardware reports |

## Adding or changing a peripheral

1. Implement the block as a `Module` in `src/periph/`. Register offsets and bit
   meanings come from the vendor SDK or the custom SDK sources; say which in a
   comment.
2. Register its `type` in `src/app/registry.cpp` and read its parameters there.
3. Wire it in the profile (base address, interrupt line, parameters). Prefer a
   change in the most specific profile; touch `BK72XX` only for what the whole
   family shares.
4. A block that is not emulated yet is a `dummy` module: registers read back
   what was written and every access is logged with `pc` and `lr`. The dummy log
   is the first place to look for what a firmware expects.
5. Behaviour that is assumed but not measured goes into
   `docs/hardware-questions.md`.

## Investigating factory firmware

Factory (vendor- or OEM-built) dumps are the main source of fixes on
`fix/factory-firmware`-style branches. Workflow:

- Dumps read from the chip are the physical flash image with CRC bytes, as the
  `_crc.bin` files: load them as they are with `--load bootloader:dump.bin`, or
  keep them with `--flash-mount`. Strip the CRC before disassembling them with
  `objdump`.
- Encrypted images: the emulator detects known keys; otherwise pass the eFuse
  with `--efuse` (see README).
- Start with `--print-config` to check the profile, then run with
  `--log-level all=info` or a focused `--log-level NAME=debug`. When the run
  stops, the stop report shows the CPU state and pending interrupts.
- Narrow it down with the debug options (README, "Stopping and looking at the
  machine" onwards): `--stop-on-uart`/`--break` to stop where it goes wrong,
  `--watch` to see which registers or flash bytes the firmware touches,
  `--dump FLASH.logical:FILE` for the flash as the CPU sees it,
  `--trace-calls` for the call path, `--gdb` to step through it.
- Check the image against the profile: a partition table laid out for a 4 MiB
  flash needs the `_4M` profile, even when the dump is 2 MiB.
- Typical causes of a hang: a status bit the firmware polls that a module never
  sets, an interrupt nobody raises, a block still covered by a `dummy`, or a
  chip variant whose registers differ from the BK7252 ones (that variant gets
  its own module and profile entry, it does not get special cases in the BK7252
  module).
- Fix the emulator, never the firmware. Each fix is its own commit with a test
  that reproduces the firmware's access pattern without needing the dump.
- Dumps and decrypted images are not committed (`*.bin` is ignored); do not add
  them to `firmware/` unless asked.
- When the right behaviour is unclear, it can be checked on a real board with a
  test built from the custom SDK. Ask the user before relying on that.

## Conventions

- Everything in the repository is in English: code, comments, docs, commit
  messages.
- Formatting: `.clang-format` (LLVM based, 4 spaces, 120 columns) and
  `.editorconfig`. Check with `clang-format --dry-run --Werror` on the changed
  files.
- Commits: Conventional Commits (`feat:`, `fix:`, `refactor:`, `docs:`,
  `test:`), the subject a plain sentence about the behaviour, e.g.
  `fix: end a JPEG frame only after the DMA has taken its last burst`.
- Log lines about CPU accesses end with `by pc 0x..., lr 0x...` (`by_site()`).
- "custom SDK" is the user's own BK7252 SDK; "vendor SDK" is Beken's. Name the
  right one when citing a fact. Local paths to either SDK, to other projects
  or to reference material never go into the repository; they live only in the
  git-ignored `docs/local/`.
- The project is self-contained: no references to other emulators or to
  outside documents that are not public.
- Update `README.md` when a user-visible option or behaviour changes.
