# keysound

A minimal, low-latency keystroke sound player for Linux.

`keysound` automatically detects your keyboards, reads raw keyboard events directly from `/dev/input/eventN` (`evdev`, independent of X11 or Wayland), and plays a preloaded WAV clip through a persistent, non-blocking ALSA PCM handle. Because the audio file sits in RAM and the audio stream stays open, there is no per-keypress process spawn or decoding overhead. Pressing a new key immediately cuts off any in-flight sound and restarts it from the top.

---

## Features

- **Hybrid keyboard discovery:** Pre-filters devices via `sysfs` (`/sys/class/input/event*`) and verifies keyboard capabilities with `ioctl(EVIOCGBIT)`, falling back to a wider direct `/dev/input/event*` scan on prompt (or automatically with `--full-scan`).
- **External-first priority:** Prioritizes external keyboards (USB, Bluetooth) over internal laptop keyboards (`i8042`, `I2C`, host).
- **Hotplug & auto-switch:** Watches `/dev/input` via `inotify`. Unplugging an external keyboard automatically switches playback to your internal keyboard; plugging an external keyboard back in switches back to it.
- **Flexible CLI overrides:** Listen to all keyboards at once (`--all`), disable hotplug auto-switching (`--no-auto-switch`), target a specific device (`--device`), or inspect detected keyboards (`--list`).

---

## Requirements

- **OS:** Linux with `evdev` (`/dev/input/event*`), `sysfs` (`/sys/class/input`), `inotify`, and ALSA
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

## Build & Install

Using `make`:

```bash
make
```

Or directly with `gcc`:

```bash
gcc -O2 -o keysound keysound.c -lasound
```

Optional system-wide install (installs `keysound` to `/usr/local/bin` and `click.wav` to `/usr/local/share/keysound/click.wav`; override `PREFIX` if needed, e.g. `PREFIX=~/.local`):

```bash
sudo make install
# To remove:
sudo make uninstall
```

---

## Usage

```bash
./keysound [options] <sound.wav> [pcm-device]
./keysound [options] </dev/input/eventN> <sound.wav> [pcm-device]
./keysound --list [--full-scan]
```

### Options

| Flag | Description |
|------|-------------|
| `-d, --device <path>` | Listen only to a specific input device (disables auto-detection and hotplug switching) |
| `-a, --all` | Listen to all detected keyboards simultaneously (external + internal) |
| `-S, --no-auto-switch` | Do not auto-switch between external and internal keyboards on plug/unplug |
| `-f, --full-scan` | Automatically fall back to direct `/dev/input/event*` scan if `sysfs` finds nothing (skip prompt) |
| `-l, --list` | Print detected keyboards with priority tier and bus type, then exit |
| `-h, --help` | Show help message |

Press `Ctrl+C` to stop.

---

## Step-by-Step Setup

### 1. Choose or Prepare an Uncompressed PCM WAV File

A ready-to-use sample clip is bundled at `example-sound/click.wav`.

If you want to use your own sound, `keysound` only accepts uncompressed PCM WAV files (`WAVE_FORMAT_PCM`, format code `1`, at `8`/`16`/`24`/`32`-bit). Convert `.mp3`, `.ogg`, or non-PCM/extensible `.wav` files (such as `WAVE_FORMAT_EXTENSIBLE` 24/32-bit files) with `ffmpeg`:

```bash
ffmpeg -i custom.mp3 -ar 48000 -ac 2 -sample_fmt s16 custom.wav
```

If you already have an uncompressed PCM `.wav` file, you can pass it directly without `ffmpeg`.

### 2. Grant Input Device Permissions

Reading `/dev/input/event*` requires membership in the `input` group (or root privileges):

```bash
sudo usermod -aG input "$USER"
```

**Log out and log back in** (or reboot) for the new group membership to take effect, then verify with `groups`.

> **Why `input` group over `sudo`?** Running `./keysound` as your normal user preserves access to your user audio session (PipeWire/PulseAudio) when using `"default"`. Running with `sudo` works for quick tests, but `"default"` ALSA output may fail or bypass your desktop audio server when run as root.

### 3. Run It

In most setups, just pass a WAV file—`keysound` automatically picks your external keyboard (if connected) or falls back to your internal keyboard:

```bash
./keysound example-sound/click.wav
```

If `sysfs` does not find a keyboard, `keysound` will ask whether to perform a wider direct scan of `/dev/input/event*` (pass `--full-scan` to skip the prompt).

#### Common Examples

- **List detected keyboards:**
  ```bash
  ./keysound --list
  ```
- **Listen to both laptop and external keyboards at the same time:**
  ```bash
  ./keysound --all example-sound/click.wav
  ```
- **Target one specific device manually:**
  ```bash
  ./keysound --device /dev/input/eventN example-sound/click.wav
  # or positional syntax:
  ./keysound /dev/input/eventN example-sound/click.wav
  ```
- **Keep external-only behavior without falling back to the internal keyboard on disconnect:**
  ```bash
  ./keysound --no-auto-switch example-sound/click.wav
  ```

#### Optional: Lower-Latency ALSA Device

List ALSA PCM names (`aplay -L`) or hardware card/device numbers (`aplay -l`):

```bash
aplay -L
aplay -l
```

Pass a specific device as the final argument—for example `hw:0,0` (direct hardware access for minimum latency, with exclusive access to the card) or `plughw:0,0` (allows ALSA to convert sample rate/format if the hardware doesn't natively match your WAV):

```bash
./keysound example-sound/click.wav hw:0,0
```

---

## Tuning & Troubleshooting

- **Crackling or underruns:** `keysound.c` uses `period_size = 128` and `buffer_size = 4096`. Raise those values in `keysound.c` and rebuild if your audio device struggles with small buffers.
- **`No accessible keyboards found (permission denied)`:** Make sure your user is in the `input` group (and you logged out/in after `usermod`), or test with `sudo`.
- **`Only uncompressed PCM WAV is supported` / `Failed to set ALSA hw params`:** Re-encode the audio file with the `ffmpeg` command shown in Step 1, or use `"default"` / `plughw:X,Y` instead of raw `hw:X,Y`.
- **No sound when running with `sudo`:** Desktop audio servers (PipeWire / PulseAudio) usually run under your user account, not root. Use the `input` group instead of `sudo`, or target an explicit hardware ALSA device (`hw:X,Y`).
- **Remappers (`keyd`, `kanata`, `xremap`):** Input remappers often grab the physical keyboard (`EVIOCGRAB`) and emit events from a virtual `uinput` keyboard (`BUS_VIRTUAL`). Use `--all` or `--device /dev/input/eventN` if events are only emitted on the virtual node.

---

## Known Limitations

- **Uncompressed PCM WAV only:** Other formats (MP3, OGG, float WAV, or `WAVE_FORMAT_EXTENSIBLE`) must be converted first.
- **Audio feedback triggers on all `EV_KEY` key-down events (`value == 1`)** on the active keyboard(s) (key-up and key-repeat are ignored). `keysound` does not store, log, or transmit keystrokes.

---

## License

MIT — see [LICENSE](LICENSE).
