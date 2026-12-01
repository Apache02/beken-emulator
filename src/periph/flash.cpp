#include "periph/flash.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include "core/log.h"
#include "periph/crc16.h"

namespace bk {

namespace {

constexpr uint32_t kBlockRaw = 34, kBlockData = 32, kPage = 4096, kRegsSize = 0x28;
constexpr uint32_t kOperate = 0x00, kWriteData = 0x04, kReadData = 0x08, kId = 0x10, kStatus = 0x14, kConfig = 0x1C;
constexpr uint32_t kStart = 1u << 29, kWp = 1u << 30, kBusy = 1u << 31;
constexpr uint32_t kBlockProtect = 0x1C;
constexpr size_t   kFifoWords    = 8;

enum Opcode : uint32_t {
    kRdid  = 20,
    kRead  = 5,
    kRdsr  = 3,
    kRdsr2 = 6,
    kWren  = 1,
    kWrdi  = 2,
    kWrsr  = 4,
    kWrsr2 = 7,
    kPp    = 12,
    kSe    = 13,
    kBe1   = 14,
    kBe2   = 15,
    kCe    = 16
};

const char *opcode_name(uint32_t op) {
    switch (op) {
        case kRdid: return "RDID";
        case kRead: return "READ";
        case kRdsr: return "RDSR";
        case kRdsr2: return "RDSR2";
        case kWren: return "WREN";
        case kWrdi: return "WRDI";
        case kWrsr: return "WRSR";
        case kWrsr2: return "WRSR2";
        case kPp: return "PP";
        case kSe: return "SE";
        case kBe1: return "BE1";
        case kBe2: return "BE2";
        case kCe: return "CE";
        default: return "?";
    }
}

std::string format(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
std::string format(const char *fmt, ...) {
    char    buf[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    return buf;
}

Logger &log() { return Logger::get("flash"); }

// The size of the XIP window of a flash of `blocks` blocks.
uint32_t xip_window(const std::string &name, uint32_t blocks, std::optional<uint32_t> given) {
    if (given) {
        if (*given % kPage != 0 || *given > Flash::kMaxXipSize)
            throw std::invalid_argument(name + ": xip_size must be a multiple of 4096 up to 0x200000");
        return *given;
    }
    const uint64_t data = (uint64_t{blocks} * kBlockData + kPage - 1) / kPage * kPage;
    return static_cast<uint32_t>(std::min<uint64_t>(data, Flash::kMaxXipSize));
}

} // namespace

Flash::Flash(std::string name, uint32_t size, uint32_t jedec, Options options)
    : name_(std::move(name)), size_(size), jedec_(jedec), blocks_(size / kBlockRaw),
      window_(xip_window(name_, blocks_, options.xip_size)), memory_(size, 0xFF), raw_(memory_), verdicts_(blocks_),
      options_(std::move(options)), words_(options_.words), config_(config_reset()) {
    reset_status();
    for (const auto &[offset, value] : options_.words) {
        const bool defined = offset == kOperate || offset == kWriteData || offset == kReadData || offset == kId;
        if (offset % 4 != 0 || offset >= kRegsSize || defined)
            throw std::invalid_argument(
                format("%s: controller word at 0x%X is not a plain word of the regs range", name_.c_str(), offset));
    }
}

uint32_t Flash::config_reset() const {
    auto it = options_.words.find(kConfig);
    return it == options_.words.end() ? kCrcEn : it->second;
}

void Flash::reset_status() {
    auto           it    = options_.words.find(kStatus);
    const uint32_t value = it == options_.words.end() ? 0 : it->second;
    m_value_             = (value >> 22) & 0xFF;
    read_ptr_            = (value >> 16) & 7;
}

bool Flash::block_valid(uint32_t n) {
    std::optional<bool> &v = verdicts_[n];
    if (!v) {
        const uint8_t *b      = raw_.data() + static_cast<size_t>(n) * kBlockRaw;
        uint16_t       stored = static_cast<uint16_t>(b[kBlockData] << 8 | b[kBlockData + 1]);
        v                     = crc16(std::span<const uint8_t>(b, kBlockData)) == stored;
    }
    return *v;
}

bool Flash::readable(uint32_t n) {
    if (n >= blocks_) return false;
    return !crc_en() || block_valid(n);
}

void Flash::invalidate_window() {
    if (xip_invalidate) xip_invalidate(0, window_);
}

void Flash::set_config(uint32_t value) {
    bool changed = ((config_ ^ value) & kCrcEn) != 0;
    config_      = value;
    if (changed) invalidate_window();
}

uint32_t Flash::xip_read(uint32_t offset, uint32_t size) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t l = offset + i;
        uint32_t n = l / kBlockData;
        if (!readable(n)) {
            uint64_t physical = static_cast<uint64_t>(n) * kBlockRaw + l % kBlockData;
            if (last_alert_block_ != n) {
                log().log(Level::Error,
                          format("ALERT: XIP read of an unreadable block (bad CRC or past the end of "
                                 "flash): logical 0x%08X, block %d, physical 0x%06llX",
                                 l,
                                 static_cast<int>(n),
                                 static_cast<unsigned long long>(physical)));
                last_alert_block_ = n;
            }
            throw Fault{Fault::Kind::Dabt, l};
        }
        uint8_t byte = raw_[static_cast<size_t>(n) * kBlockRaw + l % kBlockData];
        byte ^= static_cast<uint8_t>(cipher_.mask(l & ~3u) >> (8 * (l % 4)));
        value |= static_cast<uint32_t>(byte) << (8 * i);
    }
    return value;
}

uint32_t Flash::read(const std::string &, uint32_t offset, uint32_t) {
    switch (offset) {
        case kOperate: return operate_ & ~(kBusy | kStart);
        case kReadData: {
            uint32_t v = read_fifo_[read_ptr_];
            read_ptr_  = (read_ptr_ + 1) % kFifoWords;
            return v;
        }
        case kId: return jedec_;
        case kStatus: return sr_out_ | read_ptr_ << 16 | 7u << 19 | m_value_ << 22;
        case kConfig: return config_;
        default: {
            auto it = words_.find(offset);
            return it == words_.end() ? 0 : it->second;
        }
    }
}

void Flash::write(const std::string &range, uint32_t offset, uint32_t, uint32_t value) {
    if (range != "regs") return;
    switch (offset) {
        case kOperate:
            operate_ = value;
            if (value & kStart) run((value >> 24) & 0x1F, value & 0xFFFFFF, (value & kWp) != 0);
            break;
        case kWriteData:
            write_fifo_.push_back(value);
            if (write_fifo_.size() > kFifoWords) write_fifo_.pop_front();
            break;
        case kStatus: m_value_ = (value >> 22) & 0xFF; break;
        case kConfig: set_config(value); break;
        default:
            if (auto it = words_.find(offset); it != words_.end()) it->second = value;
            break;
    }
}

void Flash::run(uint32_t opcode, uint32_t addr, bool wp) {
    if (command_observer_) {
        // The words a page program takes, before the command uses them.
        FlashCommand c{opcode, opcode_name(opcode), addr, {}};
        if (opcode == kPp) c.words.assign(write_fifo_.begin(), write_fifo_.end());
        execute(opcode, addr, wp);
        if (opcode == kRead) c.words.assign(read_fifo_.begin(), read_fifo_.end());
        command_observer_(c);
        return;
    }
    execute(opcode, addr, wp);
}

void Flash::execute(uint32_t opcode, uint32_t addr, bool wp) {
    switch (opcode) {
        case kRdid: break;
        case kRead: {
            uint32_t start = addr & ~(kBlockData - 1);
            for (uint32_t w = 0; w < kFifoWords; ++w) {
                uint32_t word = 0;
                for (uint32_t b = 0; b < 4; ++b) {
                    uint32_t a = start + 4 * w + b;
                    word |= static_cast<uint32_t>(a < size_ ? raw_[a] : 0xFF) << (8 * b);
                }
                read_fifo_[w] = word;
            }
            read_ptr_ = 0;
            break;
        }
        case kRdsr: sr_out_ = (sr_ & 0xFC) | (wel_ ? 2u : 0u); break;
        case kRdsr2: sr_out_ = sr2_; break;
        case kWren:
        case kWrdi:
            wel_ = opcode == kWren;
            log().log(Level::Debug, wel_ ? "write enable set" : "write enable cleared");
            break;
        case kWrsr:
        case kWrsr2:
        case kPp:
        case kSe:
        case kBe1:
        case kBe2:
        case kCe: write_command(opcode, addr, wp); break;
        default: break;
    }
}

void Flash::write_command(uint32_t opcode, uint32_t addr, bool wp) {
    const char *name = opcode_name(opcode);
    if (!wp) {
        log().log(Level::Warning,
                  format("flash %s at 0x%06X ignored: WP# not released (operate_sw.wp = 0)", name, addr));
        return;
    }
    bool protect = options_.emulate_protection && (sr_ & kBlockProtect) != 0;
    if (opcode == kPp && protect) {
        log().log(Level::Warning,
                  format("flash PP at 0x%06X suppressed: block protection is set in the status "
                         "register",
                         addr));
        return;
    }
    // The controller issues its own write enable, so an explicit WREN is consumed.
    if (wel_) log().log(Level::Debug, "write enable consumed by " + std::string(name));
    wel_ = false;
    if (opcode == kWrsr || opcode == kWrsr2) {
        uint32_t data = (config_ >> 10) & 0xFFFF;
        uint32_t sr = sr_, sr2 = sr2_;
        sr_ = data & 0xFC;
        if (opcode == kWrsr2) sr2_ = data >> 8;
        if (sr_ == sr && sr2_ == sr2) {
            log().log(Level::Debug, format("%s: status 0x%02X, status2 0x%02X unchanged", name, sr_, sr2_));
            return;
        }
        // The status registers hold the block protection bits, so a change is
        // worth seeing whether or not the model enforces them.
        const char *enforced = options_.emulate_protection ? "enforced" : "not enforced";
        if (opcode == kWrsr2)
            log().log(Level::Warning,
                      format("%s: status 0x%02X -> 0x%02X, status2 0x%02X -> 0x%02X, block protection %s",
                             name,
                             sr,
                             sr_,
                             sr2,
                             sr2_,
                             enforced));
        else
            log().log(Level::Warning,
                      format("%s: status 0x%02X -> 0x%02X, block protection %s", name, sr, sr_, enforced));
        return;
    }
    if (opcode == kPp) {
        program(addr);
        return;
    }
    if (protect) {
        log().log(Level::Warning,
                  format("flash %s at 0x%06X ignored: block protection is set in the status register", name, addr));
        return;
    }
    erase(opcode, addr);
}

void Flash::program(uint32_t addr) {
    std::array<uint8_t, kBlockData> data;
    data.fill(0xFF);
    for (size_t w = 0; w < write_fifo_.size(); ++w)
        for (size_t b = 0; b < 4; ++b) data[4 * w + b] = static_cast<uint8_t>(write_fifo_[w] >> (8 * b));
    write_fifo_.clear();
    uint64_t start = addr & ~(kBlockData - 1);
    uint64_t end   = std::min<uint64_t>(start + kBlockData, size_);
    log().log(Level::Debug, format("PP at 0x%06X", static_cast<uint32_t>(start)));
    if (start >= end) return;
    for (uint64_t i = start; i < end; ++i) raw_[i] &= data[i - start];
    touched(static_cast<uint32_t>(start), static_cast<uint32_t>(end));
}

void Flash::erase(uint32_t opcode, uint32_t addr) {
    uint64_t start = 0, end = size_;
    if (opcode != kCe) {
        uint32_t span = opcode == kSe ? 0x1000 : opcode == kBe1 ? 0x8000 : 0x10000;
        start         = addr & ~(span - 1);
        end           = std::min<uint64_t>(start + span, size_);
    }
    log().log(Level::Debug,
              format("%s at 0x%06X: erasing 0x%06X..0x%06X",
                     opcode_name(opcode),
                     addr,
                     static_cast<uint32_t>(start),
                     static_cast<uint32_t>(end)));
    if (start >= end) return;
    std::fill(raw_.begin() + static_cast<std::ptrdiff_t>(start), raw_.begin() + static_cast<std::ptrdiff_t>(end), 0xFF);
    touched(static_cast<uint32_t>(start), static_cast<uint32_t>(end));
}

void Flash::touched(uint32_t start, uint32_t end) {
    uint32_t first = start / kBlockRaw, last = (end - 1) / kBlockRaw;
    for (uint32_t n = first; n <= last && n < blocks_; ++n) verdicts_[n].reset();
    uint64_t lo = static_cast<uint64_t>(first) * kBlockData;
    uint64_t hi = std::min<uint64_t>(static_cast<uint64_t>(last + 1) * kBlockData, window_);
    if (xip_invalidate && lo < hi) xip_invalidate(static_cast<uint32_t>(lo), static_cast<uint32_t>(hi - lo));
}

std::vector<uint8_t> Flash::logical() const {
    std::vector<uint8_t> out(static_cast<size_t>(blocks_) * kBlockData);
    for (uint32_t n = 0; n < blocks_; ++n)
        std::copy_n(raw_.begin() + static_cast<std::ptrdiff_t>(n) * kBlockRaw,
                    kBlockData,
                    out.begin() + static_cast<std::ptrdiff_t>(n) * kBlockData);
    if (!cipher_.bypass())
        for (uint32_t w = 0; w < out.size(); w += 4) {
            const uint32_t mask = cipher_.mask(w);
            for (uint32_t b = 0; b < 4; ++b) out[w + b] ^= static_cast<uint8_t>(mask >> (8 * b));
        }
    return out;
}

Page Flash::xip_page(uint32_t page_offset) {
    Page p{};
    for (uint32_t pos = 0; pos < kPage; pos += kBlockData) {
        uint32_t n = (page_offset + pos) / kBlockData;
        if (readable(n)) {
            std::copy_n(raw_.begin() + static_cast<std::ptrdiff_t>(n) * kBlockRaw, kBlockData, p.data.begin() + pos);
            if (cipher_.bypass()) continue;
            for (uint32_t w = 0; w < kBlockData; w += 4) {
                const uint32_t mask = cipher_.mask(page_offset + pos + w);
                for (uint32_t b = 0; b < 4; ++b) p.data[pos + w + b] ^= static_cast<uint8_t>(mask >> (8 * b));
            }
        } else {
            p.bad.push_back({pos, pos + kBlockData});
        }
    }
    return p;
}

void Flash::reset() {
    operate_ = 0;
    words_   = options_.words;
    sr_ = sr2_ = sr_out_ = 0;
    wel_                 = false;
    read_fifo_           = {};
    reset_status();
    write_fifo_.clear();
    set_config(config_reset());
    latch_key();
}

void Flash::set_key_source(std::function<FlashKey()> source) {
    key_source_ = std::move(source);
    latch_key();
}

void Flash::latch_key() {
    const FlashKey key = key_source_ ? key_source_() : FlashKey{};
    if (key == cipher_.key()) return;
    cipher_ = FlashCipher(key);
    log().log(Level::Info,
              cipher_.bypass() ? "XIP cipher off, key " + key_text(key) : "XIP cipher on, key " + key_text(key));
    invalidate_window();
}

void Flash::check_load(uint32_t offset, uint32_t size) const {
    if (offset % kBlockRaw != 0)
        throw std::invalid_argument(
            format("flash load of %u bytes at 0x%X must start on a 34-byte block boundary", size, offset));
    if (static_cast<uint64_t>(offset) + size > size_)
        throw std::invalid_argument(
            format("flash load of %u bytes at 0x%X does not fit the %u byte flash", size, offset, size_));
}

void Flash::load(uint32_t offset, std::span<const uint8_t> data) {
    // Compare in 64 bits before narrowing: a size past 4 GiB must not wrap.
    const uint64_t room = offset < raw_.size() ? raw_.size() - offset : 0;
    if (data.size() > room)
        throw std::invalid_argument(format("flash load of %llu bytes at 0x%X does not fit the %u byte flash",
                                           static_cast<unsigned long long>(data.size()),
                                           offset,
                                           size_));
    uint32_t size = static_cast<uint32_t>(data.size());
    check_load(offset, size);
    if (file_ && std::equal(data.begin(), data.end(), raw_.begin() + offset)) {
        log().log(Level::Info,
                  format("load of %u bytes at 0x%X leaves %s unchanged", size, offset, file_->path().c_str()));
        return;
    }
    std::copy(data.begin(), data.end(), raw_.begin() + offset);
    // Only blocks covered completely lose their cached verdict.
    uint32_t end = std::min((offset + size) / kBlockRaw, blocks_);
    for (uint32_t n = offset / kBlockRaw; n < end; ++n) verdicts_[n].reset();
    invalidate_window();
}

void Flash::mount(const std::string &path) {
    if (file_) throw std::logic_error(name_ + ": " + file_->path() + " is mounted already");
    auto file = std::make_unique<MappedFile>(path, size_);
    if (file->created()) std::copy(raw_.begin(), raw_.end(), file->bytes().begin());
    log().log(Level::Info, format("%s: %s %s", name_.c_str(), file->created() ? "created" : "mounted", path.c_str()));
    file_ = std::move(file);
    raw_  = file_->bytes();
    memory_.clear();
    memory_.shrink_to_fit();
    std::fill(verdicts_.begin(), verdicts_.end(), std::nullopt);
    last_alert_block_.reset();
    invalidate_window();
}

} // namespace bk
