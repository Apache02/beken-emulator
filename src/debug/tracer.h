#pragma once

#include <unicorn/unicorn.h>

#include <cstdint>
#include <map>
#include <ostream>
#include <string>
#include <vector>

#include "core/machine.h"

namespace bk {

// Traces execution with Unicorn hooks, to a stream or, without one, to the
// logger `trace` at info:
//  - calls and returns, from a hook on every translated block: when a block
//    starts where the previous one did not simply run on into, the previous
//    block's last instruction says what kind of edge it was. Calls are BL and
//    BLX (ARM and Thumb); returns are BX lr, MOV pc, lr, POP/LDM with pc and
//    LDR pc from the stack; an entry to the vectors at 0x00-0x1C with a
//    change of CPU mode is an exception. Lines are indented by the call depth;
//  - every instruction executed in a range of addresses, with its opcode;
//  - how many times each translated block started, written at the end (the
//    block a slice ends in counts too, even when the slice ends before it ran).
// Each hook slows the run down; the block hook makes every block call out.
class Tracer {
  public:
    // `out` may be nullptr: the logger then. Not owned.
    Tracer(Machine &machine, std::ostream *out);
    ~Tracer();
    Tracer(const Tracer &)            = delete;
    Tracer &operator=(const Tracer &) = delete;

    void trace_calls();
    // Every instruction in [from, to).
    void trace_pc(uint32_t from, uint32_t to);
    void count_hits();
    // "0x00001234 57\n" per block start address, in address order.
    void write_hits(std::ostream &out) const;

  private:
    static void on_block(uc_engine *uc, uint64_t addr, uint32_t size, void *user);
    static void on_code(uc_engine *uc, uint64_t addr, uint32_t size, void *user);
    void        block(uint32_t addr, uint32_t size);
    // "call", "return" or empty for the last instruction of the block
    // [addr, addr + size) in the given state; `from` becomes the address of a
    // 32-bit Thumb BL.
    std::string edge(uint32_t addr, uint32_t size, bool thumb, uint32_t &from);
    void        emit(const std::string &line);
    void        install_block_hook();

    Machine                     &machine_;
    std::ostream                *out_;
    std::vector<uc_hook>         hooks_;
    bool                         block_hook_ = false, calls_ = false, hits_ = false;
    std::map<uint32_t, uint64_t> counts_;
    // The previous block, for the edge to the next one.
    bool     have_prev_ = false, prev_thumb_ = false;
    uint32_t prev_addr_ = 0, prev_size_ = 0, prev_mode_ = 0;
    unsigned depth_ = 0;
};

} // namespace bk
