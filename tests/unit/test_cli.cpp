#include <doctest/doctest.h>

#include <map>
#include <string>
#include <vector>

#include "app/cli.h"

using namespace bk;

namespace {

CliOptions parse(std::vector<std::string> args) {
    args.insert(args.begin(), "bk7252-emu");
    std::vector<char *> argv;
    for (auto &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    return parse_cli(static_cast<int>(args.size()), argv.data());
}

std::string error_of(std::vector<std::string> args) {
    try {
        parse(std::move(args));
    } catch (const CliError &e) {
        return e.what();
    }
    return "(no error)";
}

} // namespace

TEST_CASE("cli help needs no profile or load") {
    CHECK(parse({"--help"}).help);
    CHECK(parse({"-h"}).help);
    CHECK(parse({"BK7252", "--help"}).help);
    CHECK(parse({"BK7252", "--load", "app:a.bin", "-h"}).help);
    CHECK_FALSE(parse({"BK7252", "--load", "app:a.bin"}).help);
}

TEST_CASE("cli help stops parsing at once") {
    // Nothing after the help flag is looked at, so a bad option does not hide the help.
    CHECK(parse({"--help", "--frobnicate"}).help);
}

TEST_CASE("usage text lists every option") {
    std::string u = usage();
    CHECK(u.starts_with("Usage: bkemu PROFILE (--load TARGET:FILE | --flash-mount [NAME=]FILE)..."));
    for (const char *needle : {"--load",
                               "--log-level NAME=LEVEL",
                               "--uart NAME=SPEC",
                               "--uart1",
                               "--uart2",
                               "--i2c NAME=",
                               "--i2c1",
                               "--i2c2",
                               "-p, --publish SPEC",
                               "[HOST_IP:]HOST_PORT:GUEST_PORT[/tcp|/udp]",
                               "--ssid NAME",
                               "--wifi-ap SSID",
                               "--wifi-password PASS",
                               "--wifi-channel N",
                               "--wifi-internet",
                               "--pcap FILE",
                               "--flash-mount [NAME=]FILE",
                               "--efuse FILE|HEX|key:W0,W1,W2,W3",
                               "--print-config",
                               "--break ADDR, --stop-at ADDR",
                               "--stop-after-ms N",
                               "--stop-on-uart [NAME=]TEXT",
                               "--show-mem ADDR:LEN",
                               "--dump REGION:FILE, --dump ADDR:LEN:FILE",
                               "--watch (NAME|ADDR[:LEN])[:r|w|rw]",
                               "--watch-stop",
                               "--gdb [HOST:]PORT",
                               "--gdb-wait",
                               "--seed N",
                               "--dns NAME=IP",
                               "--reverse [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT",
                               "--trace-calls",
                               "--trace-pc FROM:TO",
                               "--trace-file FILE",
                               "--hits FILE",
                               "-h, --help",
                               "BKEMU_PROFILES"})
        CHECK_MESSAGE(u.find(needle) != std::string::npos, needle);
    CHECK(u.back() == '\n');
}

TEST_CASE("cli stop conditions and show-mem") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "app:a.bin",
                          "--break",
                          "0x10000",
                          "--stop-at=4097",
                          "--stop-after-ms",
                          "250",
                          "--stop-on-uart",
                          "App verify failed!",
                          "--stop-on-uart=UART2=boot",
                          "--stop-on-uart",
                          "a b=c",
                          "--show-mem",
                          "0x400000:0x40",
                          "--show-mem",
                          "16:8"});
    CHECK(o.breakpoints == std::vector<uint32_t>{0x10000, 4097});
    CHECK(o.stop_after_ms == 250u);
    CHECK(o.stop_on_uart == std::vector<std::pair<std::string, std::string>>{
                                {"",      "App verify failed!"},
                                {"UART2", "boot"              },
                                {"",      "a b=c"             }
    });
    CHECK(o.show_mem == std::vector<std::pair<uint32_t, uint32_t>>{
                            {0x400000, 0x40},
                            {16,       8   }
    });
}

