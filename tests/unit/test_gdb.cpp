#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include "app/registry.h"
#include "core/machine.h"
#include "core/profile.h"
#include "debug/debugger.h"
#include "debug/gdb.h"

using namespace bk;

namespace {

constexpr uint32_t kRam = 0x00400000;

Profile chip() {
    Profile p;
    p.name         = "TEST";
    p.insns_per_us = 100;
    p.win_base     = 0x00800000;
    p.win_size     = 0x00100000;
    p.memory       = {
        {"CODE", 0,    0x10000, std::nullopt, true },
        {"RAM",  kRam, 0x1000,  std::nullopt, false},
    };
    return p;
}

void put(Machine &m, uint32_t addr, uint32_t w) {
    const uint8_t b[4] = {static_cast<uint8_t>(w),
                          static_cast<uint8_t>(w >> 8),
                          static_cast<uint8_t>(w >> 16),
                          static_cast<uint8_t>(w >> 24)};
    m.bus().write_memory(addr, b);
}

struct Rig {
    Machine    machine{chip(), builtin_registry()};
    Debugger   debugger{machine};
    GdbSession session{machine, debugger, [] { return std::string("the report\n"); }};
    Rig() {
        put(machine, 0x00, 0xE59F10F8); // ldr r1, [pc, #0xF8]: kRam + 0x10
        put(machine, 0x04, 0xE3A00041); // mov r0, #0x41
        put(machine, 0x08, 0xE5810000); // str r0, [r1]
        put(machine, 0x0C, 0xEAFFFFFE); // b .
        put(machine, 0x100, kRam + 0x10);
        machine.cpu().reset(0);
    }
    std::string reply(const std::string &packet) {
        GdbSession::Result r = session.handle(packet);
        REQUIRE(r.action == GdbSession::Action::Reply);
        return r.reply;
    }
};

} // namespace

TEST_CASE("gdb: registers are r0-r15 and cpsr, little-endian; a pc write keeps the state") {
    Rig r;
    r.machine.cpu().set_reg(Reg::R1, 0x12345678);
    std::string g = r.reply("g");
    REQUIRE(g.size() == 17 * 8);
    CHECK(g.substr(8, 8) == "78563412");
    CHECK(g.substr(16 * 8) == "d3000000"); // SVC, I and F
    CHECK(r.reply("p10") == "d3000000");
    CHECK(r.reply("p11") == "E01");

    CHECK(r.reply("P2=efbeadde") == "OK");
    CHECK(r.machine.cpu().reg(Reg::R2) == 0xDEADBEEF);
    CHECK(r.reply("P10=f3000000") == "OK"); // cpsr with T
    CHECK(r.reply("Pf=01020000") == "OK");  // pc 0x201
    CHECK(r.machine.cpu().reg(Reg::PC) == 0x200);
    CHECK((r.machine.cpu().reg(Reg::CPSR) & 0x20) != 0);

    std::string all = r.reply("g");
    CHECK(r.reply("G" + all) == "OK");
    CHECK(r.reply("g") == all);
    CHECK(r.reply("G00") == "E01");
}

TEST_CASE("gdb: memory reads RAM and code, writes RAM, refuses registers") {
    Rig r;
    CHECK(r.reply("m4,4") == "4100a0e3");
    CHECK(r.reply("M400000,2:abcd") == "OK");
    CHECK(r.reply("m400000,3") == "abcd00");
    CHECK(r.reply("m800000,4") == "E01");
    CHECK(r.reply("M800000,1:00") == "E01");
    CHECK(r.reply("M400000,2:ab") == "E01");
}

TEST_CASE("gdb: a breakpoint stops a continue, with swbreak in the stop reply") {
    Rig r;
    CHECK(r.reply("Z0,8,4") == "OK");
    CHECK(r.session.handle("c").action == GdbSession::Action::Continue);
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.cpu().reg(Reg::PC) == 8);
    CHECK(r.session.stop_reply(GdbSession::Stop::Condition) == "T05swbreak:;");
    CHECK(r.reply("?") == "T05swbreak:;");
    CHECK(r.reply("z0,8,4") == "OK");
}

TEST_CASE("gdb: a write watchpoint stops after the store and names the address") {
    Rig r;
    CHECK(r.reply("Z2,400010,4") == "OK");
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.scheduler().paused());
    CHECK(r.session.stop_reply(GdbSession::Stop::Condition) == "T05watch:400010;");
    CHECK(r.debugger.reason() == "watchpoint: write at 0x00400010");
    r.debugger.resume();
    CHECK(r.reply("z2,400010,4") == "OK");
    r.machine.scheduler().step();
    CHECK_FALSE(r.machine.scheduler().paused());
}

