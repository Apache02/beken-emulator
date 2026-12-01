#include "debug/tracer.h"

#include <cstdio>
#include <stdexcept>

#include "core/log.h"

namespace bk {

namespace {

constexpr uint32_t kBitT = 0x20;
// The exception vectors: an entry there is no call.
constexpr uint32_t kVectorsEnd = 0x20;
// Indentation stops growing here, so that a runaway depth stays readable.
constexpr unsigned kMaxIndent = 32;

bool is_arm_call(uint32_t i) {
    return (i & 0x0F000000) == 0x0B000000     // BL
           || (i & 0xFE000000) == 0xFA000000  // BLX imm
           || (i & 0x0FFFFFF0) == 0x012FFF30; // BLX reg
}

bool is_arm_return(uint32_t i) {
    return (i & 0x0FFFFFFF) == 0x012FFF1E     // BX lr
           || (i & 0x0FFFFFFF) == 0x01A0F00E  // MOV pc, lr
           || (i & 0x0FFF8000) == 0x08BD8000  // LDMIA sp!, {..., pc} (POP)
           || (i & 0x0FFFFFFF) == 0x049DF004; // LDR pc, [sp], #4
}

} // namespace

Tracer::Tracer(Machine &machine, std::ostream *out) : machine_(machine), out_(out) {}

Tracer::~Tracer() {
    for (uc_hook h : hooks_) uc_hook_del(machine_.cpu().engine(), h);
}

void Tracer::install_block_hook() {
    if (block_hook_) return;
    uc_hook h = 0;
    if (uc_hook_add(
            machine_.cpu().engine(), &h, UC_HOOK_BLOCK, reinterpret_cast<void *>(&Tracer::on_block), this, 1, 0) !=
        UC_ERR_OK)
        throw std::runtime_error("cannot add a block hook");
    hooks_.push_back(h);
    block_hook_ = true;
    uc_ctl_flush_tb(machine_.cpu().engine());
}

void Tracer::trace_calls() {
    calls_ = true;
    install_block_hook();
}

void Tracer::count_hits() {
    hits_ = true;
    install_block_hook();
}

void Tracer::trace_pc(uint32_t from, uint32_t to) {
    if (to <= from) throw std::invalid_argument("--trace-pc needs FROM below TO");
    uc_hook h = 0;
    if (uc_hook_add(machine_.cpu().engine(),
                    &h,
                    UC_HOOK_CODE,
                    reinterpret_cast<void *>(&Tracer::on_code),
                    this,
                    from,
                    to - 1) != UC_ERR_OK)
        throw std::runtime_error("cannot add a code hook");
    hooks_.push_back(h);
    uc_ctl_flush_tb(machine_.cpu().engine());
}

void Tracer::write_hits(std::ostream &out) const {
    char line[40];
    for (const auto &[addr, n] : counts_) {
        std::snprintf(line, sizeof line, "0x%08X %llu\n", addr, static_cast<unsigned long long>(n));
        out << line;
    }
}

void Tracer::emit(const std::string &line) {
    if (out_)
        *out_ << line << '\n';
    else
        Logger::get("trace").log(Level::Info, line);
}

void Tracer::on_block(uc_engine *, uint64_t addr, uint32_t size, void *user) {
    static_cast<Tracer *>(user)->block(static_cast<uint32_t>(addr), size);
}

void Tracer::on_code(uc_engine *, uint64_t addr, uint32_t size, void *user) {
    auto                      *self = static_cast<Tracer *>(user);
    const std::vector<uint8_t> b    = self->machine_.cpu().mem_read(static_cast<uint32_t>(addr), size);
    uint32_t                   op   = 0;
    for (size_t i = 0; i < b.size(); ++i) op |= static_cast<uint32_t>(b[i]) << (8 * i);
    char line[48];
    std::snprintf(line, sizeof line, "pc 0x%08X %0*X", static_cast<uint32_t>(addr), static_cast<int>(size * 2), op);
    self->emit(line);
}

void Tracer::block(uint32_t addr, uint32_t size) {
    if (hits_) ++counts_[addr];
    if (!calls_) return;
    const uint32_t cpsr  = machine_.cpu().reg(Reg::CPSR);
    const bool     thumb = (cpsr & kBitT) != 0;
    // A block that starts where the previous one ended was run into, not jumped to.
    if (have_prev_ && addr != prev_addr_ + prev_size_) {
        uint32_t    from = prev_addr_ + prev_size_ - (prev_thumb_ ? 2 : 4);
        char        line[96];
        const bool  exception = addr < kVectorsEnd && (cpsr & 0x1F) != prev_mode_;
        std::string kind      = exception ? "exception" : edge(prev_addr_, prev_size_, prev_thumb_, from);
        if (kind == "return" && depth_ > 0) --depth_;
        if (!kind.empty()) {
            std::snprintf(line, sizeof line, "%-9s 0x%08X -> 0x%08X", kind.c_str(), from, addr);
            emit(std::string(2 * std::min(depth_, kMaxIndent), ' ') + line);
        }
        if (kind == "call") ++depth_;
    }
    have_prev_  = true;
    prev_addr_  = addr;
    prev_size_  = size;
    prev_thumb_ = thumb;
    prev_mode_  = cpsr & 0x1F;
}

std::string Tracer::edge(uint32_t addr, uint32_t size, bool thumb, uint32_t &from) {
    Cpu &cpu = machine_.cpu();
    try {
        if (!thumb) {
            if (size < 4) return {};
            const std::vector<uint8_t> b = cpu.mem_read(addr + size - 4, 4);
            const uint32_t             i = b[0] | b[1] << 8 | b[2] << 16 | static_cast<uint32_t>(b[3]) << 24;
            return is_arm_call(i) ? "call" : is_arm_return(i) ? "return" : "";
        }
        if (size < 2) return {};
        const std::vector<uint8_t> b  = cpu.mem_read(addr + size - 2, 2);
        const uint16_t             lo = static_cast<uint16_t>(b[0] | b[1] << 8);
        if ((lo & 0xFF87) == 0x4780) return "call";                              // BLX reg
        if (lo == 0x4770 || (lo & 0xFF00) == 0xBD00) return "return";            // BX lr, POP {..., pc}
        if (size >= 4 && ((lo & 0xF800) == 0xF800 || (lo & 0xF800) == 0xE800)) { // BL/BLX suffix
            const std::vector<uint8_t> h  = cpu.mem_read(addr + size - 4, 2);
            const uint16_t             hi = static_cast<uint16_t>(h[0] | h[1] << 8);
            if ((hi & 0xF800) == 0xF000) {
                from = addr + size - 4;
                return "call";
            }
        }
    } catch (const std::exception &) {
    }
    return {};
}

} // namespace bk
