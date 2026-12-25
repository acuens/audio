#!/bin/sh
# Builds, tests and audits acuens/audio: Linux, macOS, Windows (a MinGW-w64 compiler under acuens-sh, MSYS2 or Git Bash).
# POSIX sh and nothing more: the same file runs under acuens-sh, dash and bash.
#
#   ./build.sh                    build, wasm, test, audit
#   ./build.sh build              build/libacuens_audio.a and build/acuens-audio, which is linked from it
#   ./build.sh wasm               build/acuens_audio.wasm: no import (needs a clang with wasm32 and wasm-ld)
#   ./build.sh test [PART ...]    all parts at the same time, or those that are named:
#                                   unit  test/test_audio.c on the sound system of test/fake_system.c: every sample format,
#                                         resampling, ring, WAV, streams, threads, lost devices, every allocation failing
#                                   trap  the same with -fsanitize=undefined,float-cast-overflow that traps, CC and clang
#                                   wasm  the module, run by test/wasm_run.h, gives the bits that the library gives;
#                                         its allocator on the computer
#                                   cli   the program: arguments, JSON, exit status, files; then the real sound system
#                                   asan  (Linux) unit and cli under AddressSanitizer, UBSan and LeakSanitizer
#                                   tsan  (Linux) ring and streams under ThreadSanitizer
#   ./build.sh audit [PART ...]   test/audit.c; PART: source, program, wasm, workflows, privacy, cross (ARM64 for macOS and
#                                 Windows), analyzer (gcc -fanalyzer)
#   ./build.sh fuzz [SECONDS] [DRIVER.c]  test/fuzz_entry.c with edge coverage, ASan and UBSan, driven by a program that calls
#                                 ac_fuzz_target; not on Windows. Default: 30 seconds, $ACUENS_ROOT/etc/forge/acuens_ufuzz.c
#   ./build.sh bench              how much faster than real time
#   ./build.sh install PREFIX     PREFIX/bin, PREFIX/lib, PREFIX/include
#   ./build.sh clean
#
# Environment: CC (default cc, gcc on Windows), AR (ar), CLANG (clang: wasm, cross, trap, fuzz),
#   AUDIT_IDENTITY=0  privacy without a look at who made the commits (CI, forks)
set -eu
cd "$(dirname "$0")"

# the size of the stripped program in bytes, at most; test/audit.c has the same numbers
MAX_WIN_GCC=95000
MAX_WIN_CLANG=105000
MAX_LINUX_GCC=85000
MAX_LINUX_CLANG=95000
MAX_MACOS=105000
MAX_WASM=48000
MACOS_MIN=12.0

die() {
    echo "build.sh: $*" >&2
    exit 1
}

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) OS=windows EXE=.exe SYS=win CC=${CC:-gcc} ;;
    Darwin) OS=macos EXE='' SYS=mac CC=${CC:-cc} ;;
    Linux) OS=linux EXE='' SYS=linux CC=${CC:-cc} ;;
    *) die "unsupported system $(uname -s)" ;;
esac
CLANG=${CLANG:-clang}
CLI=build/acuens-audio$EXE
LIB=build/libacuens_audio.a
WASM=build/acuens_audio.wasm

WARN="-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Wc++-compat -ffp-contract=off -Iinclude -Isrc"
LIB_SRC="src/aaud_core.c src/aaud_dsp.c src/aaud_wav.c src/aaud_null.c src/aaud_$SYS.c"
WASM_SRC="src/aaud_core.c src/aaud_dsp.c src/aaud_wav.c src/aaud_wasm.c"
TEST_SRC="test/test_audio.c test/fuzz_entry.c"
TRAP="-O1 -g -fsanitize=undefined,float-cast-overflow -fsanitize-trap=all"
UNIT="dsp resample ring wrap wav gap stream live system oom mutate"

# what the module exports: every function of the public header that needs no system
EXPORTS="aaud_version aaud_strerror aaud_backend_name aaud_ring_create aaud_ring_destroy aaud_ring_reset aaud_ring_write
aaud_ring_read aaud_ring_avail_read aaud_ring_avail_write aaud_ring_capacity aaud_fmt_bytes aaud_convert aaud_remix
aaud_resampler_create aaud_resampler_reset aaud_resampler_destroy aaud_resampler_max_out aaud_resampler_process
aaud_resampler_flush aaud_meter aaud_limit aaud_tone_gen aaud_wav_probe aaud_wav_decode_f32 aaud_wav_encode
aaud_wav_header_write aaud_free aaud_wasm_alloc aaud_wasm_free aaud_wasm_reset"

