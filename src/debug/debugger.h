#pragma once

#include <unicorn/unicorn.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/machine.h"

namespace bk {

struct FlashCommand;

// What a watch covers: a named part of the machine, or `size` bytes from
// `addr` when `name` is empty; and whether reads, writes or both are logged.
struct WatchSpec {
    std::string name;
    uint32_t    addr = 0, size = 4;
    bool        read = true, write = true;
};

// Ends a run when a condition given on the command line comes true: the CPU
// reaches a breakpoint, device time reaches a limit, a UART sends a text or,
// with stop_on_watch(), a watch sees an access. A breakpoint pauses the CPU at
// once, a UART text or a watch a few instructions after the access; the time
// limit is checked between slices, through should_stop().
//
// Watches log every access they cover to the logger `watch` (at info), one
// line each, with the pc and lr of the instruction that made it.
class Debugger {
  public:
    explicit Debugger(Machine &machine);
    // Removes the hooks and observers it installed.
    ~Debugger();
    Debugger(const Debugger &)            = delete;
    Debugger &operator=(const Debugger &) = delete;

    void add_breakpoint(uint32_t addr) { machine_.cpu().add_breakpoint(addr); }
    // Stop once device time has reached `ns`.
    void stop_after_ns(uint64_t ns) { time_limit_ = ns; }
    // Pause a few instructions after the one that writes the last byte of
    // `text` to the TX FIFO of the UART module `uart`, or of any UART when
    // `uart` is empty (see Cpu::pause_after_access). Throws
    // std::invalid_argument when `text` is empty or the machine has no such
    // UART (or no UART at all).
    void stop_on_uart(const std::string &uart, const std::string &text);

    // Logs the accesses `spec` covers. A name is a RAM region of the profile, a
    // module (all its ranges, its flash window included) or MODULE.RANGE (for
    // example SCTRL.regs or FLASH.xip). Covered are:
    //  - CPU accesses to module registers and RAM mirrors, through the bus;
    //  - CPU reads and writes of RAM and reads of a flash window, through
    //    Unicorn hooks (each makes every load or store of the run slower);
    //    a flash window read names its logical and physical address;
    //  - bus master (DMA) accesses, a line per chunk with the bytes;
    //  - for a flash whose registers are covered, every command started
    //    through them, with its physical address, the logical one, and the
    //    FIFO words a READ filled or a PP took.
    // Call between runs. Throws std::invalid_argument for a name that is none
    // of these, or a range of size 0.
    void add_watch(const WatchSpec &spec);
    // The first access a watch logs pauses the run as stop_on_uart() does.
    void stop_on_watch();

    // A watchpoint of a debugger client: the first CPU access of [addr, addr +
    // size) in the given directions pauses the run as stop_on_uart() does; not
    // logged. Covers what add_watch() covers but bus master accesses. Call
    // between runs. Returns its id for remove_watchpoint().
    int  add_watchpoint(uint32_t addr, uint32_t size, bool read, bool write);
    void remove_watchpoint(int id);
    // The access a watchpoint paused at, until resume().
    struct WatchHit {
        uint32_t addr;
        bool     write;
    };
    std::optional<WatchHit> watchpoint_hit() const { return watchpoint_hit_; }
    // Before the machine goes on after a stop: forgets the condition that
    // stopped it, so that the next one is reported, and drops a time limit
    // that has been reached.
    void resume();

    // For Scheduler::run_forever: whether the time limit has been reached.
    bool should_stop() const;
    // Why the run stopped, when one of these conditions stopped it: for
    // example `breakpoint at 0x00010000`, `UART2 sent "boot"`,
    // `device time reached 5.000 ms`, `watch: ` and the access or
    // `watchpoint: write at 0x00400010`. Empty otherwise.
    std::string reason() const;

  private:
    struct Pattern {
        std::string uart; // empty: any UART
        std::string text;
    };
    // A watch (logged) or a watchpoint (stops; `id` for its removal).
    struct Interval {
        uint64_t             lo, hi; // [lo, hi)
        bool                 read, write, log, stop;
        int                  id;
        std::vector<uc_hook> hooks;
    };
    struct Window {
        std::string module;
        uint32_t    base, size;
    };
    void        on_tx(const std::string &uart, uint8_t byte);
    void        on_bus(const BusAccess &a);
    void        on_command(const std::string &flash, const FlashCommand &c);
    static void on_mem(uc_engine *uc, uc_mem_type type, uint64_t addr, int size, int64_t value, void *user);
    bool        covered(uint32_t addr, unsigned size, bool write) const;
    // Logs `line` for a watch and stops for a watchpoint that covers the access.
    void dispatch(uint32_t addr, unsigned size, bool write, const std::string &line);
    void install(Interval interval);
    // "SCTRL.regs+0x08", "RAM1+0x10", "FLASH.xip logical 0x... physical 0x..."
    std::string where(uint32_t addr) const;
    void        hit(const std::string &line);

    Machine                           &machine_;
    std::optional<uint64_t>            time_limit_;
    std::vector<Pattern>               patterns_;
    std::map<std::string, std::string> tails_; // the last bytes each observed UART sent
    std::string                        uart_match_;
    std::vector<Interval>              watches_;
    std::vector<Window>                windows_; // flash windows, from the bus
    std::vector<std::string>           flashes_; // flashes whose commands are observed
    int                                next_watchpoint_ = 1;
    std::optional<WatchHit>            watchpoint_hit_;
    bool                               observing_bus_ = false;
    bool                               stop_on_watch_ = false;
    std::string                        watch_match_;
    // The first access seen after a flash window page was mapped, which
    // Unicorn reports twice (see Bus::demand_maps).
    uint64_t    demand_maps_ = 0;
    std::string after_map_;
};

// A part of the machine to write to a file: a named region, or `size` bytes
// from `addr` when `region` is empty.
struct DumpSpec {
    std::string region;
    uint32_t    addr = 0, size = 0;
    std::string file;
};

// The bytes of what `spec` names: a RAM region by its profile name (the
// region itself, not its mirrors); a flash module by name (the physical
// contents, CRC bytes included); `NAME.logical` for that flash's logical
// contents (Flash::logical); or [addr, addr + size) as a bus master reads it.
// With `read` false only checks the name. Throws std::invalid_argument for a
// name that is none of these, BusError for a range that cannot be read.
std::vector<uint8_t> region_bytes(Machine &machine, const DumpSpec &spec, bool read = true);

// The bytes [addr, addr + size) as a hex dump with an ASCII column, 16 bytes a
// line, each line starting with its address; read as a bus master reads them
// (RAM and the flash window; peripheral registers are not read, since reading
// some of them has effects). A part that cannot be read ends the dump with a
// line that says so. Ends with a newline.
std::string hexdump(BusMemory &memory, uint32_t addr, uint32_t size);

} // namespace bk
