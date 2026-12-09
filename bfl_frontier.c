/*
 * bfl_frontier.c — Frontier Experiments for BFL-Stream
 *
 * Three focused 1D Artificial Life experiments:
 *   1. --open-survey   Open-boundary BFL-Stream survey (translation-invariant
 *                      growing active-window tape in an infinite sea of `o`,
 *                      plus fixed-window absorbing control). Detects gliders /
 *                      spaceships (shift-invariant cycle detection), puffers,
 *                      unbounded growers, and stationary oscillators.
 *
 *   2. --evolve-prog   Programmable 1D Computer: evolves 64-tile BFL-Stream
 *                      (vs BFL-Inertial & BFL-Imp controls) tapes that compute
 *                      exact multi-generation boolean/arithmetic circuits on
 *                      designated input/output pins:
 *                        xor2, maj3, parity4, add2 (48 bits), sort4 (64 bits).
 *
 *   3. --map-elites    Quality-Diversity (MAP-Elites) atlas of diverse Class-4
 *                      species across a 10x8 behavioral grid:
 *                        X = Mean 1-Tile Damage (0%..50%)
 *                        Y = Localized Nonlinear Pairwise Interaction (0%..40%)
 *                      maximizing mesoscale dynamic structural complexity.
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
#include <time.h>
#include <unistd.h>

#define BF_INST_COUNT    11
#define STD_L            64
#define MAX_PROG_L       128
#define MAX_INST_STEPS   25600
#define BF7_INST_STEPS   4096

#define OPEN_BUF         4096
#define OPEN_CENTER      2016
#define OPEN_MAX_GENS    512
#define OPEN_MAX_TRACK_W 1024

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
    VM_COUNT
} VmKind;

static const char *const VM_NAMES[VM_COUNT] = {
    [VM_IMP]      = "bfl-imp",
    [VM_INERTIAL] = "bfl-inertial",
    [VM_STREAM]   = "bfl-stream",
};

static bool parse_vm(const char *s, VmKind *out)
{
    for (int i = 0; i < VM_COUNT; ++i) {
        if (strcmp(s, VM_NAMES[i]) == 0) { *out = (VmKind)i; return true; }
    }
    if (strcmp(s, "imp") == 0)      { *out = VM_IMP;      return true; }
    if (strcmp(s, "inertial") == 0) { *out = VM_INERTIAL; return true; }
    if (strcmp(s, "stream") == 0)   { *out = VM_STREAM;   return true; }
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

static void format_tape(const uint8_t *b, size_t L, char *out)
{
    for (size_t i = 0; i < L; ++i) out[i] = INS_CHARS[b[i] % BF_INST_COUNT];
    out[L] = '\0';
}

static uint64_t hash_bytes(const uint8_t *b, size_t len)
{
    uint64_t h = 0x517cc1b727220a95ULL ^ (uint64_t)len;
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h ^= w;
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    for (; i < len; ++i) {
        h ^= (uint64_t)b[i];
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

/* --------------------------------------------------------------------------
 * Standard 64-tile Periodic-R/W VM Evaluator (Exact Parity with bfl_stream_lab)
 * -------------------------------------------------------------------------- */

static inline int find_mir_window(const uint8_t *src, int ins_head, int min_x)
{
    int pos = ins_head;
    int depth = 1;
    while (depth > 0 && pos > min_x) {
        pos--;
        uint8_t op = src[pos];
        if (op == OP_MIL) depth++;
        else if (op == OP_MIR) depth--;
    }
    return pos;
}

static inline int find_mil_window(const uint8_t *src, int ins_head, int max_x)
{
    int pos = ins_head;
    int depth = 1;
    while (depth > 0) {
        pos++;
        if (pos > max_x) return max_x + 1;
        uint8_t op = src[pos];
        if (op == OP_MIR) depth++;
        else if (op == OP_MIL) depth--;
    }
    return pos;
}

static void eval_tape_std_cap(VmKind vm, const uint8_t *restrict src, uint8_t *restrict dst, size_t max_cap)
{
    const size_t L = STD_L;
    const size_t mask = L - 1;
    memset(dst, 0, L);

    const bool feat_aw     = (vm == VM_INERTIAL || vm == VM_STREAM);
    const bool feat_inert  = (vm == VM_INERTIAL || vm == VM_STREAM);
    const bool feat_bounce = (vm == VM_INERTIAL);

    size_t read_head = 0;
    size_t write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;

    uint16_t jump_cache[STD_L];
    bool cache_ready = false;

    size_t cap = feat_bounce ? BF7_INST_STEPS : MAX_INST_STEPS;
    if (max_cap > 0 && max_cap < cap) cap = max_cap;

    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < 0 || ins_head >= (int)L) break;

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
                    if (src[read_head] != 0) ins_dir = -1;
                } else if (src[read_head] != 0) {
                    if (ins_head == 0) return;
                    if (!cache_ready) {
                        for (size_t i = 0; i < L; ++i) jump_cache[i] = 0xFFFF;
                        cache_ready = true;
                    }
                    uint16_t tgt = jump_cache[ins_head];
                    if (tgt == 0xFFFF) {
                        tgt = (uint16_t)find_mir_window(src, ins_head, 0);
                        jump_cache[ins_head] = tgt;
                    }
                    ins_head = (int)tgt;
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (feat_bounce) {
                    if (src[read_head] != 0) ins_dir = 1;
                } else if (src[read_head] == 0) {
                    if (!cache_ready) {
                        for (size_t i = 0; i < L; ++i) jump_cache[i] = 0xFFFF;
                        cache_ready = true;
                    }
                    uint16_t tgt = jump_cache[ins_head];
                    if (tgt == 0xFFFF) {
                        tgt = (uint16_t)find_mil_window(src, ins_head, (int)L - 1);
                        jump_cache[ins_head] = tgt;
                    }
                    if (tgt >= L) return;
                    ins_head = (int)tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case OP_WP:
                if (feat_aw) write_delta = 1;
                else {
                    uint8_t v = src[read_head] + 1;
                    dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                }
                break;
            case OP_WE:
                if (feat_aw) write_delta = 0;
                else dst[write_head] = src[read_head];
                break;
            case OP_WM:
                if (feat_aw) write_delta = -1;
                else {
                    uint8_t v = src[read_head];
                    dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                }
                break;
        }

        if (feat_aw) {
            int v = (int)src[read_head] + write_delta;
            if (v < 0) v = BF_INST_COUNT - 1;
            else if (v >= BF_INST_COUNT) v = 0;
            dst[write_head] = (uint8_t)v;
        }
        if (feat_inert) {
            read_head  = (read_head  + (size_t)read_dir)  & mask;
            write_head = (write_head + (size_t)write_dir) & mask;
        }
        if (feat_bounce) ins_head += ins_dir;
        else if (!jumped) ins_head++;
    }
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 1: Open-Boundary BFL-Stream Evaluator & Survey
 * -------------------------------------------------------------------------- */

typedef enum {
    BOUND_ACTIVE = 0,     /* Translation-invariant growing active box [min_x, max_x] in 4096 sea of o */
    BOUND_ABSORBING = 1,  /* Fixed [0..L-1] window; R/W outside read o & drop writes */
} BoundaryMode;

/* Evaluate one generation on OPEN_BUF in translation-invariant active-window mode.
 * Returns false if active box became empty (extinct).
 * Sets *hit_wall = true if a non-o tile tried to write outside [0, OPEN_BUF-1]. */
static bool eval_open_active(const uint8_t *restrict src, int min_x, int max_x,
                             uint8_t *restrict dst, int *out_min, int *out_max,
                             bool *hit_wall)
{
    int w_lo = OPEN_BUF;
    int w_hi = -1;
    *hit_wall = false;

    int read_head  = min_x;
    int write_head = min_x;
    int ins_head   = min_x;
    int read_dir   = 1;
    int write_dir  = 1;
    int write_delta = 0;

    int width = max_x - min_x + 1;
    size_t cap = (size_t)width * 400;
    if (cap < 25600) cap = 25600;
    if (cap > 65536) cap = 65536;

    /* Zero out a generous region? Better: caller keeps dst clean, we track dirty range
     * and caller clears [out_min, out_max] when done! Wait: we must ensure dst is zero
     * before this call. */
    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < min_x || ins_head > max_x) break;

        OpCode op = (OpCode)src[ins_head];
        uint8_t rval = (read_head >= 0 && read_head < OPEN_BUF) ? src[read_head] : 0;
        bool jumped = false;

        switch (op) {
            case OP_O:   break;
            case OP_MRL: read_dir  = -1; break;
            case OP_MRR: read_dir  =  1; break;
            case OP_MWL: write_dir = -1; break;
            case OP_MWR: write_dir =  1; break;
            case OP_MIL:
                if (rval != 0) {
                    if (ins_head == min_x) goto done;
                    ins_head = find_mir_window(src, ins_head, min_x);
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (rval == 0) {
                    int tgt = find_mil_window(src, ins_head, max_x);
                    if (tgt > max_x) goto done;
                    ins_head = tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                int tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                rval = (read_head >= 0 && read_head < OPEN_BUF) ? src[read_head] : 0;
                break;
            }
            case OP_WP: write_delta =  1; break;
            case OP_WE: write_delta =  0; break;
            case OP_WM: write_delta = -1; break;
        }

        int v = (int)rval + write_delta;
        if (v < 0) v = BF_INST_COUNT - 1;
        else if (v >= BF_INST_COUNT) v = 0;

        if (write_head >= 0 && write_head < OPEN_BUF) {
            dst[write_head] = (uint8_t)v;
            if (write_head < w_lo) w_lo = write_head;
            if (write_head > w_hi) w_hi = write_head;
        } else if (v != 0) {
            *hit_wall = true;
        }

        read_head  += read_dir;
        write_head += write_dir;
        if (!jumped) ins_head++;
    }

done:
    if (w_hi < w_lo) {
        *out_min = 0;
        *out_max = -1;
        return false;
    }
    /* Trim leading and trailing o (0) tiles to get exact active bounding box */
    int n_lo = w_lo;
    while (n_lo <= w_hi && dst[n_lo] == 0) n_lo++;
    if (n_lo > w_hi) {
        *out_min = 0;
        *out_max = -1;
        return false;
    }
    int n_hi = w_hi;
    while (n_hi >= n_lo && dst[n_hi] == 0) n_hi--;
    *out_min = n_lo;
    *out_max = n_hi;
    return true;
}

static void eval_open_absorbing(size_t L, const uint8_t *restrict src, uint8_t *restrict dst)
{
    memset(dst, 0, L);
    int read_head = 0;
    int write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int write_delta = 0;
    size_t cap = MAX_INST_STEPS * (L / 64 > 0 ? L / 64 : 1);

    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < 0 || ins_head >= (int)L) break;
        OpCode op = (OpCode)src[ins_head];
        uint8_t rval = (read_head >= 0 && read_head < (int)L) ? src[read_head] : 0;
        bool jumped = false;

        switch (op) {
            case OP_O:   break;
            case OP_MRL: read_dir  = -1; break;
            case OP_MRR: read_dir  =  1; break;
            case OP_MWL: write_dir = -1; break;
            case OP_MWR: write_dir =  1; break;
            case OP_MIL:
                if (rval != 0) {
                    if (ins_head == 0) return;
                    ins_head = find_mir_window(src, ins_head, 0);
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (rval == 0) {
                    int tgt = find_mil_window(src, ins_head, (int)L - 1);
                    if (tgt >= (int)L) return;
                    ins_head = tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                int tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                rval = (read_head >= 0 && read_head < (int)L) ? src[read_head] : 0;
                break;
            }
            case OP_WP: write_delta =  1; break;
            case OP_WE: write_delta =  0; break;
            case OP_WM: write_delta = -1; break;
        }

        int v = (int)rval + write_delta;
        if (v < 0) v = BF_INST_COUNT - 1;
        else if (v >= BF_INST_COUNT) v = 0;
        if (write_head >= 0 && write_head < (int)L) dst[write_head] = (uint8_t)v;

        read_head  += read_dir;
        write_head += write_dir;
        if (!jumped) ins_head++;
    }
}

typedef struct {
    uint64_t hash;
    int      min_x;
    int      width;
    int      gen;
    uint32_t pool_off;
} OpenHistEntry;

typedef struct {
    char dna[STD_L + 1];
    char kind[16]; /* glider, osc, grower, transient, still */
    int  transient;
    int  period;
    int  shift;
    int  final_w;
    int  max_w;
    double velocity;
    int  final_com_shift;
} OpenDiscovery;

typedef struct {
    BoundaryMode mode;
    size_t       total_seeds;
    size_t       abs_L;
    uint64_t     base_seed;
    int          threads;
    atomic_size_t next_idx;

    /* Shared stats (aggregated per worker) */
    pthread_mutex_t mu;
    size_t cnt_extinct;
    size_t cnt_still;
    size_t cnt_osc;
    size_t cnt_osc_long; /* period >= 10 */
    size_t cnt_glider;
    size_t cnt_glider_nontriv; /* period >= 2 || width >= 4 */
    size_t cnt_grower;
    size_t cnt_wall;
    size_t cnt_long_trans;
    int    max_period;
    int    max_glider_period;
    int    max_glider_w;
    double max_abs_vel;

    OpenDiscovery *disc;
    size_t disc_count;
    size_t disc_cap;
} OpenSurveyCtx;

static void open_record(OpenSurveyCtx *ctx, const OpenDiscovery *d)
{
    pthread_mutex_lock(&ctx->mu);
    if (ctx->disc_count < ctx->disc_cap) {
        ctx->disc[ctx->disc_count++] = *d;
    }
    pthread_mutex_unlock(&ctx->mu);
}

