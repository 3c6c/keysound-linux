# Architecture & Design Decisions

This document explains how `keysound` works internally, why specific Linux kernel interfaces were chosen, and the trade-offs behind dynamic keyboard detection and hotplug switching.

---

## 1. High-Level Pipeline

`keysound` runs as a single-threaded, single-process `poll()` loop in [keysound.c](../keysound.c) with zero runtime dependencies outside `libc`, Linux kernel `evdev`/`sysfs`/`inotify`, and ALSA (`libasound`).

```text
  /dev/input (inotify: IN_CREATE | IN_ATTRIB | IN_DELETE) ──┐
                                                             ├──► poll() ──► EV_KEY (value == 1)
  /dev/input/eventN (O_NONBLOCK evdev fd(s)) ────────────────┘                    │
                                                                                  ▼
                                                             snd_pcm_drop() + snd_pcm_prepare()
                                                                                  │
                                                                                  ▼
                                                             snd_pcm_writei() from RAM (wav_t)
```

- **Why single-threaded `poll()`?** There is no lock contention, no thread wake-up overhead, and no per-keypress process spawn.
- **Idle vs. active CPU usage:** When no audio clip is playing (`frames_left == 0`), `poll()` blocks indefinitely (`timeout_ms = -1`), consuming ~0% CPU. While a clip is streaming (`frames_left > 0`), `poll()` uses `timeout_ms = 5` ms to keep the non-blocking ALSA ring buffer fed.

---

## 2. Low-Latency Audio Design

- **RAM preloading (`load_wav`):** Parses RIFF/WAVE headers once at startup and loads the entire uncompressed PCM buffer (`WAVE_FORMAT_PCM`, format code `1`, 8/16/24/32-bit) into memory.
- **Persistent ALSA stream (`setup_alsa`):** Opens the PCM device once, configures `SND_PCM_ACCESS_RW_INTERLEAVED`, `period_size = 128`, `buffer_size = 4096`, and enables `snd_pcm_nonblock(pcm, 1)` so `snd_pcm_writei()` never blocks the input loop.
- **Instant preemption:** Only `EV_KEY` events with `value == 1` (key-down; ignoring `0` = key-up and `2` = autorepeat) trigger playback. On every key-down, `snd_pcm_drop(pcm)` + `snd_pcm_prepare(pcm)` discards any remaining tail of the previous clip and restarts `play_ptr` from frame `0` immediately.

---

## 3. Why Raw `evdev` (No X11 / Wayland / High-Level Toolkits)

- Works identically across X11, Wayland compositors, and virtual consoles (TTYs).
- Avoids display-server IPC latency and toolkit/runtime dependencies.
- Requires only read permission on `/dev/input/event*` (typically via membership in the `input` group).

---

## 4. Hybrid Keyboard Discovery (`sysfs` + `ioctl`)

Linux `/dev/input/event*` exposes many non-keyboard devices that still advertise `EV_KEY` (mice, touchpads, power/lid buttons, headphone jack switches, WMI hotkeys, and consumer/media sub-interfaces). Discovery runs in two stages:

### Stage 1: `sysfs` Pre-Filter (`scan_sysfs_keyboards`)
1. Scans `/sys/class/input/event*` and reads world-readable `device/capabilities/ev` and `device/capabilities/key`.
2. Checks `(ev_mask & (1ULL << EV_KEY)) != 0`.
3. Checks that the rightmost hex word of `capabilities/key` is non-zero.
   - **Why the rightmost word?** In `sysfs`, capability masks are printed big-word-first, so the rightmost whitespace-separated hex word always holds bits `0..(BITS_PER_LONG - 1)` (at least `0..31` on both 32-bit and 64-bit kernels). Standard typing keys (`KEY_ESC`, `KEY_1..0`, `KEY_Q..P`, `KEY_ENTER`, `KEY_A`) sit below bit `32`, whereas mouse buttons (`BTN_LEFT = 0x110`), WMI/ACPI keys, and media keys have `0` in that lowest word.
   - **Benefit:** Avoids calling `open()` on unrelated devices (no noisy `EACCES` errors from mice/joysticks/switches).

### Stage 2: `ioctl` Verification (`probe_keyboard_node` / `is_keyboard_fd`)
1. Opens each candidate `/dev/input/eventN` with `O_RDONLY | O_NONBLOCK`.
2. Queries `EVIOCGBIT(0, ...)` (`EV_KEY`) and `EVIOCGBIT(EV_KEY, ...)`.
3. Requires `KEY_ENTER`, `KEY_SPACE`, and at least **20 of the 26 QWERTY letter keys** (`KEY_A`–`KEY_Z`). This accepts compact (40%/60%) and full keyboards as well as combo USB receivers, while rejecting mice, power buttons, and media-only nodes.
4. Queries `EVIOCGID` (`bustype`) and `EVIOCGNAME`.

