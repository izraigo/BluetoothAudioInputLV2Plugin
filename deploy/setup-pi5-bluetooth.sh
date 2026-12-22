#!/usr/bin/env bash
set -euo pipefail

# Setup script for Raspberry Pi 5 (Raspberry Pi OS Bookworm/Trixie) running PiPedal.
# Installs and configures BlueALSA (A2DP Sink) + builds/installs bt-audio-daemon.
# Does NOT touch PiPedal's USB audio card or ALSA default device.

if [[ $EUID -ne 0 ]]; then
    echo "Please run as root: sudo $0"
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

echo "=== [1/6] Checking for conflicting PipeWire/PulseAudio Bluetooth modules ==="
if dpkg -l 2>/dev/null | grep -qE '^ii\s+(libspa-0\.2-bluetooth|pulseaudio-module-bluetooth)\b'; then
    echo "WARNING: libspa-0.2-bluetooth or pulseaudio-module-bluetooth is installed."
    echo "BlueALSA and PipeWire/PulseAudio cannot claim BlueZ A2DP Sink simultaneously."
    echo "On a headless PiPedal Pi 5, remove them with:"
    echo "  sudo apt remove libspa-0.2-bluetooth pulseaudio-module-bluetooth"
    echo "Continuing setup..."
fi

echo "=== [2/6] Installing BlueALSA, LV2, and build dependencies ==="
apt-get update
apt-get install -y \
    bluez \
    bluez-tools \
    bluez-alsa-utils \
    libasound2-plugin-bluez \
    libasound2-dev \
    libsystemd-dev \
    lv2-dev \
    pkg-config \
    cmake \
    build-essential

echo "=== [3/6] Configuring BlueALSA as A2DP Sink ==="
BLUEALSA_BIN="$(command -v bluealsad || command -v bluealsa || true)"
if [[ -z "${BLUEALSA_BIN}" ]]; then
    echo "ERROR: neither bluealsad nor bluealsa binary was found after installing bluez-alsa-utils."
    exit 1
fi
echo "Using BlueALSA daemon binary: ${BLUEALSA_BIN}"

mkdir -p /etc/systemd/system/bluealsa.service.d
cat <<EOF > /etc/systemd/system/bluealsa.service.d/override.conf
[Service]
ExecStart=
ExecStart=${BLUEALSA_BIN} -S -p a2dp-sink
EOF

# Stop, disable, and mask bluealsa-aplay so it never claims the BlueALSA A2DP PCM
# away from bt-audio-daemon or touches PiPedal's ALSA audio device.
systemctl disable --now bluealsa-aplay.service 2>/dev/null || true
systemctl mask bluealsa-aplay.service 2>/dev/null || true

echo "=== [4/6] Configuring ALSA drop-in (/etc/alsa/conf.d/99-btai-bluealsa.conf) ==="
mkdir -p /etc/alsa/conf.d
cp "${SCRIPT_DIR}/99-btai-bluealsa.conf" /etc/alsa/conf.d/99-btai-bluealsa.conf

echo "=== [5/6] Configuring Bluetooth controller defaults ==="
if [[ -f /etc/bluetooth/main.conf ]]; then
    cp -n /etc/bluetooth/main.conf /etc/bluetooth/main.conf.bak || true
fi
python3 - <<'PYEOF'
from pathlib import Path
import re

conf_path = Path("/etc/bluetooth/main.conf")
text = conf_path.read_text() if conf_path.exists() else "[General]\n[Policy]\n"

def set_key(content: str, section: str, key: str, value: str) -> str:
    sec_re = re.compile(rf"(?ms)^\[{re.escape(section)}\]\n(.*?)(?=^\[|\Z)")
    m = sec_re.search(content)
    if not m:
        return content.rstrip() + f"\n\n[{section}]\n{key} = {value}\n"
    body = m.group(1)
    key_re = re.compile(rf"(?m)^#?\s*{re.escape(key)}\s*=.*$")
    if key_re.search(body):
        new_body = key_re.sub(f"{key} = {value}", body, count=1)
    else:
        new_body = body.rstrip() + f"\n{key} = {value}\n"
    return content[:m.start(1)] + new_body + content[m.end(1):]

# 0x200414 = Audio Service + Rendering + Loudspeaker (so phones recognize Pi as A2DP speaker)
text = set_key(text, "General", "Class", "0x200414")
text = set_key(text, "General", "DiscoverableTimeout", "0")
text = set_key(text, "General", "PairableTimeout", "0")
text = set_key(text, "Policy", "AutoEnable", "true")
conf_path.write_text(text)
PYEOF

echo "=== [6/6] Building and installing bt-audio-daemon, LV2 plugin & systemd units ==="
BUILD_DIR="${REPO_ROOT}/build"
cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
cmake --build "${BUILD_DIR}" -j"$(nproc)"
ctest --test-dir "${BUILD_DIR}" --output-on-failure
cmake --install "${BUILD_DIR}" --prefix /usr/local

cp "${SCRIPT_DIR}/bt-audio-daemon.service" /etc/systemd/system/bt-audio-daemon.service
cp "${SCRIPT_DIR}/bt-agent.service" /etc/systemd/system/bt-agent.service
install -m 0755 "${SCRIPT_DIR}/btai-pair" /usr/local/bin/btai-pair
install -m 0755 "${SCRIPT_DIR}/btai-lock" /usr/local/bin/btai-lock

systemctl daemon-reload
systemctl enable --now bluetooth.service
systemctl enable --now bluealsa.service
systemctl restart bluealsa.service
systemctl enable --now bt-agent.service
systemctl restart bt-agent.service
systemctl enable --now bt-audio-daemon.service
systemctl restart bt-audio-daemon.service

# Restart PiPedal if installed so it rescans /usr/local/lib/lv2/BluetoothAudioInput.lv2
if systemctl is-active --quiet pipedald.service; then
    echo "Restarting pipedald.service to scan BluetoothAudioInput.lv2..."
    systemctl restart pipedald.service
fi

echo ""
echo "Setup complete!"
echo "Installed LV2 bundle: /usr/local/lib/lv2/BluetoothAudioInput.lv2"
echo "Check service status:"
echo "  systemctl status bluealsa bt-audio-daemon bt-agent pipedald"
echo ""
echo "Bluetooth is currently OPEN for initial pairing."
echo "Once your phone is paired, lock visibility/pairing permanently with:"
echo "  sudo btai-lock"
echo "Later, to pair another device for 60 seconds (auto-locks afterward):"
echo "  sudo btai-pair"
echo "In PiPedal UI, add 'Bluetooth Audio Input' (under Generators) to your pedalboard."
