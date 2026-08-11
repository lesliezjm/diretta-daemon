# Diretta Host Daemon v3.0.4

> **Based on [DirettaRendererUPnP](https://github.com/cometdom/DirettaRendererUPnP) by Dominique COMET (cometdom)** — v3.0 removes the UPnP/DLNA layer and replaces it with a Unix socket IPC interface for integration with external music players.

A native Linux daemon that streams high-resolution audio (DSD up to DSD1024, PCM up to 1536kHz) to any Diretta Target via Unix socket IPC.

**Not a UPnP renderer.** This daemon is designed for integration with external music players. Your player controls playback via JSON commands over a Unix domain socket.

## Architecture

```
┌──────────────────┐     Unix Socket IPC     ┌──────────────────────────┐
│  Your Music      │ ──────────────────────▶ │  Diretta Host Daemon      │
│  Player (Go)      │  JSON /tmp/xxx.sock    │  ┌──────────────────────┐ │
└──────────────────┘                          │  │  IPCServer          │ │
                                             │  │  (epoll, JSON)      │ │
                                             │  └──────────┬───────────┘ │
                                             │             │             │
                                             │  ┌──────────▼───────────┐ │
                                             │  │  AudioEngine         │ │
                                             │  │  (FFmpeg decode)     │ │
                                             │  └──────────┬───────────┘ │
                                             │             │             │
                                             │  ┌──────────▼───────────┐ │
                                             │  │  DirettaSync         │ │
                                             │  │  (SDK + ring buffer) │ │
                                             │  └──────────┬───────────┘ │
                                             └─────────────┼─────────────┘
                                                           │ UDP/Ethernet
                                                           ▼
                                             ┌──────────────────────────┐
                                             │  Diretta Target (DAC)   │
                                             └──────────────────────────┘
```

## Features

- **Bit-perfect streaming** to any discovered Diretta Target
- **DSD up to DSD1024**, PCM up to 1536kHz / 32-bit
- **Gapless playback** via AudioEngine internal preload
- **Runtime target selection** — discover targets, pick one at runtime
- **Lock-free audio hot path** with AVX2/NEON SIMD format conversion
- **Systemd service** or standalone binary

## Quick Start

### Build

```bash
# Extract the required SDK (if you have the official tarball)
tar --use-compress-program=unzstd -xf DirettaHostSDK_149_8.tar.zst

# Build the pinned SDK149.8 baseline
make ARCH_NAME=x64-linux-15v3 \
  DIRETTA_SDK_PATH=/path/to/DirettaHostSDK_149_8 clean
make ARCH_NAME=x64-linux-15v3 \
  DIRETTA_SDK_PATH=/path/to/DirettaHostSDK_149_8

# Inspect and verify build provenance
make build-info
make ARCH_NAME=x64-linux-15v3 \
  DIRETTA_SDK_PATH=/path/to/DirettaHostSDK_149_8 NOLOG=1 verify-build-info
```

### Run

```bash
# Start daemon (no target — use IPC to select at runtime)
sudo ./bin/DirettaRenderer
```

### Test IPC

```bash
# Discover targets
(printf '%s\n' '{"cmd":"discover_targets"}'; sleep 2) \
| sudo socat -T 5 - UNIX-CONNECT:/tmp/diretta-renderer.sock

# Select target #1
(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"select_target","target":"1"}'; sleep 3) \
| sudo socat -T 12 - UNIX-CONNECT:/tmp/diretta-renderer.sock

# Set URI, then play
(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"set_uri","path":"/path/to/test.wav"}'; sleep 2) \
| sudo socat -T 8 - UNIX-CONNECT:/tmp/diretta-renderer.sock

(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"play"}'; sleep 5) \
| sudo socat -T 10 - UNIX-CONNECT:/tmp/diretta-renderer.sock
```

## Build Variants

```bash
make ARCH_NAME=x64-linux-15v3    # x86-64 with AVX2 (most common)
make ARCH_NAME=x64-linux-15v4    # x86-64 with AVX-512
make ARCH_NAME=x64-linux-15zen4  # AMD Ryzen 7000+
make ARCH_NAME=aarch64-linux-15   # Raspberry Pi 4
make ARCH_NAME=aarch64-linux-15k16 # Raspberry Pi 5 (16KB pages)
make NOLOG=1                     # Production build (no SDK logging)
```

The official Diretta Host SDK is a proprietary external dependency and is not
included in this repository. Normal builds require the `DirettaHostSDK_149_8`
package and `ReleaseNo=149`; use the generated `bin/DirettaRenderer.build-info`
to verify the exact SDK archive and binary hashes.

## Documentation

| Document | Description |
|----------|-------------|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | System architecture and design decisions |
| [docs/IPC_PROTOCOL.md](docs/IPC_PROTOCOL.md) | Complete IPC protocol reference |
| [docs/GO_INTEGRATION.md](docs/GO_INTEGRATION.md) | Go client integration guide |
| [docs/CONFIGURATION.md](docs/CONFIGURATION.md) | All configuration options |
| [docs/INSTALLATION.md](docs/INSTALLATION.md) | Installation and systemd setup |
| [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) | Common issues and solutions |

## Version History

- **v3.0.4** — Add cancellable next-track preloading and confirmed asynchronous seek completion events for queue-driven integrations.
- **v3.0.3** — Add PCM output bit-depth negotiation modes, improve PCM/S24 diagnostics, fix local file stream classification, and align warmup bit depth with PCM mode.
- **v3.0.2** — Fix IPC playback lifecycle, add explicit `set_uri`/`queue_next`/`play_now`, restore CPU affinity configuration, and update socket playback integration docs.
- **v3.0.1** — Fix systemd install/uninstall scripts and service reliability.
- **v3.0.0** — Stripped UPnP/DLNA layer. Unix socket IPC interface. Runtime target selection via `select_target` command.
- **v2.1.x** — UPnP renderer with low-latency optimizations, AVX2 SIMD, lock-free ring buffer
