#include "ice_dns.h"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace minirtc;

void Require(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void CheckFakeIp()
{
    for (const auto *ip : {"198.18.0.81", "198.19.255.255", "198.18.0.1"}) {
        Require(IsProxyFakeIpv4(ip), "Proxy fake-IP was not recognised");
    }
    for (const auto *ip : {"1.94.203.126", "198.20.0.1", "198.17.255.255", "192.168.2.188",
                           "198.18.0", "198.18.0.256", "198.18.0.81.", ""}) {
        Require(!IsProxyFakeIpv4(ip), "Usable address was mistaken for a proxy fake-IP");
    }
}

std::vector<uint8_t> Name(const std::string &host)
{
    std::vector<uint8_t> name;
    size_t start = 0;
    for (;;) {
        const size_t dot = host.find('.', start);
        const size_t end = dot == std::string::npos ? host.size() : dot;
        name.push_back(static_cast<uint8_t>(end - start));
        name.insert(name.end(), host.begin() + start, host.begin() + end);
        start = end + 1;
        if (dot == std::string::npos) {
            break;
        }
    }
    name.push_back(0);
    return name;
}

std::vector<uint8_t> Header(uint16_t id, uint16_t flags, uint16_t answers)
{
    return {uint8_t(id >> 8), uint8_t(id), uint8_t(flags >> 8), uint8_t(flags), 0, 1,
            uint8_t(answers >> 8), uint8_t(answers), 0, 0, 0, 0};
}

void Append(std::vector<uint8_t> &to, const std::vector<uint8_t> &from)
{
    to.insert(to.end(), from.begin(), from.end());
}

// A record whose owner name is the given bytes; rdata is fixed to 1.94.203.126.
std::vector<uint8_t> Record(const std::vector<uint8_t> &owner, uint16_t type)
{
    std::vector<uint8_t> record = owner;
    const uint8_t tail[] = {uint8_t(type >> 8), uint8_t(type), 0, 1, 0, 0, 0, 60, 0, 4, 1, 94, 203, 126};
    record.insert(record.end(), tail, tail + sizeof(tail));
    return record;
}

void CheckDnsQuery()
{
    const auto query = BuildDnsAQuery("turn.hage.pw", 0x4844);
    const std::vector<uint8_t> expected = {0x48, 0x44, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
                                           0x00, 0x00, 0x04, 't',  'u',  'r',  'n',  0x04, 'h',  'a',
                                           'g',  'e',  0x02, 'p',  'w',  0x00, 0x00, 0x01, 0x00, 0x01};
    Require(query == expected, "A query was not encoded as expected");
    for (const auto &bad : {std::string(), std::string("turn..pw"), std::string("turn.hage.pw."),
                            std::string("bad_name.pw"), std::string(64, 'a') + ".pw",
                            std::string(254, 'a')}) {
        Require(BuildDnsAQuery(bad, 1).empty(), "Invalid hostname produced a query");
    }
}

void CheckDnsAnswers()
{
    const uint16_t id = 0x4844;
    const auto name = Name("turn.hage.pw");
    const std::vector<uint8_t> question_tail = {0, 1, 0, 1};

    std::vector<uint8_t> plain = Header(id, 0x8180, 1);
    Append(plain, name);
    Append(plain, question_tail);
    Append(plain, Record(name, 1));
    const auto answers = ParseDnsAAnswers(plain.data(), plain.size(), id);
    Require(answers.size() == 1 && answers.front() == "1.94.203.126",
            "An uncompressed A record was not parsed");

    // Answer names usually point back at the question; a CNAME may come first.
    std::vector<uint8_t> compressed = Header(id, 0x8180, 2);
    Append(compressed, name);
    Append(compressed, question_tail);
    Append(compressed, Record({0xC0, 0x0C}, 5));
    Append(compressed, Record({0xC0, 0x0C}, 1));
    const auto pointed = ParseDnsAAnswers(compressed.data(), compressed.size(), id);
    Require(pointed.size() == 1 && pointed.front() == "1.94.203.126",
            "A compressed answer name was not parsed");

    Require(ParseDnsAAnswers(plain.data(), plain.size(), id + 1).empty(), "Foreign transaction accepted");
    Require(ParseDnsAAnswers(plain.data(), 0, id).empty(), "Empty response accepted");
    Require(ParseDnsAAnswers(nullptr, 20, id).empty(), "Null response accepted");
    Require(SkipDnsName(plain.data(), 1, 0) == 0, "Truncated name accepted");

    std::vector<uint8_t> query = plain;
    query[2] = 0x01;  // QR not set
    Require(ParseDnsAAnswers(query.data(), query.size(), id).empty(), "Query accepted as a response");
    std::vector<uint8_t> failed = plain;
    failed[3] = 0x83;  // NXDOMAIN
    Require(ParseDnsAAnswers(failed.data(), failed.size(), id).empty(), "Error response accepted");
    Require(ParseDnsAAnswers(plain.data(), plain.size() - 1, id).empty(), "Truncated record accepted");

    // A pointer in the last byte has no target.
    std::vector<uint8_t> dangling = Header(id, 0x8180, 1);
    Append(dangling, name);
    Append(dangling, question_tail);
    dangling.push_back(0xC0);
    Require(ParseDnsAAnswers(dangling.data(), dangling.size(), id).empty(), "Dangling pointer accepted");
    // An unknown record type is skipped and the next one still counts.
    std::vector<uint8_t> mixed = Header(id, 0x8180, 2);
    Append(mixed, name);
    Append(mixed, question_tail);
    Append(mixed, Record({0xC0, 0x0C}, 28));
    Append(mixed, Record({0xC0, 0x0C}, 1));
    Require(ParseDnsAAnswers(mixed.data(), mixed.size(), id).size() == 1, "AAAA record counted as A");
}

struct Endpoint {
    std::string host;
    uint16_t port = 3478;
};

void CheckInterleave()
{
    const Endpoint relay{"turn.hage.pw", 3478}, other{"stun.example.com", 3479};
    const Endpoint unresolved{"unresolved.example", 3478};
    const std::vector<std::pair<Endpoint, std::vector<std::string>>> entries = {
        {relay, {"1.94.203.126", "1.94.203.127"}},
        {other, {"203.0.113.7"}},
        {unresolved, {}}};
    const auto result = InterleaveResolved<Endpoint, 8>(entries);
    Require(result.size() == 3, "Wrong number of resolved endpoints");
    Require(result[0].host == "1.94.203.126" && result[0].port == 3478, "First address order wrong");
    Require(result[1].host == "203.0.113.7" && result[1].port == 3479, "Unresolved entry occupied a slot");
    Require(result[2].host == "1.94.203.127" && result[2].port == 3478, "DNS alternative order wrong");
    Require(InterleaveResolved<Endpoint, 2>(entries).size() == 2, "Endpoint cap not applied");
}

void CheckDropRepeated()
{
    // The hub advertises its own STUN server by IP and by name.
    std::vector<Endpoint> endpoints = {{"1.94.203.126", 3478}, {"180.76.162.88", 3478},
                                       {"1.94.203.126", 3478}, {"1.94.203.126", 3479}};
    DropRepeatedEndpoints(endpoints);
    Require(endpoints.size() == 3, "Repeated endpoint was not dropped");
    Require(endpoints[0].host == "1.94.203.126" && endpoints[1].host == "180.76.162.88"
                && endpoints[2].port == 3479, "Endpoint order or port was not kept");
}
} // namespace

int main()
{
    try {
        CheckFakeIp();
        CheckDnsQuery();
        CheckDnsAnswers();
        CheckInterleave();
        CheckDropRepeated();
        std::cout << "PASS: fake-IP detection, A query/response parsing, endpoint order and de-duplication\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
