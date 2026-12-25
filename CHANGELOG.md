# Changelog

All notable user-facing changes to this project are documented here.

## v1.0.0

- **Initial release**: sound in and out in pure C99 with no dependency: one static library, one header, one program of
  about 75 KB, one WebAssembly module of 17 KB without imports.
- **Streams**: playing, recording and loopback (what the system plays) on Windows (WASAPI), Linux (ALSA, found at run
  time, with PipeWire and PulseAudio behind it) and macOS (CoreAudio, loopback from 14.2 on), with a callback or with
  `aaud_write` and `aaud_read`, which never block. Any format, rate and channel count at the interface, whatever the
  device has. A clock for video: the frame that the hardware is at, and when that was.
- **Loopback without holes**: `AAUD_F_LOOPBACK_SILENCE` puts silence, to the frame, where the system played nothing.
- **Lost devices**: `AAUD_EVT_DISCONNECTED`, and with `AAUD_F_AUTO_RECOVER` the stream goes on with what is there.
- **A virtual sound card** on every system: real time or moved by hand, with loopback and a cable that can be pulled
  out.
- **Samples**: f32, s16, s24, s32 and u8, dither, 1 to 8 channels to 1 to 8, resampling (linear, cubic, windowed sinc)
  with exact positions, meter, limiter, sine, a lock-free ring. The same bits on every system and in the module.
- **WAV files**: RIFF, RF64 and BW64, read and written, of any size in the program, with streamed and cut files.
- **The program**: `devices`, `play`, `record`, `tone`, `convert`, `inspect`, `--selftest`, all with `--json`.
