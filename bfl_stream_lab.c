/*
 * bfl_stream_lab.c — Dedicated 1D Research Engine for BFL-Stream
 *
 * Supports variable power-of-2 tape widths L in {32, 64, 128, 256} and five
 * 1D blank-child single-tape virtual machines:
 *   - imp            (BFL-Imp: imperative + matched brackets)
 *   - inertial       (BFL-Inertial: AutoWrite + Inertial + Bounce)
 *   - stream         (BFL-Stream: AutoWrite + Inertial + matched brackets)
 *   - reflect        (BFL-Reflect: BFL-Imp + `s` toggles child-tape read)
 *   - stream-reflect (BFL-Stream-Reflect: BFL-Stream + `s` toggles child-tape read)
 *
 * Modes:
 *   --survey      Multithreaded survey across N random seeds (CSV + top Class-4 traces + damage classification)
 *   --perturb     Exhaustive L*10 single-tile mutation & damage-spreading analysis around a seed DNA
 *   --hillclimb   Multi-seed evolutionary (1+lambda) hill-climbing maximizing LZ77 Class-4 complexity
 */

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_L            256
#define BF_INST_COUNT    11
#define MAX_INST_STEPS   25600
#define BF7_INST_STEPS   4096
#define MAX_GENS_CAP     200000
#define BRENT_THRESHOLD  2048
#define WORK_CHUNK_SIZE  2048

static const char INS_CHARS[BF_INST_COUNT] = {
    'o', '<', '>', '{', '}', 'l', 'r', 's', 'p', 'w', 'm'
};

typedef enum {
    OP_O = 0, OP_MRL, OP_MRR, OP_MWL, OP_MWR,
    OP_MIL, OP_MIR, OP_S, OP_WP, OP_WE, OP_WM
} OpCode;

typedef enum {
    VM_IMP = 0,
    VM_INERTIAL,
    VM_STREAM,
    VM_REFLECT,
    VM_STREAM_REFLECT,
    VM_COUNT
} VmKind;

static const char *const VM_NAMES[VM_COUNT] = {
    [VM_IMP]            = "bfl-imp",
    [VM_INERTIAL]       = "bfl-inertial",
    [VM_STREAM]         = "bfl-stream",
    [VM_REFLECT]        = "bfl-reflect",
    [VM_STREAM_REFLECT] = "bfl-stream-reflect",
};

static bool parse_vm(const char *s, VmKind *out)
{
    for (int i = 0; i < VM_COUNT; ++i) {
        if (strcmp(s, VM_NAMES[i]) == 0) { *out = (VmKind)i; return true; }
    }
    if (strcmp(s, "imp") == 0) { *out = VM_IMP; return true; }
    if (strcmp(s, "inertial") == 0) { *out = VM_INERTIAL; return true; }
    if (strcmp(s, "stream") == 0) { *out = VM_STREAM; return true; }
    if (strcmp(s, "reflect") == 0) { *out = VM_REFLECT; return true; }
    if (strcmp(s, "stream-reflect") == 0) { *out = VM_STREAM_REFLECT; return true; }
    return false;
}

/* --------------------------------------------------------------------------
 * Fast PRNG (xoshiro256** seeded via splitmix64)
 * -------------------------------------------------------------------------- */

typedef struct { uint64_t s[4]; } Rng;

