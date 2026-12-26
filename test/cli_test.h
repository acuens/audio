/*
 * cli_test.h - the program acuens-audio as its user has it: started with arguments, judged by what it prints, by its
 * exit status and by its files, which are compared with what the library makes. Part of test_audio.c.
 */
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define ARGS 20
#define SAID 65536

static const char *program, *work;
static char out_path[512], err_path[512];
static char said[SAID], complained[SAID]; /* stdout and stderr of the last run */

/* ---------------------------------------------------------------- files */

static FILE *file(const char *path, int write) {
#ifdef _WIN32
    return (FILE *)aaud__win_fopen(path, write);
#else
    return fopen(path, write ? "wb" : "rb");
#endif
}

static size_t load(const char *path, void *to, size_t cap) {
    FILE *f = file(path, 0);
    size_t n = f ? fread(to, 1, cap, f) : 0;
    if (f) fclose(f);
    return n;
}

static void save(const char *path, const void *from, size_t n) {
    FILE *f = file(path, 1);
    CHECK(f && fwrite(from, 1, n, f) == n);
    if (f) fclose(f);
}

static void make_dir(const char *path) {
#ifdef _WIN32
    CreateDirectoryA(path, 0);
#else
    mkdir(path, 0777);
#endif
}

/* a path in the working directory; the last sixteen stay valid */
static const char *in_work(const char *name) {
    static char path[16][512];
    static int at;
    at = (at + 1) % 16;
    snprintf(path[at], sizeof path[at], "%s/%s", work, name);
    return path[at];
}

/* ---------------------------------------------------------------- a run */

static size_t recorded_so_far(const char *path) {
    static uint8_t some[65536];
    return load(path, some, sizeof some);
}

#ifdef _WIN32
static void quoted(char *line, const char *arg) { /* as CommandLineToArgvW takes it apart */
    size_t n = strlen(line), k;
    if (n) line[n++] = ' ';
    line[n++] = '"';
    for (;; arg++) {
        for (k = 0; *arg == '\\'; arg++) k++;
        if (!*arg || *arg == '"') k = 2 * k + (*arg == '"');
        while (k--) line[n++] = '\\';
        if (!*arg) break;
        line[n++] = *arg;
    }
    line[n++] = '"';
    line[n] = 0;
}

static HANDLE catcher(const char *path) {
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    return CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, 0);
}

