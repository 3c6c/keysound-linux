/*
 * keysound.c — blazing-fast key-triggered sound player
 *
 * Reads keyboard events straight from /dev/input/eventN (raw evdev,
 * no X11/Wayland/generic input libraries in the way) and plays a
 * pre-loaded WAV clip through a persistent ALSA PCM handle. Because
 * the audio device is opened once and the PCM data is already sitting
 * in RAM, there is no per-press process-spawn or file-decode overhead
 * — the trigger-to-sound latency is typically low single-digit
 * milliseconds, well under the 0.5s target.
 *
 * A new key-down always cuts off whatever's still playing and restarts
 * the clip from the top immediately — see the non-blocking event loop
 * at the bottom of main().
 *
 * Build:
 *   gcc -O2 -o keysound keysound.c -lasound
 *
 * Run (see README/instructions for how to find eventN and permissions):
 *   ./keysound /dev/input/event5 click.wav [pcm-device]
 *
 * pcm-device defaults to "default". Use "hw:0,0" (or whatever `aplay -L`
 * shows for your card) for the absolute lowest latency at the cost of
 * exclusive access to the sound card.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <linux/input.h>
#include <alsa/asoundlib.h>

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint8_t *data;
    uint32_t data_size;
} wav_t;

/* Minimal, dependency-free reader for uncompressed PCM WAV files. */
static int load_wav(const char *path, wav_t *w) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror("fopen wav"); return -1; }

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "Not a RIFF/WAVE file: %s\n", path);
        fclose(f);
        return -1;
    }

    uint16_t audio_format = 0;
    int have_fmt = 0, have_data = 0;

    while (!have_data) {
        uint8_t chunk_hdr[8];
        if (fread(chunk_hdr, 1, 8, f) != 8) break;
        char id[5] = {0};
        memcpy(id, chunk_hdr, 4);
        uint32_t size = (uint32_t)chunk_hdr[4] | ((uint32_t)chunk_hdr[5] << 8) |
                         ((uint32_t)chunk_hdr[6] << 16) | ((uint32_t)chunk_hdr[7] << 24);

        if (memcmp(id, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < 16 || fread(fmt, 1, 16, f) != 16) { fclose(f); return -1; }
            audio_format       = (uint16_t)(fmt[0] | (fmt[1] << 8));
            w->channels        = (uint16_t)(fmt[2] | (fmt[3] << 8));
            w->sample_rate     = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                                  ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            w->bits_per_sample = (uint16_t)(fmt[14] | (fmt[15] << 8));
            if (size > 16) fseek(f, (long)(size - 16), SEEK_CUR); /* skip extra fmt bytes */
            have_fmt = 1;
        } else if (memcmp(id, "data", 4) == 0) {
            w->data = malloc(size);
            if (!w->data) { fclose(f); return -1; }
            if (fread(w->data, 1, size, f) != size) { free(w->data); fclose(f); return -1; }
            w->data_size = size;
            have_data = 1;
        } else {
            fseek(f, (long)(size + (size & 1)), SEEK_CUR); /* skip unknown chunk (+pad byte) */
        }
    }
    fclose(f);

    if (!have_fmt || !have_data) {
        fprintf(stderr, "Missing fmt/data chunk in %s\n", path);
        return -1;
    }
    if (audio_format != 1 /* WAVE_FORMAT_PCM */) {
        fprintf(stderr,
            "Only uncompressed PCM WAV is supported (got format code %u).\n"
            "Convert with:  ffmpeg -i in.mp3 -ar 48000 -ac 2 -sample_fmt s16 out.wav\n",
            audio_format);
        free(w->data);
        return -1;
    }
    return 0;
}