static void *open_survey_worker(void *arg)
{
    OpenSurveyCtx *ctx = (OpenSurveyCtx *)arg;
    uint8_t *buf_a = calloc(OPEN_BUF, 1);
    uint8_t *buf_b = calloc(OPEN_BUF, 1);
    OpenHistEntry *hist = malloc(sizeof(OpenHistEntry) * (OPEN_MAX_GENS + 2));
    /* Pool to store exact active slices for shift-invariant verification */
    size_t pool_cap = 262144;
    uint8_t *pool = malloc(pool_cap);

    size_t l_extinct = 0, l_still = 0, l_osc = 0, l_osc_long = 0;
    size_t l_glider = 0, l_glider_nt = 0, l_grower = 0, l_wall = 0, l_ltrans = 0;
    int l_max_p = 0, l_max_gp = 0, l_max_gw = 0;
    double l_max_v = 0.0;

    for (;;) {
        size_t chunk_start = atomic_fetch_add(&ctx->next_idx, 1024);
        if (chunk_start >= ctx->total_seeds) break;
        size_t chunk_end = chunk_start + 1024;
        if (chunk_end > ctx->total_seeds) chunk_end = ctx->total_seeds;

        for (size_t idx = chunk_start; idx < chunk_end; ++idx) {
            Rng rng;
            rng_seed(&rng, ctx->base_seed ^ (uint64_t)(idx + 1) * 0x9e3779b97f4a7c15ULL);

            uint8_t seed64[STD_L];
            for (size_t i = 0; i < STD_L; ++i) seed64[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);

            if (ctx->mode == BOUND_ABSORBING) {
                size_t L = ctx->abs_L;
                memset(buf_a, 0, L);
                for (size_t i = 0; i < L; ++i) {
                    buf_a[i] = (i < STD_L) ? seed64[i] : (uint8_t)rng_bound(&rng, BF_INST_COUNT);
                }
                /* Simple exact cycle detection up to 512 gens */
                size_t pool_pos = 0;
                int found_p = -1;
                bool is_ext = false;
                for (int g = 0; g < OPEN_MAX_GENS; ++g) {
                    bool all0 = true;
                    for (size_t i = 0; i < L; ++i) if (buf_a[i] != 0) { all0 = false; break; }
                    if (all0) { is_ext = true; break; }

                    uint64_t h = hash_bytes(buf_a, L);
                    for (int k = g - 1; k >= 0; --k) {
                        if (hist[k].hash == h && memcmp(pool + hist[k].pool_off, buf_a, L) == 0) {
                            found_p = g - k;
                            break;
                        }
                    }
                    if (found_p > 0) break;

                    if (pool_pos + L > pool_cap) {
                        pool_cap *= 2;
                        pool = realloc(pool, pool_cap);
                    }
                    memcpy(pool + pool_pos, buf_a, L);
                    hist[g] = (OpenHistEntry){ .hash = h, .min_x = 0, .width = (int)L, .gen = g, .pool_off = (uint32_t)pool_pos };
                    pool_pos += L;

                    eval_open_absorbing(L, buf_a, buf_b);
                    uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
                }
                if (is_ext) l_extinct++;
                else if (found_p == 1) l_still++;
                else if (found_p > 1) {
                    l_osc++;
                    if (found_p >= 10) l_osc_long++;
                    if (found_p > l_max_p) l_max_p = found_p;
                } else {
                    l_ltrans++;
                }
                continue;
            }

            /* BOUND_ACTIVE: translation-invariant growing active box in OPEN_BUF */
            memcpy(buf_a + OPEN_CENTER, seed64, STD_L);
            int min_x = OPEN_CENTER;
            int max_x = OPEN_CENTER + STD_L - 1;
            while (min_x <= max_x && buf_a[min_x] == 0) min_x++;
            while (max_x >= min_x && buf_a[max_x] == 0) max_x--;
            if (min_x > max_x) {
                l_extinct++;
                memset(buf_a + OPEN_CENTER, 0, STD_L);
                continue;
            }

            int hist_len = 0;
            size_t pool_pos = 0;
            int max_w = max_x - min_x + 1;
            int init_com = (min_x + max_x) / 2;
            bool hit_wall_any = false;
            bool extinct = false;
            int found_p = -1, found_shift = 0, found_trans = 0;

            for (int g = 0; g < OPEN_MAX_GENS; ++g) {
                int w = max_x - min_x + 1;
                if (w > max_w) max_w = w;

                if (w <= OPEN_MAX_TRACK_W) {
                    uint64_t h = hash_bytes(buf_a + min_x, (size_t)w);
                    for (int k = hist_len - 1; k >= 0; --k) {
                        if (hist[k].width == w && hist[k].hash == h &&
                            memcmp(pool + hist[k].pool_off, buf_a + min_x, (size_t)w) == 0) {
                            found_p = g - hist[k].gen;
                            found_shift = min_x - hist[k].min_x;
                            found_trans = hist[k].gen;
                            break;
                        }
                    }
                    if (found_p > 0) break;

                    if (pool_pos + (size_t)w > pool_cap) {
                        pool_cap *= 2;
                        pool = realloc(pool, pool_cap);
                    }
                    memcpy(pool + pool_pos, buf_a + min_x, (size_t)w);
                    hist[hist_len++] = (OpenHistEntry){
                        .hash = h, .min_x = min_x, .width = w, .gen = g, .pool_off = (uint32_t)pool_pos
                    };
                    pool_pos += (size_t)w;
                }

                int next_min = 0, next_max = -1;
                bool hw = false;
                bool alive = eval_open_active(buf_a, min_x, max_x, buf_b, &next_min, &next_max, &hw);
                /* Clear old active region of buf_a */
                memset(buf_a + min_x, 0, (size_t)(max_x - min_x + 1));
                if (hw) hit_wall_any = true;
                if (!alive) {
                    extinct = true;
                    break;
                }
                min_x = next_min;
                max_x = next_max;
                uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
                if (hit_wall_any) break;
            }

            int final_w = extinct ? 0 : (max_x - min_x + 1);
            int final_com_shift = extinct ? 0 : (((min_x + max_x) / 2) - init_com);
            if (!extinct) memset(buf_a + min_x, 0, (size_t)final_w);

            if (extinct) {
                l_extinct++;
            } else if (hit_wall_any) {
                l_wall++;
                l_grower++;
                if (final_w >= 256) {
                    OpenDiscovery d = {0};
                    format_tape(seed64, STD_L, d.dna);
                    strcpy(d.kind, "wall_grower");
                    d.final_w = final_w;
                    d.max_w = max_w;
                    d.final_com_shift = final_com_shift;
                    open_record(ctx, &d);
                }
            } else if (found_p > 0) {
                if (found_shift != 0) {
                    l_glider++;
                    double vel = (double)found_shift / (double)found_p;
                    if (fabs(vel) > l_max_v) l_max_v = fabs(vel);
                    if (found_p > l_max_gp) l_max_gp = found_p;
                    if (final_w > l_max_gw) l_max_gw = final_w;
                    if (found_p >= 2 || final_w >= 4) {
                        l_glider_nt++;
                        OpenDiscovery d = {0};
                        format_tape(seed64, STD_L, d.dna);
                        strcpy(d.kind, "glider");
                        d.transient = found_trans;
                        d.period = found_p;
                        d.shift = found_shift;
                        d.final_w = final_w;
                        d.max_w = max_w;
                        d.velocity = vel;
                        d.final_com_shift = final_com_shift;
                        open_record(ctx, &d);
                    }
                } else if (found_p == 1) {
                    l_still++;
                } else {
                    l_osc++;
                    if (found_p >= 10) l_osc_long++;
                    if (found_p > l_max_p) l_max_p = found_p;
                    if (found_p >= 20 || found_trans >= 80) {
                        OpenDiscovery d = {0};
                        format_tape(seed64, STD_L, d.dna);
                        strcpy(d.kind, "osc");
                        d.transient = found_trans;
                        d.period = found_p;
                        d.shift = 0;
                        d.final_w = final_w;
                        d.max_w = max_w;
                        d.final_com_shift = final_com_shift;
                        open_record(ctx, &d);
                    }
                }
            } else {
                if (final_w > 128) {
                    l_grower++;
                    OpenDiscovery d = {0};
                    format_tape(seed64, STD_L, d.dna);
                    strcpy(d.kind, "grower");
                    d.final_w = final_w;
                    d.max_w = max_w;
                    d.final_com_shift = final_com_shift;
                    open_record(ctx, &d);
                } else {
                    l_ltrans++;
                    OpenDiscovery d = {0};
                    format_tape(seed64, STD_L, d.dna);
                    strcpy(d.kind, "long_trans");
                    d.final_w = final_w;
                    d.max_w = max_w;
                    d.final_com_shift = final_com_shift;
                    open_record(ctx, &d);
                }
            }
        }
    }

    pthread_mutex_lock(&ctx->mu);
    ctx->cnt_extinct        += l_extinct;
    ctx->cnt_still          += l_still;
    ctx->cnt_osc            += l_osc;
    ctx->cnt_osc_long       += l_osc_long;
    ctx->cnt_glider         += l_glider;
    ctx->cnt_glider_nontriv += l_glider_nt;
    ctx->cnt_grower         += l_grower;
    ctx->cnt_wall           += l_wall;
    ctx->cnt_long_trans     += l_ltrans;
    if (l_max_p  > ctx->max_period)        ctx->max_period        = l_max_p;
    if (l_max_gp > ctx->max_glider_period) ctx->max_glider_period = l_max_gp;
    if (l_max_gw > ctx->max_glider_w)      ctx->max_glider_w      = l_max_gw;
    if (l_max_v  > ctx->max_abs_vel)       ctx->max_abs_vel       = l_max_v;
    pthread_mutex_unlock(&ctx->mu);

    free(buf_a);
    free(buf_b);
    free(hist);
    free(pool);
    return NULL;
}

