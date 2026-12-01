#!/usr/bin/env bash
# Build and install the native touch kiosk for the current desktop user on
# Raspberry Pi OS (labwc).
#   ./install.sh            install build deps, build, install launcher + autostart
#   ./install.sh --remove   remove binary, launcher and autostart entry
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_DIR="$HOME/.local/bin"
BIN="$BIN_DIR/rpi-kiosk"
LAUNCHER_DIR="$HOME/.local/share/applications"
LAUNCHER="$LAUNCHER_DIR/rpi-touch-kiosk.desktop"
AUTOSTART="$HOME/.config/labwc/autostart"
MARK="# rpi-touch-kiosk"

if [[ "${1:-}" == "--remove" ]]; then
    rm -f "$LAUNCHER" "$BIN" "$BIN_DIR/hailo_stats"
    if [[ -f "$AUTOSTART" ]]; then
        sed -i "/$MARK/,+1d" "$AUTOSTART"
    fi
    echo "Removed binary, launcher and autostart entry."
    exit 0
fi

echo "Installing build dependencies..."
sudo apt-get install -y build-essential cmake pkg-config libgtk-4-dev libadwaita-1-dev

echo "Building..."
cmake -S "$HERE" -B "$HERE/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$HERE/build" -j"$(nproc)"

mkdir -p "$BIN_DIR"
install -m 755 "$HERE/build/rpi-kiosk" "$BIN"
if [[ -x "$HERE/build/hailo_stats" ]]; then
    install -m 755 "$HERE/build/hailo_stats" "$BIN_DIR/hailo_stats"
fi
echo "Binary: $BIN"

mkdir -p "$LAUNCHER_DIR"
sed "s|@APP@|$BIN|g" "$HERE/rpi-touch-kiosk.desktop" > "$LAUNCHER"
update-desktop-database "$LAUNCHER_DIR" 2>/dev/null || true
echo "Launcher: $LAUNCHER"

mkdir -p "$(dirname "$AUTOSTART")"
touch "$AUTOSTART"
if grep -qF "$MARK" "$AUTOSTART"; then
    sed -i "/$MARK/,+1d" "$AUTOSTART"
fi
printf '%s\n%s &\n' "$MARK" "$BIN" >> "$AUTOSTART"
echo "Autostart: $AUTOSTART"

echo "Done. Log out and back in, or run: $BIN"
