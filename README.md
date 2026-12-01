# bk7252-emulator

An emulator of the Beken BK7252 SoC (ARM968E-S) written in C++20 on top of
Unicorn. It runs unmodified firmware images: the bootloader and an
application from flash, plus images loaded to RAM, with the SPI flash, the
interrupt controller, the watchdog, two timers and two UARTs emulated. The
UARTs appear on the host as pseudo-terminals, so host tools such as the custom
SDK's `bkloader` talk to the emulator as they would to a board.

## Usage

### Build

Needs CMake 3.20 or later and a C++20 compiler; Unicorn, toml++ and doctest
are fetched at configure time.

```
cmake -S . -B build
cmake --build build -j
```

This produces `build/bkemu` and `build/unit_tests`.

### Run

```
build/bkemu BK7252 --load bootloader:firmware/bootloader_v0.1.0-2-g5ae564b-dirty_crc.bin --load app:firmware/app_crc.bin
```

`firmware/` holds ready-to-run images, so this works right after the build. The
camera application with its web page, a sensor on the I2C bus and a forwarded
port is started like this:

```
build/bkemu BK7252 \
  --load bootloader:firmware/bootloader_v0.1.0-2-g5ae564b-dirty_crc.bin \
  --load app:firmware/A9_B_V1_3-camera-v0.1.0-uart2_crc.bin \
  -p 8080:80 -p 2323:23 \
  --i2c1 hi704 \
  --uart2 stdio \
  --log-level dummy=warning
```

Once the line `associated with 'Beken-72838a'` has appeared, open
`http://127.0.0.1:8080/`; the application's shell is on UART2 (the terminal) and,
over the network, on port 2323. Ctrl-C stops the emulator.