static int run_open_survey(BoundaryMode mode, size_t n_seeds, size_t abs_L,
                           uint64_t seed, int threads, const char *out_csv)
{
    OpenSurveyCtx ctx = {0};
    ctx.mode = mode;
    ctx.total_seeds = n_seeds;
    ctx.abs_L = abs_L;
    ctx.base_seed = seed;
    ctx.threads = threads;
    atomic_init(&ctx.next_idx, 0);
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.disc_cap = 50000;
    ctx.disc = calloc(ctx.disc_cap, sizeof(OpenDiscovery));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, open_survey_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    double inv = 100.0 / (double)n_seeds;
    printf("[open-survey] mode=%s L=%zu N=%zu elapsed=%.2fs\n",
           mode == BOUND_ACTIVE ? "active" : "absorbing",
           mode == BOUND_ACTIVE ? (size_t)STD_L : abs_L, n_seeds, dt);
    printf("  extinct       : %8zu (%6.3f%%)\n", ctx.cnt_extinct, ctx.cnt_extinct * inv);
    printf("  still_life    : %8zu (%6.3f%%)\n", ctx.cnt_still, ctx.cnt_still * inv);
    printf("  stationary_osc: %8zu (%6.3f%%)  [period>=10: %zu, max_p=%d]\n",
           ctx.cnt_osc, ctx.cnt_osc * inv, ctx.cnt_osc_long, ctx.max_period);
    if (mode == BOUND_ACTIVE) {
        printf("  GLIDERS (all) : %8zu (%6.3f%%)  [nontriv(p>=2|w>=4): %zu, max_p=%d, max_w=%d, max_vel=%.2f]\n",
               ctx.cnt_glider, ctx.cnt_glider * inv, ctx.cnt_glider_nontriv,
               ctx.max_glider_period, ctx.max_glider_w, ctx.max_abs_vel);
        printf("  growers       : %8zu (%6.3f%%)  [wall_hits: %zu]\n",
               ctx.cnt_grower, ctx.cnt_grower * inv, ctx.cnt_wall);
    }
    printf("  long_transient: %8zu (%6.3f%%)  [>512 gens without repeat]\n",
           ctx.cnt_long_trans, ctx.cnt_long_trans * inv);

    if (out_csv && out_csv[0]) {
        FILE *fp = fopen(out_csv, "w");
        if (fp) {
            fprintf(fp, "kind,transient,period,shift,velocity,final_w,max_w,com_shift,dna\n");
            for (size_t i = 0; i < ctx.disc_count; ++i) {
                OpenDiscovery *d = &ctx.disc[i];
                fprintf(fp, "%s,%d,%d,%d,%.4f,%d,%d,%d,%s\n",
                        d->kind, d->transient, d->period, d->shift, d->velocity,
                        d->final_w, d->max_w, d->final_com_shift, d->dna);
            }
            fclose(fp);
            printf("  wrote %zu discoveries -> %s\n", ctx.disc_count, out_csv);
        }
    }

    pthread_mutex_destroy(&ctx.mu);
    free(ctx.disc);
    return 0;
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 2: Programmable 1D Computer (Evolving Exact Logic Circuits)
 * -------------------------------------------------------------------------- */

typedef enum {
    TASK_XOR2 = 0,
    TASK_MAJ3,
    TASK_PARITY4,
    TASK_ADD2,
    TASK_SORT4,
    TASK_COUNT
} ProgTask;

static const char *const TASK_NAMES[TASK_COUNT] = {
    [TASK_XOR2]    = "xor2",
    [TASK_MAJ3]    = "maj3",
    [TASK_PARITY4] = "parity4",
    [TASK_ADD2]    = "add2",
    [TASK_SORT4]   = "sort4",
};

static bool parse_task(const char *s, ProgTask *out)
{
    for (int i = 0; i < TASK_COUNT; ++i) {
        if (strcmp(s, TASK_NAMES[i]) == 0) { *out = (ProgTask)i; return true; }
    }
    return false;
}

typedef struct {
    size_t L;
    int n_in;
    int n_out;
    int in_pos[4];
    int out_pos[4];
    int n_cases;
    uint8_t inputs[16][4];
    uint8_t targets[16][4];
} TaskSpec;

static TaskSpec make_task_spec(ProgTask t, size_t L)
{
    TaskSpec s = {0};
    s.L = (L == 128) ? 128 : 64;
    if (s.L == 128) {
        int ip[4] = { 112, 114, 116, 118 };
        int op[4] = { 48, 52, 56, 60 };
        memcpy(s.in_pos, ip, sizeof(ip));
        memcpy(s.out_pos, op, sizeof(op));
    } else {
        int ip[4] = { 56, 58, 60, 62 };
        int op[4] = { 24, 26, 28, 30 };
        memcpy(s.in_pos, ip, sizeof(ip));
        memcpy(s.out_pos, op, sizeof(op));
    }

    switch (t) {
        case TASK_XOR2:    s.n_in = 2; s.n_out = 1; break;
        case TASK_MAJ3:    s.n_in = 3; s.n_out = 1; break;
        case TASK_PARITY4: s.n_in = 4; s.n_out = 1; break;
        case TASK_ADD2:    s.n_in = 4; s.n_out = 3; break;
        case TASK_SORT4:   s.n_in = 4; s.n_out = 4; break;
        case TASK_COUNT:   break;
    }
    s.n_cases = 1 << s.n_in;
    for (int c = 0; c < s.n_cases; ++c) {
        for (int b = 0; b < s.n_in; ++b) s.inputs[c][b] = (uint8_t)((c >> b) & 1);
        switch (t) {
            case TASK_XOR2:
                s.targets[c][0] = s.inputs[c][0] ^ s.inputs[c][1];
                break;
            case TASK_MAJ3: {
                int sum = s.inputs[c][0] + s.inputs[c][1] + s.inputs[c][2];
                s.targets[c][0] = (sum >= 2) ? 1 : 0;
                break;
            }
            case TASK_PARITY4:
                s.targets[c][0] = s.inputs[c][0] ^ s.inputs[c][1] ^ s.inputs[c][2] ^ s.inputs[c][3];
                break;
            case TASK_ADD2: {
                int a = s.inputs[c][0] + 2 * s.inputs[c][1];
                int b = s.inputs[c][2] + 2 * s.inputs[c][3];
                int sum = a + b;
                s.targets[c][0] = (uint8_t)(sum & 1);
                s.targets[c][1] = (uint8_t)((sum >> 1) & 1);
                s.targets[c][2] = (uint8_t)((sum >> 2) & 1);
                break;
            }
            case TASK_SORT4: {
                int ones = s.inputs[c][0] + s.inputs[c][1] + s.inputs[c][2] + s.inputs[c][3];
                for (int b = 0; b < 4; ++b) s.targets[c][b] = (b >= (4 - ones)) ? 1 : 0;
                break;
            }
            case TASK_COUNT:
                break;
        }
    }
    return s;
}

typedef struct {
    int    correct_bits;
    int    total_bits;
    int    responsive_pins;
    int    chosen_out[4];
    double fitness;
} ProgEval;

/* Bit encoding: 0 -> OP_O (0), 1 -> OP_WE ('w', 9). Readout: cell != 0 -> 1, else 0. */
static bool eval_tape_var_halted(VmKind vm, size_t L, const uint8_t *restrict src, uint8_t *restrict dst, size_t max_cap)
{
    const size_t mask = L - 1;
    memset(dst, 0, L);

    const bool feat_aw     = (vm == VM_INERTIAL || vm == VM_STREAM);
    const bool feat_inert  = (vm == VM_INERTIAL || vm == VM_STREAM);
    const bool feat_bounce = (vm == VM_INERTIAL);

    size_t read_head = 0;
    size_t write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;

    uint16_t jump_cache[MAX_PROG_L];
    bool cache_ready = false;

    size_t cap = feat_bounce ? BF7_INST_STEPS : MAX_INST_STEPS;
    if (max_cap > 0 && max_cap < cap) cap = max_cap;

    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < 0 || ins_head >= (int)L) return true;

        OpCode op = (OpCode)src[ins_head];
        bool jumped = false;
        switch (op) {
            case OP_O: break;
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
                    if (src[read_head] != 0) ins_dir = -1;
                } else if (src[read_head] != 0) {
                    if (ins_head == 0) return true;
                    if (!cache_ready) {
                        for (size_t i = 0; i < L; ++i) jump_cache[i] = 0xFFFF;
                        cache_ready = true;
                    }
                    uint16_t tgt = jump_cache[ins_head];
                    if (tgt == 0xFFFF) {
                        tgt = (uint16_t)find_mir_window(src, ins_head, 0);
                        jump_cache[ins_head] = tgt;
                    }
                    ins_head = (int)tgt;
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (feat_bounce) {
                    if (src[read_head] != 0) ins_dir = 1;
                } else if (src[read_head] == 0) {
                    if (!cache_ready) {
                        for (size_t i = 0; i < L; ++i) jump_cache[i] = 0xFFFF;
                        cache_ready = true;
                    }
                    uint16_t tgt = jump_cache[ins_head];
                    if (tgt == 0xFFFF) {
                        tgt = (uint16_t)find_mil_window(src, ins_head, (int)L - 1);
                        jump_cache[ins_head] = tgt;
                    }
                    if (tgt >= L) return true;
                    ins_head = (int)tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case OP_WP:
                if (feat_aw) write_delta = 1;
                else {
                    uint8_t v = src[read_head] + 1;
                    dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                }
                break;
            case OP_WE:
                if (feat_aw) write_delta = 0;
                else dst[write_head] = src[read_head];
                break;
            case OP_WM:
                if (feat_aw) write_delta = -1;
                else {
                    uint8_t v = src[read_head];
                    dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                }
                break;
        }

        if (feat_aw) {
            int v = (int)src[read_head] + write_delta;
            if (v < 0) v = BF_INST_COUNT - 1;
            else if (v >= BF_INST_COUNT) v = 0;
            dst[write_head] = (uint8_t)v;
        }
        if (feat_inert) {
            read_head  = (read_head  + (size_t)read_dir)  & mask;
            write_head = (write_head + (size_t)write_dir) & mask;
        }
        if (feat_bounce) ins_head += ins_dir;
        else if (!jumped) ins_head++;
    }
    return false;
}

static bool is_input_pin(const TaskSpec *spec, int pos)
{
    for (int i = 0; i < spec->n_in; ++i) if (spec->in_pos[i] == pos) return true;
    return false;
}

static ProgEval eval_program(VmKind vm, const TaskSpec *spec, int gens, const uint8_t genome[MAX_PROG_L],
                             size_t step_cap, bool strict_halt, bool flex_out)
{
    const size_t L = spec->L;
    uint8_t a[MAX_PROG_L], b[MAX_PROG_L];
    uint8_t finals[16][MAX_PROG_L];
    bool case_ok[16];
    int total = spec->n_cases * spec->n_out;
    int timeouts = 0;

    for (int c = 0; c < spec->n_cases; ++c) {
        memcpy(a, genome, L);
        for (int i = 0; i < spec->n_in; ++i) {
            a[spec->in_pos[i]] = spec->inputs[c][i] ? (uint8_t)OP_WE : (uint8_t)OP_O;
        }
        case_ok[c] = true;
        for (int g = 0; g < gens; ++g) {
            bool halted = eval_tape_var_halted(vm, L, a, b, step_cap);
            if (!halted) { timeouts++; case_ok[c] = false; }
            memcpy(a, b, L);
        }
        memcpy(finals[c], a, L);
    }

    int correct = 0;
    int resp = 0;
    int chosen[4] = { spec->out_pos[0], spec->out_pos[1], spec->out_pos[2], spec->out_pos[3] };

    if (!flex_out) {
        for (int o = 0; o < spec->n_out; ++o) {
            int col = spec->out_pos[o];
            int s0 = 0, s1 = 0;
            for (int c = 0; c < spec->n_cases; ++c) {
                uint8_t bit = (finals[c][col] != 0) ? 1 : 0;
                if (bit) s1++; else s0++;
                if (bit == spec->targets[c][o] && (!strict_halt || case_ok[c])) correct++;
            }
            if (s0 > 0 && s1 > 0) resp++;
        }
    } else {
        /* Flex-out: each output bit is read from ONE distinct non-input physical column on Gen T */
        bool used[MAX_PROG_L] = {0};
        for (int i = 0; i < spec->n_in; ++i) used[spec->in_pos[i]] = true;
        for (int o = 0; o < spec->n_out; ++o) {
            int best_col = 0;
            int best_score = -1;
            int best_resp = 0;
            for (size_t col = 0; col < L; ++col) {
                if (used[col]) continue;
                int sc = 0, s0 = 0, s1 = 0;
                for (int c = 0; c < spec->n_cases; ++c) {
                    uint8_t bit = (finals[c][col] != 0) ? 1 : 0;
                    if (bit) s1++; else s0++;
                    if (bit == spec->targets[c][o] && (!strict_halt || case_ok[c])) sc++;
                }
                int rflag = (s0 > 0 && s1 > 0) ? 1 : 0;
                if (sc > best_score || (sc == best_score && rflag > best_resp)) {
                    best_score = sc;
                    best_resp = rflag;
                    best_col = (int)col;
                }
            }
            used[best_col] = true;
            chosen[o] = best_col;
            correct += best_score;
            resp += best_resp;
        }
    }

    double fit = (double)correct + 0.05 * (double)resp - (strict_halt ? 0.01 * (double)timeouts : 0.0);
    ProgEval ev = { .correct_bits = correct, .total_bits = total, .responsive_pins = resp, .fitness = fit };
    memcpy(ev.chosen_out, chosen, sizeof(chosen));
    return ev;
}

typedef struct {
    int    seed_id;
    int    solved;
    int    solved_full_cap;
    int    solve_step;
    int    best_bits;
    int    total_bits;
    int    out_cols[4];
    char   best_dna[MAX_PROG_L + 1];
} ProgRunResult;

typedef struct {
    VmKind          vm;
    ProgTask        task;
    TaskSpec        spec;
    int             gens;
    int             n_runs;
    int             steps;
    int             lambda;
    size_t          step_cap;
    bool            strict_halt;
    bool            flex_out;
    uint64_t        base_seed;
    uint8_t        *init_seeds;   /* optional [n_init_seeds * STD_L] from MAP-Elites CSV */
    int             n_init_seeds;
    atomic_int      next_run;
    ProgRunResult  *results;
} ProgCtx;

static void *prog_worker(void *arg)
{
    ProgCtx *ctx = (ProgCtx *)arg;
    const size_t L = ctx->spec.L;
    for (;;) {
        int r = atomic_fetch_add(&ctx->next_run, 1);
        if (r >= ctx->n_runs) break;

        Rng rng;
        rng_seed(&rng, ctx->base_seed ^ (uint64_t)(r + 1) * 0xbf58476d1ce4e5b9ULL);

        uint8_t cur[MAX_PROG_L], best[MAX_PROG_L], cand[MAX_PROG_L], step_best[MAX_PROG_L];
        if (ctx->init_seeds && ctx->n_init_seeds > 0) {
            const uint8_t *s1 = ctx->init_seeds + (size_t)(r % ctx->n_init_seeds) * STD_L;
            memcpy(cur, s1, STD_L);
            if (L == 128) {
                const uint8_t *s2 = ctx->init_seeds + (size_t)((r * 7 + 3) % ctx->n_init_seeds) * STD_L;
                memcpy(cur + STD_L, s2, STD_L);
            }
        } else {
            for (size_t i = 0; i < L; ++i) cur[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);
        }

        ProgEval cur_ev = eval_program(ctx->vm, &ctx->spec, ctx->gens, cur, ctx->step_cap, ctx->strict_halt, ctx->flex_out);
        memcpy(best, cur, L);
        ProgEval best_ev = cur_ev;

        int solve_step = (best_ev.correct_bits == best_ev.total_bits) ? 0 : -1;

        for (int s = 1; s <= ctx->steps && solve_step < 0; ++s) {
            double step_best_fit = -1e9;
            ProgEval step_best_ev = {0};
            bool have_step = false;

            for (int m = 0; m < ctx->lambda; ++m) {
                memcpy(cand, cur, L);
                uint32_t roll = rng_bound(&rng, 100);
                int n_mut = (roll < 65) ? 1 : ((roll < 90) ? 2 : 3);
                for (int k = 0; k < n_mut; ++k) {
                    int pos;
                    do { pos = (int)rng_bound(&rng, (uint32_t)L); } while (is_input_pin(&ctx->spec, pos));
                    uint8_t oldv = cand[pos];
                    uint8_t nv = (uint8_t)rng_bound(&rng, BF_INST_COUNT - 1);
                    if (nv >= oldv) nv++;
                    cand[pos] = nv;
                }
                ProgEval ev = eval_program(ctx->vm, &ctx->spec, ctx->gens, cand, ctx->step_cap, ctx->strict_halt, ctx->flex_out);
                if (!have_step || ev.fitness > step_best_fit ||
                    (ev.fitness == step_best_fit && rng_bound(&rng, 2) == 0)) {
                    have_step = true;
                    step_best_fit = ev.fitness;
                    step_best_ev = ev;
                    memcpy(step_best, cand, L);
                }
            }

            if (have_step && step_best_fit >= cur_ev.fitness) {
                memcpy(cur, step_best, L);
                cur_ev = step_best_ev;
                if (cur_ev.correct_bits > best_ev.correct_bits) {
                    memcpy(best, cur, L);
                    best_ev = cur_ev;
                    if (best_ev.correct_bits == best_ev.total_bits) {
                        solve_step = s;
                    }
                }
            }
        }

        ProgEval full_ev = eval_program(ctx->vm, &ctx->spec, ctx->gens, best, MAX_INST_STEPS, false, ctx->flex_out);
        ProgRunResult res = {0};
        res.seed_id = r;
        res.solved = (solve_step >= 0) ? 1 : 0;
        res.solved_full_cap = (full_ev.correct_bits == full_ev.total_bits) ? 1 : 0;
        res.solve_step = solve_step;
        res.best_bits = best_ev.correct_bits;
        res.total_bits = best_ev.total_bits;
        memcpy(res.out_cols, best_ev.chosen_out, sizeof(res.out_cols));
        format_tape(best, L, res.best_dna);
        ctx->results[r] = res;
    }
    return NULL;
}