TEST_CASE("cli dump takes REGION:FILE or ADDR:LEN:FILE") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "app:a.bin",
                          "--dump",
                          "FLASH.logical:out/flash.bin",
                          "--dump=RAM1:c:\\ram.bin",
                          "--dump",
                          "0x400000:0x100:ram.bin"});
    REQUIRE(o.dumps.size() == 3);
    CHECK(o.dumps[0].region == "FLASH.logical");
    CHECK(o.dumps[0].file == "out/flash.bin");
    CHECK(o.dumps[1].region == "RAM1");
    CHECK(o.dumps[1].file == "c:\\ram.bin");
    CHECK(o.dumps[2].region.empty());
    CHECK(o.dumps[2].addr == 0x400000);
    CHECK(o.dumps[2].size == 0x100);
    CHECK(o.dumps[2].file == "ram.bin");

    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dump", "FLASH"}) ==
          "--dump needs REGION:FILE or ADDR:LEN:FILE");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dump", "FLASH:"}) == "--dump needs a file name");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dump", "0x400000:f.bin"}) ==
          "--dump needs REGION:FILE or ADDR:LEN:FILE");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dump", "0x400000:x:f.bin"}) == "--dump: bad number 'x'");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dump", "0x400000:0:f.bin"}) ==
          "--dump needs a length of 1 or more");
}

TEST_CASE("cli watch takes NAME or ADDR[:LEN] with a mode") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "app:a.bin",
                          "--watch",
                          "FLASH.regs",
                          "--watch=SCTRL:w",
                          "--watch",
                          "0x400000",
                          "--watch",
                          "0x400000:16:r",
                          "--watch-stop"});
    REQUIRE(o.watches.size() == 4);
    CHECK(o.watches[0].name == "FLASH.regs");
    CHECK((o.watches[0].read && o.watches[0].write));
    CHECK(o.watches[1].name == "SCTRL");
    CHECK((!o.watches[1].read && o.watches[1].write));
    CHECK(o.watches[2].addr == 0x400000);
    CHECK(o.watches[2].size == 4);
    CHECK(o.watches[3].size == 16);
    CHECK((o.watches[3].read && !o.watches[3].write));
    CHECK(o.watch_stop);

    const std::string usage_text = "--watch needs NAME or ADDR[:LEN], then optionally :r, :w or :rw";
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--watch", "SCTRL:4"}) == usage_text);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--watch", "0x10:4:8"}) == usage_text);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--watch", ":r"}) == usage_text);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--watch", "0x10:0"}) == "--watch needs a length of 1 or more");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--watch-stop"}) == "--watch-stop needs a --watch");
}

TEST_CASE("cli gdb takes [HOST:]PORT; gdb-wait needs it") {
    CliOptions o = parse({"BK7252", "--load", "app:a.bin", "--gdb", "3333", "--gdb-wait"});
    REQUIRE(o.gdb);
    CHECK(o.gdb->host == "127.0.0.1");
    CHECK(o.gdb->port == 3333);
    CHECK(o.gdb_wait);
    o = parse({"BK7252", "--load", "app:a.bin", "--gdb=0.0.0.0:1234"});
    CHECK(o.gdb->host == "0.0.0.0");
    CHECK(o.gdb->port == 1234);
    CHECK_FALSE(o.gdb_wait);

    const std::string bad = "--gdb needs [HOST:]PORT with a port 1-65535";
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--gdb", "0"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--gdb", "65536"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--gdb", ":1234"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--gdb", "host:"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--gdb-wait"}) == "--gdb-wait needs --gdb");
}

TEST_CASE("cli seed needs the virtual access point") {
    CHECK(parse({"BK7252", "--load", "app:a.bin", "--wifi-ap", "net", "--seed", "42"}).seed == 42u);
    CHECK_FALSE(parse({"BK7252", "--load", "app:a.bin", "--wifi-ap", "net"}).seed);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--seed", "42"}) == "--seed needs --wifi-ap");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--wifi-ap", "n", "--seed", "x"}) == "--seed: bad number 'x'");
}

