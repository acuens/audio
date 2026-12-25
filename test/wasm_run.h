/*
 * wasm_run.h - runs the module and holds it against the library, bit for bit. A small interpreter of WebAssembly 1.0
 * with the four extensions that clang uses (bulk memory, sign extension, saturating conversion, mutable globals): the
 * module is tested as it is shipped, without a browser, Node or any other program. Part of test_audio.c.
 */

#define PAGE 65536u
#define PAGES_MAX 1024u /* the host says no to more: running out of memory is part of the test */

typedef struct sig {
    uint32_t params, results;
} sig;
typedef struct function {
    sig type;
    uint32_t locals; /* besides the parameters */
    const uint8_t *code, *end;
} function;

static uint8_t *module, *memory;
static size_t module_len;
static uint32_t pages, sigs_n, functions_n, table_n, globals_n, exports_n, imports_n, table[4096], *behind, *other;
static sig sigs[256];
static function functions[1024];
static uint64_t globals[64], stack[1 << 16], *sp = stack;
static struct {
    char name[48];
    uint8_t kind;
    uint32_t index;
} exports[128];
static struct label {
    const uint8_t *to;
    uint64_t *height;
    uint32_t keep;
    int loop;
} labels[1 << 14], *lp = labels;

static void trap(const char *why, const uint8_t *at) {
    printf("FAILED wasm_run.h: the module traps at byte %u: %s\n", (unsigned)(at ? at - module : 0), why);
    exit(1);
}

/* ---------------------------------------------------------------- reading */

static uint64_t leb(const uint8_t **p) {
    uint64_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        if (*p >= module + module_len || shift > 63) trap("a number that does not end", *p);
        b = *(*p)++;
        v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
    } while (b & 0x80);
    return v;
}
static uint32_t u32(const uint8_t **p) { return (uint32_t)leb(p); }
static int64_t sleb(const uint8_t **p) {
    const uint8_t *from = *p;
    uint64_t v = leb(p);
    int bits = 7 * (int)(*p - from);
    return bits < 64 && (*p)[-1] & 0x40 ? (int64_t)(v | ~(uint64_t)0 << bits) : (int64_t)v;
}

/* over the operands of the instruction */
static const uint8_t *operands(uint8_t op, const uint8_t *p) {
    uint32_t n;
    if (op == 0x02 || op == 0x03 || op == 0x04 || op == 0x0c || op == 0x0d || op == 0x10 || (op >= 0x20 && op <= 0x24) || op == 0x3f || op == 0x40 || op == 0x41 || op == 0x42) {
        leb(&p);
    } else if (op == 0x0e) {
        for (n = u32(&p) + 1; n; n--) leb(&p);
    } else if (op == 0x11 || (op >= 0x28 && op <= 0x3e)) {
        leb(&p);
        leb(&p);
    } else if (op == 0x43) {
        p += 4;
    } else if (op == 0x44) {
        p += 8;
    } else if (op == 0xfc) {
        n = u32(&p);
        if (n >= 8) leb(&p);
        if (n == 8 || n == 10) leb(&p);
    }
    return p;
}

/* where every block ends, and every if has its else */
static void find_blocks(const function *f) {
    const uint8_t *p = f->code, *open[256];
    int depth = 0;
    while (p < f->end) {
        const uint8_t *at = p;
        uint8_t op = *p++;
        if (op == 0x02 || op == 0x03 || op == 0x04) {
            if (depth == 256) trap("blocks too deep", at);
            open[depth++] = at;
        } else if (op == 0x05) {
            other[open[depth - 1] - module] = (uint32_t)(p - module);
        } else if (op == 0x0b && depth) {
            behind[open[--depth] - module] = (uint32_t)(p - module);
        }
        p = operands(op, p);
    }
}

static uint64_t constant(const uint8_t **p) { /* the value of a global or an offset */
    uint8_t op = *(*p)++;
    uint64_t v = op == 0x41 ? (uint32_t)sleb(p) : op == 0x42 ? (uint64_t)sleb(p) : op == 0x23 ? globals[u32(p)] : 0;
    if ((op != 0x41 && op != 0x42 && op != 0x23) || *(*p)++ != 0x0b) trap("not a constant", *p);
    return v;
}

