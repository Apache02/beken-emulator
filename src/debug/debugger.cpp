#include "debug/debugger.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "core/log.h"
#include "periph/flash.h"
#include "periph/uart.h"

namespace bk {

namespace {

std::string hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08X", v);
    return buf;
}

// `text` with control characters, quotes and backslashes escaped.
std::string quoted(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '"' || c == '\\')
            out += std::string("\\") + static_cast<char>(c);
        else if (c < 0x20 || c >= 0x7F) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02X", c);
            out += buf;
        } else
            out += static_cast<char>(c);
    }
    return out + "\"";
}

// A value of `size` bytes in hex with as many digits.
std::string hex_value(uint32_t v, unsigned size) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%0*X", static_cast<int>(size >= 4 ? 8 : size * 2), v);
    return buf;
}

std::string hex_bytes(std::span<const uint8_t> bytes, size_t max = 32) {
    std::string out;
    char        buf[4];
    for (size_t i = 0; i < bytes.size() && i < max; ++i) {
        std::snprintf(buf, sizeof buf, "%02X", bytes[i]);
        out += (i ? " " : "") + std::string(buf);
    }
    if (bytes.size() > max) out += " ...";
    return out;
}

// Flash layout: 34-byte blocks of 32 data bytes and a CRC-16.
constexpr uint32_t kBlockRaw = 34, kBlockData = 32;

// "logical 0x..." for a physical flash address, or the CRC bytes it falls in.
std::string logical_of(uint32_t physical) {
    char           buf[48];
    const uint32_t block = physical / kBlockRaw, off = physical % kBlockRaw;
    if (off >= kBlockData)
        std::snprintf(buf, sizeof buf, "CRC bytes of block %u", block);
    else
        std::snprintf(buf, sizeof buf, "logical 0x%06X", block * kBlockData + off);
    return buf;
}

Logger &watch_log() { return Logger::get("watch"); }

} // namespace

Debugger::Debugger(Machine &machine) : machine_(machine) {
    for (const RangeInfo &r : machine_.bus().module_ranges())
        if (r.range == "xip") windows_.push_back({r.module, r.base, r.size});
}

Debugger::~Debugger() {
    uc_engine *uc = machine_.cpu().engine();
    for (const Interval &i : watches_)
        for (uc_hook h : i.hooks) uc_hook_del(uc, h);
    if (observing_bus_) machine_.bus().observe({});
    for (const auto &[name, tail] : tails_)
        if (auto *u = dynamic_cast<Uart *>(machine_.module(name))) u->observe_tx({});
    for (const std::string &name : flashes_)
        if (auto *f = dynamic_cast<Flash *>(machine_.module(name))) f->observe_commands({});
}

void Debugger::add_watch(const WatchSpec &spec) {
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    if (spec.name.empty()) {
        if (spec.size == 0) throw std::invalid_argument("--watch needs a length of 1 or more");
        spans.emplace_back(spec.addr, uint64_t{spec.addr} + spec.size);
    } else {
        for (const MemRegion &r : machine_.bus().memory_regions())
            if (r.name == spec.name) spans.emplace_back(r.base, uint64_t{r.base} + r.size);
        for (const RangeInfo &r : machine_.bus().module_ranges())
            if (r.module == spec.name || r.module + "." + r.range == spec.name)
                spans.emplace_back(r.base, uint64_t{r.base} + r.size);
        if (spans.empty())
            throw std::invalid_argument("--watch: no RAM region, module or MODULE.RANGE named " + spec.name);
    }

    for (auto [lo, hi] : spans) {
        install(Interval{lo, hi, spec.read, spec.write, true, false, 0, {}});
        // Commands of a flash whose registers the span covers.
        for (const RangeInfo &r : machine_.bus().module_ranges()) {
            auto *flash = dynamic_cast<Flash *>(machine_.module(r.module));
            if (!flash || r.range == "xip" || lo >= uint64_t{r.base} + r.size || hi <= r.base) continue;
            if (std::find(flashes_.begin(), flashes_.end(), r.module) != flashes_.end()) continue;
            flashes_.push_back(r.module);
            flash->observe_commands([this, n = r.module](const FlashCommand &c) { on_command(n, c); });
        }
    }
}

