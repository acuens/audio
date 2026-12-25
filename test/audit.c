/*
 * audit.c - the rules of this repository, checked by a program that needs nothing but a C compiler. build.sh makes it
 * and calls it:
 *
 *   audit self                                  the rules themselves: what is wrong on purpose has to be found
 *   audit source FILES                          layout, text, C, headers, build.sh, limits, documents; FILES: one a line
 *   audit program linux|macos|windows gcc|clang EXE   size, hardening, what it links
 *   audit library AR                            its symbols
 *   audit wasm FILE                             size, no import, exports, stack and memory
 *   audit workflows CI RELEASE
 *   audit privacy FILES HISTORY PEOPLE REMOTES 1|0    1: also who made the commits and where the repository is
 *
 * Run it in the root of the repository. Exit status: 0 all is well, 1 something is not, 2 wrong arguments.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the size of a stripped program in bytes, at most; build.sh and AGENTS.md say the same */
static const struct {
    const char *name, *os, *compiler;
    long bytes;
} SIZES[] = {{"MAX_WIN_GCC", "windows", "gcc", 95000},   {"MAX_WIN_CLANG", "windows", "clang", 105000}, {"MAX_LINUX_GCC", "linux", "gcc", 85000},
             {"MAX_LINUX_CLANG", "linux", "clang", 95000}, {"MAX_MACOS", "macos", 0, 105000},             {"MAX_WASM", "wasm", 0, 48000}};
#define COUNT(a) (sizeof(a) / sizeof *(a))

static int checks, failed, muted;
static const char *about = "";

static int ok(int good, const char *fmt, ...) {
    va_list args;
    checks++;
    if (good) return 1;
    failed++;
    if (muted) return 0;
    printf("FAILED %s: ", about);
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
    return 0;
}

/* ---------------------------------------------------------------- bytes and text */

typedef struct blob {
    uint8_t *p; /* a NUL follows */
    size_t n;
} blob;

static void *need(size_t n) {
    void *p = calloc(n + 1, 1);
    if (!p) {
        printf("audit: out of memory\n");
        exit(1);
    }
    return p;
}

static blob load(const char *path) {
    FILE *f = fopen(path, "rb");
    blob b = {0, 0};
    long n = f && !fseek(f, 0, SEEK_END) ? ftell(f) : -1;
    ok(n >= 0, "%s cannot be read", path);
    b.p = (uint8_t *)need(n > 0 ? (size_t)n : 0);
    if (n > 0 && !fseek(f, 0, SEEK_SET)) b.n = fread(b.p, 1, (size_t)n, f);
    if (f) fclose(f);
    return b;
}
static char *text_of(const char *path) { return (char *)load(path).p; }

/* every number of a binary is read through here: outside of it there is only 0, and that is noted */
static int outside;
static uint64_t rd(const blob *b, uint64_t at, int bytes) {
    uint64_t v = 0;
    int i;
    if (at > b->n || (uint64_t)bytes > b->n - at) {
        outside = 1;
        return 0;
    }
    for (i = 0; i < bytes; i++) v |= (uint64_t)b->p[at + (uint64_t)i] << 8 * i;
    return v;
}
static const char *str(const blob *b, uint64_t at) {
    if (at < b->n) return (const char *)b->p + at;
    outside = 1;
    return "";
}

static int is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static int starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }
static int ends(const char *s, const char *with) { return strlen(s) >= strlen(with) && !strcmp(s + strlen(s) - strlen(with), with); }

static const char *find_word(const char *s, const char *word) {
    const char *p = s;
    size_t n = strlen(word);
    while ((p = strstr(p, word)) != 0) {
        if ((p == s || !is_word(p[-1])) && !is_word(p[n])) return p;
        p += n;
    }
    return 0;
}

/* the next line of *at, without its end, cut to cap; 0 at the end of the text */
static int line_of(const char **at, char *line, size_t cap) {
    size_t n = strcspn(*at, "\n"), k = n < cap - 1 ? n : cap - 1;
    if (!**at) return 0;
    memcpy(line, *at, k);
    line[k] = 0;
    *at += n + ((*at)[n] == '\n');
    return 1;
}

/* the names of a list, one a line or with spaces between them */
typedef struct names {
    char (*at)[128];
    size_t n;
} names;

static void add_name(names *l, const char *s, size_t n) {
    if (l->n % 256 == 0) {
        char(*more)[128] = (char(*)[128])realloc(l->at, (l->n + 256) * sizeof *l->at);
        if (!more) exit(1);
        l->at = more;
    }
    if (n > 127) n = 127;
    memcpy(l->at[l->n], s, n);
    l->at[l->n++][n] = 0;
}
static int has(const names *l, const char *s) {
    size_t i;
    for (i = 0; i < l->n; i++)
        if (!strcmp(l->at[i], s)) return 1;
    return 0;
}
static names names_in(const char *s) {
    names l = {0, 0};
    while (*(s += strspn(s, " \r\n"))) {
        size_t n = strcspn(s, " \r\n");
        add_name(&l, s, n);
        s += n;
    }
    return l;
}

/* C without its comments and without what is inside of its strings */
static char *bare_c(const char *s) {
    char *out = (char *)need(strlen(s)), *to = out;
    while (*s) {
        if (s[0] == '/' && s[1] == '*') {
            for (s += 2; *s && !(s[0] == '*' && s[1] == '/'); s++)
                if (*s == '\n') *to++ = '\n';
            if (*s) s += 2;
            *to++ = ' ';
        } else if (*s == '"' || *s == '\'') {
            char quote = *s;
            *to++ = *s++;
            while (*s && *s != quote && *s != '\n') s += s[0] == '\\' && s[1] ? 2 : 1;
            if (*s == quote) *to++ = *s++;
        } else {
            *to++ = *s++;
        }
    }
    return out;
}