static int start(const char **argv, const char *until) {
    static char line[8192];
    static WCHAR wide[8192];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE out = catcher(out_path), err = catcher(err_path);
    DWORD status = 98;
    int i;
    for (line[0] = 0, i = 0; argv[i]; i++) quoted(line, argv[i]);
    MultiByteToWideChar(CP_UTF8, 0, line, -1, wide, 8192);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = err;
    if (CreateProcessW(0, wide, 0, 0, TRUE, 0, 0, 0, &si, &pi)) {
        for (i = 0; until && i < 4000 && recorded_so_far(until) < 9000; i++) aaud__sleep_ms(5);
        if (until || WaitForSingleObject(pi.hProcess, 100000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &status);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        printf("CreateProcess: %lu: %s\n", GetLastError(), line);
    }
    CloseHandle(out);
    CloseHandle(err);
    return (int)status;
}
#else
static int start(const char **argv, const char *until) {
    const char *out = out_path, *err = err_path;
    int status = 0, i;
    pid_t child;
    fflush(stdout);
    child = fork();
    if (!child) {
        if (argv[1] && !strcmp(argv[1], "into /dev/full")) {
            out = "/dev/full";
            argv[1] = argv[0];
            argv++;
        }
        if (!freopen(out, "wb", stdout) || !freopen(err, "wb", stderr)) _exit(97);
        execv(argv[0], (char *const *)(uintptr_t)argv);
        _exit(98);
    }
    for (i = 0; until && i < 4000 && recorded_so_far(until) < 9000; i++) aaud__sleep_ms(5);
    if (until) kill(child, SIGINT);
    for (i = 0; waitpid(child, &status, WNOHANG) == 0; i++) {
        if (i == 20000) kill(child, SIGKILL);
        aaud__sleep_ms(i < 100 ? 1 : 5);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}
#endif

/* run("tone", "--json", (char *)0): the exit status; until: a file, to be interrupted as soon as it has grown */
static int run_with(const char *until, const char *first, va_list more) {
    const char *argv[ARGS + 2];
    int n = 0, status;
    argv[n++] = program;
    for (; first && n < ARGS; first = va_arg(more, const char *)) argv[n++] = first;
    argv[n] = 0;
    status = start(argv, until);
    said[load(out_path, said, SAID - 1)] = 0;
    complained[load(err_path, complained, SAID - 1)] = 0;
    return status;
}
static int run(const char *first, ...) {
    va_list more;
    int status;
    va_start(more, first);
    status = run_with(0, first, more);
    va_end(more);
    return status;
}
static int run_until(const char *until, const char *first, ...) {
    va_list more;
    int status;
    va_start(more, first);
    status = run_with(until, first, more);
    va_end(more);
    return status;
}

/* ---------------------------------------------------------------- JSON, to the letter of RFC 8259 */

static struct {
    char name[32];
    const char *at;
    size_t n;
} fields[40];
static int field_count;

static int hex4(const char *p) {
    int i;
    for (i = 0; i < 4; i++)
        if (!p[i] || !strchr("0123456789abcdefABCDEF", p[i])) return 0;
    return 1;
}

static const char *json_string(const char *p) {
    if (*p++ != '"') return 0;
    while (*p != '"') {
        unsigned char c = (unsigned char)*p;
        int more = c < 0x80 ? 0 : c >= 0xc2 && c < 0xe0 ? 1 : c >= 0xe0 && c < 0xf0 ? 2 : c >= 0xf0 && c < 0xf5 ? 3 : -1;
        if (c < 0x20 || more < 0) return 0;
        if (c == '\\') {
            p++;
            if (*p == 'u' ? !hex4(p + 1) : !*p || !strchr("\"\\/bfnrt", *p)) return 0;
            p += *p == 'u' ? 5 : 1;
            continue;
        }
        for (p++; more; more--)
            if (((unsigned char)*p++ & 0xc0) != 0x80) return 0;
    }
    return p + 1;
}

static const char *digits(const char *p) {
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') p++;
    return p;
}

static const char *json_number(const char *p) {
    if (*p == '-') p++;
    p = *p == '0' ? p + 1 : digits(p);
    if (p && *p == '.') p = digits(p + 1);
    if (p && (*p == 'e' || *p == 'E')) p = digits(p[1] == '+' || p[1] == '-' ? p + 2 : p + 1);
    return p;
}

static const char *json_value(const char *p, int depth) {
    static const char *const WORD[3] = {"true", "false", "null"};
    char open = *p, close = (char)(open == '{' ? '}' : ']');
    int i;
    if (depth > 5) return 0;
    if (open == '"') return json_string(p);
    if (open == '-' || (open >= '0' && open <= '9')) return json_number(p);
    for (i = 0; i < 3; i++)
        if (!strncmp(p, WORD[i], strlen(WORD[i]))) return p + strlen(WORD[i]);
    if (open != '{' && open != '[') return 0;
    p++;
    if (*p == close) return p + 1;
    for (;;) {
        const char *name = p, *from;
        if (open == '{') {
            p = json_string(p);
            if (!p || *p != ':') return 0;
            from = p + 1;
            p = json_value(from, depth + 1);
            if (p && !depth && field_count < 40 && (size_t)(from - name) < sizeof fields->name + 3) {
                for (i = 0; i < field_count; i++)
                    if (strlen(fields[i].name) == (size_t)(from - name - 3) && !strncmp(fields[i].name, name + 1, (size_t)(from - name - 3))) return 0;
                memset(fields[field_count].name, 0, sizeof fields->name);
                memcpy(fields[field_count].name, name + 1, (size_t)(from - name - 3));
                fields[field_count].at = from;
                fields[field_count++].n = (size_t)(p - from);
            }
        } else {
            p = json_value(p, depth + 1);
        }
        if (!p || (*p != ',' && *p != close)) return 0;
        if (*p++ == close) return p;
    }
}

/* the field has this value, as it is written */
static int is(const char *name, const char *value) {
    int i;
    for (i = 0; i < field_count; i++)
        if (!strcmp(fields[i].name, name)) return fields[i].n == strlen(value) && !memcmp(fields[i].at, value, fields[i].n);
    return 0;
}
static double num(const char *name) {
    int i;
    for (i = 0; i < field_count; i++)
        if (!strcmp(fields[i].name, name)) return strtod(fields[i].at, 0);
    return -12345;
}

/* one object, one line, what every answer has; and nothing on stderr */
static int json(const char *ok) {
    const char *end;
    field_count = 0;
    end = said[0] == '{' ? json_value(said, 0) : 0;
    return end && !strcmp(end, "\n") && !complained[0] && is("schema", "\"acuens-audio/1\"") && is("version", "\"" AAUD_VERSION "\"") && is("ok", ok);
}

/* ---------------------------------------------------------------- arguments */

static void test_words(void) {
    static const char *const WRONG[][8] = {{"tnoe"},
                                           {""},
                                           {"--freq"},
                                           {"-h"},
                                           {"--version", "x"},
                                           {"tone", "x"},
                                           {"tone", "--freq"},
                                           {"tone", "--freq", ""},
                                           {"tone", "--freq", "x"},
                                           {"tone", "--freq", "-1"},
                                           {"tone", "--freq", "nan"},
                                           {"tone", "--freq", "0x10"},
                                           {"tone", "--freq", "1e999"},
                                           {"tone", "--freq", "440 "},
                                           {"tone", "--freq", "24001"},
                                           {"tone", "--freq", "440", "--freq", "440"},
                                           {"tone", "--amp", "1.1"},
                                           {"tone", "--duration", "0"},
                                           {"tone", "--duration", "604801"},
                                           {"tone", "--rate", "7999"},
                                           {"tone", "--rate", "384001"},
                                           {"tone", "--rate", "48000.5"},
                                           {"tone", "--rate", "4294967296"},
                                           {"tone", "--channels", "0"},
                                           {"tone", "--channels", "9"},
                                           {"tone", "--format", "u8"},
                                           {"tone", "--format", "s16 f32"},
                                           {"tone", "--backend", "alsa"},
                                           {"tone", "--volume", "1"},
                                           {"devices", "x"},
                                           {"devices", "--dir", "up"},
                                           {"devices", "--dir", ""},
                                           {"play"},
                                           {"play", ""},
                                           {"play", "a.wav", "b.wav"},
                                           {"play", "a.wav", "--volume", "17"},
                                           {"play", "a.wav", "--device", ""},
                                           {"record"},
                                           {"record", "x.wav", "--silence", "--backend", "null"},
                                           {"record", "x.wav", "--format", "u8"},
                                           {"convert", "a.wav"},
                                           {"convert", "a.wav", "b.wav", "c.wav"},
                                           {"convert", "a.wav", "b.wav", "--quality", "best"},
                                           {"convert", "a.wav", "b.wav", "--duration", "1"},
                                           {"inspect"},
                                           {"inspect", "-"}};
    size_t i;
    CHECK(run((char *)0) == 2 && !said[0] && strstr(complained, "--help"));
    CHECK(run("--json", (char *)0) == 2 && json("false") && is("code", "-1") && num("error") == 0);
    for (i = 0; i < sizeof WRONG / sizeof *WRONG; i++) {
        const char *const *w = WRONG[i];
        const char *a[7] = {0};
        int n;
        for (n = 0; n < 7 && w[n]; n++) a[n] = w[n];
        if (!CHECK(run(a[0], a[1], a[2], a[3], a[4], a[5], a[6], (char *)0) == 2 && !said[0] && !strncmp(complained, "acuens-audio: ", 14))) printf("case %u: %s\n", (unsigned)i, a[0]);
        for (; n > 1; n--) a[n] = a[n - 1];
        a[1] = "--json";
        if (!CHECK(run(a[0], a[1], a[2], a[3], a[4], a[5], a[6], (char *)0) == 2 && json("false") && is("code", "-1"))) printf("case %u: %s: %s\n", (unsigned)i, a[0], said);
    }
    /* --json is an option like the others: once, not after --, not where another one wants its value */
    CHECK(run("tone", "--bogus", "--json", (char *)0) == 2 && json("false") && run("tone", "--freq", "x", "--json", (char *)0) == 2 && json("false"));
    CHECK(run("--json", "--version", "--json", (char *)0) == 2 && json("false") && run("--json", "devices", "--backend", "null", "--json", (char *)0) == 2 && json("false"));
    CHECK(run("devices", "--json", "--json", (char *)0) == 2 && json("false") && run("--json", "--json", (char *)0) == 2 && json("false"));
    CHECK(run("tone", "--freq", "--json", (char *)0) == 2 && !said[0] && complained[0] && run("tone", "--out", "--json", "--duration", "0", (char *)0) == 2 && !said[0] && complained[0]);
    CHECK(run("--version", "--", "--json", (char *)0) == 2 && !said[0] && complained[0]);
    CHECK(run("--", "--json", (char *)0) == 2 && !said[0] && strstr(complained, "no such command: --"));
    CHECK(run("--version", "extra", "--json", (char *)0) == 2 && json("false") && strstr(said, "many: extra\"") && run("--json", "--help", "extra", (char *)0) == 2 && json("false") && strstr(said, "many: extra\""));
    CHECK(run("--selftest", "--json", "extra", "more", (char *)0) == 2 && json("false") && strstr(said, "many: extra\"") && run("--help", "extra", "more", (char *)0) == 2 && strstr(complained, "many: extra"));
    CHECK(run("--version", (char *)0) == 0 && !strcmp(said, "acuens-audio " AAUD_VERSION "\n") && !complained[0]);
    CHECK(run("--version", "--json", (char *)0) == 0 && json("true") && run("--json", "--version", (char *)0) == 0 && json("true"));
    CHECK(run("--help", (char *)0) == 0 && strstr(said, "\n  devices ") && strstr(said, "\n  play ") && strstr(said, "\n  record ") && strstr(said, "\n  tone "));
    CHECK(strstr(said, "\n  convert ") && strstr(said, "\n  inspect ") && strstr(said, "Exit status") && !strchr(said, '\t'));
    CHECK(run("--selftest", (char *)0) == 0 && strstr(said, "checks passed") && run("--selftest", "--json", (char *)0) == 0 && json("true") && num("checks") > 200);
}

static void test_list(void) {
    CHECK(run("devices", "--backend", "null", "--json", (char *)0) == 0 && json("true") && is("count", "6") && is("command", "\"devices\""));
    CHECK(strstr(said, "{\"id\":\"null:44100\",\"name\":\"") && strstr(said, "\"dir\":\"loopback\",\"backend\":\"null\",\"default\":true,\"rate\":"));
    CHECK(run("devices", "--backend", "null", "--dir", "capture", "--json", (char *)0) == 0 && json("true") && is("count", "2") && !strstr(said, "\"play\""));
    CHECK(run("devices", "--backend", "null", "--dir", "all", (char *)0) == 0 && strstr(said, "play     * ") && strstr(said, "null:44100\n") && !complained[0]);
}

/* ---------------------------------------------------------------- files that go in and out */

#define MOST ((size_t)1 << 20)
static uint8_t disk[MOST];

/* a WAV file of the working directory as floats, for aaud_free */
static float *wav(const char *path, aaud_wav_info *w) {
    float *pcm = 0;
    size_t n = load(path, disk, MOST), frames = 0;
    CHECK(n && n < MOST && !aaud_wav_decode_f32(disk, n, w, &pcm, &frames) && !w->truncated && !w->streamed);
    if (pcm) return pcm;
    printf("%s is not a WAV file\n", path);
    exit(1);
}

/* the samples of two files of the working directory are the same bytes; their headers may differ */
static int same_sound(const char *path, const uint8_t *bytes, size_t len) {
    aaud_wav_info a, b;
    size_t n = load(path, disk, MOST);
    return !aaud_wav_probe(disk, n, &a) && !aaud_wav_probe(bytes, len, &b) && a.fmt == b.fmt && a.rate == b.rate && a.channels == b.channels && a.data_bytes == b.data_bytes &&
           !a.truncated && !a.streamed && !memcmp(disk + a.data_offset, bytes + b.data_offset, (size_t)a.data_bytes);
}

static void test_tones(void) {
    aaud_wav_info w;
    float *a, *b = (float *)need(24000 * 6 * sizeof(float));
    const char *path = in_work("tone.wav");
    CHECK(run("tone", "--out", path, "--freq", "1000", "--amp", "0.5", "--duration", "0.5", "--channels", "6", "--format", "f32", "--json", (char *)0) == 0);
    CHECK(json("true") && is("frames", "24000") && is("duration", "0.5") && is("rate", "48000") && is("channels", "6") && is("format", "\"f32\"") && is("freq", "1000") && is("interrupted", "false"));
    a = wav(path, &w);
    aaud_tone_gen(b, 6, 24000, 48000, 1000, 0.5f, 0);
    CHECK(w.frames == 24000 && w.channels == 6 && w.channel_mask == 0x3f && !memcmp(a, b, 24000 * 6 * sizeof(float)));
    aaud_free(a);
    CHECK(run("inspect", path, "--json", (char *)0) == 0 && json("true") && is("container", "\"RIFF\"") && is("frames", "24000") && is("bits", "32") && is("channel_mask", "63"));
    CHECK(num("file_bytes") == num("data_offset") + num("data_bytes") && is("streamed", "false") && is("truncated", "false"));
    CHECK(run("inspect", path, (char *)0) == 0 && !strncmp(said, "RIFF, f32, 48000 Hz, 6 ch, 0.500 s, 24000 frames\n", 49));
    CHECK(run("tone", "--out", path, "--rate", "8000", "--channels", "1", "--duration", "0.001", (char *)0) == 0);
    a = wav(path, &w);
    CHECK(w.frames == 8 && w.fmt == AAUD_FMT_S16 && w.rate == 8000);
    aaud_free(a);
    CHECK(run("tone", "--backend", "null", "--duration", "60", "--json", (char *)0) == 0 && json("true") && is("backend", "\"null\"") && is("frames", "2880000") && is("xruns", "0"));
    free(b);
}

/* what the program converts in blocks is what the library makes of the whole */
static void test_conversions(void) {
    static const char *const QUALITY[3] = {"linear", "cubic", "sinc"};
    static const char *const FMT[5] = {"f32", "s16", "s24", "s32", "u8"};
    enum { N = 20000 };
    const char *from = in_work("from.wav"), *to = in_work("to.wav"), *back = in_work("back.wav");
    int16_t *raw = (int16_t *)need(N * 4);
    float *x = (float *)need(N * 2 * sizeof(float)), *want = (float *)need(N * 4 * sizeof(float)), *got;
    uint8_t *bytes = 0;
    aaud_wav_info w;
    aaud_resampler *rs;
    size_t len = 0, n, rest, first;
    int i;
    for (i = 0; i < 2 * N; i++) raw[i] = (int16_t)rnd();
    CHECK(!aaud_wav_encode(raw, 44100, 2, AAUD_FMT_S16, N, &bytes, &len));
    save(from, bytes, len);
    for (i = 0; i < 5; i++) { /* to a wider format and back: the same file */
        CHECK(run("convert", from, to, "--format", FMT[i], "--json", (char *)0) == 0 && json("true") && is("frames", "20000") && num("input_frames") == N && is("truncated", "false") && !strstr(said, "quality"));
        CHECK(run("convert", to, back, "--format", "s16", (char *)0) == 0 && same_sound(back, bytes, len) == (i != 4));
    }
    aaud_convert(raw, AAUD_FMT_S16, x, AAUD_FMT_F32, 2 * N, 0);
    for (i = 0; i < 3; i++) {
        CHECK(run("convert", from, to, "--rate", "48000", "--format", "f32", "--quality", QUALITY[i], "--json", (char *)0) == 0 && json("true") && strstr(said, QUALITY[i]));
        CHECK(!aaud_resampler_create(44100, 48000, 2, i, &rs) && !aaud_resampler_process(rs, x, N, want, 2 * N, &first) && !aaud_resampler_flush(rs, want + 2 * first, 2 * N - first, &rest));
        aaud_resampler_destroy(rs);
        got = wav(to, &w);
        n = (size_t)w.frames;
        CHECK(n == first + rest && num("frames") == (double)n && w.rate == 48000 && !memcmp(got, want, n * 2 * sizeof(float)));
        aaud_free(got);
    }
    CHECK(run("convert", from, to, "--channels", "1", "--format", "f32", (char *)0) == 0);
    got = wav(to, &w);
    aaud_remix(x, 2, want, 1, N);
    CHECK(w.channels == 1 && w.rate == 44100 && !memcmp(got, want, N * sizeof(float)));
    aaud_free(got);
    CHECK(run("convert", from, to, "--channels", "8", "--rate", "384000", "--format", "s24", (char *)0) == 0 && run("inspect", to, "--json", (char *)0) == 0 && json("true") && is("channels", "8"));
    CHECK(run("convert", from, to, "--format", "u8", "--dither", (char *)0) == 0 && load(to, disk, MOST) > 2 * N && run("convert", from, back, "--format", "u8", (char *)0) == 0);
    n = load(back, want, 4 * N * sizeof(float));
    CHECK(n > 2 * N && memcmp(want, disk, n) != 0);
    /* a file is never its own input */
    CHECK(run("convert", from, from, "--json", (char *)0) == 2 && json("false") && load(from, disk, MOST) == len && !memcmp(disk, bytes, len));
    aaud_free(bytes);
    free(raw);
    free(x);
    free(want);
}

static void test_bad_files(void) {
    const char *path = in_work("bad.wav"), *to = in_work("never.wav");
    uint8_t *bytes = 0, *big;
    static const int16_t FEW[200] = {1, 2, 3};
    size_t len = 0;
    remove(to);
    CHECK(run("inspect", in_work("not there.wav"), "--json", (char *)0) == 1 && json("false") && is("code", "-7"));
    CHECK(run("inspect", work, (char *)0) == 1 && !said[0] && complained[0]); /* a directory */
    CHECK(run("convert", in_work("from.wav"), in_work("no such dir/x.wav"), "--json", (char *)0) == 1 && json("false") && is("code", "-7"));
    save(path, "RIFF\0\0\0\0WAVEfmt ", 16);
    CHECK(run("inspect", path, "--json", (char *)0) == 1 && json("false") && is("code", "-6"));
    CHECK(run("convert", path, to, (char *)0) == 1 && !load(to, disk, MOST) && run("play", path, "--backend", "null", (char *)0) == 1);
    save(path, "", 0);
    CHECK(run("inspect", path, "--json", (char *)0) == 1 && json("false") && is("code", "-6"));
    CHECK(!aaud_wav_encode(FEW, 48000, 2, AAUD_FMT_S16, 100, &bytes, &len));
    save(path, bytes, len - 201); /* cut */
    CHECK(run("inspect", path, "--json", (char *)0) == 0 && json("true") && is("truncated", "true") && is("frames", "49"));
    CHECK(run("play", path, "--backend", "null", "--json", (char *)0) == 0 && json("true") && is("truncated", "true") && is("frames", "49") && is("xruns", "0"));
    CHECK(run("convert", path, to, "--json", (char *)0) == 0 && json("true") && is("truncated", "true") && is("frames", "49"));
    /* 300000 bytes of something else before the format */
    big = (uint8_t *)need(300008 + len);
    memcpy(big, bytes, 12);
    memcpy(big + 12, "LIST\xe0\x93\x04\0", 8);
    memcpy(big + 300020, bytes + 12, len - 12);
    save(path, big, 300008 + len);
    CHECK(run("inspect", path, "--json", (char *)0) == 0 && json("true") && is("frames", "100") && num("data_offset") == 300008 + (double)len - 400);
    CHECK(run("convert", path, to, (char *)0) == 0 && same_sound(to, bytes, len));
    free(big);
    /* no sound at all */
    aaud_free(bytes);
    CHECK(!aaud_wav_encode(FEW, 48000, 2, AAUD_FMT_S16, 0, &bytes, &len));
    save(in_work("empty.wav"), bytes, len);
    CHECK(run("convert", in_work("empty.wav"), to, "--rate", "44100", "--json", (char *)0) == 0 && json("true") && is("frames", "0"));
    CHECK(run("convert", in_work("empty.wav"), to, (char *)0) == 0 && same_sound(to, bytes, len));
    CHECK(run("play", in_work("empty.wav"), "--backend", "null", "--json", (char *)0) == 0 && json("true") && is("frames", "0"));
    aaud_free(bytes);
}

/* names as people give them */
static void test_file_names(void) {
    static const char *const NAME[] = {"with space.wav", "T\xC3\xB6ne \xE9\x9F\xB3 \xF0\x9F\x8E\xB5.wav", "--json"
#ifndef _WIN32
                                       ,
                                       "a \"b\" \\ c.wav", "line\nend\x01.wav", "\xff\xfe.wav"
#endif
    };
    size_t i;
    for (i = 0; i < sizeof NAME / sizeof *NAME; i++) {
        const char *path = in_work(NAME[i]);
        if (!CHECK(run("tone", "--out", path, "--duration", "0.01", "--json", (char *)0) == 0 && json("true") && load(path, disk, MOST) > 1000)) printf("%s", said);
        CHECK(run("inspect", "--json", "--", path, (char *)0) == 0 && json("true") && is("frames", "480"));
        if (NAME[i][0] == 'T') CHECK(strstr(said, NAME[i]) != 0);
        if (NAME[i][0] == 'l') CHECK(strstr(said, "line\\u000aend\\u0001.wav") != 0);
        remove(path);
    }
    CHECK(run("inspect", "--", "--json", (char *)0) == 1 && !said[0] && strstr(complained, ": --json"));
}

static void test_recordings(void) {
    const char *path = in_work("rec.wav");
    aaud_wav_info w;
    float *x, *y = (float *)need(24000 * 2 * sizeof(float));
    int status;
    CHECK(run("record", path, "--backend", "null", "--duration", "0.5", "--format", "f32", "--json", (char *)0) == 0 && json("true") && is("frames", "24000") && is("dir", "\"capture\""));
    CHECK(close_to(num("peak_dbfs"), -12.0412, 0.001) && close_to(num("rms_dbfs"), -15.0515, 0.001) && is("xruns", "0"));
    x = wav(path, &w);
    aaud_tone_gen(y, 2, 24000, 48000, 440, 0.25f, 0);
    CHECK(w.frames == 24000 && !memcmp(x, y, 24000 * 2 * sizeof(float)));
    aaud_free(x);
    free(y);
    CHECK(run("record", path, "--backend", "null", "--device", "null:44100", "--rate", "16000", "--channels", "1", "--format", "s24", "--duration", "0.25", "--json", (char *)0) == 0);
    CHECK(json("true") && is("frames", "4000") && is("format", "\"s24\"") && close_to(num("peak_dbfs"), -12.04, 0.02));
    CHECK(run("record", path, "--backend", "null", "--loopback", "--silence", "--duration", "0.3", "--json", (char *)0) == 0 && json("true") && is("frames", "14400") && is("peak_dbfs", "-200"));
    CHECK(run("record", path, "--backend", "null", "--loopback", "--duration", "0.3", "--json", (char *)0) == 0 && json("true") && is("frames", "0")); /* nothing was played */
    CHECK(run("record", path, "--backend", "null", "--device", "x", "--duration", "1", "--json", (char *)0) == 3 && json("false") && is("code", "-3"));
    CHECK(run("play", path, "--backend", "null", "--device", "x", (char *)0) == 3 && !said[0]);
    CHECK(run("tone", "--out", path, "--duration", "0.1", (char *)0) == 0 && run("play", path, "--backend", "null", "--device", "null:44100", "--volume", "2.5", "--json", (char *)0) == 0 && json("true"));
    CHECK(is("frames", "4800") && is("xruns", "0") && is("backend", "\"null\"") && is("format", "\"s16\""));
    /* without a duration, until it is interrupted (Windows: killed, which leaves a file of unknown length) */
    remove(path);
    status = run_until(path, "record", path, "--backend", "null", "--json", (char *)0);
#ifdef _WIN32
    CHECK(status == 99);
#else
    CHECK(status == 0 && json("true") && is("interrupted", "true"));
#endif
    CHECK(run("inspect", path, "--json", (char *)0) == 0 && json("true") && num("frames") > 1000 && num("frames") < 48000 * 60);
#ifdef _WIN32
    CHECK(is("streamed", "true"));
#endif
#ifdef __linux__
    CHECK(run("into /dev/full", "--version", (char *)0) == 1);
    CHECK(run("tone", "--out", "/dev/full", "--duration", "1", "--json", (char *)0) == 1 && json("false") && is("code", "-7"));
#endif
}

static void group_cli(void) {
    test_words();
    test_list();
    test_tones();
    test_conversions();
    test_bad_files();
    test_file_names();
    test_recordings();
}

/* ---------------------------------------------------------------- the devices of this computer: it may have none */

static void group_real(void) {
    int devices = run("devices", "--json", (char *)0), status;
    CHECK((devices == 0 && json("true") && num("count") >= 1) || (devices == 3 && json("false") && is("code", "-3")));
    if (devices) printf("real: no sound device here: exit status 3, as it should be\n");
    else printf("real: %g devices\n", num("count"));
    status = run("tone", "--backend", "auto", "--duration", "0.2", "--amp", "0.02", "--json", (char *)0);
    CHECK((status == 0 && json("true") && is("frames", "9600") && !is("backend", "\"null\"")) || (status == 3 && json("false")));
    printf("real: tone: %s", said);
    status = run("record", in_work("rec.wav"), "--loopback", "--silence", "--duration", "0.5", "--json", (char *)0);
    CHECK((status == 0 && json("true") && is("frames", "24000")) || (status == 3 && json("false")));
    printf("real: loopback: %s", said);
}

/* ---------------------------------------------------------------- bench: how many seconds of 48000 Hz stereo in one */

enum { BENCH = 48000 };
static float bench_in[2 * BENCH], bench_out[2 * 2 * BENCH];
static uint8_t bench_raw[2 * BENCH * 4];
static aaud_resampler *bench_rs;

static void bench_convert(void) { aaud_convert(bench_in, AAUD_FMT_F32, bench_raw, AAUD_FMT_S16, 2 * BENCH, 0); }
static void bench_remix(void) { aaud_remix(bench_in, 2, bench_out, 1, BENCH); }
static void bench_meter(void) {
    aaud_meter_info m;
    aaud_meter(bench_in, 2, BENCH, &m);
}
static void bench_limit(void) {
    memcpy(bench_out, bench_in, sizeof bench_in);
    aaud_limit(bench_out, 2, BENCH, 0.5f);
}
static void bench_resample(void) {
    size_t n;
    aaud_resampler_process(bench_rs, bench_in, BENCH, bench_out, 2 * BENCH, &n);
}

static void bench(const char *name, void (*fn)(void)) {
    uint64_t t0 = aaud__now_ns(), t;
    int n = 0;
    do {
        fn();
        n++;
        t = aaud__now_ns() - t0;
    } while (t < 300000000u);
    printf("bench: %-32s %8.0f times real time\n", name, n * 1e9 / (double)t);
}

static void group_bench(void) {
    static const char *const NAME[3] = {"resample 48000 to 44100, linear", "resample 48000 to 44100, cubic", "resample 48000 to 44100, sinc"};
    int i;
    for (i = 0; i < 2 * BENCH; i++) bench_in[i] = frnd();
    bench("f32 to s16", bench_convert);
    bench("2 channels to 1", bench_remix);
    bench("meter", bench_meter);
    bench("limit", bench_limit);
    for (i = 0; i < 3; i++) {
        CHECK(!aaud_resampler_create(48000, 44100, 2, i, &bench_rs));
        bench(NAME[i], bench_resample);
        aaud_resampler_destroy(bench_rs);
    }
}

static int cli_main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    uint8_t seed[2048];
    char path[512];
    int k;
    if (argc == 2 && !strcmp(what, "bench")) {
        group_bench();
        return 1;
    }
    if (argc == 3 && !strcmp(what, "seeds")) {
        for (k = 0; k < SEEDS; k++) {
            snprintf(path, sizeof path, "%s/seed%d", argv[2], k);
            save(path, seed, make_seed(k, seed));
        }
        return 1;
    }
    if (argc != 4 || (strcmp(what, "cli") != 0 && strcmp(what, "real") != 0)) return 0;
    program = argv[2];
#ifdef _WIN32
    if (GetFullPathNameA(program, sizeof path, path, 0)) program = path; /* CreateProcess looks for no a/b.exe */
#endif
    work = argv[3];
    make_dir(work);
    snprintf(out_path, sizeof out_path, "%s", in_work("out.txt"));
    snprintf(err_path, sizeof err_path, "%s", in_work("err.txt"));
    if (what[0] == 'c') group_cli();
    else group_real();
    return 1;
}
