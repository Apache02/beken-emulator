// The emulator executable: builds a machine from a profile, loads images,
// attaches the requested I2C devices and the WiFi network, connects every UART
// to a host endpoint and runs until stopped.

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <unistd.h>

#include "app/cli.h"
#include "app/config_report.h"
#include "app/endpoints.h"
#include "app/registry.h"
#include "app/stop_report.h"
#include "core/loader.h"
#include "core/log.h"
#include "core/machine.h"
#include "core/profile_loader.h"
#include "debug/debugger.h"
#include "debug/gdb.h"
#include "debug/tracer.h"
#include "i2c/catalog.h"
#include "net/network.h"
#include "net/pcap.h"
#include "net/router/router_network.h"
#include "periph/dummy.h"
#include "periph/flash.h"
#include "i2c/device.h"
#include "periph/sctrl.h"
#include "periph/uart.h"
#include "periph/wifi/mac.h"

namespace {

volatile std::sig_atomic_t g_stop = 0;

extern "C" void request_stop(int) { g_stop = 1; }

// Installs the stop handlers for SIGINT and SIGTERM and puts the previous ones
// back when destroyed.
class StopSignals {
  public:
    StopSignals() {
        struct sigaction sa {};
        sa.sa_handler = request_stop;
        sigemptyset(&sa.sa_mask);
        ::sigaction(SIGINT, &sa, &old_int_);
        ::sigaction(SIGTERM, &sa, &old_term_);
    }
    ~StopSignals() {
        ::sigaction(SIGINT, &old_int_, nullptr);
        ::sigaction(SIGTERM, &old_term_, nullptr);
    }
    StopSignals(const StopSignals &)            = delete;
    StopSignals &operator=(const StopSignals &) = delete;

  private:
    struct sigaction old_int_ {
    }, old_term_{};
};

std::filesystem::path executable_path(const char *argv0) {
    std::error_code ec;
    auto            exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) return exe;
    return std::filesystem::absolute(argv0, ec);
}

// Mounts `file` on the flash module `name`, or on the profile's only flash
// module when `name` is empty.
void mount_flash(bk::Machine &machine, const bk::Profile &profile, const std::string &name, const std::string &file) {
    bk::Flash *flash = nullptr;
    if (!name.empty()) {
        flash = dynamic_cast<bk::Flash *>(machine.module(name));
        if (!flash) throw std::invalid_argument("no flash named " + name + " in profile " + profile.name);
    } else {
        for (const bk::ModuleSpec &m : profile.modules) {
            auto *f = dynamic_cast<bk::Flash *>(machine.module(m.name));
            if (!f) continue;
            if (flash)
                throw std::invalid_argument("profile " + profile.name +
                                            " has more than one flash; use --flash-mount NAME=FILE");
            flash = f;
        }
        if (!flash) throw std::invalid_argument("no flash in profile " + profile.name);
    }
    if (flash->mounted()) throw std::invalid_argument("--flash-mount given twice for " + flash->name());
    flash->mount(file);
}

// The random source of the virtual access point: a generator seeded with
// `seed`, so that runs repeat, or the default (std::random_device) without one.
bk::Authenticator::Random seeded_random(std::optional<uint64_t> seed) {
    if (!seed) return {};
    auto engine = std::make_shared<std::mt19937_64>(*seed);
    return [engine](std::span<uint8_t> out) {
        for (uint8_t &b : out) b = static_cast<uint8_t>((*engine)());
    };
}