`BK7252` names the profile `profiles/BK7252.toml`, found next to the
executable (`<exe>/../profiles`) or in the directory named by
`BKEMU_PROFILES`. `BK7252_4M` is the same chip with a 4 MiB flash; a profile
takes another as its base with `extends = "BK7252"` and lists only what it
changes (see `profiles/BK7252_4M.toml`); `BK7231_4M` does the same for
`BK7231`, and `BK7238` is `BK7231` with its own SAR ADC, PWM, ids and ITCM size.
`BK72XX` holds what the chips of the family share; it is not a chip
of its own, and each chip profile extends it.
`BK7252N` is a different chip (the vendor SDK's SOC_BK7252N); its profile is a
start, with stand-ins for the blocks whose registers differ from the BK7252
ones. `--load TARGET:FILE` places an image: `bootloader` (flash
offset 0) and `app` (flash offset 0x11000) take CRC-protected `_crc.bin`
images; `RAM`, `IRAM` and plain addresses are also accepted. On start the
emulator prints where its UARTs are connected:

```
UART1: /dev/pts/N
UART2: /dev/pts/M
```

UART2 carries the bootloader's console; open it with any terminal program or
pass its path to `bkloader --port`. `--uart NAME=stdio` connects the UART
module `NAME` of the profile to the emulator's own standard input and output
instead (`--uart1 stdio` and `--uart2 stdio` are shorthands for `UART1` and
`UART2`; the terminal is put in raw mode, and Ctrl-C stops the emulator instead of
reaching the firmware); `--uart NAME=/dev/ttyUSB0` connects it to a real serial port at
115200 baud instead, and `--uart NAME=none` attaches nothing to it (what the
firmware sends is dropped); `--i2c NAME=TYPE[@ADDRESS]` attaches a device (for example `hi704`)
to the I2C controller module `NAME` (`--i2c1 TYPE` and `--i2c2 TYPE` are the
shorthands for `I2C1` and `I2C2`); `--log-level NAME=LEVEL` sets the level (`debug`, `info`, `warning`,
`error` or `none`, which silences the logger) of one logger, for example
`--log-level bus=debug`, or of all of them with `--log-level all=debug`; later
options win. The I2C controllers log every transaction at `info` as one line from
the START to the STOP (`I2C1: START 0x30 W ACK, write 0x10 ACK, RESTART 0x30 R ACK,
read 0x5A ACK 0x5B NACK, STOP`), and each bus event and register write at `debug`. The emulator runs until it receives SIGINT or SIGTERM.

### Configuration

`--print-config` prints the configuration the emulator would start with and
exits without running it, like `docker compose config`. The blocks are `flash`
(the file it is mounted on and the loads that go into it, with alias, offset,
size and file), `memory` (the loads that go to RAM hang below their region),
`peripherals` (every module with its address ranges, log level and what is
attached: the host end of a UART, the I2C devices) and `network`:

```
build/bkemu BK7252 --flash-mount flash.bin --load bootloader:boot.bin --load app:app.bin --print-config
```

It needs the same profile and `--load` options as a run, and checks the names
in `--uart`, `--i2c` and `--flash-mount` against the profile.

### Flash file

Without options the flash lives in memory and is gone when the emulator stops.
`--flash-mount FILE` keeps it in `FILE`, like a virtual machine disk:

```
build/bkemu BK7252 --flash-mount flash.bin --load bootloader:... --load app:...
build/bkemu BK7252 --flash-mount flash.bin
```

With an existing flash file no `--load` is needed: the second run boots
whatever the file holds. A new file is blank, so creating one takes a `--load`.

A missing file is created with the size of the flash (erased, all `0xFF`); an
existing one must have that size and is what the flash holds at start. The
loads are applied after the file is mounted, and every load, page program and
erase is written to the file at once, so it survives even a killed emulator. A
load that finds its image in the file already says so in the log. The file is
the physical image with the CRC bytes, like the `_crc.bin` files, and is locked
while an emulator uses it. `--flash-mount NAME=FILE` picks the flash module
`NAME` when a profile has more than one.

The block protection bits of the flash status register are kept and read
back, but by default they protect nothing: every flash chip maps them to
address ranges in its own way, and firmware that protects the code and then
writes its data at the end of the flash would see the write refused. A change
of the status registers is a warning in the log. `emulate_protection = true` in
the parameters of a profile's flash module makes set BP bits refuse page
programs and erases over the whole flash.

### Encrypted images and the eFuse

The flash controller decrypts what the CPU reads through the XIP window with a
key from eFuse bytes 0..15; reads, programs and erases through the flash
registers see the physical bytes. A blank eFuse turns the cipher off. Images
from Tuya devices, for example, are encrypted, and only in the CRC-framed XIP
part: the data at the end of the flash is stored as it is.

Without options the emulator looks for the vector table every Beken image
starts with, plain or under a known key (for now the Tuya one), and puts the
key it finds into the eFuse; an image that matches no key gets a warning.
`--efuse` gives the eFuse contents instead:

```
build/bkemu BK7252 --load bootloader:dump.bin --efuse efuse.bin
build/bkemu BK7252 --load bootloader:dump.bin --efuse 93b00f51dceacba37ea1935903ebadc7
build/bkemu BK7252 --load bootloader:dump.bin --efuse key:510fb093,a3cbeadc,5993a17e,c7adeb03
```

A file is an eFuse dump of up to 32 bytes; hex digits are the bytes from byte
0 on; `key:` gives just the key as the four words tools print, the rest of the
eFuse blank. The key is taken at every reset, as the chip does when it starts.
A firmware write to the eFuse sets bits for good, so each one is a warning in
the log; the eFuse is not saved when the emulator stops.

### WiFi

The WiFi MAC (module `MAC`) is an open access point to the firmware. With
`-p`/`--publish` or `--ssid` the emulator adds a virtual client of that access
point: it joins the firmware's network, takes an address from the firmware's
DHCP server and forwards host ports to the firmware.

```
build/bkemu BK7252 --load ... -p 8080:80 -p 127.0.0.1:5353:53/udp --ssid mycam
```

`-p [HOST_IP:]HOST_PORT:GUEST_PORT[/tcp|/udp]` (repeatable) listens on the host
address (default `127.0.0.1`, protocol `tcp`) and forwards every connection or
datagram to the firmware's GUEST_PORT. The emulator prints one line per publish
(`tcp 127.0.0.1:8080 -> guest port 80`) before the UART lines. A TCP client that
connects before the firmware has an address waits up to 30 s of emulated time,
then is dropped with a warning. `--ssid NAME` makes the client join only the
access point called NAME (default: the first open network it sees). Secured
networks are not joined. `--log-level wifi=debug` and `--log-level net=debug` show the
register accesses and the network's own debug messages.

For firmware that joins a network as a station, `--wifi-ap SSID` runs a
virtual access point instead (BSSID `02:00:00:00:00:02`) with a router behind
it on `10.0.2.0/24`: its DHCP server gives the firmware `10.0.2.15` (mask
`255.255.255.0`, lease one day), and the gateway `10.0.2.2` answers ARP and
ping and is the firmware's DNS server. `-p` works the same way in this role:
host connections reach the firmware from `10.0.2.2`. The firmware has no
internet access unless `--wifi-internet` is given (see below): without it
traffic beyond the LAN is dropped, and DNS queries get NXDOMAIN (but see
`--dns` and `--reverse` below).

```
build/bkemu BK7252 --load ... --wifi-ap TESTNET --wifi-password 12345678 --wifi-internet -p 18080:80
```

The network is open unless `--wifi-password PASS` (8 to 63 characters) is
given, which makes it WPA2-PSK (CCMP); a station with a wrong password fails
the 4-way handshake, and the log says so. `--wifi-channel N` (1 to 13, default
1) picks the channel; the access point is heard only while the firmware's radio
is tuned to it. `--wifi-ap` and `--ssid` exclude each other.

With `--wifi-internet` (it needs `--wifi-ap`) the router gives the firmware
internet access. Its TCP connections and UDP
datagrams to addresses outside the LAN are made again from ordinary sockets of
the emulator process (NAT), so the host and the network see plain outgoing
connections of the emulator; nothing needs root. DNS queries to `10.0.2.2` are
relayed to the first IPv4 `nameserver` of the host's `/etc/resolv.conf`. The
gateway is not a door to the host: apart from published ports, TCP to
`10.0.2.2` is reset and UDP to it other than DHCP and DNS is dropped, and the
host's loopback (`127.0.0.0/8`) cannot be reached. The host's other addresses,
such as its LAN address, are reached like any internet host, and so are
link-local addresses (`169.254.0.0/16`, e.g. a cloud metadata service at
`169.254.169.254`): only loopback and the gateway are closed. The log names the
first TCP or UDP connection to each remote address once (`firmware connects to
203.0.113.10:80 (tcp)`), and the DNS relay's upstream once (`DNS relayed to
127.0.0.53:53`). A DNS server that refuses the queries or never answers them
is reported with one warning.

Ping to an internet address works too: the echo request is sent on an
unprivileged ICMP socket of the emulator, which the kernel allows only for the
groups in `net.ipv4.ping_group_range`. Many systems default to `1 0` (nobody);
then the first ping logs a warning and gets no reply. To allow your group:
`sudo sysctl -w net.ipv4.ping_group_range="0 2147483647"`.

The emulator runs the firmware about ten times slower than real time, so a
join takes tens of seconds, and a remote server sees a slow client.

Firmware that runs its own access point next to the station on another channel
switches its radio between the two, and many frames can then be lost (25 to
100% ping loss per run was measured with such firmware); putting
`--wifi-channel` on the channel of the firmware's own access point avoids the
switching. `--log-level net.ap=debug`, `--log-level net.router=debug` and
`--log-level net.nat=debug` show the access point's, the router's and the NAT's
messages.

### DNS overrides and host servers

With `--wifi-ap` the router logs every DNS query of the firmware at info
(logger `net.router`): `DNS query v720.naxclow.com A -> 10.0.2.2 (override)`,
`... -> relayed` or `... -> NXDOMAIN (no internet)`. Queries to port 53 of any
address, not only the gateway, are handled, so a resolver address built into
the firmware works too. Without `--wifi-internet` a name the router does not
know gets NXDOMAIN at once, and the first connection, datagram or ping to each
outside address is logged as dropped (`firmware connects to
203.0.113.10:443 (tcp): dropped, no internet`); a connection to a gateway port
nothing serves is logged once per port as refused.

`--dns NAME=IP` (repeatable) answers queries for NAME, in any case, with the
IPv4 address IP; `--dns '*=IP'` answers every other name. Other record types of
such a name get an empty answer. It works with or without `--wifi-internet`.

`--reverse [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT` (repeatable; TCP by
default) is the reverse of `-p`: the firmware's connections (or datagrams) to
the gateway `10.0.2.2:GUEST_PORT` are made again from a socket of the emulator
to HOST_IP:HOST_PORT, the host's loopback included, with or without
`--wifi-internet`. Together they let a server on the host play the firmware's
cloud, without the firmware reaching the real one:

```
build/bkemu BK7252_4M --load bootloader:dump.bin --uart2 stdio \
  --wifi-ap sandbox --wifi-password 77100000 --wifi-channel 6 \
  --dns '*=10.0.2.2' --reverse 80:127.0.0.1:8080 --reverse 1883:127.0.0.1:1883
```

### Capturing the WiFi traffic

`--pcap FILE` (with `--wifi-ap`, `--ssid` or `-p`) records the 802.11 frames
the firmware sends and receives: link type 802.11 plus radiotap, which names
the channel the firmware's radio is on once it is known. Beacons, probes,
authentication, association, the WPA2 handshake and the data frames are all
there. The emulated MAC does not encrypt, so data frames are plain and
Wireshark shows the IP traffic without a key. Timestamps are device time,
counted from zero. Every frame is written at once, so a file can be followed
while the emulator runs. Wireshark reads a named pipe live:

```
mkfifo /tmp/bk.cap
wireshark -k -i /tmp/bk.cap &
build/bkemu BK7252 --load ... --wifi-ap TESTNET --pcap /tmp/bk.cap
```

Opening a pipe waits for its reader, and the emulator says so. If the reader
goes away, the capture stops with one warning and the emulator carries on.

### BLE

The BLE 4.2 core of the BK7252 and BK7231 profiles (module `BLE`) has no
radio: a BLE stack starts, advertises into nothing and never sees a peer. Its
registers read back what was written, its timer counts with the device time and
its exchange memory is RAM, so firmware that waits for the BLE timer or keeps
its BLE state there gets past it.

### Deep sleep

When the firmware puts the chip into deep sleep, the chip powers down until a
wake-up, and the wake-up (GPIO, RTC) is not emulated: the emulator prints
`The firmware put the chip into deep sleep; ... stopping.` and exits with
status 0. Firmware often does this when a battery check reads low; the SAR ADC
has no analog input, so its profile parameter `sample` stands for the battery.
Its value, 3200, was found by trial: with it the vendor camera firmware (built
from the vendor SDK) does not go into deep sleep at start.

### Stopping and looking at the machine

A run ends at the first stop condition that comes true, and the stop report on
stderr then starts with the condition (`stopped: breakpoint at 0x00010000`):

- `--break ADDR` (or `--stop-at ADDR`, repeatable) stops before the instruction at
  ADDR runs; bit 0, the Thumb bit, is ignored.
- `--stop-after-ms N` stops when N ms of device time have passed.
- `--stop-on-uart [NAME=]TEXT` (repeatable) stops once the firmware has written
  the last byte of TEXT to the UART module NAME, or to any UART. The stop comes a
  few instructions after that write, at the next branch at the latest: stopping
  in the middle of the write would make it happen twice when the program goes on.
  The host may not have the last bytes yet.

`--show-mem ADDR:LEN` (repeatable, up to 1 MiB) adds a hex dump of RAM or of the
flash window to the stop report. Peripheral registers are not read, since
reading some of them has effects.

`--dump REGION:FILE` (repeatable) writes a part of the machine to FILE when the
run ends: a RAM region of the profile by name (`RAM1`, `TCM`), a flash module by
name (`FLASH`: the physical contents with the CRC bytes, like the `_crc.bin`
files) or `FLASH.logical`: the data bytes of every block without the CRC,
decrypted, as the CPU sees them through the flash window, for the whole flash.
Physical offset P is logical offset `P / 34 * 32 + P % 34`. `--dump
ADDR:LEN:FILE` writes LEN bytes of RAM or of the flash window from ADDR.

```
build/bkemu BK7252 --load bootloader:dump.bin --uart2 stdio \
  --stop-on-uart "App verify failed" --show-mem 0x400000:64 \
  --dump FLASH.logical:flash.bin --dump RAM1:ram.bin
```

### Watching accesses

`--watch SPEC` (repeatable) logs every access SPEC covers as a line of the logger
`watch`, at info, with the pc and lr of the instruction that made it. SPEC is
`ADDR[:LEN]` (LEN 4 by default), a RAM region of the profile, a module (all its
ranges, a flash with its window) or `MODULE.RANGE` (`SCTRL.regs`, `FLASH.xip`),
followed by `:r`, `:w` or `:rw` (default) to pick the direction. Covered are:

- peripheral registers and RAM mirrors: `w4 0x0080210C UART1.regs+0x0C = 0x00000078 by pc ...`;
- RAM, and reads of the flash window, with the logical and the physical
  address: `r4 0x00010024 FLASH.xip logical 0x010024 physical 0x011026 = ...`;
- bus master (DMA) accesses, a line per chunk with the bytes;
- the commands of a flash whose registers are watched, with the physical and
  logical address and the FIFO words a READ filled or a PP took:
  `FLASH READ at physical 0x00FEA0 (logical 0x00EFA6), FIFO from physical 0x00FEA0: 62380000 ...`.
  A READ fills the FIFO with the 32 physical bytes from the given address
  rounded down to a multiple of 32, CRC bytes included.

A watch on RAM or on the flash window hooks every load and store of the CPU
(measured: a few percent slower). `--watch-stop` ends the run at the first access
a watch logs, a few instructions after it.

Example: which flash bytes a bootloader's OTA check reads before it prints
`App verify failed`:

```
build/bkemu BK7252 --load bootloader:dump.bin --uart2 stdio --watch FLASH.regs:w \
  --stop-on-uart "App verify failed" --dump FLASH.logical:flash.bin 2> watch.log
grep READ watch.log
```

The `w` keeps only the commands and the register writes; drop it to see every
word read from the FIFO as well. The READ lines then show where the bootloader
looks for each partition's RBL header (an RT-Thread OTA bootloader reads its
partition table and searches back from the end of each partition), and the
logical addresses can be looked up in `flash.bin`.

### Debugging with gdb

`--gdb [HOST:]PORT` serves the GDB remote protocol (on 127.0.0.1 by default);
`--gdb-wait` halts the machine at reset until a client connects. Any gdb with
ARM support works, for example `gdb-multiarch` or `arm-none-eabi-gdb`:

```
build/bkemu BK7252 --load bootloader:dump.bin --uart2 stdio --gdb 3333 --gdb-wait
gdb-multiarch -ex "target remote :3333"
(gdb) break *0x9246
(gdb) continue
(gdb) watch *(int *)0x400010
(gdb) monitor report
```

With `--gdb` a stop condition (`--break`, `--stop-on-uart`, `--stop-after-ms`,
`--watch-stop`) halts the machine for the client instead of ending the run, and
when no client is connected the machine waits for one. Ctrl-C in gdb halts it
too. While it is halted, device time stands still. The client sees r0-r12, sp,
lr, pc and cpsr of the current mode; it reads RAM and the flash window and
writes RAM (peripheral registers are not read, since reading some of them has
effects). Breakpoints are free; watchpoints (`watch`, `rwatch`, `awatch`) stop a
few instructions after the access, at the next branch at the latest, and gdb
reports the instruction it stopped at. A step can enter an interrupt handler
when an interrupt is pending, as the chip would. `monitor report` prints the
stop report, `monitor time` the device time; `kill` ends the run, `detach`
lets it run on.

### Tracing execution

- `--trace-calls` logs every call (BL, BLX), return (BX lr, MOV pc, lr, POP or
  LDM with pc, LDR pc from the stack) and exception entry, indented by the call
  depth: `call      0x000009E0 -> 0x000015C4`. A call is seen when a translated
  block that ends in one of these instructions is followed by a jump, so a
  call through a computed branch (`MOV pc, rX`) is not one.
- `--trace-pc FROM:TO` (repeatable) logs every instruction run in [FROM, TO) with
  its opcode: `pc 0x00009246 4EFD`.
- `--trace-file FILE` writes both to FILE instead of the logger `trace`.
- `--hits FILE` writes, when the run ends, how many times each translated block
  started, one `0xADDRESS COUNT` line each: a profile of where the time went.

Each of them calls out of the emulated code, `--trace-calls` and `--hits` at
every block, so the run gets slower (`--trace-calls`: about 3.5 times, measured
on a vendor bootloader and application).

```
build/bkemu BK7252 --load bootloader:dump.bin --uart2 stdio --trace-calls \
  --trace-file calls.txt --hits hits.txt --stop-on-uart "App verify failed"
sort -k2 -n -r hits.txt | head
```

### Reproducible runs

The emulation itself is deterministic: device time is counted in instructions,
not taken from the host clock; the emulator runs in one thread; the TRNG is a
counter; and the varying slice length that lets masked interrupts be taken
comes from a fixed seed. Two runs of the same images with the same options
therefore give the same UART output, logs, traces and memory, so their logs
can be compared with `diff` (a unit test checks this with the images in
`firmware/`).

What comes from the host is not, and makes runs differ:

- bytes typed or sent into a UART (a pty, stdio or a serial port) reach the
  firmware at whatever device time the emulator reads them;
- the WiFi network (`-p`, `--ssid`, `--wifi-ap`) polls the host's sockets by
  wall-clock time, and its peers answer when they do;
- the virtual access point draws its WPA2 keys and nonces from the host's
  random device, unless `--seed N` gives it a seeded generator.

For a run to repeat, use `--uart NAME=none` or `stdio` without typing, and no
network options, or a network with `--seed` and no outside traffic.

### Known limitation: start the host tool after the app banner

Start `bkloader` (or anything that sends input at once) only after the app's
banner, e.g. `RAM loader shell is ready.`, has appeared on UART2. Input sent
while the bootloader hands over to the app is kept and read later by the app,
which then prints stale `>` prompt lines; `bkloader` can take one of them for
the bootloader prompt and fail its baud-rate switch. Whether a chip behaves
the same is not established (the emulator buffers UART input without a depth
limit, a chip has a finite RX FIFO). See `tests/firmware/README.md`.

### Tests

```
ctest --test-dir build                 # unit tests and firmware checks
BKLOADER=/path/to/bkloader tests/firmware/run_all.sh
```

The firmware checks need the images in `firmware/` and the path of the custom
SDK's `bkloader` in `BKLOADER`; without the latter the `firmware` test is
reported as skipped. `tools/measure_speed.sh` reports
emulation speed. Details in `tests/firmware/README.md`.
