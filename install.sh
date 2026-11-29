#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

if [ ! -x "./keysound" ]; then
    if [ -f "./keysound.c" ] && command -v make >/dev/null 2>&1; then
        echo "Building keysound..."
        make
    else
        echo "Error: prebuilt ./keysound binary not found and cannot build from source." >&2
        exit 1
    fi
fi

echo "Installing keysound to /usr/local/bin and sounds to /usr/local/share/keysound..."
sudo install -Dm755 ./keysound /usr/local/bin/keysound
sudo install -d /usr/local/share/keysound
sudo install -m644 ./example-sound/*.wav /usr/local/share/keysound/

NEED_RELOGIN=0
if ! id -nG "$USER" | grep -qw input; then
    echo "Adding $USER to the 'input' group so keysound can read keyboard events without sudo..."
    sudo usermod -aG input "$USER"
    NEED_RELOGIN=1
fi

echo ""
echo "Done! keysound is installed."
if [ "$NEED_RELOGIN" -eq 1 ]; then
    echo "IMPORTANT: Log out and log back in (or reboot) once so the 'input' permission applies."
fi
echo "Run it with:"
echo "  keysound /usr/local/share/keysound/click.wav"
