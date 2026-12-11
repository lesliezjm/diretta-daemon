#include "DpdkNic.h"

#include <iostream>
#include <string>

namespace {
int failures = 0;
void expect(bool ok, const std::string& msg) {
    if (!ok) { std::cerr << "FAIL: " << msg << '\n'; ++failures; }
}

void testPlan() {
    DirettaConfig cfg;
    expect(!planNicSockets(cfg, true).useDpdk, "kernel mode never uses DPDK");

    cfg.nicMode = NicMode::Dpdk;
    cfg.dpdkPci = "0000:00:1f.6";
    expect(planNicSockets(cfg, false).useDpdk == false,
           "a build without DPDK falls back");
    expect(planNicSockets(cfg, false).reason == "built without DPDK",
           "the fallback reason is passed on");
    expect(planNicSockets(cfg, true).useDpdk, "dpdk mode with a DPDK build uses it");

    cfg.dpdkPci.clear();
    expect(!planNicSockets(cfg, true).useDpdk, "DPDK requires a port selector");

    cfg.dpdkInterface = "eth0";
    expect(planNicSockets(cfg, true).useDpdk, "DPDK accepts a Linux interface without a PCI address");
    expect(!planNicSockets(cfg, false).useDpdk, "AF_PACKET requires a DPDK build");
    cfg.dpdkPci = "0000:00:1f.6";
    expect(!planNicSockets(cfg, true).useDpdk, "DPDK rejects conflicting port selectors");
}
}  // namespace

int main() {
    testPlan();
    if (failures != 0) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "dpdk nic tests passed\n";
    return 0;
}