static uint8_t *load_seed_csv(const char *path, int *out_count)
{
    *out_count = 0;
    if (!path || !path[0]) return NULL;
    FILE *fp = fopen(path, "r");
    if (!fp) { fprintf(stderr, "Warning: cannot open seed-csv %s\n", path); return NULL; }
    int cap = 128, n = 0;
    uint8_t *arr = malloc((size_t)cap * STD_L);
    char line[512];
    bool first = true;
    while (fgets(line, sizeof(line), fp)) {
        if (first) { first = false; continue; }
        /* Find last comma; DNA is after it */
        char *comma = strrchr(line, ',');
        char *dna = comma ? (comma + 1) : line;
        size_t len = strlen(dna);
        while (len > 0 && (dna[len - 1] == '\n' || dna[len - 1] == '\r' || dna[len - 1] == ' ')) dna[--len] = '\0';
        if (len < STD_L) continue;
        if (n >= cap) { cap *= 2; arr = realloc(arr, (size_t)cap * STD_L); }
        bool ok = true;
        for (int i = 0; i < STD_L; ++i) {
            int op = -1;
            for (int k = 0; k < BF_INST_COUNT; ++k) if (INS_CHARS[k] == dna[i]) { op = k; break; }
            if (op < 0) { ok = false; break; }
            arr[n * STD_L + i] = (uint8_t)op;
        }
        if (ok) n++;
    }
    fclose(fp);
    *out_count = n;
    return arr;
}

