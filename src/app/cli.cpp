#include "app/cli.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <optional>
#include <string_view>

namespace bk {

namespace {

// The NAME of a NAME=VALUE: the text before the first '=' when it is a module
// name (letters, digits, underscores), otherwise empty.
std::string name_prefix(const std::string &v) {
    auto eq = v.find('=');
    if (eq == std::string::npos || eq == 0) return {};
    for (size_t i = 0; i < eq; ++i)
        if (!std::isalnum(static_cast<unsigned char>(v[i])) && v[i] != '_') return {};
    return v.substr(0, eq);
}

// A dotted IPv4 address in host order.
std::optional<uint32_t> parse_ipv4(const std::string &text) {
    in_addr a{};
    if (::inet_pton(AF_INET, text.c_str(), &a) != 1) return std::nullopt;
    return ntohl(a.s_addr);
}

// A port 1-65535 in decimal.
std::optional<uint16_t> parse_port(const std::string &text) {
    if (text.empty() || text.size() > 5 ||
        !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    const unsigned long v = std::stoul(text);
    if (v == 0 || v > 65535) return std::nullopt;
    return static_cast<uint16_t>(v);
}

// A number in decimal or in hex with 0x, up to `max`.
uint64_t parse_number(const std::string &opt, const std::string &text, uint64_t max = 0xFFFFFFFF) {
    const bool        hex    = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const std::string digits = hex ? text.substr(2) : text;
    if (digits.empty() || digits.size() > 16 || !std::all_of(digits.begin(), digits.end(), [hex](char c) {
            return hex ? std::isxdigit(static_cast<unsigned char>(c)) != 0 : (c >= '0' && c <= '9');
        }))
        throw CliError(opt + ": bad number '" + text + "'");
    const uint64_t v = std::stoull(digits, nullptr, hex ? 16 : 10);
    if (v > max) throw CliError(opt + ": " + text + " is too large");
    return v;
}

} // namespace

std::string usage() {
    return "Usage: bkemu PROFILE (--load TARGET:FILE | --flash-mount [NAME=]FILE)... [options]\n"
           "\n"
           "Runs firmware in an emulated BK7252. Prints the host end of each UART\n"
           "(for example `UART2: /dev/pts/7`) and runs until SIGINT or SIGTERM.\n"
           "\n"
           "Arguments:\n"
           "  PROFILE              Chip profile name in upper case (for example BK7252);\n"
           "                       read from <PROFILE>.toml in the profile directory\n"
           "\n"
           "Options:\n"
           "  --load TARGET:FILE   Load an image before start; repeatable, at least one is\n"
           "                       required unless --flash-mount names an existing file.\n"
           "                       TARGET is a profile alias (for example bootloader,\n"
           "                       app, RAM, IRAM) or an address\n"
           "  --log-level NAME=LEVEL\n"
           "                       Set the level of the logger NAME (for example bus,\n"
           "                       net.stack) or of every logger with `all`; LEVEL is\n"
           "                       debug, info, warning, error or none; repeatable\n"
           "  --uart NAME=SPEC     Host end of the UART module NAME from the profile:\n"
           "                       pty (default), stdio, none (nothing attached) or a serial\n"
           "                       device path such as /dev/ttyUSB0 (115200 baud);\n"
           "                       repeatable\n"
           "  --uart1 SPEC         Same as --uart UART1=SPEC\n"
           "  --uart2 SPEC         Same as --uart UART2=SPEC\n"
           "  --i2c NAME=DEVICE    Attach a device to the I2C controller module NAME of the\n"
           "                       profile; DEVICE is TYPE or TYPE@ADDRESS (7-bit, 0x08-0x77),\n"
           "                       for example hi704; repeatable\n"
           "  --i2c1 DEVICE        Same as --i2c I2C1=DEVICE\n"
           "  --i2c2 DEVICE        Same as --i2c I2C2=DEVICE\n"
           "  --flash-mount [NAME=]FILE\n"
           "                       Keep the flash in FILE, like a virtual machine disk:\n"
           "                       created with the size of the flash if missing, every\n"
           "                       --load and every write of the firmware goes to it at\n"
           "                       once. The image has the CRC bytes, as the _crc.bin\n"
           "                       files. NAME picks a flash module when the profile\n"
           "                       has several; repeatable for different modules\n"
           "  --efuse FILE|HEX|key:W0,W1,W2,W3\n"
           "                       What the eFuse holds at start: the bytes of an eFuse\n"
           "                       dump FILE, bytes in hex from byte 0 (up to 64 digits;\n"
           "                       a value of hex digits only is never a file name), or\n"
           "                       just the key of the flash cipher as its four words\n"
           "                       (key:510fb093,a3cbeadc,5993a17e,c7adeb03). Without it\n"
           "                       an image encrypted with a known key is detected and\n"
           "                       the key put into the eFuse\n"
           "  -p, --publish SPEC   Forward a host port to a port of the firmware on its WiFi\n"
           "                       network: [HOST_IP:]HOST_PORT:GUEST_PORT[/tcp|/udp]\n"
           "                       (host address 127.0.0.1 and tcp by default; ports\n"
           "                       1-65535); needs a MAC module; repeatable\n"
           "  --ssid NAME          Join only the access point NAME (default: any open\n"
           "                       network); also connects the WiFi MAC to the host\n"
           "  --wifi-ap SSID       Run a virtual access point SSID (1-32 bytes) for\n"
           "                       firmware that joins a network as a station, with a\n"
           "                       router behind it: DHCP gives the firmware 10.0.2.15,\n"
           "                       the gateway is 10.0.2.2; excludes --ssid; needs a MAC\n"
           "                       module\n"
           "  --wifi-password PASS The access point's WPA2-PSK passphrase (8-63\n"
           "                       characters); without it the network is open\n"
           "  --wifi-channel N     The access point's channel, 1-13 (default 1)\n"
           "  --dns NAME=IP        Answer DNS queries for NAME (any case, `*` for every\n"
           "                       name) with the IPv4 address IP, with or without\n"
           "                       --wifi-internet; other names are relayed with it and\n"
           "                       get NXDOMAIN without it. Every query is logged at\n"
           "                       info (logger net.router); needs --wifi-ap; repeatable\n"
           "  --reverse [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT\n"
           "                       Carry the firmware's TCP connections (default) or UDP\n"
           "                       datagrams to the gateway 10.0.2.2:GUEST_PORT to\n"
           "                       HOST_IP:HOST_PORT from sockets of the emulator, loopback\n"
           "                       included, with or without --wifi-internet: with\n"
           "                       --dns NAME=10.0.2.2 a server on the host plays NAME's\n"
           "                       server; needs --wifi-ap; repeatable\n"
           "  --seed N             Draw the access point's WPA2 keys and nonces from a\n"
           "                       generator seeded with N, so that runs repeat; needs\n"
           "                       --wifi-ap\n"
           "  --wifi-internet      Let the firmware reach the internet through the router\n"
           "                       (NAT to the host's network); without it only the LAN,\n"
           "                       ping and published ports work; needs --wifi-ap\n"
           "  --pcap FILE          Record the WiFi frames (802.11 with radiotap) in FILE as\n"
           "                       pcap; FILE may be a named pipe (mkfifo) that Wireshark\n"
           "                       reads live: wireshark -k -i FILE; needs --wifi-ap,\n"
           "                       --ssid or --publish\n"
           "  --print-config       Print the configuration the emulator would start with\n"
           "                       (profile, flash and loads, memory, peripherals, network)\n"
           "                       and exit without running it\n"
           "  -h, --help           Show this help and exit\n"
           "\n"
           "Stopping (the run ends at the first condition met; numbers are decimal or\n"
           "hex with 0x; the stop report then names the condition):\n"
           "  --break ADDR, --stop-at ADDR\n"
           "                       Stop before the instruction at ADDR runs (bit 0, the\n"
           "                       Thumb bit, is ignored); repeatable\n"
           "  --stop-after-ms N    Stop when N ms of device time have passed (checked\n"
           "                       between slices of 1000 instructions)\n"
           "  --stop-on-uart [NAME=]TEXT\n"
           "                       Stop once the firmware has written the last byte of\n"
           "                       TEXT to the UART module NAME (any UART without NAME):\n"
           "                       a few instructions after that write, at the next\n"
           "                       branch at the latest; the host may not have the bytes\n"
           "                       yet. A TEXT with `=` needs NAME=; repeatable\n"
           "  --show-mem ADDR:LEN  When the run ends, print LEN bytes (up to 1 MiB) of\n"
           "                       RAM or of the flash window from ADDR as a hex dump;\n"
           "                       peripheral registers are not read; repeatable\n"
           "  --dump REGION:FILE, --dump ADDR:LEN:FILE\n"
           "                       When the run ends, write to FILE: a RAM region of the\n"
           "                       profile by name (RAM1, TCM, ...), a flash module by\n"
           "                       name (FLASH: the physical contents with the CRC\n"
           "                       bytes, as the _crc.bin files), NAME.logical (the data\n"
           "                       bytes without CRC, decrypted, as the CPU sees them\n"
           "                       through the flash window, the whole flash), or LEN\n"
           "                       bytes (up to 16 MiB) of RAM or the flash window from\n"
           "                       ADDR; repeatable\n"
           "\n"
           "Watching (each access a watch covers is a line of the logger `watch`):\n"
           "  --watch (NAME|ADDR[:LEN])[:r|w|rw]\n"
           "                       Log the reads (r), writes (w) or both (rw, default) of\n"
           "                       LEN bytes from ADDR (default 4), of a RAM region of the\n"
           "                       profile, of a module (all its ranges, a flash with its\n"
           "                       window) or of MODULE.RANGE (SCTRL.regs, FLASH.xip):\n"
           "                       peripheral registers, RAM, flash window reads with\n"
           "                       their logical and physical address, DMA, and the\n"
           "                       commands of a flash whose registers are watched, with\n"
           "                       the FIFO words. A watch on RAM or the flash window\n"
           "                       slows every load and store down; repeatable\n"
           "  --watch-stop         Stop at the first access a watch logs, a few\n"
           "                       instructions after it, at the next branch at the\n"
           "                       latest\n"
           "\n"
           "Debugging with gdb (gdb-multiarch or arm-none-eabi-gdb: target remote :PORT):\n"
           "  --gdb [HOST:]PORT    Serve the GDB remote protocol on HOST (127.0.0.1 by\n"
           "                       default):PORT. A stop condition, a breakpoint or a\n"
           "                       watchpoint halts the machine for the client instead\n"
           "                       of ending the run, and with no client connected the\n"
           "                       machine waits for one; device time stands still while\n"
           "                       halted. Breakpoints, watchpoints, step, registers,\n"
           "                       memory of RAM and the flash window; `monitor report`\n"
           "                       prints the stop report\n"
           "  --gdb-wait           Halt at reset until a client connects\n"
           "\n"
           "Tracing (each slows the run down):\n"
           "  --trace-calls        Log calls (BL, BLX), returns (BX lr, POP {pc}, ...)\n"
           "                       and exception entries, indented by call depth\n"
           "  --trace-pc FROM:TO   Log every instruction run in [FROM, TO) with its\n"
           "                       opcode; repeatable\n"
           "  --trace-file FILE    Write the traces to FILE instead of the logger `trace`\n"
           "  --hits FILE          When the run ends, write how many times each\n"
           "                       translated block started: `0xADDRESS COUNT` lines\n"
           "\n"
           "Environment:\n"
           "  BKEMU_PROFILES       Directory with the profile files\n"
           "                       (default: <executable directory>/../profiles)\n"
           "  NO_COLOR             Turn log colour off\n"
           "  FORCE_COLOR          Turn log colour on even when stderr is not a terminal\n";
}

CliOptions parse_cli(int argc, char **argv) {
    CliOptions o;
    bool       have_profile = false;
    bool       wifi_channel = false; // --wifi-channel was given
    for (int i = 1; i < argc; ++i) {
        std::string                arg = argv[i];
        std::string                opt = arg;
        std::optional<std::string> inline_value;
        if (arg.starts_with("--")) {
            if (auto eq = arg.find('='); eq != std::string::npos) {
                opt          = arg.substr(0, eq);
                inline_value = arg.substr(eq + 1);
            }
        }
        auto value = [&]() -> std::string {
            if (inline_value) return *inline_value;
            if (i + 1 >= argc) throw CliError(opt + " needs a value");
            return argv[++i];
        };

        if (opt == "-h" || opt == "--help") {
            o.help = true;
            return o;
        }
        if (opt == "-p" || opt == "--publish") {
            try {
                o.publish.push_back(parse_publish(value()));
            } catch (const ForwardError &e) {
                throw CliError(e.what());
            }
        } else if (opt == "--ssid") {
            std::string name = value();
            // An 802.11 SSID is 1 to 32 bytes.
            if (name.empty() || name.size() > 32) throw CliError("--ssid needs a name of 1 to 32 bytes");
            o.ssid = std::move(name);
        } else if (opt == "--wifi-ap") {
            std::string name = value();
            if (name.empty() || name.size() > 32) throw CliError("--wifi-ap needs an SSID of 1 to 32 bytes");
            o.wifi_ap = std::move(name);
        } else if (opt == "--wifi-password") {
            // A WPA2 passphrase is 8 to 63 characters.
            std::string pass = value();
            if (pass.size() < 8 || pass.size() > 63) throw CliError("--wifi-password needs 8 to 63 characters");
            o.wifi_password = std::move(pass);
        } else if (opt == "--pcap") {
            std::string file = value();
            if (file.empty()) throw CliError("--pcap needs a file name");
            o.pcap = std::move(file);
        } else if (opt == "--wifi-internet") {
            o.wifi_internet = true;
        } else if (opt == "--print-config") {
            o.print_config = true;
        } else if (opt == "--break" || opt == "--stop-at") {
            o.breakpoints.push_back(static_cast<uint32_t>(parse_number(opt, value())));
        } else if (opt == "--stop-after-ms") {
            o.stop_after_ms = parse_number(opt, value(), 1'000'000'000'000ull);
        } else if (opt == "--stop-on-uart") {
            std::string v    = value();
            std::string name = name_prefix(v);
            std::string text = name.empty() ? v : v.substr(name.size() + 1);
            if (text.empty()) throw CliError("--stop-on-uart needs [NAME=]TEXT");
            o.stop_on_uart.emplace_back(std::move(name), std::move(text));
        } else if (opt == "--show-mem") {
            std::string v     = value();
            auto        colon = v.find(':');
            if (colon == std::string::npos) throw CliError("--show-mem needs ADDR:LEN");
            uint32_t addr = static_cast<uint32_t>(parse_number(opt, v.substr(0, colon)));
            uint32_t len  = static_cast<uint32_t>(parse_number(opt, v.substr(colon + 1), 0x100000));
            if (len == 0) throw CliError("--show-mem needs a length of 1 or more");
            o.show_mem.emplace_back(addr, len);
        } else if (opt == "--dump") {
            std::string v = value();
            DumpSpec    d;
            auto        colon = v.find(':');
            if (colon == std::string::npos || colon == 0) throw CliError("--dump needs REGION:FILE or ADDR:LEN:FILE");
            if (v[0] >= '0' && v[0] <= '9') {
                auto second = v.find(':', colon + 1);
                if (second == std::string::npos) throw CliError("--dump needs REGION:FILE or ADDR:LEN:FILE");
                d.addr = static_cast<uint32_t>(parse_number(opt, v.substr(0, colon)));
                d.size = static_cast<uint32_t>(parse_number(opt, v.substr(colon + 1, second - colon - 1), 0x1000000));
                if (d.size == 0) throw CliError("--dump needs a length of 1 or more");
                d.file = v.substr(second + 1);
            } else {
                d.region = v.substr(0, colon);
                d.file   = v.substr(colon + 1);
            }
            if (d.file.empty()) throw CliError("--dump needs a file name");
            o.dumps.push_back(std::move(d));
        } else if (opt == "--watch") {
            const std::string        v = value();
            std::vector<std::string> parts;
            for (size_t at = 0;;) {
                size_t colon = v.find(':', at);
                parts.push_back(v.substr(at, colon - at));
                if (colon == std::string::npos) break;
                at = colon + 1;
            }
            WatchSpec w;
            if (parts.size() > 1 && (parts.back() == "r" || parts.back() == "w" || parts.back() == "rw")) {
                w.read  = parts.back() != "w";
                w.write = parts.back() != "r";
                parts.pop_back();
            }
            const std::string usage_text = "--watch needs NAME or ADDR[:LEN], then optionally :r, :w or :rw";
            if (parts[0].empty() || parts.size() > 2) throw CliError(usage_text);
            if (parts[0][0] >= '0' && parts[0][0] <= '9') {
                w.addr = static_cast<uint32_t>(parse_number(opt, parts[0]));
                if (parts.size() == 2) w.size = static_cast<uint32_t>(parse_number(opt, parts[1]));
                if (w.size == 0) throw CliError("--watch needs a length of 1 or more");
            } else {
                if (parts.size() != 1) throw CliError(usage_text);
                w.name = parts[0];
            }
            o.watches.push_back(std::move(w));
        } else if (opt == "--watch-stop") {
            o.watch_stop = true;
        } else if (opt == "--gdb") {
            const std::string v     = value();
            const auto        colon = v.rfind(':');
            GdbAddress        g;
            if (colon != std::string::npos) g.host = v.substr(0, colon);
            const std::string port = colon == std::string::npos ? v : v.substr(colon + 1);
            if (g.host.empty() || port.empty() || port.size() > 5 ||
                !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; }) ||
                std::stoul(port) == 0 || std::stoul(port) > 65535)
                throw CliError("--gdb needs [HOST:]PORT with a port 1-65535");
            g.port = static_cast<uint16_t>(std::stoul(port));
            o.gdb  = std::move(g);
        } else if (opt == "--gdb-wait") {
            o.gdb_wait = true;
        } else if (opt == "--dns") {
            const std::string v  = value();
            const auto        eq = v.rfind('=');
            if (eq == std::string::npos || eq == 0) throw CliError("--dns needs NAME=IP");
            auto ip = parse_ipv4(v.substr(eq + 1));
            if (!ip) throw CliError("--dns needs NAME=IP with an IPv4 address");
            o.dns.emplace_back(v.substr(0, eq), *ip);
        } else if (opt == "--reverse") {
            std::string         v = value();
            CliOptions::Reverse r;
            if (v.starts_with("udp:") || v.starts_with("tcp:")) {
                r.udp = v.starts_with("udp:");
                v     = v.substr(4);
            }
            const auto        first = v.find(':'), last = v.rfind(':');
            const std::string bad = "--reverse needs [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT";
            if (first == std::string::npos || first == last) throw CliError(bad);
            auto guest = parse_port(v.substr(0, first));
            auto host  = parse_ipv4(v.substr(first + 1, last - first - 1));
            auto port  = parse_port(v.substr(last + 1));
            if (!guest || !host || !port) throw CliError(bad);
            r.guest_port = *guest;
            r.host       = *host;
            r.host_port  = *port;
            for (const CliOptions::Reverse &e : o.reverse)
                if (e.udp == r.udp && e.guest_port == r.guest_port)
                    throw CliError("--reverse given twice for " + std::string(r.udp ? "udp" : "tcp") + " port " +
                                   std::to_string(r.guest_port));
            o.reverse.push_back(r);
        } else if (opt == "--seed") {
            o.seed = parse_number(opt, value(), UINT64_MAX);
        } else if (opt == "--trace-calls") {
            o.trace_calls = true;
        } else if (opt == "--trace-pc") {
            const std::string v     = value();
            const auto        colon = v.find(':');
            if (colon == std::string::npos) throw CliError("--trace-pc needs FROM:TO");
            const uint32_t from = static_cast<uint32_t>(parse_number(opt, v.substr(0, colon)));
            const uint32_t to   = static_cast<uint32_t>(parse_number(opt, v.substr(colon + 1)));
            if (to <= from) throw CliError("--trace-pc needs FROM below TO");
            o.trace_pc.emplace_back(from, to);
        } else if (opt == "--trace-file" || opt == "--hits") {
            std::string file = value();
            if (file.empty()) throw CliError(opt + " needs a file name");
            (opt == "--hits" ? o.hits_file : o.trace_file) = std::move(file);
        } else if (opt == "--wifi-channel") {
            std::string v = value();
            if (v.empty() || v.size() > 2 ||
                !std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; }))
                throw CliError("--wifi-channel needs a channel 1-13");
            unsigned channel = unsigned(std::stoul(v));
            if (channel < 1 || channel > 13) throw CliError("--wifi-channel needs a channel 1-13");
            o.wifi_channel = channel;
            wifi_channel   = true;
        } else if (opt == "--load") {
            try {
                o.loads.push_back(parse_load(value()));
            } catch (const LoadError &e) {
                throw CliError(e.what());
            }
        } else if (opt == "--log-level") {
            std::string v  = value();
            auto        eq = v.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == v.size())
                throw CliError("--log-level needs NAME=LEVEL");
            std::optional<Level> level = Logger::parse_level(std::string_view(v).substr(eq + 1));
            if (!level)
                throw CliError("bad log level '" + v.substr(eq + 1) + "' (want debug, info, warning, error or none)");
            o.log_levels.emplace_back(v.substr(0, eq), *level);
        } else if (opt == "--uart") {
            std::string v  = value();
            auto        eq = v.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == v.size()) throw CliError("--uart needs NAME=SPEC");
            o.uart[v.substr(0, eq)] = v.substr(eq + 1);
        } else if (opt == "--i2c") {
            std::string v  = value();
            auto        eq = v.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 == v.size())
                throw CliError("--i2c needs NAME=TYPE[@ADDRESS]");
            o.i2c.emplace_back(v.substr(0, eq), v.substr(eq + 1));
        } else if (opt == "--flash-mount") {
            std::string v    = value();
            std::string name = name_prefix(v);
            std::string file = name.empty() ? v : v.substr(name.size() + 1);
            if (file.empty()) throw CliError("--flash-mount needs [NAME=]FILE");
            o.flash_mounts.emplace_back(std::move(name), std::move(file));
        } else if (opt == "--efuse") {
            if (o.efuse) throw CliError("--efuse given twice");
            try {
                o.efuse = parse_efuse(value());
            } catch (const std::invalid_argument &e) {
                throw CliError(e.what());
            }
        } else if (opt == "--i2c1" || opt == "--i2c2") {
            o.i2c.emplace_back("I2C" + opt.substr(5), value());
        } else if (opt == "--uart1" || opt == "--uart2") {
            o.uart["UART" + opt.substr(6)] = value();
        } else if (arg.size() > 1 && arg[0] == '-') {
            throw CliError("unknown option " + opt);
        } else if (have_profile) {
            throw CliError("unexpected argument " + arg);
        } else {
            o.profile    = arg;
            have_profile = true;
        }
    }
    if (!have_profile) throw CliError("a profile name is required");
    if (o.loads.empty() && o.flash_mounts.empty()) throw CliError("at least one --load or --flash-mount is required");
    if ((o.wifi_password || wifi_channel || o.wifi_internet) && !o.wifi_ap)
        throw CliError("--wifi-password, --wifi-channel and --wifi-internet need --wifi-ap");
    if (o.wifi_ap && o.ssid) throw CliError("--wifi-ap and --ssid exclude each other");
    if (o.pcap && !o.wifi_ap && !o.ssid && o.publish.empty())
        throw CliError("--pcap needs --wifi-ap, --ssid or --publish");
    if (o.watch_stop && o.watches.empty()) throw CliError("--watch-stop needs a --watch");
    if (o.gdb_wait && !o.gdb) throw CliError("--gdb-wait needs --gdb");
    if (o.seed && !o.wifi_ap) throw CliError("--seed needs --wifi-ap");
    if ((!o.dns.empty() || !o.reverse.empty()) && !o.wifi_ap) throw CliError("--dns and --reverse need --wifi-ap");
    if (o.trace_file && !o.trace_calls && o.trace_pc.empty())
        throw CliError("--trace-file needs --trace-calls or --trace-pc");
    return o;
}

} // namespace bk