void Debugger::install(Interval interval) {
    uc_engine *uc = machine_.cpu().engine();
    // RAM and the flash windows are not seen by the bus: hook the parts of the
    // span that lie in them.
    std::vector<std::pair<uint64_t, uint64_t>> direct;
    for (const MemRegion &r : machine_.bus().memory_regions()) direct.emplace_back(r.base, uint64_t{r.base} + r.size);
    for (const Window &w : windows_) direct.emplace_back(w.base, uint64_t{w.base} + w.size);
    const int types = (interval.read ? UC_HOOK_MEM_READ_AFTER : 0) | (interval.write ? UC_HOOK_MEM_WRITE : 0);
    for (auto [dlo, dhi] : direct) {
        const uint64_t a = std::max(interval.lo, dlo), b = std::min(interval.hi, dhi);
        if (a >= b || !types) continue;
        uc_hook h = 0;
        if (uc_hook_add(uc, &h, types, reinterpret_cast<void *>(&Debugger::on_mem), this, a, b - 1) != UC_ERR_OK)
            throw std::runtime_error("cannot add a memory hook");
        interval.hooks.push_back(h);
    }
    watches_.push_back(std::move(interval));
    if (!observing_bus_) {
        observing_bus_ = true;
        machine_.bus().observe([this](const BusAccess &a) { on_bus(a); });
    }
    // Blocks translated before the hooks existed would not call them.
    uc_ctl_flush_tb(uc);
}

int Debugger::add_watchpoint(uint32_t addr, uint32_t size, bool read, bool write) {
    if (size == 0) throw std::invalid_argument("a watchpoint needs a length of 1 or more");
    const int id = next_watchpoint_++;
    install(Interval{addr, uint64_t{addr} + size, read, write, false, true, id, {}});
    machine_.cpu().enable_access_pauses();
    return id;
}

void Debugger::remove_watchpoint(int id) {
    auto it = std::find_if(watches_.begin(), watches_.end(), [id](const Interval &i) { return i.id == id; });
    if (it == watches_.end()) return;
    uc_engine *uc = machine_.cpu().engine();
    for (uc_hook h : it->hooks) uc_hook_del(uc, h);
    watches_.erase(it);
    uc_ctl_flush_tb(uc);
}

void Debugger::stop_on_watch() {
    stop_on_watch_ = true;
    machine_.cpu().enable_access_pauses();
}

void Debugger::resume() {
    uart_match_.clear();
    watch_match_.clear();
    watchpoint_hit_.reset();
    if (should_stop()) time_limit_.reset();
}

bool Debugger::covered(uint32_t addr, unsigned size, bool write) const {
    const uint64_t end = uint64_t{addr} + (size ? size : 1);
    for (const Interval &i : watches_)
        if ((write ? i.write : i.read) && addr < i.hi && end > i.lo) return true;
    return false;
}

void Debugger::dispatch(uint32_t addr, unsigned size, bool write, const std::string &line) {
    const uint64_t end    = uint64_t{addr} + (size ? size : 1);
    bool           logged = false;
    for (const Interval &i : watches_) {
        if (!(write ? i.write : i.read) || addr >= i.hi || end <= i.lo) continue;
        if (i.log && !logged) {
            logged = true;
            hit(line);
        }
        if (i.stop && !watchpoint_hit_) {
            watchpoint_hit_ = WatchHit{addr, write};
            machine_.cpu().pause_after_access();
        }
    }
}

std::string Debugger::where(uint32_t addr) const {
    char buf[96];
    for (const Window &w : windows_)
        if (addr >= w.base && addr - w.base < w.size) {
            const uint32_t l = addr - w.base;
            std::snprintf(buf,
                          sizeof buf,
                          "%s.xip logical 0x%06X physical 0x%06X",
                          w.module.c_str(),
                          l,
                          l / kBlockData * kBlockRaw + l % kBlockData);
            return buf;
        }
    for (const MemRegion &r : machine_.bus().memory_regions())
        if (addr >= r.base && addr - r.base < r.span) {
            std::snprintf(buf, sizeof buf, "%s+0x%X", r.name.c_str(), addr - r.base);
            return buf;
        }
    for (const RangeInfo &r : machine_.bus().module_ranges())
        if (addr >= r.base && addr - r.base < r.size) {
            std::snprintf(buf, sizeof buf, "%s.%s+0x%02X", r.module.c_str(), r.range.c_str(), addr - r.base);
            return buf;
        }
    return "unclaimed";
}

