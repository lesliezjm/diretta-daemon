/**
 * @file main.cpp
 * @brief Main entry point for Diretta Host Daemon
 */

#include "DirettaRenderer.h"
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

#define RENDERER_VERSION "3.0.4"
#define RENDERER_BUILD_DATE __DATE__
#define RENDERER_BUILD_TIME __TIME__

#ifndef DIRETTA_SDK_PACKAGE_VERSION
#define DIRETTA_SDK_PACKAGE_VERSION "unknown"
#endif
#ifndef DIRETTA_SDK_RELEASE_NO
#define DIRETTA_SDK_RELEASE_NO 0
#endif
#ifndef DIRETTA_SDK_VARIANT
#define DIRETTA_SDK_VARIANT "unknown"
#endif
#ifndef DIRETTA_SDK_NOLOG
#define DIRETTA_SDK_NOLOG 0
#endif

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

DirettaRenderer::Config parseArguments(int argc, char* argv[]) {
    DirettaRenderer::Config config;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if ((arg == "--socket-path" || arg == "-s") && i + 1 < argc) {
            config.socketPath = argv[++i];
        }
        else if ((arg == "--target" || arg == "-t") && i + 1 < argc) {
            int userIndex = std::atoi(argv[++i]);
            if (userIndex < 0) {
                std::cerr << "Invalid target index. Must be >= 0 (0 = no target)" << std::endl;
                exit(1);
            }
            config.targetIndex = (userIndex == 0) ? -1 : userIndex - 1;
        }
        else if (arg == "--interface" && i + 1 < argc) {
            config.networkInterface = argv[++i];
        }
        else if (arg == "--list-targets" || arg == "-l") {
            listTargets();
            exit(0);
        }
        else if (arg == "--version" || arg == "-V") {
            std::cout << "═══════════════════════════════════════════════════════" << std::endl;
            std::cout << "  Diretta Host Daemon v" << RENDERER_VERSION << std::endl;
            std::cout << "═══════════════════════════════════════════════════════" << std::endl;
            std::cout << "Build: " << RENDERER_BUILD_DATE << " " << RENDERER_BUILD_TIME << std::endl;
            std::cout << "SDK package: " << DIRETTA_SDK_PACKAGE_VERSION << std::endl;
            std::cout << "SDK release: " << DIRETTA_SDK_RELEASE_NO << std::endl;
            std::cout << "SDK variant: " << DIRETTA_SDK_VARIANT << std::endl;
            std::cout << "SDK logging: " << (DIRETTA_SDK_NOLOG ? "disabled" : "enabled") << std::endl;
            std::cout << "═══════════════════════════════════════════════════════" << std::endl;
            exit(0);
        }
        else if (arg == "--verbose" || arg == "-v") {
            g_verbose = true;
            g_logLevel = LogLevel::DEBUG;
            std::cout << "Verbose mode enabled (log level: DEBUG)" << std::endl;
        }
        else if (arg == "--quiet" || arg == "-q") {
            g_logLevel = LogLevel::WARN;
            std::cout << "Quiet mode enabled (log level: WARN)" << std::endl;
        }
        // Advanced Diretta SDK settings
        else if (arg == "--thread-mode" && i + 1 < argc) {
            config.threadMode = std::atoi(argv[++i]);
        }
        else if (arg == "--cycle-time" && i + 1 < argc) {
            config.cycleTime = std::atoi(argv[++i]);
            if (config.cycleTime < 333 || config.cycleTime > 10000) {
                std::cerr << "Warning: cycle-time should be between 333-10000 us" << std::endl;
            }
        }
        else if (arg == "--info-cycle" && i + 1 < argc) {
            config.infoCycle = std::atoi(argv[++i]);
        }
        else if (arg == "--cycle-min-time" && i + 1 < argc) {
            config.cycleMinTime = std::atoi(argv[++i]);
        }
        else if (arg == "--transfer-mode" && i + 1 < argc) {
            config.transferMode = argv[++i];
            if (config.transferMode != "auto" && config.transferMode != "varmax" &&
                config.transferMode != "varauto" && config.transferMode != "fixauto" &&
                config.transferMode != "random") {
                std::cerr << "Invalid transfer-mode. Use: auto, varmax, varauto, fixauto, random" << std::endl;
                exit(1);
            }
        }
        else if (arg == "--target-profile-limit" && i + 1 < argc) {
            config.targetProfileLimitTime = std::atoi(argv[++i]);
        }
        else if (arg == "--pcm-output-mode" && i + 1 < argc) {
            config.pcmOutputMode = argv[++i];
            if (config.pcmOutputMode != "auto" &&
                config.pcmOutputMode != "force16" &&
                config.pcmOutputMode != "force24" &&
                config.pcmOutputMode != "force32" &&
                config.pcmOutputMode != "prefer32") {
                std::cerr << "Invalid pcm-output-mode. Use: auto, force16, force24, force32, prefer32" << std::endl;
                exit(1);
            }
        }
        else if (arg == "--mtu" && i + 1 < argc) {
            config.mtu = std::atoi(argv[++i]);
        }
        else if (arg == "--rt-priority" && i + 1 < argc) {
            g_rtPriority = std::atoi(argv[++i]);
            if (g_rtPriority < 1 || g_rtPriority > 99) {
                std::cerr << "Warning: rt-priority should be between 1-99" << std::endl;
                g_rtPriority = std::max(1, std::min(99, g_rtPriority));
            }
        }
        else if (arg == "--cpu-audio" && i + 1 < argc) {
            config.cpuAudio = std::atoi(argv[++i]);
            int numCores = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
            if (config.cpuAudio < 0 || config.cpuAudio >= numCores) {
                std::cerr << "Warning: --cpu-audio " << config.cpuAudio
                          << " is invalid (this system has cores 0-" << (numCores - 1) << ")" << std::endl;
                config.cpuAudio = -1;
            }
        }
        else if (arg == "--cpu-other" && i + 1 < argc) {
            config.cpuOther = std::atoi(argv[++i]);
            int numCores = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
            if (config.cpuOther < 0 || config.cpuOther >= numCores) {
                std::cerr << "Warning: --cpu-other " << config.cpuOther
                          << " is invalid (this system has cores 0-" << (numCores - 1) << ")" << std::endl;
                config.cpuOther = -1;
            }
        }
        else if (arg == "--help" || arg == "-h") {
            std::cout << "Diretta Host Daemon (IPC controlled)\n\n"
                      << "Usage: " << argv[0] << " [options]\n\n"
                      << "Options:\n"
                      << "  --socket-path, -s <path>  IPC socket path (default: /tmp/diretta-renderer.sock)\n"
                      << "  --target, -t <index>      Select Diretta target by index (1, 2, 3...; 0=none, use IPC)\n"
                      << "  --interface <name>        Network interface to bind (e.g., eth0)\n"
                      << "  --list-targets, -l        List available Diretta targets and exit\n"
                      << "  --verbose, -v             Enable verbose debug output (log level: DEBUG)\n"
                      << "  --quiet, -q               Quiet mode - only errors and warnings (log level: WARN)\n"
                      << "  --version, -V             Show version information\n"
                      << "  --help, -h                Show this help\n"
                      << "\n"
                      << "Advanced Diretta SDK settings:\n"
                      << "  --thread-mode <mode>       SDK thread mode bitmask (default: 1=CRITICAL)\n"
                      << "  --cycle-time <us>          Max cycle time in microseconds (333-10000, default: auto)\n"
                      << "  --cycle-min-time <us>      Min cycle time in microseconds (random mode only)\n"
                      << "  --info-cycle <us>          Info packet cycle in microseconds (default: 100000)\n"
                      << "  --transfer-mode <mode>     Transfer mode: auto, varmax, varauto, fixauto, random\n"
                      << "  --target-profile-limit <us> Target profile limit (0=SelfProfile, default: 0)\n"
                      << "  --pcm-output-mode <mode>   PCM diagnostic mode: auto, force16, force24, force32, prefer32\n"
                      << "  --mtu <bytes>              MTU override (default: auto-detect)\n"
                      << "  --rt-priority <1-99>       SCHED_FIFO real-time priority (default: 50)\n"
                      << "  --cpu-audio <core>         Pin Diretta worker/SDK occupied thread to core\n"
                      << "  --cpu-other <core>         Pin decode/IPC/logging threads to core\n"
                      << std::endl;
            exit(0);
        }
        else {
            std::cerr << "Unknown option: " << arg << std::endl;
            std::cerr << "Use --help for usage information" << std::endl;
            exit(1);
        }
    }

    return config;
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
              << "  Diretta Host Daemon v" << RENDERER_VERSION << "\n"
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

    DirettaRenderer::Config config = parseArguments(argc, argv);

    if (config.cpuAudio >= 0 && config.cpuOther >= 0 && config.cpuAudio == config.cpuOther) {
        std::cerr << "Warning: --cpu-audio and --cpu-other are set to the same core ("
                  << config.cpuAudio << "). No thread isolation will occur." << std::endl;
    }

    if (config.cpuOther >= 0) {
        pinCurrentThread(config.cpuOther, "Main Thread");
    }

    g_cpuOther = config.cpuOther;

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
    std::cout << "  PCM mode: " << config.pcmOutputMode << std::endl;
    if (config.cpuAudio >= 0) {
        std::cout << "  CPU audio: core " << config.cpuAudio << std::endl;
    }
    if (config.cpuOther >= 0) {
        std::cout << "  CPU other: core " << config.cpuOther << std::endl;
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
    shutdownAsyncLogging();

    return 0;
}
