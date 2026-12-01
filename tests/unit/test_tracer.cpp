#include <doctest/doctest.h>

#include <cstdint>
#include <sstream>
#include <string>

#include "app/registry.h"
#include "core/machine.h"
#include "core/profile.h"
#include "debug/tracer.h"

using namespace bk;

namespace {

Profile chip() {
    Profile p;
    p.name         = "TEST";
    p.insns_per_us = 100;
    p.win_base     = 0x00800000;
    p.win_size     = 0x00100000;
    p.memory       = {
        {"CODE", 0, 0x10000, std::nullopt, true},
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

void put16(Machine &m, uint32_t addr, uint16_t h) {
    const uint8_t b[2] = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)};
    m.bus().write_memory(addr, b);
}

// ARM: bl 0x10; b .; ... 0x10: mov r0, #1; bx lr
struct Rig {
    Machine            machine{chip(), builtin_registry()};
    std::ostringstream out;
    Tracer             tracer{machine, &out};
    Rig() {
        put(machine, 0x00, 0xEB000002); // bl 0x10
        put(machine, 0x04, 0xEAFFFFFE); // b .
        put(machine, 0x10, 0xE3A00001); // mov r0, #1
        put(machine, 0x14, 0xE12FFF1E); // bx lr
        machine.cpu().reset(0);
    }
};

} // namespace

TEST_CASE("trace calls: an ARM call and its return, indented by depth") {
    Rig r;
    r.tracer.trace_calls();
    r.machine.scheduler().step();
    CHECK(r.out.str() == "call      0x00000000 -> 0x00000010\n"
                         "return    0x00000014 -> 0x00000004\n");
}

TEST_CASE("trace calls: a Thumb BL pair and BX lr") {
    Rig r;
    put16(r.machine, 0x200, 0xF000); // bl 0x210
    put16(r.machine, 0x202, 0xF806);
    put16(r.machine, 0x204, 0xE7FE); // b .
    put16(r.machine, 0x210, 0x2001); // movs r0, #1
    put16(r.machine, 0x212, 0x4770); // bx lr
    r.machine.cpu().set_reg(Reg::PC, 0x201);
    r.machine.cpu().set_reg(Reg::CPSR, 0x13 | 0xC0 | 0x20);
    r.tracer.trace_calls();
    r.machine.scheduler().step();
    CHECK(r.out.str() == "call      0x00000200 -> 0x00000210\n"
                         "return    0x00000212 -> 0x00000204\n");
}

TEST_CASE("trace calls: nested calls are indented") {
    Rig r;
    put(r.machine, 0x10, 0xEB000002); // bl 0x20
    put(r.machine, 0x14, 0xE8BD8000); // pop {pc}
    put(r.machine, 0x20, 0xE12FFF1E); // bx lr
    r.machine.cpu().set_reg(Reg::SP, 0x8000);
    put(r.machine, 0x7FFC, 0); // nothing pushed: the pop takes 0x8000's word
    put(r.machine, 0x8000, 0x04);
    r.tracer.trace_calls();
    r.machine.scheduler().step();
    CHECK(r.out.str() == "call      0x00000000 -> 0x00000010\n"
                         "  call      0x00000010 -> 0x00000020\n"
                         "  return    0x00000020 -> 0x00000014\n"
                         "return    0x00000014 -> 0x00000004\n");
}

TEST_CASE("trace calls: an exception entry changes the mode") {
    Rig r;
    put(r.machine, 0x00, 0xEF000000); // swi 0
    put(r.machine, 0x08, 0xEAFFFFFE); // the SWI vector: b .
    r.machine.cpu().set_reg(Reg::CPSR, 0x1F | 0xC0);
    r.tracer.trace_calls();
    r.machine.scheduler().step();
    CHECK(r.out.str() == "exception 0x00000000 -> 0x00000008\n");
}

TEST_CASE("trace pc logs each instruction of the range with its opcode") {
    Rig r;
    r.tracer.trace_pc(0x10, 0x18);
    r.machine.scheduler().step();
    CHECK(r.out.str() == "pc 0x00000010 E3A00001\n"
                         "pc 0x00000014 E12FFF1E\n");
    CHECK_THROWS_AS(r.tracer.trace_pc(0x18, 0x10), std::invalid_argument);
}

TEST_CASE("hits count the starts of each translated block") {
    Rig r;
    r.tracer.count_hits();
    r.machine.scheduler().step();
    std::ostringstream hits;
    r.tracer.write_hits(hits);
    // bl; the function; then b . for the rest of the 1000 instructions (997),
    // and once more where the slice ends.
    CHECK(hits.str() == "0x00000000 1\n0x00000004 998\n0x00000010 1\n");
    CHECK(r.out.str().empty());
}