/* the functions that the public header declares */
static names public_functions(const char *header) {
    char *bare = bare_c(header), *p;
    names l = {0, 0};
    for (p = bare; *p;) {
        size_t n = strspn(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
        if (!n) {
            p++;
            continue;
        }
        if (starts(p, "aaud_") && p[n] == '(') add_name(&l, p, n);
        p += n;
    }
    free(bare);
    return l;
}

/* ---------------------------------------------------------------- text files */

static void check_text(const char *name, const blob *b) {
    size_t i, line = 1, ascii = 1, blanks = 0, tabs = 0;
    int chinese = starts(name, "README"); /* each names the other in its own language */
    about = name;
    for (i = 0; i < b->n; i++) {
        uint8_t c = b->p[i];
        if (c >= 0x80 && !chinese) ascii = 0;
        if (c == '\r' || c == 0) ascii = 0;
        if (c == '\t') tabs++;
        if (c == '\n') {
            if (i && (b->p[i - 1] == ' ' || b->p[i - 1] == '\t')) blanks = line;
            line++;
        }
    }
    ok(ascii != 0, "has bytes that are not ASCII, a NUL or a CR");
    ok(!tabs, "has %u tabs", (unsigned)tabs);
    ok(!blanks, "has blanks at the end of line %u", (unsigned)blanks);
    ok(b->n > 1 && b->p[b->n - 1] == '\n' && b->p[b->n - 2] != '\n', "does not end with one line feed");
    ok(!find_word((char *)b->p, "TO" "DO") && !find_word((char *)b->p, "FIX" "ME") && !strstr((char *)b->p, "<<<<" "<<<"), "has something that is still to be done");
}

/* ---------------------------------------------------------------- C */

static const char *const LIBM[] = {"acos",  "asin",  "atan",  "atan2",     "cos",  "sin",    "tan",   "cosh",  "sinh",      "tanh",     "exp",  "exp2", "expm1",
                                   "log",   "log10", "log2",  "log1p",     "pow",  "sqrt",   "cbrt",  "hypot", "fabs",      "fmod",     "ceil", "floor", "round",
                                   "trunc", "rint",  "lrint", "nearbyint", "frexp", "ldexp", "modf",  "fmin",  "fmax",      "fma",      "llrint", "lround", "copysign"};
static const char *const NEVER[] = {"wchar_t", "_GNU_SOURCE", "memory_order_relaxed", "__ATOMIC_RELAXED", "alloca", "gets", "strcpy", "strcat", "sprintf", "vsprintf",
                                    "strtok",  "atoi",        "atof",                 "system",           "popen",  "tmpnam", "setjmp", "longjmp"};

/* words of C++: the newest clang refuses them as names under -Wc++-compat */
static const char *const FOREIGN_WORD[] = {"this", "new", "delete", "class", "template", "typename", "private", "public", "protected", "operator", "and", "or", "not", "xor", "compl", "bitand", "bitor",
                                           "try", "catch", "throw", "virtual", "friend", "using", "namespace", "explicit", "export", "mutable", "bool", "true", "false", "nullptr", "constexpr", "noexcept",
                                           "decltype", "concept", "requires", "static_assert", "thread_local", "alignas", "alignof", "typeid", "typeof", "asm", "char16_t", "char32_t", "char8_t"};

/* what each file may include; everything else is a decision, and is made here */
static const struct {
    const char *file, *allowed;
} INCLUDES[] = {{"include/acuens_audio.h", "stddef.h stdint.h"},
                {"src/aaud_internal.h", "acuens_audio.h string.h stdlib.h"},
                {"src/aaud_core.c", "aaud_internal.h pthread.h signal.h time.h"},
                {"src/aaud_dsp.c", "aaud_internal.h"},
                {"src/aaud_wav.c", "aaud_internal.h"},
                {"src/aaud_null.c", "aaud_internal.h"},
                {"src/aaud_wasm.c", "aaud_internal.h"},
                {"src/aaud_win.c", "aaud_internal.h stdio.h windows.h"},
                {"src/aaud_linux.c", "aaud_internal.h dlfcn.h errno.h stdarg.h stdlib.h"},
                {"src/aaud_mac.c", "aaud_internal.h dlfcn.h"},
                {"src/aaud_cli.c", "aaud_internal.h signal.h stdarg.h stdio.h stdlib.h fcntl.h io.h sys/stat.h sys/types.h"},
                {"test/*", "aaud_internal.h fake_system.h cli_test.h wasm_run.h stdarg.h stddef.h stdint.h stdio.h stdlib.h string.h windows.h dlfcn.h errno.h signal.h "
                           "sys/stat.h sys/types.h sys/wait.h unistd.h"}};

static void check_c(const char *name, const char *s) {
    char *bare = bare_c(s), line[1024], word[64];
    const char *p;
    size_t i, k;
    about = name;
    for (i = 0; i < COUNT(NEVER); i++) ok(!find_word(bare, NEVER[i]) || starts(name, "test/"), "uses %s", NEVER[i]);
    for (i = 0; i < COUNT(FOREIGN_WORD); i++) ok(!find_word(bare, FOREIGN_WORD[i]), "has the name %s, a word of C++", FOREIGN_WORD[i]);
    for (i = 0; i < COUNT(LIBM); i++) {
        for (k = 0; k < 3; k++) { /* sin sinf sinl */
            snprintf(word, sizeof word, "%s%s", LIBM[i], k == 0 ? "" : k == 1 ? "f" : "l");
            p = find_word(bare, word);
            ok(!p || p[strlen(word)] != '(', "calls %s of libm", word);
        }
    }
    for (i = 0; i < COUNT(INCLUDES) && strcmp(INCLUDES[i].file, name) != 0 && !(starts(name, "test/") && i == COUNT(INCLUDES) - 1); i++) {}
    if (ok(i < COUNT(INCLUDES), "is not in the table of includes")) {
        names allowed = names_in(INCLUDES[i].allowed);
        for (p = s; line_of(&p, line, sizeof line);) {
            char *at = line + strspn(line, " ");
            if (*at != '#') continue;
            at += 1 + strspn(at + 1, " ");
            if (!starts(at, "include")) continue;
            at += 7 + strspn(at + 7, " <\"");
            at[strcspn(at, ">\"")] = 0;
            ok(has(&allowed, at), "includes %s", at);
        }
        free(allowed.at);
    }
    free(bare);
}

/* ---------------------------------------------------------------- build.sh: POSIX and nothing more */

static void check_sh(const char *name, const char *s) {
    static const char *const FOREIGN[] = {"[[", "=(", "pipefail", "<<<", "<(", ">(", "&>", "|&", "$'", "${!", "+=", "BASH", "python", "powershell", "pwsh", "npm", "echo -e", "echo -n", " == ", "-lm ", ";;&"};
    static const char *const COMMAND[] = {"local ", "declare ", "typeset ", "function ", "source ", "let ", "shopt "};
    char line[2048];
    size_t i;
    int number = 0;
    const char *p = s;
    about = name;
    ok(starts(s, "#!/bin/sh\n"), "does not begin with #!/bin/sh");
    ok(strstr(s, "\nset -eu\n") != 0, "has no set -eu");
    while (line_of(&p, line, sizeof line)) {
        char *at = line + strspn(line, " "), *mark;
        number++;
        if (*at == '#') continue;
        mark = strstr(at, " # ");
        if (mark) *mark = 0;
        for (i = 0; i < COUNT(FOREIGN); i++) ok(!strstr(at, FOREIGN[i]) || strstr(at, "awk"), "line %d: %s is not POSIX sh, or not wanted", number, FOREIGN[i]);
        for (i = 0; i < COUNT(COMMAND); i++) ok(!starts(at, COMMAND[i]), "line %d: %sis not POSIX sh", number, COMMAND[i]);
        for (mark = strstr(at, "${"); mark; mark = strstr(mark + 2, "${")) {
            size_t n = 2 + strspn(mark + 2, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
            ok(!mark[n] || strchr("}:-#%?=+", mark[n]), "line %d: %.12s is not POSIX sh", number, mark);
        }
    }
}

/* ---------------------------------------------------------------- JSON */

static const char *json(const char *p) { /* past one value, NULL when it is none; white space before and after */
    char close = *(p += strspn(p, " \n")) == '{' ? '}' : ']';
    if (*p == '"') {
        for (p++; *p != '"'; p += *p == '\\' ? 2 : 1)
            if ((unsigned char)*p < 0x20 || (*p == '\\' && !strchr("\"\\/bfnrtu", p[1]))) return 0;
        p++;
    } else if (*p == '{' || *p == '[') {
        p++;
        p += strspn(p, " \n");
        while (*p != close) {
            if (close == '}') {
                p = *p == '"' ? json(p) : 0;
                if (!p || *p++ != ':') return 0;
            }
            p = json(p);
            if (!p || (*p != ',' && *p != close)) return 0;
            if (*p == ',') {
                p++;
                p += strspn(p, " \n");
                if (*p == close) return 0;
            }
        }
        p++;
    } else if (starts(p, "true") || starts(p, "null")) {
        p += 4;
    } else if (starts(p, "false")) {
        p += 5;
    } else {
        size_t n = strspn(p + (*p == '-'), "0123456789");
        if (!n) return 0;
        p += n + (*p == '-');
    }
    return p + strspn(p, " \n");
}

/* "NAME": number of a line; -1 when it is not there */
static long json_number(const char *s, const char *name) {
    char key[80];
    const char *p;
    snprintf(key, sizeof key, "\n  \"%s\": ", name);
    p = strstr(s, key);
    return p ? strtol(p + strlen(key), 0, 10) : -1;
}

/* the limits that the source has are those that the contract has, and the other way round */
static void check_limits(const char *contract, const char *source) {
    const char *p, *end = json(contract);
    char name[64];
    size_t n, lines = 0;
    int all = 0;
    about = "test/invariants.json";
    ok(end && !*end, "is not JSON");
    for (p = contract; *p; p++) lines += *p == '\n';
    ok(lines <= 80, "has %u lines, more than 80", (unsigned)lines);
    for (p = source; (p = strstr(p, "\n#define AAUD_M")) != 0;) {
        p += 9 + 5;
        n = strcspn(p, " \n(");
        if (n > 60 || (!starts(p, "MAX_") && !starts(p, "MIN_"))) continue;
        memcpy(name, p, n);
        name[n] = 0;
        ok(json_number(contract, name) == strtol(p + n, 0, 10), "%s is %ld, the source says %ld", name, json_number(contract, name), strtol(p + n, 0, 10));
        all++;
    }
    for (p = contract; (p = strstr(p, "\n  \"M")) != 0; p++) {
        char define[96];
        n = strcspn(p + 4, "\"");
        if (n > 60 || (!starts(p + 4, "MAX_") && !starts(p + 4, "MIN_"))) continue;
        snprintf(define, sizeof define, "\n#define AAUD_%.*s ", (int)n, p + 4);
        ok(strstr(source, define) != 0, "%.*s is not in the source", (int)n, p + 4);
        all--;
    }
    ok(!all, "has another number of limits than the source");
}

/* ---------------------------------------------------------------- the repository */

static const char *const LAYOUT =
    "include/acuens_audio.h src/aaud_internal.h src/aaud_core.c src/aaud_dsp.c src/aaud_wav.c src/aaud_null.c src/aaud_win.c src/aaud_linux.c src/aaud_mac.c "
    "src/aaud_wasm.c src/aaud_cli.c test/test_audio.c test/cli_test.h test/wasm_run.h test/fake_system.h test/fake_system.c test/fuzz_entry.c test/audit.c "
    "test/macos_decls.h test/invariants.json build.sh .github/workflows/ci.yml .github/workflows/release.yml AGENTS.md skills/acuens-audio/SKILL.md "
    "docs/ARCHITECTURE.md README.md README_CN.md CHANGELOG.md LICENSE .gitignore .gitattributes";

/* functions that need a system: the module does not have them */
static const char *const SYSTEM = "aaud_devices aaud_cfg_init aaud_open aaud_start aaud_stop aaud_close aaud_write aaud_read aaud_avail aaud_flush aaud_clock "
                                  "aaud_null_pump aaud_null_inject_disconnect";

static void check_layout(const names *files) {
    names want = names_in(LAYOUT);
    size_t i;
    about = "layout";
    for (i = 0; i < want.n; i++) ok(has(files, want.at[i]), "%s is missing", want.at[i]);
    for (i = 0; i < files->n; i++) ok(has(&want, files->at[i]), "%s does not belong here (no script, no other language, no dependency)", files->at[i]);
    free(want.at);
}

static void check_links(const char *name, const char *s, const names *files) {
    char path[300], link[256];
    size_t n;
    about = name;
    while ((s = strstr(s, "](")) != 0) {
        s += 2;
        n = strcspn(s, ")#");
        if (starts(s, "https://") || !n || n >= sizeof link) continue;
        memcpy(link, s, n);
        link[n] = 0;
        snprintf(path, sizeof path, "%s%s", starts(name, "docs/") && !starts(link, "../") ? "docs/" : "", starts(link, "../") ? link + 3 : link);
        ok(has(files, path), "links to %s, which is not there", link);
    }
}

/* what one place says and another has to know */
static void check_agreement(const char *header, const char *build) {
    names all = public_functions(header), system = names_in(SYSTEM), exports;
    char *tests = text_of("test/test_audio.c"), *module = text_of("test/wasm_run.h"), *changes = text_of("CHANGELOG.md"), *agents = text_of("AGENTS.md");
    char *skill = text_of("skills/acuens-audio/SKILL.md"), *readme = text_of("README.md"), *cli = text_of("src/aaud_cli.c"), *cn = text_of("README_CN.md");
    char want[128], *p, *end;
    long n;
    size_t i;
    about = "include/acuens_audio.h";
    ok(all.n > 35 && strstr(header, "extern \"C\"") && strstr(header, "#ifndef ACUENS_AUDIO_H\n"), "is not what it was");
    p = strstr(build, "\nEXPORTS=\"");
    if (!ok(p != 0, "build.sh has no EXPORTS")) return;
    end = strchr(p + 10, '"');
    if (end) *end = 0;
    exports = names_in(p + 10);
    for (i = 0; i < all.n; i++) {
        ok(has(&exports, all.at[i]) != has(&system, all.at[i]), "%s: the module exports it, or it needs a system", all.at[i]);
        ok(find_word(has(&system, all.at[i]) || !strstr(all.at[i], "wasm") ? tests : module, all.at[i]) != 0, "%s has no test", all.at[i]);
    }
    for (i = 0; i < exports.n; i++) ok(has(&all, exports.at[i]), "%s is exported, but not public", exports.at[i]);
    if (end) *end = '"';
    about = "sizes";
    for (i = 0; i < COUNT(SIZES); i++) {
        n = SIZES[i].bytes;
        snprintf(want, sizeof want, "\n%s=%ld\n", SIZES[i].name, n);
        ok(strstr(build, want) != 0, "build.sh has not%s", want);
        snprintf(want, sizeof want, "%ld,%03ld", n / 1000, n % 1000);
        ok(strstr(agents, want) != 0, "AGENTS.md does not say %s", want);
    }
    ok(strstr(build, "-Wl,--stack-first") && strstr(build, "--max-memory=4294901760"), "build.sh links the module another way");
    ok(strstr(build, "-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Wc++-compat -ffp-contract=off") != 0, "build.sh has other warnings");
    about = "version";
    p = strstr(header, "#define AAUD_VERSION \"");
    if (ok(p != 0, "the header has none")) {
        snprintf(want, sizeof want, "\n## v%.*s\n", (int)strcspn(p + 22, "\""), p + 22);
        ok(strstr(changes, want) && strstr(changes, "\n## ") == strstr(changes, want), "CHANGELOG.md does not begin with%s", want);
        snprintf(want, sizeof want, "\"version\": \"%.*s\"", (int)strcspn(p + 22, "\""), p + 22);
        p = text_of("test/invariants.json");
        ok(strstr(p, want) != 0, "test/invariants.json has another one");
        free(p);
    }
    about = "documents";
    ok(starts(skill, "---\nname: acuens-audio\ndescription: ") && strstr(skill, "\n---\n"), "SKILL.md has no front matter");
    for (p = strstr(cli, "OPTIONS[] = {"); p && (p = strstr(p, "{\"--")) != 0; p += 4) {
        snprintf(want, sizeof want, "%.*s", (int)strcspn(p + 2, "\""), p + 2);
        ok(strstr(skill, want) != 0, "SKILL.md does not know %s", want);
    }
    for (p = agents, n = 0; *p; p++) n += *p == '\n';
    ok(n <= 60, "AGENTS.md has %ld lines, more than 60", n);
    ok(strstr(readme, "](README_CN.md)") && strstr(cn, "](README.md)"), "the two README do not know each other");
    free(all.at), free(system.at), free(exports.at);
    free(tests), free(module), free(changes), free(agents), free(skill), free(readme), free(cli), free(cn);
}

static void check_source(const char *list) {
    char *s = text_of(list), *header = text_of("include/acuens_audio.h"), *build = text_of("build.sh"), *contract = text_of("test/invariants.json"),
         *internal = text_of("src/aaud_internal.h");
    names files = names_in(s);
    size_t i;
    check_layout(&files);
    for (i = 0; i < files.n; i++) {
        blob b = load(files.at[i]);
        check_text(files.at[i], &b);
        if (ends(files.at[i], ".c") || ends(files.at[i], ".h")) check_c(files.at[i], (char *)b.p);
        if (ends(files.at[i], ".md")) check_links(files.at[i], (char *)b.p, &files);
        free(b.p);
    }
    check_sh("build.sh", build);
    check_limits(contract, internal);
    check_agreement(header, build);
    free(s), free(header), free(build), free(contract), free(internal), free(files.at);
}

/* ---------------------------------------------------------------- programs */

static uint64_t pe_at(const blob *b, uint64_t rva) { /* where in the file */
    uint64_t pe = rd(b, 0x3c, 4), first = pe + 24 + rd(b, pe + 20, 2);
    unsigned i, n = (unsigned)rd(b, pe + 6, 2);
    for (i = 0; i < n; i++) {
        uint64_t s = first + 40 * i, from = rd(b, s + 12, 4);
        if (rva >= from && rva < from + rd(b, s + 16, 4)) return rva - from + rd(b, s + 20, 4);
    }
    return (uint64_t)-1;
}

static void check_pe(const blob *b) {
    uint64_t pe = rd(b, 0x3c, 4), opt = pe + 24, at;
    int i, imports = 0;
    ok(rd(b, 0, 2) == 0x5a4d && rd(b, pe, 4) == 0x4550 && rd(b, opt, 2) == 0x20b, "is no 64-bit PE file");
    ok((rd(b, pe + 4, 2) == 0x8664 || rd(b, pe + 4, 2) == 0xaa64) && rd(b, opt + 68, 2) == 3, "is for another machine, or no program of the console");
    ok((rd(b, opt + 70, 2) & 0x160) == 0x160, "lacks ASLR, high entropy or NX");
    ok(!rd(b, pe + 12, 4) && !rd(b, pe + 16, 4) && !rd(b, opt + 112 + 6 * 8, 4), "has symbols or debug information");
    ok(!rd(b, pe + 8, 4), "has the time of its making in it");
    ok(!rd(b, opt + 112 + 13 * 8, 4), "loads libraries late");
    at = pe_at(b, rd(b, opt + 112 + 8, 4));
    for (i = 0; i < 100 && !outside && rd(b, at + 20 * (uint64_t)i + 12, 4); i++) {
        const char *dll = str(b, pe_at(b, rd(b, at + 20 * (uint64_t)i + 12, 4)));
        ok(!strcmp(dll, "KERNEL32.dll") || starts(dll, "api-ms-win-crt-") || !strcmp(dll, "ucrtbase.dll"), "needs %.60s", dll);
        imports++;
    }
    ok(imports > 1 && imports < 20, "has %d imports", imports);
}

static uint64_t elf_at(const blob *b, uint64_t address) {
    uint64_t table = rd(b, 32, 8);
    unsigned i, n = (unsigned)rd(b, 56, 2);
    for (i = 0; i < n; i++) {
        uint64_t p = table + 56 * i, from = rd(b, p + 16, 8);
        if (rd(b, p, 4) == 1 && address >= from && address < from + rd(b, p + 32, 8)) return address - from + rd(b, p + 8, 8);
    }
    return (uint64_t)-1;
}

static void check_elf(const blob *b) {
    uint64_t table = rd(b, 32, 8), sections = rd(b, 40, 8), dynamic = 0, d, strings = 0, versions = 0, at;
    unsigned i, k, n = (unsigned)rd(b, 56, 2), relro = 0, interp = 0, stack = 0, both = 0, now = 0, pie = 0, bad = 0, libraries = 0, count = 0;
    ok(rd(b, 0, 4) == 0x464c457f && rd(b, 4, 2) == 0x102 && rd(b, 16, 2) == 3, "is no 64-bit ELF file that can lie anywhere");
    for (i = 0; i < n; i++) {
        uint64_t p = table + 56 * i, type = rd(b, p, 4), flags = rd(b, p + 4, 4);
        if (type == 2) dynamic = rd(b, p + 8, 8);
        interp |= type == 3;
        relro |= type == 0x6474e552;
        stack |= type == 0x6474e551 && !(flags & 1);
        both |= type == 1 && (flags & 3) == 3;
    }
    ok(interp && relro && stack && !both, "lacks PT_INTERP, RELRO or a stack that is not executable, or has a segment that can be written and run");
    for (d = dynamic; d && !outside && rd(b, d, 8); d += 16) {
        uint64_t tag = rd(b, d, 8), v = rd(b, d + 8, 8);
        if (tag == 5) strings = elf_at(b, v);
        if (tag == 0x6ffffffe) versions = elf_at(b, v);
        if (tag == 0x6fffffff) count = (unsigned)v;
        if (tag == 0x6ffffffb) now |= (unsigned)(v & 1), pie |= (v & 0x8000000) != 0;
        bad |= tag == 15 || tag == 29 || tag == 22; /* RPATH, RUNPATH, TEXTREL */
    }
    ok(now && pie && !bad, "lacks BIND_NOW or PIE, or has RPATH, RUNPATH or TEXTREL");
    for (d = dynamic; d && !outside && rd(b, d, 8); d += 16) {
        if (rd(b, d, 8) != 1) continue;
        ok(!strcmp(str(b, strings + rd(b, d + 8, 8)), "libc.so.6"), "needs %.60s", str(b, strings + rd(b, d + 8, 8)));
        libraries++;
    }
    ok(libraries == 1, "needs %u libraries", libraries);
    for (i = 0, at = versions; i < count && !outside; i++) {
        uint64_t aux = at + rd(b, at + 8, 4);
        for (k = (unsigned)rd(b, at + 2, 2); k && !outside; k--, aux += rd(b, aux + 12, 4)) {
            const char *v = str(b, strings + rd(b, aux + 8, 4));
            ok(starts(v, "GLIBC_2.") && strtol(v + 8, 0, 10) <= 34, "needs %.40s", v);
        }
        at += rd(b, at + 12, 4);
    }
    ok(count == 1, "has versions of %u libraries", count);
    for (i = 0; i < rd(b, 60, 2); i++) bad |= rd(b, sections + 64 * i + 4, 4) == 2;
    ok(!bad, "has a table of symbols");
}

static void check_macho(const blob *b) {
    uint64_t at = 32;
    unsigned i, libraries = 0, minimum = 0;
    ok(rd(b, 0, 4) == 0xfeedfacf && rd(b, 4, 4) == 0x100000c && rd(b, 12, 4) == 2 && (rd(b, 24, 4) & 0x200000), "is no program for ARM64 that can lie anywhere");
    for (i = 0; i < rd(b, 16, 4) && !outside; i++, at += rd(b, at + 4, 4)) {
        if (rd(b, at, 4) == 0x32) minimum = (unsigned)rd(b, at + 12, 4);
        if (rd(b, at, 4) != 0xc) continue;
        ok(!strcmp(str(b, at + rd(b, at + 8, 4)), "/usr/lib/libSystem.B.dylib"), "needs %.100s", str(b, at + rd(b, at + 8, 4)));
        libraries++;
    }
    ok(libraries == 1 && minimum && minimum <= 12u << 16, "needs %u libraries, or a macOS after 12", libraries);
}

static int contains(const blob *b, const char *s) {
    size_t i, n = strlen(s);
    for (i = 0; i + n <= b->n; i++)
        if (b->p[i] == (uint8_t)s[0] && !memcmp(b->p + i, s, n)) return 1;
    return 0;
}

static void check_program(const blob *b, const char *os, const char *compiler) {
    long most = 0;
    size_t i;
    outside = 0;
    for (i = 0; i < COUNT(SIZES); i++)
        if (!strcmp(SIZES[i].os, os) && (!SIZES[i].compiler || !strcmp(SIZES[i].compiler, compiler))) most = SIZES[i].bytes;
    ok(b->n <= (size_t)most, "has %lu bytes, more than %ld", (unsigned long)b->n, most);
    if (os[0] == 'w') check_pe(b);
    else if (os[0] == 'l') check_elf(b);
    else check_macho(b);
    ok(!outside, "is cut, or points outside of itself");
    ok(!contains(b, ":/" "home") && !contains(b, ":\\" "Users") && !contains(b, "/" "home/") && !contains(b, "src/aaud_"), "has a path of the computer that made it");
}

/* ---------------------------------------------------------------- the library */

/* the global symbols of an object: COFF, ELF or Mach-O */
static void symbols_of(const blob *b, names *defined, names *wanted) {
    uint64_t i, n, at, strings;
    char name[9] = {0};
    if (rd(b, 0, 4) == 0x464c457f) {
        uint64_t table = rd(b, 40, 8), link;
        for (i = 0; i < rd(b, 60, 2); i++) {
            uint64_t s = table + 64 * i;
            if (rd(b, s + 4, 4) != 2) continue;
            link = table + 64 * rd(b, s + 40, 4);
            strings = rd(b, link + 24, 8);
            for (at = rd(b, s + 24, 8), n = rd(b, s + 32, 8) / 24; n && !outside; n--, at += 24) {
                const char *sym = str(b, strings + rd(b, at, 4));
                if (rd(b, at + 4, 1) >> 4) add_name(rd(b, at + 6, 2) ? defined : wanted, sym, strlen(sym));
            }
        }
    } else if (rd(b, 0, 4) == 0xfeedfacf) {
        for (at = 32, n = rd(b, 16, 4); n && !outside && rd(b, at, 4) != 2; n--) at += rd(b, at + 4, 4);
        strings = rd(b, at + 16, 4);
        i = rd(b, at + 12, 4);
        for (at = rd(b, at + 8, 4); i && !outside; i--, at += 16) {
            const char *sym = str(b, strings + rd(b, at, 4));
            if (!(rd(b, at + 4, 1) & 1)) continue;
            sym += *sym == '_';
            add_name(rd(b, at + 4, 1) & 0xe ? defined : wanted, sym, strlen(sym));
        }
    } else {
        ok(rd(b, 0, 2) == 0x8664 || rd(b, 0, 2) == 0xaa64, "has an object of a kind that is not known");
        at = rd(b, 8, 4);
        n = rd(b, 12, 4);
        strings = at + 18 * n;
        for (i = 0; i < n && !outside; i += 1 + rd(b, at + 18 * i + 17, 1)) {
            uint64_t s = at + 18 * i;
            const char *sym = name;
            if (rd(b, s + 16, 1) != 2) continue;
            if (rd(b, s, 4)) memcpy(name, str(b, s), 8);
            else sym = str(b, strings + rd(b, s + 4, 4));
            add_name(rd(b, s + 12, 2) || rd(b, s + 8, 4) ? defined : wanted, sym, strlen(sym));
        }
    }
}

static void check_symbols(const names *defined, const names *wanted, const char *header) {
    names all = public_functions(header);
    char f[32];
    size_t i, k;
    for (i = 0; i < defined->n; i++) {
        const char *s = defined->at[i];
        ok(starts(starts(s, ".refptr.") ? s + 8 : s, "aaud_") || (starts(s, ".refptr.") && has(wanted, s + 8)), "defines %s", s);
    }
    for (i = 0; i < all.n; i++) ok(has(defined, all.at[i]) || starts(all.at[i], "aaud_wasm_"), "lacks %s", all.at[i]);
    for (i = 0; i < COUNT(LIBM); i++) {
        for (k = 0; k < 2; k++) {
            snprintf(f, sizeof f, "%s%s", LIBM[i], k ? "f" : "");
            ok(!has(wanted, f), "needs %s of libm", f);
        }
    }
    free(all.at);
}

static void check_library(const blob *b, const char *header) {
    names defined = {0, 0}, wanted = {0, 0};
    uint64_t at = 8, size;
    int objects = 0;
    outside = 0;
    ok(b->n > 8 && !memcmp(b->p, "!<arch>\n", 8), "is no archive");
    for (; at + 60 < b->n && !outside; at += 60 + size + size % 2) {
        blob o;
        size = strtoul((char *)b->p + at + 48, 0, 10);
        if (size > b->n - at - 60) outside = 1;
        if (outside || b->p[at] == '/' ? b->p[at + 1] == ' ' || b->p[at + 1] == '/' || b->p[at + 1] == 'S' : 0) continue; /* the index, long names */
        o.p = b->p + at + 60;
        o.n = (size_t)size;
        if (!memcmp(b->p + at, "#1/", 3)) { /* BSD: the name comes first */
            size_t n = strtoul((char *)b->p + at + 3, 0, 10);
            if (starts((char *)o.p, "__.SYMDEF")) continue;
            o.p += n < o.n ? n : 0;
            o.n -= n < o.n ? n : 0;
        }
        symbols_of(&o, &defined, &wanted);
        objects++;
    }
    ok(!outside && objects == 5, "has %d objects, or is cut", objects);
    check_symbols(&defined, &wanted, header);
    free(defined.at), free(wanted.at);
}

/* ---------------------------------------------------------------- the module */

static uint64_t leb(const blob *b, uint64_t *at) {
    uint64_t v = 0;
    int shift = 0;
    for (; shift < 64; shift += 7) {
        uint64_t c = rd(b, (*at)++, 1);
        v |= (c & 0x7f) << shift;
        if (!(c & 0x80)) break;
    }
    return v;
}

static void check_wasm(const blob *b, const char *build) {
    uint64_t at = 8, end, n, i, lowest = UINT64_MAX, stack = 0;
    names exports = {0, 0}, want;
    const char *from = strstr(build, "\nEXPORTS=\"");
    char *list;
    int memories = 0;
    outside = 0;
    if (!ok(from != 0, "build.sh has no EXPORTS")) return;
    n = strcspn(from + 10, "\"");
    list = (char *)need((size_t)n);
    memcpy(list, from + 10, (size_t)n);
    want = names_in(list);
    ok(b->n <= (size_t)SIZES[COUNT(SIZES) - 1].bytes, "has %lu bytes, too many", (unsigned long)b->n);
    ok(rd(b, 0, 4) == 0x6d736100 && rd(b, 4, 4) == 1, "is no module");
    for (; at < b->n && !outside; at = end) {
        uint64_t id = rd(b, at++, 1), size = leb(b, &at);
        end = at + size;
        if (end > b->n) outside = 1;
        if (id == 0) {
            n = leb(b, &at);
            ok(n == 15 && !strncmp(str(b, at), "target_features", 15), "has names, debug information or its maker in it");
            continue;
        }
        n = leb(b, &at);
        ok(id != 2 || !n, "has imports");
        ok(id != 8, "runs something when it is loaded");
        if (id == 5) {
            uint64_t kind = leb(b, &at), least = leb(b, &at);
            ok(n == 1 && kind == 1 && least < 65535 && leb(b, &at) == 65535, "may grow to 65536 pages, where the end is address 0");
            memories++;
        }
        if (id == 6) {
            ok(rd(b, at, 1) == 0x7f && rd(b, at + 1, 1) == 1 && rd(b, at + 2, 1) == 0x41, "does not begin with a pointer to its stack");
            at += 3;
            stack = leb(b, &at);
        }
        for (i = 0; id == 7 && i < n && !outside; i++) {
            uint64_t length = leb(b, &at);
            add_name(&exports, str(b, at), (size_t)length);
            at += length;
            if (rd(b, at++, 1) == 2) exports.n--, memories++; /* the memory */
            leb(b, &at);
        }
        for (i = 0; id == 11 && i < n && !outside; i++) {
            uint64_t place;
            ok(!leb(b, &at) && rd(b, at++, 1) == 0x41, "has data without a fixed place");
            place = leb(b, &at);
            if (place < lowest) lowest = place;
            at++;
            size = leb(b, &at);
            at += size;
        }
    }
    ok(!outside && memories == 2, "is cut, or its memory is not exported");
    ok(stack == 65536 && lowest >= stack && lowest != UINT64_MAX, "has its stack above data (stack %lu, data %lu): an overflow would write there, not trap", (unsigned long)stack, (unsigned long)lowest);
    for (i = 0; i < want.n; i++) ok(has(&exports, want.at[i]), "does not export %s", want.at[i]);
    ok(exports.n == want.n, "exports %lu functions, not %lu", (unsigned long)exports.n, (unsigned long)want.n);
    free(list), free(want.at), free(exports.at);
}

/* ---------------------------------------------------------------- workflows: the YAML that they use */

typedef struct row {
    char path[160], value[400]; /* jobs.linux.steps.uses */
    int line, script;           /* script: a line of a block, path is that of its key */
} row;
static row rows[1200];
static int row_count;

static void add_row(const char *path, const char *value, int line, int script) {
    row *r = rows + row_count;
    if (!ok(row_count < (int)COUNT(rows), "is too long for this program")) return;
    snprintf(r->path, sizeof r->path, "%s", path);
    snprintf(r->value, sizeof r->value, "%s", value);
    r->line = line;
    r->script = script;
    row_count++;
}

static void read_yaml(const char *s) {
    static struct {
        int column, n;
        char keys[40][48];
    } level[12];
    char line[1024], path[160] = "";
    int depth = 0, number = 0, block = -1, i, k;
    row_count = 0;
    while (line_of(&s, line, sizeof line)) {
        int column = (int)strspn(line, " "), item = 0;
        char *at = line + column, *value;
        size_t n;
        number++;
        if (block >= 0 && (!*at || column > block)) {
            add_row(path, at, number, 1);
            continue;
        }
        block = -1;
        if (!*at || *at == '#') continue;
        if (starts(at, "- ")) {
            item = 1;
            column += 2;
            at += 2;
        }
        ok(column % 2 == 0, "line %d: an odd number of blanks", number);
        n = strcspn(at, ":");
        if (!ok(at[n] == ':' && (!at[n + 1] || at[n + 1] == ' ') && n < 48, "line %d: not a key and a value", number)) continue;
        while (depth && (level[depth - 1].column > column || (item && level[depth - 1].column == column))) depth--;
        if (!depth || level[depth - 1].column < column) {
            if (!ok(depth < 12, "line %d: too deep", number)) return;
            level[depth].column = column;
            level[depth++].n = 0;
        }
        at[n] = 0;
        value = at + n + 1;
        value += strspn(value, " ");
        for (k = 0; k < level[depth - 1].n; k++) ok(strcmp(level[depth - 1].keys[k], at) != 0, "line %d: %s comes twice", number, at);
        if (k == 40) continue;
        memcpy(level[depth - 1].keys[k], at, n + 1);
        level[depth - 1].n++;
        for (path[0] = 0, i = 0; i < depth; i++) {
            n = strlen(path);
            snprintf(path + n, sizeof path - n, "%s%s", i ? "." : "", level[i].keys[level[i].n - 1]);
        }
        if (!strcmp(value, "|") || !strcmp(value, ">")) block = item ? column - 2 : column;
        add_row(path, value, number, 0);
    }
}

/* the value without its comment */
static const char *yaml(const char *path) {
    static char v[400];
    int i;
    for (i = 0; i < row_count; i++) {
        if (rows[i].script || strcmp(rows[i].path, path) != 0) continue;
        snprintf(v, sizeof v, "%s", rows[i].value);
        if (strstr(v, " #")) *strstr(v, " #") = 0;
        return v;
    }
    return "";
}
static int is(const char *path, const char *value) { return !strcmp(yaml(path), value); }

static int pinned(const char *v) { /* actions/NAME@40 hex digits # vN.N.N */
    const char *at = strchr(v, '@');
    return starts(v, "actions/") && at && strspn(at + 1, "0123456789abcdef") == 40 && starts(at + 41, " # v") && strspn(at + 45, "0123456789.") == strlen(at + 45);
}

static void check_workflow(const char *name, const char *s, int release) {
    static const char *const NOT[] = {"pwsh", "powershell", "python", "pip", "node", "npm", "yaml"};
    static const char *const RUNNER[] = {"ubuntu-24.04", "windows-latest", "macos-26", "${{ matrix.os }}"};
    int i, jobs = 0, limits = 0, checkouts = 0, kept = 0;
    size_t k;
    about = name;
    read_yaml(s);
    for (i = 0; i < row_count; i++) {
        const row *r = rows + i;
        const char *v = r->value;
        for (k = 0; k < COUNT(NOT); k++) ok(!find_word(v, NOT[k]), "line %d: %s", r->line, NOT[k]);
        if (r->script) {
            ok(!strstr(v, "${{"), "line %d: an expression inside of a script; it goes through env", r->line);
            ok(!strstr(v, "x86_64-clang") || strstr(v, "x86_64-lld"), "line %d: clang without its lld", r->line);
            continue;
        }
        if (ends(r->path, ".uses")) ok(pinned(v), "line %d: %s is not pinned to a commit", r->line, v);
        if (ends(r->path, ".uses") && starts(v, "actions/checkout@")) checkouts++;
        if (ends(r->path, ".with.persist-credentials")) kept += !strcmp(v, "false");
        if (ends(r->path, ".shell")) ok(!strcmp(v, "bash"), "line %d: shell %s", r->line, v);
        if (ends(r->path, ".runs-on") || ends(r->path, ".include.os")) {
            jobs += ends(r->path, ".runs-on");
            for (k = 0; k < COUNT(RUNNER) && strcmp(v, RUNNER[k]) != 0; k++) {}
            ok(k < COUNT(RUNNER) && (k == 2) == !strcmp(r->path, "jobs.macos.runs-on"), "line %d: runs on %s", r->line, v);
        }
        limits += ends(r->path, ".timeout-minutes");
        ok(!strstr(v, "${{ github.event.") || strstr(v, "${{ github.event.repository.private }}"), "line %d: text of somebody else's", r->line);
        ok(!starts(r->path, "on.") || starts(r->path, "on.workflow_dispatch"), "line %d: starts by itself: %s", r->line, r->path);
    }
    ok(checkouts && checkouts == kept, "%d checkouts, %d of them without credentials that stay", checkouts, kept);
    ok(jobs && jobs == limits, "%d jobs, %d of them with a limit of time", jobs, limits);
    ok(is("defaults.run.shell", "bash"), "has no default shell");
    ok(strstr(s, "\non:\n  workflow_dispatch:\n") != 0, "is not started by hand");
    ok(is("on.workflow_dispatch.inputs.macos.default", "false") && is("on.workflow_dispatch.inputs.macos.type", "boolean"), "macOS is not off by default");
    ok(is("jobs.macos.if", "${{ inputs.macos }}") && is("jobs.macos.continue-on-error", "true") && is("jobs.macos.runs-on", "macos-26"), "macOS can block, or is another one");
    ok(yaml("concurrency.group")[0] != 0, "has no concurrency group");
    if (!release) {
        ok(is("permissions.contents", "read"), "may do more than read");
        return;
    }
    ok(is("permissions", "{}"), "has permissions that no job asked for");
    ok(is("on.workflow_dispatch.inputs.dry_run.default", "true"), "is no dry run by default");
    for (i = 0; i < row_count && !starts(rows[i].value, "actions/attest-build-provenance@"); i++) {}
    ok(i < row_count && i && !strcmp(rows[i - 1].path, "jobs.publish.steps.if") && !strcmp(rows[i - 1].value, "${{ !inputs.dry_run && !github.event.repository.private }}"), "the attestation is missing, or its guard is");
    ok(starts(yaml("jobs.publish.if"), "${{ !cancelled() && needs.tag.result == 'success' && needs.build.result == 'success'"), "can publish what failed");
    {
        static const char FILES[] = "files=\"acuens-audio-$TAG-linux-x86_64 acuens-audio-$TAG-windows-x86_64.exe acuens_audio-$TAG.wasm acuens-audio-$TAG-source.tar.gz\"\n";
        ok(strstr(s, FILES) && strstr(s, " $PATHS dist/SHA256SUMS.txt dist/acuens-release.json\n"), "publishes other files");
    }
}

/* ---------------------------------------------------------------- privacy */

/* what must not leave the computer of whoever works on this; the words are in two pieces, so that this file has none */
static void check_private(const char *name, const char *s) {
    static const char *const SECRET[] = {"gh" "p_", "gh" "o_", "gh" "s_", "github" "_pat_", "sk-" "ant-", "AK" "IA", "xox" "b-", "AI" "za", "PRIVATE" " KEY-----", "Author" "ization: ", ":\\" "Users\\", ":/" "Users/", "/" "home/", "\\" "home\\", "C:" "\\Users"};
    const char *p;
    size_t i;
    about = name;
    for (i = 0; i < COUNT(SECRET); i++) {
        p = strstr(s, SECRET[i]);
        ok(!p, "has a secret or a path of somebody's: %.24s", p ? p : "");
    }
    for (p = s; (p = strchr(p, '@')) != 0; p++) { /* a mail address: a word, an at, a name with a dot in it */
        size_t n = strspn(p + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.");
        const char *dot = (const char *)memchr(p + 1, '.', n);
        if (p == s || !is_word(p[-1]) || !dot || dot == p + 1 || dot == p + n) continue;
        ok(starts(p + 1, "users.noreply.github.com"), "has a mail address: ...%.24s", p > s + 4 ? p - 4 : p);
    }
}

static void check_people(const char *people, const char *remotes) {
    char line[512];
    const char *p = people;
    about = "commits";
    while (line_of(&p, line, sizeof line)) ok(starts(line, "Acuens <") && ends(line, "+acuens@users.noreply.github.com>"), "were made by %.40s...", line);
    about = "remotes";
    for (p = remotes; line_of(&p, line, sizeof line);) ok(strstr(line, "github.com/acuens/audio") && !strchr(line, '@'), "has another remote");
}

/* ---------------------------------------------------------------- the rules themselves */

typedef void (*rule)(const char *name, const char *text);
static void rule_text(const char *name, const char *text) {
    blob b;
    b.n = strlen(text);
    b.p = (uint8_t *)need(b.n);
    memcpy(b.p, text, b.n);
    check_text(name, &b);
    free(b.p);
}
static void rule_ci(const char *name, const char *text) { check_workflow(name, text, 0); }
static void rule_release(const char *name, const char *text) { check_workflow(name, text, 1); }

static int finds(rule fn, const char *name, const char *text) { /* how much is wrong with it */
    int before = failed, found;
    muted++;
    fn(name, text);
    muted--;
    found = failed - before;
    failed = before;
    about = "audit self";
    return found;
}

static void check_rules(void) {
    static const struct {
        rule fn;
        const char *name, *good, *bad;
    } CASE[] = {{rule_text, "a", "a\n", "a \n"},
                {rule_text, "a", "a\nb\n", "a\r\nb\n"},
                {rule_text, "README_CN.md", "\xe5\xa3\xb0\n", "\ta\n"},
                {rule_text, "a", "a\n", "\xe5\xa3\xb0\n"},
                {rule_text, "a", "a\n", "a"},
                {check_c, "src/aaud_dsp.c", "x = aaud__sqrt(y); /* sqrt(2) */\n", "x = sqrt(y);\n"},
                {check_c, "src/aaud_dsp.c", "s = \"wchar_t\";\n", "wchar_t c;\n"},
                {check_c, "src/aaud_dsp.c", "#include \"aaud_internal.h\"\n", "#include <math.h>\n"},
                {check_c, "src/aaud_dsp.c", "int newer; /* new */\n", "int new;\n"},
                {check_c, "src/aaud_core.c", "#include <time.h>\n", "  #  include <curl/curl.h>\n"},
                {check_c, "src/aaud_core.c", "__atomic_load_n(p, __ATOMIC_ACQUIRE);\n", "__atomic_load_n(p, __ATOMIC_RELAXED);\n"},
                {check_c, "include/acuens_audio.h", "#include <stdint.h>\n", "#include <stdio.h>\n"},
                {check_sh, "build.sh", "#!/bin/sh\nset -eu\nx=${1:-2} # a[[b\n", "#!/bin/sh\nset -eu\n[[ a ]]\n"},
                {check_sh, "build.sh", "#!/bin/sh\nset -eu\nx=${1#*:}\n", "#!/bin/sh\nset -eu\nx=${1//a/b}\n"},
                {check_sh, "build.sh", "#!/bin/sh\nset -eu\na=1\n", "#!/bin/sh\nset -eu\n    local a=1\n"},
                {check_sh, "build.sh", "#!/bin/sh\nset -eu\n", "#!/bin/bash\nset -eu\n"},
                {check_sh, "build.sh", "#!/bin/sh\nset -eu\n", "#!/bin/sh\nset -eu\na=(1 2)\n"},
                {check_private, "a", "write to nobody@users.noreply.github.com, actions/checkout@3d3c42e\n", "write to some.body@example" ".org\n"},
                {check_private, "a", "https://github.com/acuens/audio\n", "token gh" "p_0123456789\n"},
                {check_private, "a", "build/acuens-audio\n", "D:/" "home/me/file\n"}};
    size_t i;
    about = "audit self";
    for (i = 0; i < COUNT(CASE); i++) {
        ok(!finds(CASE[i].fn, CASE[i].name, CASE[i].good), "rule %u refuses what is right", (unsigned)i);
        ok(finds(CASE[i].fn, CASE[i].name, CASE[i].bad) > 0, "rule %u accepts what is wrong", (unsigned)i);
    }
    ok(json("{\"a\": [1, -2, true], \"b\": {}}\n") && !json("{\"a\": 1,}") && !json("{a: 1}") && !json("[1 2]") && !json("{\"a\" 1}"), "json");
    muted++;
    i = (size_t)failed;
    check_limits("{\n  \"MAX_A\": 5\n}\n", "\n#define AAUD_MAX_A 5\n");
    ok((size_t)failed == i, "a contract that is right");
    check_limits("{\n  \"MAX_A\": 5\n}\n", "\n#define AAUD_MAX_A 6\n");
    check_limits("{\n  \"MAX_A\": 5,\n  \"MIN_B\": 1\n}\n", "\n#define AAUD_MAX_A 5\n");
    check_limits("{\n  \"MAX_A\": 5\n}\n", "\n#define AAUD_MAX_A 5\n#define AAUD_MIN_B 1\n");
    muted--;
    about = "audit self";
    i = (size_t)failed - i;
    failed -= (int)i;
    ok(i >= 5, "contracts that are wrong: %u things found", (unsigned)i);
}

/* a workflow in which one thing was changed */
static void spoil_workflow(const char *path, rule fn, const char *const (*change)[2], size_t n) {
    char *s = text_of(path), *bad = (char *)need(strlen(s) + 200), *at;
    size_t i;
    for (i = 0; i < n; i++) {
        at = strstr(s, change[i][0]);
        about = path;
        if (!ok(at != 0, "has no '%s' to be changed", change[i][0])) continue;
        memcpy(bad, s, (size_t)(at - s));
        strcpy(bad + (at - s), change[i][1]);
        strcat(bad, at + strlen(change[i][0]));
        ok(finds(fn, path, bad) > 0, "nobody sees '%s' in the place of '%s'", change[i][1], change[i][0]);
    }
    free(s), free(bad);
}

/* the program, the library or the module with one byte changed */
static void spoil(blob *b, uint64_t at, uint8_t to, const char *what, void (*fn)(const blob *, const void *), const void *arg) {
    int before = failed;
    uint8_t was;
    const char *name = about;
    if (!ok(at < b->n, "%s: no such place", what)) return;
    was = b->p[at];
    b->p[at] = to;
    muted++;
    fn(b, arg);
    muted--;
    b->p[at] = was;
    about = name;
    was = failed > before;
    failed = before;
    ok(was, "nobody sees %s", what);
}

static uint64_t place_of(const blob *b, const char *s) {
    uint64_t i, n = strlen(s);
    for (i = 0; i + n <= b->n; i++)
        if (!memcmp(b->p + i, s, (size_t)n)) return i;
    return b->n;
}

typedef struct target {
    const char *os, *compiler;
} target;
static void again_program(const blob *b, const void *arg) { check_program(b, ((const target *)arg)->os, ((const target *)arg)->compiler); }
static void again_library(const blob *b, const void *arg) { check_library(b, (const char *)arg); }
static void again_wasm(const blob *b, const void *arg) { check_wasm(b, (const char *)arg); }

static void cut(const blob *b, void (*fn)(const blob *, const void *), const void *arg) { /* at a hundred places: no crash, and it is seen */
    const char *name = about;
    int i, seen = 0, before = failed;
    muted++;
    for (i = 0; i < 100; i++) {
        blob part;
        int was = failed;
        part.n = b->n / 100 * (size_t)i;
        part.p = (uint8_t *)need(part.n);
        memcpy(part.p, b->p, part.n);
        fn(&part, arg);
        seen += failed > was;
        free(part.p);
    }
    muted--;
    failed = before;
    about = name;
    ok(seen > 40, "of 100 cut ones only %d are seen", seen);
}

static void run_program(const char *os, const char *compiler, const char *path) {
    target t;
    blob b = load(path);
    t.os = os;
    t.compiler = compiler;
    about = path;
    check_program(&b, os, compiler);
    if (!failed) {
        cut(&b, again_program, &t);
        if (os[0] == 'w') {
            spoil(&b, rd(&b, 0x3c, 4) + 24 + 70, 0, "a program without ASLR", again_program, &t);
            spoil(&b, place_of(&b, "KERNEL32.dll"), 'X', "another DLL", again_program, &t);
        } else if (os[0] == 'l') {
            spoil(&b, place_of(&b, "libc.so.6"), 'X', "another library", again_program, &t);
            spoil(&b, place_of(&b, "GLIBC_2.34") + 8, '9', "a newer glibc", again_program, &t);
        }
    }
    printf("audit program: %s %s: %lu bytes\n", os, compiler, (unsigned long)b.n);
    free(b.p);
}

static void run_library(const char *path) {
    blob b = load(path);
    char *header = text_of("include/acuens_audio.h");
    about = path;
    check_library(&b, header);
    if (!failed) {
        cut(&b, again_library, header);
        spoil(&b, 0, 'X', "a file that is no archive", again_library, header);
    }
    free(b.p), free(header);
}

static void run_wasm(const char *path) {
    static const uint8_t LAST[] = {0x05, 0x06, 0x01, 0x01}; /* the memory: one, with a most */
    blob b = load(path);
    char *build = text_of("build.sh");
    uint64_t i;
    about = path;
    check_wasm(&b, build);
    if (!failed) {
        cut(&b, again_wasm, build);
        spoil(&b, place_of(&b, "aaud_wasm_reset"), 'X', "another export", again_wasm, build);
        for (i = 8; i + 4 < b.n && memcmp(b.p + i, LAST, 4) != 0; i++) {}
        spoil(&b, i + 5, 0xfe, "another most of the memory", again_wasm, build);
    }
    printf("audit wasm: %lu bytes\n", (unsigned long)b.n);
    free(b.p), free(build);
}

static void run_workflows(const char *ci, const char *release) {
    static const char *const CI[][2] = {{"persist-credentials: false", "persist-credentials: true"},
                                        {"macos-26", "macos-15"},
                                        {"continue-on-error: true\n    steps", "continue-on-error: false\n    steps"},
                                        {"# v7.0.1", "# main"},
                                        {"@3d3c42e5", "@v"},
                                        {" mingw-w64-ucrt-x86_64-lld", ""},
                                        {"shell: bash", "shell: pwsh"},
                                        {"  workflow_dispatch:", "  push:"},
                                        {"contents: read", "contents: write"},
                                        {"    timeout-minutes: 30\n", ""},
                                        {"run: ./build.sh\n", "run: |\n          echo ${{ github.ref }}\n"}};
    static const char *const RELEASE[][2] = {{" && !github.event.repository.private", ""},
                                             {"        type: boolean\n        default: true", "        type: boolean\n        default: false"},
                                             {"needs.build.result == 'success'", "true"},
                                             {"permissions: {}", "permissions: write-all"},
                                             {"acuens_audio-$TAG.wasm acuens", "acuens"},
                                             {"      TAG: ${{ inputs.tag }}\n", "      TAG: ${{ inputs.tag }}\n      TAG: x\n"}};
    char *a = text_of(ci), *b = text_of(release);
    check_workflow(ci, a, 0);
    check_workflow(release, b, 1);
    if (!failed) {
        spoil_workflow(ci, rule_ci, CI, COUNT(CI));
        spoil_workflow(release, rule_release, RELEASE, COUNT(RELEASE));
    }
    free(a), free(b);
}

static void run_privacy(char **argv) {
    char *list = text_of(argv[0]), *history = text_of(argv[1]), *people = text_of(argv[2]), *remotes = text_of(argv[3]);
    names files = names_in(list);
    size_t i;
    for (i = 0; i < files.n; i++) {
        char *s = text_of(files.at[i]);
        check_private(files.at[i], s);
        free(s);
    }
    check_private("the history", history);
    if (strcmp(argv[4], "0") != 0) check_people(people, remotes);
    free(list), free(history), free(people), free(remotes), free(files.at);
}

int main(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    setvbuf(stdout, 0, _IOFBF, 1 << 16);
    if (!strcmp(what, "self") && argc == 2) check_rules();
    else if (!strcmp(what, "source") && argc == 3) check_source(argv[2]);
    else if (!strcmp(what, "program") && argc == 5) run_program(argv[2], argv[3], argv[4]);
    else if (!strcmp(what, "library") && argc == 3) run_library(argv[2]);
    else if (!strcmp(what, "wasm") && argc == 3) run_wasm(argv[2]);
    else if (!strcmp(what, "workflows") && argc == 4) run_workflows(argv[2], argv[3]);
    else if (!strcmp(what, "privacy") && argc == 7) run_privacy(argv + 2);
    else {
        printf("audit: self | source | program | library | wasm | workflows | privacy; see test/audit.c\n");
        return 2;
    }
    printf("audit %s: %d checks, %d failed\n", what, checks, failed);
    return failed != 0;
}
