#include "DpdkEthernetSocket.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <thread>

namespace dpdk_lite {
namespace {

constexpr std::uint32_t kDedicatedInterface = 2;

// ACQUA::EthernetBuffer 的载荷跟随对象分配；这里用一块固定容量的内存池，
// 生命周期与 buffer 一致（和 UDPV6EBuffer 的做法一致：alloc 时取内存）。
// ACQUA::EthernetBuffer 的载荷由对象自己持有。基类有默认构造函数，
// 用它、再在构造体里把 Buf/Size 指到自己的存储上 —— 不能在初始化列表里
// 传 store_.data()，那时成员还没构造完。
class DpdkBuffer : public ACQUA::EthernetBuffer {
public:
    DpdkBuffer(std::size_t capacity, bool raw)
        : store_(capacity > 0 ? capacity : 2048), raw_(raw) {
        Buf = store_.data();
        Size = static_cast<std::int32_t>(store_.size());
        Off = 0;
        Len = 0;
    }
    DpdkBuffer(const std::uint8_t* src, std::int32_t len, bool raw)
        : DpdkBuffer(static_cast<std::size_t>(len > 0 ? len : 2048), raw) {
        if (src != nullptr && len > 0) {
            std::memcpy(store_.data(), src, static_cast<std::size_t>(len));
            Len = len;
        }
    }

    ~DpdkBuffer() override = default;

    bool alloc(std::int32_t len, std::int32_t off) override {
        if (off < 0 || len < 0 || off > 65535 || len > 65535 - off) return false;
        if (len == 0) len = static_cast<std::int32_t>(store_.size());
        if (off + len > static_cast<std::int32_t>(store_.size())) {
            store_.resize(static_cast<std::size_t>(off + len));
            Buf = store_.data();  // 扩容后指针一定变了，必须重新交给使用者
            Size = static_cast<std::int32_t>(store_.size());
        }
        Len = len;
        Off = off;
        return true;
    }

