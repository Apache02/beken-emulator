#include <doctest/doctest.h>

#include <cstdint>
#include <stdexcept>
#include <string>

#include "net/router/dns.h"

using namespace bk;
using packets::Bytes;

namespace {

// A standard query with recursion desired for `name` of `type`.
Bytes query(const std::string &name, uint16_t type, uint16_t id = 0x1234) {
    Bytes  q     = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
    size_t start = 0;
    while (start <= name.size()) {
        size_t dot = name.find('.', start);
        if (dot == std::string::npos) dot = name.size();
        q.push_back(static_cast<uint8_t>(dot - start));
        q.insert(q.end(),
                 name.begin() + static_cast<std::ptrdiff_t>(start),
                 name.begin() + static_cast<std::ptrdiff_t>(dot));
        start = dot + 1;
    }
    q.push_back(0);
    q.insert(q.end(), {static_cast<uint8_t>(type >> 8), static_cast<uint8_t>(type), 0, 1});
    return q;
}

} // namespace

TEST_CASE("dns: a query is parsed to its first question, lower case") {
    Bytes q = query("V720.Naxclow.com", 1);
    auto  p = parse_dns_query(q);
    REQUIRE(p);
    CHECK(p->id == 0x1234);
    CHECK(p->recursion_desired);
    CHECK(p->name == "v720.naxclow.com");
    CHECK(p->type == kDnsTypeA);
    CHECK(p->cls == kDnsClassIn);
    CHECK(p->question_end == q.size());
}

TEST_CASE("dns: replies, other opcodes, no question, truncation and pointers are no query") {
    Bytes q     = query("a.b", 1);
    Bytes reply = q;
    reply[2] |= 0x80;
    CHECK_FALSE(parse_dns_query(reply));
    Bytes notify = q;
    notify[2] |= 0x20; // opcode 4
    CHECK_FALSE(parse_dns_query(notify));
    Bytes none = q;
    none[5]    = 0;
    CHECK_FALSE(parse_dns_query(none));
    CHECK_FALSE(parse_dns_query(Bytes(q.begin(), q.end() - 1)));
    CHECK_FALSE(parse_dns_query(Bytes{1, 2, 3}));
    Bytes pointer = {0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 0x0C, 0, 1, 0, 1};
    CHECK_FALSE(parse_dns_query(pointer));
}

TEST_CASE("dns: an A reply repeats the question and answers with a pointer to its name") {
    Bytes q = query("x.io", 1, 0xBEEF);
    auto  p = parse_dns_query(q);
    REQUIRE(p);
    Bytes r        = build_dns_reply(q, *p, packets::ip4(10, 0, 2, 2), kDnsNoError, 60);
    Bytes expected = {0xBE, 0xEF, 0x81, 0x80, 0, 1, 0, 1, 0, 0, 0, 0};
    expected.insert(expected.end(), q.begin() + 12, q.end());
    expected.insert(expected.end(), {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 0, 2, 2});
    CHECK(r == expected);

    Bytes nx = build_dns_reply(q, *p, std::nullopt, kDnsNxDomain);
    CHECK(nx.size() == q.size());
    CHECK(nx[3] == 0x83);
    CHECK(nx[7] == 0); // no answer
}

TEST_CASE("dns: overrides match a name in any case, with or without a trailing dot; * matches the rest") {
    DnsOverrides d;
    CHECK(d.empty());
    d.add("V720.naxclow.com.", packets::ip4(10, 0, 2, 2));
    CHECK(d.lookup("v720.NAXCLOW.com") == packets::ip4(10, 0, 2, 2));
    CHECK_FALSE(d.lookup("naxclow.com"));
    d.add("*", packets::ip4(1, 2, 3, 4));
    CHECK(d.lookup("naxclow.com") == packets::ip4(1, 2, 3, 4));
    CHECK(d.lookup("v720.naxclow.com") == packets::ip4(10, 0, 2, 2));
    CHECK_THROWS_AS(d.add(".", 0), std::invalid_argument);
    CHECK(dns_type_name(28) == "AAAA");
    CHECK(dns_type_name(99) == "type 99");
}