is_clang() { "$1" -dM -E -x c - </dev/null 2>/dev/null | grep '__clang__' >/dev/null; }

need_clang() { command -v "$CLANG" >/dev/null 2>&1 || die "$1 needs clang (set CLANG)"; }

# Position-independent and hardened. No _GNU_SOURCE anywhere: glibc 2.38 would redirect symbols past GLIBC_2.34.
# On Windows no -fstack-protector (its library imports ADVAPI32) and no -fdata-sections (ld puts .bss$x into the file).
target_flags() {
    case $OS in
        linux) echo "-fPIE -ffunction-sections -fdata-sections -fstack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2" ;;
        macos) echo "-mmacosx-version-min=$MACOS_MIN -fstack-protector" ;;
        windows) echo "-ffunction-sections" ;;
    esac
}

link_flags() {
    case $OS in
        linux) echo "-pie -s -Wl,--gc-sections -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,--build-id=none -Wl,--hash-style=gnu" ;;
        macos) echo "-Wl,-dead_strip" ;;
        windows) echo "-municode -static -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -Wl,--no-insert-timestamp" ;;
    esac
}

# the tests and the sanitizers: only what a program needs to start
plain_link() {
    case $OS in
        linux) echo "-pie" ;;
        windows) echo "-static" ;;
    esac
}

# the samples go through aaud_dsp.c, everything else is small rather than fast
level() { case $1 in *aaud_dsp.c) echo -O2 ;; *) echo -Oz ;; esac }

name_of() { basename "$1" .c; }

size_of() { wc -c <"$1" | tr -d ' '; }

limit() {
    if is_clang "$CC"; then compiler=CLANG; else compiler=GCC; fi
    case $OS-$compiler in
        windows-GCC) echo $MAX_WIN_GCC ;;
        windows-CLANG) echo $MAX_WIN_CLANG ;;
        linux-GCC) echo $MAX_LINUX_GCC ;;
        linux-CLANG) echo $MAX_LINUX_CLANG ;;
        *) echo $MAX_MACOS ;;
    esac
}

# all PIDS: waits for each, fails when one did
all() {
    failed=0
    for pid in "$@"; do wait "$pid" || failed=1; done
    return $failed
}

# parts PREFIX NAME ...: the functions PREFIX_NAME at the same time, each with its output in one piece
parts() {
    prefix=$1
    shift
    mkdir -p build/log
    jobs=
    for part in "$@"; do
        ("${prefix}_$part") >"build/log/$prefix-$part.log" 2>&1 &
        jobs="$jobs $part:$!"
    done
    broken=
    for job in $jobs; do
        wait "${job#*:}" || broken="$broken ${job%%:*}"
        cat "build/log/$prefix-${job%%:*}.log"
    done
    [ -z "$broken" ] || die "$prefix failed:$broken"
}

# ---------------------------------------------------------------- build

build_program() { # CC DIR OUT LINK FLAGS ...: the library, the program from it
    cc=$1 dir=$2 out=$3 link=$4
    shift 4
    rm -rf "$dir" "$out"
    mkdir -p "$dir"
    pids=
    for src in $LIB_SRC src/aaud_cli.c; do
        "$cc" $WARN "$(level "$src")" $(target_flags) "$@" -c -o "$dir/$(name_of "$src").o" "$src" &
        pids="$pids $!"
    done
    all $pids || die "a source does not compile ($cc)"
    objs=
    for src in $LIB_SRC; do objs="$objs $dir/$(name_of "$src").o"; done
    rm -f "$dir/lib.a"
    "${AR:-ar}" rcs "$dir/lib.a" $objs
    "$cc" "$@" -o "$out" "$dir/aaud_cli.o" "$dir/lib.a" $link
}

build() {
    build_program "$CC" build/obj "$CLI" "$(link_flags)"
    cp build/obj/lib.a "$LIB"
    if [ $OS = macos ]; then
        strip "$CLI"
        codesign --force --sign - "$CLI" # Apple silicon wants a signature, and strip has broken it
    fi
    echo "build: $CLI $(size_of "$CLI") bytes of $(limit), $LIB $(size_of "$LIB") bytes ($("$CLI" --version), $CC)"
}

need_build() { [ -x "$CLI" ] && [ -f "$LIB" ] || build; }