static snd_pcm_format_t alsa_format_for(uint16_t bits) {
    switch (bits) {
        case 8:  return SND_PCM_FORMAT_U8;
        case 16: return SND_PCM_FORMAT_S16_LE;
        case 24: return SND_PCM_FORMAT_S24_3LE;
        case 32: return SND_PCM_FORMAT_S32_LE;
        default: return SND_PCM_FORMAT_UNKNOWN;
    }
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "Usage: %s /dev/input/eventN sound.wav [pcm-device]\n", argv[0]);
        return 1;
    }
    const char *evpath    = argv[1];
    const char *wavpath   = argv[2];
    const char *pcm_device = (argc == 4) ? argv[3] : "default";

    wav_t wav = {0};
    if (load_wav(wavpath, &wav) != 0) return 1;

    snd_pcm_format_t fmt = alsa_format_for(wav.bits_per_sample);
    if (fmt == SND_PCM_FORMAT_UNKNOWN) {
        fprintf(stderr, "Unsupported bit depth: %u\n", wav.bits_per_sample);
        free(wav.data);
        return 1;
    }

    /* --- Open ALSA once and keep it open for the life of the program --- */
    snd_pcm_t *pcm;
    int rc = snd_pcm_open(&pcm, pcm_device, SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) {
        fprintf(stderr, "Cannot open ALSA device '%s': %s\n", pcm_device, snd_strerror(rc));
        free(wav.data);
        return 1;
    }

    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, fmt);
    snd_pcm_hw_params_set_channels(pcm, hw, wav.channels);
    unsigned int rate = wav.sample_rate;
    snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0);

    /* Small period = low latency; buffer sized to give the refill loop
     * below some headroom against scheduler jitter. Raise either if you
     * hear crackling. */
    snd_pcm_uframes_t period_size = 128;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period_size, 0);
    snd_pcm_uframes_t buffer_size = 4096;
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer_size);

    if ((rc = snd_pcm_hw_params(pcm, hw)) < 0) {
        fprintf(stderr, "Failed to set ALSA hw params: %s\n", snd_strerror(rc));
        free(wav.data);
        return 1;
    }
    /* Non-blocking: snd_pcm_writei() returns -EAGAIN instead of blocking
     * when the buffer's full, so we're never stuck feeding the tail end
     * of one clip and unable to react to the next keypress. */
    snd_pcm_nonblock(pcm, 1);
    snd_pcm_prepare(pcm);

    unsigned int bytes_per_frame = wav.channels * (wav.bits_per_sample / 8);
    snd_pcm_uframes_t total_frames = wav.data_size / bytes_per_frame;

    /* --- Open the raw input device and start listening --- */
    int fd = open(evpath, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "open('%s') failed: %s\n", evpath, strerror(errno));
        fprintf(stderr, "You need read access to the input device: run as root, "
                         "or add yourself to the 'input' group (see instructions).\n");
        return 1;
    }

    fprintf(stderr, "Listening on %s — press any key to trigger %s (device: %s)\n",
            evpath, wavpath, pcm_device);

    /* play_ptr/frames_left track how much of the clip is still queued up
     * to be written. A key-down at any point — mid-clip or not — drops
     * whatever's in flight and restarts these from the top, so the new
     * press always wins immediately instead of waiting its turn. */
    const uint8_t *play_ptr = NULL;
    snd_pcm_uframes_t frames_left = 0;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };

    for (;;) {
        /* While playing, wake up often to keep the ALSA buffer topped up;
         * while idle, block indefinitely instead of spinning. */
        int timeout_ms = (frames_left > 0) ? 5 : -1;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (pr > 0 && (pfd.revents & POLLIN)) {
            struct input_event ev;
            ssize_t n = read(fd, &ev, sizeof(ev));
            if (n != (ssize_t)sizeof(ev)) break; /* device closed/unplugged */
            if (ev.type == EV_KEY && ev.value == 1) { /* 0=up, 1=down, 2=autorepeat */
                snd_pcm_drop(pcm);     /* cut off whatever's still playing, instantly */
                snd_pcm_prepare(pcm);  /* reset the stream so we can write right away */
                play_ptr    = wav.data;
                frames_left = total_frames;
            }
        }

        if (frames_left > 0) {
            snd_pcm_sframes_t written = snd_pcm_writei(pcm, play_ptr, frames_left);
            if (written == -EAGAIN) {
                /* buffer's full for now — try again next time round the loop */
            } else if (written < 0) {
                written = snd_pcm_recover(pcm, (int)written, 1);
                if (written < 0)
                    fprintf(stderr, "write error: %s\n", snd_strerror((int)written));
            } else if (written > 0) {
                play_ptr    += (size_t)written * bytes_per_frame;
                frames_left -= (snd_pcm_uframes_t)written;
            }
        }
    }

    close(fd);
    snd_pcm_close(pcm);
    free(wav.data);
    return 0;
}
