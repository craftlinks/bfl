#include <assert.h>
#include <errno.h>
#include <limits.h>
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

#define NOB_IMPLEMENTATION
#include "nob.h"

#define MAX_TAPE_SIZE      64
#define TAPE_MASK          (MAX_TAPE_SIZE - 1)
#define MAX_INST_COUNT     25600
#define BF7_MAX_INST_COUNT 4096
#define MAX_EX_NUMBER      2000000
#define DO_SEARCH          10000000
#define DEFAULT_PROG_LEN   48
#define WORK_CHUNK_SIZE    4096

#ifndef BRENT_THRESHOLD
#define BRENT_THRESHOLD    4096
#endif

static_assert((MAX_TAPE_SIZE & TAPE_MASK) == 0, "MAX_TAPE_SIZE must be a power of 2");
static_assert(DEFAULT_PROG_LEN <= MAX_TAPE_SIZE, "DEFAULT_PROG_LEN exceeds MAX_TAPE_SIZE");

typedef enum {
    O = 0,
    MRL,
    MRR,
    MWL,
    MWR,
    MIL,
    MIR,
    S,
    WP,
    WE,
    WM,
    BF_INST_COUNT
} BFInst;

static_assert(BF_INST_COUNT == 11, "Amount of instructions has changed");

static const char ins_chars[BF_INST_COUNT] = {
    [O]   = 'o',
    [MRL] = '<',
    [MRR] = '>',
    [MWL] = '{',
    [MWR] = '}',
    [MIL] = 'l',
    [MIR] = 'r',
    [S]   = 's',
    [WP]  = 'p',
    [WE]  = 'w',
    [WM]  = 'm',
};

typedef enum {
    BFL1 = 0,
    BFL2,
    BFL3,
    BFL4,
    BFL5,
    BFL6,
    BFL7,
    BFL8,
    BFL9,
    BFL_COUNT
} BFL;

static const char *const bfl_names[BFL_COUNT] = {
    [BFL1] = "bf1",
    [BFL2] = "bf2",
    [BFL3] = "bf3",
    [BFL4] = "bf4",
    [BFL5] = "bf5",
    [BFL6] = "bf6",
    [BFL7] = "bf7",
    [BFL8] = "bf8",
    [BFL9] = "bf9",
};

typedef struct {
    _Alignas(8) uint8_t tape[MAX_TAPE_SIZE];
    size_t ex_number;
} Program;

typedef struct {
    Program *items;
    size_t count;
    size_t capacity;
} Programs;

typedef void (*EvalFn)(const Program *restrict source, Program *restrict result);

/* --------------------------------------------------------------------------
 * Fast lock-free PRNG (xoshiro256** seeded via splitmix64)
 * -------------------------------------------------------------------------- */

typedef struct {
    uint64_t s[4];
} Rng;

