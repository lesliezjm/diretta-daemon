#pragma once

#include "DirettaConfig.h"

#include <memory>
#include <string>

namespace ACQUA { class EthernetSocket; }
namespace dpdk_lite { class DpdkEthernetSocket; class IDpdkPort; }

struct DirettaStatusSnapshot;

struct NicSocketPlan {
    bool useDpdk = false;
    std::string reason;
};

// 纯决策：该不该用 DPDK。真正的打开在 NicSockets::open 里做。
NicSocketPlan planNicSockets(const DirettaConfig& config, bool dpdkBuilt);

// 一次连接生命周期的 socket 持有者。open() 失败返回空并给出原因，
// 调用方据此退回内核 socket —— 绝不能因为 DPDK 起不来而没有声音。
class NicSockets {
public:
    static std::unique_ptr<NicSockets> open(const DirettaConfig& config, std::string& reason);

    ACQUA::EthernetSocket* control();
    ACQUA::EthernetSocket* raw();
    bool pump();
    bool active() const;

    ~NicSockets();

private:
    NicSockets() = default;
    std::unique_ptr<dpdk_lite::IDpdkPort> port_;
    std::unique_ptr<dpdk_lite::DpdkEthernetSocket> sock_;
};

// The renderer uses one transport for startup discovery and all playback sessions.
bool initializeDedicatedNic(const DirettaConfig& config, std::string& reason);
ACQUA::EthernetSocket* dedicatedNicSocket();
// Sync owns both adapters passed to open(), so each gets its own handle.
ACQUA::EthernetSocket* createDedicatedNicSocket();
void addDedicatedNicStatus(DirettaStatusSnapshot& status);
