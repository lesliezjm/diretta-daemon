#include "DpdkNic.h"
#include "DirettaStatus.h"

#include "DpdkEthernetSocket.h"
#include "DpdkPort.h"

NicSocketPlan planNicSockets(const DirettaConfig& config, bool dpdkBuilt) {
    NicSocketPlan plan;
    if (config.nicMode != NicMode::Dpdk) { plan.reason = "kernel mode"; return plan; }
    if (!dpdkBuilt) { plan.reason = "built without DPDK"; return plan; }
    const int selectors = (!config.dpdkPci.empty() ? 1 : 0) +
                          (!config.dpdkInterface.empty() ? 1 : 0) +
                          (!config.dpdkDevice.empty() ? 1 : 0);
    if (selectors != 1) {
        plan.reason = "DPDK needs exactly one of a PCI address, Linux interface, or device node";
        return plan;
    }
    plan.useDpdk = true;
    return plan;
}

std::unique_ptr<NicSockets> NicSockets::open(const DirettaConfig& config, std::string& reason) {
#if defined(DIRETTA_WITH_DPDK)
    const NicSocketPlan plan = planNicSockets(config, true);
#else
    const NicSocketPlan plan = planNicSockets(config, false);
#endif
    if (!plan.useDpdk) { reason = plan.reason; return nullptr; }

    auto sockets = std::unique_ptr<NicSockets>(new NicSockets());
    std::string error;
    sockets->port_ = dpdk_lite::openDpdkPort(config.dpdkPci, config.dpdkInterface, config.dpdkDevice,
                                             config.dpdkMac, error);
    if (sockets->port_ == nullptr) { reason = error; return nullptr; }
    sockets->sock_ = std::make_unique<dpdk_lite::DpdkEthernetSocket>(*sockets->port_);
    reason.clear();
    return sockets;
}

ACQUA::EthernetSocket* NicSockets::control() { return sock_.get(); }
ACQUA::EthernetSocket* NicSockets::raw() { return sock_.get(); }

bool NicSockets::pump() {
    return sock_ != nullptr ? sock_->pumpOnce() : true;
}

bool NicSockets::active() const { return sock_ != nullptr && port_->ready(); }

NicSockets::~NicSockets() = default;

namespace {
std::unique_ptr<NicSockets> dedicatedNic;

// Find owns the socket returned by the SDK factory. Each handle forwards to
// the same transport without owning the port or competing for an RX queue.
#if DIRETTA_SDK_RELEASE_NO == 160
class DiscoverySocket final : public ACQUA::EthernetSocket {
public:
    explicit DiscoverySocket(dpdk_lite::DpdkEthernetSocket& socket)
        : socket_(socket), port_(socket_.createEndpoint()) {}
    ~DiscoverySocket() override { socket_.removeEndpoint(port_); }

    bool send_receive(ACQUA::Array<ACQUA::EthernetBuffer*>& send, ACQUA::Clock deadline,
                      ACQUA::Array<ACQUA::EthernetBuffer*>& receive, ACQUA::IPAddress* from,
                      ACQUA::EthernetSocket* receiver) override {
        auto* companion = dynamic_cast<DiscoverySocket*>(receiver);
        return socket_.exchange(port_, send, deadline, receive, from, companion ? companion->port_ : 0);
    }
    std::uint32_t get_sendbuffer_listcount() override { return socket_.get_sendbuffer_listcount(); }
    bool get_sendbuffer_empty() const override { return socket_.get_sendbuffer_empty(); }
    bool member(const ACQUA::IPAddress& addr) override { return socket_.member(addr); }
    bool raw_connect(std::uint16_t iface) override { return socket_.raw_connect(iface); }
    ACQUA::EthernetBuffer* alloc(std::uint8_t* buffer, std::int32_t size, bool raw) override {
        return socket_.alloc(buffer, size, raw);
    }
    bool getIfList(ACQUA::EthernetInterfases& list, bool loop) override {
        return socket_.getIfList(list, loop);
    }

private:
    dpdk_lite::DpdkEthernetSocket& socket_;
    const std::uint16_t port_;
};

ACQUA::EthernetSocket* createDedicatedSocket(bool) {
    return new DiscoverySocket(*static_cast<dpdk_lite::DpdkEthernetSocket*>(dedicatedNic->control()));
}
#endif
}

bool initializeDedicatedNic(const DirettaConfig& config, std::string& reason) {
    if (config.nicMode == NicMode::Kernel) return true;
#if DIRETTA_SDK_RELEASE_NO == 160
    dedicatedNic = NicSockets::open(config, reason);
    if (!dedicatedNic) return false;
    ACQUA::EthernetSocket::CreateSocketOverride = createDedicatedSocket;
    return true;
#else
    reason = "DPDK requires Diretta SDK 160";
    return false;
#endif
}

ACQUA::EthernetSocket* dedicatedNicSocket() {
    return dedicatedNic ? dedicatedNic->control() : nullptr;
}

ACQUA::EthernetSocket* createDedicatedNicSocket() {
#if DIRETTA_SDK_RELEASE_NO == 160
    if (dedicatedNic) return createDedicatedSocket(false);
#endif
    return nullptr;
}

void addDedicatedNicStatus(DirettaStatusSnapshot& status) {
    if (!dedicatedNic || !dedicatedNic->active()) return;
    status.runtime.nicModeEffective = "dpdk";
    const auto counters = static_cast<dpdk_lite::DpdkEthernetSocket*>(dedicatedNic->control())->counters();
    status.runtime.dpdkSent = counters.sent;
    status.runtime.dpdkDdsSent = counters.ddsSent;
    status.runtime.dpdkReceived = counters.received;
    status.runtime.dpdkDropped = counters.dropped;
}
