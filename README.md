# BluetoothAudioInputLV2Plugin

Bluetooth A2DP Sink audio receiver daemon and real-time LV2 plugin for **PiPedal** on **Raspberry Pi 5**, connected via a lock-free POSIX shared memory ring buffer.

Play backing tracks from your phone over Bluetooth directly into your PiPedal pedalboard chain without interfering with PiPedal's exclusive ALSA access to your USB audio interface.

## Architecture

```
Phone (Bluetooth A2DP)
   │
   ▼
BlueZ + BlueALSA (bluealsa -S -p a2dp-sink)
   │  ALSA plug (pcm.btai_in: auto-converts S16_LE / 44.1 kHz -> 48 kHz float32 stereo)
   ▼
bt-audio-daemon (C++20)
   │  lock-free SPSC write_interleaved()
   ▼
POSIX Shared Memory (/dev/shm/bt_audio_input_shm, 0666)
   │  lock-free SPSC batch read + PI clock-drift compensation + fade-in/fade-out
   ▼
BluetoothAudioInput.lv2 (PiPedal: Stereo In + Stereo Out, BT Level control)
```

### Why BlueALSA instead of PipeWire / PulseAudio?
- **PiPedal** (`pipedald`) runs as a headless systemd service and takes exclusive direct ALSA access to your USB audio interface for minimal latency.
- **BlueALSA** also runs as a lightweight system daemon, requires no desktop session, and never touches your physical sound card.
- The ALSA configuration is installed as a dedicated drop-in at `/etc/alsa/conf.d/99-btai-bluealsa.conf` defining `pcm.btai_in`, and **never overrides** `pcm.!default`.

## Project Layout

- `common/include/btai/shm_protocol.hpp` — binary SHM header layout, cache-line alignment (`alignas(64)`), atomic counters, and monotonic heartbeat.
- `common/include/btai/shm_ring_buffer.hpp` — lock-free SPSC ring buffer over POSIX `shm_open`/`mmap` (shared between the daemon and LV2 plugin).
- `daemon/` — `bt-audio-daemon` producer with two backends:
  - `alsa` — captures from BlueALSA (`btai_in` / auto-discovery of active A2DP PCMs) with automatic reconnection on phone connect/disconnect and pause-safe polling.
  - `tone` — cross-platform stereo sine wave generator (works on macOS and Linux for testing without Bluetooth).
- `plugin/` — `BluetoothAudioInput.lv2` plugin for PiPedal (`lv2:GeneratorPlugin`, `In L / In R -> Out L / Out R`, `BT Level` control from `-INF` to `+12 dB`, built-in PI clock-drift compensation ±0.15%, and click-free 5 ms fade-in/fade-out).
- `tools/shm_monitor.cpp` — `btai-shm-monitor` CLI diagnostic tool to inspect SHM state (`--inspect`), monitor live RMS/Peak levels (`--drain`), or record audio from SHM to a 32-bit float WAV file (`--wav`).
- `deploy/` — automated Raspberry Pi 5 setup script, ALSA drop-in, systemd units, and Bluetooth visibility control scripts (`btai-lock`, `btai-pair`).
- `tests/` — unit tests for the lock-free SPSC ring buffer and the `BtAudioEngine` DSP engine (including long-duration clock-drift and cross-rate resampling simulations).

## Local Build & Test (macOS / Linux)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Test the `bt-audio-daemon` -> SHM -> `btai-shm-monitor` pipeline without Bluetooth using the built-in test tone:

```bash
# Terminal 1:
./build/daemon/bt-audio-daemon --source tone --tone-freq 440

# Terminal 2:
./build/tools/btai-shm-monitor --drain
```

## Deployment on Raspberry Pi 5 (Raspberry Pi OS Bookworm / Trixie)

Clone or copy the repository to your Raspberry Pi 5 and run:

```bash
chmod +x deploy/setup-pi5-bluetooth.sh
sudo ./deploy/setup-pi5-bluetooth.sh
```

The script installs BlueALSA and LV2 development dependencies, masks `bluealsa-aplay.service` so it does not compete for the A2DP stream, builds and tests the project, installs `bt-audio-daemon`, `btai-shm-monitor`, `btai-lock`, `btai-pair`, and `/usr/local/lib/lv2/BluetoothAudioInput.lv2`, enables open pairing (`bt-agent.service`) for easy initial setup, starts the systemd services, and restarts `pipedald`.

### Pairing & Security

Right after installation, Bluetooth is **open and discoverable** so you can immediately pair your phone. Once paired, lock it down so nearby devices cannot see or pair with your Raspberry Pi (already paired devices continue reconnecting automatically, including after reboot):

- **Lock Bluetooth visibility and pairing** (disables `bt-agent.service`, trusts paired devices, sets `discoverable off` / `pairable off`):
  ```bash
  sudo btai-lock
  ```
- **Temporarily open pairing for 60 seconds** (to add another phone, then auto-trust and auto-lock):
  ```bash
  sudo btai-pair        # 60 seconds (press Ctrl+C once paired to lock immediately)
  sudo btai-pair 120    # custom window (5..600 seconds)
  ```

### Quick Verification

1. Pair your phone to the Raspberry Pi via Bluetooth (and optionally run `sudo btai-lock` once paired).
2. Start playing audio on your phone.
3. Optionally verify the SHM stream from the terminal:

```bash
# Inspect buffer state without consuming audio:
btai-shm-monitor --inspect

# Drain audio in real time and display L/R RMS and peak meters:
btai-shm-monitor --drain

# Record 5 seconds from SHM to a WAV file to check audio quality:
btai-shm-monitor --wav /tmp/bt_test.wav --seconds 5
```

## Using in PiPedal

1. Open the PiPedal web UI and add **Bluetooth Audio Input** (under **Generators**, brand **BT Audio**) to your pedalboard (for example, at the end of your signal chain).
2. Your guitar signal passes through cleanly at unity gain (`1:1`), while Bluetooth audio is mixed on top using the **BT Level** knob (`-INF` to `+12 dB`).
