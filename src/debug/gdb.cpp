#include "debug/gdb.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace bk {

namespace {

constexpr uint32_t kBitT     = 0x20;
constexpr uint32_t kMaxRead  = 0x4000;
constexpr unsigned kCpsrRegs = 16; // r0..r15, then cpsr

const char kTargetXml[] = "<?xml version=\"1.0\"?>\n"
                          "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
                          "<target version=\"1.0\">\n"
                          "<architecture>armv5te</architecture>\n"
                          "<feature name=\"org.gnu.gdb.arm.core\">\n"
                          "<reg name=\"r0\" bitsize=\"32\"/>\n"
                          "<reg name=\"r1\" bitsize=\"32\"/>\n"
                          "<reg name=\"r2\" bitsize=\"32\"/>\n"
                          "<reg name=\"r3\" bitsize=\"32\"/>\n"
                          "<reg name=\"r4\" bitsize=\"32\"/>\n"
                          "<reg name=\"r5\" bitsize=\"32\"/>\n"
                          "<reg name=\"r6\" bitsize=\"32\"/>\n"
                          "<reg name=\"r7\" bitsize=\"32\"/>\n"
                          "<reg name=\"r8\" bitsize=\"32\"/>\n"
                          "<reg name=\"r9\" bitsize=\"32\"/>\n"
                          "<reg name=\"r10\" bitsize=\"32\"/>\n"
                          "<reg name=\"r11\" bitsize=\"32\"/>\n"
                          "<reg name=\"r12\" bitsize=\"32\"/>\n"
                          "<reg name=\"sp\" bitsize=\"32\" type=\"data_ptr\"/>\n"
                          "<reg name=\"lr\" bitsize=\"32\"/>\n"
                          "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>\n"
                          "<reg name=\"cpsr\" bitsize=\"32\"/>\n"
                          "</feature>\n"
                          "</target>\n";

std::string to_hex(const uint8_t *data, size_t size) {
    static const char digits[] = "0123456789abcdef";
    std::string       out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out += digits[data[i] >> 4];
        out += digits[data[i] & 15];
    }
    return out;
}

std::string to_hex(const std::string &text) {
    return to_hex(reinterpret_cast<const uint8_t *>(text.data()), text.size());
}

// A 32-bit register as gdb wants it: little-endian bytes.
std::string word_hex(uint32_t v) {
    const uint8_t b[4] = {static_cast<uint8_t>(v),
                          static_cast<uint8_t>(v >> 8),
                          static_cast<uint8_t>(v >> 16),
                          static_cast<uint8_t>(v >> 24)};
    return to_hex(b, 4);
}

int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::optional<std::vector<uint8_t>> from_hex(const std::string &hex) {
    if (hex.size() % 2) return std::nullopt;
    std::vector<uint8_t> out;
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<uint8_t>(hi << 4 | lo));
    }
    return out;
}

std::optional<uint32_t> le_word(const std::string &hex) {
    auto b = from_hex(hex);
    if (!b || b->size() != 4) return std::nullopt;
    return (*b)[0] | (*b)[1] << 8 | (*b)[2] << 16 | static_cast<uint32_t>((*b)[3]) << 24;
}

// A number in hex, as the protocol writes addresses and lengths.
std::optional<uint32_t> number(const std::string &hex) {
    if (hex.empty() || hex.size() > 8) return std::nullopt;
    uint32_t v = 0;
    for (char c : hex) {
        const int n = nibble(c);
        if (n < 0) return std::nullopt;
        v = v << 4 | static_cast<uint32_t>(n);
    }
    return v;
}

} // namespace

GdbSession::GdbSession(Machine &machine, Debugger &debugger, std::function<std::string()> report)
    : machine_(machine), debugger_(debugger), report_(std::move(report)) {}

std::string GdbSession::stop_reply(Stop why) {
    std::string reply;
    switch (why) {
        case Stop::Exited: reply = "W00"; break;
        case Stop::Interrupt: reply = "T02"; break;
        case Stop::Start: reply = "S05"; break;
        case Stop::Step:
        case Stop::Condition: {
            reply = "T05";
            if (auto w = debugger_.watchpoint_hit()) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%s:%x;", w->write ? "watch" : "rwatch", w->addr);
                reply += buf;
            } else if (machine_.cpu().breakpoint_hit() && machine_.scheduler().paused()) {
                reply += "swbreak:;";
            }
            break;
        }
    }
    last_stop_ = reply;
    return reply;
}

