# keysound

Press key. Hear sound. Instantly.

A tiny, zero-bloat keystroke sound player for Linux. Works everywhere (X11, Wayland, TTY) with practically zero delay.

- **Auto-detects your keyboard** — no hunting for `/dev/input/event...` files.
- **USB/Bluetooth first** — automatically uses your external keyboard if plugged in, and falls back to your laptop keyboard if you unplug it.
- **Cuts off cleanly** — fast typing never queues up into a messy echo; every new key restarts the click right away.

---

## Demo

[![keysound demo — click to watch with sound](assets/demo-preview.png)](assets/demo.mp4)

*Click the image above to play the demo video with sound ([assets/demo.mp4](assets/demo.mp4)).*

---

## Quick Start

### Option A: Download Prebuilt (No compiling needed)

Grab the latest package from the [Releases page](https://github.com/3c6c/keysound-linux/releases):

- **Ubuntu / Debian / Mint / Pop!_OS (`.deb`):**
  ```bash
  sudo apt install ./keysound_*.deb
  sudo usermod -aG input "$USER"
  ```
  Log out and back in once, then run:
  ```bash
  keysound /usr/share/keysound/click.wav
  ```

- **Any Linux distro (`.tar.gz`):**
  Extract the archive, then run the included installer:
  ```bash
  tar -xzf keysound-linux-*.tar.gz
  ./install.sh
  ```
  Log out and back in once if prompted, then run:
  ```bash
  keysound /usr/local/share/keysound/click.wav
  ```

---

### Option B: Build From Source (3 Steps)

#### 1. Install build tools & ALSA (one-time)

Pick your Linux distro:

- **Ubuntu / Debian / Mint / Pop!_OS:**
  ```bash
  sudo apt update && sudo apt install -y build-essential libasound2-dev
  ```
- **Fedora:**
  ```bash
  sudo dnf install -y gcc make alsa-lib-devel
  ```
- **Arch / EndeavourOS / Manjaro:**
  ```bash
  sudo pacman -S --needed base-devel alsa-lib
  ```

#### 2. Allow reading keyboard input (one-time)

Run this so `keysound` can listen to your keyboard without needing `sudo`:

```bash
sudo usermod -aG input "$USER"
```

> **IMPORTANT:** **Log out and log back in** (or reboot) right now! Linux won't apply this permission until you re-login.
> *(Why not just use `sudo`? Desktop sound on PipeWire/PulseAudio runs under your user account, so running with `sudo` often gives you no audio.)*

#### 3. Build & Run

```bash
make
./keysound example-sound/click.wav
```

Start typing—you should hear clicks immediately. Press `Ctrl+C` when you want to stop.

---

## Use Your Own Sound

Got an `.mp3`, `.ogg`, or a `.wav` that throws an error? `keysound` expects a plain uncompressed PCM `.wav` file.

Convert any audio file with `ffmpeg`:

```bash
ffmpeg -i mysound.mp3 -ar 48000 -ac 2 -sample_fmt s16 mysound.wav
./keysound mysound.wav
```

*(If you don't have `ffmpeg` yet, install the `ffmpeg` package from your distro.)*

---

## Useful Flags (Optional)

| Command | What it does |
|---------|--------------|
| `./keysound example-sound/click.wav` | Default: picks external keyboard first, switches to laptop keyboard if unplugged |
| `./keysound --all example-sound/click.wav` | Listen to **all** keyboards at once (laptop + USB + Bluetooth) |
| `./keysound --no-auto-switch example-sound/click.wav` | Don't switch keyboards when you plug/unplug |
| `./keysound --full-scan example-sound/click.wav` | Force a deeper scan if normal auto-detect misses your keyboard |
| `./keysound --device /dev/input/eventN example-sound/click.wav` | Force one specific keyboard device |
| `./keysound --list` | Show which keyboards `keysound` found |
| `./keysound --help` | Show all flags |

---

## Install System-Wide (Optional)

Want to run `keysound` from anywhere without `./`?

```bash
sudo make install
keysound /usr/local/share/keysound/click.wav
```

To remove it later:

```bash
sudo make uninstall
```

---

## Troubleshooting

- **"Permission denied" / "No accessible keyboards found":**
  Did you run `sudo usermod -aG input "$USER"` **and** log out and log back in? Check by running `groups`—you should see `input` in the list.
- **"Only uncompressed PCM WAV is supported":**
  Run the `ffmpeg` command in [Use Your Own Sound](#use-your-own-sound) to convert your file.
- **No sound when using `sudo`:**
  Don't run with `sudo`; use the `input` group step above instead so `keysound` can talk to your user sound server.
- **Crackling sound or weird audio device:**
  Run `aplay -l` (from `alsa-utils`) to see your sound card numbers, then try passing a device at the end:
  ```bash
  ./keysound example-sound/click.wav plughw:0,0
  ```
  Or raise `period_size` (128) / `buffer_size` (4096) in `keysound.c` and run `make` again.
- **Using `keyd`, `kanata`, or `xremap`?**
  Those tools hijack your real keyboard and make a virtual one. Run with `--all` or target the virtual device with `--device`.

---

## Privacy, Docs & License

- **Zero keylogging:** `keysound` never reads which letter you typed, never saves anything, and never touches the network. It only checks "a key was pressed → play sound".
- **For developers:** See [docs/architecture.md](docs/architecture.md) for how `evdev` + `sysfs` + `inotify` + ALSA internals and design decisions work.
- **License:** MIT — see [LICENSE](LICENSE).
