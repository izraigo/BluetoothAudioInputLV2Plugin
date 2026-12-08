# BluetoothAudioInputLV2Plugin

Приём Bluetooth-аудио (A2DP Sink) на Raspberry Pi 5 в lock-free кольцевой буфер в общей памяти (POSIX SHM) для последующего чтения из LV2-плагина в **PiPedal**.

## Архитектура

```
Phone (Bluetooth A2DP)
   │
   ▼
BlueZ + BlueALSA (bluealsa -S -p a2dp-sink)
   │  ALSA plug (pcm.btai_in: авто-конвертация S16_LE / 44.1 kHz -> 48 kHz float32 stereo)
   ▼
bt-audio-daemon (C++20)
   │  lock-free SPSC write_interleaved()
   ▼
POSIX Shared Memory (/dev/shm/bt_audio_input_shm, 0666)
   │  lock-free SPSC batch read + PI-компенсация дрифта + fade-in/fade-out
   ▼
BluetoothAudioInput.lv2 (PiPedal: Stereo In + Stereo Out, ручка BT Level)
```

### Почему BlueALSA, а не PipeWire/PulseAudio?
- **PiPedal** (`pipedald`) работает как headless systemd-сервис и монопольно захватывает USB-аудиокарту через ALSA для минимальной задержки.
- **BlueALSA** тоже работает как системный демон, не требует графической сессии и вообще не трогает физическую звуковую карту.
- ALSA-конфиг устанавливается как отдельный drop-in `/etc/alsa/conf.d/99-btai-bluealsa.conf` с именованным устройством `btai_in` и **не переопределяет** `pcm.!default`.

## Структура проекта

- `common/include/btai/shm_protocol.hpp` — бинарный формат заголовка SHM, cache-line выравнивание (`alignas(64)`), атомарные счётчики и heartbeat.
- `common/include/btai/shm_ring_buffer.hpp` — lock-free SPSC кольцевой буфер поверх POSIX `shm_open`/`mmap` (общий для демона и будущего LV2-плагина).
- `daemon/` — демон `bt-audio-daemon` с бэкендами:
  - `alsa` — захват из BlueALSA (`btai_in` / автопоиск A2DP PCM) с автопереподключением при подключении/отключении телефона и таймаутом ожидания на паузе.
  - `tone` — кроссплатформенный генератор стерео-синуса (работает на macOS и Linux для отладки без Bluetooth).
- `plugin/` — LV2-плагин `BluetoothAudioInput.lv2` для PiPedal (`lv2:GeneratorPlugin`, `In L / In R -> Out L / Out R`, ручка `BT Level` от `-INF` до `+12 dB`, встроенная PI-компенсация дрифта часов ±0.15% и плавный fade-in/fade-out 5 мс).
- `tools/shm_monitor.cpp` — утилита `btai-shm-monitor` для проверки статуса буфера (`--inspect`), реального чтения с RMS/Peak-индикаторами (`--drain`) и записи потока из SHM в WAV (`--wav`).
- `deploy/` — готовый скрипт и systemd-юниты для Raspberry Pi 5.
- `tests/` — модульные тесты SPSC ring buffer и DSP-движка `BtAudioEngine`.

## Локальная сборка и тест (macOS / Linux)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Проверка связки `bt-audio-daemon` -> SHM -> `btai-shm-monitor` (без Bluetooth, на тестовом тоне):

```bash
# Терминал 1:
./build/daemon/bt-audio-daemon --source tone --tone-freq 440

# Терминал 2:
./build/tools/btai-shm-monitor --drain
```

## Развёртывание на Raspberry Pi 5 (Raspberry Pi OS Bookworm / Trixie)

Скопируйте репозиторий на Pi 5 и запустите:

```bash
chmod +x deploy/setup-pi5-bluetooth.sh
sudo ./deploy/setup-pi5-bluetooth.sh
```

После этого:
1. Подключите телефон к Raspberry Pi по Bluetooth (агент `bt-agent.service` принимает спаривание без экрана и PIN-кода).
2. Включите музыку на телефоне.
3. Проверьте приём аудио в SHM:

```bash
# Посмотреть статус буфера (без вычитывания):
btai-shm-monitor --inspect

# Вычитывать поток в реальном времени и видеть уровень сигнала L/R:
btai-shm-monitor --drain

# Записать 5 секунд из SHM в WAV для проверки качества звука:
btai-shm-monitor --wav /tmp/bt_test.wav --seconds 5
```

## Использование в PiPedal

После установки скрипт помещает бандл в `/usr/local/lib/lv2/BluetoothAudioInput.lv2` и перезапускает `pipedald`.

1. В веб-интерфейсе PiPedal добавьте плагин **Bluetooth Audio Input** (раздел **Generators**, как у *TooB File Player*) в конец цепи педалборда.
2. Гитарный сигнал проходит сквозь плагин `1:1`, а звук с Bluetooth подмешивается поверх регулятором **BT Level** (`-INF` .. `+12 dB`).