TEST_CASE("cli dns overrides and reverse forwards") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "app:a.bin",
                          "--wifi-ap",
                          "net",
                          "--dns",
                          "v720.naxclow.com=10.0.2.2",
                          "--dns=*=192.0.2.1",
                          "--reverse",
                          "80:127.0.0.1:8080",
                          "--reverse",
                          "udp:5683:192.168.1.5:15683",
                          "--reverse",
                          "tcp:443:127.0.0.1:8443"});
    CHECK(o.dns == std::vector<std::pair<std::string, uint32_t>>{
                       {"v720.naxclow.com", 0x0A000202},
                       {"*",                0xC0000201}
    });
    REQUIRE(o.reverse.size() == 3);
    CHECK_FALSE(o.reverse[0].udp);
    CHECK(o.reverse[0].guest_port == 80);
    CHECK(o.reverse[0].host == 0x7F000001);
    CHECK(o.reverse[0].host_port == 8080);
    CHECK(o.reverse[1].udp);
    CHECK(o.reverse[1].guest_port == 5683);
    CHECK(o.reverse[1].host == 0xC0A80105);
    CHECK(o.reverse[1].host_port == 15683);
    CHECK_FALSE(o.reverse[2].udp);

    const std::string ap  = "--wifi-ap";
    const std::string bad = "--reverse needs [tcp:|udp:]GUEST_PORT:HOST_IP:HOST_PORT";
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--dns", "x=10.0.2.2"}) == "--dns and --reverse need --wifi-ap");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", ap, "n", "--dns", "x"}) == "--dns needs NAME=IP");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", ap, "n", "--dns", "x=host"}) ==
          "--dns needs NAME=IP with an IPv4 address");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", ap, "n", "--reverse", "80:8080"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", ap, "n", "--reverse", "0:127.0.0.1:1"}) == bad);
    CHECK(error_of({"BK7252", "--load", "app:a.bin", ap, "n", "--reverse", "80:localhost:1"}) == bad);
    CHECK(error_of({"BK7252",
                    "--load",
                    "app:a.bin",
                    ap,
                    "n",
                    "--reverse",
                    "80:127.0.0.1:1",
                    "--reverse",
                    "tcp:80:127.0.0.1:2"}) == "--reverse given twice for tcp port 80");
}

TEST_CASE("cli tracing options") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "app:a.bin",
                          "--trace-calls",
                          "--trace-pc",
                          "0x9000:0x9100",
                          "--trace-file",
                          "t.txt",
                          "--hits=h.txt"});
    CHECK(o.trace_calls);
    CHECK(o.trace_pc == std::vector<std::pair<uint32_t, uint32_t>>{
                            {0x9000, 0x9100}
    });
    CHECK(o.trace_file == "t.txt");
    CHECK(o.hits_file == "h.txt");

    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--trace-pc", "0x10"}) == "--trace-pc needs FROM:TO");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--trace-pc", "0x10:0x10"}) == "--trace-pc needs FROM below TO");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--trace-file", "t.txt"}) ==
          "--trace-file needs --trace-calls or --trace-pc");
}

TEST_CASE("cli stop condition errors") {
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--break", "0x"}) == "--break: bad number '0x'");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--break", "12z"}) == "--break: bad number '12z'");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--stop-at", "0x100000000"}) ==
          "--stop-at: 0x100000000 is too large");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--stop-on-uart", "UART1="}) ==
          "--stop-on-uart needs [NAME=]TEXT");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--show-mem", "0x400000"}) == "--show-mem needs ADDR:LEN");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--show-mem", "0x400000:0"}) ==
          "--show-mem needs a length of 1 or more");
    CHECK(error_of({"BK7252", "--load", "app:a.bin", "--show-mem", "0:0x100001"}) ==
          "--show-mem: 0x100001 is too large");
}

TEST_CASE("cli print-config is a flag and still needs a profile and a load") {
    CHECK_FALSE(parse({"BK7252", "--load", "app:a.bin"}).print_config);
    CHECK(parse({"BK7252", "--load", "app:a.bin", "--print-config"}).print_config);
    CHECK(error_of({"BK7252", "--print-config"}) == "at least one --load or --flash-mount is required");
}

TEST_CASE("cli requires a load or a flash mount") {
    CHECK(error_of({"BK7252"}) == "at least one --load or --flash-mount is required");
    CHECK(error_of({"BK7252", "--log-level", "bus=debug"}) == "at least one --load or --flash-mount is required");
    CliOptions o = parse({"BK7252", "--flash-mount", "flash.bin"});
    CHECK(o.loads.empty());
    REQUIRE(o.flash_mounts.size() == 1);
    CHECK(o.flash_mounts[0].second == "flash.bin");
}