GdbSession::Result GdbSession::handle(const std::string &p) {
    auto reply = [](std::string r) { return Result{Action::Reply, std::move(r)}; };
    if (p.empty()) return reply("");
    switch (p[0]) {
        case '?': return reply(last_stop_);
        case 'g': return reply(read_registers());
        case 'G': return reply(write_registers(p.substr(1)) ? "OK" : "E01");
        case 'p': {
            auto n = number(p.substr(1));
            return reply(n ? read_register(*n) : "E01");
        }
        case 'P': {
            auto eq = p.find('=');
            if (eq == std::string::npos) return reply("E01");
            auto n = number(p.substr(1, eq - 1));
            auto v = le_word(p.substr(eq + 1));
            return reply(n && v && write_register(*n, *v) ? "OK" : "E01");
        }
        case 'm': return reply(read_memory(p.substr(1)));
        case 'M': return reply(write_memory(p.substr(1)));
        case 'c':
        case 's':
        case 'C':
        case 'S': {
            // c[addr], s[addr]; C sig[;addr], S sig[;addr]: the signal is dropped.
            std::string addr = p.substr(1);
            if (p[0] == 'C' || p[0] == 'S') {
                auto semi = addr.find(';');
                addr      = semi == std::string::npos ? "" : addr.substr(semi + 1);
            }
            if (!addr.empty()) {
                auto a = number(addr);
                if (!a) return reply("E01");
                write_register(15, *a);
            }
            return Result{p[0] == 'c' || p[0] == 'C' ? Action::Continue : Action::Step, ""};
        }
        case 'k': return Result{Action::Kill, ""};
        case 'D': return Result{Action::Detach, "OK"};
        case 'Z':
        case 'z': return reply(point(p, p[0] == 'Z'));
        case 'H':
        case 'T': return reply("OK");
        default: break;
    }
    // vContSupported: without it gdb steps an ARM target by itself.
    if (p.starts_with("qSupported"))
        return reply("PacketSize=4000;qXfer:features:read+;swbreak+;QStartNoAckMode+;vContSupported+");
    if (p.starts_with("qXfer:features:read:")) return reply(features(p.substr(20)));
    if (p == "qAttached") return reply("1");
    if (p == "qfThreadInfo") return reply("m1");
    if (p == "qsThreadInfo") return reply("l");
    if (p == "qC") return reply("QC1");
    if (p.starts_with("qSymbol")) return reply("OK");
    if (p.starts_with("qRcmd,")) return reply(monitor(p.substr(6)));
    if (p == "QStartNoAckMode") return reply("OK");
    if (p == "vKill" || p.starts_with("vKill;")) return Result{Action::Kill, "OK"};
    // Without vCont gdb steps by itself, with a breakpoint after the
    // instruction. The first action applies to the only thread.
    if (p == "vCont?") return reply("vCont;c;C;s;S");
    if (p.starts_with("vCont;") && p.size() > 6) {
        const char a = p[6];
        if (a == 'c' || a == 'C') return Result{Action::Continue, ""};
        if (a == 's' || a == 'S') return Result{Action::Step, ""};
        return reply("E01");
    }
    return reply("");
}

std::string GdbSession::read_registers() {
    std::string out;
    for (unsigned n = 0; n <= kCpsrRegs; ++n) out += read_register(n);
    return out;
}

bool GdbSession::write_registers(const std::string &hex) {
    if (hex.size() != (kCpsrRegs + 1) * 8) return false;
    std::vector<uint32_t> values;
    for (unsigned n = 0; n <= kCpsrRegs; ++n) {
        auto v = le_word(hex.substr(n * 8, 8));
        if (!v) return false;
        values.push_back(*v);
    }
    // cpsr first: the pc write takes the state from it.
    write_register(kCpsrRegs, values[kCpsrRegs]);
    for (unsigned n = 0; n < kCpsrRegs; ++n) write_register(n, values[n]);
    return true;
}

std::string GdbSession::read_register(unsigned n) {
    Cpu &cpu = machine_.cpu();
    if (n < 16) return word_hex(cpu.reg(static_cast<Reg>(n)));
    if (n == kCpsrRegs) return word_hex(cpu.reg(Reg::CPSR));
    return "E01";
}

