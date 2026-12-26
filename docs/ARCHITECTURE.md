# Architecture

## Files

| File | What it has |
|---|---|
| `include/acuens_audio.h` | everything public; the reference of the interface |
| `src/aaud_internal.h` | limits, atomics, arithmetic without libm, what the files share |
| `src/aaud_dsp.c` | sample formats, channel layouts, resampler, meter, limiter, sine |
| `src/aaud_wav.c` | WAV files in memory |
| `src/aaud_core.c` | names, ring, the state of streams, the bridge between stream and device, the gap timeline |
| `src/aaud_null.c` | the virtual sound card |
| `src/aaud_win.c`, `aaud_linux.c`, `aaud_mac.c` | one of them is compiled: WASAPI, ALSA, CoreAudio |
| `src/aaud_wasm.c` | the module's memory |
| `src/aaud_cli.c` | the program |

`aaud_dsp.c` and `aaud_wav.c` know of no stream and no system. A backend is five functions (`aaud__ops`): devices, open,
start, stop, close. What does not depend on the system is in `aaud_core.c`: a backend moves frames, and says when it did.

## The way of a sample

```
aaud_write -> ring --\
                      period -> f32 -> channels -> resampler (sinc) -> device's format -> device buffer
on_data -------------/          (the bridge: only when the device has another format)
```

Recording goes the other way. The bridge is made when a device is opened: all of its memory is allocated then, none
while sound runs. When stream and device agree the frames are copied and nothing else.

**Ring.** One writer, one reader, a capacity that is a power of two, two 32-bit positions that run free over 2^32, each
on a cache line of its own. A position is stored with release after the samples and loaded with acquire before them. No
lock is on the way of a sample.

**Resampler.** The position is `at + frac / up` with `up / down` the reduced ratio of the rates: integers, so output
frame n is at n * in / out exactly, after an hour as after a second. Sinc is 16 taps under a Kaiser window (beta 7), cut
off at 0.9 of the lower Nyquist frequency, from a table of 512 steps between two zero crossings. When the rate goes down
the kernel is stretched by the ratio. How the input is cut into portions changes no bit of the output.

**Channels.** `aaud_remix` has the layouts of WAV files. A speaker that is missing goes to its neighbours, LFE goes
nowhere, and the gains of an output add up to at most 1: a downmix never clips.

**Numbers.** Everything is double arithmetic without contraction, rounded by code of our own; sine, square root and
logarithm are ours too. So GCC, Clang, x86, ARM and WebAssembly give the same bits.

## Threads

| | Who | What |
|---|---|---|
| control | the program's, one at a time | start, stop, flush, close, `aaud_null_*` |
| samples | the program's, one | `aaud_write` or `aaud_read` |
| any | any | `aaud_avail`, `aaud_clock` |
| audio | the library's (Windows, Linux, null) or CoreAudio's | callbacks, the other end of the ring |

- The clock is a sequence lock over atomic fields: the audio thread never waits for whoever reads it.
- A callback may ask the clock. The control functions of its own stream return `AAUD_ERR_STATE` there: the library knows
  the thread that is in a callback, so nothing waits for itself.
- When `aaud_stop` returns, the last callback has returned too.
- `aaud_write` and `aaud_read` may go on while another thread starts, stops and flushes. A ring's head is only ever moved
  by who writes, its tail by who reads: `aaud_stop` empties a player's ring in the place of the audio thread, which has
  ended; for a recording `aaud_start` and `aaud_flush` take turns with `aaud_read`. The audio thread waits for neither.

## Time

`frames_transferred` counts what the device was given or gave. `hw_frames` is that, less what is still in the device and
in the bridge (playing), or plus what is on its way (recording), and never goes back. `monotonic_ns` is the time of that
frame. A picture that belongs to frame f is due at `monotonic_ns + (f - hw_frames) * 1000000000 / sample_rate`.

`xruns` counts the times that a buffer ran dry or over, not the frames. Silence before the first `aaud_write`, or after
the last sample of an `aaud_flush`, is none.

**Loopback and silence.** WASAPI gives no packet while nothing plays. With `AAUD_F_LOOPBACK_SILENCE` a timeline
(`aaud__gap`) puts silence there. Its end moves by the frames that were delivered and by nothing else. Every packet has a
time; when it comes later than that end, by more than packets jitter, the difference is filled to the frame. Packets that
follow each other are taken as they come, because the clock of the sound card is not that of the computer, and what it
drifts is no hole: the timeline remembers how far the packets have moved, by 1/256 of their length at most, so that short
pauses do not pass for drift. While nothing comes at all, also while the device is away, silence follows real time, held
back a little so that a late packet still finds its place. What the card drifted, and what does not come out even, goes
into the next silence, so a thousand pauses lose nothing. At most 10 seconds are filled at once, for the audio thread has
a device to look after; the rest follows. A time more than a day away is a mistake, or the computer slept: nothing is
filled, and it goes on from there. How much is held back follows the packets of the device, not the periods of the stream.

ALSA gives no times, and a read may give less than there is. The backend looks every 10 ms, as that of WASAPI does, and
what it finds new gets a time, which it keeps until it is delivered. When the last look would have seen it but for a
pause, it has come now; else it follows what came before it, for the thread may be late. Whether it was late or there was
a pause, the next look tells, and until then, a period and a quarter at most, it is read but not delivered: when the music
goes on at once, the pause was before what came late. So a pause stays between the frames that it was between, however
late they are read. When the end of one piece of music and the beginning of the next both come while the thread is late,
nothing tells where between them the pause was: its length is kept, not its place.