wasm() {
    need_clang "the module"
    mkdir -p build
    exports=
    for name in $EXPORTS; do exports="$exports -Wl,--export=$name"; done
    "$CLANG" --target=wasm32 $WARN -ffreestanding -mbulk-memory -fvisibility=hidden -nostdlib $exports -Wl,--no-entry -Wl,--stack-first \
        -Wl,-z,stack-size=65536 -Wl,--max-memory=4294901760 -Wl,--strip-all -o "$WASM.new" $WASM_SRC
    mv -f "$WASM.new" "$WASM"
    echo "wasm: $WASM $(size_of "$WASM") bytes of $MAX_WASM"
}

# ---------------------------------------------------------------- test

# the library on the sound system of test/fake_system.c, with allocations that are counted and fail
test_program() { # CC DIR FLAGS ...: DIR/test_audio
    cc=$1 dir=$2
    shift 2
    rm -rf "$dir"
    mkdir -p "$dir"
    fakes="-DAAUD_TEST_ALLOC -Itest" last=
    sources="$LIB_SRC $TEST_SRC"
    if [ $OS != macos ]; then
        fakes="$fakes -DAAUD_TEST_SYSTEM -include test/fake_system.h"
        sources="$sources test/fake_system.c"
        # clang compares the types of functions: those of the fake have the names of their structs from another file
        if is_clang "$cc"; then last=-fno-sanitize=function; fi
    fi
    pids=
    for src in $sources; do
        "$cc" $WARN $(target_flags) $fakes "$@" $last -c -o "$dir/$(name_of "$src").o" "$src" &
        pids="$pids $!"
    done
    all $pids || die "the tests do not compile ($cc $*)"
    "$cc" "$@" -o "$dir/test_audio$EXE" "$dir"/*.o $(plain_link)
}

run_groups() { # NAME DIR GROUP ...: DIR/test_audio GROUP, all at the same time
    title=$1 dir=$2
    shift 2
    jobs=
    for group in "$@"; do
        "$dir/test_audio$EXE" "$group" >"$dir/$group.log" 2>&1 &
        jobs="$jobs $group:$!"
    done
    bad=0
    for job in $jobs; do
        rc=0
        wait "${job#*:}" || rc=$?
        sed "s/^/$title: /" "$dir/${job%%:*}.log"
        if [ $rc != 0 ]; then
            echo "$title: ${job%%:*}: exit status $rc"
            bad=1
        fi
    done
    return $bad
}

test_unit() {
    test_program "$CC" build/unit
    run_groups "unit ($CC)" build/unit $UNIT
}

test_trap() {
    test_program "$CC" build/trap $TRAP
    run_groups "trap ($CC)" build/trap $UNIT || return 1
    is_clang "$CC" && return 0
    need_clang "test trap"
    test_program "$CLANG" build/trap-clang $TRAP
    run_groups "trap ($CLANG)" build/trap-clang $UNIT
}

test_wasm() {
    wasm
    rm -rf build/host
    mkdir -p build/host
    "$CC" $WARN -Itest -DAAUD_WASM_HOST -o "build/host/test_audio$EXE" $WASM_SRC $TEST_SRC $(plain_link) &
    host=$!
    "$CC" $WARN -Itest -DAAUD_WASM_RUN -o "build/host/wasm_run$EXE" $LIB_SRC $TEST_SRC $(plain_link) &
    all $host $! || die "the tests of the module do not compile"
    run_groups "allocator" build/host dsp resample ring wav alloc || return 1
    "build/host/wasm_run$EXE" wasm "$WASM"
}

# the program as a user has it: arguments, JSON, files, exit status; and once with what this computer has
test_cli() {
    need_build
    mkdir -p build/cli
    "$CC" $WARN -Itest -DAAUD_CLI_TEST -o "build/cli/test_audio$EXE" $LIB_SRC $TEST_SRC $(plain_link)
    "$CLI" --selftest
    "build/cli/test_audio$EXE" cli "$CLI" build/cli/work
    "build/cli/test_audio$EXE" real "$CLI" build/cli/real
}

test_asan() {
    san="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all"
    export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
    test_program "$CC" build/asan $san
    run_groups "asan ($CC)" build/asan $UNIT || return 1
    build_program "$CC" build/asan/cli "build/asan/acuens-audio$EXE" "$(plain_link)" $san
    "$CC" $WARN -Itest -DAAUD_CLI_TEST -o "build/asan/cli_test$EXE" $LIB_SRC $TEST_SRC $(plain_link)
    "build/asan/cli_test$EXE" cli "build/asan/acuens-audio$EXE" build/asan/work
}

test_tsan() {
    export TSAN_OPTIONS=halt_on_error=1:abort_on_error=1
    test_program "$CC" build/tsan -O1 -g -fsanitize=thread
    run_groups "tsan ($CC)" build/tsan ring stream live system
}

run_tests() {
    if [ $# = 0 ]; then
        need_build
        set -- unit trap wasm cli
        case $OS in linux) set -- "$@" asan tsan ;; macos) set -- unit cli ;; esac
    fi
    parts test "$@"
    for part in "$@"; do cat "build/log/test-$part.log"; done | awk -v parts="$*" '/ checks, 0 failed/ { for (i = 2; i <= NF; i++) if ($i == "checks,") n += $(i - 1) }
        END { print "test: " parts ": all green, " n " in total" }'
}

fuzz() {
    [ $OS != windows ] || die "fuzz: not on Windows, whose ld has no edges of clang's guards; test unit has the group mutate"
    seconds=${1:-30} driver=${2:-${ACUENS_ROOT:-}/etc/forge/acuens_ufuzz.c}
    need_clang fuzz
    [ -f "$driver" ] || die "fuzz: no driver $driver: give a C file with a main that calls int ac_fuzz_target(const uint8_t *, size_t)"
    san="-O1 -g -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all"
    rm -rf build/fuzz
    mkdir -p build/fuzz/found build/fuzz/seeds
    "$CLANG" -std=c99 -O1 -g -c -o build/fuzz/driver.o "$driver" # not held to our warnings, not measured
    pids=
    for src in $LIB_SRC $TEST_SRC; do
        "$CLANG" $WARN $(target_flags) $san -Itest -DAAUD_TEST_ALLOC -DAAUD_FUZZ -fsanitize-coverage=trace-pc-guard -c -o "build/fuzz/$(name_of "$src").o" "$src" &
        pids="$pids $!"
    done
    all $pids || die "fuzz: a source does not compile"
    "$CLANG" $san -o "build/fuzz/fuzz$EXE" build/fuzz/*.o $(plain_link)
    "$CC" $WARN -Itest -DAAUD_CLI_TEST -o "build/fuzz/make_seeds$EXE" $LIB_SRC $TEST_SRC $(plain_link)
    "build/fuzz/make_seeds$EXE" seeds build/fuzz/seeds
    "build/fuzz/fuzz$EXE" --seconds "$seconds" --max-len 4096 --seeds build/fuzz/seeds --out build/fuzz/found
}

bench() {
    mkdir -p build/bench
    "$CC" $WARN -Itest -DAAUD_CLI_TEST -o "build/bench/test_audio$EXE" $LIB_SRC $TEST_SRC $(plain_link)
    "build/bench/test_audio$EXE" bench
}

# ---------------------------------------------------------------- audit

audit() { "build/audit/audit$EXE" "$@"; }

audit_source() { audit source build/audit/files.txt; }

audit_program() {
    need_build
    if is_clang "$CC"; then compiler=clang; else compiler=gcc; fi
    audit program $OS $compiler "$CLI"
    audit library "$LIB"
    [ "$("$CLI" --version)" = "acuens-audio $(sed -n 's/^#define AAUD_VERSION "\(.*\)"$/\1/p' include/acuens_audio.h)" ] || die "--version is not that of the header"
    "$CLI" --selftest --json
}

audit_wasm() {
    [ -f "$WASM" ] || wasm
    audit wasm "$WASM"
}

audit_workflows() { audit workflows .github/workflows/ci.yml .github/workflows/release.yml; }

audit_privacy() {
    if [ -e .git ]; then
        git log --all --format='%an <%ae>%n%cn <%ce>' >build/audit/people.txt 2>/dev/null || : >build/audit/people.txt
        git log --all -p >build/audit/history.txt 2>/dev/null || : >build/audit/history.txt
        git remote -v >build/audit/remotes.txt
    else
        : >build/audit/people.txt
        : >build/audit/history.txt
        : >build/audit/remotes.txt
    fi
    audit privacy build/audit/files.txt build/audit/history.txt build/audit/people.txt build/audit/remotes.txt "${AUDIT_IDENTITY:-1}"
}

# ARM64: the sources as they are for macOS (declarations of test/macos_decls.h instead of Apple's SDK) and for Windows
audit_cross() {
    need_clang "audit cross"
    rm -rf build/cross
    mkdir -p build/cross/include/sys build/cross/mac build/cross/win
    for name in dlfcn pthread signal stdio stdlib string sys/stat sys/types time; do : >"build/cross/include/$name.h"; done
    for name in core dsp wav null mac cli; do
        "$CLANG" --target=arm64-apple-macos$MACOS_MIN -ffreestanding -nostdlibinc -isystem build/cross/include -include test/macos_decls.h $WARN \
            -c -o "build/cross/mac/aaud_$name.o" "src/aaud_$name.c"
    done
    rm build/cross/mac/aaud_cli.o # it compiles; it is no part of the library
    pack build/cross/mac.a build/cross/mac/*.o
    audit library build/cross/mac.a
    windows_headers=
    if ! echo '#include <windows.h>' | "$CLANG" --target=aarch64-w64-mingw32 -fsyntax-only -x c - >/dev/null 2>&1; then
        bin=$(dirname "$(command -v "$CLANG")")
        for dir in "$bin/../aarch64-w64-mingw32/include" "$bin/../x86_64-w64-mingw32/include" "$bin/../include" /usr/x86_64-w64-mingw32/include; do
            if [ -f "$dir/windows.h" ]; then
                windows_headers="-isystem $dir"
                break
            fi
        done
    fi
    for name in core dsp wav null win cli; do
        "$CLANG" --target=aarch64-w64-mingw32 $windows_headers $WARN -c -o "build/cross/win/aaud_$name.o" "src/aaud_$name.c"
    done
    rm build/cross/win/aaud_cli.o
    pack build/cross/win.a build/cross/win/*.o
    audit library build/cross/win.a
}

# an archive of objects for another system: llvm-ar where there is one, else the ar of this one
pack() {
    if command -v llvm-ar >/dev/null 2>&1; then llvm-ar rcs "$@"; else "${AR:-ar}" rcs "$@"; fi
}

audit_analyzer() {
    gcc=gcc soft=
    if ! is_clang "$CC"; then gcc=$CC; fi
    if is_clang "$gcc"; then
        echo "audit analyzer: gcc is a clang here, it has no -fanalyzer"
        return 0
    fi
    # each version finds other things where nothing is; what 14 says has been looked at
    case $("$gcc" -dumpversion) in 14*) ;; *) soft=-Wno-error ;; esac
    pids=
    for src in $LIB_SRC src/aaud_wasm.c src/aaud_cli.c; do
        "$gcc" $WARN $soft -fanalyzer -Wformat-overflow=2 -Wformat-truncation=2 -Wstringop-overflow=4 -Walloc-zero -Wvla -c -o "build/audit/$(name_of "$src").o" "$src" &
        pids="$pids $!"
    done
    all $pids || return 1
    if [ -n "$soft" ]; then echo "audit analyzer: $gcc $("$gcc" -dumpversion), done; warnings above are for people"; else echo "audit analyzer: gcc -fanalyzer has nothing to say"; fi
}

run_audit() {
    if [ $# = 0 ]; then
        need_build
        [ -f "$WASM" ] || [ $OS = macos ] || wasm
        set -- source program wasm workflows privacy cross analyzer
        if [ $OS = macos ]; then set -- source program workflows privacy; fi
    fi
    mkdir -p build/audit
    "$CC" $WARN -o "build/audit/audit$EXE" test/audit.c $(plain_link)
    audit self
    if [ -e .git ]; then
        git ls-files -co --exclude-standard >build/audit/files.txt
    else
        find . -name build -prune -o -type f -print | sed 's|^\./||' >build/audit/files.txt
    fi
    parts audit "$@"
    echo "audit: $*: all green"
}

# ---------------------------------------------------------------- the rest

install() {
    [ -n "${1:-}" ] || die "install: give the PREFIX"
    need_build
    mkdir -p "$1/bin" "$1/lib" "$1/include"
    cp "$CLI" "$1/bin/"
    cp "$LIB" "$1/lib/"
    cp include/acuens_audio.h "$1/include/"
    echo "install: $1"
}

command=${1:-all}
[ $# = 0 ] || shift
case $command in
    all)
        build
        wasm
        run_tests
        run_audit
        ;;
    build) build ;;
    wasm) wasm ;;
    test) run_tests "$@" ;;
    audit) run_audit "$@" ;;
    fuzz) fuzz "$@" ;;
    bench) bench ;;
    install) install "$@" ;;
    clean) rm -rf build ;;
    *) die "unknown command $command; the first lines of this file have them all" ;;
esac
