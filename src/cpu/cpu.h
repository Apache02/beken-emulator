#pragma once

#include <unicorn/unicorn.h>

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/module.h"

namespace bk {

enum class RunResult { Budget, Idle, Stopped, Paused };

enum class Reg { R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, SP, LR, PC, CPSR, SPSR };

// ARM9 core built on Unicorn. Unicorn does not perform exception entry the
// way this chip needs, so undefined instructions, SWIs, aborts, IRQ and FIQ
// are entered by hand: the mode switch, SPSR, LR and the jump to the fixed
// low vector are written explicitly.
//
// IRQ/FIQ request levels are sampled only at the start of run(), so the
// interrupt latency is at most one slice.
class Cpu {
  public:
    Cpu();
    ~Cpu();
    Cpu(const Cpu &)            = delete;
    Cpu &operator=(const Cpu &) = delete;

    uc_engine *engine() { return uc_; }

    // SVC mode with I and F set, r0-r12/sp/lr zero, pc = `pc`; clears interrupt
    // requests, pending fault and restart flag. Memory is left untouched.
    void reset(uint32_t pc);

    // Executes up to `budget` instructions. Returns Idle (with 1) when the slice
    // ended on a wait-for-interrupt instruction, Budget (with `budget`)
    // otherwise, Stopped (with 0) after stop(), Paused (with `budget`: Unicorn
    // does not tell how many instructions ran, so the whole slice is charged)
    // after pause() or at a breakpoint. Throws std::runtime_error when
    // execution fails in a way no exception entry explains.
    //
    // Interrupts are taken between slices. A wait with an interrupt pending but
    // masked does not idle (Budget with 1): as on the chip, the core wakes and
    // runs on, and the next instructions run one at a time so that the
    // interrupt is taken as soon as the firmware unmasks it. When a slice ends
    // with an interrupt pending but masked and it is still so when the next
    // slice starts, that slice is shorter by a varying amount (Budget with the
    // shorter count), so that a loop whose length divides the slice cannot
    // hide its unmasked moments from the slice ends.
    std::pair<RunResult, uint32_t> run(uint32_t budget);

    void raise_irq(bool level) { irq_ = level; }
    void raise_fiq(bool level) { fiq_ = level; }
    bool irq_raised() const { return irq_; }
    bool fiq_raised() const { return fiq_; }

    // Safe to call from inside a Unicorn memory callback: records an abort for
    // the instruction currently executing (unless one is already pending) and
    // stops emulation; run() then enters the abort handler.
    void post_fault(Fault::Kind kind);
    // Safe to call from inside a Unicorn callback: stops emulation and makes
    // run() drop cached translations and continue from the current pc.
    void request_restart();
    // Stops execution for good: every later run() returns Stopped.
    void stop();
    // From a code hook or between runs: ends the current run() with Paused
    // before the instruction executing (from a code hook) or makes the next
    // run() return Paused at once. The run() after that carries on.
    //
    // Not from a memory callback: Unicorn stops there by abandoning the
    // instruction making the access, which then runs again when the program
    // goes on, so its access would happen twice. Use pause_after_access().
    void pause();
    // From a memory callback: lets the instruction making the access complete
    // and pauses at the start of the next translated block (a few instructions
    // later, at the next branch at the latest) when enable_access_pauses() was
    // called, or else at the end of the slice.
    void pause_after_access() { paused_ = true; }
    // Installs the block hook that pause_after_access() needs to pause soon;
    // costs a call per translated block run. Call between runs.
    void enable_access_pauses();

    // Pauses before the instruction at `addr` executes; bit 0 (Thumb) is
    // ignored. A run() that starts at a breakpoint executes that instruction
    // first, so a paused program can go on. Adding one that exists does nothing.
    // Both drop every translated block, so call them between runs, not from a
    // callback.
    void add_breakpoint(uint32_t addr);
    void remove_breakpoint(uint32_t addr);
    // The breakpoint the last run() paused at, if it paused at one.
    std::optional<uint32_t> breakpoint_hit() const { return breakpoint_hit_; }

    void                 map_ram(uint32_t base, uint32_t size, bool executable);
    void                 mem_write(uint32_t addr, std::span<const uint8_t> data);
    std::vector<uint8_t> mem_read(uint32_t addr, uint32_t size);

    // The instruction at pc; inside a memory callback that is the one making
    // the access. Empty when it cannot be read.
    std::optional<Instruction> instruction();
    // pc and lr; inside a memory callback pc is the instruction making the
    // access.
    CodeSite site();

    uint32_t reg(Reg r);
    void     set_reg(Reg r, uint32_t value);

  private:
    enum class Exc { Undef, Swi, Pabt, Dabt, Irq, Fiq };
    struct Pending {
        Exc      kind;
        uint32_t pc;
    };

    static void on_intr(uc_engine *uc, uint32_t intno, void *user);
    static void on_breakpoint(uc_engine *uc, uint64_t addr, uint32_t size, void *user);
    static void on_block(uc_engine *uc, uint64_t addr, uint32_t size, void *user);
    void        enter(uint32_t mode, uint32_t vector, uint32_t lr, uint32_t mask);
    void        enter_exception(Exc kind, uint32_t fault_pc);
    bool        take_pending(uint32_t pc);
    bool        thumb();
    bool        at_wait_for_interrupt();
    // Whether a raised interrupt line is held off by its CPSR mask bit.
    bool masked_pending();

    uc_engine *uc_         = nullptr;
    uc_hook    intr_hook_  = 0;
    bool       irq_        = false;
    bool       fiq_        = false;
    bool       restart_    = false;
    bool       stopped_    = false;
    bool       paused_     = false;
    uc_hook    block_hook_ = 0;
    // Breakpoint hooks by address; the breakpoint run() started at, which its
    // first instruction passes.
    std::map<uint32_t, uc_hook> breakpoints_;
    std::optional<uint32_t>     pass_breakpoint_, breakpoint_hit_;
    // Instructions left to run one at a time after a wait that an interrupt
    // masked at the time woke (see run()).
    uint32_t wake_steps_ = 0;
    // How much shorter the next slice is (see run()); 0 for a full slice. The
    // seed of the xorshift sequence it comes from keeps runs reproducible.
    uint32_t                skew_      = 0;
    uint32_t                skew_seed_ = 0x9E3779B9;
    std::optional<Pending>  pending_;
    std::optional<uint32_t> bad_intno_;
};

} // namespace bk