TEST_CASE("gdb: step, kill, detach, interrupt and exit replies") {
    Rig r;
    CHECK(r.session.handle("s").action == GdbSession::Action::Step);
    CHECK(r.session.handle("c10").action == GdbSession::Action::Continue);
    CHECK(r.machine.cpu().reg(Reg::PC) == 0x10);
    CHECK(r.session.handle("k").action == GdbSession::Action::Kill);
    GdbSession::Result d = r.session.handle("D");
    CHECK(d.action == GdbSession::Action::Detach);
    CHECK(d.reply == "OK");
    CHECK(r.session.stop_reply(GdbSession::Stop::Interrupt) == "T02");
    CHECK(r.session.stop_reply(GdbSession::Stop::Exited) == "W00");
    CHECK(r.reply("?") == "W00");
}

TEST_CASE("gdb: queries, target description in chunks and monitor commands") {
    Rig r;
    CHECK(r.reply("qSupported:multiprocess+;swbreak+") ==
          "PacketSize=4000;qXfer:features:read+;swbreak+;QStartNoAckMode+;vContSupported+");
    std::string xml, chunk;
    for (unsigned off = 0;; off += 64) {
        char packet[64];
        std::snprintf(packet, sizeof packet, "qXfer:features:read:target.xml:%x,40", off);
        chunk = r.reply(packet);
        REQUIRE(!chunk.empty());
        xml += chunk.substr(1);
        if (chunk[0] == 'l') break;
        REQUIRE(chunk[0] == 'm');
        REQUIRE(chunk.size() == 65);
    }
    CHECK(xml.find("<feature name=\"org.gnu.gdb.arm.core\">") != std::string::npos);
    CHECK(xml.find("<reg name=\"cpsr\" bitsize=\"32\"/>") != std::string::npos);
    CHECK(xml.ends_with("</target>\n"));
    CHECK(r.reply("qXfer:features:read:other.xml:0,10") == "E00");

    // "report" and "time", hex-encoded.
    CHECK(r.reply("qRcmd,7265706f7274") == "746865207265706f72740a");
    CHECK(r.reply("qRcmd,74696d65") == "6465766963652074696d6520302e303030303030206d730a");
    CHECK(r.reply("qAttached") == "1");
    CHECK(r.reply("Hg0") == "OK");
    CHECK(r.reply("vCont?") == "vCont;c;C;s;S");
    CHECK(r.session.handle("vCont;s:1").action == GdbSession::Action::Step);
    CHECK(r.session.handle("vCont;c").action == GdbSession::Action::Continue);
    CHECK(r.session.handle("vCont;C05:1;c").action == GdbSession::Action::Continue);
    CHECK(r.reply("vCont;t") == "E01");
    CHECK(r.reply("qTStatus").empty());
}

TEST_CASE("gdb server: a client connects, packets are acked and answered, Ctrl-C interrupts") {
    Rig       r;
    GdbServer server("127.0.0.1", 0);
    REQUIRE(server.port() != 0);
    CHECK_FALSE(server.poll());

    int client = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(client >= 0);
    sockaddr_in a{};
    a.sin_family      = AF_INET;
    a.sin_port        = htons(server.port());
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(client, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0);
    for (int i = 0; i < 100 && !server.connected(); ++i) server.poll();
    REQUIRE(server.connected());

    const std::string out = "+$qAttached#8f$c#63";
    REQUIRE(::send(client, out.data(), out.size(), 0) == static_cast<ssize_t>(out.size()));
    CHECK(server.serve(r.session) == GdbSession::Action::Continue);
    char        buf[256];
    std::string got;
    while (got.size() < 7) {
        ssize_t n = ::recv(client, buf, sizeof buf, 0);
        REQUIRE(n > 0);
        got.append(buf, static_cast<size_t>(n));
    }
    // An ack for each packet, a reply to the first; continue has none.
    CHECK(got == "+$1#31+");

    REQUIRE(::send(client, "\x03", 1, 0) == 1);
    bool interrupted = false;
    for (int i = 0; i < 100 && !interrupted; ++i) interrupted = server.poll();
    CHECK(interrupted);

    server.send(r.session.stop_reply(GdbSession::Stop::Interrupt));
    ssize_t n = ::recv(client, buf, sizeof buf, 0);
    CHECK(std::string(buf, static_cast<size_t>(n)) == "$T02#b6");

    ::close(client);
    CHECK(server.serve(r.session) == GdbSession::Action::Detach);
    CHECK_FALSE(server.connected());
}