## Devices that go away

The audio thread notices, the state becomes `AAUD_STATE_DISCONNECTED`, and `AAUD_EVT_DISCONNECTED` is sent. With
`AAUD_F_AUTO_RECOVER` it then looks for the same device and, when that is not there, for the default one, until one
opens or the stream is stopped; `AAUD_EVT_RECOVERED` follows, ring and counters stay. Without the flag what was recorded
can still be read, and `aaud_start` opens the device again.

## Backends

- **WASAPI**, shared mode, through COM tables written by hand. One thread per stream owns every COM object from open to
  close; orders reach it by event. `ole32.dll` and `avrt.dll` are loaded when needed, from the system directory alone.
  A device is first asked for the stream's own format, which Windows then converts, and else for its own, which the
  bridge converts.
- **ALSA** through `libasound.so.2`, loaded at run time, its calls declared by hand. `default` leads to PipeWire and
  PulseAudio where they run. A loopback is a capture device whose name or description has `monitor` in it. The buffer of
  a recording is at most 100 ms, or four periods when that is more: some plugins hand it over in quarters.
- **CoreAudio**, the HAL output unit, frameworks loaded at run time and declared by hand, so that no SDK is needed to
  compile it. Loopback is a process tap with a private device around it, from macOS 14.2 on, and the system asks the
  user for permission; before that it is `AAUD_ERR_UNSUPPORTED`. A second thread looks ten times a second whether the
  device is still there.
- **null**: a thread that keeps real time, or with `AAUD_F_MANUAL_PUMP` no thread and `aaud_null_pump`, with which time
  is a number. A playing stream and its listener share a bus that lives until both are closed.

## WAV files

`aaud_wav_probe` goes through the chunks with 64-bit positions and trusts nothing: a chunk that does not fit, a second
`fmt `, samples before `fmt ` are `AAUD_ERR_FORMAT`; a file that ends before its samples do gives what is there and
`truncated`. A `data` size of 0xFFFFFFFF, or of 0 under a RIFF size of 0 or 0xFFFFFFFF, is `streamed`: the samples go to
the end. The writer leaves room for a `ds64` chunk, so a recording that passes 4 GiB becomes RF64 by one write over its
header.

## The module

`acuens_audio.wasm` has the functions that need no system: ring, samples, resampler, meter, limiter, sine, WAV. No
import. The stack (64 KiB) lies below the data, so an overflow traps; the memory grows to 65535 pages at most. Pointers
and sizes are 32-bit numbers, `uint64_t` arguments are BigInt.

| Struct | Bytes | Offsets |
|---|---:|---|
| `aaud_wav_info` | 72 | `rate` 0, `channels` 4, `fmt` 8, `bits` 12, `frame_bytes` 24, `data_offset` 40 (u64), `avail_frames` 64 (u64) |
| `aaud_meter_info` | 224 | `peak` 4, `rms` 8, `peak_dbfs` 12, `rms_dbfs` 16, `clipped_samples` 24 (u64), `ch_peak` 32, `ch_clipped` 160 (u64) |

A WAV file to float samples:

```js
const { instance } = await WebAssembly.instantiateStreaming(fetch('acuens_audio.wasm'));
const a = instance.exports;
const wav = new Uint8Array(await (await fetch('voice.wav')).arrayBuffer());

const file = a.aaud_wasm_alloc(wav.length), info = a.aaud_wasm_alloc(80), out = info + 72;
new Uint8Array(a.memory.buffer).set(wav, file);
if (a.aaud_wav_decode_f32(file, wav.length, info, out, out + 4) === 0) {
  const view = new DataView(a.memory.buffer); // after the call: the memory may have grown
  const rate = view.getUint32(info, true), channels = view.getUint32(info + 4, true);
  const pcm = view.getUint32(out, true), frames = view.getUint32(out + 4, true);
  const samples = new Float32Array(a.memory.buffer, pcm, frames * channels).slice();
  a.aaud_free(pcm);
}
a.aaud_wasm_free(file);
a.aaud_wasm_free(info);
```

In an `AudioWorklet`, give the compiled `WebAssembly.Module` through `processorOptions` and instantiate it in the
constructor: `new WebAssembly.Instance(module)` needs no import object. Allocate there too, once; `process()` then calls
`aaud_resampler_process`, `aaud_limit` or `aaud_meter` on the same memory and allocates nothing. The memory is not
shared: the ring joins what comes in through `port.onmessage` with `process()`, not two threads.

`aaud_wasm_reset` gives everything back at once, between two files. `aaud_free` and `aaud_wasm_free` do the same thing.

## Tests

`test/fake_system.c` is WASAPI and ALSA with a clock that the test moves: pauses, lost devices, refused formats, every
error, on a computer without a sound card. `test/wasm_run.h` is a small WebAssembly interpreter: it runs the module that
is released and compares its results with the library, bit by bit. Group `oom` fails every allocation in turn, `mutate`
breaks WAV files, `test/fuzz_entry.c` is for a fuzzer that is guided by coverage. `test/audit.c` reads PE, ELF, Mach-O,
COFF and WebAssembly files itself, and changes them to see whether its own rules notice.
