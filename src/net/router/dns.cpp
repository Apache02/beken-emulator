#include "net/router/dns.h"

#include <cctype>
#include <stdexcept>

namespace bk {

namespace {

constexpr size_t kHeader = 12;

uint16_t be16(std::span<const uint8_t> m, size_t at) { return static_cast<uint16_t>(m[at] << 8 | m[at + 1]); }

void put16(packets::Bytes &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

std::string normal(std::string name) {
    for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!name.empty() && name.back() == '.') name.pop_back();
    return name;
}

} // namespace

std::optional<DnsQuery> parse_dns_query(std::span<const uint8_t> m) {
    if (m.size() < kHeader) return std::nullopt;
    const uint16_t flags = be16(m, 2);
    // QR = 0 (a query), opcode 0 (a standard query), at least one question.
    if (flags & 0x8000 || (flags >> 11 & 0xF) != 0 || be16(m, 4) == 0) return std::nullopt;
    DnsQuery q{};
    q.id                = be16(m, 0);
    q.recursion_desired = (flags & 0x0100) != 0;
    size_t at           = kHeader;
    for (;;) {
        if (at >= m.size()) return std::nullopt;
        const uint8_t len = m[at++];
        if (len == 0) break;
        if (len > 63 || at + len > m.size()) return std::nullopt; // a pointer, or past the end
        if (!q.name.empty()) q.name += '.';
        q.name.append(reinterpret_cast<const char *>(m.data() + at), len);
        at += len;
    }
    if (at + 4 > m.size()) return std::nullopt;
    q.type         = be16(m, at);
    q.cls          = be16(m, at + 2);
    q.question_end = at + 4;
    q.name         = normal(q.name);
    return q;
}

packets::Bytes build_dns_reply(std::span<const uint8_t> message,
                               const DnsQuery          &query,
                               std::optional<uint32_t>  address,
                               uint8_t                  rcode,
                               uint32_t                 ttl_s) {
    packets::Bytes out;
    put16(out, query.id);
    // QR, RD as asked, RA: the router answers as a recursive resolver would.
    put16(out, static_cast<uint16_t>(0x8000 | (query.recursion_desired ? 0x0100 : 0) | 0x0080 | (rcode & 0xF)));
    put16(out, 1); // the one question
    put16(out, address ? 1 : 0);
    put16(out, 0);
    put16(out, 0);
    out.insert(out.end(), message.begin() + kHeader, message.begin() + static_cast<std::ptrdiff_t>(query.question_end));
    if (address) {
        put16(out, 0xC00C); // the name of the question
        put16(out, kDnsTypeA);
        put16(out, kDnsClassIn);
        put16(out, static_cast<uint16_t>(ttl_s >> 16));
        put16(out, static_cast<uint16_t>(ttl_s));
        put16(out, 4);
        put16(out, static_cast<uint16_t>(*address >> 16));
        put16(out, static_cast<uint16_t>(*address));
    }
    return out;
}

void DnsOverrides::add(const std::string &name, uint32_t address) {
    const std::string n = normal(name);
    if (n.empty()) throw std::invalid_argument("--dns needs a name");
    if (n == "*")
        any_ = address;
    else
        names_[n] = address;
}

std::optional<uint32_t> DnsOverrides::lookup(const std::string &name) const {
    if (auto it = names_.find(normal(name)); it != names_.end()) return it->second;
    return any_;
}

std::string dns_type_name(uint16_t type) {
    switch (type) {
        case 1: return "A";
        case 2: return "NS";
        case 5: return "CNAME";
        case 12: return "PTR";
        case 15: return "MX";
        case 16: return "TXT";
        case 28: return "AAAA";
        case 33: return "SRV";
        case 65: return "HTTPS";
        default: return "type " + std::to_string(type);
    }
}

} // namespace bk
