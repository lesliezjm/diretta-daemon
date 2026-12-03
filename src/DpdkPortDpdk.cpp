#include "DpdkPort.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <strings.h>
#include <sched.h>
#include <vector>

#if defined(DIRETTA_WITH_DPDK)
#include <rte_eal.h>
#include <rte_cycles.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_ether.h>
#include <rte_ip.h>

namespace dpdk_lite {
namespace {

class DpdkPort : public IDpdkPort {
public:
    DpdkPort(std::uint16_t portId, MacAddr mac, Ipv6Addr ll, std::uint32_t mtu)
        : portId_(portId), mac_(mac), ll_(ll), mtu_(mtu) {}

    ~DpdkPort() override {
        if (started_) rte_eth_dev_stop(portId_);
        rte_eth_dev_close(portId_);
        if (mempool_) rte_mempool_free(mempool_);
        rte_eal_cleanup();
    }

    bool send(const std::uint8_t* data, std::size_t len) override {
        rte_mbuf* m = rte_pktmbuf_alloc(mempool_);
        if (m == nullptr) return false;
        void* packet = len <= UINT16_MAX ? rte_pktmbuf_append(m, len) : nullptr;
        if (!packet) {
            rte_pktmbuf_free(m);
            return false;
        }
        std::memcpy(packet, data, len);
        if (rte_eth_tx_burst(portId_, 0, &m, 1) != 1) {
            rte_pktmbuf_free(m);
            return false;
        }
        return true;
    }

    std::size_t receive(std::uint8_t* buf, std::size_t cap, std::uint64_t waitMs) override {
        rte_mbuf* m = nullptr;
        if (rte_eth_rx_burst(portId_, 0, &m, 1) == 0) {
            if (waitMs != 0) rte_delay_us(static_cast<unsigned>(waitMs * 1000));
            if (rte_eth_rx_burst(portId_, 0, &m, 1) == 0) return 0;
        }
        const std::size_t n = m->pkt_len <= cap ? m->pkt_len : 0;
        const void* data = n ? rte_pktmbuf_read(m, 0, n, buf) : nullptr;
        if (data && data != buf) std::memcpy(buf, data, n);
        rte_pktmbuf_free(m);
        return data ? n : 0;
    }

    MacAddr mac() const override { return mac_; }
    std::uint32_t mtu() const override { return mtu_; }
    Ipv6Addr linkLocal() const override { return ll_; }

    bool joinMulticast(const Ipv6Addr&) override { return ready(); }
    bool ready() const override { return started_; }
    std::uint64_t nowMs() const override {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    rte_mempool* mempool_ = nullptr;
    bool started_ = false;

private:
    std::uint16_t portId_;
    MacAddr mac_;
    Ipv6Addr ll_;
    std::uint32_t mtu_;
};

}  // namespace

std::unique_ptr<IDpdkPort> openDpdkPort(const std::string& pci, const std::string& wantMac,
                                        int lcore, std::string& error) {
    // Keep EAL on the startup CPU. The SDK owns the playback thread.
    const int cpu = sched_getcpu();
    if (cpu < 0) {
        error = "cannot determine the DPDK initialization CPU";
        return nullptr;
    }
    (void)lcore;
    std::vector<std::string> args{"DirettaRenderer", "--lcores", "0@" + std::to_string(cpu),
        "--in-memory", "--file-prefix", "purealbum", "--huge-dir", "/dev/hugepages",
        "-a", pci, "--log-level", "4"};
    std::ifstream device("/sys/bus/pci/devices/" + pci + "/device");
    std::string deviceId;
    if (device >> deviceId; deviceId == "0x1a1d") {
        // The verified I219-V port uses MSI rather than MSI-X.
        args.insert(args.end(), {"--vfio-intr", "msi", "--iova-mode", "pa"});
    }
    std::vector<char*> argv;
    for (auto& argument : args) argv.push_back(argument.data());
    const int argc = argv.size();
    argv.push_back(nullptr);
    cpu_set_t affinity;
    if (sched_getaffinity(0, sizeof(affinity), &affinity) != 0) {
        error = "cannot read the DPDK initialization CPU affinity";
        return nullptr;
    }
    const int initialized = rte_eal_init(argc, argv.data());
    if (sched_setaffinity(0, sizeof(affinity), &affinity) != 0) {
        if (initialized >= 0) rte_eal_cleanup();
        error = "cannot restore renderer CPU affinity";
        return nullptr;
    }
    if (initialized < 0) {
        error = "DPDK EAL initialisation failed";
        return nullptr;
    }
    std::uint16_t portId;
    rte_ether_addr mac{};
    if (rte_eth_dev_get_port_by_name(pci.c_str(), &portId) != 0 ||
        rte_eth_macaddr_get(portId, &mac) != 0) {
        error = "DPDK found no usable Ethernet port at " + pci;
        rte_eal_cleanup();
        return nullptr;
    }
    MacAddr mine{};
    std::memcpy(mine.b, mac.addr_bytes, sizeof(mine.b));
    constexpr std::uint32_t mtu = 9000;
    auto port = std::make_unique<DpdkPort>(portId, mine, Ipv6Addr::fromLinkLocalEui64(mine), mtu);
    char text[18];
    std::snprintf(text, sizeof(text), "%02x:%02x:%02x:%02x:%02x:%02x", mac.addr_bytes[0],
                  mac.addr_bytes[1], mac.addr_bytes[2], mac.addr_bytes[3], mac.addr_bytes[4],
                  mac.addr_bytes[5]);
    if (!wantMac.empty() && strcasecmp(wantMac.c_str(), text) != 0) {
        error = std::string("the card at ") + pci + " has MAC " + text + ", expected " + wantMac;
        return nullptr;
    }
    rte_eth_conf conf{};
    conf.rxmode.mtu = mtu;
    if (rte_eth_dev_configure(portId, 1, 1, &conf) < 0) { error = "rte_eth_dev_configure failed"; return nullptr; }
    rte_mempool* pool = rte_pktmbuf_pool_create("purealbum", 4096, 0, 0,
                                                mtu + RTE_ETHER_HDR_LEN + RTE_PKTMBUF_HEADROOM, rte_socket_id());
    if (pool == nullptr) { error = "rte_pktmbuf_pool_create failed"; return nullptr; }
    port->mempool_ = pool;
    if (rte_eth_rx_queue_setup(portId, 0, 512, rte_eth_dev_socket_id(portId), nullptr, pool) < 0 ||
        rte_eth_tx_queue_setup(portId, 0, 512, rte_eth_dev_socket_id(portId), nullptr) < 0) {
        error = "queue setup failed";
        return nullptr;
    }
    if (rte_eth_dev_start(portId) < 0) { error = "rte_eth_dev_start failed"; return nullptr; }
    port->started_ = true;
    if (rte_eth_allmulticast_enable(portId) != 0) {
        error = "cannot enable multicast reception";
        return nullptr;
    }
    rte_eth_link link{};
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (rte_eth_link_get_nowait(portId, &link) == 0 && link.link_status) {
            // Give the switch time to forward on the reclaimed link.
            rte_delay_us_sleep(2000000);
            return port;
        }
        rte_delay_us_sleep(100000);
    }
    error = "dedicated NIC link did not come up";
    return nullptr;
}

}  // namespace dpdk_lite

#else  // !DIRETTA_WITH_DPDK

namespace dpdk_lite {
std::unique_ptr<IDpdkPort> openDpdkPort(const std::string&, const std::string&, int,
                                        std::string& error) {
    error = "built without DPDK";
    return nullptr;
}
}  // namespace dpdk_lite

#endif
