#include "DpdkNic.h"
/**
 * @file main.cpp
 * @brief Main entry point for Diretta Host Daemon
 */

#include "DirettaRenderer.h"
#include "DirettaBuildInfo.h"
#include "DirettaSync.h"
#include "LogLevel.h"
#include "TimestampedLogger.h"
#include <iostream>
#include <csignal>
#include <memory>
#include <thread>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#define RENDERER_BUILD_DATE __DATE__
#define RENDERER_BUILD_TIME __TIME__

std::unique_ptr<DirettaRenderer> g_renderer;
std::atomic<bool> g_running{true};

// Async logging infrastructure
LogRing* g_logRing = nullptr;
std::atomic<bool> g_logDrainStop{false};
std::thread g_logDrainThread;

void shutdownAsyncLogging() {
    if (g_logRing) {
        g_logDrainStop.store(true, std::memory_order_release);
        if (g_logDrainThread.joinable()) {
            g_logDrainThread.join();
        }
        delete g_logRing;
        g_logRing = nullptr;
    }
}

void signalHandler(int signal) {
    std::cout << "\nSignal " << signal << " received, shutting down..." << std::endl;
    g_running.store(false, std::memory_order_release);
    if (g_renderer) {
        g_renderer->stop();
    }
    shutdownAsyncLogging();
    exit(0);
}

void statsSignalHandler(int /*signal*/) {
    if (g_renderer) {
        g_renderer->dumpStats();
    }
}

bool g_verbose = false;
int g_rtPriority = 50;
LogLevel g_logLevel = LogLevel::INFO;

static bool pinCurrentThread(int core, const char* name) {
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core, &cpuset);
    if (pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0) {
        std::cout << "[" << name << "] Pinned to CPU core " << core << std::endl;
        return true;
    }
    std::cerr << "[" << name << "] Failed to pin to core " << core << std::endl;
    return false;
}

static int g_cpuOther = -1;