static int load_module(const char *path) {
    FILE *f = fopen(path, "rb");
    const uint8_t *p, *end;
    uint32_t i, n, k, defined = 0;
    module = (uint8_t *)need(1 << 20);
    module_len = f ? fread(module, 1, 1 << 20, f) : 0;
    if (f) fclose(f);
    if (module_len < 8 || memcmp(module, "\0asm\1\0\0\0", 8) != 0) return 0;
    behind = (uint32_t *)need(module_len * sizeof *behind);
    other = (uint32_t *)need(module_len * sizeof *other);
    memory = (uint8_t *)need((size_t)PAGES_MAX * PAGE);
    for (p = module + 8; p < module + module_len; p = end) {
        uint8_t id = *p++;
        n = u32(&p);
        end = p + n;
        n = id ? u32(&p) : 0;
        for (i = 0; id && i < n; i++) {
            switch (id) {
            case 1:
                p++;
                sigs[i].params = u32(&p);
                p += sigs[i].params;
                sigs[i].results = u32(&p);
                p += sigs[i].results;
                sigs_n = i + 1;
                break;
            case 2: imports_n = n; return 0;
            case 3: functions[i].type = sigs[u32(&p)]; break;
            case 4: p++, k = u32(&p), table_n = u32(&p), k ? (void)u32(&p) : (void)0; break;
            case 5: k = u32(&p), pages = u32(&p), CHECK(k == 1 && u32(&p) == 65535 && pages < 16); break;
            case 6: p += 2, globals[globals_n++] = constant(&p); break;
            case 7:
                k = u32(&p);
                if (k > 47 || i > 127) return 0;
                memcpy(exports[i].name, p, k);
                p += k;
                exports[i].kind = *p++;
                exports[i].index = u32(&p);
                exports_n = i + 1;
                break;
            case 9:
                if (u32(&p)) return 0;
                k = (uint32_t)constant(&p);
                for (n = u32(&p); n; n--) table[k++ & 4095] = u32(&p);
                n = i + 1; /* clang makes one */
                break;
            case 10: {
                function *fn = functions + defined++;
                uint32_t size = u32(&p), groups;
                fn->end = p + size;
                for (groups = u32(&p); groups; groups--) fn->locals += u32(&p), p++;
                fn->code = p;
                p = fn->end;
                find_blocks(fn);
                break;
            }
            case 11:
                if (u32(&p)) return 0;
                k = (uint32_t)constant(&p);
                {
                    uint32_t size = u32(&p);
                    if ((uint64_t)k + size > (uint64_t)pages * PAGE) return 0;
                    memcpy(memory + k, p, size);
                    p += size;
                }
                break;
            default: i = n; /* the start function would be one: there is none, as audit.c checks */
            }
        }
    }
    functions_n = defined;
    return defined > 0;
}

/* ---------------------------------------------------------------- running */

static uint8_t *reach(uint64_t at, uint64_t n, const uint8_t *pc) {
    if (at + n > (uint64_t)pages * PAGE) trap("outside of its memory", pc);
    return memory + at;
}