static int run_evolve_prog(VmKind vm, ProgTask task, size_t L, int gens, int n_runs, int steps,
                           int lambda, size_t step_cap, bool strict_halt, bool flex_out,
                           const char *seed_csv, uint64_t seed, int threads, const char *out_csv)
{
    ProgCtx ctx = {0};
    ctx.vm = vm;
    ctx.task = task;
    ctx.spec = make_task_spec(task, L);
    ctx.gens = gens;
    ctx.n_runs = n_runs;
    ctx.steps = steps;
    ctx.lambda = lambda;
    ctx.step_cap = step_cap;
    ctx.strict_halt = strict_halt;
    ctx.flex_out = flex_out;
    ctx.base_seed = seed;
    ctx.init_seeds = load_seed_csv(seed_csv, &ctx.n_init_seeds);
    atomic_init(&ctx.next_run, 0);
    ctx.results = calloc((size_t)n_runs, sizeof(ProgRunResult));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, prog_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    int solved = 0, solved_full = 0;
    double sum_bits = 0.0, sum_steps = 0.0;
    int max_bits = 0, best_idx = 0;
    for (int i = 0; i < n_runs; ++i) {
        ProgRunResult *r = &ctx.results[i];
        if (r->solved) { solved++; sum_steps += r->solve_step; }
        if (r->solved_full_cap) solved_full++;
        sum_bits += r->best_bits;
        if (r->best_bits > max_bits || (r->best_bits == max_bits && r->solved && !ctx.results[best_idx].solved)) {
            max_bits = r->best_bits;
            best_idx = i;
        }
    }
    int tot = ctx.spec.n_cases * ctx.spec.n_out;
    printf("[evolve-prog] vm=%-10s L=%3zu %-4s %-5s task=%-7s T=%d runs=%d steps=%d dt=%5.2fs -> solved=%2d/%d (std25k:%2d) mean=%4.1f/%d (%5.1f%%) max=%2d/%d",
           VM_NAMES[vm], ctx.spec.L, flex_out ? "flex" : "fix ", ctx.n_init_seeds > 0 ? "ME-sd" : "rand ",
           TASK_NAMES[task], gens, n_runs, steps, dt,
           solved, n_runs, solved_full,
           sum_bits / n_runs, tot, 100.0 * (sum_bits / n_runs) / tot, max_bits, tot);
    if (solved > 0) printf(" mean_step=%.0f", sum_steps / solved);
    printf("\n");

    if (out_csv && out_csv[0]) {
        FILE *fp = fopen(out_csv, "w");
        if (fp) {
            fprintf(fp, "vm,L,flex,seeded,task,gens,seed_id,solved,solved_full_cap,solve_step,best_bits,total_bits,accuracy,out0,out1,out2,out3,dna\n");
            for (int i = 0; i < n_runs; ++i) {
                ProgRunResult *r = &ctx.results[i];
                fprintf(fp, "%s,%zu,%d,%d,%s,%d,%d,%d,%d,%d,%d,%d,%.4f,%d,%d,%d,%d,%s\n",
                        VM_NAMES[vm], ctx.spec.L, flex_out ? 1 : 0, ctx.n_init_seeds > 0 ? 1 : 0,
                        TASK_NAMES[task], gens, r->seed_id, r->solved, r->solved_full_cap,
                        r->solve_step, r->best_bits, r->total_bits,
                        (double)r->best_bits / (double)r->total_bits,
                        r->out_cols[0], r->out_cols[1], r->out_cols[2], r->out_cols[3], r->best_dna);
            }
            fclose(fp);
        }
    }

    free(ctx.init_seeds);
    free(ctx.results);
    return 0;
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 3: MAP-Elites Quality-Diversity Atlas of Class-4 Species
 * -------------------------------------------------------------------------- */

#define ME_T          128
#define ME_BX         10   /* Mean 1-tile damage: 0.00 .. 0.50 (bin width 0.05) */
#define ME_BY         8    /* Spacetime Shannon H0: 0.60 .. 3.40 bits (bin width 0.35) */
#define ME_CELLS      (ME_BX * ME_BY)

typedef struct {
    bool    occupied;
    double  quality;     /* Temporal Mesoscale Complexity * log(1 + lz77_wide) * wire_bonus */
    double  lz77;
    double  c_meso;      /* Temporal-only C_meso: ||B_time(4)||^2 - ||B_time(16)||^2 */
    double  mean_dmg;
    double  nonlin;
    double  wire_ratio;  /* mean_duration / mean_width */
    double  shannon_h0;
    int     transient;
    int     period;      /* 0 means aperiodic (> ME_T gens) */
    uint8_t dna[STD_L];
} EliteCell;

/* Fast wide-window (2048-byte = 32-row!) LZ77 on row-to-row delta stream.
 * Uses a 1331-entry 3-tile trigram hash table (4 recent slots) so any cycle
 * with period <= 32 compresses tightly in O(N) time. */
static double compute_lz77_delta(const uint8_t hist[ME_T][STD_L])
{
    uint8_t stream[(ME_T - 1) * STD_L];
    size_t n = 0;
    for (int g = 1; g < ME_T; ++g) {
        for (int x = 0; x < STD_L; ++x) {
            int d = (int)hist[g][x] - (int)hist[g - 1][x];
            if (d < 0) d += BF_INST_COUNT;
            stream[n++] = (uint8_t)d;
        }
    }

    int32_t head[1331][4];
    uint8_t slot[1331];
    memset(head, -1, sizeof(head));
    memset(slot, 0, sizeof(slot));

    size_t pos = 0;
    int phrases = 0;
    while (pos < n) {
        size_t best_len = 0;
        if (pos + 3 <= n) {
            int key = (int)stream[pos] * 121 + (int)stream[pos + 1] * 11 + (int)stream[pos + 2];
            for (int k = 0; k < 4; ++k) {
                int32_t j = head[key][k];
                if (j < 0) continue;
                if (pos - (size_t)j > 2048) continue;
                size_t len = 0;
                while (pos + len < n && len < 64 && stream[(size_t)j + len] == stream[pos + len]) len++;
                if (len > best_len) best_len = len;
            }
        }
        size_t step = (best_len >= 3) ? best_len : 1;
        /* Index positions we advance past */
        for (size_t s = 0; s < step && pos + s + 3 <= n; ++s) {
            size_t p = pos + s;
            int key = (int)stream[p] * 121 + (int)stream[p + 1] * 11 + (int)stream[p + 2];
            head[key][slot[key] & 3] = (int32_t)p;
            slot[key]++;
        }
        pos += step;
        phrases++;
    }
    return (double)phrases;
}

/* Temporal-Only Mesoscale Intermittency Complexity (immune to vertical stripes & period-2/4 blinkers!):
 * On chg[t][x] = [tape(t,x) != tape(t-1,x)] over t = 16..111 (96 gens):
 *   C_meso_time = mean_x( ||B_time(4)||^2 - ||B_time(16)||^2 ).
 * Static=0, constant-blinking=0, period-2=0, period-4=0, white noise~0.015,
 * intermittent Class-4 bursts/waves/wires = high (0.08 .. 0.25)! */
static double compute_c_meso_time(const uint8_t hist[ME_T][STD_L])
{
    const int T0 = 16; /* 96 gens: 16..111 -> 24 blocks of 4, 6 blocks of 16 */
    double sum_c = 0.0;
    for (int x = 0; x < STD_L; ++x) {
        double e4 = 0.0, e16 = 0.0;
        for (int b = 0; b < 24; ++b) {
            int cnt = 0;
            for (int dt = 0; dt < 4; ++dt) {
                int g = T0 + b * 4 + dt;
                if (hist[g][x] != hist[g - 1][x]) cnt++;
            }
            double avg = cnt * 0.25;
            e4 += avg * avg;
        }
        e4 /= 24.0;
        for (int b = 0; b < 6; ++b) {
            int cnt = 0;
            for (int dt = 0; dt < 16; ++dt) {
                int g = T0 + b * 16 + dt;
                if (hist[g][x] != hist[g - 1][x]) cnt++;
            }
            double avg = cnt * (1.0 / 16.0);
            e16 += avg * avg;
        }
        e16 /= 6.0;
        double cx = e4 - e16;
        if (cx > 0.0) sum_c += cx;
    }
    return sum_c / (double)STD_L;
}

static void detect_cycle_hist(const uint8_t hist[ME_T][STD_L], int *out_trans, int *out_period)
{
    uint64_t hashes[ME_T];
    for (int g = 0; g < ME_T; ++g) {
        hashes[g] = hash_bytes(hist[g], STD_L);
        for (int k = g - 1; k >= 0; --k) {
            if (hashes[k] == hashes[g] && memcmp(hist[k], hist[g], STD_L) == 0) {
                *out_trans = k;
                *out_period = g - k;
                return;
            }
        }
    }
    *out_trans = ME_T;
    *out_period = 0; /* aperiodic within ME_T */
}

static double compute_shannon_h0(const uint8_t hist[ME_T][STD_L])
{
    size_t counts[BF_INST_COUNT] = {0};
    for (int g = 0; g < ME_T; ++g)
        for (int x = 0; x < STD_L; ++x)
            counts[hist[g][x]]++;
    double total = (double)(ME_T * STD_L);
    double h = 0.0;
    for (int c = 0; c < BF_INST_COUNT; ++c) {
        if (counts[c] > 0) {
            double p = (double)counts[c] / total;
            h -= p * log2(p);
        }
    }
    return h;
}

static void rollout_std(const uint8_t seed[STD_L], uint8_t hist[ME_T][STD_L])
{
    memcpy(hist[0], seed, STD_L);
    for (int g = 1; g < ME_T; ++g) {
        eval_tape_std_cap(VM_STREAM, hist[g - 1], hist[g], 1024);
    }
}

typedef struct {
    double quality;
    double lz77;
    double c_meso;
    double mean_dmg;
    double nonlin;
    double wire_ratio;
    double shannon_h0;
    int    transient;
    int    period;
    int    bx;
    int    by;
    bool   valid;
} MeEval;

static MeEval eval_map_elites_cand(const uint8_t dna[STD_L])
{
    MeEval out = {0};
    uint8_t base[ME_T][STD_L];
    rollout_std(dna, base);

    /* Hard anti-periodicity gate: reject fixed points, period-2/4/11/22 stripes
     * that settle early. Require either deep transient (>= 48), long cycle (>= 25),
     * or aperiodic (> 128 gens) dynamics! */
    int trans = 0, period = 0;
    detect_cycle_hist(base, &trans, &period);
    if (period > 0 && period < 25 && trans < 48) return out;

    double c_meso = compute_c_meso_time(base);
    if (c_meso < 0.005) return out;

    double lz77   = compute_lz77_delta(base);
    double h0     = compute_shannon_h0(base);
    if (h0 < 0.60 || h0 >= 3.40) return out;

    /* 16 evenly-spaced single-tile perturbations (cols 0, 4, 8, ..., 60) + 4 paired probes */
    uint8_t diff_mask[8][ME_T][STD_L];
    uint8_t pert[ME_T][STD_L];
    uint8_t mod_dna[STD_L];

    double dmg_sum = 0.0;
    double wire_sum = 0.0;
    const double denom = (double)((ME_T - 1) * STD_L);

    for (int p = 0; p < 16; ++p) {
        memcpy(mod_dna, dna, STD_L);
        int col = p * 4;
        mod_dna[col] = (uint8_t)((mod_dna[col] + 1) % BF_INST_COUNT);
        rollout_std(mod_dna, pert);

        int diff_cnt = 0;
        int dur = 0;
        int active_w_sum = 0;
        for (int g = 1; g < ME_T; ++g) {
            int row_d = 0;
            for (int x = 0; x < STD_L; ++x) {
                uint8_t d = (pert[g][x] != base[g][x]) ? 1 : 0;
                if ((p & 1) == 0) diff_mask[p >> 1][g][x] = d;
                row_d += d;
            }
            diff_cnt += row_d;
            if (row_d > 0) { dur++; active_w_sum += row_d; }
        }
        dmg_sum += (double)diff_cnt / denom;
        if (dur > 0) {
            double mean_w = (double)active_w_sum / (double)dur;
            wire_sum += (double)dur / (mean_w + 1.0);
        }
    }

    double nonlin_sum = 0.0;
    for (int k = 0; k < 4; ++k) {
        int pa = k;
        int pb = k + 4;
        memcpy(mod_dna, dna, STD_L);
        mod_dna[pa * 8] = (uint8_t)((mod_dna[pa * 8] + 1) % BF_INST_COUNT);
        mod_dna[pb * 8] = (uint8_t)((mod_dna[pb * 8] + 1) % BF_INST_COUNT);
        rollout_std(mod_dna, pert);

        int nl_cnt = 0;
        for (int g = 1; g < ME_T; ++g) {
            for (int x = 0; x < STD_L; ++x) {
                uint8_t dab = (pert[g][x] != base[g][x]) ? 1 : 0;
                uint8_t lin = diff_mask[pa][g][x] | diff_mask[pb][g][x];
                if (dab != lin) nl_cnt++;
            }
        }
        nonlin_sum += (double)nl_cnt / denom;
    }

    double mean_dmg   = dmg_sum / 16.0;
    double nonlin     = nonlin_sum / 4.0;
    double wire_ratio = wire_sum / 16.0;

    if (mean_dmg >= 0.50) return out;

    int bx = (int)(mean_dmg / 0.05);
    int by = (int)((h0 - 0.60) / 0.35);
    if (bx < 0) bx = 0;
    if (bx >= ME_BX) bx = ME_BX - 1;
    if (by < 0) by = 0;
    if (by >= ME_BY) by = ME_BY - 1;

    /* Quality: Temporal intermittency * wide-window LZ77 * localized wire persistence */
    double quality = c_meso * 100.0 * log(1.0 + lz77) * (1.0 + 0.15 * fmin(wire_ratio, 10.0));

    out.quality    = quality;
    out.lz77       = lz77;
    out.c_meso     = c_meso;
    out.mean_dmg   = mean_dmg;
    out.nonlin     = nonlin;
    out.wire_ratio = wire_ratio;
    out.shannon_h0 = h0;
    out.transient  = trans;
    out.period     = period;
    out.bx         = bx;
    out.by         = by;
    out.valid      = true;
    return out;
}

typedef struct {
    EliteCell       archive[ME_CELLS];
    pthread_mutex_t mu;
    atomic_size_t   evals_done;
    size_t          total_evals;
    size_t          init_random;
    uint64_t        base_seed;
} MeCtx;

static void *me_worker(void *arg)
{
    MeCtx *ctx = (MeCtx *)arg;
    Rng rng;
    uint64_t tid = (uint64_t)(uintptr_t)pthread_self();
    rng_seed(&rng, ctx->base_seed ^ (tid * 0x9e3779b97f4a7c15ULL));

    for (;;) {
        size_t e = atomic_fetch_add(&ctx->evals_done, 1);
        if (e >= ctx->total_evals) break;

        uint8_t cand[STD_L];
        if (e < ctx->init_random) {
            for (int i = 0; i < STD_L; ++i) cand[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);
        } else {
            /* Pick a random occupied elite from archive and mutate (or occasional crossover) */
            pthread_mutex_lock(&ctx->mu);
            int occ[ME_CELLS];
            int n_occ = 0;
            for (int i = 0; i < ME_CELLS; ++i) if (ctx->archive[i].occupied) occ[n_occ++] = i;
            if (n_occ == 0) {
                pthread_mutex_unlock(&ctx->mu);
                for (int i = 0; i < STD_L; ++i) cand[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);
            } else {
                int p1 = occ[rng_bound(&rng, (uint32_t)n_occ)];
                memcpy(cand, ctx->archive[p1].dna, STD_L);
                if (n_occ >= 2 && rng_bound(&rng, 5) == 0) {
                    /* 20% 1-point slice crossover between two elites */
                    int p2 = occ[rng_bound(&rng, (uint32_t)n_occ)];
                    int cut = 4 + (int)rng_bound(&rng, STD_L - 8);
                    memcpy(cand + cut, ctx->archive[p2].dna + cut, (size_t)(STD_L - cut));
                }
                pthread_mutex_unlock(&ctx->mu);

                uint32_t roll = rng_bound(&rng, 100);
                int n_mut = (roll < 60) ? 1 : ((roll < 88) ? 2 : 3);
                for (int k = 0; k < n_mut; ++k) {
                    int pos = (int)rng_bound(&rng, STD_L);
                    uint8_t oldv = cand[pos];
                    uint8_t nv = (uint8_t)rng_bound(&rng, BF_INST_COUNT - 1);
                    if (nv >= oldv) nv++;
                    cand[pos] = nv;
                }
            }
        }

        MeEval ev = eval_map_elites_cand(cand);
        if (!ev.valid) continue;

        int idx = ev.by * ME_BX + ev.bx;
        pthread_mutex_lock(&ctx->mu);
        if (!ctx->archive[idx].occupied || ev.quality > ctx->archive[idx].quality) {
            ctx->archive[idx].occupied   = true;
            ctx->archive[idx].quality    = ev.quality;
            ctx->archive[idx].lz77       = ev.lz77;
            ctx->archive[idx].c_meso     = ev.c_meso;
            ctx->archive[idx].mean_dmg   = ev.mean_dmg;
            ctx->archive[idx].nonlin     = ev.nonlin;
            ctx->archive[idx].wire_ratio = ev.wire_ratio;
            ctx->archive[idx].shannon_h0 = ev.shannon_h0;
            ctx->archive[idx].transient  = ev.transient;
            ctx->archive[idx].period     = ev.period;
            memcpy(ctx->archive[idx].dna, cand, STD_L);
        }
        pthread_mutex_unlock(&ctx->mu);
    }
    return NULL;
}

static int run_map_elites(size_t total_evals, size_t init_random, uint64_t seed,
                          int threads, const char *out_csv)
{
    MeCtx ctx = {0};
    ctx.total_evals = total_evals;
    ctx.init_random = init_random;
    ctx.base_seed = seed;
    atomic_init(&ctx.evals_done, 0);
    pthread_mutex_init(&ctx.mu, NULL);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, me_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    int filled = 0;
    double qd_score = 0.0, best_q = 0.0, best_wire = 0.0;
    for (int i = 0; i < ME_CELLS; ++i) {
        if (ctx.archive[i].occupied) {
            filled++;
            qd_score += ctx.archive[i].quality;
            if (ctx.archive[i].quality > best_q) best_q = ctx.archive[i].quality;
            if (ctx.archive[i].wire_ratio > best_wire) best_wire = ctx.archive[i].wire_ratio;
        }
    }

    printf("[map-elites] evals=%zu (init=%zu) elapsed=%.2fs -> coverage=%d/%d (%.1f%%) QD=%.1f max_Q=%.1f max_wire=%.2f\n",
           total_evals, init_random, dt, filled, ME_CELLS, 100.0 * filled / ME_CELLS,
           qd_score, best_q, best_wire);

    /* Print ASCII heatmap of archive quality */
    printf("  Archive grid (rows=Shannon H0 0.60..3.40 bits, cols=dmg 0..50%%):\n");
    for (int by = ME_BY - 1; by >= 0; --by) {
        printf("  H0 %4.2f-%4.2f |", 0.60 + by * 0.35, 0.60 + (by + 1) * 0.35);
        for (int bx = 0; bx < ME_BX; ++bx) {
            EliteCell *c = &ctx.archive[by * ME_BX + bx];
            if (!c->occupied) printf("   .  ");
            else printf(" %5.1f", c->quality);
        }
        printf("\n");
    }

    if (out_csv && out_csv[0]) {
        FILE *fp = fopen(out_csv, "w");
        if (fp) {
            fprintf(fp, "bx,by,dmg_lo,h0_lo,quality,c_meso,lz77,mean_dmg,nonlin,wire_ratio,shannon_h0,transient,period,dna\n");
            for (int by = 0; by < ME_BY; ++by) {
                for (int bx = 0; bx < ME_BX; ++bx) {
                    EliteCell *c = &ctx.archive[by * ME_BX + bx];
                    if (!c->occupied) continue;
                    char dna_s[STD_L + 1];
                    format_tape(c->dna, STD_L, dna_s);
                    fprintf(fp, "%d,%d,%.2f,%.2f,%.4f,%.5f,%.1f,%.5f,%.5f,%.4f,%.4f,%d,%d,%s\n",
                            bx, by, bx * 0.05, 0.60 + by * 0.35, c->quality, c->c_meso, c->lz77,
                            c->mean_dmg, c->nonlin, c->wire_ratio, c->shannon_h0, c->transient, c->period, dna_s);
                }
            }
            fclose(fp);
            printf("  wrote %d elites -> %s\n", filled, out_csv);
        }
    }

    pthread_mutex_destroy(&ctx.mu);
    return 0;
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 4: Spontaneous Glider Gun & Multi-Glider Emitter Hunter (K = 8)
 * -------------------------------------------------------------------------- */

#define GUN_BUF     4096
#define GUN_CENTER  2016
#define GUN_T       200
#define GUN_K       8
#define GUN_MAX_ISL 128

typedef struct { int lo, hi; } Island;

static int find_islands_buf(const uint8_t *buf, int scan_lo, int scan_hi, Island out[GUN_MAX_ISL])
{
    int n = 0;
    if (scan_lo < 0) scan_lo = 0;
    if (scan_hi >= GUN_BUF) scan_hi = GUN_BUF - 1;
    int i = scan_lo;
    while (i <= scan_hi && n < GUN_MAX_ISL) {
        if (buf[i] != 0) {
            int lo = i, last_nz = i;
            i++;
            while (i <= scan_hi) {
                if (buf[i] != 0) last_nz = i;
                else if (i - last_nz >= GUN_K) break;
                i++;
            }
            out[n++] = (Island){ lo, last_nz };
        } else {
            i++;
        }
    }
    return n;
}

static void step_island_into(const uint8_t *restrict src, int min_x, int max_x,
                             uint8_t *restrict dst, int *dirty_lo, int *dirty_hi, bool *hit_wall)
{
    int read_head  = min_x;
    int write_head = min_x;
    int ins_head   = min_x;
    int read_dir   = 1;
    int write_dir  = 1;
    int write_delta = 0;

    int width = max_x - min_x + 1;
    size_t cap = (size_t)width * 400;
    if (cap < 2048) cap = 2048;
    if (cap > 32768) cap = 32768;

    for (size_t step = 0; step < cap; ++step) {
        if (ins_head < min_x || ins_head > max_x) break;
        OpCode op = (OpCode)src[ins_head];
        uint8_t rval = (read_head >= 0 && read_head < GUN_BUF) ? src[read_head] : 0;
        bool jumped = false;
        switch (op) {
            case OP_O:   break;
            case OP_MRL: read_dir  = -1; break;
            case OP_MRR: read_dir  =  1; break;
            case OP_MWL: write_dir = -1; break;
            case OP_MWR: write_dir =  1; break;
            case OP_MIL:
                if (rval != 0) {
                    if (ins_head == min_x) return;
                    ins_head = find_mir_window(src, ins_head, min_x);
                    jumped = true;
                }
                break;
            case OP_MIR:
                if (rval == 0) {
                    int tgt = find_mil_window(src, ins_head, max_x);
                    if (tgt > max_x) return;
                    ins_head = tgt;
                    jumped = true;
                }
                break;
            case OP_S: {
                int tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                rval = (read_head >= 0 && read_head < GUN_BUF) ? src[read_head] : 0;
                break;
            }
            case OP_WP: write_delta =  1; break;
            case OP_WE: write_delta =  0; break;
            case OP_WM: write_delta = -1; break;
        }
        int v = (int)rval + write_delta;
        if (v < 0) v = BF_INST_COUNT - 1;
        else if (v >= BF_INST_COUNT) v = 0;
        if (write_head >= 0 && write_head < GUN_BUF) {
            dst[write_head] = (uint8_t)v;
            if (write_head < *dirty_lo) *dirty_lo = write_head;
            if (write_head > *dirty_hi) *dirty_hi = write_head;
        } else if (v != 0) {
            *hit_wall = true;
        }
        read_head  += read_dir;
        write_head += write_dir;
        if (!jumped) ins_head++;
    }
}

/* Certify whether a single isolated island slice [0..w-1] is a periodic moving glider:
 * returns: +1 right-moving glider, -1 left-moving glider, 0 stationary/non-glider. */
static int certify_island_glider(const uint8_t *slice, int w, int *out_p, int *out_sh)
{
    if (w < 2 || w > 96) return 0;
    uint8_t a[512] = {0}, b[512] = {0};
    int lo = 200;
    memcpy(a + lo, slice, (size_t)w);
    int hi = lo + w - 1;

    uint64_t hashes[28];
    int los[28], ws[28];
    uint8_t snaps[28][96];

    for (int g = 0; g < 26; ++g) {
        int cw = hi - lo + 1;
        if (cw < 2 || cw > 96) return 0;
        uint64_t h = hash_bytes(a + lo, (size_t)cw);
        for (int k = g - 1; k >= 0; --k) {
            if (ws[k] == cw && hashes[k] == h && memcmp(snaps[k], a + lo, (size_t)cw) == 0) {
                int sh = lo - los[k];
                int per = g - k;
                if (out_p) *out_p = per;
                if (out_sh) *out_sh = sh;
                if (sh > 0) return 1;
                if (sh < 0) return -1;
                return 0;
            }
        }
        hashes[g] = h;
        los[g] = lo;
        ws[g] = cw;
        memcpy(snaps[g], a + lo, (size_t)cw);

        memset(b, 0, sizeof(b));
        int rh = lo, wh = lo, ih = lo, rdir = 1, wdir = 1, wd = 0;
        int wlo = 512, whi = -1;
        for (int s = 0; s < 8192; ++s) {
            if (ih < lo || ih > hi) break;
            OpCode op = (OpCode)a[ih];
            uint8_t rv = (rh >= 0 && rh < 512) ? a[rh] : 0;
            bool jmp = false;
            switch (op) {
                case OP_O: break;
                case OP_MRL: rdir = -1; break;
                case OP_MRR: rdir = 1; break;
                case OP_MWL: wdir = -1; break;
                case OP_MWR: wdir = 1; break;
                case OP_MIL:
                    if (rv != 0) { if (ih == lo) goto end_s; ih = find_mir_window(a, ih, lo); jmp = true; }
                    break;
                case OP_MIR:
                    if (rv == 0) { int t = find_mil_window(a, ih, hi); if (t > hi) goto end_s; ih = t; jmp = true; }
                    break;
                case OP_S: { int t = rh; rh = wh; wh = t; rv = (rh >= 0 && rh < 512) ? a[rh] : 0; break; }
                case OP_WP: wd = 1; break;
                case OP_WE: wd = 0; break;
                case OP_WM: wd = -1; break;
            }
            int v = (int)rv + wd;
            if (v < 0) v = BF_INST_COUNT - 1; else if (v >= BF_INST_COUNT) v = 0;
            if (wh >= 0 && wh < 512) {
                b[wh] = (uint8_t)v;
                if (wh < wlo) wlo = wh;
                if (wh > whi) whi = wh;
            }
            rh += rdir; wh += wdir;
            if (!jmp) ih++;
        }
end_s:
        if (whi < wlo) return 0;
        while (wlo <= whi && b[wlo] == 0) wlo++;
        while (whi >= wlo && b[whi] == 0) whi--;
        if (wlo > whi) return 0;
        memcpy(a, b, sizeof(a));
        lo = wlo; hi = whi;
    }
    return 0;
}

typedef struct {
    char dna[STD_L + 1];
    int  n_islands;
    int  n_left;
    int  n_right;
    int  n_stat;
    int  span;
    int  max_isl;
    int  still_active; /* 1 if core changed in last 20 gens */
} GunCandidate;

typedef struct {
    size_t          total_seeds;
    uint64_t        base_seed;
    atomic_size_t   next_idx;
    pthread_mutex_t mu;
    size_t          cnt_multi_isl;
    size_t          cnt_emitter;       /* >= 2 free gliders (same or opposite dir) */
    size_t          cnt_same_dir_gun;  /* >= 2 gliders same direction + active core! */
    size_t          cnt_bidir;         /* >= 1 left AND >= 1 right glider! */
    size_t          cnt_super_gun;     /* >= 3 gliders same direction! */
    GunCandidate   *cands;
    size_t          cand_count;
    size_t          cand_cap;
} GunCtx;

static void *gun_worker(void *arg)
{
    GunCtx *ctx = (GunCtx *)arg;
    uint8_t *buf_a = calloc(GUN_BUF, 1);
    uint8_t *buf_b = calloc(GUN_BUF, 1);

    size_t l_multi = 0, l_emit = 0, l_same = 0, l_bidir = 0, l_super = 0;

    for (;;) {
        size_t chunk_start = atomic_fetch_add(&ctx->next_idx, 512);
        if (chunk_start >= ctx->total_seeds) break;
        size_t chunk_end = chunk_start + 512;
        if (chunk_end > ctx->total_seeds) chunk_end = ctx->total_seeds;

        for (size_t idx = chunk_start; idx < chunk_end; ++idx) {
            Rng rng;
            rng_seed(&rng, ctx->base_seed ^ (uint64_t)(idx + 1) * 0x9e3779b97f4a7c15ULL);
            uint8_t seed64[STD_L];
            for (int i = 0; i < STD_L; ++i) seed64[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);

            memcpy(buf_a + GUN_CENTER, seed64, STD_L);
            int d_lo = GUN_CENTER, d_hi = GUN_CENTER + STD_L - 1;
            int max_isl = 1;
            bool hw = false;
            int prev_n = 0;
            uint64_t hash_180 = 0, hash_199 = 0;

            for (int g = 0; g < GUN_T; ++g) {
                Island isls[GUN_MAX_ISL];
                int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
                if (ni == 0) { d_lo = GUN_BUF; d_hi = -1; break; }
                if (ni > max_isl) max_isl = ni;
                if (g == GUN_T - 20) hash_180 = hash_bytes(buf_a + isls[0].lo, (size_t)(isls[ni - 1].hi - isls[0].lo + 1));
                if (g == GUN_T - 1) {
                    hash_199 = hash_bytes(buf_a + isls[0].lo, (size_t)(isls[ni - 1].hi - isls[0].lo + 1));
                    prev_n = ni;
                    break;
                }

                int next_lo = GUN_BUF, next_hi = -1;
                for (int k = 0; k < ni; ++k) {
                    step_island_into(buf_a, isls[k].lo, isls[k].hi, buf_b, &next_lo, &next_hi, &hw);
                }
                memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
                uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
                d_lo = next_lo; d_hi = next_hi;
                if (d_hi < d_lo || hw) break;
            }

            if (d_hi >= d_lo && prev_n >= 2) {
                l_multi++;
                Island isls[GUN_MAX_ISL];
                int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
                int nL = 0, nR = 0, nS = 0;
                for (int k = 0; k < ni; ++k) {
                    int w = isls[k].hi - isls[k].lo + 1;
                    int dir = certify_island_glider(buf_a + isls[k].lo, w, NULL, NULL);
                    if (dir < 0) nL++;
                    else if (dir > 0) nR++;
                    else nS++;
                }
                int n_gli = nL + nR;
                if (n_gli >= 2) {
                    l_emit++;
                    if (nL >= 1 && nR >= 1) l_bidir++;
                    if (nL >= 2 || nR >= 2) l_same++;
                    if (nL >= 3 || nR >= 3) l_super++;

                    GunCandidate c = {0};
                    format_tape(seed64, STD_L, c.dna);
                    c.n_islands = ni;
                    c.n_left = nL;
                    c.n_right = nR;
                    c.n_stat = nS;
                    c.span = isls[ni - 1].hi - isls[0].lo + 1;
                    c.max_isl = max_isl;
                    c.still_active = (hash_180 != hash_199) ? 1 : 0;
                    pthread_mutex_lock(&ctx->mu);
                    if (ctx->cand_count < ctx->cand_cap) ctx->cands[ctx->cand_count++] = c;
                    pthread_mutex_unlock(&ctx->mu);
                }
            }
            if (d_hi >= d_lo) memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
        }
    }

    pthread_mutex_lock(&ctx->mu);
    ctx->cnt_multi_isl    += l_multi;
    ctx->cnt_emitter      += l_emit;
    ctx->cnt_same_dir_gun += l_same;
    ctx->cnt_bidir        += l_bidir;
    ctx->cnt_super_gun    += l_super;
    pthread_mutex_unlock(&ctx->mu);

    free(buf_a);
    free(buf_b);
    return NULL;
}

static int run_hunt_guns(size_t n_seeds, uint64_t seed, int threads, const char *out_csv)
{
    GunCtx ctx = {0};
    ctx.total_seeds = n_seeds;
    ctx.base_seed = seed;
    atomic_init(&ctx.next_idx, 0);
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.cand_cap = 20000;
    ctx.cands = calloc(ctx.cand_cap, sizeof(GunCandidate));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, gun_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    printf("[hunt-guns] K=%d T=%d N=%zu elapsed=%.2fs\n", GUN_K, GUN_T, n_seeds, dt);
    printf("  multi-island (>=2)     : %zu (%.3f%%)\n", ctx.cnt_multi_isl, 100.0 * ctx.cnt_multi_isl / n_seeds);
    printf("  multi-glider (>=2)     : %zu (%.4f%%)\n", ctx.cnt_emitter, 100.0 * ctx.cnt_emitter / n_seeds);
    printf("  same-dir stream (>=2)  : %zu (%.4f%%)\n", ctx.cnt_same_dir_gun, 100.0 * ctx.cnt_same_dir_gun / n_seeds);
    printf("  super-gun (>=3 same)   : %zu (%.4f%%)\n", ctx.cnt_super_gun, 100.0 * ctx.cnt_super_gun / n_seeds);
    printf("  bidirectional (L & R)  : %zu (%.4f%%)\n", ctx.cnt_bidir, 100.0 * ctx.cnt_bidir / n_seeds);

    if (out_csv && out_csv[0]) {
        FILE *fp = fopen(out_csv, "w");
        if (fp) {
            fprintf(fp, "n_islands,n_left,n_right,n_stat,span,max_isl,still_active,dna\n");
            for (size_t i = 0; i < ctx.cand_count; ++i) {
                GunCandidate *c = &ctx.cands[i];
                fprintf(fp, "%d,%d,%d,%d,%d,%d,%d,%s\n",
                        c->n_islands, c->n_left, c->n_right, c->n_stat, c->span, c->max_isl, c->still_active, c->dna);
            }
            fclose(fp);
            printf("  wrote %zu multi-glider candidates -> %s\n", ctx.cand_count, out_csv);
        }
    }

    pthread_mutex_destroy(&ctx.mu);
    free(ctx.cands);
    return 0;
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 5: Systematic Reusable Reflector & 1->2 Fan-Out Hunter (K = 8)
 * -------------------------------------------------------------------------- */

typedef struct {
    char kind[24];      /* reuse_R2L, R2L, reuse_L2R, L2R, reuse_split, split */
    char proj[16];      /* R2, R0, L1, L_ph4 */
    int  gap;
    int  n_left;
    int  n_right;
    int  n_stat;
    int  target_survived;
    int  target_shift;
    char target_dna[48];
} ReflDiscovery;

typedef struct {
    size_t          total_targets;
    uint64_t        base_seed;
    atomic_size_t   next_idx;
    pthread_mutex_t mu;
    size_t          cnt_valid_targets;
    size_t          cnt_r2l;
    size_t          cnt_reuse_r2l;
    size_t          cnt_l2r;
    size_t          cnt_reuse_l2r;
    size_t          cnt_split;
    size_t          cnt_reuse_split;
    ReflDiscovery  *disc;
    size_t          disc_count;
    size_t          disc_cap;
} ReflCtx;

/* Check if slice [0..w-1] is a stationary still-life or short oscillator (p <= 4, shift == 0)
 * and extract its canonical post-transient stationary form into out_t[0..*out_w-1]. */
static bool extract_stationary_target(const uint8_t *seed, int w, uint8_t out_t[40], int *out_w, uint64_t *out_hash)
{
    uint8_t a[256] = {0}, b[256] = {0};
    int lo = 100;
    memcpy(a + lo, seed, (size_t)w);
    int hi = lo + w - 1;
    while (lo <= hi && a[lo] == 0) lo++;
    while (hi >= lo && a[hi] == 0) hi--;
    if (lo > hi) return false;

    uint64_t hashes[16];
    int los[16], ws[16];
    for (int g = 0; g < 14; ++g) {
        int cw = hi - lo + 1;
        if (cw < 4 || cw > 36) return false;
        uint64_t h = hash_bytes(a + lo, (size_t)cw);
        for (int k = g - 1; k >= 0; --k) {
            if (ws[k] == cw && hashes[k] == h && lo == los[k]) {
                int per = g - k;
                if (per <= 4 && g >= 2) {
                    memcpy(out_t, a + lo, (size_t)cw);
                    *out_w = cw;
                    *out_hash = h;
                    return true;
                }
                return false;
            }
        }
        hashes[g] = h; los[g] = lo; ws[g] = cw;
        memset(b, 0, sizeof(b));
        int rh = lo, wh = lo, ih = lo, rdir = 1, wdir = 1, wd = 0;
        int wlo = 256, whi = -1;
        for (int s = 0; s < 4096; ++s) {
            if (ih < lo || ih > hi) break;
            OpCode op = (OpCode)a[ih];
            uint8_t rv = (rh >= 0 && rh < 256) ? a[rh] : 0;
            bool jmp = false;
            switch (op) {
                case OP_O: break;
                case OP_MRL: rdir = -1; break;
                case OP_MRR: rdir = 1; break;
                case OP_MWL: wdir = -1; break;
                case OP_MWR: wdir = 1; break;
                case OP_MIL:
                    if (rv != 0) { if (ih == lo) goto done_t; ih = find_mir_window(a, ih, lo); jmp = true; }
                    break;
                case OP_MIR:
                    if (rv == 0) { int t = find_mil_window(a, ih, hi); if (t > hi) goto done_t; ih = t; jmp = true; }
                    break;
                case OP_S: { int t = rh; rh = wh; wh = t; rv = (rh >= 0 && rh < 256) ? a[rh] : 0; break; }
                case OP_WP: wd = 1; break;
                case OP_WE: wd = 0; break;
                case OP_WM: wd = -1; break;
            }
            int v = (int)rv + wd;
            if (v < 0) v = BF_INST_COUNT - 1; else if (v >= BF_INST_COUNT) v = 0;
            if (wh >= 0 && wh < 256) {
                b[wh] = (uint8_t)v;
                if (wh < wlo) wlo = wh;
                if (wh > whi) whi = wh;
            }
            rh += rdir; wh += wdir;
            if (!jmp) ih++;
        }
done_t:
        if (whi < wlo) return false;
        while (wlo <= whi && b[wlo] == 0) wlo++;
        while (whi >= wlo && b[whi] == 0) whi--;
        if (wlo > whi) return false;
        memcpy(a, b, sizeof(a));
        lo = wlo; hi = whi;
    }
    return false;
}

static void parse_literal_dna(const char *s, uint8_t *out, int *out_len)
{
    int n = (int)strlen(s);
    for (int i = 0; i < n; ++i) {
        out[i] = 0;
        for (int k = 0; k < BF_INST_COUNT; ++k) if (INS_CHARS[k] == s[i]) { out[i] = (uint8_t)k; break; }
    }
    *out_len = n;
}

static void refl_record(ReflCtx *ctx, const ReflDiscovery *d)
{
    pthread_mutex_lock(&ctx->mu);
    if (ctx->disc_count < ctx->disc_cap) ctx->disc[ctx->disc_count++] = *d;
    pthread_mutex_unlock(&ctx->mu);
}

static void test_reflector_shot(ReflCtx *ctx, uint8_t *buf_a, uint8_t *buf_b,
                                const uint8_t *tgt, int tw, uint64_t t_hash,
                                const uint8_t *proj, int pw, const char *proj_name,
                                bool proj_on_left, int gap,
                                size_t *c_r2l, size_t *c_rr2l, size_t *c_l2r, size_t *c_rl2r,
                                size_t *c_spl, size_t *c_rspl)
{
    int p_lo, t_lo;
    if (proj_on_left) {
        p_lo = 1800;
        t_lo = p_lo + pw + gap;
    } else {
        t_lo = 1800;
        p_lo = t_lo + tw + gap;
    }
    memcpy(buf_a + p_lo, proj, (size_t)pw);
    memcpy(buf_a + t_lo, tgt,  (size_t)tw);
    int d_lo = (p_lo < t_lo) ? p_lo : t_lo;
    int d_hi = (p_lo + pw > t_lo + tw ? p_lo + pw : t_lo + tw) - 1;

    bool merged = false;
    bool hw = false;
    const int T = 85;
    for (int g = 0; g < T; ++g) {
        Island isls[GUN_MAX_ISL];
        int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
        if (ni == 0) { d_lo = GUN_BUF; d_hi = -1; break; }
        if (ni == 1) merged = true;
        if (g == T - 1) break;
        int next_lo = GUN_BUF, next_hi = -1;
        for (int k = 0; k < ni; ++k) {
            step_island_into(buf_a, isls[k].lo, isls[k].hi, buf_b, &next_lo, &next_hi, &hw);
        }
        memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
        uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
        d_lo = next_lo; d_hi = next_hi;
        if (d_hi < d_lo || hw) break;
    }

    if (merged && !hw && d_hi >= d_lo) {
        Island isls[GUN_MAX_ISL];
        int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
        int nL = 0, nR = 0, nS = 0;
        bool survived = false;
        int surv_shift = 0;
        for (int k = 0; k < ni; ++k) {
            int w = isls[k].hi - isls[k].lo + 1;
            int dir = certify_island_glider(buf_a + isls[k].lo, w, NULL, NULL);
            if (dir < 0) nL++;
            else if (dir > 0) nR++;
            else {
                nS++;
                if (w == tw && hash_bytes(buf_a + isls[k].lo, (size_t)w) == t_hash &&
                    memcmp(buf_a + isls[k].lo, tgt, (size_t)w) == 0) {
                    survived = true;
                    surv_shift = isls[k].lo - t_lo;
                }
            }
        }
        bool is_r2l = proj_on_left && (nL >= 1);
        bool is_l2r = (!proj_on_left) && (nR >= 1);
        bool is_spl = (nL + nR) >= 2;
        if (is_r2l) { (*c_r2l)++; if (survived) (*c_rr2l)++; }
        if (is_l2r) { (*c_l2r)++; if (survived) (*c_rl2r)++; }
        if (is_spl) { (*c_spl)++; if (survived) (*c_rspl)++; }

        if (is_r2l || is_l2r || is_spl) {
            /* Prioritize recording reusable hits & splitters & L2R (rare!) */
            if (survived || is_spl || is_l2r || (*c_r2l <= 40)) {
                ReflDiscovery d = {0};
                if (is_spl && survived) strcpy(d.kind, "reuse_split");
                else if (is_spl) strcpy(d.kind, "split");
                else if (is_r2l && survived) strcpy(d.kind, "reuse_R2L");
                else if (is_l2r && survived) strcpy(d.kind, "reuse_L2R");
                else if (is_l2r) strcpy(d.kind, "L2R");
                else strcpy(d.kind, "R2L");
                strncpy(d.proj, proj_name, sizeof(d.proj) - 1);
                d.gap = gap;
                d.n_left = nL; d.n_right = nR; d.n_stat = nS;
                d.target_survived = survived ? 1 : 0;
                d.target_shift = surv_shift;
                format_tape(tgt, (size_t)tw, d.target_dna);
                refl_record(ctx, &d);
            }
        }
    }
    if (d_hi >= d_lo) memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
}

static void *refl_worker(void *arg)
{
    ReflCtx *ctx = (ReflCtx *)arg;
    uint8_t *buf_a = calloc(GUN_BUF, 1);
    uint8_t *buf_b = calloc(GUN_BUF, 1);

    uint8_t p_R2[32], p_R0[32], p_L1[32], p_Lph[32];
    int w_R2, w_R0, w_L1, w_Lph;
    parse_literal_dna("wsl<ooo<ls", p_R2, &w_R2);
    parse_literal_dna("wsl}ooooo<ooo<ooooo}ls", p_R0, &w_R0);
    parse_literal_dna("wpwml}rooo{<wlrrol", p_L1, &w_L1);
    parse_literal_dna("{{{{", p_Lph, &w_Lph);

    size_t l_val = 0, l_r2l = 0, l_rr2l = 0, l_l2r = 0, l_rl2r = 0, l_spl = 0, l_rspl = 0;

    for (;;) {
        size_t chunk_start = atomic_fetch_add(&ctx->next_idx, 512);
        if (chunk_start >= ctx->total_targets) break;
        size_t chunk_end = chunk_start + 512;
        if (chunk_end > ctx->total_targets) chunk_end = ctx->total_targets;

        for (size_t idx = chunk_start; idx < chunk_end; ++idx) {
            Rng rng;
            rng_seed(&rng, ctx->base_seed ^ (uint64_t)(idx + 1) * 0xbf58476d1ce4e5b9ULL);
            int sw = 6 + (int)rng_bound(&rng, 25); /* 6..30 tiles */
            uint8_t seed[32];
            for (int i = 0; i < sw; ++i) seed[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);

            uint8_t tgt[40];
            int tw = 0;
            uint64_t th = 0;
            if (!extract_stationary_target(seed, sw, tgt, &tw, &th)) continue;
            l_val++;

            /* Test R2 (both p=2 phases: gap 12 & 13), R0 (gap 12), L1 (gap 12), L_ph4 (gap 12) */
            test_reflector_shot(ctx, buf_a, buf_b, tgt, tw, th, p_R2,  w_R2,  "R2",   true,  12, &l_r2l, &l_rr2l, &l_l2r, &l_rl2r, &l_spl, &l_rspl);
            test_reflector_shot(ctx, buf_a, buf_b, tgt, tw, th, p_R2,  w_R2,  "R2",   true,  13, &l_r2l, &l_rr2l, &l_l2r, &l_rl2r, &l_spl, &l_rspl);
            test_reflector_shot(ctx, buf_a, buf_b, tgt, tw, th, p_R0,  w_R0,  "R0",   true,  12, &l_r2l, &l_rr2l, &l_l2r, &l_rl2r, &l_spl, &l_rspl);
            test_reflector_shot(ctx, buf_a, buf_b, tgt, tw, th, p_L1,  w_L1,  "L1",   false, 12, &l_r2l, &l_rr2l, &l_l2r, &l_rl2r, &l_spl, &l_rspl);
            test_reflector_shot(ctx, buf_a, buf_b, tgt, tw, th, p_Lph, w_Lph, "Lph4", false, 12, &l_r2l, &l_rr2l, &l_l2r, &l_rl2r, &l_spl, &l_rspl);
        }
    }

    pthread_mutex_lock(&ctx->mu);
    ctx->cnt_valid_targets += l_val;
    ctx->cnt_r2l           += l_r2l;
    ctx->cnt_reuse_r2l     += l_rr2l;
    ctx->cnt_l2r           += l_l2r;
    ctx->cnt_reuse_l2r     += l_rl2r;
    ctx->cnt_split         += l_spl;
    ctx->cnt_reuse_split   += l_rspl;
    pthread_mutex_unlock(&ctx->mu);

    free(buf_a);
    free(buf_b);
    return NULL;
}

static int run_hunt_reflectors(size_t n_cands, uint64_t seed, int threads, const char *out_csv)
{
    ReflCtx ctx = {0};
    ctx.total_targets = n_cands;
    ctx.base_seed = seed;
    atomic_init(&ctx.next_idx, 0);
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.disc_cap = 20000;
    ctx.disc = calloc(ctx.disc_cap, sizeof(ReflDiscovery));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, refl_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    printf("[hunt-reflectors] cands=%zu valid_stationary=%zu (5 shots each = %zu tests) elapsed=%.2fs\n",
           n_cands, ctx.cnt_valid_targets, ctx.cnt_valid_targets * 5, dt);
    printf("  R -> L reflectors       : %zu  [REUSABLE (target intact!): %zu]\n", ctx.cnt_r2l, ctx.cnt_reuse_r2l);
    printf("  L -> R reflectors       : %zu  [REUSABLE (target intact!): %zu]\n", ctx.cnt_l2r, ctx.cnt_reuse_l2r);
    printf("  1 -> 2+ splitters       : %zu  [REUSABLE (target intact!): %zu]\n", ctx.cnt_split, ctx.cnt_reuse_split);

    if (out_csv && out_csv[0]) {
        FILE *fp = fopen(out_csv, "w");
        if (fp) {
            fprintf(fp, "kind,proj,gap,n_left,n_right,n_stat,target_survived,target_shift,target_dna\n");
            for (size_t i = 0; i < ctx.disc_count; ++i) {
                ReflDiscovery *d = &ctx.disc[i];
                fprintf(fp, "%s,%s,%d,%d,%d,%d,%d,%d,%s\n",
                        d->kind, d->proj, d->gap, d->n_left, d->n_right, d->n_stat,
                        d->target_survived, d->target_shift, d->target_dna);
            }
            fclose(fp);
            printf("  wrote %zu discoveries -> %s\n", ctx.disc_count, out_csv);
        }
    }

    pthread_mutex_destroy(&ctx.mu);
    free(ctx.disc);
    return 0;
}

/* --------------------------------------------------------------------------
 * EXPERIMENT 6: Evolutionary Search for Reusable Mirrors & Fan-Out Gates
 * -------------------------------------------------------------------------- */

typedef struct {
    bool   strict_reusable;
    bool   has_bounce;
    bool   has_split;
    double alone_match;
    double recovery;
    double fitness;
    int    n_reflected;
    int    n_extra_stat;
    char   dna[48];
} MirrorEval;

/* Mode:
 *   0 = R2 -> L mirror       (proj on left)
 *   1 = L1 -> R mirror       (proj on right)
 *   2 = Lph4 -> R mirror     (proj on right)
 *   3 = R2 -> split2         (proj on left)
 *   4 = L1 -> split2         (proj on right — T on left is naturally protected!)
 *   5 = Rm -> L mirror       (proj on left — Rm = M16's reflected glider!)
 *   6 = R0 -> L mirror       (proj on left)
 */
static MirrorEval eval_mirror_cand(const uint8_t *T_dna, int W, int mtype, int gap,
                                   uint8_t *buf_a, uint8_t *buf_b)
{
    MirrorEval out = {0};
    const int T_LO = 1800;

    /* Reject o-heavy degenerate tapes early */
    int non_o = 0;
    for (int i = 0; i < W; ++i) if (T_dna[i] != 0) non_o++;
    if (non_o < (W * 2) / 3 || T_dna[0] == 0 || T_dna[W - 1] == 0) {
        out.fitness = -5.0;
        return out;
    }

    /* Step 1: Alone stability (must be a still life or p=2 oscillator at T_LO) */
    memcpy(buf_a + T_LO, T_dna, (size_t)W);
    int d_lo = T_LO, d_hi = T_LO + W - 1;
    bool hw = false;
    int match_g2 = 0, match_g12 = 0;
    for (int g = 0; g < 13; ++g) {
        if (g == 2) {
            for (int i = 0; i < W; ++i) if (buf_a[T_LO + i] == T_dna[i]) match_g2++;
            if (d_lo < T_LO || d_hi > T_LO + W - 1) match_g2 = match_g2 / 2;
        }
        if (g == 12) {
            for (int i = 0; i < W; ++i) if (buf_a[T_LO + i] == T_dna[i]) match_g12++;
            if (d_lo < T_LO || d_hi > T_LO + W - 1) match_g12 = match_g12 / 2;
            break;
        }
        Island isls[GUN_MAX_ISL];
        int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
        if (ni == 0) { d_lo = GUN_BUF; d_hi = -1; break; }
        int nlo = GUN_BUF, nhi = -1;
        for (int k = 0; k < ni; ++k) step_island_into(buf_a, isls[k].lo, isls[k].hi, buf_b, &nlo, &nhi, &hw);
        memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
        uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
        d_lo = nlo; d_hi = nhi;
        if (d_hi < d_lo || hw) break;
    }
    if (d_hi >= d_lo) memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));

    double alone = 0.5 * ((double)match_g2 + (double)match_g12) / (double)W;
    out.alone_match = alone;
    if (alone < 0.70) {
        out.fitness = 10.0 * alone;
        return out;
    }

    /* Step 2: Fire projectile at T_dna */
    uint8_t proj[32];
    int pw = 0;
    bool proj_left = (mtype == 0 || mtype == 3 || mtype == 5 || mtype == 6);
    bool is_split_goal = (mtype == 3 || mtype == 4);
    if (mtype == 0 || mtype == 3)      parse_literal_dna("wsl<ooo<ls", proj, &pw);
    else if (mtype == 1 || mtype == 4) parse_literal_dna("wpwml}rooo{<wlrrol", proj, &pw);
    else if (mtype == 2)               parse_literal_dna("{{{{", proj, &pw);
    else if (mtype == 5)               parse_literal_dna("mmmlwrrlw<{oool{}w", proj, &pw);
    else                               parse_literal_dna("wsl}ooooo<ooo<ooooo}ls", proj, &pw);

    int p_lo = proj_left ? (T_LO - gap - pw) : (T_LO + W + gap);
    memcpy(buf_a + T_LO, T_dna, (size_t)W);
    memcpy(buf_a + p_lo, proj,  (size_t)pw);
    d_lo = (p_lo < T_LO) ? p_lo : T_LO;
    d_hi = (p_lo + pw > T_LO + W ? p_lo + pw : T_LO + W) - 1;

    bool merged = false;
    hw = false;
    const int SIM_G = 64;
    for (int g = 0; g < SIM_G; ++g) {
        Island isls[GUN_MAX_ISL];
        int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
        if (ni == 0) { d_lo = GUN_BUF; d_hi = -1; break; }
        if (ni == 1) merged = true;
        if (g == SIM_G - 1) break;
        int nlo = GUN_BUF, nhi = -1;
        for (int k = 0; k < ni; ++k) step_island_into(buf_a, isls[k].lo, isls[k].hi, buf_b, &nlo, &nhi, &hw);
        memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));
        uint8_t *tmp = buf_a; buf_a = buf_b; buf_b = tmp;
        d_lo = nlo; d_hi = nhi;
        if (d_hi < d_lo || hw) break;
    }

    double rec = 0.0;
    double bounce_sc = 0.0;
    int n_refl = 0, n_extra_stat = 0;
    bool exact_body = false;

    if (merged && !hw && d_hi >= d_lo) {
        /* Exact tile recovery at T_LO..T_LO+W-1 AND zero scar penalty in [T_LO-24 .. T_LO+W+48] */
        int rmatch = 0;
        for (int i = 0; i < W; ++i) if (buf_a[T_LO + i] == T_dna[i]) rmatch++;
        rec = (double)rmatch / (double)W;

        int scar = 0;
        for (int x = T_LO - 24; x < T_LO; ++x) if (buf_a[x] != 0) scar++;
        for (int x = T_LO + W; x < T_LO + W + 48; ++x) if (buf_a[x] != 0) scar++;

        Island isls[GUN_MAX_ISL];
        int ni = find_islands_buf(buf_a, d_lo, d_hi, isls);
        int max_travel = 0;
        for (int k = 0; k < ni; ++k) {
            int iw = isls[k].hi - isls[k].lo + 1;
            int dir = certify_island_glider(buf_a + isls[k].lo, iw, NULL, NULL);
            if (proj_left && dir < 0) n_refl++;
            if (!proj_left && dir > 0) n_refl++;
            if (proj_left && isls[k].hi < T_LO - 10) {
                int tr = T_LO - isls[k].hi;
                if (tr > max_travel) max_travel = tr;
            }
            if (!proj_left && isls[k].lo > T_LO + W + 10) {
                int tr = isls[k].lo - (T_LO + W);
                if (tr > max_travel) max_travel = tr;
            }
            if (dir == 0) {
                if (isls[k].lo == T_LO && iw == W && rmatch == W && scar == 0) exact_body = true;
                else n_extra_stat++;
            }
        }
        if (is_split_goal) {
            /* Require compact local fan-out (d_hi - T_LO <= 450) with >= 2 outgoing gliders flying AWAY (n_refl >= 2) */
            bool compact = (d_hi - T_LO <= 450) && (T_LO - d_lo <= 450);
            if (n_refl >= 2 && compact) bounce_sc = 22.0 - 0.35 * (double)scar;
            else if (n_refl >= 2) bounce_sc = 15.0 - 0.35 * (double)scar;
            else if (n_refl == 1 && compact) bounce_sc = 11.0 - 0.20 * (double)scar;
            else bounce_sc = 0.08 * (double)(max_travel > 80 ? 80 : max_travel);
        } else {
            if (n_refl >= 1) bounce_sc = 18.0 - 0.35 * (double)scar;
            else bounce_sc = 0.12 * (double)(max_travel > 80 ? 80 : max_travel);
        }
    }
    if (d_hi >= d_lo) memset(buf_a + d_lo, 0, (size_t)(d_hi - d_lo + 1));

    out.recovery     = rec;
    out.n_reflected  = n_refl;
    out.n_extra_stat = n_extra_stat;
    out.has_bounce   = (!is_split_goal) && (n_refl >= 1);
    out.has_split    = is_split_goal && (n_refl >= 2) && (d_hi - T_LO <= 450) && (T_LO - d_lo <= 450);

    double extra_pen = (n_extra_stat > 0) ? (1.5 * (double)(n_extra_stat > 5 ? 5 : n_extra_stat)) : 0.0;
    out.fitness = 10.0 * alone + 15.0 * rec + bounce_sc - extra_pen;

    /* Strict reusable: 100% alone stable, 100% exact restored body at T_LO, 0 extra debris, and bounced/split! */
    if (alone >= 0.9999 && exact_body && n_extra_stat == 0 && (out.has_bounce || out.has_split)) {
        out.strict_reusable = true;
        out.fitness += 50.0;
    }
    return out;
}

