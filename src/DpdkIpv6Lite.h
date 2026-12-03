#pragma once

#include <cstddef>
#include <cstdint>

// 音频口交给 DPDK 之后，内核不再替这块网卡收发任何东西 —— 连"这个地址在哪"
// 这种 ICMPv6 邻居请求也没人答。Diretta 的发现与控制只走 IPv6 link-local，
// 所以这里补一套最小实现：UDP 收发、邻居请求/通告、组播加入。
//
// 不做：路由、DHCP、TCP、全局地址、分片。音频口不需要，DPDK 模式下它只连
// 同一台交换机上的 Target。
namespace dpdk_lite {

struct MacAddr {
    std::uint8_t b[6];
};

struct Ipv6Addr {
    std::uint8_t b[16];

    bool isUnspecified() const;
    bool isLinkLocal() const;
    bool isMulticast() const;
    bool equals(const Ipv6Addr& other) const;
    static Ipv6Addr fromLinkLocalEui64(const MacAddr& mac);  // ff:fe 拼出来的接口标识
    static Ipv6Addr allNodesMulticast();
    static Ipv6Addr solicitedNodeMulticast(const Ipv6Addr& target);
};

inline constexpr std::uint16_t kEtherTypeIpv6 = 0x86DD;
inline constexpr std::uint16_t kNextHeaderUdp = 17;
inline constexpr std::uint16_t kNextHeaderIcmpV6 = 58;
inline constexpr std::size_t kEtherHeaderLen = 14;
inline constexpr std::size_t kIpv6HeaderLen = 40;
inline constexpr std::size_t kUdpHeaderLen = 8;

// 上层（IPv6 伪首部）校验和：协议号 + 载荷。
std::uint16_t ipv6UpperChecksum(Ipv6Addr src, Ipv6Addr dst, std::uint8_t nextHeader,
                                const std::uint8_t* payload, std::size_t len);

// 组一个完整以太网帧（含 14 字节以太头）。容量不够返回 0。
std::size_t buildUdpFrame(std::uint8_t* out, std::size_t cap, MacAddr dstMac, MacAddr srcMac,
                          Ipv6Addr src, Ipv6Addr dst, std::uint16_t srcPort,
                          std::uint16_t dstPort, const std::uint8_t* payload, std::size_t len);

// 组一个 ICMPv6 帧；type/code 与 4 字节 body 由调用方给（邻居通告用 type=136）。
std::size_t buildIcmpV6Frame(std::uint8_t* out, std::size_t cap, MacAddr dstMac, MacAddr srcMac,
                             Ipv6Addr src, Ipv6Addr dst, std::uint8_t type, std::uint8_t code,
                             const std::uint8_t* body, std::size_t bodyLen);

struct Ipv6View {
    Ipv6Addr src{};
    Ipv6Addr dst{};
    std::uint8_t nextHeader = 0;
    std::uint8_t hopLimit = 0;
    const std::uint8_t* payload = nullptr;
    std::size_t payloadLen = 0;
};

bool parseIpv6(const std::uint8_t* frame, std::size_t len, Ipv6View& out);
bool isMulticastOrBroadcast(MacAddr dst);

struct IcmpV6View {
    std::uint8_t type = 0;
    std::uint8_t code = 0;
    const std::uint8_t* body = nullptr;
    std::size_t bodyLen = 0;
};

bool parseIcmpV6(const Ipv6View& ip, IcmpV6View& out);

// Target 每秒会发若干邻居请求来确认我们还活着。不答，连接就断。
struct NeighborReplyPlan {
    bool reply = false;
    Ipv6Addr target{};
    MacAddr targetMac{};
};

NeighborReplyPlan planNeighborReply(const IcmpV6View& icmp, const Ipv6Addr& myAddr,
                                    const MacAddr& myMac);

// 邻居表：把"谁的 link-local 对应哪个 MAC"记下来，组包时不用再问。
// 简单线性表即可 —— 同一台交换机上通常只有个位数的目标。
class NeighborCache {
public:
    void learn(const Ipv6Addr& addr, const MacAddr& mac, std::uint64_t nowMs);
    bool lookup(const Ipv6Addr& addr, MacAddr& out, std::uint64_t nowMs) const;
    void expire(std::uint64_t nowMs, std::uint64_t ttlMs);
    std::size_t size() const;

private:
    struct Entry {
        Ipv6Addr addr{};
        MacAddr mac{};
        std::uint64_t learnedAtMs = 0;
    };
    Entry entries_[32];
    std::size_t count_ = 0;
};

}  // namespace dpdk_lite