### Stage 3: Direct Node Fallback (`scan_direct_keyboards`)
If `sysfs` yields zero keyboards (e.g., restricted/unmounted `/sys`), `prompt_for_direct_scan()` asks the user before scanning all `/dev/input/event*` nodes directly via `ioctl`—or runs automatically when `--full-scan` (`-f`) is passed.

### Why Other Discovery Mechanisms Were Rejected
| Alternative | Reason Not Used as Primary |
|-------------|----------------------------|
| `/dev/input/by-id/*-event-kbd` symlinks | Often absent for Bluetooth keyboards, some internal laptop keyboards, and virtual (`uinput`) devices |
| `libudev` (`ID_INPUT_KEYBOARD`) | Adds an external build/runtime dependency (`-ludev`) and fails in minimal/non-udev environments |
| `libevdev` | Extra dependency (`-levdev`) for ~15 lines of `ioctl` + bit-test logic |

---

## 5. Priority Ranking, Multi-Device & Hotplug (`inotify`)

### Tier Classification (`classify_bustype`)
Detected keyboards are sorted by tier (`TIER_EXTERNAL > TIER_INTERNAL > TIER_VIRTUAL`), then by `eventN` number:
- **`external` (`TIER_EXTERNAL = 2`):** `BUS_USB`, `BUS_BLUETOOTH`, `BUS_HIL`, `BUS_RS232`
- **`internal` (`TIER_INTERNAL = 1`):** `BUS_I8042`, `BUS_I2C`, `BUS_HOST`, `BUS_ISA`, `BUS_SPI`, `BUS_XTKBD`, `BUS_ADB`, etc.
- **`virtual` (`TIER_VIRTUAL = 0`):** `BUS_VIRTUAL` or unknown (`0`)

By default, `sync_active_keyboards()` activates all keyboards in the **highest present tier** (e.g., external USB/Bluetooth keyboards if connected; internal laptop keyboard otherwise).

### Hotplug & `udev` Permission Race (`handle_inotify_events`)
- Watches `/dev/input` with `inotify_init1(IN_NONBLOCK)` for `IN_CREATE | IN_ATTRIB | IN_DELETE`.
- **Why `IN_ATTRIB`?** When a USB keyboard is plugged in, `devtmpfs` emits `IN_CREATE` before `udev` finishes `chown`/`chmod` to grant `input` group read access. Watching `IN_ATTRIB` captures the permission update cleanly without polling or `-ludev`.
- **Disconnect & auto-switch:** When an active keyboard disconnects (`read()` failure/EOF, `POLLERR | POLLHUP | POLLNVAL`, or `IN_DELETE`), `keysound` closes and removes it, then calls `sync_active_keyboards()` to switch down to the internal keyboard (unless `--no-auto-switch` or `--device` is set). If a higher-tier external keyboard is later connected, it switches back automatically.
- **Event draining & index safety:** Each keyboard `fd` drains all queued `struct input_event` records per wake until `EAGAIN` (a single keypress emits `EV_MSC` + `EV_KEY` + `EV_SYN`), and disconnected keyboards are resolved via `find_keyboard_by_fd()` so removing an item never shifts pending `poll()` indices.

---

## 6. CLI & Backward Compatibility

`parse_cli()` accepts both modern option-first syntax and the original positional device syntax:
- `./keysound [options] <sound.wav> [pcm-device]`
- `./keysound [options] </dev/input/eventN> <sound.wav> [pcm-device]`

`is_input_device_arg()` identifies positional device arguments by `/dev/input/` prefix or `stat()` character-device check (`S_ISCHR`), avoiding ambiguity with WAV paths or ALSA device names.

---

## 7. Known Constraints & Future Extension Points

- **WAV formats:** Only `WAVE_FORMAT_PCM` (`audio_format == 1`) is supported; `WAVE_FORMAT_EXTENSIBLE` (common in some 24/32-bit exports) and compressed formats are rejected at load time.
- **ALSA hardware parameters:** `period_size = 128` and `buffer_size = 4096` are compile-time constants in `setup_alsa()`.
- **Possible future additions:** CLI buffer/volume tuning, modifier-key filtering (`KEY_LEFTSHIFT`, `KEY_LEFTCTRL`, etc.), or multi-sample sound packs.
