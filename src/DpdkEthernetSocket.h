#pragma once

#include "DpdkIpv6Lite.h"
#include "DpdkPort.h"

#include <ACQUA/Ethernet>

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace dpdk_lite {

// Diretta SDK 的 Sync / Find 只通过 ACQUA::EthernetSocket 收发。
// 网卡被 DPDK 接管后内核不再替代，所以这一层要自己承担：
//   - 控制包：Direction 的 UDP（IPv6 link-local），自己组/拆 IPv6；
//   - 音频包：SDK 传来的原始以太网帧（raw），原样发出去；
//   - 邻居发现：回应别人的邻居请求，并记住对端 MAC。
class DpdkEthernetSocket : public ACQUA::EthernetSocket {
public:
    explicit DpdkEthernetSocket(IDpdkPort& port);

    // 处理一批收到的帧；没有可收的也返回 true（SDK 把 false 当错误）。
    bool pumpOnce();

    bool allocateDestination(const Ipv6Addr& peer);  // 记录当前发送目标
    bool lookupNeighbor(const Ipv6Addr& addr, MacAddr& out) const;
    void learnNeighbor(const Ipv6Addr& addr, const MacAddr& mac);  // 给测试与首包填空

    struct Counters {
        std::uint64_t sent = 0;
        std::uint64_t ddsSent = 0;
        std::uint64_t received = 0;
        std::uint64_t dropped = 0;
        std::uint64_t neighborReplies = 0;
    };
    Counters counters() const;

    // ACQUA::EthernetSocket
    bool send_receive(ACQUA::Array<ACQUA::EthernetBuffer*>& sdata, ACQUA::Clock time,
                      ACQUA::Array<ACQUA::EthernetBuffer*>& rdata, ACQUA::IPAddress* radd,
                      ACQUA::EthernetSocket* rcvsoc) override;
    std::uint32_t get_sendbuffer_listcount() override;
    bool get_sendbuffer_empty() const;
    bool member(const ACQUA::IPAddress& addme) override;
    std::uint16_t createEndpoint();
    void removeEndpoint(std::uint16_t port);
    bool exchange(std::uint16_t port, ACQUA::Array<ACQUA::EthernetBuffer*>& send, ACQUA::Clock deadline,
                  ACQUA::Array<ACQUA::EthernetBuffer*>& receive, ACQUA::IPAddress* from,
                  std::uint16_t receivePort = 0);
    bool raw_connect(std::uint16_t ifno) override;
    ACQUA::EthernetBuffer* alloc(std::uint8_t* b, std::int32_t s, bool raw) override;
    bool getIfList(ACQUA::EthernetInterfases& adList, bool loop) override;

    // 测试用的简化入口：按 ACQUA 的类型不好构造时直接用这个。
    bool sendList(const std::vector<ACQUA::EthernetBuffer*>& list, std::uint32_t waitMs,
                  ACQUA::Array<ACQUA::EthernetBuffer*>& rdata);

    static constexpr std::uint16_t kControlLocalPort = 49152;      // 内核挑的临时端口等价物
    static constexpr std::uint16_t kControlDstPortDefault = 19665;  // target 状态口；SDK 给了就用它的

private:
    struct Datagram {
        Ipv6Addr source;
        std::uint16_t sourcePort;
        std::vector<std::uint8_t> payload;
    };
    bool receiveOne();
    bool reportMulticast(const Ipv6Addr& group);
    std::vector<Ipv6Addr> multicastGroups_;
    bool sendFrames(const std::vector<ACQUA::EthernetBuffer*>& list, std::uint16_t localPort);
    std::map<std::uint16_t, std::deque<Datagram>> endpoints_{{kControlLocalPort, {}}};
    std::uint16_t nextPort_ = kControlLocalPort + 1;
    mutable std::mutex mutex_;
    void sendNeighborSolicitation(const Ipv6Addr& peer);

    IDpdkPort& port_;
    NeighborCache neighbors_;
    Ipv6Addr destination_{};
    Counters counters_{};
};

}  // namespace dpdk_lite