static inline uint64_t splitmix64(uint64_t *st)
{
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline void rng_seed(Rng *rng, uint64_t seed)
{
    for (int i = 0; i < 4; ++i) rng->s[i] = splitmix64(&seed);
}

static inline uint64_t rotl64(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t rng_next(Rng *rng)
{
    uint64_t res = rotl64(rng->s[1] * 5, 7) * 9;
    uint64_t t = rng->s[1] << 17;
    rng->s[2] ^= rng->s[0];
    rng->s[3] ^= rng->s[1];
    rng->s[1] ^= rng->s[2];
    rng->s[0] ^= rng->s[3];
    rng->s[2] ^= t;
    rng->s[3] = rotl64(rng->s[3], 45);
    return res;
}

static inline uint32_t rng_bound(Rng *rng, uint32_t bound)
{
    return (uint32_t)(((uint64_t)(uint32_t)rng_next(rng) * bound) >> 32);
}

/* --------------------------------------------------------------------------
 * Tape helpers
 * -------------------------------------------------------------------------- */

typedef struct {
    _Alignas(8) uint8_t bytes[MAX_L];
} Tape;

static inline uint64_t tape_hash(const uint8_t *b, size_t L)
{
    uint64_t h = 0x517cc1b727220a95ULL;
    for (size_t i = 0; i < L; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h ^= w;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

static inline bool tape_eq(const uint8_t *a, const uint8_t *b, size_t L)
{
    return memcmp(a, b, L) == 0;
}

static void format_tape(const uint8_t *b, size_t L, char *out)
{
    for (size_t i = 0; i < L; ++i) out[i] = INS_CHARS[b[i] % BF_INST_COUNT];
    out[L] = '\0';
}

static bool parse_dna(const char *s, uint8_t *out, size_t L)
{
    memset(out, 0, L);
    size_t slen = strlen(s);
    size_t lim = slen < L ? slen : L;
    for (size_t i = 0; i < lim; ++i) {
        int found = -1;
        for (int op = 0; op < BF_INST_COUNT; ++op) {
            if (INS_CHARS[op] == s[i]) { found = op; break; }
        }
        if (found < 0) return false;
        out[i] = (uint8_t)found;
    }
    return true;
}

static void gen_random_tape(Rng *rng, uint8_t *out, size_t L)
{
    for (size_t i = 0; i < L; ++i) {
        out[i] = (uint8_t)rng_bound(rng, BF_INST_COUNT);
    }
}

/* --------------------------------------------------------------------------
 * Variable-Width Single-Tape VM Evaluator (Blank-Child Semantics)
 * -------------------------------------------------------------------------- */

static inline uint16_t find_mir(const uint8_t *src, size_t ins_head, uint16_t cache[MAX_L], bool *ready, size_t L)
{
    if (!*ready) {
        for (size_t i = 0; i < L; ++i) cache[i] = 0xFFFF;
        *ready = true;
    }
    uint16_t tgt = cache[ins_head];
    if (tgt == 0xFFFF) {
        size_t pos = ins_head;
        int depth = 1;
        while (depth > 0 && pos > 0) {
            pos--;
            uint8_t op = src[pos];
            if (op == OP_MIL) depth++;
            else if (op == OP_MIR) depth--;
        }
        tgt = (uint16_t)pos;
        cache[ins_head] = tgt;
    }
    return tgt;
}

static inline uint16_t find_mil(const uint8_t *src, size_t ins_head, uint16_t cache[MAX_L], bool *ready, size_t L)
{
    if (!*ready) {
        for (size_t i = 0; i < L; ++i) cache[i] = 0xFFFF;
        *ready = true;
    }
    uint16_t tgt = cache[ins_head];
    if (tgt == 0xFFFF) {
        size_t pos = ins_head;
        int depth = 1;
        while (depth > 0) {
            pos++;
            if (pos >= L) { pos = L; break; }
            uint8_t op = src[pos];
            if (op == OP_MIR) depth++;
            else if (op == OP_MIL) depth--;
        }
        tgt = (uint16_t)pos;
        cache[ins_head] = tgt;
    }
    return tgt;
}

static void eval_tape(VmKind vm, size_t L, const uint8_t *restrict src, uint8_t *restrict dst)
{
    const size_t mask = L - 1;
    memset(dst, 0, L);

    const bool feat_aw      = (vm == VM_INERTIAL || vm == VM_STREAM || vm == VM_STREAM_REFLECT);
    const bool feat_inert   = (vm == VM_INERTIAL || vm == VM_STREAM || vm == VM_STREAM_REFLECT);
    const bool feat_bounce  = (vm == VM_INERTIAL);
    const bool feat_reflect = (vm == VM_REFLECT  || vm == VM_STREAM_REFLECT);

    size_t read_head = 0;
    size_t write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;
    bool read_from_dst = false;
    const uint8_t *read_tape = src;

    uint16_t jump_cache[MAX_L];
    bool cache_ready = false;

    const size_t cap = feat_bounce ? (BF7_INST_STEPS * (L / 64 > 0 ? L / 64 : 1))
                                   : (MAX_INST_STEPS * (L / 64 > 0 ? L / 64 : 1));

    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < 0 || (size_t)ins_head >= L) break;

        OpCode op = (OpCode)src[ins_head];
        bool jumped = false;
        switch (op) {
            case OP_O:
                break;
            case OP_MRL:
                if (feat_inert) read_dir = -1;
                else read_head = (read_head - 1) & mask;
                break;
            case OP_MRR:
                if (feat_inert) read_dir = 1;
                else read_head = (read_head + 1) & mask;
                break;
            case OP_MWL:
                if (feat_inert) write_dir = -1;
                else write_head = (write_head - 1) & mask;
                break;
            case OP_MWR:
                if (feat_inert) write_dir = 1;
                else write_head = (write_head + 1) & mask;
                break;
            case OP_MIL:
                if (feat_bounce) {
                    if (read_tape[read_head] != 0) ins_dir = -1;
                } else if (read_tape[read_head] != 0) {
                    if (ins_head == 0) return;
                    ins_head = (int)find_mir(src, (size_t)ins_head, jump_cache, &cache_ready, L);
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (feat_bounce) {
                    if (read_tape[read_head] != 0) ins_dir = 1;
                } else if (read_tape[read_head] == 0) {
                    uint16_t tgt = find_mil(src, (size_t)ins_head, jump_cache, &cache_ready, L);
                    if (tgt >= L) return;
                    ins_head = (int)tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                if (feat_reflect) {
                    read_from_dst = !read_from_dst;
                    read_tape = read_from_dst ? dst : src;
                }
                break;
            }
            case OP_WP:
                if (feat_aw) write_delta = 1;
                else {
                    uint8_t v = read_tape[read_head] + 1;
                    dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                }
                break;
            case OP_WE:
                if (feat_aw) write_delta = 0;
                else dst[write_head] = read_tape[read_head];
                break;
            case OP_WM:
                if (feat_aw) write_delta = -1;
                else {
                    uint8_t v = read_tape[read_head];
                    dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                }
                break;
        }

        if (feat_aw) {
            int v = (int)read_tape[read_head] + write_delta;
            if (v < 0) v = BF_INST_COUNT - 1;
            else if (v >= BF_INST_COUNT) v = 0;
            dst[write_head] = (uint8_t)v;
        }
        if (feat_inert) {
            read_head = (read_head + (size_t)read_dir) & mask;
            write_head = (write_head + (size_t)write_dir) & mask;
        }
        if (feat_bounce) {
            ins_head += ins_dir;
        } else if (!jumped) {
            ins_head++;
        }
    }
}

/* --------------------------------------------------------------------------
 * Hybrid L1 TapeSet + O(1)-RAM Brent Cycle Detector
 * -------------------------------------------------------------------------- */

typedef struct {
    uint64_t hash;
    uint32_t idx;
    uint32_t gen;
} HashSlot;

typedef struct {
    HashSlot *slots;
    size_t cap;
    size_t count;
    uint32_t gen;
    Tape *hist;
    size_t hist_cap;
    size_t hist_count;
} CycleScratch;

static void cs_init(CycleScratch *cs)
{
    cs->cap = 4096;
    cs->slots = calloc(cs->cap, sizeof(HashSlot));
    cs->count = 0;
    cs->gen = 1;
    cs->hist_cap = BRENT_THRESHOLD + 4;
    cs->hist = malloc(cs->hist_cap * sizeof(Tape));
    cs->hist_count = 0;
}

static void cs_free(CycleScratch *cs)
{
    free(cs->slots);
    free(cs->hist);
}

static void cs_reset(CycleScratch *cs)
{
    cs->count = 0;
    cs->hist_count = 0;
    cs->gen++;
    if (cs->gen == 0) {
        memset(cs->slots, 0, cs->cap * sizeof(HashSlot));
        cs->gen = 1;
    }
}

static size_t cs_insert(CycleScratch *cs, size_t idx, size_t L)
{
    uint64_t h = tape_hash(cs->hist[idx].bytes, L);
    size_t mask = cs->cap - 1;
    size_t pos = (size_t)h & mask;
    uint32_t g = cs->gen;
    while (cs->slots[pos].gen == g) {
        if (cs->slots[pos].hash == h) {
            size_t ex = cs->slots[pos].idx;
            if (tape_eq(cs->hist[ex].bytes, cs->hist[idx].bytes, L)) {
                return idx - ex;
            }
        }
        pos = (pos + 1) & mask;
    }
    cs->slots[pos].hash = h;
    cs->slots[pos].idx = (uint32_t)idx;
    cs->slots[pos].gen = g;
    cs->count++;
    return 0;
}

typedef struct {
    size_t cycle;
    size_t seq;
    bool used_brent;
} CycleRes;

static CycleRes detect_cycle(CycleScratch *cs, VmKind vm, size_t L, const uint8_t *seed, size_t max_gens)
{
    CycleRes r = {0};
    cs_reset(cs);
    memcpy(cs->hist[0].bytes, seed, L);
    cs->hist_count = 1;
    (void)cs_insert(cs, 0, L);

    size_t lim = BRENT_THRESHOLD < max_gens ? BRENT_THRESHOLD : max_gens;
    for (size_t g = 1; g <= lim; ++g) {
        eval_tape(vm, L, cs->hist[g - 1].bytes, cs->hist[g].bytes);
        cs->hist_count = g + 1;
        size_t cyc = cs_insert(cs, g, L);
        if (cyc) {
            r.cycle = cyc;
            r.seq = g;
            r.used_brent = false;
            return r;
        }
    }
    if (lim >= max_gens) {
        r.cycle = 0;
        r.seq = max_gens;
        return r;
    }

    // Brent O(1)-RAM fallback
    r.used_brent = true;
    Tape tort = cs->hist[lim];
    Tape hare = tort;
    Tape tmp;
    size_t tort_idx = lim;
    size_t power = 1, lam = 1;
    if (tort_idx >= max_gens) power = max_gens;

    for (;;) {
        eval_tape(vm, L, hare.bytes, tmp.bytes);
        memcpy(hare.bytes, tmp.bytes, L);
        if (tape_eq(tort.bytes, hare.bytes, L)) break;
        if (tort_idx >= max_gens && lam >= max_gens) {
            r.cycle = 0; r.seq = max_gens; return r;
        }
        if (lam == power && tort_idx < max_gens) {
            memcpy(tort.bytes, hare.bytes, L);
            tort_idx += lam;
            power = (tort_idx >= max_gens) ? max_gens : (power * 2);
            lam = 0;
        }
        lam++;
    }
    if (lam > max_gens) { r.cycle = 0; r.seq = max_gens; return r; }

    Tape p1, p2;
    memcpy(p1.bytes, seed, L);
    memcpy(p2.bytes, seed, L);
    for (size_t i = 0; i < lam; ++i) {
        eval_tape(vm, L, p2.bytes, tmp.bytes);
        memcpy(p2.bytes, tmp.bytes, L);
    }
    size_t mu = 0;
    size_t mu_lim = max_gens - lam;
    while (!tape_eq(p1.bytes, p2.bytes, L)) {
        if (mu >= mu_lim) { r.cycle = 0; r.seq = max_gens; return r; }
        eval_tape(vm, L, p1.bytes, tmp.bytes); memcpy(p1.bytes, tmp.bytes, L);
        eval_tape(vm, L, p2.bytes, tmp.bytes); memcpy(p2.bytes, tmp.bytes, L);
        mu++;
    }
    r.cycle = lam;
    r.seq = mu + lam;
    return r;
}

/* --------------------------------------------------------------------------
 * LZ77 Delta-Stream Class-4 Complexity Scorer (Variable Width L)
 * -------------------------------------------------------------------------- */

#define CX_MAX_WIN   256
#define LZ_WIN       4096
#define LZ_HASH_SZ   4096
#define LZ_HASH_MASK (LZ_HASH_SZ - 1)
#define LZ_MIN_MATCH 3
#define LZ_MAX_MATCH 258
#define LZ_MAX_CHAIN 8

typedef struct {
    uint8_t raw[CX_MAX_WIN * MAX_L];
    uint8_t delta[CX_MAX_WIN * MAX_L];
    int32_t head[LZ_HASH_SZ];
    int32_t prev[CX_MAX_WIN * MAX_L];
} CxScratch;

typedef struct {
    size_t score;
    size_t active_cols;
    double lz_per_row;
    double h_delta;
    size_t rows;
} CxMetrics;

static inline uint32_t lz_hash3(const uint8_t *p)
{
    return (((uint32_t)p[0] * 257u) ^ ((uint32_t)p[1] * 65537u) ^ ((uint32_t)p[2] * 16777259u)) & LZ_HASH_MASK;
}

static size_t lz77_tokens(const uint8_t *buf, size_t len, int32_t head[LZ_HASH_SZ], int32_t *prev)
{
    memset(head, -1, sizeof(int32_t) * LZ_HASH_SZ);
    size_t tokens = 0, i = 0;
    while (i < len) {
        if (i + LZ_MIN_MATCH > len) { tokens++; i++; continue; }
        uint32_t h = lz_hash3(buf + i);
        int32_t cand = head[h];
        size_t best_len = 0;
        size_t max_len = len - i;
        if (max_len > LZ_MAX_MATCH) max_len = LZ_MAX_MATCH;
        int chain = 0;
        while (cand >= 0 && chain < LZ_MAX_CHAIN) {
            if (i - (size_t)cand > LZ_WIN) break;
            if (buf[cand] == buf[i] && buf[cand + 1] == buf[i + 1] && buf[cand + 2] == buf[i + 2]) {
                size_t m = 3;
                while (m < max_len && buf[(size_t)cand + m] == buf[i + m]) m++;
                if (m > best_len) { best_len = m; if (best_len == max_len) break; }
            }
            cand = prev[cand];
            chain++;
        }
        prev[i] = head[h];
        head[h] = (int32_t)i;
        if (best_len >= LZ_MIN_MATCH) {
            tokens++;
            size_t lim = best_len <= 32 ? best_len : 8;
            for (size_t k = 1; k < lim && i + k + LZ_MIN_MATCH <= len; ++k) {
                uint32_t hk = lz_hash3(buf + i + k);
                prev[i + k] = head[hk];
                head[hk] = (int32_t)(i + k);
            }
            i += best_len;
        } else {
            tokens++;
            i++;
        }
    }
    return tokens;
}

static CxMetrics score_cx(
    CxScratch *sc,
    const CycleScratch *cs,
    VmKind vm,
    size_t L,
    const uint8_t *seed,
    CycleRes cres)
{
    CxMetrics m = {0};
    size_t total_gens = (cres.cycle > 0) ? (cres.seq + 1) : (cres.seq + 1);
    size_t win = total_gens > CX_MAX_WIN ? CX_MAX_WIN : total_gens;
    if (win < 18) return m;

    if (!cres.used_brent && cs && cs->hist_count >= win) {
        for (size_t t = 0; t < win; ++t) memcpy(sc->raw + t * L, cs->hist[t].bytes, L);
    } else {
        Tape cur, nxt;
        memcpy(cur.bytes, seed, L);
        memcpy(sc->raw, cur.bytes, L);
        for (size_t t = 1; t < win; ++t) {
            eval_tape(vm, L, cur.bytes, nxt.bytes);
            memcpy(sc->raw + t * L, nxt.bytes, L);
            memcpy(cur.bytes, nxt.bytes, L);
        }
    }

    size_t rows = win - 2;
    uint16_t col_ch[MAX_L] = {0};
    size_t nz_cnt[BF_INST_COUNT] = {0};
    size_t total_nz = 0;

    for (size_t r = 0; r < rows; ++r) {
        const uint8_t *pr = sc->raw + (r + 1) * L;
        const uint8_t *cr = sc->raw + (r + 2) * L;
        uint8_t *dr = sc->delta + r * L;
        for (size_t x = 0; x < L; ++x) {
            if (cr[x] == pr[x]) {
                dr[x] = 0;
            } else {
                dr[x] = (uint8_t)(cr[x] + 1);
                col_ch[x]++;
                nz_cnt[cr[x] % BF_INST_COUNT]++;
                total_nz++;
            }
        }
    }

    size_t active = 0;
    for (size_t x = 0; x < L; ++x) if (col_ch[x] >= 2) active++;
    if (active == 0 || total_nz == 0) return m;

    double hd = 0.0;
    for (int op = 0; op < BF_INST_COUNT; ++op) {
        if (nz_cnt[op] > 0) {
            double p = (double)nz_cnt[op] / (double)total_nz;
            hd -= p * log2(p);
        }
    }
    size_t lz = lz77_tokens(sc->delta, rows * L, sc->head, sc->prev);
    double tpr = (double)lz / (double)rows;
    // Normalize tokens per row by (L/64) so scores are comparable across L=64, 128, 256!
    double norm_tpr = tpr / ((double)L / 64.0);
    double col_f = (double)active / (double)L;
    double ent_f = hd / 3.4594316186372973;
    double dur_f = (rows >= 128) ? 1.0 : ((double)rows / 128.0);
    double raw_s = 100.0 * norm_tpr * col_f * (0.4 + 0.6 * ent_f) * dur_f;

    m.score = (size_t)(raw_s + 0.5);
    m.active_cols = active;
    m.lz_per_row = norm_tpr;
    m.h_delta = hd;
    m.rows = rows;
    return m;
}

/* --------------------------------------------------------------------------
 * Single-Tile Perturbation / Damage-Spreading Analyzer
 * -------------------------------------------------------------------------- */

typedef struct {
    double mean_dmg_frac;     // Average Hamming distance / L across generations 1..T
    double final_dmg_frac;    // Hamming distance / L at generation T
    double peak_dmg_frac;     // Peak Hamming distance / L
    double localized_frac;    // Fraction of 1-tile mutants with 0 < mean_dmg < 0.35 (localized!)
    double chaotic_frac;      // Fraction of 1-tile mutants with mean_dmg >= 0.35 (chaotic cone!)
    double zero_frac;         // Fraction of 1-tile mutants with mean_dmg == 0 (immune / frozen!)
    double dmg_entropy;       // Spatial entropy of where damage lands
} DamageProfile;

static DamageProfile measure_damage_sample(
    VmKind vm,
    size_t L,
    const uint8_t *seed,
    size_t gens,
    size_t n_mutants, // 0 = exhaustive all L*10
    Rng *rng,
    FILE *per_pos_csv)
{
    DamageProfile dp = {0};
    if (gens > 128) gens = 128;

    uint8_t base[129][MAX_L];
    memcpy(base[0], seed, L);
    for (size_t t = 1; t <= gens; ++t) {
        eval_tape(vm, L, base[t - 1], base[t]);
    }

    size_t total_trials = (n_mutants == 0) ? (L * 10) : n_mutants;
    double sum_mean = 0.0, sum_final = 0.0, sum_peak = 0.0;
    size_t cnt_zero = 0, cnt_loc = 0, cnt_chaos = 0;
    size_t col_hits[MAX_L] = {0};
    size_t total_hits = 0;

    for (size_t pos = 0; pos < L; ++pos) {
        size_t trials_here = (n_mutants == 0) ? 10 : 0;
        if (n_mutants != 0) continue;
        double pos_mean_sum = 0.0, pos_final_sum = 0.0;
        size_t pos_loc = 0, pos_chaos = 0, pos_zero = 0;

        for (size_t k = 0; k < trials_here; ++k) {
            uint8_t m_cur[MAX_L], m_nxt[MAX_L];
            memcpy(m_cur, seed, L);
            uint8_t orig = seed[pos];
            uint8_t alt = (uint8_t)((orig + 1 + k) % BF_INST_COUNT);
            m_cur[pos] = alt;

            double sum_d = 0.0, peak_d = 0.0, last_d = 0.0;
            for (size_t t = 1; t <= gens; ++t) {
                eval_tape(vm, L, m_cur, m_nxt);
                size_t diff = 0;
                for (size_t x = 0; x < L; ++x) {
                    if (m_nxt[x] != base[t][x]) {
                        diff++;
                        col_hits[x]++;
                        total_hits++;
                    }
                }
                double frac = (double)diff / (double)L;
                sum_d += frac;
                if (frac > peak_d) peak_d = frac;
                last_d = frac;
                memcpy(m_cur, m_nxt, L);
            }
            double md = sum_d / (double)gens;
            sum_mean += md;
            sum_final += last_d;
            sum_peak += peak_d;
            pos_mean_sum += md;
            pos_final_sum += last_d;
            if (md == 0.0) { cnt_zero++; pos_zero++; }
            else if (md < 0.35) { cnt_loc++; pos_loc++; }
            else { cnt_chaos++; pos_chaos++; }
        }
        if (per_pos_csv) {
            fprintf(per_pos_csv, "%zu,%c,%.4f,%.4f,%zu,%zu,%zu\n",
                    pos, INS_CHARS[seed[pos] % BF_INST_COUNT],
                    pos_mean_sum / 10.0, pos_final_sum / 10.0,
                    pos_zero, pos_loc, pos_chaos);
        }
    }

    if (n_mutants > 0) {
        for (size_t m = 0; m < n_mutants; ++m) {
            size_t pos = rng_bound(rng, (uint32_t)L);
            uint8_t m_cur[MAX_L], m_nxt[MAX_L];
            memcpy(m_cur, seed, L);
            m_cur[pos] = (uint8_t)((seed[pos] + 1 + rng_bound(rng, BF_INST_COUNT - 1)) % BF_INST_COUNT);
            double sum_d = 0.0, peak_d = 0.0, last_d = 0.0;
            for (size_t t = 1; t <= gens; ++t) {
                eval_tape(vm, L, m_cur, m_nxt);
                size_t diff = 0;
                for (size_t x = 0; x < L; ++x) {
                    if (m_nxt[x] != base[t][x]) {
                        diff++;
                        col_hits[x]++;
                        total_hits++;
                    }
                }
                double frac = (double)diff / (double)L;
                sum_d += frac;
                if (frac > peak_d) peak_d = frac;
                last_d = frac;
                memcpy(m_cur, m_nxt, L);
            }
            double md = sum_d / (double)gens;
            sum_mean += md;
            sum_final += last_d;
            sum_peak += peak_d;
            if (md == 0.0) cnt_zero++;
            else if (md < 0.35) cnt_loc++;
            else cnt_chaos++;
        }
    }

    dp.mean_dmg_frac  = sum_mean / (double)total_trials;
    dp.final_dmg_frac = sum_final / (double)total_trials;
    dp.peak_dmg_frac  = sum_peak / (double)total_trials;
    dp.zero_frac      = (double)cnt_zero / (double)total_trials;
    dp.localized_frac = (double)cnt_loc / (double)total_trials;
    dp.chaotic_frac   = (double)cnt_chaos / (double)total_trials;

    if (total_hits > 0) {
        double h = 0.0;
        for (size_t x = 0; x < L; ++x) {
            if (col_hits[x] > 0) {
                double p = (double)col_hits[x] / (double)total_hits;
                h -= p * log2(p);
            }
        }
        dp.dmg_entropy = h / log2((double)L); // normalized [0..1]
    }
    return dp;
}

/* --------------------------------------------------------------------------
 * Mode 1: Multithreaded Survey & Zoo Sampler (--survey)
 * -------------------------------------------------------------------------- */

typedef struct {
    VmKind vm;
    size_t L;
    size_t total_progs;
    size_t total_chunks;
    uint64_t base_seed;
    size_t max_gens;
    size_t dump_cx_min;
    const char *zoo_csv_path;
    const char *trace_dir;

    _Atomic size_t next_chunk;
    _Atomic size_t cyc_gt1;
    _Atomic size_t cyc_ge30;
    _Atomic size_t seq_ge100;
    _Atomic size_t seq_ge1k;
    _Atomic size_t max_cycle;
    _Atomic size_t max_seq;
    _Atomic size_t cx_cands;
    _Atomic size_t cx_ge300;
    _Atomic size_t cx_ge600;
    _Atomic size_t peak_cx;
    _Atomic size_t saved_traces;

    pthread_mutex_t io_mu;
    FILE *zoo_fp;
} SurveyShared;

static void write_trace_file(const char *dir, const char *name, VmKind vm, size_t L, const uint8_t *seed, size_t gens)
{
    if (!dir) return;
    mkdir(dir, 0755);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.txt", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) return;

    Tape cur, nxt;
    memcpy(cur.bytes, seed, L);
    char line[MAX_L + 2];
    format_tape(cur.bytes, L, line);
    line[L] = '\n';
    fwrite(line, 1, L + 1, f);
    for (size_t g = 0; g < gens; ++g) {
        eval_tape(vm, L, cur.bytes, nxt.bytes);
        format_tape(nxt.bytes, L, line);
        line[L] = '\n';
        fwrite(line, 1, L + 1, f);
        memcpy(cur.bytes, nxt.bytes, L);
    }
    fclose(f);
}

static void atomic_max(_Atomic size_t *dst, size_t val)
{
    size_t cur = atomic_load_explicit(dst, memory_order_relaxed);
    while (val > cur && !atomic_compare_exchange_weak_explicit(dst, &cur, val, memory_order_relaxed, memory_order_relaxed)) {}
}

static void *survey_worker(void *arg)
{
    SurveyShared *sh = (SurveyShared *)arg;
    CycleScratch cs;
    cs_init(&cs);
    CxScratch *cxs = calloc(1, sizeof(CxScratch));
    Rng rng;

    for (;;) {
        size_t chunk = atomic_fetch_add_explicit(&sh->next_chunk, 1, memory_order_relaxed);
        if (chunk >= sh->total_chunks) break;

        size_t start = chunk * WORK_CHUNK_SIZE;
        size_t end = start + WORK_CHUNK_SIZE;
        if (end > sh->total_progs) end = sh->total_progs;
        rng_seed(&rng, sh->base_seed ^ ((uint64_t)chunk * 0x9e3779b97f4a7c15ULL));

        for (size_t i = start; i < end; ++i) {
            uint8_t seed[MAX_L];
            gen_random_tape(&rng, seed, sh->L);

            CycleRes cr = detect_cycle(&cs, sh->vm, sh->L, seed, sh->max_gens);
            if (cr.cycle > 1) {
                atomic_fetch_add_explicit(&sh->cyc_gt1, 1, memory_order_relaxed);
                if (cr.cycle >= 30) atomic_fetch_add_explicit(&sh->cyc_ge30, 1, memory_order_relaxed);
                atomic_max(&sh->max_cycle, cr.cycle);
            }
            if (cr.seq >= 100) atomic_fetch_add_explicit(&sh->seq_ge100, 1, memory_order_relaxed);
            if (cr.seq >= 1000) atomic_fetch_add_explicit(&sh->seq_ge1k, 1, memory_order_relaxed);
            atomic_max(&sh->max_seq, cr.seq);

            if (cr.seq >= 32 || cr.cycle >= 16) {
                CxMetrics cx = score_cx(cxs, &cs, sh->vm, sh->L, seed, cr);
                atomic_fetch_add_explicit(&sh->cx_cands, 1, memory_order_relaxed);
                if (cx.score >= 300) atomic_fetch_add_explicit(&sh->cx_ge300, 1, memory_order_relaxed);
                if (cx.score >= 600) atomic_fetch_add_explicit(&sh->cx_ge600, 1, memory_order_relaxed);
                size_t prev_peak = atomic_load_explicit(&sh->peak_cx, memory_order_relaxed);
                bool new_peak = cx.score > prev_peak;
                if (new_peak) atomic_max(&sh->peak_cx, cx.score);

                if (sh->zoo_fp && (cx.score >= sh->dump_cx_min || cr.cycle >= 500 || new_peak)) {
                    Rng drng;
                    rng_seed(&drng, sh->base_seed ^ (uint64_t)i * 0xbf58476d1ce4e5b9ULL);
                    size_t dmg_gens = cr.seq < 96 ? cr.seq : 96;
                    if (dmg_gens < 32) dmg_gens = 32;
                    DamageProfile dp = measure_damage_sample(sh->vm, sh->L, seed, dmg_gens, 16, &drng, NULL);
                    char dna[MAX_L + 1];
                    format_tape(seed, sh->L, dna);

                    pthread_mutex_lock(&sh->io_mu);
                    fprintf(sh->zoo_fp, "%s,%zu,%zu,%zu,%zu,%zu,%.3f,%.3f,%zu,%.4f,%.4f,%.4f,%.4f,%.4f,%s\n",
                            VM_NAMES[sh->vm], sh->L, i, cr.cycle, cr.seq,
                            cx.active_cols, cx.lz_per_row, cx.h_delta, cx.score,
                            dp.mean_dmg_frac, dp.final_dmg_frac,
                            dp.zero_frac, dp.localized_frac, dp.chaotic_frac, dna);

                    size_t n_saved = atomic_load_explicit(&sh->saved_traces, memory_order_relaxed);
                    if (sh->trace_dir && (new_peak || (n_saved < 12 && cx.score >= sh->dump_cx_min))) {
                        char tname[128];
                        snprintf(tname, sizeof(tname), "%s_L%zu_cx%zu_c%zu_s%zu",
                                 VM_NAMES[sh->vm], sh->L, cx.score, cr.cycle, cr.seq);
                        size_t dump_g = cr.seq > 512 ? 512 : cr.seq;
                        write_trace_file(sh->trace_dir, tname, sh->vm, sh->L, seed, dump_g);
                        atomic_fetch_add_explicit(&sh->saved_traces, 1, memory_order_relaxed);
                    }
                    pthread_mutex_unlock(&sh->io_mu);
                }
            }
        }
    }

    free(cxs);
    cs_free(&cs);
    return NULL;
}

/* --------------------------------------------------------------------------
 * Mode 3: Multi-Seed Evolutionary Hill-Climbing (--hillclimb)
 * -------------------------------------------------------------------------- */

static void run_hillclimb(VmKind vm, size_t L, size_t n_seeds, size_t steps, size_t lambda, uint64_t base_seed, const char *csv_path)
{
    FILE *fp = csv_path ? fopen(csv_path, "w") : stdout;
    if (!fp) { fprintf(stderr, "Failed to open %s\n", csv_path); return; }
    fprintf(fp, "vm,L,run_seed,step,score,cycle,seq,active_cols,h_delta,dna\n");

    CycleScratch cs;
    cs_init(&cs);
    CxScratch *cxs = calloc(1, sizeof(CxScratch));

    for (size_t r = 0; r < n_seeds; ++r) {
        Rng rng;
        rng_seed(&rng, base_seed + r * 9973ULL);

        // Start from first random tape with cycle > 1 or seq >= 16 (up to 5000 tries, else random)
        uint8_t best[MAX_L];
        CycleRes best_cr = {0};
        CxMetrics best_cx = {0};
        gen_random_tape(&rng, best, L);
        best_cr = detect_cycle(&cs, vm, L, best, 2048);
        best_cx = score_cx(cxs, &cs, vm, L, best, best_cr);

        char dna[MAX_L + 1];
        format_tape(best, L, dna);
        fprintf(fp, "%s,%zu,%zu,0,%zu,%zu,%zu,%zu,%.3f,%s\n",
                VM_NAMES[vm], L, r, best_cx.score, best_cr.cycle, best_cr.seq,
                best_cx.active_cols, best_cx.h_delta, dna);

        for (size_t st = 1; st <= steps; ++st) {
            uint8_t cand_best[MAX_L];
            memcpy(cand_best, best, L);
            CycleRes cand_best_cr = best_cr;
            CxMetrics cand_best_cx = best_cx;
            bool improved = false;

            for (size_t k = 0; k < lambda; ++k) {
                uint8_t mut[MAX_L];
                memcpy(mut, best, L);
                // 1 or 2 point mutations
                size_t n_m = (rng_bound(&rng, 4) == 0) ? 2 : 1;
                for (size_t m = 0; m < n_m; ++m) {
                    size_t pos = rng_bound(&rng, (uint32_t)L);
                    mut[pos] = (uint8_t)((mut[pos] + 1 + rng_bound(&rng, BF_INST_COUNT - 1)) % BF_INST_COUNT);
                }
                CycleRes cr = detect_cycle(&cs, vm, L, mut, 2048);
                CxMetrics cx = score_cx(cxs, &cs, vm, L, mut, cr);
                if (cx.score > cand_best_cx.score || (cx.score == cand_best_cx.score && cr.seq > cand_best_cr.seq && !improved)) {
                    memcpy(cand_best, mut, L);
                    cand_best_cr = cr;
                    cand_best_cx = cx;
                    improved = true;
                }
            }
            if (improved) {
                memcpy(best, cand_best, L);
                best_cr = cand_best_cr;
                best_cx = cand_best_cx;
            }
            if (st % 10 == 0 || st == steps) {
                format_tape(best, L, dna);
                fprintf(fp, "%s,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%.3f,%s\n",
                        VM_NAMES[vm], L, r, st, best_cx.score, best_cr.cycle, best_cr.seq,
                        best_cx.active_cols, best_cx.h_delta, dna);
            }
        }
    }

    if (csv_path) fclose(fp);
    free(cxs);
    cs_free(&cs);
}

/* --------------------------------------------------------------------------
 * Main CLI
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    VmKind vm = VM_STREAM;
    size_t L = 64;
    size_t n_progs = 1000000;
    size_t max_gens = MAX_GENS_CAP;
    size_t n_threads = (size_t)sysconf(_SC_NPROCESSORS_ONLN);
    if (n_threads == 0) n_threads = 1;
    uint64_t seed = 20261209;
    size_t dump_cx_min = 400;
    const char *mode = "survey";
    const char *zoo_csv = NULL;
    const char *trace_dir = NULL;
    const char *perturb_dna = NULL;
    const char *pos_csv = NULL;
    size_t hc_seeds = 20, hc_steps = 150, hc_lambda = 16;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--vm") == 0 && i + 1 < argc) {
            if (!parse_vm(argv[++i], &vm)) { fprintf(stderr, "Unknown VM %s\n", argv[i]); return 1; }
        } else if (strcmp(argv[i], "--L") == 0 && i + 1 < argc) {
            L = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            n_progs = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--max-gens") == 0 && i + 1 < argc) {
            max_gens = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-j") == 0 && i + 1 < argc) {
            n_threads = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--cx-min") == 0 && i + 1 < argc) {
            dump_cx_min = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--zoo-csv") == 0 && i + 1 < argc) {
            zoo_csv = argv[++i];
        } else if (strcmp(argv[i], "--trace-dir") == 0 && i + 1 < argc) {
            trace_dir = argv[++i];
        } else if (strcmp(argv[i], "--perturb") == 0 && i + 1 < argc) {
            mode = "perturb";
            perturb_dna = argv[++i];
        } else if (strcmp(argv[i], "--pos-csv") == 0 && i + 1 < argc) {
            pos_csv = argv[++i];
        } else if (strcmp(argv[i], "--hillclimb") == 0) {
            mode = "hillclimb";
        } else if (strcmp(argv[i], "--hc-seeds") == 0 && i + 1 < argc) {
            hc_seeds = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--hc-steps") == 0 && i + 1 < argc) {
            hc_steps = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--hc-lambda") == 0 && i + 1 < argc) {
            hc_lambda = (size_t)strtoull(argv[++i], NULL, 10);
        }
    }

    if (L != 32 && L != 64 && L != 128 && L != 256) {
        fprintf(stderr, "--L must be 32, 64, 128, or 256\n");
        return 1;
    }

    if (strcmp(mode, "perturb") == 0) {
        uint8_t dna[MAX_L];
        if (!parse_dna(perturb_dna, dna, L)) {
            fprintf(stderr, "Invalid DNA string\n");
            return 1;
        }
        CycleScratch cs; cs_init(&cs);
        CxScratch *cxs = calloc(1, sizeof(CxScratch));
        CycleRes cr = detect_cycle(&cs, vm, L, dna, max_gens);
        CxMetrics cx = score_cx(cxs, &cs, vm, L, dna, cr);

        FILE *pfp = pos_csv ? fopen(pos_csv, "w") : NULL;
        if (pfp) fprintf(pfp, "pos,char,mean_dmg,final_dmg,n_zero,n_localized,n_chaotic\n");
        size_t dmg_gens = cr.seq < 96 ? cr.seq : 96;
        if (dmg_gens < 48) dmg_gens = 48;
        DamageProfile dp = measure_damage_sample(vm, L, dna, dmg_gens, 0, NULL, pfp);
        if (pfp) fclose(pfp);

        // Also compute neighborhood robustness: how many of L*10 1-tile mutants remain cycle>1 or cx>=200
        size_t n_mut_cyc = 0, n_mut_cx200 = 0, n_mut_cx500 = 0;
        double sum_mut_cx = 0.0;
        for (size_t pos = 0; pos < L; ++pos) {
            for (size_t k = 0; k < 10; ++k) {
                uint8_t m[MAX_L];
                memcpy(m, dna, L);
                m[pos] = (uint8_t)((dna[pos] + 1 + k) % BF_INST_COUNT);
                CycleRes mcr = detect_cycle(&cs, vm, L, m, 2048);
                CxMetrics mcx = score_cx(cxs, &cs, vm, L, m, mcr);
                if (mcr.cycle > 1) n_mut_cyc++;
                if (mcx.score >= 200) n_mut_cx200++;
                if (mcx.score >= 500) n_mut_cx500++;
                sum_mut_cx += (double)mcx.score;
            }
        }
        double tot_m = (double)(L * 10);
        printf("PERTURB,%s,%zu,%zu,%zu,%zu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,%.1f\n",
               VM_NAMES[vm], L, cr.cycle, cr.seq, cx.score,
               dp.mean_dmg_frac, dp.final_dmg_frac, dp.peak_dmg_frac,
               dp.zero_frac, dp.localized_frac, dp.chaotic_frac, dp.dmg_entropy,
               100.0 * (double)n_mut_cyc / tot_m,
               100.0 * (double)n_mut_cx200 / tot_m,
               100.0 * (double)n_mut_cx500 / tot_m,
               sum_mut_cx / tot_m);

        free(cxs);
        cs_free(&cs);
        return 0;
    }

    if (strcmp(mode, "hillclimb") == 0) {
        run_hillclimb(vm, L, hc_seeds, hc_steps, hc_lambda, seed, zoo_csv);
        return 0;
    }

    // Default: multithreaded --survey
    size_t total_chunks = (n_progs + WORK_CHUNK_SIZE - 1) / WORK_CHUNK_SIZE;
    if (n_threads > total_chunks) n_threads = total_chunks;

    SurveyShared sh = {
        .vm = vm, .L = L, .total_progs = n_progs, .total_chunks = total_chunks,
        .base_seed = seed, .max_gens = max_gens, .dump_cx_min = dump_cx_min,
        .zoo_csv_path = zoo_csv, .trace_dir = trace_dir,
    };
    atomic_init(&sh.next_chunk, 0);
    atomic_init(&sh.cyc_gt1, 0);
    atomic_init(&sh.cyc_ge30, 0);
    atomic_init(&sh.seq_ge100, 0);
    atomic_init(&sh.seq_ge1k, 0);
    atomic_init(&sh.max_cycle, 0);
    atomic_init(&sh.max_seq, 0);
    atomic_init(&sh.cx_cands, 0);
    atomic_init(&sh.cx_ge300, 0);
    atomic_init(&sh.cx_ge600, 0);
    atomic_init(&sh.peak_cx, 0);
    atomic_init(&sh.saved_traces, 0);
    pthread_mutex_init(&sh.io_mu, NULL);

    if (zoo_csv) {
        sh.zoo_fp = fopen(zoo_csv, "w");
        if (sh.zoo_fp) {
            fprintf(sh.zoo_fp, "vm,L,idx,cycle,seq,active_cols,lz_per_row,h_delta,cx_score,dmg_mean,dmg_final,dmg_zero,dmg_loc,dmg_chaos,dna\n");
        }
    }

    pthread_t *ths = calloc(n_threads, sizeof(pthread_t));
    for (size_t t = 0; t < n_threads; ++t) pthread_create(&ths[t], NULL, survey_worker, &sh);
    for (size_t t = 0; t < n_threads; ++t) pthread_join(ths[t], NULL);
    free(ths);

    if (sh.zoo_fp) fclose(sh.zoo_fp);
    pthread_mutex_destroy(&sh.io_mu);

    printf("SURVEY,%s,%zu,%zu,%llu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu\n",
           VM_NAMES[vm], L, n_progs, (unsigned long long)seed,
           atomic_load(&sh.cyc_gt1), atomic_load(&sh.cyc_ge30), atomic_load(&sh.max_cycle),
           atomic_load(&sh.seq_ge100), atomic_load(&sh.seq_ge1k), atomic_load(&sh.max_seq),
           atomic_load(&sh.cx_cands), atomic_load(&sh.cx_ge300), atomic_load(&sh.cx_ge600),
           atomic_load(&sh.peak_cx));
    return 0;
}