typedef struct {
    int             mtype;
    int             W;
    int             gap;
    int             n_runs;
    int             steps;
    uint64_t        base_seed;
    atomic_int      next_run;
    MirrorEval     *best_res;
} MirrorCtx;

static void *mirror_worker(void *arg)
{
    MirrorCtx *ctx = (MirrorCtx *)arg;
    uint8_t *buf_a = calloc(GUN_BUF, 1);
    uint8_t *buf_b = calloc(GUN_BUF, 1);
    const int W = ctx->W;

    for (;;) {
        int r = atomic_fetch_add(&ctx->next_run, 1);
        if (r >= ctx->n_runs) break;

        Rng rng;
        rng_seed(&rng, ctx->base_seed ^ (uint64_t)(r + 1) * 0x9e3779b97f4a7c15ULL);

        uint8_t cur[48], best[48], cand[48], step_best[48];
        /* Start from a valid stationary still life (or semi-stable random block) */
        bool got_init = false;
        for (int tries = 0; tries < 400 && !got_init; ++tries) {
            for (int i = 0; i < W; ++i) cur[i] = (uint8_t)rng_bound(&rng, BF_INST_COUNT);
            MirrorEval e0 = eval_mirror_cand(cur, W, ctx->mtype, ctx->gap, buf_a, buf_b);
            if (e0.alone_match >= 0.999) got_init = true;
        }
        MirrorEval cur_ev = eval_mirror_cand(cur, W, ctx->mtype, ctx->gap, buf_a, buf_b);
        memcpy(best, cur, (size_t)W);
        MirrorEval best_ev = cur_ev;

        for (int s = 1; s <= ctx->steps && !best_ev.strict_reusable; ++s) {
            double sb_fit = -1e9;
            MirrorEval sb_ev = {0};
            bool have = false;

            for (int m = 0; m < 16; ++m) {
                memcpy(cand, cur, (size_t)W);
                uint32_t roll = rng_bound(&rng, 100);
                int nm = (roll < 60) ? 1 : ((roll < 88) ? 2 : 3);
                for (int k = 0; k < nm; ++k) {
                    int pos = (int)rng_bound(&rng, (uint32_t)W);
                    uint8_t oldv = cand[pos];
                    uint8_t nv = (uint8_t)rng_bound(&rng, BF_INST_COUNT - 1);
                    if (nv >= oldv) nv++;
                    cand[pos] = nv;
                }
                MirrorEval ev = eval_mirror_cand(cand, W, ctx->mtype, ctx->gap, buf_a, buf_b);
                if (!have || ev.fitness > sb_fit || (ev.fitness == sb_fit && rng_bound(&rng, 2) == 0)) {
                    have = true;
                    sb_fit = ev.fitness;
                    sb_ev = ev;
                    memcpy(step_best, cand, (size_t)W);
                }
            }
            if (have && sb_fit >= cur_ev.fitness) {
                memcpy(cur, step_best, (size_t)W);
                cur_ev = sb_ev;
                if (cur_ev.fitness > best_ev.fitness) {
                    memcpy(best, cur, (size_t)W);
                    best_ev = cur_ev;
                }
            }
        }
        format_tape(best, (size_t)W, best_ev.dna);
        ctx->best_res[r] = best_ev;
    }

    free(buf_a);
    free(buf_b);
    return NULL;
}