// Runs the machine with a GDB server. A stop condition, a breakpoint or a
// client's interrupt halts it and hands it to the client; a halt with no client
// connected waits for one. Returns when the program ends (`ended`, or the CPU
// stopped), a signal comes while halted or the client kills the run.
void run_under_gdb(bk::Machine                 &machine,
                   const bk::Profile           &profile,
                   bk::Debugger                &debugger,
                   const bk::GdbAddress        &address,
                   bool                         wait,
                   const std::function<bool()> &ended) {
    using Stop = bk::GdbSession::Stop;
    bk::GdbServer server(address.host, address.port);
    std::cout << "gdb: listening on " << address.host << ":" << server.port() << std::endl;
    bk::GdbSession session(machine, debugger, [&] { return bk::stop_report(profile, machine); });
    bk::Scheduler &scheduler = machine.scheduler();

    // Halted: the client gets the machine. `told` when the client already has
    // the stop reply or will ask for it with `?` (it has just connected).
    bool halted = wait, told = true;
    if (wait) {
        std::cout << "gdb: waiting for a client" << std::endl;
        session.stop_reply(Stop::Start);
    }
    for (;;) {
        if (halted) {
            if (!server.connected()) {
                if (!wait) std::cout << "gdb: halted, waiting for a client" << std::endl;
                if (!server.accept_client()) return; // a signal
                told = true;
            }
            if (!told) server.send(session.last_reply());
            told                       = false;
            wait                       = false;
            bk::GdbSession::Action act = server.serve(session);
            if (g_stop || act == bk::GdbSession::Action::Kill) return;
            debugger.resume();
            if (act == bk::GdbSession::Action::Step) {
                scheduler.step(1);
                if (scheduler.stopped() || ended()) {
                    server.send(session.stop_reply(Stop::Exited));
                    return;
                }
                server.send(session.stop_reply(Stop::Step));
                told = true;
                continue;
            }
            halted = false; // Continue, or Detach: run on
        }

        bool     interrupted = false, attached = false;
        unsigned slices = 0;
        scheduler.run_forever([&] {
            if (ended() || debugger.should_stop()) return true;
            // A socket poll every 16 slices.
            if (++slices % 16) return false;
            const bool had = server.connected();
            if (!server.poll()) return false;
            (had ? interrupted : attached) = true;
            return true;
        });
        if (ended() || scheduler.stopped()) {
            server.send(session.stop_reply(Stop::Exited));
            return;
        }
        halted = true;
        if (attached) {
            // The client asks for the stop reply itself.
            session.stop_reply(Stop::Start);
            told = true;
        } else if (interrupted) {
            session.stop_reply(Stop::Interrupt);
        } else {
            // A client learns why from the stop reply.
            if (!server.connected()) std::cerr << "stopped: " << debugger.reason() << std::endl;
            session.stop_reply(Stop::Condition);
        }
    }
}

