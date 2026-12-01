#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "app/registry.h"
#include "core/log.h"
#include "core/machine.h"
#include "core/profile.h"
#include "debug/debugger.h"
#include "periph/crc16.h"
#include "periph/flash.h"
#include "periph/uart.h"

using namespace bk;

namespace {

constexpr uint32_t kRam = 0x00400000, kWin = 0x00800000, kIcu = 0x00802000, kUart = 0x00802100;
constexpr uint32_t kUartData = kUart + 0x0C, kXip = 0x10000000;

constexpr uint32_t mov(unsigned rd, uint8_t imm) { return 0xE3A00000 | rd << 12 | imm; }
constexpr uint32_t str(unsigned rt, unsigned rn) { return 0xE5800000 | rn << 16 | rt << 12; }
constexpr uint32_t kBranchSelf = 0xEAFFFFFE; // b .

Profile chip() {
    Profile p;
    p.name         = "TEST";
    p.insns_per_us = 100;
    p.win_base     = kWin;
    p.win_size     = 0x00100000;
    p.memory       = {
        {"CODE", 0,    0x10000, std::nullopt,  true },
        {"RAM",  kRam, 0x1000,  uint8_t{0xAA}, false},
    };
    p.modules = {
        {"intc",  "ICU",   {{"regs", kIcu}},                      {}                           },
        {"uart",  "UART1", {{"regs", kUart}},                     {{"intc", "ICU"}, {"irq", 0}}},
        {"uart",  "UART2", {{"regs", kUart + 0x100}},             {{"intc", "ICU"}, {"irq", 1}}},
        {"flash", "FLASH", {{"xip", kXip}, {"regs", 0x00803000}}, {{"size", 34 * 4}}           },
    };
    return p;
}

void load(Machine &m, const std::vector<uint32_t> &code, uint32_t at = 0) {
    for (size_t i = 0; i < code.size(); ++i) {
        const uint32_t w        = code[i];
        const uint8_t  bytes[4] = {static_cast<uint8_t>(w),
                                   static_cast<uint8_t>(w >> 8),
                                   static_cast<uint8_t>(w >> 16),
                                   static_cast<uint8_t>(w >> 24)};
        m.bus().write_memory(at + 4 * static_cast<uint32_t>(i), bytes);
    }
}

// Sends "xab" to UART1 and then spins; r1 holds the data register from a
// literal at 0x100.
std::vector<uint32_t> send_xab() {
    return {
        0xE59F10F8, // ldr r1, [pc, #0xF8]: the literal at 0x100
        mov(0, 'x'),
        str(0, 1),
        mov(0, 'a'),
        str(0, 1),
        mov(0, 'b'),
        str(0, 1), // 0x18
        mov(2, 7), // 0x1C
        kBranchSelf,
    };
}

struct Rig {
    Machine  machine{chip(), builtin_registry()};
    Debugger debugger{machine};
    Rig() {
        load(machine, send_xab());
        load(machine, {kUartData}, 0x100);
        machine.cpu().reset(0);
    }
};

} // namespace

TEST_CASE("a UART text pauses at the next block after the write of its last byte, which is not repeated") {
    Rig r;
    r.debugger.stop_on_uart("UART1", "ab");
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.scheduler().paused());
    // The block runs to its branch: the store completes, and so does the move after it.
    CHECK(r.machine.cpu().reg(Reg::PC) == 0x20);
    CHECK(r.machine.cpu().reg(Reg::R2) == 7);
    CHECK(r.debugger.reason() == "UART1 sent \"ab\"");
    std::string sent;
    dynamic_cast<Uart *>(r.machine.module("UART1"))->observe_tx([&](uint8_t b) { sent += char(b); });
    r.machine.scheduler().step();
    CHECK(sent == "");
}

TEST_CASE("a UART text matches only as a whole and only on its UART; the time limit ends the run") {
    Rig r;
    r.debugger.stop_on_uart("", "xb");
    r.debugger.stop_on_uart("UART2", "ab");
    r.debugger.stop_after_ns(50000);
    r.machine.scheduler().run_forever([&] { return r.debugger.should_stop(); });
    CHECK_FALSE(r.machine.scheduler().paused());
    CHECK(r.machine.scheduler().now_ns() == 50000);
    CHECK(r.debugger.reason() == "device time reached 0.050 ms");
}

TEST_CASE("a UART text without a name matches on any UART") {
    Rig r;
    r.debugger.stop_on_uart("", "xa");
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.cpu().reg(Reg::PC) == 0x20);
    CHECK(r.debugger.reason() == "UART1 sent \"xa\"");
}

TEST_CASE("a UART text needs a UART that exists") {
    Rig r;
    CHECK_THROWS_WITH_AS(r.debugger.stop_on_uart("UART9", "a"), "no UART named UART9", std::invalid_argument);
    CHECK_THROWS_AS(r.debugger.stop_on_uart("", ""), std::invalid_argument);
}

TEST_CASE("a breakpoint is named as the reason") {
    Rig r;
    r.debugger.add_breakpoint(0x1C);
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.cpu().reg(Reg::PC) == 0x1C);
    CHECK(r.debugger.reason() == "breakpoint at 0x0000001C");
}

