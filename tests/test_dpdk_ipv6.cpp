#include "DpdkIpv6Lite.h"

#include <cstring>
#include <iostream>
#include <string>

namespace {
int failures = 0;
void expect(bool ok, const std::string& msg) {
    if (!ok) { std::cerr << "FAIL: " << msg << '\n'; ++failures; }
}

dpdk_lite::MacAddr mac(std::uint8_t a, std::uint8_t b) {
    return dpdk_lite::MacAddr{{0x02, 0x00, 0x00, 0x00, a, b}};
}

dpdk_lite::Ipv6Addr ll(std::uint8_t last) {
    dpdk_lite::Ipv6Addr a{};
    a.b[0] = 0xfe; a.b[1] = 0x80;
    a.b[15] = last;
    return a;
}

void testUdpChecksum() {
    // RFC 2460 §8.1 的算法在这里只验证"同样输入同样输出、改一个字节就变"。
    const std::uint8_t payload[] = {'h', 'i'};
    const std::uint16_t a = dpdk_lite::ipv6UpperChecksum(ll(1), ll(2), 17, payload, sizeof(payload));
    const std::uint16_t b = dpdk_lite::ipv6UpperChecksum(ll(1), ll(2), 17, payload, sizeof(payload));
    expect(a == b, "checksum is deterministic");
    const std::uint8_t other[] = {'h', 'j'};
    const std::uint16_t c = dpdk_lite::ipv6UpperChecksum(ll(1), ll(2), 17, other, sizeof(other));
    expect(a != c, "one changed byte changes the checksum");
}

void testBuildUdpFrame() {
    std::uint8_t frame[128]{};
    const std::uint8_t payload[] = {'a', 'b', 'c'};
    const std::size_t len = dpdk_lite::buildUdpFrame(
        frame, sizeof(frame), mac(0, 2), mac(0, 1), ll(1), ll(2), 12345, 19665, payload, sizeof(payload));
    expect(len == 14 + 40 + 8 + 3, "frame is ethernet + ipv6 + udp + payload");
    expect(frame[12] == 0x86 && frame[13] == 0xdd, "ethertype is IPv6");
    expect(frame[14] == 0x60, "IP version nibble is 6");
    expect(frame[20] == 17, "next header is UDP");
    expect(frame[21] == 64, "hop limit is 64");
    expect(frame[14 + 40] == 0x30 && frame[14 + 41] == 0x39, "source port is big endian");
    expect(frame[14 + 42] == 0x4c && frame[14 + 43] == 0xd1, "dest port is big endian");
    expect(std::memcmp(frame + 14 + 48, payload, 3) == 0, "payload copied");

    std::uint8_t tiny[8]{};
    expect(dpdk_lite::buildUdpFrame(tiny, sizeof(tiny), mac(0, 2), mac(0, 1), ll(1), ll(2),
                                    1, 2, payload, sizeof(payload)) == 0,
           "a buffer that is too small returns 0");
}

void testParseIpv6() {
    std::uint8_t frame[128]{};
    const std::uint8_t payload[] = {'x'};
    const std::size_t len = dpdk_lite::buildUdpFrame(
        frame, sizeof(frame), mac(0, 2), mac(0, 1), ll(1), ll(2), 111, 222, payload, sizeof(payload));
    dpdk_lite::Ipv6View view{};
    expect(dpdk_lite::parseIpv6(frame, len, view), "our own frame parses");
    expect(view.nextHeader == 17, "next header survives the roundtrip");
    expect(view.payloadLen == 8 + 1, "payload covers the UDP header and the byte");
    expect(view.src.b[15] == 1 && view.dst.b[15] == 2, "addresses survive the roundtrip");

    frame[14] = 0x40;
    expect(!dpdk_lite::parseIpv6(frame, len, view), "a non-IPv6 frame is rejected");
    expect(!dpdk_lite::parseIpv6(frame, 10, view), "a truncated frame is rejected");
}

void testMulticast() {
    const dpdk_lite::MacAddr mc{{0x33, 0x33, 0, 0, 0, 1}};
    const dpdk_lite::MacAddr bc{{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};
    expect(dpdk_lite::isMulticastOrBroadcast(mc), "33:33 is multicast");
    expect(dpdk_lite::isMulticastOrBroadcast(bc), "ff:ff is broadcast");
    expect(!dpdk_lite::isMulticastOrBroadcast(mac(0, 1)), "a unicast address is not");
}
void testNeighborCache() {
    dpdk_lite::NeighborCache cache;
    const auto a = ll(1);
    const auto m = mac(0, 9);
    dpdk_lite::MacAddr empty{};
    expect(!cache.lookup(a, empty, 0), "empty cache misses");
    cache.learn(a, m, 1000);
    dpdk_lite::MacAddr got{};
    expect(cache.lookup(a, got, 1500), "a learned address hits");
    expect(std::memcmp(got.b, m.b, 6) == 0, "the learned MAC is returned");
    expect(!cache.lookup(a, got, 1000 + 240000), "entries older than the TTL miss");
    cache.expire(1000 + 240000, 200000);
    expect(cache.size() == 0, "expire removes stale entries");
}

void testPlanNeighborReply() {
    // 邻居请求（type 135）里问的是我们的地址 → 要回通告（136）。
    const auto me = ll(5);
    const auto mymac = mac(0, 5);
    std::uint8_t body[20]{};
    body[4] = 0xfe; body[5] = 0x80; body[19] = 5;  // target 就是我的地址
    dpdk_lite::IcmpV6View req{135, 0, body, sizeof(body)};
    auto plan = dpdk_lite::planNeighborReply(req, me, mymac);
    expect(plan.reply, "a solicitation for us gets an advertisement");
    expect(plan.target.b[15] == 5, "the advertisement targets us");

    body[19] = 9;
    dpdk_lite::IcmpV6View other{135, 0, body, sizeof(body)};
    plan = dpdk_lite::planNeighborReply(other, me, mymac);
    expect(!plan.reply, "a solicitation for someone else is ignored");

    dpdk_lite::IcmpV6View adv{136, 0, body, sizeof(body)};
    expect(!dpdk_lite::planNeighborReply(adv, me, mymac).reply,
           "an advertisement never triggers a reply");

    dpdk_lite::IcmpV6View shortBody{135, 0, body, 8};
    expect(!dpdk_lite::planNeighborReply(shortBody, me, mymac).reply,
           "a truncated solicitation is ignored");
}

}  // namespace

int main() {
    testUdpChecksum();
    testBuildUdpFrame();
    testParseIpv6();
    testMulticast();
    testNeighborCache();
    testPlanNeighborReply();
    if (failures != 0) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "dpdk ipv6 tests passed\n";
    return 0;
}
