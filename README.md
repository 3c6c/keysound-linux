# keysound

A minimal, low-latency keystroke sound player for Linux.

`keysound` reads raw keyboard events directly from `/dev/input/eventN` (`evdev`, independent of X11 or Wayland) and plays a preloaded WAV clip through a persistent, non-blocking ALSA PCM handle. Because the audio file sits in RAM and the audio stream stays open, there is no per-keypress process spawn or decoding overhead. Pressing a new key immediately cuts off any in-flight sound and restarts it from the top.

---

## Requirements

- **OS:** Linux with `evdev` (`/dev/input/event*`) and ALSA
- **Build tools:** `gcc` (or any C compiler), `make` (optional), and ALSA development headers (`libasound`)
- **Optional runtime tools:** `ffmpeg` (to convert MP3/OGG/other audio into uncompressed PCM `.wav`) and `alsa-utils` (for `aplay -L` / `aplay -l`)

### Install Dependencies

- **Debian / Ubuntu:**
  ```bash
  sudo apt update && sudo apt install -y build-essential libasound2-dev
  # Optional helpers:
  sudo apt install -y ffmpeg alsa-utils
  ```
- **Fedora / RHEL:**
  ```bash
  sudo dnf install -y gcc make alsa-lib-devel
  # Optional helpers:
  sudo dnf install -y ffmpeg alsa-utils
  ```
- **Arch Linux:**
  ```bash
  sudo pacman -S --needed base-devel alsa-lib
  # Optional helpers:
  sudo pacman -S --needed ffmpeg alsa-utils
  ```

---

## Build

Using `make`:

```bash
make
```

Or directly with `gcc`:

```bash
gcc -O2 -o keysound keysound.c -lasound
```

---

## Usage

```bash
./keysound /dev/input/eventN sound.wav [pcm-device]
```

- `/dev/input/eventN` — Path to your keyboard's raw `evdev` device node.
- `sound.wav` — Uncompressed PCM WAV file (`8`, `16`, `24`, or `32`-bit).
- `pcm-device` *(optional)* — ALSA playback device name. Defaults to `"default"`.

Press `Ctrl+C` to stop.

---

## Step-by-Step Setup

### 1. Prepare an Uncompressed PCM WAV File

No audio file is bundled with the repository, so provide your own sound clip.

`keysound` only accepts uncompressed PCM WAV files (`WAVE_FORMAT_PCM`, format code `1`, at `8`/`16`/`24`/`32`-bit). If you have an `.mp3`, `.ogg`, or a WAV written in another format (such as `WAVE_FORMAT_EXTENSIBLE` for some 24/32-bit files), convert it to 16-bit PCM WAV with `ffmpeg`:

```bash
ffmpeg -i click.mp3 -ar 48000 -ac 2 -sample_fmt s16 click.wav
```

If you already have an uncompressed PCM `.wav` file, you can use it directly without `ffmpeg`.

### 2. Find Your Keyboard Device (`/dev/input/eventN`)

> **Note:** Dynamic keyboard auto-detection is not implemented yet, so you currently need to pass the device path manually.

List keyboard symlinks under `/dev/input/by-id` or `/dev/input/by-path`:

```bash
ls -l /dev/input/by-id/*kbd* /dev/input/by-path/*kbd* 2>/dev/null
```

For example, if you see:

```text
lrwxrwxrwx 1 root root 9 ... /dev/input/by-id/usb-Example_Keyboard-event-kbd -> ../event5
```

then your device is `/dev/input/event5` (you can also pass the `/dev/input/by-id/...-kbd` symlink directly).

If nothing appears under `by-id`/`by-path` (e.g., some Bluetooth or laptop keyboards), inspect `/proc/bus/input/devices`:

```bash
grep -E 'Name=|Handlers=' /proc/bus/input/devices
```

Find your keyboard's `Name=` entry (some keyboards register multiple devices, such as main keys vs. media keys) and look for `kbd` and `eventN` on its `Handlers=` line (for example, `Handlers=sysrq kbd event5`).

### 3. Grant Input Device Permissions

Reading `/dev/input/eventN` requires membership in the `input` group (or root privileges):

```bash
sudo usermod -aG input "$USER"
```

**Log out and log back in** (or reboot) for the new group membership to take effect, then verify with `groups`.

> **Why `input` group over `sudo`?** Running `./keysound` as your normal user preserves access to your user audio session (PipeWire/PulseAudio) when using `"default"`. Running with `sudo` works for quick tests, but `"default"` ALSA output may fail or bypass your desktop audio server when run as root.

### 4. Run It

Replace `/dev/input/eventN` with the device you found in Step 2:

```bash
./keysound /dev/input/eventN click.wav
```

#### Optional: Lower-Latency ALSA Device

List ALSA PCM names (`aplay -L`) or hardware card/device numbers (`aplay -l`):

```bash
aplay -L
aplay -l
```

Pass a specific device as the third argument—for example `hw:0,0` (direct hardware access for minimum latency, with exclusive access to the card) or `plughw:0,0` (allows ALSA to convert sample rate/format if the hardware doesn't natively match your WAV):

```bash
./keysound /dev/input/eventN click.wav hw:0,0
```

---

## Tuning & Troubleshooting

- **Crackling or underruns:** `keysound.c` uses `period_size = 128` and `buffer_size = 4096`. Raise those values in `keysound.c` and rebuild if your audio device struggles with small buffers.
- **`open('/dev/input/eventN') failed: Permission denied`:** Make sure your user is in the `input` group (and you logged out/in after `usermod`), or test with `sudo`.
- **`Only uncompressed PCM WAV is supported` / `Failed to set ALSA hw params`:** Re-encode the audio file with the `ffmpeg` command shown in Step 1, or use `"default"` / `plughw:X,Y` instead of raw `hw:X,Y`.
- **No sound when running with `sudo`:** Desktop audio servers (PipeWire / PulseAudio) usually run under your user account, not root. Use the `input` group instead of `sudo`, or target an explicit hardware ALSA device (`hw:X,Y`).
- **Exits when keyboard unplugs / sleeps:** Dynamic device detection and hotplug recovery are not implemented yet, so `keysound` stops if the device disconnects. Restart it after reconnecting.

---

## Known Limitations

- **No dynamic device detection yet:** Requires manually specifying `/dev/input/eventN`.
- **Single input device:** Monitors one `eventN` node at a time.
- **Uncompressed PCM WAV only:** Other formats (MP3, OGG, float WAV, or `WAVE_FORMAT_EXTENSIBLE`) must be converted first.
- **Audio feedback triggers on all `EV_KEY` key-down events (`value == 1`)** on the selected device (key-up and key-repeat are ignored). `keysound` does not store, log, or transmit keystrokes.