    // SDK 用 setTo(address) 告诉我们这个包发给谁。IPAddress 没有取原始字节的
    // 接口，只有字符串与端口，所以这里存字符串，发送时再解析。
    void setTo(const ACQUA::IPAddress& a, MACtype) override {
        toStr_ = a.get_V6_str();
        toPort_ = a.get_port_host();
        haveTo_ = true;
    }
    void raw_setTo(std::uint16_t) override {}
    void calculate() override {}
    bool isRaw() const { return raw_; }
    bool haveTo() const { return haveTo_; }
    const std::string& toStr() const { return toStr_; }
    std::uint16_t toPort() const { return toPort_; }

private:
    std::vector<std::uint8_t> store_;
    bool raw_;
    std::string toStr_;
    std::uint16_t toPort_ = 0;
    bool haveTo_ = false;
};

}  // namespace

DpdkEthernetSocket::DpdkEthernetSocket(IDpdkPort& port) : port_(port) {
    neighbors_.learn(port_.linkLocal(), port_.mac(), port_.nowMs());
    multicastGroups_.push_back(Ipv6Addr::solicitedNodeMulticast(port_.linkLocal()));
    reportMulticast(multicastGroups_.front());
}

bool DpdkEthernetSocket::pumpOnce() {
    std::lock_guard<std::mutex> lock(mutex_);
    receiveOne();
    return true;
}

bool DpdkEthernetSocket::receiveOne() {
    std::uint8_t frame[9216];
    const std::size_t len = port_.receive(frame, sizeof(frame), 0);
    if (len == 0) return false;
    ++counters_.received;

    Ipv6View ip{};
    if (!parseIpv6(frame, len, ip)) {
        ++counters_.dropped;
        return false;
    }
    const auto mine = port_.linkLocal();
    if (!ip.dst.equals(mine) && !ip.dst.isMulticast()) {
        ++counters_.dropped;
        return false;
    }
    // MLD queries carry an IPv6 Hop-by-Hop Router Alert before ICMPv6.
    if (ip.nextHeader == 0 && ip.hopLimit == 1 && ip.src.isLinkLocal() &&
        ip.payloadLen >= 32 && ip.payload[0] == kNextHeaderIcmpV6 && ip.payload[1] == 0 &&
        ip.payload[8] == 130 && ip.payload[9] == 0 &&
        ipv6UpperChecksum(ip.src, ip.dst, kNextHeaderIcmpV6, ip.payload + 8, ip.payloadLen - 8) == 0) {
        Ipv6Addr queried{};
        std::memcpy(queried.b, ip.payload + 16, 16);
        for (const auto& group : multicastGroups_)
            if (queried.isUnspecified() || group.equals(queried)) reportMulticast(group);
        return false;
    }
    MacAddr sender{};
    std::memcpy(sender.b, frame + 6, 6);
    if (ip.nextHeader == kNextHeaderUdp) {
        const auto* udp = ip.payload;
        if (ip.src.isLinkLocal() && ip.payloadLen >= 8 &&
            ((std::size_t(udp[4]) << 8) | udp[5]) == ip.payloadLen &&
            (udp[6] || udp[7]) &&
            ipv6UpperChecksum(ip.src, ip.dst, kNextHeaderUdp, udp, ip.payloadLen) == 0) {
            const auto dstPort = (std::uint16_t(udp[2]) << 8) | udp[3];
            const auto endpoint = endpoints_.find(dstPort);
            if (endpoint != endpoints_.end() && endpoint->second.size() < 32) {
                neighbors_.learn(ip.src, sender, port_.nowMs());
                endpoint->second.push_back({ip.src, static_cast<std::uint16_t>((udp[0] << 8) | udp[1]),
                    {udp + 8, udp + ip.payloadLen}});
                return true;
            }
        }
        ++counters_.dropped;
        return false;
    }
    IcmpV6View icmp{};
    if (!parseIcmpV6(ip, icmp) || ip.hopLimit != 255 || icmp.code != 0 ||
        !ip.src.isLinkLocal() ||
        ipv6UpperChecksum(ip.src, ip.dst, kNextHeaderIcmpV6, ip.payload, ip.payloadLen) != 0) {
        ++counters_.dropped;
        return false;
    }
    if (icmp.type == 136 && icmp.bodyLen >= 20 && std::memcmp(icmp.body + 4, ip.src.b, 16) == 0) {
        neighbors_.learn(ip.src, sender, port_.nowMs());
        return false;
    }
    const NeighborReplyPlan plan = planNeighborReply(icmp, port_.linkLocal(), port_.mac());
    if (!plan.reply) return false;
    neighbors_.learn(ip.src, sender, port_.nowMs());

    // 通告：type 136、flags 4 字节（0x60 表示 solicited+override）、target 地址、选项 2。
    std::uint8_t body[28]{};
    body[0] = 0x60;
    std::memcpy(body + 4, plan.target.b, 16);
    body[20] = 2;   // option type: target link-layer address
    body[21] = 1;   // length in units of 8 bytes
    std::memcpy(body + 22, plan.targetMac.b, 6);

    std::uint8_t out[128]{};
    const MacAddr peerMac = sender;
    const std::size_t outLen = buildIcmpV6Frame(out, sizeof(out), peerMac, port_.mac(),
                                                port_.linkLocal(), ip.src, 136, 0, body, sizeof(body));
    if (outLen != 0 && port_.send(out, outLen)) ++counters_.neighborReplies;
    return false;
}

void DpdkEthernetSocket::learnNeighbor(const Ipv6Addr& addr, const MacAddr& mac) {
    neighbors_.learn(addr, mac, port_.nowMs());
}

bool DpdkEthernetSocket::allocateDestination(const Ipv6Addr& peer) {
    destination_ = peer;
    return true;
}

bool DpdkEthernetSocket::lookupNeighbor(const Ipv6Addr& addr, MacAddr& out) const {
    return neighbors_.lookup(addr, out, 0);
}

DpdkEthernetSocket::Counters DpdkEthernetSocket::counters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
}

bool DpdkEthernetSocket::sendList(const std::vector<ACQUA::EthernetBuffer*>& list,
                                  std::uint32_t, ACQUA::Array<ACQUA::EthernetBuffer*>&) {
    std::lock_guard<std::mutex> lock(mutex_);
    return sendFrames(list, kControlLocalPort);
}

