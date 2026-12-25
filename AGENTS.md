# AGENTS.md: working on acuens/audio

acuens/audio plays, records and converts sound in pure C99: `libacuens_audio.a`, `include/acuens_audio.h`, the program
`acuens-audio` and the module `acuens_audio.wasm`. Using it rather than changing it? Read
`skills/acuens-audio/SKILL.md`. How it works: `docs/ARCHITECTURE.md`.

## Hard rules

- **Pure C99, nothing added**: no third-party code or header, no `<math.h>`, no `-lm`. ALSA, COM and CoreAudio are
  declared by hand in their backend and loaded at run time. What a file may include is `INCLUDES` in `test/audit.c`.
- **No other language**: C and one POSIX `build.sh` (no arrays, no `[[`, no `local`). No Python, Node or PowerShell.
- **Zero warnings**: `-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Wc++-compat -ffp-contract=off` with GCC and Clang,
  for x86_64 and ARM64, and `gcc -fanalyzer`. Text is ASCII with line feeds (the two README are UTF-8).
- **Every allocation may fail**: `AAUD_ERR_NOMEM`, nothing leaks, nothing is half done, the next call works. Group `oom`
  fails each one in turn. Every number of a file is checked before it is used; group `mutate` and the fuzzer look.
- **The audio thread never blocks and never allocates** while sound runs: ring and atomics (acquire and release, never
  relaxed), no locks.
- **The same bits everywhere**: samples depend on no system, compiler or portion size. No contraction, no libm.
  `./build.sh test wasm` compares module and library bit by bit.
- **No state outside the objects, no output, no exit** in the library. Exported names begin with `aaud_`, those that
  only the library uses with `aaud__`.
- **The program's contract**: `--json` is one object in one line, errors too; exit status 0, 1, 2, 3. A new option goes
  into the table in `src/aaud_cli.c`, the help, `SKILL.md` and `test/cli_test.h`.
- **Limits** live in `src/aaud_internal.h` and `test/invariants.json`, which say the same.
- **Nothing private** in files, commits or remotes.

## Size of the stripped program in bytes, at most

| | GCC | Clang |
|---|---:|---:|
| Windows x86_64 | 95,000 | 105,000 |
| Linux x86_64 | 85,000 | 95,000 |
| macOS arm64 | | 105,000 |
| the module | | 48,000 |

## Commands

```sh
./build.sh                       # everything below but fuzz and bench
./build.sh build                 # build/acuens-audio, build/libacuens_audio.a
./build.sh wasm                  # build/acuens_audio.wasm
./build.sh test [PART ...]       # unit trap wasm cli; on Linux also asan tsan
./build.sh audit [PART ...]      # source program wasm workflows privacy cross analyzer
./build.sh fuzz [SECONDS] [DRIVER.c]   # not on Windows
./build.sh bench
```

`CC` chooses the compiler, `CLANG` the one for the module and for ARM64. Tests need no sound card: `test/fake_system.c`
is WASAPI and ALSA with every error they have. Part `cli` also plays 0.2 s on the real card, when there is one.