TEST_CASE("cli parses profile, loads and uarts") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "bootloader:boot.bin",
                          "--load=app:C:\\app.bin",
                          "--uart1",
                          "stdio",
                          "--uart2=/dev/ttyUSB0"});
    CHECK(o.profile == "BK7252");
    REQUIRE(o.loads.size() == 2);
    CHECK(o.loads[0].target == "bootloader");
    CHECK(o.loads[0].file == "boot.bin");
    CHECK(o.loads[1].target == "app");
    CHECK(o.loads[1].file == "C:\\app.bin");
    CHECK(o.uart == std::map<std::string, std::string>{
                        {"UART1", "stdio"       },
                        {"UART2", "/dev/ttyUSB0"}
    });
    CHECK(o.log_levels.empty());

    CliOptions d = parse({"--load", "ram:x.bin", "BK7252"});
    CHECK(d.profile == "BK7252");
    CHECK(d.uart.empty());
}

TEST_CASE("cli uart takes any module name, the last one for a name wins") {
    CliOptions o =
        parse({"BK7252", "--load", "ram:x.bin", "--uart", "CONSOLE=stdio", "--uart=AUX=pty", "--uart1", "a"});
    CHECK(o.uart == std::map<std::string, std::string>{
                        {"AUX",     "pty"  },
                        {"CONSOLE", "stdio"},
                        {"UART1",   "a"    }
    });
    CliOptions again = parse({"BK7252", "--load", "ram:x.bin", "--uart1", "a", "--uart", "UART1=b"});
    CHECK(again.uart.at("UART1") == "b");
    // The spec may itself contain '='.
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--uart", "U=/dev/x=y"}).uart.at("U") == "/dev/x=y");
}

TEST_CASE("cli uart errors") {
    for (const char *bad : {"nospec", "=stdio", "UART1=", "="})
        CHECK_MESSAGE(error_of({"BK7252", "--load", "ram:x.bin", "--uart", bad}) == "--uart needs NAME=SPEC", bad);
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--uart"}) == "--uart needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--uart1"}) == "--uart1 needs a value");
}

TEST_CASE("cli log levels are repeatable and keep their order") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "ram:x.bin",
                          "--log-level",
                          "all=DEBUG",
                          "--log-level",
                          "dummy=warning",
                          "--log-level=net.stack=Error"});
    CHECK(o.log_levels == std::vector<std::pair<std::string, Level>>{
                              {"all",       Level::Debug  },
                              {"dummy",     Level::Warning},
                              {"net.stack", Level::Error  }
    });
}

TEST_CASE("cli log level errors") {
    const std::vector<std::string> base{"BK7252", "--load", "ram:x.bin"};
    auto                           error = [&](const std::string &spec) {
        std::vector<std::string> args = base;
        args.push_back("--log-level");
        args.push_back(spec);
        return error_of(args);
    };
    CHECK(error("bus") == "--log-level needs NAME=LEVEL");
    CHECK(error("=debug") == "--log-level needs NAME=LEVEL");
    CHECK(error("bus=") == "--log-level needs NAME=LEVEL");
    CHECK(error("bus=loud") == "bad log level 'loud' (want debug, info, warning, error or none)");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--log-level"}) == "--log-level needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "-d", "bus"}) == "unknown option -d");
}

TEST_CASE("cli errors") {
    CHECK(error_of({"--load", "ram:x.bin"}) == "a profile name is required");
    CHECK(error_of({"BK7252", "OTHER", "--load", "ram:x.bin"}) == "unexpected argument OTHER");
    CHECK(error_of({"BK7252", "--load"}) == "--load needs a value");
    CHECK(error_of({"BK7252", "--load", "nocolon"}) == "--load expects target:file, got nocolon");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--frobnicate"}) == "unknown option --frobnicate");
}

TEST_CASE("cli publish is repeatable, in command-line order") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "ram:x.bin",
                          "-p",
                          "8080:80",
                          "--publish",
                          "127.0.0.2:5353:53/udp",
                          "--publish=9000:9001/tcp"});
    REQUIRE(o.publish.size() == 3);
    CHECK(o.publish[0].host_ip == "127.0.0.1");
    CHECK(o.publish[0].host_port == 8080);
    CHECK(o.publish[0].guest_port == 80);
    CHECK_FALSE(o.publish[0].udp);
    CHECK(o.publish[1].host_ip == "127.0.0.2");
    CHECK(o.publish[1].host_port == 5353);
    CHECK(o.publish[1].guest_port == 53);
    CHECK(o.publish[1].udp);
    CHECK(o.publish[2].host_port == 9000);
    CHECK(parse({"BK7252", "--load", "ram:x.bin"}).publish.empty());
}

