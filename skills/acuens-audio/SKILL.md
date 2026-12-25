---
name: acuens-audio
description: Play, record and convert sound with acuens/audio (pure C99, no dependency) from the command line, C or WebAssembly. Use it to list audio devices, play a WAV file, record a microphone or what the system plays (loopback) to WAV, generate a test tone, change the sample rate, channels or sample format of a WAV file, look at a WAV header, or to give a C program an audio stream, a lock-free ring, a resampler, a meter or a WAV reader and writer. It reads and writes WAV only; compressed files go through acuens/demux first.
---

# Sound with acuens/audio

One program, `acuens-audio`, built with `./build.sh build` (see `AGENTS.md`). With `--json` a command prints exactly one
object in one line on stdout and nothing on stderr, also when it fails. Never parse the plain text.

```sh
acuens-audio devices --json                                      # what there is, ids for --device
acuens-audio play voice.wav --json                               # until the last sample was heard
acuens-audio record talk.wav --duration 10 --rate 16000 --channels 1 --json      # microphone, for speech recognition
acuens-audio record system.wav --loopback --silence --duration 60 --json         # what the computer plays, pauses too
acuens-audio convert in.wav out.wav --rate 16000 --channels 1 --format s16 --dither --json
acuens-audio tone --freq 1000 --duration 2 --out tone.wav --json
acuens-audio inspect in.wav --json
acuens-audio --selftest --json                                   # first, when anything looks wrong
```

Exit status: 0 done, 1 failed (file, memory, system), 2 wrong arguments, 3 no such device, no sound system, or the
device went away. A computer without a sound card gives 3: that is an answer, not a crash. `--backend null` then plays
and records on a virtual card, faster than real time: good for testing everything around.

## Options

`--json` may stand anywhere among them, also first. An option is given once; after `--` everything is a file name.
Numbers are decimal and in range, or the exit status is 2.

| Command | Options (default; allowed) |
|---|---|
| `devices` | `--dir play\|capture\|loopback\|all` (all), `--backend auto\|null` (auto) |
| `play IN.wav` | `--device ID` (the default device), `--backend`, `--volume` (1; 0 to 16, above 1 through a limiter) |
| `record OUT.wav` | `--loopback` (what the system plays), `--silence` (with `--loopback`: pauses are recorded, not left out), `--device ID`, `--backend`, `--rate` (48000; 8000 to 384000), `--channels` (2; 1 to 8), `--format s16\|f32\|s24` (s16), `--duration` (none: until Ctrl+C; 0.001 to 604800 s) |
| `tone` | `--freq` (440; 0 to half of the rate), `--amp` (0.25; 0 to 1), `--duration` (1), `--rate` (48000), `--channels` (2), `--format s16\|f32` (s16), `--out FILE` (else it is played), `--backend` |
| `convert IN.wav OUT.wav` | `--rate`, `--channels`, `--format f32\|s16\|s24\|s32\|u8` (each: as the input), `--quality linear\|cubic\|sinc` (sinc), `--dither` |
| `inspect IN.wav` | none |
| `--selftest`, `--version`, `--help` | none |

- Without `--silence` a loopback recording leaves out the time in which nothing played: it may be shorter than
  `--duration`, down to 0 frames. It still ends, at most a second after `--duration`.
- Ctrl+C ends `play`, `tone` and `record` cleanly: the file is complete, `interrupted` is true, the exit status 0. An
  interrupted `convert` leaves no file and exits with 1.
- A recording is a WAV file at every moment, also after a crash. From 4 GiB on files are RF64.

## Fields

Always `schema` (`acuens-audio/1`), `version`, `command` (not when there is no such command), `ok`. When `ok` is false:
`code` (below) and `error`.

| Command | Fields |
|---|---|
| `devices` | `count`, `devices`: a list of `id`, `name`, `dir`, `backend` (wasapi, alsa, coreaudio, null), `default`, `rate`, `channels` (0: the system does not say). None at all: exit status 3 |
| `play` | `file`, `backend`, `format`, `rate`, `channels`, `frames`, `duration`, `truncated`, `xruns`, `interrupted` |
| `record` | `file`, `dir`, `backend`, `format`, `rate`, `channels`, `frames`, `duration`, `peak_dbfs`, `rms_dbfs` (-200: silence), `xruns`, `interrupted` |
| `tone` | `file` or `backend`, `freq`, `amp`, `format`, `rate`, `channels`, `frames`, `duration`, `xruns` (when played), `interrupted` |
| `convert` | `input`, `file`, `input_frames`, `truncated` (the input is shorter than its header says), `quality` (when the rate changed), `format`, `rate`, `channels`, `frames`, `duration` |
| `inspect` | `file`, `container` (RIFF, RF64), `format`, `rate`, `channels`, `frames`, `duration`, `bits`, `valid_bits`, `channel_mask`, `data_offset`, `data_bytes`, `file_bytes`, `streamed`, `truncated` |
| `selftest` | `checks` |

`frames` and `duration` (seconds) are what was played, recorded or written. `xruns` above 0: the computer was too busy,
and there is a gap. A recording with `peak_dbfs` -200 is silent: another device, a muted microphone, or no permission.

Codes: -1 argument, -2 memory, -3 no device, -4 in use, -5 device went away, -6 not a WAV file, -7 input or output, -8
not supported, -9 not now, -10 over a limit, -11 output too small.

## From C

`include/acuens_audio.h` is the reference. Link `libacuens_audio.a`; before glibc 2.34 also `-ldl -lpthread`.

```c
#include "acuens_audio.h"

aaud_cfg cfg;
aaud_stream *s;
uint32_t n;
aaud_cfg_init(&cfg);             /* 48000 Hz, stereo, float, the default device; any other format is converted */
cfg.buffer_frames = 9600;        /* 0.2 s for a program that writes now and then */
cfg.flags = AAUD_F_AUTO_RECOVER; /* headphones pulled out: it goes on with what is there */
if (aaud_open(&cfg, &s) == AAUD_OK) {
    aaud_write(s, pcm, frames, &n); /* never waits; n is what fitted */
    aaud_start(s);
    /* aaud_write again as aaud_avail(s) says; aaud_clock(s, &info) for the frame that is heard now */
    aaud_flush(s);                  /* until the last sample was heard */
    aaud_close(s);
}
```

- Set `on_data` instead to be called on the audio thread, with 1 to `period_frames` frames. Do not block, allocate or
  print there; `aaud_ring` takes samples to and from other threads.
- Video follows `aaud_clock_info.hw_frames` at `monotonic_ns`, not the count of samples written.
- For tests: `backend = AAUD_BACKEND_NULL`, `flags = AAUD_F_MANUAL_PUMP`, and `aaud_null_pump` moves time. No thread,
  the same result every time. `null_source` lets a loopback stream hear a play stream.
- `aaud_wav_decode_f32`, `aaud_resampler_*`, `aaud_remix`, `aaud_convert`, `aaud_meter`, `aaud_limit` and
  `aaud_tone_gen` need no device. They are in `acuens_audio.wasm` too: `docs/ARCHITECTURE.md` has the JavaScript.
