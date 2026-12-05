#include "DpdkIpv6Lite.h"

#include <cstring>

namespace dpdk_lite {
namespace {

std::uint32_t add16(std::uint32_t sum, const std::uint8_t* p, std::size_t len) {
    for (std::size_t i = 0; i + 1 < len; i += 2) {
        sum += (static_cast<std::uint32_t>(p[i]) << 8) | p[i + 1];
    }
    if (len & 1u) sum += static_cast<std::uint32_t>(p[len - 1]) << 8;
    return sum;
}

std::uint16_t fold(std::uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return static_cast<std::uint16_t>(~sum & 0xffffu);
}

void put16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xff);
}

// 以太头 + IPv6 固定头，payloadLen 写进 IPv6 的载荷长度字段。
void writeHeaders(std::uint8_t* out, MacAddr dstMac, MacAddr srcMac, Ipv6Addr src, Ipv6Addr dst,
                  std::uint8_t nextHeader, std::uint16_t payloadLen) {
    std::memcpy(out, dstMac.b, 6);
    std::memcpy(out + 6, srcMac.b, 6);
    put16(out + 12, kEtherTypeIpv6);
    std::uint8_t* ip = out + kEtherHeaderLen;
    std::memset(ip, 0, kIpv6HeaderLen);
    ip[0] = 0x60;  // version 6, traffic class 0, flow label 0
    put16(ip + 4, payloadLen);
    ip[6] = nextHeader;
    ip[7] = nextHeader == kNextHeaderIcmpV6 ? 255 : (dst.isMulticast() ? 1 : 64);  // hop limit
    std::memcpy(ip + 8, src.b, 16);
    std::memcpy(ip + 24, dst.b, 16);
}

}  // namespace

bool Ipv6Addr::isUnspecified() const {
    for (std::uint8_t v : b) { if (v != 0) return false; }
    return true;
}

bool Ipv6Addr::isLinkLocal() const {
    return b[0] == 0xfe && (b[1] & 0xc0) == 0x80;
}

bool Ipv6Addr::isMulticast() const { return b[0] == 0xff; }

bool Ipv6Addr::equals(const Ipv6Addr& other) const {
    return std::memcmp(b, other.b, 16) == 0;
}

Ipv6Addr Ipv6Addr::fromLinkLocalEui64(const MacAddr& mac) {
    Ipv6Addr a{};
    a.b[0] = 0xfe;
    a.b[1] = 0x80;
    a.b[8] = static_cast<std::uint8_t>(mac.b[0] ^ 0x02);
    a.b[9] = mac.b[1];
    a.b[10] = mac.b[2];
    a.b[11] = 0xff;
    a.b[12] = 0xfe;
    a.b[13] = mac.b[3];
    a.b[14] = mac.b[4];
    a.b[15] = mac.b[5];
    return a;
}

Ipv6Addr Ipv6Addr::allNodesMulticast() {
    Ipv6Addr a{};
    a.b[0] = 0xff; a.b[1] = 0x02;
    a.b[15] = 0x01;
    return a;
}

Ipv6Addr Ipv6Addr::solicitedNodeMulticast(const Ipv6Addr& target) {
    Ipv6Addr a{};
    a.b[0] = 0xff; a.b[1] = 0x02;
    a.b[11] = 0x01; a.b[12] = 0xff;
    a.b[13] = target.b[13];
    a.b[14] = target.b[14];
    a.b[15] = target.b[15];
    return a;
}

std::uint16_t ipv6UpperChecksum(Ipv6Addr src, Ipv6Addr dst, std::uint8_t nextHeader,
                                const std::uint8_t* payload, std::size_t len) {
    std::uint32_t sum = 0;
    sum = add16(sum, src.b, 16);
    sum = add16(sum, dst.b, 16);
    sum += static_cast<std::uint32_t>(len >> 16) + (len & 0xffffu);
    sum += nextHeader;
    sum = add16(sum, payload, len);
    return fold(sum);
}

std::size_t buildUdpFrame(std::uint8_t* out, std::size_t cap, MacAddr dstMac, MacAddr srcMac,
                          Ipv6Addr src, Ipv6Addr dst, std::uint16_t srcPort,
                          std::uint16_t dstPort, const std::uint8_t* payload, std::size_t len) {
    const std::size_t total = kEtherHeaderLen + kIpv6HeaderLen + kUdpHeaderLen + len;
    if (out == nullptr || total > cap || len > 0xffff - kUdpHeaderLen || (len && !payload)) return 0;
    writeHeaders(out, dstMac, srcMac, src, dst, kNextHeaderUdp,
                 static_cast<std::uint16_t>(kUdpHeaderLen + len));
    std::uint8_t* udp = out + kEtherHeaderLen + kIpv6HeaderLen;
    put16(udp, srcPort);
    put16(udp + 2, dstPort);
    put16(udp + 4, static_cast<std::uint16_t>(kUdpHeaderLen + len));
    put16(udp + 6, 0);
    if (len != 0) std::memcpy(udp + kUdpHeaderLen, payload, len);
    std::uint16_t sum = ipv6UpperChecksum(src, dst, kNextHeaderUdp, udp, kUdpHeaderLen + len);
    if (sum == 0) sum = 0xffff;  // UDP 里 0 表示"未计算"
    put16(udp + 6, sum);
    return total;
}

