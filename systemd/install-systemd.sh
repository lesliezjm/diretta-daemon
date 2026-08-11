#!/bin/bash
# Diretta Host Daemon - Systemd Installation Script
#
# This script installs the daemon as a systemd service

set -e

INSTALL_DIR="/opt/diretta-renderer"
SERVICE_FILE="/etc/systemd/system/diretta-renderer.service"
CONFIG_FILE="/etc/default/diretta-renderer"
WRAPPER_SCRIPT="$INSTALL_DIR/start-renderer.sh"

echo "════════════════════════════════════════════════════════"
echo "  Diretta Host Daemon - Systemd Service Installation"
echo "════════════════════════════════════════════════════════"
echo ""

# Check if running as root
if [ "$EUID" -ne 0 ]; then
    echo "Please run as root (sudo ./install-systemd.sh)"
    exit 1
fi

# Detect script location and find binary
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
BINARY_PATH="$PROJECT_ROOT/bin/DirettaRenderer"
BUILD_INFO_PATH="$PROJECT_ROOT/bin/DirettaRenderer.build-info"

echo "Script location: $SCRIPT_DIR"
echo "Project root:    $PROJECT_ROOT"
echo "Looking for binary at: $BINARY_PATH"
echo "Looking for build info at: $BUILD_INFO_PATH"
echo ""

# Check if binary exists
if [ ! -f "$BINARY_PATH" ]; then
    echo "Binary not found at: $BINARY_PATH"
    echo ""
    echo "Please ensure you have built the daemon:"
    echo "  cd $PROJECT_ROOT"
    echo "  make"
    exit 1
fi

if [ ! -f "$BUILD_INFO_PATH" ]; then
    echo "Build info not found at: $BUILD_INFO_PATH"
    echo ""
    echo "Please rebuild the daemon with the pinned SDK149.8 baseline:"
    echo "  cd $PROJECT_ROOT"
    echo "  make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH=/path/to/DirettaHostSDK_149_8 NOLOG=1"
    exit 1
fi

echo "Binary found: $BINARY_PATH"
echo "Build info found: $BUILD_INFO_PATH"
echo ""

echo "1. Creating installation directory..."
mkdir -p "$INSTALL_DIR"

echo "2. Copying binary..."
cp "$BINARY_PATH" "$INSTALL_DIR/"
chmod +x "$INSTALL_DIR/DirettaRenderer"
echo "   Binary copied to $INSTALL_DIR/DirettaRenderer"

echo "3. Copying build provenance..."
cp "$BUILD_INFO_PATH" "$INSTALL_DIR/"
chmod 0644 "$INSTALL_DIR/DirettaRenderer.build-info"
echo "   Build info copied to $INSTALL_DIR/DirettaRenderer.build-info"

echo "4. Installing wrapper script..."
cp "$SCRIPT_DIR/start-renderer.sh" "$WRAPPER_SCRIPT"
chmod +x "$WRAPPER_SCRIPT"
echo "   Wrapper script installed: $WRAPPER_SCRIPT"

echo "5. Creating default configuration file..."
if [ ! -f "$CONFIG_FILE" ]; then
    cp "$SCRIPT_DIR/diretta-renderer.conf" "$CONFIG_FILE"
    echo "   Configuration file created: $CONFIG_FILE"
else
    echo "   Configuration file already exists, keeping current settings"
    MISSING_CPU_CONFIG=0
    grep -q "^#\?CPU_AUDIO=" "$CONFIG_FILE" || MISSING_CPU_CONFIG=1
    grep -q "^#\?CPU_OTHER=" "$CONFIG_FILE" || MISSING_CPU_CONFIG=1

    if [ "$MISSING_CPU_CONFIG" -eq 1 ]; then
        {
            echo ""
            echo "# CPU affinity (optional)"
            echo "# Leave empty to disable pinning."
            grep -q "^#\?CPU_AUDIO=" "$CONFIG_FILE" || echo "#CPU_AUDIO=\"\""
            grep -q "^#\?CPU_OTHER=" "$CONFIG_FILE" || echo "#CPU_OTHER=\"\""
        } >> "$CONFIG_FILE"
        echo "   Added missing CPU affinity settings to existing configuration"
    fi
fi

echo "6. Installing systemd service..."
cp "$SCRIPT_DIR/diretta-renderer.service" "$SERVICE_FILE"
echo "   Service file installed: $SERVICE_FILE"

echo "7. Reloading systemd daemon..."
systemctl daemon-reload

echo "8. Enabling service (start on boot)..."
systemctl enable diretta-renderer.service

echo ""
echo "════════════════════════════════════════════════════════"
echo "  Installation Complete!"
echo "════════════════════════════════════════════════════════"
echo ""
echo "Configuration file: $CONFIG_FILE"
echo "Service file:       $SERVICE_FILE"
echo "Wrapper script:     $WRAPPER_SCRIPT"
echo "Installation dir:   $INSTALL_DIR"
echo ""
echo "Next steps:"
echo ""
echo "  1. Edit configuration (optional):"
echo "     sudo nano $CONFIG_FILE"
echo ""
echo "  2. Start the service:"
echo "     sudo systemctl start diretta-renderer"
echo ""
echo "  3. Check status:"
echo "     sudo systemctl status diretta-renderer"
echo ""
echo "  4. View logs:"
echo "     sudo journalctl -u diretta-renderer -f"
echo ""
echo "  5. Test IPC:"
echo "     (printf '%s\n' '{\"cmd\":\"discover_targets\"}'; sleep 2) | sudo socat -T 5 - UNIX-CONNECT:/tmp/diretta-renderer.sock"
echo ""
echo "════════════════════════════════════════════════════════"