void Debugger::hit(const std::string &line) {
    watch_log().log(Level::Info, line);
    if (stop_on_watch_ && watch_match_.empty()) {
        watch_match_ = line;
        machine_.cpu().pause_after_access();
    }
}

void Debugger::on_bus(const BusAccess &a) {
    if (!covered(a.addr, a.size, a.write)) return;
    const std::string dir = std::string(a.write ? "w" : "r") + std::to_string(a.size);
    if (a.master) {
        // A bus master is no instruction to stop at: logged only.
        for (const Interval &i : watches_)
            if (i.log && (a.write ? i.write : i.read) && a.addr < i.hi && uint64_t{a.addr} + a.size > i.lo) {
                hit("bus master " + dir + " " + hex32(a.addr) + " " + where(a.addr) + ": " + hex_bytes(a.bytes));
                break;
            }
        return;
    }
    dispatch(a.addr,
             a.size,
             a.write,
             dir + " " + hex32(a.addr) + " " + where(a.addr) + " = " + hex_value(a.value, a.size) +
                 by_site(machine_.cpu().site()));
}

void Debugger::on_mem(uc_engine *, uc_mem_type type, uint64_t addr, int size, int64_t value, void *user) {
    auto          *self  = static_cast<Debugger *>(user);
    const bool     write = type == UC_MEM_WRITE;
    const auto     a     = static_cast<uint32_t>(addr);
    const auto     n     = static_cast<unsigned>(size);
    const uint32_t v     = static_cast<uint32_t>(value) & (n >= 4 ? 0xFFFFFFFFu : (1u << (8 * n)) - 1);
    if (!self->covered(a, n, write)) return;
    const std::string line = std::string(write ? "w" : "r") + std::to_string(n) + " " + hex32(a) + " " +
                             self->where(a) + " = " + hex_value(v, n) + by_site(self->machine_.cpu().site());
    // The access that mapped a flash window page is reported twice in a row.
    const uint64_t maps = self->machine_.bus().demand_maps();
    if (maps != self->demand_maps_) {
        self->demand_maps_ = maps;
        self->after_map_   = line;
    } else if (!self->after_map_.empty()) {
        const bool repeat = line == self->after_map_;
        self->after_map_.clear();
        if (repeat) return;
    }
    self->dispatch(a, n, write, line);
}

void Debugger::on_command(const std::string &flash, const FlashCommand &c) {
    char head[160];
    std::snprintf(head,
                  sizeof head,
                  "%s %s at physical 0x%06X (%s)",
                  flash.c_str(),
                  c.name == "?" ? ("opcode " + std::to_string(c.opcode)).c_str() : c.name.c_str(),
                  c.addr,
                  logical_of(c.addr).c_str());
    std::string line = head;
    if (c.name == "READ") {
        char from[48];
        std::snprintf(from, sizeof from, ", FIFO from physical 0x%06X:", c.addr & ~(kBlockData - 1));
        line += from;
    } else if (!c.words.empty())
        line += ", FIFO:";
    for (uint32_t w : c.words) line += " " + hex_value(w, 4).substr(2);
    hit(line + by_site(machine_.cpu().site()));
}

void Debugger::stop_on_uart(const std::string &uart, const std::string &text) {
    if (text.empty()) throw std::invalid_argument("--stop-on-uart needs a text");
    std::vector<std::pair<std::string, Uart *>> uarts;
    for (Module *m : machine_.modules()) {
        auto *u = dynamic_cast<Uart *>(m);
        if (u && (uart.empty() || u->name() == uart)) uarts.emplace_back(u->name(), u);
    }
    if (uarts.empty()) throw std::invalid_argument(uart.empty() ? "no UART in the profile" : "no UART named " + uart);
    patterns_.push_back({uart, text});
    machine_.cpu().enable_access_pauses();
    for (auto &[name, u] : uarts) {
        if (tails_.count(name)) continue;
        tails_[name];
        u->observe_tx([this, n = name](uint8_t byte) { on_tx(n, byte); });
    }
}

