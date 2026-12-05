#include "DpdkEthernetSocket.h"
#include "DpdkIpv6Lite.h"

#include <ACQUA/Ethernet>
#include <arpa/inet.h>
#include <cstring>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

namespace {

int failures = 0;
void expect(bool ok, const std::string& msg) {
    if (!ok) { std::cerr << "FAIL: " << msg << '\n'; ++failures; }
}

// 假网卡：发出去的东西被记下来，收到的包由测试预先塞进去。
class FakePort : public dpdk_lite::IDpdkPort {
public:
    explicit FakePort(std::uint8_t last) {
        mac_.b[0] = 0x02; mac_.b[5] = last;
        addr_ = dpdk_lite::Ipv6Addr::fromLinkLocalEui64(mac_);
    }

    bool send(const std::uint8_t* data, std::size_t len) override {
        sent.push_back(std::vector<std::uint8_t>(data, data + len));
        return true;
    }
    std::size_t receive(std::uint8_t* buf, std::size_t cap, std::uint64_t) override {
        if (incoming.empty()) return 0;
        auto pkt = incoming.front();
        incoming.pop_front();
        const std::size_t n = pkt.size() < cap ? pkt.size() : cap;
        std::memcpy(buf, pkt.data(), n);
        return n;
    }
    dpdk_lite::MacAddr mac() const override { return mac_; }
    std::uint32_t mtu() const override { return 1500; }
    dpdk_lite::Ipv6Addr linkLocal() const override { return addr_; }
    bool joinMulticast(const dpdk_lite::Ipv6Addr&) override { return true; }
    bool ready() const override { return true; }
    std::uint64_t nowMs() const override { return now_; }