TEST_CASE("no condition, no reason") {
    Rig r;
    r.machine.scheduler().step();
    CHECK(r.debugger.reason().empty());
}

TEST_CASE("hexdump shows RAM and the flash window and stops at what cannot be read") {
    Rig           r;
    const uint8_t text[5] = {'h', 'i', 0x00, 0x7F, 0x41};
    r.machine.bus().write_memory(kRam + 0x0E, text);
    // Missing bytes are padded so that the ASCII column lines up.
    CHECK(hexdump(r.machine.bus().memory(), kRam + 0x0E, 5) ==
          "0040000E  68 69 00 7F 41" + std::string(11 * 3 + 1 + 2, ' ') + "|hi..A|\n");
    CHECK(hexdump(r.machine.bus().memory(), kRam, 18) ==
          "00400000  00 00 00 00 00 00 00 00  00 00 00 00 00 00 68 69  |..............hi|\n"
          "00400010  00 7F" +
              std::string(14 * 3 + 1 + 2, ' ') + "|..|\n");
    const std::string mmio = hexdump(r.machine.bus().memory(), kUart, 4);
    CHECK(mmio.starts_with("0x00802100  not readable: bus error at 0x00802100"));
}

TEST_CASE("dump regions: RAM by name, flash physical and logical, an address range") {
    Rig           r;
    const uint8_t text[2] = {'h', 'i'};
    r.machine.bus().write_memory(kRam + 1, text);
    std::vector<uint8_t> ram = region_bytes(r.machine, {"RAM", 0, 0, "f"});
    REQUIRE(ram.size() == 0x1000);
    CHECK(ram[1] == 'h');
    CHECK(ram[2] == 'i');

    auto *flash = dynamic_cast<Flash *>(r.machine.module("FLASH"));
    REQUIRE(flash);
    std::vector<uint8_t> image(34);
    for (int i = 0; i < 32; ++i) image[i] = static_cast<uint8_t>(i);
    flash->load(0, image);
    std::vector<uint8_t> physical = region_bytes(r.machine, {"FLASH", 0, 0, "f"});
    CHECK(physical.size() == 34 * 4);
    CHECK(std::equal(image.begin(), image.end(), physical.begin()));
    std::vector<uint8_t> logical = region_bytes(r.machine, {"FLASH.logical", 0, 0, "f"});
    CHECK(logical.size() == 32 * 4);
    CHECK(logical[31] == 31);
    CHECK(logical[32] == 0xFF);

    CHECK(region_bytes(r.machine, {"", kRam + 1, 2, "f"}) == std::vector<uint8_t>{'h', 'i'});
    CHECK(region_bytes(r.machine, {"", kRam, 2, "f"}, false).empty());
    CHECK_THROWS_WITH_AS(region_bytes(r.machine, {"UART1", 0, 0, "f"}, false),
                         "--dump: no RAM region or flash named UART1",
                         std::invalid_argument);
    CHECK_THROWS_WITH_AS(region_bytes(r.machine, {"RAM.logical", 0, 0, "f"}, false),
                         "--dump: no RAM region or flash named RAM",
                         std::invalid_argument);
    CHECK_THROWS_AS(region_bytes(r.machine, {"", kUart, 4, "f"}), BusError);
}

namespace {

constexpr uint32_t kStrb = 0xE5C10000; // strb r0, [r1]
constexpr uint32_t kLdrb = 0xE5D12000; // ldrb r2, [r1]
constexpr uint32_t kLdr  = 0xE5912000; // ldr r2, [r1]

// Runs `code` from 4 after r1 = `target` (the literal at 0x100), with the
// watch log captured.
struct WatchRig : Rig {
    std::ostringstream log;
    WatchRig(std::vector<uint32_t> code, uint32_t target) {
        Logger::reset_for_tests();
        Logger::configure(log, false);
        code.insert(code.begin(), 0xE59F10F8); // ldr r1, [pc, #0xF8]
        load(machine, code);
        load(machine, {target}, 0x100);
        machine.cpu().reset(0);
    }
    ~WatchRig() { Logger::reset_for_tests(); }
    std::vector<std::string> lines() const {
        std::vector<std::string> out;
        std::istringstream       in(log.str());
        for (std::string l; std::getline(in, l);)
            if (auto at = l.find("emulator.watch: "); at != std::string::npos) out.push_back(l.substr(at + 16));
        return out;
    }
};

} // namespace

TEST_CASE("a RAM watch logs the CPU's reads and writes with their pc, and bus master chunks") {
    WatchRig r({mov(0, 0x41), kStrb, kLdrb, kBranchSelf}, kRam + 0x10);
    r.debugger.add_watch({"", kRam + 0x10, 1});
    r.machine.scheduler().step();
    CHECK(r.lines() == std::vector<std::string>{"w1 0x00400010 RAM+0x10 = 0x41 by pc 0x00000008, lr 0x00000000",
                                                "r1 0x00400010 RAM+0x10 = 0x41 by pc 0x0000000C, lr 0x00000000"});
    r.log.str("");
    r.machine.bus().memory().read(kRam + 0x0E, 4);
    CHECK(r.lines() == std::vector<std::string>{"bus master r4 0x0040000E RAM+0xE: 00 00 41 00"});
}