void Debugger::on_tx(const std::string &uart, uint8_t byte) {
    std::string &tail = tails_[uart];
    tail += static_cast<char>(byte);
    size_t keep = 0;
    for (const Pattern &p : patterns_) {
        if (!p.uart.empty() && p.uart != uart) continue;
        keep = std::max(keep, p.text.size());
        if (uart_match_.empty() && tail.size() >= p.text.size() &&
            tail.compare(tail.size() - p.text.size(), p.text.size(), p.text) == 0) {
            uart_match_ = uart + " sent " + quoted(p.text);
            machine_.cpu().pause_after_access();
        }
    }
    if (tail.size() > keep) tail.erase(0, tail.size() - keep);
}

bool Debugger::should_stop() const { return time_limit_ && machine_.scheduler().now_ns() >= *time_limit_; }

std::string Debugger::reason() const {
    if (auto bp = machine_.cpu().breakpoint_hit(); bp && machine_.scheduler().paused())
        return "breakpoint at " + hex32(*bp);
    if (!uart_match_.empty() && machine_.scheduler().paused()) return uart_match_;
    if (!watch_match_.empty() && machine_.scheduler().paused()) return "watch: " + watch_match_;
    if (watchpoint_hit_ && machine_.scheduler().paused())
        return std::string("watchpoint: ") + (watchpoint_hit_->write ? "write" : "read") + " at " +
               hex32(watchpoint_hit_->addr);
    if (should_stop()) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "device time reached %.3f ms", *time_limit_ / 1e6);
        return buf;
    }
    return {};
}

std::vector<uint8_t> region_bytes(Machine &machine, const DumpSpec &spec, bool read) {
    if (spec.region.empty()) return read ? machine.bus().memory().read(spec.addr, spec.size) : std::vector<uint8_t>{};
    for (const MemRegion &r : machine.bus().memory_regions())
        if (r.name == spec.region) return read ? machine.cpu().mem_read(r.base, r.size) : std::vector<uint8_t>{};
    const bool        logical = spec.region.ends_with(".logical");
    const std::string name    = logical ? spec.region.substr(0, spec.region.size() - 8) : spec.region;
    if (auto *flash = dynamic_cast<Flash *>(machine.module(name))) {
        if (!read) return {};
        return logical ? flash->logical() : flash->raw();
    }
    throw std::invalid_argument("--dump: no RAM region or flash named " + name);
}

std::string hexdump(BusMemory &memory, uint32_t addr, uint32_t size) {
    std::string out;
    uint64_t    a   = addr;
    uint64_t    end = uint64_t{addr} + size;
    while (a < end) {
        const uint32_t       n = static_cast<uint32_t>(std::min<uint64_t>(16, end - a));
        std::vector<uint8_t> bytes;
        try {
            bytes = memory.read(static_cast<uint32_t>(a), n);
        } catch (const BusError &e) {
            out += hex32(static_cast<uint32_t>(a)) + "  not readable: " + e.what() + "\n";
            break;
        }
        char line[96];
        int  len = std::snprintf(line, sizeof line, "%08X ", static_cast<uint32_t>(a));
        for (uint32_t i = 0; i < 16; ++i) {
            if (i == 8) line[len++] = ' ';
            if (i < n)
                len += std::snprintf(line + len, sizeof line - len, " %02X", bytes[i]);
            else
                len += std::snprintf(line + len, sizeof line - len, "   ");
        }
        out.append(line, len);
        out += "  |";
        for (uint8_t b : bytes) out += (b >= 0x20 && b < 0x7F) ? static_cast<char>(b) : '.';
        out += "|\n";
        a += n;
    }
    return out;
}

} // namespace bk