int run(int argc, char **argv) {
    bk::CliOptions options = bk::parse_cli(argc, argv);
    if (options.help) {
        std::cout << bk::usage() << std::flush;
        return 0;
    }
    bk::Logger::configure(
        std::cerr,
        bk::colour_enabled(::isatty(STDERR_FILENO) != 0, std::getenv("NO_COLOR"), std::getenv("FORCE_COLOR")));
    for (const auto &[name, level] : options.log_levels) bk::Logger::set_level(name, level);
    // A new flash file is blank, so without a load there would be nothing to run.
    if (options.loads.empty())
        for (const auto &[name, file] : options.flash_mounts)
            if (!std::filesystem::exists(file))
                throw std::invalid_argument("flash file " + file + " does not exist; a new one needs --load");

    bk::Profile profile = bk::load_profile(options.profile, bk::profile_dir(executable_path(argv[0])));
    // The devices outlive the machine that talks to them.
    std::vector<std::pair<std::string, std::unique_ptr<bk::I2cDevice>>> i2c_devices;
    for (const auto &[bus, spec] : options.i2c) i2c_devices.emplace_back(bus, bk::parse_device_spec(spec));
    bk::Machine machine(profile, bk::builtin_registry());
    if (options.print_config) {
        std::cout << bk::config_report(options, profile, machine) << std::flush;
        return 0;
    }
    // Files are mounted first, so the loads below go to them.
    for (const auto &[name, file] : options.flash_mounts) mount_flash(machine, profile, name, file);
    std::vector<bk::LoadAction> loads = bk::plan_loads(machine, options.loads);
    bk::apply(loads);
    for (const auto &[bus, device] : i2c_devices) {
        auto *controller = dynamic_cast<bk::I2cBus *>(machine.module(bus));
        if (!controller) throw std::invalid_argument("no I2C bus named " + bus + " in profile " + profile.name);
        controller->attach(device.get());
    }

    // A write to a closed stdout must not kill the emulator.
    std::signal(SIGPIPE, SIG_IGN);
    // Installed before anything is printed, so whoever reads the output can ask
    // for a stop at once, and before the endpoints exist, so a stop request can
    // never leave a terminal in raw mode; the run loop below checks the flag
    // before each step.
    StopSignals stop_signals;

    // Declared after the machine, so it goes first; the MAC is detached from it
    // before that.
    std::unique_ptr<bk::Network>       network;
    std::unique_ptr<bk::RouterNetwork> router_network;
    std::unique_ptr<bk::PcapWriter>    pcap;
    std::unique_ptr<bk::CapturingAir>  capture;
    bk::WifiMac                       *mac = nullptr;
    bk::WifiAir                       *air = nullptr;
    // The channel the firmware's radio is on, when the access point knows it.
    bk::AccessPoint::TunedChannel radio;
    if (!options.publish.empty() || options.ssid || options.wifi_ap) {
        mac = dynamic_cast<bk::WifiMac *>(machine.module("MAC"));
        if (!mac)
            throw std::invalid_argument(std::string(options.wifi_ap           ? "--wifi-ap"
                                                    : options.publish.empty() ? "--ssid"
                                                                              : "--publish") +
                                        " needs a profile with a WiFi MAC module named MAC");
        if (options.wifi_ap) {
            // The access point is heard only while the firmware's radio is
            // tuned to its channel, which the RC stand-in holds.
            auto                         *rc = dynamic_cast<bk::Dummy *>(machine.module("RC"));
            bk::AccessPoint::TunedChannel tuned;
            if (rc) tuned = [rc] { return bk::channel_from_rc(rc->peek(0x94)); };
            radio = tuned;
            bk::ApConfig ap{*options.wifi_ap, options.wifi_password, options.wifi_channel};
            router_network = std::make_unique<bk::RouterNetwork>(std::move(ap),
                                                                 options.publish,
                                                                 std::move(tuned),
                                                                 bk::Network::kDefaultPollNs,
                                                                 bk::Network::steady_wall_ns,
                                                                 bk::host_resolver(),
                                                                 bk::Nat::kDnsPort,
                                                                 options.wifi_internet,
                                                                 seeded_random(options.seed));
            bk::DnsOverrides dns;
            for (const auto &[name, ip] : options.dns) dns.add(name, ip);
            router_network->set_dns(std::move(dns));
            std::vector<bk::Router::Reverse> reverse;
            for (const bk::CliOptions::Reverse &r : options.reverse) {
                reverse.push_back({r.udp, r.guest_port, r.host, r.host_port});
                std::cout << (r.udp ? "udp" : "tcp") << " guest -> 10.0.2.2:" << r.guest_port << " -> "
                          << (r.host >> 24) << '.' << (r.host >> 16 & 255) << '.' << (r.host >> 8 & 255) << '.'
                          << (r.host & 255) << ':' << r.host_port << std::endl;
            }
            router_network->set_reverse(std::move(reverse));
            air = router_network.get();
            for (const bk::Publish &p : router_network->addresses()) std::cout << bk::describe(p) << std::endl;
        } else {
            network = std::make_unique<bk::Network>(options.publish, bk::Network::kDefaultMac, options.ssid);
            air     = network.get();
            for (const bk::Publish &p : network->addresses()) std::cout << bk::describe(p) << std::endl;
        }
        if (options.pcap) {
            // Opening a named pipe waits for its reader.
            if (std::filesystem::is_fifo(*options.pcap))
                std::cout << "pcap: waiting for a reader of " << *options.pcap << std::endl;
            pcap    = std::make_unique<bk::PcapWriter>(*options.pcap);
            capture = std::make_unique<bk::CapturingAir>(*air, *pcap, bk::Logger::get("net.pcap"), radio);
            air     = capture.get();
            std::cout << "pcap: recording WiFi frames to " << *options.pcap << std::endl;
        }
        mac->attach(air);
    }

    // Declared after the machine: destroyed (and terminals restored) first.
    std::map<std::string, std::unique_ptr<bk::ByteEndpoint>> endpoints;
    for (const auto &[name, spec] : options.uart) {
        if (!dynamic_cast<bk::Uart *>(machine.module(name)))
            throw std::invalid_argument("no UART named " + name + " in profile " + profile.name);
    }
    for (const bk::ModuleSpec &m : profile.modules) {
        auto *uart = dynamic_cast<bk::Uart *>(machine.module(m.name));
        if (!uart) continue;
        const std::string &name     = m.name;
        auto               given    = options.uart.find(name);
        auto               endpoint = bk::make_endpoint(given == options.uart.end() ? "pty" : given->second);
        if (!endpoint) {
            std::cout << name << ": none" << std::endl;
            continue;
        }
        uart->attach(endpoint.get());
        std::cout << name << ": " << endpoint->description() << std::endl;
        endpoints[name] = std::move(endpoint);
    }

    // The images are in place and the options checked: the eFuse key may come
    // from the images.
    bk::setup_efuse(machine, profile, options.efuse);
    machine.cpu().reset(0);
    // The chip powers down in deep sleep and only a wake-up brings it back,
    // which is not emulated: the run ends there.
    auto        *sctrl = dynamic_cast<bk::Sctrl *>(machine.module("SCTRL"));
    bk::Debugger debugger(machine);
    for (uint32_t addr : options.breakpoints) debugger.add_breakpoint(addr);
    if (options.stop_after_ms) debugger.stop_after_ns(*options.stop_after_ms * 1'000'000);
    for (const auto &[uart, text] : options.stop_on_uart) debugger.stop_on_uart(uart, text);
    // A bad region name is better reported now than after a long run.
    for (const bk::DumpSpec &d : options.dumps) bk::region_bytes(machine, d, false);
    for (const bk::WatchSpec &w : options.watches) debugger.add_watch(w);
    if (options.watch_stop) debugger.stop_on_watch();
    std::ofstream trace_out;
    if (options.trace_file) {
        trace_out.open(*options.trace_file, std::ios::trunc);
        if (!trace_out) throw std::runtime_error("cannot write " + *options.trace_file);
    }
    bk::Tracer tracer(machine, options.trace_file ? &trace_out : nullptr);
    if (options.trace_calls) tracer.trace_calls();
    for (const auto &[from, to] : options.trace_pc) tracer.trace_pc(from, to);
    if (options.hits_file) tracer.count_hits();
    auto ended = [&] { return g_stop != 0 || (sctrl && sctrl->deep_sleep()); };
    if (options.gdb)
        run_under_gdb(machine, profile, debugger, *options.gdb, options.gdb_wait, ended);
    else
        machine.scheduler().run_forever([&] { return ended() || debugger.should_stop(); });
    // The last bytes of a burst are not due yet.
    for (const auto &[name, endpoint] : endpoints)
        if (auto *uart = dynamic_cast<bk::Uart *>(machine.module(name))) uart->flush();
    if (sctrl && sctrl->deep_sleep())
        std::cout << "The firmware put the chip into deep sleep; wake-up is not emulated, stopping." << std::endl;
    // A stdio terminal may still be raw, where a newline does not return the
    // carriage.
    std::string report = bk::stop_report(profile, machine);
    // The report starts with an empty line.
    if (std::string reason = debugger.reason(); !reason.empty()) report.insert(1, "stopped: " + reason + "\n");
    for (const auto &[addr, size] : options.show_mem) {
        char head[64];
        std::snprintf(head, sizeof head, "memory at 0x%08X, %u bytes\n", addr, size);
        report += head + bk::hexdump(machine.bus().memory(), addr, size);
    }
    if (options.hits_file) {
        std::ofstream hits(*options.hits_file, std::ios::trunc);
        tracer.write_hits(hits);
        hits.close();
        report +=
            hits ? "block counts written to " + *options.hits_file + "\n" : "cannot write " + *options.hits_file + "\n";
    }
    for (const bk::DumpSpec &d : options.dumps) {
        const std::string what = d.region.empty() ? [&] {
            char buf[48];
            std::snprintf(buf, sizeof buf, "0x%08X, %u bytes", d.addr, d.size);
            return std::string(buf);
        }()
                                                  : d.region;
        try {
            const std::vector<uint8_t> bytes = bk::region_bytes(machine, d);
            std::ofstream              out(d.file, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            out.close();
            if (!out) throw std::runtime_error("cannot write " + d.file);
            report += "dump of " + what + " written to " + d.file + " (" + std::to_string(bytes.size()) + " bytes)\n";
        } catch (const std::exception &e) {
            report += "dump of " + what + " failed: " + e.what() + "\n";
        }
    }
    if (::isatty(STDERR_FILENO))
        for (size_t at = 0; (at = report.find('\n', at)) != std::string::npos; at += 2) report.insert(at, 1, '\r');
    std::cerr << report << std::flush;

    if (mac) mac->attach(nullptr);
    if (network) network->close();
    if (router_network) router_network->close();
    // Detach before the endpoints go away.
    for (const auto &[name, endpoint] : endpoints)
        if (auto *uart = dynamic_cast<bk::Uart *>(machine.module(name))) uart->attach(nullptr);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::cout.flush();
        std::cerr << "error: " << e.what() << std::endl;
        return 2;
    }
}