TEST_CASE("a watch logs only the direction it was given, and nothing outside its range") {
    WatchRig r({mov(0, 0x41), kStrb, kLdrb, kBranchSelf}, kRam + 0x10);
    r.debugger.add_watch({"", kRam + 0x10, 1, false, true});
    r.debugger.add_watch({"", kRam + 0x11, 4});
    r.machine.scheduler().step();
    CHECK(r.lines() == std::vector<std::string>{"w1 0x00400010 RAM+0x10 = 0x41 by pc 0x00000008, lr 0x00000000"});
}

TEST_CASE("a module watch logs register accesses through the bus") {
    WatchRig r({mov(0, 'x'), str(0, 1), kBranchSelf}, kUartData);
    r.debugger.add_watch({"UART1.regs"});
    r.machine.scheduler().step();
    CHECK(r.lines() ==
          std::vector<std::string>{"w4 0x0080210C UART1.regs+0x0C = 0x00000078 by pc 0x00000008, lr 0x00000000"});
}

TEST_CASE("a flash window read names its logical and physical address") {
    WatchRig r({kLdr, kLdr, kBranchSelf}, kXip + 0x24);
    auto    *flash = dynamic_cast<Flash *>(r.machine.module("FLASH"));
    REQUIRE(flash);
    std::vector<uint8_t> image(68, 0);
    for (int i = 0; i < 32; ++i) image[34 + i] = static_cast<uint8_t>(0x80 + i);
    for (int b = 0; b < 2; ++b) {
        const uint16_t crc = crc16(std::span<const uint8_t>(image.data() + 34 * b, 32));
        image[34 * b + 32] = static_cast<uint8_t>(crc >> 8);
        image[34 * b + 33] = static_cast<uint8_t>(crc);
    }
    flash->load(0, image);
    r.debugger.add_watch({"FLASH.xip"});
    r.machine.scheduler().step();
    CHECK(r.machine.cpu().reg(Reg::R2) == 0x87868584);
    // The first read maps the page, which Unicorn reports twice; it is logged once.
    CHECK(r.lines() == std::vector<std::string>{"r4 0x10000024 FLASH.xip logical 0x000024 physical 0x000026 = "
                                                "0x87868584 by pc 0x00000004, lr 0x00000000",
                                                "r4 0x10000024 FLASH.xip logical 0x000024 physical 0x000026 = "
                                                "0x87868584 by pc 0x00000008, lr 0x00000000"});
}

TEST_CASE("a watch on the flash registers logs its commands with the FIFO words") {
    WatchRig r({kBranchSelf}, 0);
    auto    *flash = dynamic_cast<Flash *>(r.machine.module("FLASH"));
    REQUIRE(flash);
    flash->load(0, std::vector<uint8_t>(34, 0x11));
    r.debugger.add_watch({"FLASH.regs", 0, 4, false, true});
    flash->write("regs", 0x00, 4, 5u << 24 | 1u << 29 | 0x22); // READ at physical 0x22
    flash->write("regs", 0x04, 4, 0x12345678);
    flash->write("regs", 0x00, 4, 12u << 24 | 1u << 29 | 1u << 30 | 0x44); // PP at 0x44
    std::vector<std::string> lines = r.lines();
    REQUIRE(lines.size() == 2);
    // The FIFO holds 32 physical bytes from a multiple of 32: the last two
    // bytes of block 0 (its CRC, 0x11 here), then the blank block 1.
    CHECK(lines[0] == "FLASH READ at physical 0x000022 (logical 0x000020), FIFO from physical 0x000020: FFFF1111 "
                      "FFFFFFFF FFFFFFFF FFFFFFFF FFFFFFFF FFFFFFFF FFFFFFFF FFFFFFFF by pc 0x00000000, lr 0x00000000");
    CHECK(lines[1] == "FLASH PP at physical 0x000044 (logical 0x000040), FIFO: 12345678 by pc 0x00000000, lr "
                      "0x00000000");
}

TEST_CASE("watch-stop pauses at the first access a watch logs, and the reason names it") {
    WatchRig r({mov(0, 0x41), kStrb, kLdrb, mov(3, 1), kBranchSelf}, kRam + 0x10);
    r.debugger.add_watch({"", kRam + 0x10, 1});
    r.debugger.stop_on_watch();
    r.machine.scheduler().run_forever([] { return false; });
    CHECK(r.machine.scheduler().paused());
    CHECK(r.debugger.reason() == "watch: w1 0x00400010 RAM+0x10 = 0x41 by pc 0x00000008, lr 0x00000000");
}

TEST_CASE("a watch needs a name the machine knows") {
    Rig r;
    CHECK_THROWS_WITH_AS(r.debugger.add_watch({"NOPE"}),
                         "--watch: no RAM region, module or MODULE.RANGE named NOPE",
                         std::invalid_argument);
    CHECK_THROWS_AS(r.debugger.add_watch({"", 0, 0}), std::invalid_argument);
}
