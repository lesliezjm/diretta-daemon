#pragma once

#include <memory>
#include <string>

#include "DpdkIpv6Lite.h"

#include <cstddef>
#include <cstdint>

namespace dpdk_lite {

// 网卡的最薄一层：收发原始以太网帧。抽出来是为了让 socket 逻辑能在没有 DPDK、
// 没有 root、没有第二块网卡的机器上被单测（测试实现一个假 port 即可）。
class IDpdkPort {
public:
    virtual ~IDpdkPort() = default;
    virtual bool send(const std::uint8_t* data, std::size_t len) = 0;
    virtual std::size_t receive(std::uint8_t* buf, std::size_t cap, std::uint64_t waitMs) = 0;
    virtual MacAddr mac() const = 0;
    virtual std::uint32_t mtu() const = 0;
    virtual Ipv6Addr linkLocal() const = 0;
    virtual bool joinMulticast(const Ipv6Addr& group) = 0;
    virtual bool ready() const = 0;
    virtual std::uint64_t nowMs() const = 0;
};



// 打不开就返回空，并且把原因写进 error —— 调用方据此退回内核 socket。
std::unique_ptr<IDpdkPort> openDpdkPort(const std::string& pci, const std::string& interface,
                                      const std::string& device, const std::string& wantMac,
                                      std::string& error);

}  // namespace dpdk_lite