TEST_CASE("cli publish errors carry the request") {
    const std::string want = " (want [HOST_IP:]HOST_PORT:GUEST_PORT[/tcp|/udp], ports 1-65535)";
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "-p", "80"}) == "bad --publish '80'" + want);
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--publish", "0:80"}) == "bad --publish '0:80'" + want);
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "-p", "80:80/sctp"}) == "bad --publish '80:80/sctp'" + want);
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "-p"}) == "-p needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--publish"}) == "--publish needs a value");
}

TEST_CASE("cli ssid") {
    CHECK_FALSE(parse({"BK7252", "--load", "ram:x.bin"}).ssid);
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--ssid", "my cam"}).ssid == "my cam");
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--ssid=a=b"}).ssid == "a=b");
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--ssid", std::string(32, 'x')}).ssid == std::string(32, 'x'));
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--ssid"}) == "--ssid needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--ssid", ""}) == "--ssid needs a name of 1 to 32 bytes");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--ssid", std::string(33, 'x')}) ==
          "--ssid needs a name of 1 to 32 bytes");
}

TEST_CASE("cli wifi ap options") {
    CliOptions none = parse({"BK7252", "--load", "ram:x.bin"});
    CHECK_FALSE(none.wifi_ap);
    CHECK_FALSE(none.wifi_password);
    CHECK(none.wifi_channel == 1);
    CHECK_FALSE(none.wifi_internet);
    CHECK_FALSE(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n"}).wifi_internet);
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "--wifi-internet"}).wifi_internet);

    CliOptions o = parse({"BK7252",
                          "--load",
                          "ram:x.bin",
                          "--wifi-ap",
                          "TESTNET",
                          "--wifi-password",
                          "secret12",
                          "--wifi-channel",
                          "6"});
    CHECK(o.wifi_ap == "TESTNET");
    CHECK(o.wifi_password == "secret12");
    CHECK(o.wifi_channel == 6);

    CliOptions e = parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap=a=b", "--wifi-channel=13"});
    CHECK(e.wifi_ap == "a=b");
    CHECK_FALSE(e.wifi_password);
    CHECK(e.wifi_channel == 13);
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", std::string(32, 'x')}).wifi_ap == std::string(32, 'x'));
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "--wifi-password", std::string(63, 'p')})
              .wifi_password == std::string(63, 'p'));
    // -p works in the AP role too.
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "-p", "8080:80"}).publish.size() == 1);
}

TEST_CASE("cli pcap") {
    CHECK_FALSE(parse({"BK7252", "--load", "ram:x.bin"}).pcap);
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "--pcap", "a.cap"}).pcap == "a.cap");
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--ssid", "n", "--pcap=b.cap"}).pcap == "b.cap");
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "-p", "8080:80", "--pcap", "c.cap"}).pcap == "c.cap");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "--pcap", ""}) == "--pcap needs a file name");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--wifi-ap", "n", "--pcap"}) == "--pcap needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--pcap", "a.cap"}) ==
          "--pcap needs --wifi-ap, --ssid or --publish");
}

