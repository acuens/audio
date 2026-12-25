# Acuens / audio

[中文](README_CN.md)

Sound in and out, in pure C99, from scratch: play, record, record what the computer plays, convert. No miniaudio, no
PortAudio, no SDK, not even libm. One static library (`libacuens_audio.a`), one header (`include/acuens_audio.h`), one program
(`acuens-audio`, about 75 KB) and one WebAssembly module (`acuens_audio.wasm`, 17 KB, no import).

* **Windows, Linux, macOS**: WASAPI, ALSA (and PipeWire or PulseAudio behind it), CoreAudio, all found at run time. The
  program on Windows needs KERNEL32 and the C runtime, on Linux libc.so.6 (glibc 2.34), and nothing else.
* **What the system plays**: loopback recording without a virtual cable. Where nothing played, silence can be filled in to
  the frame, so a recording of an hour is an hour long.
* **Any format at the interface**: f32, s16, s24, s32, u8, 8 to 384 kHz, 1 to 8 channels, whatever the device has.
* **Never blocks, never allocates** on the audio thread. A lock-free ring, a clock for video that tells which frame is
  heard now, and a count of every dropout.
* **Headphones pulled out**: the program is told, and the stream goes on with the device that is there, when it is asked to.
* **A virtual sound card** on every system, whose time a test moves by hand: audio code that is tested without a card,
  with the same result every time.
* **The same bits everywhere**: resampling (linear, cubic, 16-tap windowed sinc, positions exact for hours), channel
  layouts, dither, meter, limiter and sine give identical samples with GCC and Clang, on every system and in the browser.
* **WAV files that are cut, streamed, hostile or larger than 4 GiB** (RF64, BW64).

## Use

```sh
./build.sh build                                      # build/acuens-audio and build/libacuens_audio.a
acuens-audio devices
acuens-audio play voice.wav --volume 0.8
acuens-audio record talk.wav --duration 10 --rate 16000 --channels 1
acuens-audio record system.wav --loopback --silence   # until Ctrl+C
acuens-audio convert in.wav out.wav --rate 44100 --format s16 --dither
acuens-audio tone --freq 1000 --duration 2
acuens-audio inspect in.wav --json
acuens-audio --selftest
```

With `--json` every command prints one object in one line, errors too. Exit status: 0 done, 1 failed, 2 wrong arguments, 3 no
device or device gone. All options and fields: [skills/acuens-audio/SKILL.md](skills/acuens-audio/SKILL.md).

```c
#include "acuens_audio.h"

static void hum(void *phase, void *pcm, uint32_t frames) {
    aaud_tone_gen((float *)pcm, 2, frames, 48000, 440.0f, 0.2f, (double *)phase);
}

int main(void) {
    double phase = 0;
    aaud_cfg cfg;
    aaud_stream *s;
    aaud_cfg_init(&cfg); /* 48000 Hz, stereo, float, the default device */
    cfg.on_data = hum;
    cfg.user = &phase;
    if (aaud_open(&cfg, &s) || aaud_start(s)) return 1;
    /* ... */
    return aaud_close(s);
}
```

## Build and test

`./build.sh` builds, tests and audits. It is a POSIX shell script and needs GCC or Clang, and a Clang with wasm-ld for the
module; on Windows MinGW-w64 under MSYS2 or Git Bash. The tests bring their own sound system, let every allocation fail
once, break files on purpose, compare the module with the library bit by bit, and run under ASan, UBSan, LSan and TSan on
Linux.

How it works: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Working on it: [AGENTS.md](AGENTS.md). What changed:
[CHANGELOG.md](CHANGELOG.md).

macOS is compiled and checked with every change, but tested on a real Mac only when somebody starts that part of the CI.

## License

[MIT](LICENSE)