static float f32_of(uint64_t v) {
    uint32_t u = (uint32_t)v;
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static double f64_of(uint64_t v) { return aaud__from_bits(v); }
static uint64_t of_f32(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static uint64_t of_f64(double f) {
    uint64_t u;
    memcpy(&u, &f, 8);
    return u;
}

static uint64_t whole(double x, int bits, int sign, int sat, const uint8_t *pc) {
    double top = bits == 32 ? 4294967296.0 : 18446744073709551616.0, low = sign ? -top / 2 : 0;
    if (sign) top /= 2;
    if (x != x) {
        if (!sat) trap("a NaN is no integer", pc);
        return 0;
    }
    if (sign ? bits == 32 ? x <= low - 1 : x < low : x <= -1) {
        if (!sat) trap("too small an integer", pc);
        x = low;
    } else if (x >= top) {
        if (!sat) trap("too large an integer", pc);
        return sign ? ((uint64_t)1 << (bits - 1)) - 1 : bits == 32 ? 0xffffffffu : UINT64_MAX;
    }
    if (sign) return bits == 32 ? (uint32_t)(int32_t)x : (uint64_t)(int64_t)x;
    return x < 0 ? 0 : (uint64_t)x;
}

static double least(double a, double b) { return a != a || b != b ? a + b : a == b ? (of_f64(a) >> 63 ? a : b) : a < b ? a : b; }
static double most(double a, double b) { return a != a || b != b ? a + b : a == b ? (of_f64(a) >> 63 ? b : a) : a > b ? a : b; }

static int zeros(uint64_t v, int bits, int low) {
    int n = 0;
    while (n < bits && !(v >> (low ? n : bits - 1 - n) & 1)) n++;
    return n;
}

static void branch(uint32_t depth, struct label *base, const uint8_t **pc, const function *f, uint64_t *local) {
    struct label *l = lp - 1 - depth;
    uint64_t *to = l < base ? local : l->height;
    uint32_t keep = l < base ? f->type.results : l->keep, i;
    for (i = 0; i < keep; i++) to[i] = sp[(int)i - (int)keep];
    sp = to + keep;
    if (l < base) {
        lp = base;
        *pc = 0;
    } else {
        *pc = l->to;
        lp = l->loop ? l + 1 : l;
    }
}

#define POP (*--sp)
#define PUSH(v) (*sp++ = (uint64_t)(v))
#define LOAD(type, as) \
    do { \
        type v_; \
        leb(&pc); \
        at = leb(&pc) + (uint32_t)POP; \
        memcpy(&v_, reach(at, sizeof v_, pc), sizeof v_); \
        PUSH(as v_); \
    } while (0)
#define SAVE(type) \
    do { \
        type v_ = (type)POP; \
        leb(&pc); \
        at = leb(&pc) + (uint32_t)POP; \
        memcpy(reach(at, sizeof v_, pc), &v_, sizeof v_); \
    } while (0)
#define TWO(type, result) \
    do { \
        type b = (type)sp[-1], a = (type)sp[-2]; \
        sp--; \
        sp[-1] = (uint64_t)(result); \
    } while (0)
#define SINGLES(result) \
    do { \
        float b = f32_of(sp[-1]), a = f32_of(sp[-2]); \
        sp--; \
        sp[-1] = (uint64_t)(result); \
    } while (0)
#define DOUBLES(result) \
    do { \
        double b = f64_of(sp[-1]), a = f64_of(sp[-2]); \
        sp--; \
        sp[-1] = (uint64_t)(result); \
    } while (0)
#define ONE(result) \
    do { \
        uint64_t v = sp[-1]; \
        sp[-1] = (uint64_t)(result); \
    } while (0)
/* eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u, from add to rotr */
#define COMPARES(first, S, U) \
    case first: TWO(U, a == b); break; \
    case first + 1: TWO(U, a != b); break; \
    case first + 2: TWO(S, a < b); break; \
    case first + 3: TWO(U, a < b); break; \
    case first + 4: TWO(S, a > b); break; \
    case first + 5: TWO(U, a > b); break; \
    case first + 6: TWO(S, a <= b); break; \
    case first + 7: TWO(U, a <= b); break; \
    case first + 8: TWO(S, a >= b); break; \
    case first + 9: TWO(U, a >= b); break;
#define INTEGERS(first, S, U, bits) \
    case first: ONE(zeros(v, bits, 0)); break; \
    case first + 1: ONE(zeros(v, bits, 1)); break; \
    case first + 3: TWO(U, (U)(a + b)); break; \
    case first + 4: TWO(U, (U)(a - b)); break; \
    case first + 5: TWO(U, (U)(a * b)); break; \
    case first + 6: \
        if (!(U)sp[-1] || ((S)sp[-1] == -1 && (U)sp[-2] == (U)1 << (bits - 1))) trap("a division that cannot be", pc); \
        TWO(S, (U)(a / b)); \
        break; \
    case first + 7: \
        if (!(U)sp[-1]) trap("a division by zero", pc); \
        TWO(U, a / b); \
        break; \
    case first + 8: \
        if (!(U)sp[-1]) trap("a division by zero", pc); \
        TWO(S, (U)(b == -1 ? 0 : a % b)); \
        break; \
    case first + 9: \
        if (!(U)sp[-1]) trap("a division by zero", pc); \
        TWO(U, a % b); \
        break; \
    case first + 10: TWO(U, a & b); break; \
    case first + 11: TWO(U, a | b); break; \
    case first + 12: TWO(U, a ^ b); break; \
    case first + 13: TWO(U, (U)(a << b % bits)); break; \
    case first + 14: TWO(S, (U)(a >> (U)b % bits)); break; \
    case first + 15: TWO(U, a >> b % bits); break; \
    case first + 16: TWO(U, (U)(a << b % bits | a >> (bits - b % bits) % bits)); break; \
    case first + 17: TWO(U, (U)(a >> b % bits | a << (bits - b % bits) % bits)); break;

static void call(uint32_t index) {
    const function *f = functions + index;
    const uint8_t *pc = f->code;
    uint64_t *local = sp - f->type.params, at;
    struct label *base = lp;
    uint32_t i, n;
    if (index >= functions_n || sp + f->locals + 1000 > stack + sizeof stack / sizeof *stack || lp + 200 > labels + sizeof labels / sizeof *labels) trap("no such function, or too deep", pc);
    for (i = 0; i < f->locals; i++) PUSH(0);
    while (pc) {
        const uint8_t *here = pc;
        uint8_t op = *pc++;
        switch (op) {
        case 0x00: trap("unreachable", here); break;
        case 0x01: break;
        case 0x02:
        case 0x03:
        case 0x04:
            n = *pc++;
            if (n != 0x40 && (n < 0x7c || n > 0x7f)) trap("a block with parameters", here);
            if (op == 0x04 && !(uint32_t)POP) {
                pc = module + (other[here - module] ? other[here - module] : behind[here - module]);
                if (!other[here - module]) break;
            }
            lp->loop = op == 0x03;
            lp->keep = n != 0x40 && op != 0x03;
            lp->height = sp;
            lp->to = lp->loop ? pc : module + behind[here - module];
            lp++;
            break;
        case 0x05: /* the end of what was true */
            pc = (--lp)->to;
            break;
        case 0x0b:
            if (lp == base) branch(0, base, &pc, f, local);
            else lp--;
            break;
        case 0x0c: branch(u32(&pc), base, &pc, f, local); break;
        case 0x0d:
            n = u32(&pc);
            if ((uint32_t)POP) branch(n, base, &pc, f, local);
            break;
        case 0x0e:
            i = (uint32_t)POP;
            n = u32(&pc);
            for (i = i < n ? i : n; i; i--) leb(&pc);
            branch(u32(&pc), base, &pc, f, local);
            break;
        case 0x0f: branch((uint32_t)(lp - base), base, &pc, f, local); break;
        case 0x10: call(u32(&pc)); break;
        case 0x11:
            n = u32(&pc);
            leb(&pc);
            i = (uint32_t)POP;
            if (i >= table_n || i > 4095 || !i || functions[table[i]].type.params != sigs[n].params) trap("a call of no function", here);
            call(table[i]);
            break;
        case 0x1a: sp--; break;
        case 0x1b:
            sp -= 2;
            if (!(uint32_t)sp[1]) sp[-1] = sp[0];
            break;
        case 0x20: PUSH(local[u32(&pc)]); break;
        case 0x21: n = u32(&pc), local[n] = POP; break;
        case 0x22: local[u32(&pc)] = sp[-1]; break;
        case 0x23: PUSH(globals[u32(&pc)]); break;
        case 0x24: n = u32(&pc), globals[n] = POP; break;
        case 0x28:
        case 0x2a:
        case 0x35: LOAD(uint32_t, ); break;
        case 0x29:
        case 0x2b: LOAD(uint64_t, ); break;
        case 0x2c: LOAD(int8_t, (uint32_t)); break;
        case 0x2d:
        case 0x31: LOAD(uint8_t, ); break;
        case 0x2e: LOAD(int16_t, (uint32_t)); break;
        case 0x2f:
        case 0x33: LOAD(uint16_t, ); break;
        case 0x30: LOAD(int8_t, (int64_t)); break;
        case 0x32: LOAD(int16_t, (int64_t)); break;
        case 0x34: LOAD(int32_t, (int64_t)); break;
        case 0x36:
        case 0x38:
        case 0x3e: SAVE(uint32_t); break;
        case 0x37:
        case 0x39: SAVE(uint64_t); break;
        case 0x3a:
        case 0x3c: SAVE(uint8_t); break;
        case 0x3b:
        case 0x3d: SAVE(uint16_t); break;
        case 0x3f: pc++, PUSH(pages); break;
        case 0x40:
            pc++;
            n = (uint32_t)sp[-1];
            sp[-1] = n <= PAGES_MAX - pages ? pages : 0xffffffffu;
            if (n <= PAGES_MAX - pages) pages += n;
            break;
        case 0x41: PUSH((uint32_t)sleb(&pc)); break;
        case 0x42: PUSH(sleb(&pc)); break;
        case 0x43: memcpy(&n, pc, 4), pc += 4, PUSH(n); break;
        case 0x44: memcpy(&at, pc, 8), pc += 8, PUSH(at); break;
        case 0x45: ONE(!(uint32_t)v); break;
            COMPARES(0x46, int32_t, uint32_t)
        case 0x50: ONE(!v); break;
            COMPARES(0x51, int64_t, uint64_t)
        case 0x5b: SINGLES(a == b); break;
        case 0x5c: SINGLES(a != b); break;
        case 0x5d: SINGLES(a < b); break;
        case 0x5e: SINGLES(a > b); break;
        case 0x5f: SINGLES(a <= b); break;
        case 0x60: SINGLES(a >= b); break;
        case 0x61: DOUBLES(a == b); break;
        case 0x62: DOUBLES(a != b); break;
        case 0x63: DOUBLES(a < b); break;
        case 0x64: DOUBLES(a > b); break;
        case 0x65: DOUBLES(a <= b); break;
        case 0x66: DOUBLES(a >= b); break;
            INTEGERS(0x67, int32_t, uint32_t, 32)
            INTEGERS(0x79, int64_t, uint64_t, 64)
        case 0x8b: ONE(v & 0x7fffffffu); break;
        case 0x8c: ONE(v ^ 0x80000000u); break;
        case 0x92: SINGLES(of_f32(a + b)); break;
        case 0x93: SINGLES(of_f32(a - b)); break;
        case 0x94: SINGLES(of_f32(a * b)); break;
        case 0x95: SINGLES(of_f32(a / b)); break;
        case 0x96: SINGLES(of_f32((float)least(a, b))); break;
        case 0x97: SINGLES(of_f32((float)most(a, b))); break;
        case 0x99: ONE(v & ~((uint64_t)1 << 63)); break;
        case 0x9a: ONE(v ^ (uint64_t)1 << 63); break;
        case 0xa0: DOUBLES(of_f64(a + b)); break;
        case 0xa1: DOUBLES(of_f64(a - b)); break;
        case 0xa2: DOUBLES(of_f64(a * b)); break;
        case 0xa3: DOUBLES(of_f64(a / b)); break;
        case 0xa4: DOUBLES(of_f64(least(a, b))); break;
        case 0xa5: DOUBLES(of_f64(most(a, b))); break;
        case 0xa6: TWO(uint64_t, (a & ~((uint64_t)1 << 63)) | (b & (uint64_t)1 << 63)); break;
        case 0xa7: ONE((uint32_t)v); break;
        case 0xa8:
        case 0xa9: ONE(whole(f32_of(v), 32, op == 0xa8, 0, here)); break;
        case 0xaa:
        case 0xab: ONE(whole(f64_of(v), 32, op == 0xaa, 0, here)); break;
        case 0xac: ONE((int64_t)(int32_t)v); break;
        case 0xad: ONE((uint32_t)v); break;
        case 0xae:
        case 0xaf: ONE(whole(f32_of(v), 64, op == 0xae, 0, here)); break;
        case 0xb0:
        case 0xb1: ONE(whole(f64_of(v), 64, op == 0xb0, 0, here)); break;
        case 0xb2: ONE(of_f32((float)(int32_t)v)); break;
        case 0xb3: ONE(of_f32((float)(uint32_t)v)); break;
        case 0xb4: ONE(of_f32((float)(int64_t)v)); break;
        case 0xb5: ONE(of_f32((float)v)); break;
        case 0xb6: ONE(of_f32((float)f64_of(v))); break;
        case 0xb7: ONE(of_f64((double)(int32_t)v)); break;
        case 0xb8: ONE(of_f64((double)(uint32_t)v)); break;
        case 0xb9: ONE(of_f64((double)(int64_t)v)); break;
        case 0xba: ONE(of_f64((double)v)); break;
        case 0xbb: ONE(of_f64((double)f32_of(v))); break;
        case 0xbc:
        case 0xbd:
        case 0xbe:
        case 0xbf: break; /* the bits are what the stack has */
        case 0xc0: ONE((uint32_t)(int8_t)v); break;
        case 0xc1: ONE((uint32_t)(int16_t)v); break;
        case 0xc2: ONE((int64_t)(int8_t)v); break;
        case 0xc3: ONE((int64_t)(int16_t)v); break;
        case 0xc4: ONE((int64_t)(int32_t)v); break;
        case 0xfc:
            n = u32(&pc);
            if (n < 8) {
                ONE(whole(n & 2 ? f64_of(v) : (double)f32_of(v), n & 4 ? 64 : 32, !(n & 1), 1, here));
            } else if (n == 10 || n == 11) {
                uint32_t size = (uint32_t)sp[-1], from = (uint32_t)sp[-2], to = (uint32_t)sp[-3];
                sp -= 3;
                pc += n == 10 ? 2 : 1;
                if (n == 10) memmove(reach(to, size, here), reach(from, size, here), size);
                else memset(reach(to, size, here), (int)(from & 255), size);
            } else {
                trap("an instruction that wasm_run.h does not have (0xfc)", here);
            }
            break;
        default:
            printf("instruction 0x%02x\n", op);
            trap("an instruction that wasm_run.h does not have", here);
        }
    }
}

/* ---------------------------------------------------------------- from here to the module */

static uint32_t exported(const char *name, uint8_t kind) {
    uint32_t i;
    for (i = 0; i < exports_n; i++)
        if (exports[i].kind == kind && !strcmp(exports[i].name, name)) return i;
    printf("FAILED: the module does not export %s\n", name);
    exit(1);
}

/* W(name, arguments as 64 bits each) */
static uint64_t enter(const char *name, const uint64_t *args, uint32_t n) {
    uint32_t f = exports[exported(name, 0)].index, i;
    uint64_t *before = sp;
    CHECK(functions[f].type.params == n);
    for (i = 0; i < n; i++) PUSH(args[i]);
    call(f);
    i = functions[f].type.results;
    sp = before;
    return i ? sp[0] : 0;
}
#define W(name, ...) enter(name, (const uint64_t[]){__VA_ARGS__}, (uint32_t)(sizeof((const uint64_t[]){__VA_ARGS__}) / sizeof(uint64_t)))
#define RC(name, ...) ((int32_t)(uint32_t)W(name, __VA_ARGS__))

static uint32_t room(size_t n) {
    uint32_t p = (uint32_t)W("aaud_wasm_alloc", n);
    if (!p) trap("no memory for the test", 0);
    return p;
}
static uint32_t give(const void *from, size_t n) {
    uint32_t p = room(n);
    memcpy(memory + p, from, n);
    return p;
}
static void leave(uint32_t p) { W("aaud_wasm_free", p); }
static int same(uint32_t p, const void *here, size_t n) { return !memcmp(reach(p, n, 0), here, n); }
static uint32_t word_at(uint32_t p) {
    uint32_t v;
    memcpy(&v, reach(p, 4, 0), 4);
    return v;
}
static int same_text(uint64_t p, const char *here) { return same((uint32_t)p, here, strlen(here) + 1); }

/* ---------------------------------------------------------------- the comparison */

enum { N = 4000 };
static float noise[8 * N], ours[8 * N];

static void noises(size_t n) {
    static const double HARD[] = {0, 1, -1, 1e30, -1e30, 1e-45, 1e-38, 0.999999999, 0.5 / 32768, 1.5 / 32768};
    size_t i;
    for (i = 0; i < n; i++) noise[i] = rnd() % 16 ? frnd() : (float)HARD[rnd() % 10];
}

static void wasm_samples(void) {
    uint32_t from, to, seed, their_seed, p, q, a, b, i;
    aaud_meter_info m;
    double phase = 0.125, their_phase;
    uint32_t info = room(sizeof m), state = room(8);
    for (from = 0; from < 5; from++) {
        for (to = 0; to < 5; to++) {
            noises(2 * N);
            if (from) aaud_convert(noise, AAUD_FMT_F32, noise, (int)from, 2 * N, 0);
            p = give(noise, 2 * N * sizeof(float));
            q = room(2 * N * sizeof(float));
            CHECK(!RC("aaud_convert", p, from, q, to, 2 * N, 0) && !aaud_convert(noise, (int)from, ours, (int)to, 2 * N, 0) && same(q, ours, 2 * N * aaud_fmt_bytes((int)to)));
            seed = their_seed = 5;
            memcpy(memory + state, &their_seed, 4);
            CHECK(!RC("aaud_convert", p, from, p, to, 2 * N, state) && !aaud_convert(noise, (int)from, noise, (int)to, 2 * N, &seed));
            CHECK(same(p, noise, 2 * N * aaud_fmt_bytes((int)to)) && word_at(state) == seed);
            leave(p);
            leave(q);
        }
    }
    for (a = 1; a <= 8; a++) {
        for (b = 1; b <= 8; b++) {
            noises(100 * 8);
            p = give(noise, 100 * 8 * sizeof(float));
            CHECK(!RC("aaud_remix", p, a, p, b, 100) && !aaud_remix(noise, a, ours, b, 100) && same(p, ours, 100 * b * sizeof(float)));
            leave(p);
        }
        noises(N * a);
        p = give(noise, N * a * sizeof(float));
        CHECK(!RC("aaud_meter", p, a, N, info) && !aaud_meter(noise, a, N, &m) && same(info, &m, sizeof m));
        CHECK(!RC("aaud_limit", p, a, N, of_f32(0.75f)) && !aaud_limit(noise, a, N, 0.75f) && same(p, noise, N * a * sizeof(float)));
        memcpy(memory + state, &phase, 8);
        CHECK(!RC("aaud_tone_gen", p, a, N, 44100, of_f32(997.5f), of_f32(0.8f), state) && !aaud_tone_gen(ours, a, N, 44100, 997.5f, 0.8f, &phase));
        memcpy(&their_phase, memory + state, 8);
        CHECK(same(p, ours, N * a * sizeof(float)) && their_phase == phase);
        leave(p);
    }
    for (i = 0; i < 12; i++) CHECK(same_text(W("aaud_strerror", (uint32_t)-(int)i), aaud_strerror(-(int)i)) && W("aaud_fmt_bytes", i) == aaud_fmt_bytes((int)i));
    CHECK(same_text(enter("aaud_version", 0, 0), AAUD_VERSION) && same_text(W("aaud_backend_name", 3), "alsa"));
    CHECK(RC("aaud_convert", 0, 0, info, 0, 5, 0) == AAUD_ERR_ARG && RC("aaud_tone_gen", info, 1, 1, 48000, of_f32(1e9f), 0, 0) == AAUD_ERR_ARG);
    leave(info);
    leave(state);
}

static void wasm_resampler(void) {
    static const uint32_t PAIR[][2] = {{44100, 48000}, {48000, 44100}, {48000, 16000}, {8000, 48000}, {384000, 8000}, {44100, 44100}};
    uint32_t in = room(500 * 2 * sizeof(float)), out = room(8 * N * sizeof(float)), slot = room(8), i, q, turn, theirs;
    for (i = 0; i < 6; i++) {
        for (q = 0; q < 3; q++) {
            aaud_resampler *rs = 0;
            size_t n = 0;
            CHECK(!RC("aaud_resampler_create", PAIR[i][0], PAIR[i][1], 2, q, slot) && !aaud_resampler_create(PAIR[i][0], PAIR[i][1], 2, (int)q, &rs));
            theirs = word_at(slot);
            for (turn = 0; turn < 6; turn++) {
                uint32_t frames = rnd() % 501;
                noises(1000);
                memcpy(memory + in, noise, sizeof(float) * 1000);
                CHECK(W("aaud_resampler_max_out", theirs, frames) == aaud_resampler_max_out(rs, frames));
                CHECK(!RC("aaud_resampler_process", theirs, in, frames, out, 4 * N, slot) && !aaud_resampler_process(rs, noise, frames, ours, 4 * N, &n));
                CHECK(word_at(slot) == n && same(out, ours, n * 2 * sizeof(float)));
                if (turn == 3) {
                    W("aaud_resampler_reset", theirs);
                    aaud_resampler_reset(rs);
                }
            }
            CHECK(!RC("aaud_resampler_flush", theirs, out, 4 * N, slot) && !aaud_resampler_flush(rs, ours, 4 * N, &n) && word_at(slot) == n && same(out, ours, n * 2 * sizeof(float)));
            W("aaud_resampler_destroy", theirs);
            aaud_resampler_destroy(rs);
        }
    }
    CHECK(RC("aaud_resampler_create", 1, 48000, 2, 0, slot) == AAUD_ERR_ARG && !word_at(slot));
    leave(in);
    leave(out);
    leave(slot);
}

static void wasm_wav(void) {
    uint32_t slot = room(16), info = room(sizeof(aaud_wav_info)), head = room(AAUD_WAV_HEADER_MAX), fmt, i, turn, p;
    uint8_t mine[AAUD_WAV_HEADER_MAX];
    for (fmt = 0; fmt < 5; fmt++) {
        uint8_t *file = 0, bent[400];
        size_t len = 0, n = 0;
        noises(30);
        p = give(noise, 30 * sizeof(float));
        CHECK(!RC("aaud_wav_encode", p, 48000, 3, fmt, 10, slot, slot + 4) && !aaud_wav_encode(noise, 48000, 3, (int)fmt, 10, &file, &len));
        CHECK(word_at(slot + 4) == len && same(word_at(slot), file, len));
        W("aaud_free", word_at(slot));
        leave(p);
        CHECK(!RC("aaud_wav_header_write", head, AAUD_WAV_HEADER_MAX, 96000, 2, fmt, (uint64_t)5000000000u, slot) && !aaud_wav_header_write(mine, sizeof mine, 96000, 2, (int)fmt, 5000000000u, &n));
        CHECK(word_at(slot) == n && same(head, mine, n));
        for (turn = 0; turn < 300; turn++) { /* the same answer to files that are cut and bent */
            aaud_wav_info w;
            float *pcm = 0;
            size_t size = turn % 3 ? len : rnd() % (len + 1);
            int rc, theirs;
            memset(&w, 0, sizeof w);
            memcpy(bent, file, len);
            for (i = turn ? rnd() % 4 : 0; i; i--) bent[rnd() % len] = (uint8_t)rnd();
            p = give(bent, size);
            rc = aaud_wav_decode_f32(bent, size, &w, &pcm, &n);
            theirs = RC("aaud_wav_decode_f32", p, size, info, slot, slot + 4);
            if (!CHECK(theirs == rc && same(info, &w, sizeof w) && word_at(slot + 4) == n && (rc || same(word_at(slot), pcm, n * w.channels * sizeof(float))))) printf("format %u, turn %u: %d, %d\n", (unsigned)fmt, (unsigned)turn, rc, theirs);
            CHECK(RC("aaud_wav_probe", p, size, info) == rc && same(info, &w, sizeof w));
            W("aaud_free", word_at(slot));
            aaud_free(pcm);
            leave(p);
        }
        aaud_free(file);
    }
    leave(slot);
    leave(info);
    leave(head);
}

static void wasm_ring_and_memory(void) {
    uint32_t slot = room(8), io = room(4000), ring, put = 0, got = 0, i, k, bad = 0, first, many[200], before;
    CHECK(!RC("aaud_ring_create", 100, 4, slot));
    ring = word_at(slot);
    CHECK(W("aaud_ring_capacity", ring) == 128);
    for (i = 0; i < 2000; i++) {
        uint32_t want = rnd() % 200, n;
        for (k = 0; k < want; k++) {
            n = put + k;
            memcpy(memory + io + 4 * k, &n, 4);
        }
        put += (uint32_t)W("aaud_ring_write", ring, io, want);
        n = (uint32_t)W("aaud_ring_read", ring, io, rnd() % 200);
        for (k = 0; k < n; k++) bad += word_at(io + 4 * k) != got + k;
        got += n;
        bad += W("aaud_ring_avail_read", ring) != put - got || W("aaud_ring_avail_write", ring) != 128 - (put - got);
    }
    CHECK(!bad && got > 50000);
    W("aaud_ring_reset", ring);
    CHECK(!W("aaud_ring_avail_read", ring) && RC("aaud_ring_create", 0, 4, slot) == AAUD_ERR_ARG);
    W("aaud_ring_destroy", ring);
    leave(io);
    leave(slot);
    /* until the host has no more pages: an error, and everything goes on */
    first = room(8);
    before = pages;
    for (i = 0; i < 200 && (many[i] = (uint32_t)W("aaud_wasm_alloc", (uint64_t)1 << 20)) != 0; i++) {}
    CHECK(i > 30 && i < 200 && pages > before && pages <= PAGES_MAX);
    CHECK(RC("aaud_ring_create", 1 << 20, 4, first) == AAUD_ERR_NOMEM && !word_at(first) && RC("aaud_resampler_create", 48000, 44100, 8, 2, first) != AAUD_ERR_ARG);
    W("aaud_resampler_destroy", word_at(first));
    while (i) leave(many[--i]);
    CHECK(!RC("aaud_ring_create", 1 << 20, 4, first));
    W("aaud_ring_destroy", word_at(first));
    leave(first);
    CHECK(!W("aaud_wasm_alloc", 0xffffffffu) && !W("aaud_wasm_alloc", 0xfffffff0u) && room(8) == first); /* nothing was lost */
    enter("aaud_wasm_reset", 0, 0);
    CHECK(W("aaud_wasm_alloc", 8) <= first);
}

static int wasm_main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "wasm") != 0) return 0;
    if (!load_module(argv[2])) {
        printf("FAILED: %s: not a module that can be run (%u imports)\n", argv[2], (unsigned)imports_n);
        exit(1);
    }
    CHECK(!imports_n && exports[exported("memory", 2)].index == 0 && globals_n > 0 && sigs_n > 0);
    wasm_samples();
    wasm_resampler();
    wasm_wav();
    wasm_ring_and_memory();
    CHECK(sp == stack && lp == labels);
    return 1;
}