bool DpdkEthernetSocket::sendFrames(const std::vector<ACQUA::EthernetBuffer*>& list,
                                   std::uint16_t localPort) {
    for (auto* buf : list) {
        if (buf == nullptr) continue;
        if (buf->Off < 0 || buf->Len < 0 || buf->Off > buf->Size || buf->Len > buf->Size - buf->Off) return false;
        auto* ext = dynamic_cast<DpdkBuffer*>(buf);
        if (ext != nullptr && ext->isRaw()) {
            const auto* frame = buf->Buf + buf->Off;
            if (!port_.send(frame, static_cast<std::size_t>(buf->Len))) return false;
            ++counters_.sent;
            if (buf->Len >= 14 && frame[12] == 0xcb && frame[13] == 0x4b)
                ++counters_.ddsSent;
            continue;
        }

        // 控制包：目标地址和端口来自 SDK 的 setTo()，不能用默认值。
        Ipv6Addr peer = destination_;
        std::uint16_t peerPort = kControlDstPortDefault;
        if (ext != nullptr && !ext->toStr().empty()) {
            std::string text = ext->toStr();
            const auto pct = text.find('%');   // "fe80::1%2" 里的接口号，DPDK 下没有意义
            if (pct != std::string::npos) text.erase(pct);
            if (inet_pton(AF_INET6, text.c_str(), peer.b) != 1) {
                ++counters_.dropped;
                continue;
            }
            if (ext->toPort() != 0) peerPort = ext->toPort();
        }

        MacAddr dst{};
        if (peer.isMulticast()) {
            dst = MacAddr{{0x33, 0x33, peer.b[12], peer.b[13], peer.b[14], peer.b[15]}};
        } else if (!peer.isLinkLocal()) {
            return false;
        } else if (!neighbors_.lookup(peer, dst, port_.nowMs())) {
            sendNeighborSolicitation(peer);
            return false;  // 下一轮再发数据
        }
        std::uint8_t frame[9216];
        const std::size_t n = buildUdpFrame(frame, sizeof(frame), dst, port_.mac(),
                                            port_.linkLocal(), peer, localPort, peerPort,
                                            buf->Buf + buf->Off, static_cast<std::size_t>(buf->Len));
        if (n == 0 || !port_.send(frame, n)) return false;
        ++counters_.sent;
    }
    return true;
}

void DpdkEthernetSocket::sendNeighborSolicitation(const Ipv6Addr& peer) {
    std::uint8_t body[20]{};
    std::memcpy(body + 4, peer.b, 16);
    std::uint8_t out[128]{};
    const std::size_t n = buildIcmpV6Frame(
        out, sizeof(out), MacAddr{{0x33, 0x33, 0xff, peer.b[13], peer.b[14], peer.b[15]}}, port_.mac(), port_.linkLocal(),
        Ipv6Addr::solicitedNodeMulticast(peer), 135, 0, body, sizeof(body));
    if (n != 0) port_.send(out, n);
}

bool DpdkEthernetSocket::send_receive(ACQUA::Array<ACQUA::EthernetBuffer*>& sdata,
                                      ACQUA::Clock deadline, ACQUA::Array<ACQUA::EthernetBuffer*>& rdata,
                                      ACQUA::IPAddress* from, ACQUA::EthernetSocket*) {
    return exchange(kControlLocalPort, sdata, deadline, rdata, from);
}

std::uint16_t DpdkEthernetSocket::createEndpoint() {
    std::lock_guard<std::mutex> lock(mutex_);
    while (endpoints_.count(nextPort_)) {
        if (++nextPort_ < kControlLocalPort) nextPort_ = kControlLocalPort + 1;
    }
    const auto port = nextPort_;
    endpoints_.try_emplace(port);
    if (++nextPort_ < kControlLocalPort) nextPort_ = kControlLocalPort + 1;
    return port;
}

void DpdkEthernetSocket::removeEndpoint(std::uint16_t port) {
    std::lock_guard<std::mutex> lock(mutex_);
    endpoints_.erase(port);
}

bool DpdkEthernetSocket::exchange(std::uint16_t port, ACQUA::Array<ACQUA::EthernetBuffer*>& send,
                                 ACQUA::Clock deadline, ACQUA::Array<ACQUA::EthernetBuffer*>& receive,
                                 ACQUA::IPAddress* from, std::uint16_t receivePort) {
    std::vector<ACQUA::EthernetBuffer*> list;
    for (std::size_t i = 0; i < send.size(); ++i) list.push_back(send[i]);
    bool sent;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sent = sendFrames(list, port);
        receiveOne();
    }
    if (receive.empty()) return sent;
    for (std::size_t i = 0; i < receive.size(); ++i)
        if (receive[i]) receive[i]->Len = 0;

    // SDK 160 can pass a deadline already in the past when starting a
    // receive after sending a request. Give the peer one bounded reply window.
    const auto now = ACQUA::Clock::now();
    if (deadline != ACQUA::Clock() && deadline < now)
        deadline = now + ACQUA::Clock::MilliSeconds(120);
    do {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto endpoint = endpoints_.find(receivePort ? receivePort : port);
            if (endpoint == endpoints_.end()) return false;
            auto& queue = endpoint->second;
            std::size_t delivered = 0;
            for (std::size_t i = 0; i < receive.size() && !queue.empty(); ++i) {
                auto* buf = receive[i];
                if (!buf) continue;
                auto packet = std::move(queue.front());
                queue.pop_front();
                const auto capacity = std::max<std::size_t>(packet.payload.size(), port_.mtu());
                if (capacity > static_cast<std::size_t>(buf->Size) &&
                    !buf->alloc(static_cast<std::int32_t>(capacity), 0)) {
                    ++counters_.dropped;
                    continue;
                }
                buf->Off = 0;
                buf->Len = static_cast<std::int32_t>(packet.payload.size());
                if (buf->Len) std::memcpy(buf->Buf, packet.payload.data(), buf->Len);
                if (from && delivered == 0) {
                    for (int seg = 0; seg < 8; ++seg)
                        from->set_V6_host(seg, (std::uint16_t(packet.source.b[2*seg]) << 8) |
                                                  packet.source.b[2*seg+1]);
                    from->set_port_host(packet.sourcePort);
                    from->set_ifno(kDedicatedInterface);
                }
                ++delivered;
            }
            if (delivered) return sent;
        }
        if (deadline == ACQUA::Clock() || !(ACQUA::Clock::now() < deadline)) break;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        std::lock_guard<std::mutex> lock(mutex_);
        receiveOne();
    } while (true);
    // The SDK treats a false return as a socket failure, not a timeout.
    return sent;
}

