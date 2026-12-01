#pragma once

#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "app/efuse_option.h"
#include "debug/debugger.h"
#include "core/loader.h"
#include "core/log.h"
#include "net/forwarder.h"

namespace bk {

// A bad command line.
struct CliError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Where `--gdb` listens.
struct GdbAddress {
    std::string host = "127.0.0.1";
    uint16_t    port = 0;
};

struct CliOptions {
    std::string           profile;
    std::vector<LoadSpec> loads; // command-line order
    // `--log-level NAME=LEVEL` in command-line order: a logger suffix or "all", and its level.
    std::vector<std::pair<std::string, Level>> log_levels;
    // Host end per UART module name (pty, stdio or a device path). UARTs
    // without an entry get a pty; names are checked against the profile later.
    std::map<std::string, std::string> uart;
    // (I2C controller module name, device spec TYPE[@ADDRESS]) in command-line
    // order; names and specs are checked later.
    std::vector<std::pair<std::string, std::string>> i2c;
    // `--flash-mount [NAME=]FILE` in command-line order: (flash module name or
    // empty for the profile's only flash, file). Names are checked later.
    std::vector<std::pair<std::string, std::string>> flash_mounts;
    // `--efuse`: what the eFuse holds at start; without it the key of the
    // flash cipher is detected from the image.
    std::optional<EfuseSpec> efuse;
    // `-p`/`--publish`, in command-line order.
    std::vector<Publish> publish;
    // `--ssid`: the only network the virtual station joins.
    std::optional<std::string> ssid;
    // `--wifi-ap`: the SSID of a virtual access point the firmware joins as a
    // station; `--wifi-password` makes it WPA2-PSK, `--wifi-channel` sets its channel.
    std::optional<std::string> wifi_ap;
    std::optional<std::string> wifi_password;
    unsigned                   wifi_channel = 1;
    // `--pcap FILE`: record the WiFi frames in a pcap file or named pipe.
    std::optional<std::string> pcap;
    // `--wifi-internet`: the virtual router lets the firmware reach the internet (NAT).
    bool wifi_internet = false;
    // `--print-config`: print the configuration the emulator would start with and exit.
    bool print_config = false;
    // `--break ADDR` (or `--stop-at`), in command-line order.
    std::vector<uint32_t> breakpoints;
    // `--stop-after-ms N`: device time at which the run ends.
    std::optional<uint64_t> stop_after_ms;
    // `--stop-on-uart [NAME=]TEXT`: (UART module name or empty for any, text).
    std::vector<std::pair<std::string, std::string>> stop_on_uart;
    // `--show-mem ADDR:LEN`: (address, length) printed when the run ends.
    std::vector<std::pair<uint32_t, uint32_t>> show_mem;
    // `--dump REGION:FILE` or `--dump ADDR:LEN:FILE`, written when the run ends.
    std::vector<DumpSpec> dumps;
    // `--watch (NAME|ADDR[:LEN])[:r|w|rw]`, in command-line order.
    std::vector<WatchSpec> watches;
    // `--watch-stop`: the first access a watch logs ends the run.
    bool watch_stop = false;
    // `--gdb [HOST:]PORT`: run a GDB server; `--gdb-wait`: halt at reset until a client connects.
    std::optional<GdbAddress> gdb;
    bool                      gdb_wait = false;
    // `--trace-calls`, `--trace-pc FROM:TO` ([FROM, TO)), `--trace-file FILE`, `--hits FILE`.
    bool                                       trace_calls = false;
    std::vector<std::pair<uint32_t, uint32_t>> trace_pc;
    std::optional<std::string>                 trace_file, hits_file;
    // `--seed N`: the seed of the virtual access point's keys and nonces.
    std::optional<uint64_t> seed;
    // `--dns NAME=IP`: (name or "*", IPv4 address in host order), in command-line order.
    std::vector<std::pair<std::string, uint32_t>> dns;
    // `--reverse [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT`.
    struct Reverse {
        bool     udp        = false;
        uint16_t guest_port = 0;
        uint32_t host       = 0;
        uint16_t host_port  = 0;
    };
    std::vector<Reverse> reverse;
    // -h/--help: print usage() and exit; nothing else is set.
    bool help = false;
};

// PROFILE [--load TARGET:FILE]... [--log-level NAME=LEVEL]... [--uart NAME=SPEC]...
//         [--i2c NAME=TYPE[@ADDRESS]]... [-p [HOST_IP:]HOST_PORT:GUEST_PORT[/tcp|/udp]]...
//         [--ssid NAME | --wifi-ap SSID [--wifi-password PASS] [--wifi-channel N] [--wifi-internet]]
//         [--pcap FILE] [--flash-mount [NAME=]FILE]... [--efuse FILE|HEX|key:W0,W1,W2,W3]
//         [--print-config] [--break ADDR]... [--stop-after-ms N] [--stop-on-uart [NAME=]TEXT]...
//         [--show-mem ADDR:LEN]... [--dump (REGION|ADDR:LEN):FILE]...
//         [--watch (NAME|ADDR[:LEN])[:r|w|rw]]... [--watch-stop] [--gdb [HOST:]PORT [--gdb-wait]]
//
// `--gdb` takes a port 1-65535 and an IPv4 address (127.0.0.1 by default).
//         [--trace-calls] [--trace-pc FROM:TO]... [--trace-file FILE] [--hits FILE]
//
// `--trace-file` needs `--trace-calls` or `--trace-pc`.
//         [--seed N] [--dns NAME=IP]... [--reverse [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT]...
//         (all three need --wifi-ap)
// In `--watch` LEN is 4 and the mode rw by default; names are checked later.
// `--watch-stop` needs a `--watch`.
// In `--dump` a value that starts with a digit is ADDR:LEN:FILE, any other
// is REGION:FILE, split at the first `:`; the region name is checked later.
// Addresses and lengths are decimal or hex with 0x. In `--stop-on-uart` the
// text before the first `=` is a UART name when it is letters, digits and
// underscores, as in `--flash-mount`.
// `--uart1 SPEC` and `--uart2 SPEC` mean `--uart UART1=SPEC` and
// `--uart UART2=SPEC`; `--i2c1 TYPE[@ADDRESS]` means `--i2c I2C1=TYPE[@ADDRESS]`, and likewise `--i2c2`.
// In `--flash-mount`, text before the first `=` is a module name only when it
// is letters, digits and underscores; otherwise the whole value is the file.
// Long options also take `--opt=value`. `--log-level` is repeatable; LEVEL is
// debug, info, warning, error or none in any letter case. At least one `--load`
// or `--flash-mount` is needed. Throws CliError, e.g. `at least one --load or
// --flash-mount is required`, `--uart needs NAME=SPEC`, `--log-level needs
// NAME=LEVEL` or `--i2c needs NAME=TYPE[@ADDRESS]`; a
// bad `--publish` gives the message of parse_publish and a bad `--efuse` that
// of parse_efuse; `--efuse` may be given once. `--wifi-password` and
// `--wifi-channel` and `--wifi-internet` need `--wifi-ap`, which excludes `--ssid`. Whether the
// profile has a MAC to publish to is checked later.
// `-h`/`--help` stops parsing at once and returns with `help` set; no profile
// or load is needed then.
CliOptions parse_cli(int argc, char **argv);

// The text printed for --help; ends with a newline.
std::string usage();

} // namespace bk
