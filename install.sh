#!/usr/bin/env bash
# Install the touch kiosk for the current desktop user on Raspberry Pi OS (labwc).
#   ./install.sh            install deps, launcher and autostart
#   ./install.sh --remove   remove launcher and autostart entry (keeps packages)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$HERE/kiosk.py"
LAUNCHER_DIR="$HOME/.local/share/applications"
LAUNCHER="$LAUNCHER_DIR/rpi-touch-kiosk.desktop"
AUTOSTART="$HOME/.config/labwc/autostart"
MARK="# rpi-touch-kiosk"

if [[ "${1:-}" == "--remove" ]]; then
    rm -f "$LAUNCHER"
    if [[ -f "$AUTOSTART" ]]; then
        sed -i "/$MARK/,+1d" "$AUTOSTART"
    fi
    echo "Removed launcher and autostart entry."
    exit 0
fi

echo "Installing packages..."
sudo apt-get install -y python3-gi python3-gi-cairo gir1.2-gtk-4.0 gir1.2-adw-1 python3-psutil

chmod +x "$APP"

mkdir -p "$LAUNCHER_DIR"
sed "s|@APP@|$APP|g" "$HERE/rpi-touch-kiosk.desktop" > "$LAUNCHER"
update-desktop-database "$LAUNCHER_DIR" 2>/dev/null || true
echo "Launcher: $LAUNCHER"

mkdir -p "$(dirname "$AUTOSTART")"
touch "$AUTOSTART"
if ! grep -qF "$MARK" "$AUTOSTART"; then
    printf '%s\n%s &\n' "$MARK" "$APP" >> "$AUTOSTART"
    echo "Added to $AUTOSTART"
else
    echo "Autostart entry already present."
fi

echo "Done. Log out and back in, or run: $APP"
