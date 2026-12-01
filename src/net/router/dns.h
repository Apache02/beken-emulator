#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>

#include "net/packets.h"

namespace bk {

// A DNS query as the router needs it: the first question of a standard query.
struct DnsQuery {
    uint16_t    id;
    bool        recursion_desired;
    std::string name; // lower case, without the trailing dot
    uint16_t    type, cls;
    // The bytes of the header and the question, which a reply repeats.
    size_t question_end;
};

constexpr uint16_t kDnsTypeA = 1, kDnsClassIn = 1;
constexpr uint8_t  kDnsNoError = 0, kDnsNxDomain = 3;

// The query in `message`, or nothing when it is not a standard query with at
// least one question (a reply, another opcode, a truncated message, or a name
// with compression pointers, which queries do not use).
std::optional<DnsQuery> parse_dns_query(std::span<const uint8_t> message);

// The reply to `query` (from `message`): an A record for `address` with
// `ttl_s` when it is given, otherwise no answer with `rcode` (NOERROR for a
// name that exists without such a record, NXDOMAIN for one that does not).
packets::Bytes build_dns_reply(std::span<const uint8_t> message,
                               const DnsQuery          &query,
                               std::optional<uint32_t>  address,
                               uint8_t                  rcode,
                               uint32_t                 ttl_s = 60);

// Names the router answers itself (`--dns NAME=IP`): a name matches without
// regard to case or a trailing dot; `*` matches every name.
class DnsOverrides {
  public:
    // Throws std::invalid_argument for an empty name.
    void add(const std::string &name, uint32_t address);
    // The address `name` is overridden with, or nothing.
    std::optional<uint32_t> lookup(const std::string &name) const;
    bool                    empty() const { return names_.empty() && !any_; }

  private:
    std::map<std::string, uint32_t> names_;
    std::optional<uint32_t>         any_;
};

// "A", "AAAA", ... or "type N".
std::string dns_type_name(uint16_t type);

} // namespace bk