bool GdbSession::write_register(unsigned n, uint32_t value) {
    Cpu &cpu = machine_.cpu();
    if (n > kCpsrRegs) return false;
    if (n < 15) {
        cpu.set_reg(static_cast<Reg>(n), value);
        return true;
    }
    const uint32_t pc = n == 15 ? value : cpu.reg(Reg::PC);
    if (n == kCpsrRegs) cpu.set_reg(Reg::CPSR, value);
    // A pc write takes the state from bit 0: keep the one the cpsr names.
    const bool thumb = (cpu.reg(Reg::CPSR) & kBitT) != 0;
    cpu.set_reg(Reg::PC, (pc & ~1u) | (thumb ? 1u : 0u));
    return true;
}

std::string GdbSession::read_memory(const std::string &args) {
    auto comma = args.find(',');
    if (comma == std::string::npos) return "E01";
    auto addr = number(args.substr(0, comma));
    auto len  = number(args.substr(comma + 1));
    if (!addr || !len) return "E01";
    try {
        std::vector<uint8_t> bytes = machine_.bus().memory().read(*addr, std::min(*len, kMaxRead));
        return to_hex(bytes.data(), bytes.size());
    } catch (const BusError &) {
        return "E01";
    }
}

std::string GdbSession::write_memory(const std::string &args) {
    auto comma = args.find(',');
    auto colon = args.find(':');
    if (comma == std::string::npos || colon == std::string::npos || colon < comma) return "E01";
    auto addr  = number(args.substr(0, comma));
    auto len   = number(args.substr(comma + 1, colon - comma - 1));
    auto bytes = from_hex(args.substr(colon + 1));
    if (!addr || !len || !bytes || bytes->size() != *len) return "E01";
    try {
        machine_.bus().write_memory(*addr, *bytes);
    } catch (const std::exception &) {
        return "E01";
    }
    return "OK";
}

std::string GdbSession::point(const std::string &p, bool insert) {
    // Ztype,addr,kind
    if (p.size() < 4 || p[2] != ',') return "E01";
    const char type   = p[1];
    auto       second = p.find(',', 3);
    if (second == std::string::npos) return "E01";
    auto addr = number(p.substr(3, second - 3));
    auto kind = number(p.substr(second + 1, p.find(';', second) - second - 1));
    if (!addr || !kind) return "E01";
    switch (type) {
        case '0':
        case '1':
            if (insert)
                machine_.cpu().add_breakpoint(*addr);
            else
                machine_.cpu().remove_breakpoint(*addr);
            return "OK";
        case '2':
        case '3':
        case '4': {
            const auto key = std::make_tuple(type, *addr, *kind);
            if (insert) {
                if (watchpoints_.count(key)) return "OK";
                try {
                    watchpoints_[key] = debugger_.add_watchpoint(*addr, *kind, type != '2', type != '3');
                } catch (const std::exception &) {
                    return "E01";
                }
            } else if (auto it = watchpoints_.find(key); it != watchpoints_.end()) {
                debugger_.remove_watchpoint(it->second);
                watchpoints_.erase(it);
            }
            return "OK";
        }
        default: return "";
    }
}

std::string GdbSession::monitor(const std::string &hex) {
    auto bytes = from_hex(hex);
    if (!bytes) return "E01";
    const std::string command(bytes->begin(), bytes->end());
    std::string       out;
    if (command == "report") {
        out = report_();
    } else if (command == "time") {
        char buf[64];
        std::snprintf(buf, sizeof buf, "device time %.6f ms\n", machine_.scheduler().now_ns() / 1e6);
        out = buf;
    } else {
        out = "monitor commands: report (the stop report), time (the device time)\n";
    }
    return to_hex(out);
}

std::string GdbSession::features(const std::string &args) {
    // target.xml:offset,length
    const std::string name = "target.xml:";
    if (!args.starts_with(name)) return "E00";
    auto comma = args.find(',');
    if (comma == std::string::npos) return "E00";
    auto off = number(args.substr(name.size(), comma - name.size()));
    auto len = number(args.substr(comma + 1));
    if (!off || !len) return "E00";
    const std::string xml = kTargetXml;
    if (*off >= xml.size()) return "l";
    const std::string chunk = xml.substr(*off, *len);
    return (*off + chunk.size() >= xml.size() ? "l" : "m") + chunk;
}

// ---- Server ----