static uint64_t splitmix64_next(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static void rng_seed(Rng *rng, uint64_t seed)
{
    for (int i = 0; i < 4; ++i) {
        rng->s[i] = splitmix64_next(&seed);
    }
}

static inline uint64_t rotl64(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t rng_next(Rng *rng)
{
    uint64_t result = rotl64(rng->s[1] * 5, 7) * 9;
    uint64_t t = rng->s[1] << 17;

    rng->s[2] ^= rng->s[0];
    rng->s[3] ^= rng->s[1];
    rng->s[1] ^= rng->s[2];
    rng->s[0] ^= rng->s[3];

    rng->s[2] ^= t;
    rng->s[3] = rotl64(rng->s[3], 45);

    return result;
}

static inline uint8_t rng_bound_u8(uint32_t x, uint32_t bound)
{
    return (uint8_t)(((uint64_t)x * bound) >> 32);
}

/* --------------------------------------------------------------------------
 * Tape helpers
 * -------------------------------------------------------------------------- */

static void format_tape(const uint8_t tape[MAX_TAPE_SIZE], char out[MAX_TAPE_SIZE + 1])
{
    for (size_t i = 0; i < MAX_TAPE_SIZE; ++i) {
        out[i] = ins_chars[tape[i] % BF_INST_COUNT];
    }
    out[MAX_TAPE_SIZE] = '\0';
}

static void generate_random_program(Rng *rng, Program *dst, size_t seq_length)
{
    memset(dst, 0, sizeof(*dst));
    size_t i = 0;
    for (; i + 1 < seq_length; i += 2) {
        uint64_t r = rng_next(rng);
        dst->tape[i]     = rng_bound_u8((uint32_t)r, BF_INST_COUNT);
        dst->tape[i + 1] = rng_bound_u8((uint32_t)(r >> 32), BF_INST_COUNT);
    }
    if (i < seq_length) {
        dst->tape[i] = rng_bound_u8((uint32_t)rng_next(rng), BF_INST_COUNT);
    }
}

static inline uint64_t tape_hash(const uint8_t tape[MAX_TAPE_SIZE])
{
    uint64_t words[MAX_TAPE_SIZE / sizeof(uint64_t)];
    memcpy(words, tape, MAX_TAPE_SIZE);

    uint64_t h = 0x517cc1b727220a95ULL;
    for (size_t i = 0; i < MAX_TAPE_SIZE / sizeof(uint64_t); ++i) {
        h ^= words[i];
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

static inline bool tape_eq(const uint8_t a[MAX_TAPE_SIZE], const uint8_t b[MAX_TAPE_SIZE])
{
    return memcmp(a, b, MAX_TAPE_SIZE) == 0;
}

/* --------------------------------------------------------------------------
 * Reusable generation-stamped hash set (L1-resident fast path)
 * -------------------------------------------------------------------------- */

#define TAPE_SET_BASE_CAP         64
#define TAPE_SET_SHRINK_THRESHOLD 8192

typedef struct {
    uint64_t hash;
    uint32_t program_index;
    uint32_t gen;
} TapeSlot;

typedef struct {
    TapeSlot *slots;
    size_t capacity; // Always a power of 2
    size_t count;
    uint32_t gen;
    TapeSlot base_slots[TAPE_SET_BASE_CAP];
} TapeSet;

static void tape_set_init(TapeSet *set)
{
    memset(set, 0, sizeof(*set));
    set->slots = set->base_slots;
    set->capacity = TAPE_SET_BASE_CAP;
    set->gen = 1;
}

static void tape_set_free(TapeSet *set)
{
    if (set->slots && set->slots != set->base_slots) {
        free(set->slots);
    }
    set->slots = NULL;
    set->capacity = 0;
    set->count = 0;
    set->gen = 0;
}

static void tape_set_reset(TapeSet *set)
{
    set->count = 0;
    if (set->capacity > TAPE_SET_SHRINK_THRESHOLD) {
        free(set->slots);
        set->slots = set->base_slots;
        set->capacity = TAPE_SET_BASE_CAP;
        memset(set->base_slots, 0, sizeof(set->base_slots));
        set->gen = 1;
        return;
    }
    set->gen++;
    if (set->gen == 0) {
        memset(set->slots, 0, set->capacity * sizeof(TapeSlot));
        set->gen = 1;
    }
}

static bool tape_set_grow(TapeSet *set)
{
    size_t new_cap = set->capacity * 2;
    TapeSlot *new_slots = calloc(new_cap, sizeof(TapeSlot));
    if (!new_slots) {
        nob_log(NOB_ERROR, "Failed to grow tape hash table to %zu slots", new_cap);
        return false;
    }

    size_t new_mask = new_cap - 1;
    uint32_t gen = set->gen;
    for (size_t i = 0; i < set->capacity; ++i) {
        if (set->slots[i].gen == gen) {
            size_t idx = (size_t)set->slots[i].hash & new_mask;
            while (new_slots[idx].gen == gen) {
                idx = (idx + 1) & new_mask;
            }
            new_slots[idx] = set->slots[i];
        }
    }

    if (set->slots != set->base_slots) {
        free(set->slots);
    }
    set->slots = new_slots;
    set->capacity = new_cap;
    return true;
}

static size_t tape_set_insert(TapeSet *set, const Programs *programs, size_t program_index)
{
    if ((set->count + 1) * 2 > set->capacity) {
        if (!tape_set_grow(set)) exit(1);
    }

    const Program *p = &programs->items[program_index];
    uint64_t h = tape_hash(p->tape);
    size_t mask = set->capacity - 1;
    size_t idx = (size_t)h & mask;
    uint32_t gen = set->gen;

    while (set->slots[idx].gen == gen) {
        if (set->slots[idx].hash == h) {
            size_t existing = set->slots[idx].program_index;
            if (tape_eq(programs->items[existing].tape, p->tape)) {
                return p->ex_number - programs->items[existing].ex_number;
            }
        }
        idx = (idx + 1) & mask;
    }

    set->slots[idx].hash = h;
    set->slots[idx].program_index = (uint32_t)program_index;
    set->slots[idx].gen = gen;
    set->count++;
    return 0;
}

/* --------------------------------------------------------------------------
 * Dynamic, leak-free Histogram (with merge support for multithreading)
 * -------------------------------------------------------------------------- */

typedef enum {
    PCL = 0,
    PSL,
} HistKind;

typedef struct {
    Program *items;
    size_t count;
    size_t capacity;
    size_t counter;
    bool occupied;
} HistBucket;

typedef struct {
    HistBucket *items;
    size_t capacity;
    HistKind kind;
} Histogram;

static bool hist_init(Histogram *hist, size_t initial_cap, HistKind kind)
{
    hist->items = calloc(initial_cap, sizeof(HistBucket));
    if (!hist->items) {
        nob_log(NOB_ERROR, "Failed to allocate histogram");
        return false;
    }
    hist->capacity = initial_cap;
    hist->kind = kind;
    return true;
}

static void hist_free(Histogram *hist)
{
    if (hist->items) {
        for (size_t i = 0; i < hist->capacity; ++i) {
            free(hist->items[i].items);
        }
        free(hist->items);
    }
    hist->items = NULL;
    hist->capacity = 0;
}

static bool hist_ensure_capacity(Histogram *hist, size_t idx)
{
    if (idx < hist->capacity) return true;

    size_t new_cap = hist->capacity ? hist->capacity : 256;
    while (new_cap <= idx) {
        new_cap *= 2;
    }

    HistBucket *new_items = realloc(hist->items, new_cap * sizeof(HistBucket));
    if (!new_items) {
        nob_log(NOB_ERROR, "Failed to grow histogram to %zu buckets", new_cap);
        return false;
    }
    memset(new_items + hist->capacity, 0, (new_cap - hist->capacity) * sizeof(HistBucket));
    hist->items = new_items;
    hist->capacity = new_cap;
    return true;
}

static void hist_add(Histogram *hist, size_t idx, size_t cutoff, const Program *prog)
{
    if (!hist_ensure_capacity(hist, idx)) exit(1);

    HistBucket *bucket = &hist->items[idx];
    bucket->occupied = true;
    bucket->counter++;
    if (idx >= cutoff) {
        Program copy = {0};
        memcpy(copy.tape, prog->tape, MAX_TAPE_SIZE);
        nob_da_append(bucket, copy);
    }
}

static void hist_merge(Histogram *dst, const Histogram *src)
{
    for (size_t i = 0; i < src->capacity; ++i) {
        const HistBucket *sb = &src->items[i];
        if (!sb->occupied) continue;
        if (!hist_ensure_capacity(dst, i)) exit(1);

        HistBucket *db = &dst->items[i];
        db->occupied = true;
        db->counter += sb->counter;
        if (sb->count > 0) {
            nob_da_append_many(db, sb->items, sb->count);
        }
    }
}

static void hist_print(const Histogram *hist)
{
    for (size_t i = 1; i < hist->capacity; ++i) {
        if (hist->items[i].occupied) {
            printf("%zu: %zu\n", i, hist->items[i].counter);
        }
    }
}

/* --------------------------------------------------------------------------
 * BF Virtual Machines: bf6 (classic/clean), bf7, bf8, bf9
 * -------------------------------------------------------------------------- */

static inline uint8_t find_matching_mir(const uint8_t *src, size_t ins_head, uint8_t jump_cache[MAX_TAPE_SIZE], bool *cache_ready)
{
    if (!*cache_ready) {
        memset(jump_cache, 0xFF, MAX_TAPE_SIZE);
        *cache_ready = true;
    }
    uint8_t target = jump_cache[ins_head];
    if (target == 0xFF) {
        size_t pos = ins_head;
        int depth = 1;
        while (depth > 0 && pos > 0) {
            pos--;
            uint8_t op = src[pos];
            if (op == MIL) depth++;
            else if (op == MIR) depth--;
        }
        target = (uint8_t)pos;
        jump_cache[ins_head] = target;
    }
    return target;
}

static inline uint8_t find_matching_mil(const uint8_t *src, size_t ins_head, uint8_t jump_cache[MAX_TAPE_SIZE], bool *cache_ready)
{
    if (!*cache_ready) {
        memset(jump_cache, 0xFF, MAX_TAPE_SIZE);
        *cache_ready = true;
    }
    uint8_t target = jump_cache[ins_head];
    if (target == 0xFF) {
        size_t pos = ins_head;
        int depth = 1;
        while (depth > 0) {
            pos++;
            if (pos >= MAX_TAPE_SIZE) {
                pos = MAX_TAPE_SIZE;
                break;
            }
            uint8_t op = src[pos];
            if (op == MIR) depth++;
            else if (op == MIL) depth--;
        }
        target = (uint8_t)pos;
        jump_cache[ins_head] = target;
    }
    return target;
}

// BF6: Classic dual-tape Brainfuck constructor (blank child tape)
static inline void evaluate_bf6_impl(const Program *restrict source, Program *restrict result, bool clean_vm)
{
    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    size_t ins_head = 0;
    size_t ins_count = 0;

    uint8_t jump_cache[MAX_TAPE_SIZE];
    bool cache_ready = false;

    while (ins_count < MAX_INST_COUNT && ins_head < MAX_TAPE_SIZE) {
        BFInst instruction = (BFInst)src[ins_head];
        switch (instruction) {
            case O:
                ins_head++;
                break;
            case MRL:
                read_head = (read_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MRR:
                read_head = (read_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWL:
                write_head = (write_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWR:
                write_head = (write_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MIL:
                if (src[read_head] != 0) {
                    if (ins_head == 0) return;
                    ins_head = find_matching_mir(src, ins_head, jump_cache, &cache_ready);
                } else {
                    ins_head++;
                }
                break;
            case MIR:
                if (src[read_head] == 0) {
                    if (!clean_vm && ins_head == 0) return;
                    uint8_t target = find_matching_mil(src, ins_head, jump_cache, &cache_ready);
                    if (target >= MAX_TAPE_SIZE) return;
                    ins_head = target;
                } else {
                    ins_head++;
                }
                break;
            case S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                ins_head++;
                break;
            }
            case WP: {
                uint8_t v = src[read_head] + 1;
                dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                ins_head++;
                break;
            }
            case WE:
                dst[write_head] = src[read_head];
                ins_head++;
                break;
            case WM: {
                uint8_t v = src[read_head];
                dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                ins_head++;
                break;
            }
            case BF_INST_COUNT:
            default:
                nob_log(NOB_ERROR, "Impossible instruction %u at %zu", (unsigned)instruction, ins_head);
                exit(1);
        }
        ins_count++;
    }
}

static void evaluate_bf6_classic(const Program *restrict source, Program *restrict result)
{
    evaluate_bf6_impl(source, result, false);
}

static void evaluate_bf6_clean(const Program *restrict source, Program *restrict result)
{
    evaluate_bf6_impl(source, result, true);
}

// BF7: Inertial streaming heads with conditional l/r instruction-direction bounce
static void evaluate_bf7(const Program *restrict source, Program *restrict result)
{
    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;

    for (size_t ins_count = 0; ins_count < BF7_MAX_INST_COUNT; ++ins_count) {
        if (ins_head < 0 || ins_head >= MAX_TAPE_SIZE) break;

        BFInst instruction = (BFInst)src[ins_head];
        switch (instruction) {
            case O:
                break;
            case MRL:
                read_dir = -1;
                break;
            case MRR:
                read_dir = 1;
                break;
            case MWL:
                write_dir = -1;
                break;
            case MWR:
                write_dir = 1;
                break;
            case MIL:
                if (src[read_head] != 0) ins_dir = -1;
                break;
            case MIR:
                if (src[read_head] != 0) ins_dir = 1;
                break;
            case S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case WP:
                write_delta = 1;
                break;
            case WE:
                write_delta = 0;
                break;
            case WM:
                write_delta = -1;
                break;
            case BF_INST_COUNT:
            default:
                nob_log(NOB_ERROR, "Impossible instruction %u at %d", (unsigned)instruction, ins_head);
                exit(1);
        }

        int v = (int)src[read_head] + write_delta;
        if (v < 0) v = BF_INST_COUNT - 1;
        else if (v >= BF_INST_COUNT) v = 0;
        dst[write_head] = (uint8_t)v;

        read_head = (read_head + (size_t)read_dir) & TAPE_MASK;
        write_head = (write_head + (size_t)write_dir) & TAPE_MASK;
        ins_head += ins_dir;
    }
}

// BF8: Self-reflecting constructor (`s` swaps read/write heads AND toggles reading from child tape)
static void evaluate_bf8(const Program *restrict source, Program *restrict result)
{
    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    size_t ins_head = 0;
    size_t ins_count = 0;
    bool read_from_result = false;
    const uint8_t *read_tape = src;

    uint8_t jump_cache[MAX_TAPE_SIZE];
    bool cache_ready = false;

    while (ins_count < MAX_INST_COUNT && ins_head < MAX_TAPE_SIZE) {
        BFInst instruction = (BFInst)src[ins_head];
        switch (instruction) {
            case O:
                ins_head++;
                break;
            case MRL:
                read_head = (read_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MRR:
                read_head = (read_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWL:
                write_head = (write_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWR:
                write_head = (write_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MIL:
                if (read_tape[read_head] != 0) {
                    if (ins_head == 0) return;
                    ins_head = find_matching_mir(src, ins_head, jump_cache, &cache_ready);
                } else {
                    ins_head++;
                }
                break;
            case MIR:
                if (read_tape[read_head] == 0) {
                    uint8_t target = find_matching_mil(src, ins_head, jump_cache, &cache_ready);
                    if (target >= MAX_TAPE_SIZE) return;
                    ins_head = target;
                } else {
                    ins_head++;
                }
                break;
            case S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                read_from_result = !read_from_result;
                read_tape = read_from_result ? dst : src;
                ins_head++;
                break;
            }
            case WP: {
                uint8_t v = read_tape[read_head] + 1;
                dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                ins_head++;
                break;
            }
            case WE:
                dst[write_head] = read_tape[read_head];
                ins_head++;
                break;
            case WM: {
                uint8_t v = read_tape[read_head];
                dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                ins_head++;
                break;
            }
            case BF_INST_COUNT:
            default:
                nob_log(NOB_ERROR, "Impossible instruction %u at %zu", (unsigned)instruction, ins_head);
                exit(1);
        }
        ins_count++;
    }
}

// BF9: Bracketless computed-jump constructor (`r` skips next if zero, `l` jumps to read_head if non-zero)
static void evaluate_bf9(const Program *restrict source, Program *restrict result)
{
    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    size_t ins_head = 0;
    size_t ins_count = 0;

    while (ins_count < MAX_INST_COUNT && ins_head < MAX_TAPE_SIZE) {
        BFInst instruction = (BFInst)src[ins_head];
        switch (instruction) {
            case O:
                ins_head++;
                break;
            case MRL:
                read_head = (read_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MRR:
                read_head = (read_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWL:
                write_head = (write_head - 1) & TAPE_MASK;
                ins_head++;
                break;
            case MWR:
                write_head = (write_head + 1) & TAPE_MASK;
                ins_head++;
                break;
            case MIL:
                if (src[read_head] != 0) {
                    if (read_head == ins_head) return; // exact self-loop no-op
                    ins_head = read_head;
                } else {
                    ins_head++;
                }
                break;
            case MIR:
                ins_head += (src[read_head] == 0) ? 2 : 1;
                break;
            case S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                ins_head++;
                break;
            }
            case WP: {
                uint8_t v = src[read_head] + 1;
                dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                ins_head++;
                break;
            }
            case WE:
                dst[write_head] = src[read_head];
                ins_head++;
                break;
            case WM: {
                uint8_t v = src[read_head];
                dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                ins_head++;
                break;
            }
            case BF_INST_COUNT:
            default:
                nob_log(NOB_ERROR, "Impossible instruction %u at %zu", (unsigned)instruction, ins_head);
                exit(1);
        }
        ins_count++;
    }
}

// Configurable 3-bit ablation cube between bf6 (mask=0) and bf7 (mask=7)
// bit 0: auto-write every tick; bit 1: inertial head stepping; bit 2: conditional l/r bounce
static inline void evaluate_ablate_impl(
    const Program *restrict source,
    Program *restrict result,
    uint32_t feat_mask)
{
    const bool feat_autowrite = (feat_mask & 1u) != 0;
    const bool feat_inertial  = (feat_mask & 2u) != 0;
    const bool feat_bounce    = (feat_mask & 4u) != 0;

    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;

    uint8_t jump_cache[MAX_TAPE_SIZE];
    bool cache_ready = false;

    const size_t step_cap = feat_bounce ? BF7_MAX_INST_COUNT : MAX_INST_COUNT;

    for (size_t ins_count = 0; ins_count < step_cap; ++ins_count) {
        if (ins_head < 0 || ins_head >= MAX_TAPE_SIZE) break;

        BFInst instruction = (BFInst)src[ins_head];
        bool jumped = false;
        switch (instruction) {
            case O:
                break;
            case MRL:
                if (feat_inertial) read_dir = -1;
                else read_head = (read_head - 1) & TAPE_MASK;
                break;
            case MRR:
                if (feat_inertial) read_dir = 1;
                else read_head = (read_head + 1) & TAPE_MASK;
                break;
            case MWL:
                if (feat_inertial) write_dir = -1;
                else write_head = (write_head - 1) & TAPE_MASK;
                break;
            case MWR:
                if (feat_inertial) write_dir = 1;
                else write_head = (write_head + 1) & TAPE_MASK;
                break;
            case MIL:
                if (feat_bounce) {
                    if (src[read_head] != 0) ins_dir = -1;
                } else if (src[read_head] != 0) {
                    if (ins_head == 0) return;
                    ins_head = (int)find_matching_mir(src, (size_t)ins_head, jump_cache, &cache_ready);
                    jumped = true;
                }
                break;
            case MIR:
                if (feat_bounce) {
                    if (src[read_head] != 0) ins_dir = 1;
                } else if (src[read_head] == 0) {
                    uint8_t target = find_matching_mil(src, (size_t)ins_head, jump_cache, &cache_ready);
                    if (target >= MAX_TAPE_SIZE) return;
                    ins_head = (int)target;
                    jumped = true;
                }
                break;
            case S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case WP:
                if (feat_autowrite) {
                    write_delta = 1;
                } else {
                    uint8_t v = src[read_head] + 1;
                    dst[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                }
                break;
            case WE:
                if (feat_autowrite) {
                    write_delta = 0;
                } else {
                    dst[write_head] = src[read_head];
                }
                break;
            case WM:
                if (feat_autowrite) {
                    write_delta = -1;
                } else {
                    uint8_t v = src[read_head];
                    dst[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                }
                break;
            case BF_INST_COUNT:
            default:
                nob_log(NOB_ERROR, "Impossible instruction %u at %d", (unsigned)instruction, ins_head);
                exit(1);
        }

        if (feat_autowrite) {
            int v = (int)src[read_head] + write_delta;
            if (v < 0) v = BF_INST_COUNT - 1;
            else if (v >= BF_INST_COUNT) v = 0;
            dst[write_head] = (uint8_t)v;
        }
        if (feat_inertial) {
            read_head = (read_head + (size_t)read_dir) & TAPE_MASK;
            write_head = (write_head + (size_t)write_dir) & TAPE_MASK;
        }
        if (feat_bounce) {
            ins_head += ins_dir;
        } else if (!jumped) {
            ins_head++;
        }
    }
}

#define DEFINE_ABLATE_FN(M) \
    static void evaluate_ablate_##M(const Program *restrict source, Program *restrict result) \
    { evaluate_ablate_impl(source, result, M##u); }

DEFINE_ABLATE_FN(0)
DEFINE_ABLATE_FN(1)
DEFINE_ABLATE_FN(2)
DEFINE_ABLATE_FN(3)
DEFINE_ABLATE_FN(4)
DEFINE_ABLATE_FN(5)
DEFINE_ABLATE_FN(6)
DEFINE_ABLATE_FN(7)

static EvalFn select_ablate_evaluator(uint32_t mask)
{
    static const EvalFn table[8] = {
        evaluate_ablate_0, evaluate_ablate_1, evaluate_ablate_2, evaluate_ablate_3,
        evaluate_ablate_4, evaluate_ablate_5, evaluate_ablate_6, evaluate_ablate_7,
    };
    return table[mask & 7u];
}

static EvalFn select_evaluator(BFL bfl, bool clean_vm)
{
    switch (bfl) {
        case BFL6: return clean_vm ? evaluate_bf6_clean : evaluate_bf6_classic;
        case BFL7: return evaluate_bf7;
        case BFL8: return evaluate_bf8;
        case BFL9: return evaluate_bf9;
        case BFL1:
        case BFL2:
        case BFL3:
        case BFL4:
        case BFL5:
        case BFL_COUNT:
        default:
            nob_log(NOB_ERROR, "Unsupported VM variant %d", (int)bfl);
            exit(1);
    }
}

/* --------------------------------------------------------------------------
 * File Output (directory creation, buffered trace writing, O(1)-RAM streaming)
 * -------------------------------------------------------------------------- */

static bool ensure_dir_recursive(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return true;

    char buf[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(buf)) return false;
    memcpy(buf, path, len + 1);

    for (size_t i = 1; i < len; ++i) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            if (stat(buf, &st) != 0 && !nob_mkdir_if_not_exists(buf)) return false;
            buf[i] = '/';
        }
    }
    if (stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return nob_mkdir_if_not_exists(buf);
}

static FILE *open_unique_named_trace_file(
    const char *out_dir,
    const char *prefix,
    size_t ex_number,
    size_t cycle_number,
    BFL bf,
    char file_path[512])
{
    char dir_path[384];
    snprintf(dir_path, sizeof(dir_path), "%s/%s_programs", out_dir, bfl_names[bf]);
    if (!ensure_dir_recursive(dir_path)) {
        nob_log(NOB_ERROR, "Could not create directory %s", dir_path);
        return NULL;
    }

    for (int discriminator = 0; discriminator < 1000; ++discriminator) {
        if (prefix && prefix[0] != '\0') {
            if (discriminator == 0) {
                snprintf(file_path, 512, "%s/%s-%zu-%zu.txt", dir_path, prefix, cycle_number, ex_number);
            } else {
                snprintf(file_path, 512, "%s/%s-%zu-%zu_%d.txt",
                         dir_path, prefix, cycle_number, ex_number, discriminator);
            }
        } else {
            if (discriminator == 0) {
                snprintf(file_path, 512, "%s/%zu-%zu.txt", dir_path, cycle_number, ex_number);
            } else {
                snprintf(file_path, 512, "%s/%zu-%zu_%d.txt",
                         dir_path, cycle_number, ex_number, discriminator);
            }
        }

        FILE *test = fopen(file_path, "r");
        if (test == NULL) {
            FILE *file = fopen(file_path, "w");
            if (!file) {
                nob_log(NOB_ERROR, "Could not open file %s for writing", file_path);
            }
            return file;
        }
        fclose(test);
    }

    nob_log(NOB_ERROR, "Could not create unique file name in %s", dir_path);
    return NULL;
}

static FILE *open_unique_trace_file(
    const char *out_dir,
    size_t ex_number,
    size_t cycle_number,
    BFL bf,
    char file_path[512])
{
    return open_unique_named_trace_file(out_dir, NULL, ex_number, cycle_number, bf, file_path);
}

static bool write_tape_line(FILE *file, const uint8_t tape[MAX_TAPE_SIZE])
{
    char line[MAX_TAPE_SIZE + 1];
    for (size_t j = 0; j < MAX_TAPE_SIZE; ++j) {
        line[j] = ins_chars[tape[j] % BF_INST_COUNT];
    }
    line[MAX_TAPE_SIZE] = '\n';
    return fwrite(line, 1, sizeof(line), file) == sizeof(line);
}

static bool write_programs_to_file(
    const char *out_dir,
    const Programs *programs,
    size_t ex_number,
    size_t cycle_number,
    BFL bf)
{
    char file_path[512];
    FILE *file = open_unique_trace_file(out_dir, ex_number, cycle_number, bf, file_path);
    if (!file) return false;

    for (size_t i = 0; i < programs->count; ++i) {
        if (!write_tape_line(file, programs->items[i].tape)) {
            nob_log(NOB_ERROR, "Failed writing to %s", file_path);
            fclose(file);
            return false;
        }
    }

    fclose(file);
    return true;
}

static bool write_trace_streamed(
    const char *out_dir,
    const Program *init_p,
    size_t ex_number,
    size_t cycle_number,
    BFL bf,
    EvalFn eval)
{
    char file_path[512];
    FILE *file = open_unique_trace_file(out_dir, ex_number, cycle_number, bf, file_path);
    if (!file) return false;

    size_t total_steps = (cycle_number > 0) ? (ex_number + 1) : ex_number;

    Program cur = *init_p;
    Program next;
    if (!write_tape_line(file, cur.tape)) {
        nob_log(NOB_ERROR, "Failed writing to %s", file_path);
        fclose(file);
        return false;
    }

    for (size_t step = 0; step < total_steps; ++step) {
        eval(&cur, &next);
        if (!write_tape_line(file, next.tape)) {
            nob_log(NOB_ERROR, "Failed writing to %s", file_path);
            fclose(file);
            return false;
        }
        cur = next;
    }

    fclose(file);
    return true;
}

static bool dump_histo_to_file(
    const char *out_dir,
    const Histogram *hist,
    size_t cutoff,
    size_t min_count,
    BFL bf)
{
    char dir_path[384];
    snprintf(dir_path, sizeof(dir_path), "%s/%s_init_programs", out_dir, bfl_names[bf]);
    if (!ensure_dir_recursive(dir_path)) {
        nob_log(NOB_ERROR, "Could not create directory %s", dir_path);
        return false;
    }

    const char *hist_type = (hist->kind == PCL) ? "cycle" : "seq";

    for (size_t i = cutoff; i < hist->capacity; ++i) {
        const HistBucket *bucket = &hist->items[i];
        if (!bucket->occupied || bucket->counter < min_count) continue;

        char file_path[512];
        snprintf(file_path, sizeof(file_path), "%s/%s-%zu-%zu.txt",
                 dir_path, hist_type, i, bucket->counter);

        FILE *file = fopen(file_path, "w");
        if (file == NULL) {
            nob_log(NOB_ERROR, "Could not open file %s", file_path);
            return false;
        }

        for (size_t k = 0; k < bucket->count; ++k) {
            if (!write_tape_line(file, bucket->items[k].tape)) {
                nob_log(NOB_ERROR, "Failed writing to %s", file_path);
                fclose(file);
                return false;
            }
        }
        fclose(file);
    }
    return true;
}

static bool write_complex_trace(
    const char *out_dir,
    const Programs *programs,
    const Program *init_p,
    size_t score,
    size_t ex_number,
    size_t cycle_number,
    bool used_brent,
    BFL bf,
    EvalFn eval)
{
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "cx-%zu", score);

    char file_path[512];
    FILE *file = open_unique_named_trace_file(out_dir, prefix, ex_number, cycle_number, bf, file_path);
    if (!file) return false;

    if (!used_brent) {
        size_t limit = programs->count;
        if (limit > 8192) limit = 8192;
        for (size_t i = 0; i < limit; ++i) {
            if (!write_tape_line(file, programs->items[i].tape)) {
                fclose(file);
                return false;
            }
        }
    } else {
        size_t total_steps = (cycle_number > 0) ? (ex_number + 1) : ex_number;
        if (total_steps > 4096) total_steps = 4096;
        Program cur = *init_p;
        Program next;
        if (!write_tape_line(file, cur.tape)) {
            fclose(file);
            return false;
        }
        for (size_t step = 0; step < total_steps; ++step) {
            eval(&cur, &next);
            if (!write_tape_line(file, next.tape)) {
                fclose(file);
                return false;
            }
            cur = next;
        }
    }

    fclose(file);
    return true;
}

/* --------------------------------------------------------------------------
 * Compression-Based Class-4 Complexity Scorer (pure-C LZ77 on delta stream)
 * -------------------------------------------------------------------------- */

#define COMPLEX_MAX_WINDOW 512
#define LZ_WINDOW          4096
#define LZ_HASH_SIZE       4096
#define LZ_HASH_MASK       (LZ_HASH_SIZE - 1)
#define LZ_MIN_MATCH       3
#define LZ_MAX_MATCH       258
#define LZ_MAX_CHAIN       8

typedef struct {
    uint8_t raw[COMPLEX_MAX_WINDOW * MAX_TAPE_SIZE];
    uint8_t delta[COMPLEX_MAX_WINDOW * MAX_TAPE_SIZE];
    int32_t head[LZ_HASH_SIZE];
    int32_t prev[COMPLEX_MAX_WINDOW * MAX_TAPE_SIZE];
} ComplexityScratch;

typedef struct {
    size_t score;
    size_t active_cols;
    size_t lz_delta_tokens;
    size_t lz_raw_tokens;
    size_t window_rows;
    double shannon_delta;
} ComplexityMetrics;

static inline uint32_t lz_hash3(const uint8_t *p)
{
    return (((uint32_t)p[0] * 257u) ^ ((uint32_t)p[1] * 65537u) ^ ((uint32_t)p[2] * 16777259u)) & LZ_HASH_MASK;
}

static size_t lz77_count_tokens(
    const uint8_t *buf,
    size_t len,
    int32_t head[LZ_HASH_SIZE],
    int32_t *prev)
{
    memset(head, -1, sizeof(int32_t) * LZ_HASH_SIZE);
    size_t tokens = 0;
    size_t i = 0;

    while (i < len) {
        if (i + LZ_MIN_MATCH > len) {
            tokens++;
            i++;
            continue;
        }

        uint32_t h = lz_hash3(buf + i);
        int32_t cand = head[h];
        size_t best_len = 0;
        size_t max_len = len - i;
        if (max_len > LZ_MAX_MATCH) max_len = LZ_MAX_MATCH;

        int chain = 0;
        while (cand >= 0 && chain < LZ_MAX_CHAIN) {
            size_t dist = i - (size_t)cand;
            if (dist > LZ_WINDOW) break;
            if (buf[cand] == buf[i] && buf[cand + 1] == buf[i + 1] && buf[cand + 2] == buf[i + 2]) {
                size_t mlen = 3;
                while (mlen < max_len && buf[(size_t)cand + mlen] == buf[i + mlen]) {
                    mlen++;
                }
                if (mlen > best_len) {
                    best_len = mlen;
                    if (best_len == max_len) break;
                }
            }
            cand = prev[cand];
            chain++;
        }

        prev[i] = head[h];
        head[h] = (int32_t)i;

        if (best_len >= LZ_MIN_MATCH) {
            tokens++;
            size_t insert_limit = (best_len <= 32) ? best_len : 8;
            for (size_t k = 1; k < insert_limit && (i + k + LZ_MIN_MATCH) <= len; ++k) {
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

static ComplexityMetrics score_complexity(
    ComplexityScratch *sc,
    const Programs *programs,
    const Program *init_p,
    size_t ex_number,
    size_t cycle_number,
    bool used_brent,
    EvalFn eval)
{
    ComplexityMetrics m = {0};

    size_t total_gens = (cycle_number > 0) ? (ex_number + 2) : (ex_number + 1);
    size_t win = (total_gens > COMPLEX_MAX_WINDOW) ? COMPLEX_MAX_WINDOW : total_gens;
    if (win < 18) return m;

    if (!used_brent && programs->count >= win) {
        for (size_t t = 0; t < win; ++t) {
            memcpy(sc->raw + t * MAX_TAPE_SIZE, programs->items[t].tape, MAX_TAPE_SIZE);
        }
    } else {
        Program cur = *init_p;
        Program next;
        memcpy(sc->raw, cur.tape, MAX_TAPE_SIZE);
        for (size_t t = 1; t < win; ++t) {
            eval(&cur, &next);
            memcpy(sc->raw + t * MAX_TAPE_SIZE, next.tape, MAX_TAPE_SIZE);
            cur = next;
        }
    }

    // Skip first 2 startup generations so random seed bytes don't inflate complexity
    size_t rows = win - 2;
    uint16_t col_changes[MAX_TAPE_SIZE] = {0};
    size_t nz_counts[BF_INST_COUNT] = {0};
    size_t total_nz = 0;

    for (size_t r = 0; r < rows; ++r) {
        const uint8_t *prev_row = sc->raw + (r + 1) * MAX_TAPE_SIZE;
        const uint8_t *curr_row = sc->raw + (r + 2) * MAX_TAPE_SIZE;
        uint8_t *drow = sc->delta + r * MAX_TAPE_SIZE;
        for (size_t x = 0; x < MAX_TAPE_SIZE; ++x) {
            uint8_t c = curr_row[x];
            if (c == prev_row[x]) {
                drow[x] = 0;
            } else {
                drow[x] = (uint8_t)(c + 1);
                col_changes[x]++;
                nz_counts[c % BF_INST_COUNT]++;
                total_nz++;
            }
        }
    }

    size_t active_cols = 0;
    for (size_t x = 0; x < MAX_TAPE_SIZE; ++x) {
        if (col_changes[x] >= 2) active_cols++;
    }
    if (active_cols == 0 || total_nz == 0) return m;

    double h_delta = 0.0;
    double d_total_nz = (double)total_nz;
    for (int op = 0; op < BF_INST_COUNT; ++op) {
        if (nz_counts[op] > 0) {
            double p = (double)nz_counts[op] / d_total_nz;
            h_delta -= p * log2(p);
        }
    }

    size_t stream_len = rows * MAX_TAPE_SIZE;
    size_t lz_delta = lz77_count_tokens(sc->delta, stream_len, sc->head, sc->prev);
    size_t lz_raw   = lz77_count_tokens(sc->raw + 2 * MAX_TAPE_SIZE, stream_len, sc->head, sc->prev);

    double tokens_per_row  = (double)lz_delta / (double)rows;
    double col_factor      = (double)active_cols / (double)MAX_TAPE_SIZE;
    double entropy_factor  = h_delta / 3.4594316186372973;
    double duration_factor = (rows >= 128) ? 1.0 : ((double)rows / 128.0);
    double raw_score       = 100.0 * tokens_per_row * col_factor * (0.4 + 0.6 * entropy_factor) * duration_factor;

    m.score           = (size_t)(raw_score + 0.5);
    m.active_cols     = active_cols;
    m.lz_delta_tokens = lz_delta;
    m.lz_raw_tokens   = lz_raw;
    m.window_rows     = rows;
    m.shannon_delta   = h_delta;
    return m;
}

/* --------------------------------------------------------------------------
 * Hybrid TapeSet (fast L1 path) + Brent's O(1)-memory cycle detection
 * -------------------------------------------------------------------------- */

static void programs_reserve_one(Programs *programs)
{
    if (programs->count < programs->capacity) return;
    size_t new_cap = programs->capacity ? programs->capacity * 2 : 64;
    Program *new_items = realloc(programs->items, new_cap * sizeof(Program));
    if (!new_items) {
        nob_log(NOB_ERROR, "Failed to grow programs array to %zu items", new_cap);
        exit(1);
    }
    programs->items = new_items;
    programs->capacity = new_cap;
}

static size_t run_brent_fallback(
    const Program *y0,
    const Program *y_start,
    size_t start_idx,
    bool clean_cycle,
    EvalFn eval,
    size_t *out_ex_number)
{
    size_t max_steps = clean_cycle ? MAX_EX_NUMBER : (MAX_EX_NUMBER - 1);

    Program tortoise = *y_start;
    Program hare = *y_start;
    Program tmp;

    size_t tortoise_idx = start_idx;
    size_t power = 1;
    size_t lam = 1;
    if (tortoise_idx >= max_steps) {
        power = max_steps;
    }

    for (;;) {
        eval(&hare, &tmp);
        hare = tmp;

        if (tape_eq(tortoise.tape, hare.tape)) {
            break;
        }

        if (tortoise_idx >= max_steps && lam >= max_steps) {
            *out_ex_number = MAX_EX_NUMBER;
            return 0;
        }

        if (lam == power && tortoise_idx < max_steps) {
            tortoise = hare;
            tortoise_idx += lam;
            power = (tortoise_idx >= max_steps) ? max_steps : (power * 2);
            lam = 0;
        }
        lam++;
    }

    if (lam > max_steps) {
        *out_ex_number = MAX_EX_NUMBER;
        return 0;
    }

    Program p1 = *y0;
    Program p2 = *y0;
    for (size_t i = 0; i < lam; ++i) {
        eval(&p2, &tmp);
        p2 = tmp;
    }

    size_t mu = 0;
    size_t mu_limit = max_steps - lam;
    while (!tape_eq(p1.tape, p2.tape)) {
        if (mu >= mu_limit) {
            *out_ex_number = MAX_EX_NUMBER;
            return 0;
        }
        eval(&p1, &tmp);
        p1 = tmp;
        eval(&p2, &tmp);
        p2 = tmp;
        mu++;
    }

    *out_ex_number = clean_cycle ? (mu + lam - 1) : (mu + lam);
    return lam;
}

typedef struct {
    size_t cycle_number;
    size_t ex_number;
    bool used_brent;
} RunResult;

static RunResult run_program_until_cycle(
    Programs *programs,
    TapeSet *seen,
    const Program *init_p,
    bool clean_cycle,
    EvalFn eval)
{
    RunResult res = {0};

    programs->count = 0;
    programs_reserve_one(programs);
    programs->items[0] = *init_p;
    programs->count = 1;

    tape_set_reset(seen);
    if (clean_cycle) {
        (void)tape_set_insert(seen, programs, 0);
    }

    size_t hash_limit = (BRENT_THRESHOLD < MAX_EX_NUMBER) ? BRENT_THRESHOLD : MAX_EX_NUMBER;
    size_t ex_number = 0;

    while (ex_number < hash_limit) {
        programs_reserve_one(programs);
        size_t src_idx = programs->count - 1;
        size_t dst_idx = programs->count;
        eval(&programs->items[src_idx], &programs->items[dst_idx]);
        programs->count++;

        size_t cycle_number = tape_set_insert(seen, programs, dst_idx);
        if (cycle_number) {
            res.cycle_number = cycle_number;
            res.ex_number = ex_number;
            res.used_brent = false;
            return res;
        }
        ++ex_number;
    }

    if (ex_number >= MAX_EX_NUMBER) {
        res.cycle_number = 0;
        res.ex_number = MAX_EX_NUMBER;
        res.used_brent = false;
        return res;
    }

    Program y0;
    Program y_start;
    size_t start_idx;
    if (clean_cycle) {
        y0 = programs->items[0];
        y_start = programs->items[programs->count - 1];
        start_idx = ex_number;
    } else {
        if (programs->count < 2) {
            eval(&programs->items[0], &y0);
            y_start = y0;
            start_idx = 0;
        } else {
            y0 = programs->items[1];
            y_start = programs->items[programs->count - 1];
            start_idx = ex_number - 1;
        }
    }

    res.used_brent = true;
    res.cycle_number = run_brent_fallback(&y0, &y_start, start_idx, clean_cycle, eval, &res.ex_number);
    return res;
}

/* --------------------------------------------------------------------------
 * Multithreaded Search Engine (chunk-seeded atomic work stealing)
 * -------------------------------------------------------------------------- */

typedef struct {
    size_t total_search;
    size_t total_chunks;
    uint64_t base_seed;
    size_t prog_len;
    size_t cutoff_cycle_length;
    size_t cutoff_sequence_length;
    BFL bfl;
    const char *out_dir;
    bool clean_cycle;
    bool hunt_complex;
    bool no_dump;
    EvalFn eval;

    _Atomic size_t next_chunk;
    _Atomic size_t completed;
    _Atomic size_t next_progress;
    _Atomic size_t highest_cycle;
    _Atomic size_t highest_exec;
    _Atomic size_t highest_complexity;
    _Atomic size_t cx_candidates;
    pthread_mutex_t record_mu;
} SearchShared;

typedef struct {
    SearchShared *shared;
    Histogram pcls;
    Histogram psls;
    bool ok;
} WorkerCtx;

static void record_if_best(
    SearchShared *shared,
    const Programs *programs,
    const Program *init_p,
    RunResult res,
    const ComplexityMetrics *cx)
{
    size_t hc = atomic_load_explicit(&shared->highest_cycle, memory_order_relaxed);
    size_t he = atomic_load_explicit(&shared->highest_exec, memory_order_relaxed);
    size_t hx = atomic_load_explicit(&shared->highest_complexity, memory_order_relaxed);
    bool maybe_cx = (cx != NULL) && (cx->score > hx);
    if (res.cycle_number <= hc && res.ex_number <= he && !maybe_cx) return;

    pthread_mutex_lock(&shared->record_mu);

    bool new_hc = res.cycle_number > atomic_load_explicit(&shared->highest_cycle, memory_order_relaxed);
    bool new_he = res.ex_number > atomic_load_explicit(&shared->highest_exec, memory_order_relaxed);
    bool new_cx = (cx != NULL) && (cx->score > atomic_load_explicit(&shared->highest_complexity, memory_order_relaxed));

    if (new_hc || new_he) {
        if (!shared->no_dump) {
            if (res.used_brent) {
                write_trace_streamed(shared->out_dir, init_p, res.ex_number, res.cycle_number,
                                     shared->bfl, shared->eval);
            } else {
                write_programs_to_file(shared->out_dir, programs, res.ex_number, res.cycle_number,
                                       shared->bfl);
            }
        }

        if (new_hc) {
            atomic_store_explicit(&shared->highest_cycle, res.cycle_number, memory_order_relaxed);
            if (!shared->no_dump) {
                nob_log(NOB_INFO, "Cycle detected with size: %zu, after %zu program executions",
                        res.cycle_number, res.ex_number + 1);
            }
        }
        if (new_he) {
            atomic_store_explicit(&shared->highest_exec, res.ex_number, memory_order_relaxed);
            if (!shared->no_dump) {
                nob_log(NOB_INFO, "%zu unique program executions, cycle_size: %zu",
                        res.ex_number, res.cycle_number);
            }
        }
    }

    if (new_cx) {
        atomic_store_explicit(&shared->highest_complexity, cx->score, memory_order_relaxed);
        if (!shared->no_dump) {
            write_complex_trace(shared->out_dir, programs, init_p, cx->score,
                                res.ex_number, res.cycle_number, res.used_brent,
                                shared->bfl, shared->eval);
            char dna[MAX_TAPE_SIZE + 1];
            format_tape(init_p->tape, dna);
            nob_log(NOB_INFO,
                    "Class-4 record! score=%zu active_cols=%zu/64 lz_delta=%.2f/row H_delta=%.2f cycle=%zu seq=%zu DNA=%s",
                    cx->score, cx->active_cols,
                    (cx->window_rows > 0) ? ((double)cx->lz_delta_tokens / (double)cx->window_rows) : 0.0,
                    cx->shannon_delta, res.cycle_number, res.ex_number, dna);
        }
    }

    pthread_mutex_unlock(&shared->record_mu);
}

static void *search_worker(void *arg)
{
    WorkerCtx *ctx = (WorkerCtx *)arg;
    SearchShared *shared = ctx->shared;

    TapeSet seen;
    tape_set_init(&seen);

    Programs programs = {0};
    ComplexityScratch *cx_scratch = NULL;
    if (shared->hunt_complex) {
        cx_scratch = calloc(1, sizeof(ComplexityScratch));
        if (!cx_scratch) {
            nob_log(NOB_ERROR, "Failed to allocate complexity scratch buffer");
            tape_set_free(&seen);
            return NULL;
        }
    }

    Rng rng;

    for (;;) {
        size_t chunk_id = atomic_fetch_add_explicit(&shared->next_chunk, 1, memory_order_relaxed);
        if (chunk_id >= shared->total_chunks) break;

        size_t start = chunk_id * WORK_CHUNK_SIZE;
        size_t end = start + WORK_CHUNK_SIZE;
        if (end > shared->total_search) end = shared->total_search;
        size_t chunk_len = end - start;

        rng_seed(&rng, shared->base_seed ^ ((uint64_t)chunk_id * 0x9e3779b97f4a7c15ULL));

        for (size_t i = 0; i < chunk_len; ++i) {
            Program init_p;
            generate_random_program(&rng, &init_p, shared->prog_len);

            RunResult res = run_program_until_cycle(&programs, &seen, &init_p,
                                                    shared->clean_cycle, shared->eval);

            hist_add(&ctx->pcls, res.cycle_number, shared->cutoff_cycle_length, &init_p);
            hist_add(&ctx->psls, res.ex_number, shared->cutoff_sequence_length, &init_p);

            ComplexityMetrics cx = {0};
            const ComplexityMetrics *cx_ptr = NULL;
            if (cx_scratch && (res.ex_number >= 32 || res.cycle_number >= 16)) {
                cx = score_complexity(cx_scratch, &programs, &init_p,
                                      res.ex_number, res.cycle_number, res.used_brent, shared->eval);
                atomic_fetch_add_explicit(&shared->cx_candidates, 1, memory_order_relaxed);
                cx_ptr = &cx;
            }

            record_if_best(shared, &programs, &init_p, res, cx_ptr);
        }

        size_t done = atomic_fetch_add_explicit(&shared->completed, chunk_len, memory_order_relaxed) + chunk_len;
        size_t next_p = atomic_load_explicit(&shared->next_progress, memory_order_relaxed);
        if (done >= next_p && next_p <= shared->total_search) {
            pthread_mutex_lock(&shared->record_mu);
            next_p = atomic_load_explicit(&shared->next_progress, memory_order_relaxed);
            while (done >= next_p && next_p <= shared->total_search) {
                if (shared->hunt_complex) {
                    nob_log(NOB_INFO, "experiments: %zu / %zu (best cycle: %zu, best seq: %zu, best cx: %zu)",
                            done, shared->total_search,
                            atomic_load_explicit(&shared->highest_cycle, memory_order_relaxed),
                            atomic_load_explicit(&shared->highest_exec, memory_order_relaxed),
                            atomic_load_explicit(&shared->highest_complexity, memory_order_relaxed));
                } else {
                    nob_log(NOB_INFO, "experiments: %zu / %zu (best cycle: %zu, best seq: %zu)",
                            done, shared->total_search,
                            atomic_load_explicit(&shared->highest_cycle, memory_order_relaxed),
                            atomic_load_explicit(&shared->highest_exec, memory_order_relaxed));
                }
                next_p += 500000;
                atomic_store_explicit(&shared->next_progress, next_p, memory_order_relaxed);
            }
            pthread_mutex_unlock(&shared->record_mu);
        }
    }

    free(cx_scratch);
    nob_da_free(programs);
    tape_set_free(&seen);
    ctx->ok = true;
    return NULL;
}

/* --------------------------------------------------------------------------
 * CLI parsing & help
 * -------------------------------------------------------------------------- */

static void print_usage(const char *prog)
{
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  --vm <name>     VM variant: bf6 (default), bf7, bf8, bf9\n");
    printf("                    bf6: classic dual-tape Brainfuck constructor\n");
    printf("                    bf7: inertial streaming heads + conditional l/r bounce\n");
    printf("                    bf8: self-reflecting constructor (`s` toggles child-tape reads)\n");
    printf("                    bf9: bracketless computed jumps (`r` skip-if-zero, `l` jump-to-read)\n");
    printf("  -e <N>          Number of random programs to test (default: %d)\n", DO_SEARCH);
    printf("  -hc <N>         Initial record threshold for cycle length (default: 66)\n");
    printf("  -he <N>         Initial record threshold for sequence length (default: 200)\n");
    printf("  -s <N>          Start index (preserved for compatibility, default: 0)\n");
    printf("  -f <file>       Evaluate programs listed in <file> instead of random search\n");
    printf("  -j <N>          Number of worker threads (default: all online CPU cores)\n");
    printf("  -o <dir>        Output directory for <vm>_programs/ & <vm>_init_programs/ (default: .)\n");
    printf("  --seed <u64>    Deterministic RNG seed (default: current time)\n");
    printf("  --len <1..64>   Active random program length in instructions (default: %d)\n", DEFAULT_PROG_LEN);
    printf("  --clean-vm      For bf6: hash init_p at step 0 and allow MIR jump from pos 0\n");
    printf("  --hunt-complex  Score non-odometer Class-4 complexity via LZ77 delta compression\n");
    printf("  -hx <N>         Initial record threshold for Class-4 complexity score (default: 50)\n");
    printf("  --ablate <0..7> 3-bit bf6->bf7 ablation mask (1=autowrite, 2=inertial, 4=bounce)\n");
    printf("  --no-dump       Skip writing histogram & trace files to disk\n");
    printf("  --summary-csv   Print a single machine-readable CSV summary line at end\n");
    printf("  -h, --help      Show this help message\n");
}

static bool parse_vm_name(const char *name, BFL *out)
{
    if (strcmp(name, "bf6") == 0) { *out = BFL6; return true; }
    if (strcmp(name, "bf7") == 0) { *out = BFL7; return true; }
    if (strcmp(name, "bf8") == 0) { *out = BFL8; return true; }
    if (strcmp(name, "bf9") == 0) { *out = BFL9; return true; }
    nob_log(NOB_ERROR, "Unknown VM '%s' (expected bf6, bf7, bf8, or bf9)", name);
    return false;
}

static bool parse_u64(const char *flag, const char *arg, uint64_t *value)
{
    if (!arg || arg[0] == '\0' || arg[0] == '-') {
        nob_log(NOB_ERROR, "Invalid non-negative integer for %s: %s", flag, arg ? arg : "(null)");
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0') {
        nob_log(NOB_ERROR, "Invalid integer for %s: %s", flag, arg);
        return false;
    }
    *value = (uint64_t)parsed;
    return true;
}

static bool flag_size(int *argc, char ***argv, size_t *value)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument is provided for %s", flag);
        return false;
    }
    uint64_t v = 0;
    if (!parse_u64(flag, nob_shift(*argv, *argc), &v)) return false;
    *value = (size_t)v;
    return true;
}

static bool flag_u64(int *argc, char ***argv, uint64_t *value)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument is provided for %s", flag);
        return false;
    }
    return parse_u64(flag, nob_shift(*argv, *argc), value);
}

static bool flag_str(int *argc, char ***argv, const char **value)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument is provided for %s", flag);
        return false;
    }
    *value = nob_shift(*argv, *argc);
    return true;
}

static void init_char_lut(int8_t lut[256])
{
    memset(lut, -1, 256);
    for (int i = 0; i < BF_INST_COUNT; ++i) {
        lut[(unsigned char)ins_chars[i]] = (int8_t)i;
    }
}

static size_t default_thread_count(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (size_t)n : 1;
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);

    size_t do_search = DO_SEARCH;
    size_t highest_cycle_number = 66;
    size_t highest_execution_number = 200;
    size_t highest_complexity = 50;
    size_t cutoff_cycle_length = 30;
    size_t cutoff_sequence_length = 100;
    size_t cutoff_counter = 1;
    BFL bfl = BFL6;
    size_t start_idx = 0;
    size_t prog_len = DEFAULT_PROG_LEN;
    size_t num_threads = default_thread_count();
    uint64_t seed = (uint64_t)time(NULL);
    const char *out_dir = ".";
    const char *file_name = NULL;
    bool clean_vm = false;
    bool hunt_complex = false;
    bool use_ablate = false;
    uint32_t ablate_mask = 0;
    bool no_dump = false;
    bool summary_csv = false;

    while (argc > 0) {
        const char *flag = argv[0];
        if (strcmp(flag, "-h") == 0 || strcmp(flag, "--help") == 0) {
            print_usage(program_name);
            return 0;
        } else if (strcmp(flag, "--vm") == 0) {
            const char *vm_name = NULL;
            if (!flag_str(&argc, &argv, &vm_name)) return 1;
            if (!parse_vm_name(vm_name, &bfl)) return 1;
        } else if (strcmp(flag, "-e") == 0) {
            if (!flag_size(&argc, &argv, &do_search)) return 1;
        } else if (strcmp(flag, "-hc") == 0) {
            if (!flag_size(&argc, &argv, &highest_cycle_number)) return 1;
        } else if (strcmp(flag, "-he") == 0) {
            if (!flag_size(&argc, &argv, &highest_execution_number)) return 1;
        } else if (strcmp(flag, "-s") == 0) {
            if (!flag_size(&argc, &argv, &start_idx)) return 1;
        } else if (strcmp(flag, "-j") == 0) {
            if (!flag_size(&argc, &argv, &num_threads)) return 1;
            if (num_threads == 0) {
                nob_log(NOB_ERROR, "-j must be at least 1");
                return 1;
            }
        } else if (strcmp(flag, "-o") == 0) {
            if (!flag_str(&argc, &argv, &out_dir)) return 1;
        } else if (strcmp(flag, "-f") == 0) {
            if (!flag_str(&argc, &argv, &file_name)) return 1;
        } else if (strcmp(flag, "--seed") == 0) {
            if (!flag_u64(&argc, &argv, &seed)) return 1;
        } else if (strcmp(flag, "--len") == 0) {
            if (!flag_size(&argc, &argv, &prog_len)) return 1;
            if (prog_len == 0 || prog_len > MAX_TAPE_SIZE) {
                nob_log(NOB_ERROR, "--len must be in 1..%d (got %zu)", MAX_TAPE_SIZE, prog_len);
                return 1;
            }
        } else if (strcmp(flag, "--clean-vm") == 0) {
            (void)nob_shift(argv, argc);
            clean_vm = true;
        } else if (strcmp(flag, "--hunt-complex") == 0) {
            (void)nob_shift(argv, argc);
            hunt_complex = true;
        } else if (strcmp(flag, "-hx") == 0) {
            if (!flag_size(&argc, &argv, &highest_complexity)) return 1;
        } else if (strcmp(flag, "--ablate") == 0) {
            size_t m = 0;
            if (!flag_size(&argc, &argv, &m)) return 1;
            if (m > 7) {
                nob_log(NOB_ERROR, "--ablate must be in 0..7 (got %zu)", m);
                return 1;
            }
            use_ablate = true;
            ablate_mask = (uint32_t)m;
        } else if (strcmp(flag, "--no-dump") == 0) {
            (void)nob_shift(argv, argc);
            no_dump = true;
            highest_complexity = 0;
        } else if (strcmp(flag, "--summary-csv") == 0) {
            (void)nob_shift(argv, argc);
            summary_csv = true;
        } else {
            nob_log(NOB_ERROR, "Unknown flag: %s (use --help for usage)", flag);
            return 1;
        }
    }
    (void)start_idx;

    EvalFn eval = use_ablate ? select_ablate_evaluator(ablate_mask) : select_evaluator(bfl, clean_vm);
    bool clean_cycle = use_ablate || (bfl != BFL6) || clean_vm;

    Histogram psls = {0};
    Histogram pcls = {0};
    if (!hist_init(&psls, 256, PSL) || !hist_init(&pcls, 256, PCL)) {
        hist_free(&psls);
        hist_free(&pcls);
        return 1;
    }

    int exit_code = 0;

    if (file_name != NULL) {
        nob_log(NOB_INFO, "Evaluating programs from file %s (vm=%s%s)",
                file_name, bfl_names[bfl], (bfl == BFL6 && clean_vm) ? ", clean-vm" : "");

        FILE *file = fopen(file_name, "r");
        if (file == NULL) {
            nob_log(NOB_ERROR, "Could not open file %s", file_name);
            exit_code = 1;
            goto cleanup;
        }

        TapeSet seen;
        tape_set_init(&seen);
        Programs programs = {0};
        ComplexityScratch *cx_scratch = hunt_complex ? calloc(1, sizeof(ComplexityScratch)) : NULL;

        int8_t char_lut[256];
        init_char_lut(char_lut);

        char line[MAX_TAPE_SIZE * 2];
        char pretty[MAX_TAPE_SIZE + 1];
        while (fgets(line, sizeof(line), file)) {
            Program init_p = {0};
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }

            size_t limit = len < MAX_TAPE_SIZE ? len : MAX_TAPE_SIZE;
            for (size_t i = 0; i < limit; ++i) {
                int8_t op = char_lut[(unsigned char)line[i]];
                if (op >= 0) {
                    init_p.tape[i] = (uint8_t)op;
                }
            }

            format_tape(init_p.tape, pretty);
            nob_log(NOB_INFO, "P:  %s", pretty);

            RunResult res = run_program_until_cycle(&programs, &seen, &init_p, clean_cycle, eval);

            hist_add(&pcls, res.cycle_number, cutoff_cycle_length, &init_p);
            hist_add(&psls, res.ex_number, cutoff_sequence_length, &init_p);

            bool hit_hc = res.cycle_number >= highest_cycle_number;
            bool hit_he = res.ex_number >= highest_execution_number;
            if (hit_hc || hit_he) {
                if (res.used_brent) {
                    write_trace_streamed(out_dir, &init_p, res.ex_number, res.cycle_number, bfl, eval);
                } else {
                    write_programs_to_file(out_dir, &programs, res.ex_number, res.cycle_number, bfl);
                }
                if (hit_hc) {
                    nob_log(NOB_INFO, "Cycle detected with size: %zu, after %zu program executions",
                            res.cycle_number, res.ex_number + 1);
                    highest_cycle_number = res.cycle_number;
                }
                if (hit_he) {
                    nob_log(NOB_INFO, "%zu unique program executions, cycle_size: %zu",
                            res.ex_number, res.cycle_number);
                    highest_execution_number = res.ex_number;
                }
            }

            if (cx_scratch && (res.ex_number >= 32 || res.cycle_number >= 16)) {
                ComplexityMetrics cx = score_complexity(cx_scratch, &programs, &init_p,
                                                        res.ex_number, res.cycle_number, res.used_brent, eval);
                nob_log(NOB_INFO, "Class-4 score=%zu active_cols=%zu/64 lz_delta=%.2f/row H_delta=%.2f",
                        cx.score, cx.active_cols,
                        (cx.window_rows > 0) ? ((double)cx.lz_delta_tokens / (double)cx.window_rows) : 0.0,
                        cx.shannon_delta);
                if (cx.score >= highest_complexity) {
                    write_complex_trace(out_dir, &programs, &init_p, cx.score,
                                        res.ex_number, res.cycle_number, res.used_brent, bfl, eval);
                    highest_complexity = cx.score;
                }
            }
        }

        fclose(file);
        free(cx_scratch);
        nob_da_free(programs);
        tape_set_free(&seen);
    } else if (do_search > 0) {
        size_t total_chunks = (do_search + WORK_CHUNK_SIZE - 1) / WORK_CHUNK_SIZE;
        if (num_threads > total_chunks) num_threads = total_chunks;

        nob_log(NOB_INFO, "Starting Experiment: vm=%s, %zu programs, %zu thread(s), seed=%llu, len=%zu%s%s",
                bfl_names[bfl], do_search, num_threads, (unsigned long long)seed, prog_len,
                (bfl == BFL6 && clean_vm) ? ", clean-vm" : "",
                hunt_complex ? ", hunt-complex" : "");

        SearchShared shared = {
            .total_search = do_search,
            .total_chunks = total_chunks,
            .base_seed = seed,
            .prog_len = prog_len,
            .cutoff_cycle_length = cutoff_cycle_length,
            .cutoff_sequence_length = cutoff_sequence_length,
            .bfl = bfl,
            .out_dir = out_dir,
            .clean_cycle = clean_cycle,
            .hunt_complex = hunt_complex,
            .no_dump = no_dump,
            .eval = eval,
        };
        atomic_init(&shared.next_chunk, 0);
        atomic_init(&shared.completed, 0);
        atomic_init(&shared.next_progress, 500000);
        atomic_init(&shared.highest_cycle, highest_cycle_number);
        atomic_init(&shared.highest_exec, highest_execution_number);
        atomic_init(&shared.highest_complexity, highest_complexity);
        atomic_init(&shared.cx_candidates, 0);
        pthread_mutex_init(&shared.record_mu, NULL);

        WorkerCtx *workers = calloc(num_threads, sizeof(WorkerCtx));
        pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
        if (!workers || !threads) {
            nob_log(NOB_ERROR, "Failed to allocate worker state");
            free(workers);
            free(threads);
            pthread_mutex_destroy(&shared.record_mu);
            exit_code = 1;
            goto cleanup;
        }

        for (size_t i = 0; i < num_threads; ++i) {
            workers[i].shared = &shared;
            if (!hist_init(&workers[i].pcls, 256, PCL) || !hist_init(&workers[i].psls, 256, PSL)) {
                exit_code = 1;
                for (size_t j = 0; j <= i; ++j) {
                    hist_free(&workers[j].pcls);
                    hist_free(&workers[j].psls);
                }
                free(workers);
                free(threads);
                pthread_mutex_destroy(&shared.record_mu);
                goto cleanup;
            }
        }

        if (num_threads == 1) {
            search_worker(&workers[0]);
        } else {
            size_t spawned = 0;
            for (size_t i = 0; i < num_threads; ++i) {
                if (pthread_create(&threads[i], NULL, search_worker, &workers[i]) != 0) {
                    nob_log(NOB_ERROR, "Failed to create worker thread %zu", i);
                    exit_code = 1;
                    break;
                }
                spawned++;
            }
            for (size_t i = 0; i < spawned; ++i) {
                pthread_join(threads[i], NULL);
            }
        }

        for (size_t i = 0; i < num_threads; ++i) {
            hist_merge(&pcls, &workers[i].pcls);
            hist_merge(&psls, &workers[i].psls);
            hist_free(&workers[i].pcls);
            hist_free(&workers[i].psls);
        }

        if (hunt_complex && !summary_csv) {
            nob_log(NOB_INFO, "Class-4 summary: scored %zu candidates, peak complexity score=%zu",
                    atomic_load_explicit(&shared.cx_candidates, memory_order_relaxed),
                    atomic_load_explicit(&shared.highest_complexity, memory_order_relaxed));
        }

        if (summary_csv) {
            size_t cycle_gt1 = 0, cycle_ge30 = 0, max_cycle = 0;
            for (size_t i = 2; i < pcls.capacity; ++i) {
                if (!pcls.items[i].occupied) continue;
                cycle_gt1 += pcls.items[i].counter;
                if (i >= 30) cycle_ge30 += pcls.items[i].counter;
                if (i > max_cycle) max_cycle = i;
            }
            if (max_cycle == 0 && pcls.capacity > 1 && pcls.items[1].occupied) max_cycle = 1;

            size_t seq_ge100 = 0, seq_ge1k = 0, max_seq = 0;
            for (size_t i = 1; i < psls.capacity; ++i) {
                if (!psls.items[i].occupied) continue;
                if (i >= 100) seq_ge100 += psls.items[i].counter;
                if (i >= 1000) seq_ge1k += psls.items[i].counter;
                if (i > max_seq) max_seq = i;
            }
            size_t cx_cands = atomic_load_explicit(&shared.cx_candidates, memory_order_relaxed);
            size_t peak_cx = hunt_complex ? atomic_load_explicit(&shared.highest_complexity, memory_order_relaxed) : 0;
            printf("CSV,%s,%d,%zu,%zu,%llu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu\n",
                   use_ablate ? "ablate" : bfl_names[bfl],
                   use_ablate ? (int)ablate_mask : -1,
                   prog_len, do_search, (unsigned long long)seed,
                   cycle_gt1, cycle_ge30, max_cycle,
                   seq_ge100, seq_ge1k, max_seq,
                   cx_cands, peak_cx);
            fflush(stdout);
        }

        free(workers);
        free(threads);
        pthread_mutex_destroy(&shared.record_mu);
    }

    if (exit_code == 0 && !no_dump && !summary_csv) {
        nob_log(NOB_INFO, "Cycle length histogram:");
        hist_print(&pcls);
        nob_log(NOB_INFO, "Program execution sequence length histogram");
        hist_print(&psls);
        dump_histo_to_file(out_dir, &pcls, cutoff_cycle_length, cutoff_counter, bfl);
        dump_histo_to_file(out_dir, &psls, cutoff_sequence_length, cutoff_counter, bfl);
    }

cleanup:
    hist_free(&pcls);
    hist_free(&psls);
    return exit_code;
}