    std::deque<std::vector<std::uint8_t>> incoming;
    std::vector<std::vector<std::uint8_t>> sent;
    std::uint64_t now_ = 1000;

private:
    dpdk_lite::MacAddr mac_{};
    dpdk_lite::Ipv6Addr addr_{};
};

void testControlPacketIsWrappedInIpv6Udp() {
    FakePort port(1);
    dpdk_lite::DpdkEthernetSocket sock(port);
    port.sent.clear();
    ACQUA::EthernetBuffer* buf = sock.alloc(nullptr, 4, false);
    expect(buf != nullptr, "alloc returns a control buffer");
    std::memcpy(buf->Buf, "ping", 4);
    buf->Len = 4;
    buf->Off = 0;

    // SDK 会先调 setTo() 告诉我们发给谁；这里模拟它对 link-local 地址做的事。
    const auto peerMac = dpdk_lite::MacAddr{{0x02, 0, 0, 0, 0, 9}};
    const auto peer = dpdk_lite::Ipv6Addr::fromLinkLocalEui64(peerMac);
    ACQUA::IPAddress topeer;
    std::uint16_t seg[8];
    for (int i = 0; i < 8; ++i) seg[i] = htons((peer.b[2*i] << 8) | peer.b[2*i+1]);
    topeer.set_V6(seg);
    topeer.set_port_host(19665);
    buf->setTo(topeer, ACQUA::EthernetBuffer::MAC_NOLMAL);

    sock.learnNeighbor(peer, peerMac);
    const std::vector<ACQUA::EthernetBuffer*> list{buf};
    ACQUA::Array<ACQUA::EthernetBuffer*> rdata(nullptr, 0);
    expect(sock.sendList(list, 0, rdata), "send succeeds");
    expect(port.sent.size() == 1, "one frame went out");
    if (port.sent.empty()) { delete buf; return; }
    dpdk_lite::Ipv6View view{};
    expect(dpdk_lite::parseIpv6(port.sent[0].data(), port.sent[0].size(), view),
           "the frame is a well formed IPv6 packet");
    expect(std::memcmp(view.payload + 8, "ping", 4) == 0, "the payload is inside the UDP datagram");
    expect(view.payload[2] == 0x4c && view.payload[3] == 0xd1, "the destination port came from setTo()");
    delete buf;
}

void testLogicalSocketDoesNotStealPlaybackReplies() {
    FakePort port(2);
    dpdk_lite::DpdkEthernetSocket socket(port);
    const auto discoveryPort = socket.createEndpoint();
    const dpdk_lite::MacAddr peerMac{{0x02, 0, 0, 0, 0, 9}};
    const auto peer = dpdk_lite::Ipv6Addr::fromLinkLocalEui64(peerMac);
    std::uint8_t frame[128];
    const std::uint8_t payload[] = {42};
    const auto size = dpdk_lite::buildUdpFrame(frame, sizeof(frame), port.mac(), peerMac, peer,
        port.linkLocal(), 19665, socket.kControlLocalPort, payload, sizeof(payload));
    port.incoming.emplace_back(frame, frame + size);
    auto buffer = std::unique_ptr<ACQUA::EthernetBuffer>(socket.alloc(nullptr, 16, false));
    auto* ptr = buffer.get();
    ACQUA::Array<ACQUA::EthernetBuffer*> send(nullptr, 0), receive(&ptr, 1);
    expect(socket.exchange(discoveryPort, send, ACQUA::Clock(), receive, nullptr) && buffer->Len == 0,
           "discovery does not receive control traffic addressed to playback");
    expect(socket.send_receive(send, ACQUA::Clock(), receive, nullptr, nullptr),
           "playback receives the queued control frame");
    expect(buffer->Len == 1 && buffer->Buf[0] == 42, "queued payload is preserved");
    socket.removeEndpoint(discoveryPort);
}

void testNeighborGroupMembershipIsAnnounced() {
    FakePort port(2);
    dpdk_lite::DpdkEthernetSocket socket(port);
    expect(port.sent.size() == 1, "one membership report is sent at startup");
    if (port.sent.empty()) return;
    dpdk_lite::Ipv6View ip{};
    expect(dpdk_lite::parseIpv6(port.sent[0].data(), port.sent[0].size(), ip), "MLD report parses");
    expect(ip.nextHeader == 0 && ip.hopLimit == 1 && ip.payloadLen == 32,
           "MLD report has a link-scoped hop-by-hop header");
    if (ip.payloadLen != 32) return;
    expect(ip.payload[8] == 131 && ip.dst.equals(dpdk_lite::Ipv6Addr::solicitedNodeMulticast(port.linkLocal())),
           "report joins our solicited-node group");
    expect(dpdk_lite::ipv6UpperChecksum(ip.src, ip.dst, 58, ip.payload + 8, ip.payloadLen - 8) == 0,
           "MLD report checksum is valid");
}

void testControlReplyIsDeliveredToSdk() {
    FakePort port(2);
    dpdk_lite::DpdkEthernetSocket socket(port);
    const dpdk_lite::MacAddr peerMac{{0x02, 0, 0, 0, 0, 9}};
    const auto peer = dpdk_lite::Ipv6Addr::fromLinkLocalEui64(peerMac);
    const std::uint8_t payload[32] = {'p', 'o', 'n', 'g'};
    std::uint8_t frame[128];
    const auto size = dpdk_lite::buildUdpFrame(frame, sizeof(frame), port.mac(), peerMac, peer,
        port.linkLocal(), 19665, socket.kControlLocalPort, payload, sizeof(payload));
    port.incoming.emplace_back(frame, frame + size);
    auto buffer = std::unique_ptr<ACQUA::EthernetBuffer>(socket.alloc(nullptr, 16, false));
    auto* ptr = buffer.get();
    ACQUA::Array<ACQUA::EthernetBuffer*> send(nullptr, 0), receive(&ptr, 1);
    ACQUA::IPAddress from;
    expect(socket.send_receive(send, ACQUA::Clock(), receive, &from, nullptr), "UDP reply delivered");
    expect(buffer->Len == sizeof(payload) && std::memcmp(buffer->Buf, payload, sizeof(payload)) == 0, "UDP reply payload");
    expect(from.get_port_host() == 19665 && from.get_V6_host(0) == 0xfe80, "UDP source preserved");

    frame[size - 1] ^= 1;
    port.incoming.emplace_back(frame, frame + size);
    expect(socket.send_receive(send, ACQUA::Clock(), receive, &from, nullptr) && buffer->Len == 0,
           "a corrupted UDP datagram is rejected");
}

void testRawPacketIsSentVerbatim() {
    FakePort port(2);
    dpdk_lite::DpdkEthernetSocket sock(port);
    port.sent.clear();
    ACQUA::EthernetBuffer* buf = sock.alloc(nullptr, 4, true);
    std::memcpy(buf->Buf, "dds!", 4);
    buf->Len = 4;
    buf->Off = 0;
    const std::vector<ACQUA::EthernetBuffer*> list{buf};
    ACQUA::Array<ACQUA::EthernetBuffer*> rdata(nullptr, 0);
    expect(sock.sendList(list, 0, rdata), "raw send succeeds");
    expect(port.sent.size() == 1 && port.sent[0].size() == 4, "raw bytes go out unchanged");
    delete buf;
}

void testDdsTxCountsFramesOnTheWire() {
    FakePort port(2);
    dpdk_lite::DpdkEthernetSocket socket(port);
    port.sent.clear();
    const std::uint8_t dds[64]{0x02, 0, 0, 0, 0, 9, 0x02, 0, 0, 0, 0, 2, 0xcb, 0x4b};
    auto frame = std::unique_ptr<ACQUA::EthernetBuffer>(socket.alloc(nullptr, sizeof(dds), true));
    std::memcpy(frame->Buf, dds, sizeof(dds));
    const std::vector<ACQUA::EthernetBuffer*> send{frame.get()};
    ACQUA::Array<ACQUA::EthernetBuffer*> receive(nullptr, 0);
    expect(socket.sendList(send, 0, receive), "DDS frame sent");
    expect(socket.counters().ddsSent == 1, "DDS frame counted separately from control packets");
}

void testNeighborSolicitationIsAnswered() {
    FakePort port(3);
    dpdk_lite::DpdkEthernetSocket sock(port);
    port.sent.clear();
    const auto me = port.linkLocal();
    const auto peerMac = dpdk_lite::MacAddr{{0x02, 0, 0, 0, 0, 9}};
    const auto peer = dpdk_lite::Ipv6Addr::fromLinkLocalEui64(peerMac);

    std::uint8_t body[20]{};
    std::memcpy(body + 4, me.b, 16);
    std::uint8_t frame[128]{};
    const std::size_t len = dpdk_lite::buildIcmpV6Frame(frame, sizeof(frame), port.mac(), peerMac,
                                                        peer, dpdk_lite::Ipv6Addr::solicitedNodeMulticast(me),
                                                        135, 0, body, sizeof(body));
    port.incoming.emplace_back(frame, frame + len);

    expect(sock.pumpOnce(), "one incoming frame is processed");
    expect(port.sent.size() == 1, "a solicitation is answered");
    dpdk_lite::Ipv6View view{};
    expect(dpdk_lite::parseIpv6(port.sent[0].data(), port.sent[0].size(), view), "reply parses");
    expect(view.payload[0] == 136, "reply is a neighbour advertisement");
    dpdk_lite::MacAddr learned{};
    expect(sock.lookupNeighbor(peer, learned), "the asking peer is remembered");
}

void testUnrelatedTrafficIsDropped() {
    FakePort port(4);
    dpdk_lite::DpdkEthernetSocket sock(port);
    port.sent.clear();
    // 家里其他设备的普通 IPv4 广播。
    std::uint8_t junk[64]{0xff,0xff,0xff,0xff,0xff,0xff, 0x02,0,0,0,0,9, 0x08, 0x00};
    port.incoming.emplace_back(junk, junk + sizeof(junk));
    expect(sock.pumpOnce(), "pump reports success even when it drops the frame");
    expect(port.sent.empty(), "unrelated traffic is never answered");
    expect(sock.counters().dropped == 1, "the drop is counted");
}

}  // namespace

int main() {
    testControlPacketIsWrappedInIpv6Udp();
    testLogicalSocketDoesNotStealPlaybackReplies();
    testNeighborGroupMembershipIsAnnounced();
    testControlReplyIsDeliveredToSdk();
    testRawPacketIsSentVerbatim();
    testDdsTxCountsFramesOnTheWire();
    testNeighborSolicitationIsAnswered();
    testUnrelatedTrafficIsDropped();
    if (failures != 0) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "dpdk socket tests passed\n";
    return 0;
}