void logDrainThreadFunc() {
    if (g_cpuOther >= 0) pinCurrentThread(g_cpuOther, "Log Drain Thread");

    LogEntry entry;
    while (!g_logDrainStop.load(std::memory_order_acquire)) {
        while (g_logRing && g_logRing->pop(entry)) {
            std::cout << "[" << (entry.timestamp_us / 1000) << "ms] "
                      << entry.message << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    while (g_logRing && g_logRing->pop(entry)) {
        std::cout << "[" << (entry.timestamp_us / 1000) << "ms] "
                  << entry.message << std::endl;
    }
}

void listTargets() {
    std::cout << "════════════════════════════════════════════════════════\n"
              << "  Scanning for Diretta Targets...\n"
              << "════════════════════════════════════════════════════════\n" << std::endl;

    DirettaSync::listTargets();

    std::cout << "\nUsage:\n";
    std::cout << "   Start daemon: sudo ./bin/DirettaRenderer\n";
    std::cout << "   Then choose a target with IPC select_target (1-based index)\n";
    std::cout << std::endl;
}

static void printHelp(const char* program) {
    std::cout << "Diretta Host Daemon (IPC controlled)\n\n"
              << "Usage: " << program << " [options]\n\n"
              << "Options:\n"
              << "  --socket-path, -s <path>  IPC socket path (default: /tmp/diretta-renderer.sock)\n"
              << "  --target, -t <index>      Target index (1-based; 0=none, use IPC)\n"
              << "  --interface <name>        Network interface name\n"
              << "  --list-targets, -l        List targets and exit\n"
              << "  --verbose, -v             INFO + DEBUG logging\n"
              << "  --quiet, -q               WARN-only logging\n"
              << "  --version, -V             Show daemon and SDK versions\n"
              << "  --help, -h                Show this help\n\n"
              << "SDK parameters:\n"
              << "  --thread-mode <0..65535>  SDK thread-mode bitmask\n"
              << "  --cycle-time <333..100000>  Cycle time in microseconds; explicit value disables auto\n"
              << "  --cycle-min-time <0..100000>  Random-mode minimum cycle in microseconds\n"
              << "  --info-cycle <1000..10000000>  Information cycle in microseconds\n"
              << "  --mtu <0|576..65535>     MTU bytes; 0 selects measurement/fallback\n"
              << "  --transfer-mode <mode>   auto|fix|var|varmax|fixauto|varauto|random\n"
              << "  --transfer-fragments <1..64>  Maximum simultaneous transmissions\n"
              << "  --pcm-output-mode <mode> auto|force16|force24|force32|prefer32\n"
              << "  --target-profile-limit <0..1000000>  TargetProfile limit in microseconds\n"
              << "  --ms-mode <mode>          Request: auto|none|ms1|ms2|ms3; effective MS mode is read-only\n"
              << "  --nic-mode <mode>         Network mode: kernel|dpdk\n"
              << "  --dpdk-pci <address>      Dedicated NIC PCI address (exclusive with --dpdk-interface)\n"
              << "  --dpdk-interface <name>   Linux audio netdev for the DPDK AF_PACKET driver\n"
              << "  --dpdk-mac <address>      Required dedicated NIC MAC address in DPDK mode\n"
              << "  --renderer-name <name>   SDK host identity\n"
              << "  --cpu-audio <-1|online>  SDK audio CPU; -1 means unpinned\n"
              << "  --cpu-other <-1|online>  SDK other CPU; -1 means unpinned\n"
              << "  --cpu-other-range <0..online>  SDK other CPU range\n"
              << "  --rt-priority <1..99>    SCHED_FIFO priority\n";
}

static void printVersion() {
    std::cout << "═══════════════════════════════════════════════════════\n"
              << "  Diretta Host Daemon v" << DIRETTA_DAEMON_VERSION << "\n"
              << "═══════════════════════════════════════════════════════\n"
              << "Build: " << RENDERER_BUILD_DATE << " " << RENDERER_BUILD_TIME << "\n"
              << "SDK package: " << DIRETTA_SDK_PACKAGE_VERSION << "\n"
              << "SDK release: " << DIRETTA_SDK_RELEASE_NO << "\n"
              << "SDK variant: " << DIRETTA_SDK_VARIANT << "\n"
              << "SDK logging: " << (DIRETTA_SDK_NOLOG ? "disabled" : "enabled") << "\n"
              << "═══════════════════════════════════════════════════════\n";
}

int main(int argc, char* argv[]) {
    // Install timestamped logging (MUST BE FIRST!)
    TimestampedStreambuf* coutBuf = nullptr;
    TimestampedStreambuf* cerrBuf = nullptr;
    installTimestampedLogging(coutBuf, cerrBuf);

    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);
    signal(SIGUSR1, statsSignalHandler);

    std::cout << "═══════════════════════════════════════════════════════\n"
              << "  Diretta Host Daemon v" << DIRETTA_DAEMON_VERSION << "\n"
              << "═══════════════════════════════════════════════════════\n"
              << std::endl;

    // Log build capabilities for diagnostics
    {
        const char* arch =
#if defined(__aarch64__)
            "aarch64"
#elif defined(__x86_64__) || defined(_M_X64)
            "x86_64"
#elif defined(__i386__) || defined(_M_IX86)
            "x86"
#elif defined(__arm__)
            "arm"
#else
            "unknown"
#endif
        ;
        const char* simd =
#if DIRETTA_HAS_AVX2
            "AVX2"
#elif DIRETTA_HAS_NEON
            "NEON"
#else
            "scalar"
#endif
        ;
        std::cout << "Build: " << arch << " " << simd
                  << " (" << RENDERER_BUILD_DATE << ")" << std::endl;
    }

    const CommandLineResult parsed = parseCommandLine(argc, argv);
    if (!parsed.ok) {
        for (const std::string& error : parsed.errors) {
            std::cerr << "Argument error: " << error << std::endl;
        }
        std::cerr << "Use --help for usage information" << std::endl;
        return 1;
    }
    if (parsed.action == CommandAction::HELP) {
        printHelp(argv[0]);
        return 0;
    }
    if (parsed.action == CommandAction::VERSION) {
        printVersion();
        return 0;
    }
    std::string nicError;
    if (!initializeDedicatedNic(parsed.config.diretta, nicError)) {
        std::cerr << "DPDK initialization failed: " << nicError << std::endl;
        return 78;
    }
    if (parsed.action == CommandAction::LIST_TARGETS) {
        listTargets();
        return 0;
    }

    // A running IPC socket is not enough to prove the dedicated transport
    // works. Let the appliance rebind the port if startup cannot discover
    // any Target through the DPDK path.
    if (parsed.config.diretta.nicMode == NicMode::Dpdk) {
        bool reachable = false;
        for (int attempt = 0; attempt < 3 && !reachable; ++attempt) {
            if (attempt) std::this_thread::sleep_for(std::chrono::seconds(2));
            reachable = !DirettaSync::discoverTargets().empty();
        }
        if (!reachable) {
            std::cerr << "DPDK startup found no reachable Diretta Target" << std::endl;
            return 78;
        }
    }

    DirettaRenderer::Config config = parsed.config;
    g_verbose = config.verbose;
    g_rtPriority = config.rtPriority;
    g_logLevel = config.quiet ? LogLevel::WARN : (config.verbose ? LogLevel::DEBUG : LogLevel::INFO);
    if (config.verbose) {
        std::cout << "Verbose mode enabled (log level: DEBUG)" << std::endl;
    } else if (config.quiet) {
        std::cout << "Quiet mode enabled (log level: WARN)" << std::endl;
    }

    if (config.diretta.cpuAudio >= 0 && config.diretta.cpuOther >= 0 &&
        config.diretta.cpuAudio == config.diretta.cpuOther) {
        std::cerr << "Warning: --cpu-audio and --cpu-other are set to the same core ("
                  << config.diretta.cpuAudio << "). No thread isolation will occur." << std::endl;
    }

    if (config.diretta.cpuOther >= 0) {
        pinCurrentThread(config.diretta.cpuOther, "Main Thread");
    }

    g_cpuOther = config.diretta.cpuOther;

    // Initialize async logging ring buffer (verbose mode only)
    if (g_verbose) {
        g_logRing = new LogRing();
        g_logDrainThread = std::thread(logDrainThreadFunc);
    }

    std::cout << "Configuration:" << std::endl;
    std::cout << "  Socket:   " << config.socketPath << std::endl;
    if (config.targetIndex >= 0) {
        std::cout << "  Target:   #" << (config.targetIndex + 1) << std::endl;
    } else {
        std::cout << "  Target:   (none — use IPC select_target)" << std::endl;
    }
    if (!config.networkInterface.empty()) {
        std::cout << "  Network:  " << config.networkInterface << std::endl;
    }
    std::cout << "  PCM mode: " << pcmOutputModeName(config.diretta.pcmOutputMode) << std::endl;
    if (config.diretta.cpuAudio >= 0) {
        std::cout << "  CPU audio: core " << config.diretta.cpuAudio << std::endl;
    }
    if (config.diretta.cpuOther >= 0) {
        std::cout << "  CPU other: core " << config.diretta.cpuOther << std::endl;
    }
    std::cout << std::endl;

    try {
        g_renderer = std::make_unique<DirettaRenderer>(config);

        std::cout << "Starting renderer..." << std::endl;

        if (!g_renderer->start(&g_running)) {
            if (!g_running.load(std::memory_order_acquire)) {
                shutdownAsyncLogging();
                return 0;
            }
            std::cerr << "Failed to start renderer" << std::endl;
            shutdownAsyncLogging();
            return 1;
        }

        std::cout << "Renderer started!" << std::endl;
        std::cout << std::endl;
        std::cout << "Listening on " << config.socketPath << std::endl;
        std::cout << "(Press Ctrl+C to stop)" << std::endl;
        std::cout << std::endl;

        while (g_renderer->isRunning()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }

    } catch (const std::exception& e) {
        std::cerr << "Exception: " << e.what() << std::endl;
        shutdownAsyncLogging();
        return 1;
    }

    std::cout << "\nRenderer stopped" << std::endl;
    g_renderer.reset();
    shutdownAsyncLogging();

    return 0;
}