std::uint32_t DpdkEthernetSocket::get_sendbuffer_listcount() { return 0; }
bool DpdkEthernetSocket::get_sendbuffer_empty() const { return true; }

bool DpdkEthernetSocket::member(const ACQUA::IPAddress& group) {
    Ipv6Addr addr{};
    std::string name = group.get_V6_str();
    name = name.substr(0, name.find('%'));
    if (inet_pton(AF_INET6, name.c_str(), addr.b) != 1 || !addr.isMulticast()) return false;
    if (addr.equals(Ipv6Addr::allNodesMulticast())) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::any_of(multicastGroups_.begin(), multicastGroups_.end(),
                    [&](const Ipv6Addr& group) { return group.equals(addr); })) return true;
    if (multicastGroups_.size() >= 32 || !port_.joinMulticast(addr) || !reportMulticast(addr)) return false;
    multicastGroups_.push_back(addr);
    return true;
}

bool DpdkEthernetSocket::reportMulticast(const Ipv6Addr& group) {
    const MacAddr dst{{0x33, 0x33, group.b[12], group.b[13], group.b[14], group.b[15]}};
    std::uint8_t body[20]{};
    std::memcpy(body + 4, group.b, 16);
    std::uint8_t frame[128]{};
    const auto length = buildIcmpV6Frame(frame, sizeof(frame), dst, port_.mac(), port_.linkLocal(),
                                         group, 131, 0, body, sizeof(body));
    constexpr auto header = kEtherHeaderLen + kIpv6HeaderLen;
    constexpr std::uint8_t alert[] = {kNextHeaderIcmpV6, 0, 5, 2, 0, 0, 1, 0};
    std::memmove(frame + header + sizeof(alert), frame + header, length - header);
    std::memcpy(frame + header, alert, sizeof(alert));
    frame[kEtherHeaderLen + 5] += sizeof(alert);
    frame[kEtherHeaderLen + 6] = 0;
    frame[kEtherHeaderLen + 7] = 1;
    return port_.send(frame, length + sizeof(alert));
}

bool DpdkEthernetSocket::raw_connect(std::uint16_t) { return port_.ready(); }

ACQUA::EthernetBuffer* DpdkEthernetSocket::alloc(std::uint8_t* b, std::int32_t s, bool raw) {
    // 存储由 buffer 自己持有，不要另外 new 一块再传进去（会漏）。
    auto* buf = new DpdkBuffer(b, s > 0 ? s : 2048, raw);
    buf->Off = 0;
    buf->Len = s > 0 ? s : 0;
    return buf;
}

bool DpdkEthernetSocket::getIfList(ACQUA::EthernetInterfases& adList, bool) {
    ACQUA::EthernetInterfaseInfo info{};
    info.devname = "dpdk";
    info.cardname = "dpdk";
    info.MTU = port_.mtu();
    info.MAC.set(port_.mac().b);
    // ACQUA::IPAddress 没有从 16 字节构造的入口，只有 8 个 16 位段的构造函数，所以手工拼。
    const auto addr = port_.linkLocal();
    const auto* a = addr.b;
    auto seg = [a](int i) { return static_cast<std::uint16_t>((a[2 * i] << 8) | a[2 * i + 1]); };
    ACQUA::IPAddress key(seg(0), seg(1), seg(2), seg(3), seg(4), seg(5), seg(6), seg(7), 0);
    key.set_ifno(kDedicatedInterface);
    adList[key] = info;
    return true;
}

}  // namespace dpdk_lite