GdbServer::GdbServer(const std::string &host, uint16_t port) {
    listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_ < 0) throw std::runtime_error(std::string("gdb: socket: ") + std::strerror(errno));
    int one = 1;
    ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) {
        ::close(listen_);
        throw std::runtime_error("gdb: bad address " + host);
    }
    if (::bind(listen_, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0 || ::listen(listen_, 1) < 0) {
        const std::string why = std::strerror(errno);
        ::close(listen_);
        throw std::runtime_error("gdb: cannot listen on " + host + ":" + std::to_string(port) + ": " + why);
    }
    socklen_t size = sizeof a;
    ::getsockname(listen_, reinterpret_cast<sockaddr *>(&a), &size);
    port_ = ntohs(a.sin_port);
    ::fcntl(listen_, F_SETFL, ::fcntl(listen_, F_GETFL) | O_NONBLOCK);
}

GdbServer::~GdbServer() {
    disconnect();
    if (listen_ >= 0) ::close(listen_);
}

void GdbServer::disconnect() {
    if (client_ >= 0) ::close(client_);
    client_ = -1;
    no_ack_ = false;
    in_.clear();
}

bool GdbServer::poll() {
    if (client_ < 0) {
        int fd = ::accept(listen_, nullptr, nullptr);
        if (fd < 0) return false;
        client_ = fd;
        int one = 1;
        ::setsockopt(client_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        return true;
    }
    char    buf[256];
    ssize_t n = ::recv(client_, buf, sizeof buf, MSG_DONTWAIT);
    if (n == 0) {
        disconnect();
        return false;
    }
    if (n < 0) return false;
    in_.append(buf, static_cast<size_t>(n));
    if (auto at = in_.find('\x03'); at != std::string::npos) {
        in_.erase(at, 1);
        return true;
    }
    return false;
}

bool GdbServer::accept_client() {
    while (client_ < 0) {
        pollfd p{listen_, POLLIN, 0};
        if (::poll(&p, 1, -1) < 0 && errno == EINTR) return false;
        poll();
    }
    return true;
}

std::optional<std::string> GdbServer::receive() {
    for (;;) {
        // Acks are dropped; a Ctrl-C outside a packet is an interrupt.
        while (!in_.empty() && (in_[0] == '+' || in_[0] == '-' || (in_[0] != '$' && in_[0] != '\x03'))) in_.erase(0, 1);
        if (!in_.empty() && in_[0] == '\x03') {
            in_.erase(0, 1);
            return std::string("\x03");
        }
        auto hash = in_.find('#');
        if (!in_.empty() && hash != std::string::npos && in_.size() >= hash + 3) {
            std::string payload = in_.substr(1, hash - 1);
            in_.erase(0, hash + 3);
            if (!no_ack_) ::send(client_, "+", 1, MSG_NOSIGNAL);
            // Escaped bytes: } then the byte XOR 0x20.
            std::string plain;
            for (size_t i = 0; i < payload.size(); ++i)
                plain +=
                    payload[i] == '}' && i + 1 < payload.size() ? static_cast<char>(payload[++i] ^ 0x20) : payload[i];
            return plain;
        }
        char    buf[4096];
        ssize_t n = ::recv(client_, buf, sizeof buf, 0);
        if (n <= 0) return std::nullopt;
        in_.append(buf, static_cast<size_t>(n));
    }
}

void GdbServer::send(const std::string &payload) {
    if (client_ < 0) return;
    uint8_t sum = 0;
    for (char c : payload) sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
    char tail[4];
    std::snprintf(tail, sizeof tail, "#%02x", sum);
    const std::string packet = "$" + payload + tail;
    ::send(client_, packet.data(), packet.size(), MSG_NOSIGNAL);
}

GdbSession::Action GdbServer::serve(GdbSession &session) {
    for (;;) {
        auto packet = receive();
        if (!packet) {
            disconnect();
            return GdbSession::Action::Detach;
        }
        if (*packet == "\x03") continue; // already stopped
        GdbSession::Result r = session.handle(*packet);
        switch (r.action) {
            case GdbSession::Action::Reply:
                send(r.reply);
                if (*packet == "QStartNoAckMode") no_ack_ = true;
                break;
            case GdbSession::Action::Detach:
                send(r.reply);
                disconnect();
                return r.action;
            case GdbSession::Action::Kill:
                if (!r.reply.empty()) send(r.reply);
                disconnect();
                return r.action;
            default: return r.action;
        }
    }
}

} // namespace bk