TEST_CASE("cli wifi ap errors") {
    auto error = [](std::vector<std::string> extra) {
        std::vector<std::string> args{"BK7252", "--load", "ram:x.bin"};
        args.insert(args.end(), extra.begin(), extra.end());
        return error_of(args);
    };
    CHECK(error({"--wifi-ap"}) == "--wifi-ap needs a value");
    CHECK(error({"--wifi-ap", ""}) == "--wifi-ap needs an SSID of 1 to 32 bytes");
    CHECK(error({"--wifi-ap", std::string(33, 'x')}) == "--wifi-ap needs an SSID of 1 to 32 bytes");
    CHECK(error({"--wifi-ap", "n", "--wifi-password", "short12"}) == "--wifi-password needs 8 to 63 characters");
    CHECK(error({"--wifi-ap", "n", "--wifi-password", std::string(64, 'p')}) ==
          "--wifi-password needs 8 to 63 characters");
    for (const char *bad : {"0", "14", "x", "", "6x", "-1", "99999999999"})
        CHECK_MESSAGE(error({"--wifi-ap", "n", "--wifi-channel", bad}) == "--wifi-channel needs a channel 1-13", bad);
    CHECK(error({"--wifi-password", "secret12"}) ==
          "--wifi-password, --wifi-channel and --wifi-internet need --wifi-ap");
    CHECK(error({"--wifi-channel", "6"}) == "--wifi-password, --wifi-channel and --wifi-internet need --wifi-ap");
    CHECK(error({"--wifi-internet"}) == "--wifi-password, --wifi-channel and --wifi-internet need --wifi-ap");
    CHECK(error({"--wifi-ap", "n", "--ssid", "cam"}) == "--wifi-ap and --ssid exclude each other");
    CHECK(error({"--ssid", "cam", "--wifi-ap", "n"}) == "--wifi-ap and --ssid exclude each other");
}

TEST_CASE("cli i2c takes NAME=DEVICE, --i2c1 is a shorthand, order is kept") {
    CliOptions o = parse(
        {"BK7252", "--load", "ram:x.bin", "--i2c1", "hi704", "--i2c", "BUS2=hi704@0x31", "--i2c=I2C1=hi704@0x32"});
    CHECK(o.i2c == std::vector<std::pair<std::string, std::string>>{
                       {"I2C1", "hi704"     },
                       {"BUS2", "hi704@0x31"},
                       {"I2C1", "hi704@0x32"}
    });
    CHECK(parse({"BK7252", "--load", "ram:x.bin"}).i2c.empty());
}

TEST_CASE("cli i2c errors") {
    for (const char *bad : {"nodevice", "=hi704", "I2C1=", "="})
        CHECK_MESSAGE(error_of({"BK7252", "--load", "ram:x.bin", "--i2c", bad}) == "--i2c needs NAME=TYPE[@ADDRESS]",
                      bad);
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--i2c"}) == "--i2c needs a value");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--i2c1"}) == "--i2c1 needs a value");
}

TEST_CASE("cli flash mount takes FILE or NAME=FILE, order is kept") {
    CliOptions o = parse({"BK7252",
                          "--load",
                          "ram:x.bin",
                          "--flash-mount",
                          "disk.bin",
                          "--flash-mount=FLASH2=b.bin",
                          "--flash-mount",
                          "dir/a=b.bin",
                          "--flash-mount",
                          "=c.bin"});
    CHECK(o.flash_mounts == std::vector<std::pair<std::string, std::string>>{
                                {"",       "disk.bin"   },
                                {"FLASH2", "b.bin"      },
                                {"",       "dir/a=b.bin"},
                                {"",       "=c.bin"     }
    });
    CHECK(parse({"BK7252", "--load", "ram:x.bin"}).flash_mounts.empty());
}

TEST_CASE("cli flash mount errors") {
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--flash-mount", "FLASH="}) == "--flash-mount needs [NAME=]FILE");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--flash-mount", ""}) == "--flash-mount needs [NAME=]FILE");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--flash-mount"}) == "--flash-mount needs a value");
}

TEST_CASE("cli efuse takes a file, hex or a key, once") {
    CHECK_FALSE(parse({"BK7252", "--load", "ram:x.bin"}).efuse);
    CliOptions o = parse({"BK7252", "--load", "ram:x.bin", "--efuse", "key:510fb093,a3cbeadc,5993a17e,c7adeb03"});
    REQUIRE(o.efuse);
    CHECK(o.efuse->kind == EfuseSpec::Kind::Key);
    CHECK(o.efuse->key == FlashKey{0x510FB093, 0xA3CBEADC, 0x5993A17E, 0xC7ADEB03});
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--efuse=93b0"}).efuse->kind == EfuseSpec::Kind::Bytes);
    CHECK(parse({"BK7252", "--load", "ram:x.bin", "--efuse", "efuse.bin"}).efuse->file == "efuse.bin");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--efuse", "a.bin", "--efuse", "b.bin"}) == "--efuse given twice");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--efuse", "abc"}) ==
          "--efuse HEX needs an even number of hex digits, up to 64");
    CHECK(error_of({"BK7252", "--load", "ram:x.bin", "--efuse"}) == "--efuse needs a value");
}