std::size_t buildIcmpV6Frame(std::uint8_t* out, std::size_t cap, MacAddr dstMac, MacAddr srcMac,
                             Ipv6Addr src, Ipv6Addr dst, std::uint8_t type, std::uint8_t code,
                             const std::uint8_t* body, std::size_t bodyLen) {
    const std::size_t total = kEtherHeaderLen + kIpv6HeaderLen + 4 + bodyLen;
    if (out == nullptr || total > cap || bodyLen > 0xffff - 4 || (bodyLen && !body)) return 0;
    writeHeaders(out, dstMac, srcMac, src, dst, kNextHeaderIcmpV6,
                 static_cast<std::uint16_t>(4 + bodyLen));
    std::uint8_t* icmp = out + kEtherHeaderLen + kIpv6HeaderLen;
    icmp[0] = type;
    icmp[1] = code;
    put16(icmp + 2, 0);
    if (bodyLen != 0) std::memcpy(icmp + 4, body, bodyLen);
    put16(icmp + 2, ipv6UpperChecksum(src, dst, kNextHeaderIcmpV6, icmp, 4 + bodyLen));
    return total;
}

bool parseIpv6(const std::uint8_t* frame, std::size_t len, Ipv6View& out) {
    if (frame == nullptr || len < kEtherHeaderLen + kIpv6HeaderLen) return false;
    if (!(frame[12] == 0x86 && frame[13] == 0xdd)) return false;
    const std::uint8_t* ip = frame + kEtherHeaderLen;
    if ((ip[0] >> 4) != 6) return false;
    const std::size_t payloadLen = (static_cast<std::size_t>(ip[4]) << 8) | ip[5];
    if (kEtherHeaderLen + kIpv6HeaderLen + payloadLen > len) return false;
    std::memcpy(out.src.b, ip + 8, 16);
    std::memcpy(out.dst.b, ip + 24, 16);
    out.nextHeader = ip[6];
    out.hopLimit = ip[7];
    out.payload = ip + kIpv6HeaderLen;
    out.payloadLen = payloadLen;
    return true;
}

bool isMulticastOrBroadcast(MacAddr dst) {
    const bool all = dst.b[0] == 0xff && dst.b[1] == 0xff && dst.b[2] == 0xff &&
                     dst.b[3] == 0xff && dst.b[4] == 0xff && dst.b[5] == 0xff;
    return all || (dst.b[0] & 0x01u) != 0;
}

bool parseIcmpV6(const Ipv6View& ip, IcmpV6View& out) {
    if (ip.nextHeader != kNextHeaderIcmpV6 || ip.payload == nullptr || ip.payloadLen < 4) {
        return false;
    }
    out.type = ip.payload[0];
    out.code = ip.payload[1];
    out.body = ip.payload + 4;
    out.bodyLen = ip.payloadLen - 4;
    return true;
}

NeighborReplyPlan planNeighborReply(const IcmpV6View& icmp, const Ipv6Addr& myAddr,
                                    const MacAddr& myMac) {
    NeighborReplyPlan plan;
    // 135 = Neighbor Solicitation，body 跳过前四个保留字节后是它要找的地址。
    if (icmp.type != 135 || icmp.code != 0 || icmp.body == nullptr || icmp.bodyLen < 20) {
        return plan;
    }
    Ipv6Addr asked{};
    std::memcpy(asked.b, icmp.body + 4, 16);
    if (!asked.equals(myAddr)) return plan;
    plan.reply = true;
    plan.target = myAddr;
    plan.targetMac = myMac;
    return plan;
}

void NeighborCache::learn(const Ipv6Addr& addr, const MacAddr& mac, std::uint64_t nowMs) {
    for (std::size_t i = 0; i < count_; ++i) {
        if (entries_[i].addr.equals(addr)) {
            entries_[i].mac = mac;
            entries_[i].learnedAtMs = nowMs;
            return;
        }
    }
    if (count_ == sizeof(entries_) / sizeof(entries_[0])) {
        // 表满时丢掉最早的一条：音频口的对端永远是少数几台设备。
        std::size_t oldest = 0;
        for (std::size_t i = 1; i < count_; ++i) {
            if (entries_[i].learnedAtMs < entries_[oldest].learnedAtMs) oldest = i;
        }
        entries_[oldest] = Entry{addr, mac, nowMs};
        return;
    }
    entries_[count_++] = Entry{addr, mac, nowMs};
}

bool NeighborCache::lookup(const Ipv6Addr& addr, MacAddr& out, std::uint64_t nowMs) const {
    for (std::size_t i = 0; i < count_; ++i) {
        if (!entries_[i].addr.equals(addr)) continue;
        if (nowMs != 0 && entries_[i].learnedAtMs != 0 &&
            nowMs > entries_[i].learnedAtMs && nowMs - entries_[i].learnedAtMs > 200000) {
            return false;  // 200 秒没更新过的条目不可信
        }
        out = entries_[i].mac;
        return true;
    }
    return false;
}

void NeighborCache::expire(std::uint64_t nowMs, std::uint64_t ttlMs) {
    std::size_t keep = 0;
    for (std::size_t i = 0; i < count_; ++i) {
        if (nowMs > entries_[i].learnedAtMs && nowMs - entries_[i].learnedAtMs > ttlMs) continue;
        entries_[keep++] = entries_[i];
    }
    count_ = keep;
}

std::size_t NeighborCache::size() const { return count_; }

}  // namespace dpdk_lite