static int run_evolve_mirror(int mtype, int W, int gap, int n_runs, int steps, uint64_t seed, int threads)
{
    static const char *const MNAMES[7] = { "R2->L", "L1->R", "Lph4->R", "R2->split2", "L1->split2", "Rm->L", "R0->L" };
    if (mtype < 0 || mtype >= 7) mtype = 0;
    MirrorCtx ctx = {0};
    ctx.mtype = mtype;
    ctx.W = (W >= 8 && W <= 44) ? W : 24;
    ctx.gap = gap;
    ctx.n_runs = n_runs;
    ctx.steps = steps;
    ctx.base_seed = seed;
    atomic_init(&ctx.next_run, 0);
    ctx.best_res = calloc((size_t)n_runs, sizeof(MirrorEval));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_t *th = malloc(sizeof(pthread_t) * (size_t)threads);
    for (int i = 0; i < threads; ++i) pthread_create(&th[i], NULL, mirror_worker, &ctx);
    for (int i = 0; i < threads; ++i) pthread_join(th[i], NULL);
    free(th);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;

    int n_strict = 0, n_bounce = 0;
    double best_fit = -1e9, best_rec_bounce = 0.0;
    int bi = 0;
    for (int i = 0; i < n_runs; ++i) {
        MirrorEval *e = &ctx.best_res[i];
        if (e->strict_reusable) n_strict++;
        if (e->has_bounce || e->has_split) {
            n_bounce++;
            if (e->recovery > best_rec_bounce) best_rec_bounce = e->recovery;
        }
        if (e->fitness > best_fit) { best_fit = e->fitness; bi = i; }
    }

    MirrorEval *b = &ctx.best_res[bi];
    printf("[evolve-mirror] %-10s W=%2d gap=%2d runs=%d steps=%d dt=%5.2fs -> STRICT_REUSABLE=%d/%d bounced=%d/%d max_rec_with_bounce=%.1f%% best(fit=%.1f alone=%.0f%% rec=%.1f%% refl=%d extra=%d dna=%s)\n",
           MNAMES[mtype], ctx.W, gap, n_runs, steps, dt,
           n_strict, n_runs, n_bounce, n_runs, 100.0 * best_rec_bounce,
           b->fitness, 100.0 * b->alone_match, 100.0 * b->recovery, b->n_reflected, b->n_extra_stat, b->dna);

    free(ctx.best_res);
    return 0;
}

/* --------------------------------------------------------------------------
 * CLI Entry Point
 * -------------------------------------------------------------------------- */

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s <mode> [options]\n"
        "Modes:\n"
        "  --open-survey      Survey open-boundary BFL-Stream (--boundary active|absorbing, -e N, --L N)\n"
        "  --evolve-prog      Evolve programmable 1D circuits (--vm, --task xor2|maj3|parity4|add2|sort4, --gens T, --runs R, --steps S)\n"
        "  --map-elites       Breed diverse Class-4 species atlas (-e N, --init N)\n"
        "Common options:\n"
        "  --seed U64  --threads N  --out-csv PATH\n", prog);
}

int main(int argc, char **argv)
{
    int mode = 0; /* 1=open, 2=prog, 3=me */
    BoundaryMode bmode = BOUND_ACTIVE;
    VmKind vm = VM_STREAM;
    ProgTask task = TASK_XOR2;
    size_t n_evals = 200000;
    size_t abs_L = 64;
    size_t init_rand = 5000;
    int gens = 8;
    int runs = 20;
    int steps = 3000;
    int lambda = 16;
    size_t step_cap = 1024;
    bool strict_halt = false;
    bool flex_out = false;
    const char *seed_csv = "";
    uint64_t seed = 424242ULL;
    int threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (threads < 1) threads = 4;
    const char *out_csv = "";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--open-survey") == 0) mode = 1;
        else if (strcmp(argv[i], "--evolve-prog") == 0) mode = 2;
        else if (strcmp(argv[i], "--map-elites") == 0) mode = 3;
        else if (strcmp(argv[i], "--hunt-guns") == 0) mode = 4;
        else if (strcmp(argv[i], "--hunt-reflectors") == 0) mode = 5;
        else if (strcmp(argv[i], "--evolve-mirror") == 0) mode = 6;
        else if (strcmp(argv[i], "--boundary") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "active") == 0) bmode = BOUND_ACTIVE;
            else if (strcmp(v, "absorbing") == 0) bmode = BOUND_ABSORBING;
            else { fprintf(stderr, "Unknown boundary: %s\n", v); return 1; }
        }
        else if (strcmp(argv[i], "--vm") == 0 && i + 1 < argc) {
            if (!parse_vm(argv[++i], &vm)) { fprintf(stderr, "Unknown vm\n"); return 1; }
        }
        else if (strcmp(argv[i], "--task") == 0 && i + 1 < argc) {
            if (!parse_task(argv[++i], &task)) { fprintf(stderr, "Unknown task\n"); return 1; }
        }
        else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) n_evals = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--L") == 0 && i + 1 < argc) abs_L = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--init") == 0 && i + 1 < argc) init_rand = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--gens") == 0 && i + 1 < argc) gens = atoi(argv[++i]);
        else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc) runs = atoi(argv[++i]);
        else if (strcmp(argv[i], "--steps") == 0 && i + 1 < argc) steps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--lambda") == 0 && i + 1 < argc) lambda = atoi(argv[++i]);
        else if (strcmp(argv[i], "--step-cap") == 0 && i + 1 < argc) step_cap = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--strict-halt") == 0) strict_halt = true;
        else if (strcmp(argv[i], "--flex-out") == 0) flex_out = true;
        else if (strcmp(argv[i], "--seed-csv") == 0 && i + 1 < argc) seed_csv = argv[++i];
        else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) seed = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
        else if (strcmp(argv[i], "--out-csv") == 0 && i + 1 < argc) out_csv = argv[++i];
        else { print_usage(argv[0]); return 1; }
    }

    if (mode == 1) return run_open_survey(bmode, n_evals, abs_L, seed, threads, out_csv);
    if (mode == 2) return run_evolve_prog(vm, task, abs_L, gens, runs, steps, lambda, step_cap, strict_halt, flex_out, seed_csv, seed, threads, out_csv);
    if (mode == 3) return run_map_elites(n_evals, init_rand, seed, threads, out_csv);
    if (mode == 4) return run_hunt_guns(n_evals, seed, threads, out_csv);
    if (mode == 5) return run_hunt_reflectors(n_evals, seed, threads, out_csv);
    if (mode == 6) return run_evolve_mirror((int)n_evals, (int)abs_L, gens, runs, steps, seed, threads);

    print_usage(argv[0]);
    return 1;
}
