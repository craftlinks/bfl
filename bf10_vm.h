#ifndef BF10_VM_H_
#define BF10_VM_H_

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BF10_TAPE_SIZE   64
#define BF10_PAIR_SIZE   (BF10_TAPE_SIZE * 2)
#define BF10_PAIR_MASK   (BF10_PAIR_SIZE - 1)

static_assert((BF10_PAIR_SIZE & BF10_PAIR_MASK) == 0, "BF10_PAIR_SIZE must be a power of 2");

typedef enum {
    BF10_O = 0,
    BF10_MRL,
    BF10_MRR,
    BF10_MWL,
    BF10_MWR,
    BF10_MIL,
    BF10_MIR,
    BF10_S,
    BF10_WP,
    BF10_WE,
    BF10_WM,
    BF10_INST_COUNT
} BF10Inst;

static_assert(BF10_INST_COUNT == 11, "Amount of instructions has changed");

static const char bf10_ins_chars[BF10_INST_COUNT] = {
    [BF10_O]   = 'o',
    [BF10_MRL] = '<',
    [BF10_MRR] = '>',
    [BF10_MWL] = '{',
    [BF10_MWR] = '}',
    [BF10_MIL] = 'l',
    [BF10_MIR] = 'r',
    [BF10_S]   = 's',
    [BF10_WP]  = 'p',
    [BF10_WE]  = 'w',
    [BF10_WM]  = 'm',
};

typedef struct {
    uint8_t r, g, b, a;
} BF10RGBA;

// Exact 11-color palette shared across ppix, bfl_soup, and bfl_soup_view
static const BF10RGBA BF10_PALETTE[BF10_INST_COUNT] = {
    [BF10_O]   = {  0,   0,   0, 255}, // Black
    [BF10_MRL] = {255,   0,   0, 255}, // Red
    [BF10_MRR] = {  0,   0, 255, 255}, // Blue
    [BF10_MWL] = {  0, 180,   0, 255}, // Green
    [BF10_MWR] = {255, 140,   0, 255}, // Orange
    [BF10_MIL] = {147,   0, 211, 255}, // Purple
    [BF10_MIR] = {  0, 206, 209, 255}, // Turquoise
    [BF10_S]   = {255, 105, 180, 255}, // Pink
    [BF10_WP]  = {139,  69,  19, 255}, // Brown
    [BF10_WE]  = {255, 215,   0, 255}, // Yellow
    [BF10_WM]  = {255, 255, 255, 255}, // White
};

typedef struct {
    _Alignas(8) uint8_t bytes[BF10_TAPE_SIZE];
} BF10Tape;

/* --------------------------------------------------------------------------
 * Fast PRNG (xoshiro256** seeded via splitmix64)
 * -------------------------------------------------------------------------- */

typedef struct {
    uint64_t s[4];
} BF10Rng;

static inline uint64_t bf10_splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline void bf10_rng_seed(BF10Rng *rng, uint64_t seed)
{
    for (int i = 0; i < 4; ++i) {
        rng->s[i] = bf10_splitmix64(&seed);
    }
}

static inline uint64_t bf10_rotl64(uint64_t x, int k)
{
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t bf10_rng_next(BF10Rng *rng)
{
    uint64_t result = bf10_rotl64(rng->s[1] * 5, 7) * 9;
    uint64_t t = rng->s[1] << 17;

    rng->s[2] ^= rng->s[0];
    rng->s[3] ^= rng->s[1];
    rng->s[1] ^= rng->s[2];
    rng->s[0] ^= rng->s[3];

    rng->s[2] ^= t;
    rng->s[3] = bf10_rotl64(rng->s[3], 45);

    return result;
}

static inline uint32_t bf10_rng_bound_u32(BF10Rng *rng, uint32_t bound)
{
    return (uint32_t)(((uint64_t)(uint32_t)bf10_rng_next(rng) * bound) >> 32);
}

/* --------------------------------------------------------------------------
 * Tape hashing & formatting
 * -------------------------------------------------------------------------- */

static inline uint64_t bf10_tape_hash(const uint8_t bytes[BF10_TAPE_SIZE])
{
    uint64_t words[BF10_TAPE_SIZE / sizeof(uint64_t)];
    memcpy(words, bytes, BF10_TAPE_SIZE);
    uint64_t h = 0x517cc1b727220a95ULL;
    for (size_t i = 0; i < BF10_TAPE_SIZE / sizeof(uint64_t); ++i) {
        h ^= words[i];
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

// Telomere signature hash (first 4 bytes + last 4 bytes) for lineage coloring
static inline uint64_t bf10_telomere_hash(const uint8_t bytes[BF10_TAPE_SIZE])
{
    uint32_t head = 0, tail = 0;
    memcpy(&head, bytes, 4);
    memcpy(&tail, bytes + BF10_TAPE_SIZE - 4, 4);
    uint64_t x = ((uint64_t)head << 32) | (uint64_t)tail;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline void bf10_format_tape(const uint8_t bytes[BF10_TAPE_SIZE], char out[BF10_TAPE_SIZE + 1])
{
    for (size_t i = 0; i < BF10_TAPE_SIZE; ++i) {
        out[i] = bf10_ins_chars[bytes[i] % BF10_INST_COUNT];
    }
    out[BF10_TAPE_SIZE] = '\0';
}

/* --------------------------------------------------------------------------
 * BF10 In-Place 128-Byte Two-Tape Interaction VM
 * -------------------------------------------------------------------------- */

static inline size_t bf10_run_pair(uint8_t tape[BF10_PAIR_SIZE], size_t max_steps, size_t wstart)
{
    size_t read_head = 0;
    size_t write_head = wstart & BF10_PAIR_MASK;
    int ins_head = 0;
    size_t steps = 0;

    while (steps < max_steps && ins_head >= 0 && ins_head < BF10_PAIR_SIZE) {
        BF10Inst op = (BF10Inst)tape[ins_head];
        switch (op) {
            case BF10_O:
                ins_head++;
                break;
            case BF10_MRL:
                read_head = (read_head - 1) & BF10_PAIR_MASK;
                ins_head++;
                break;
            case BF10_MRR:
                read_head = (read_head + 1) & BF10_PAIR_MASK;
                ins_head++;
                break;
            case BF10_MWL:
                write_head = (write_head - 1) & BF10_PAIR_MASK;
                ins_head++;
                break;
            case BF10_MWR:
                write_head = (write_head + 1) & BF10_PAIR_MASK;
                ins_head++;
                break;
            case BF10_MIL:
                if (tape[read_head] != 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos--;
                        if (pos < 0) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == BF10_MIL) depth++;
                        else if (c == BF10_MIR) depth--;
                    }
                    ins_head = pos + 1;
                } else {
                    ins_head++;
                }
                break;
            case BF10_MIR:
                if (tape[read_head] == 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos++;
                        if (pos >= BF10_PAIR_SIZE) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == BF10_MIR) depth++;
                        else if (c == BF10_MIL) depth--;
                    }
                    ins_head = pos + 1;
                } else {
                    ins_head++;
                }
                break;
            case BF10_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                ins_head++;
                break;
            }
            case BF10_WP: {
                uint8_t v = tape[read_head] + 1;
                tape[write_head] = (v == BF10_INST_COUNT) ? 0 : v;
                ins_head++;
                break;
            }
            case BF10_WE:
                tape[write_head] = tape[read_head];
                ins_head++;
                break;
            case BF10_WM: {
                uint8_t v = tape[read_head];
                tape[write_head] = (v == 0) ? (BF10_INST_COUNT - 1) : (v - 1);
                ins_head++;
                break;
            }
            case BF10_INST_COUNT:
            default:
                return steps + 1;
        }
        steps++;
    }
    return steps;
}

/* --------------------------------------------------------------------------
 * BF7 Inertial Streaming-Head 128-Byte Two-Tape Interaction VM
 * -------------------------------------------------------------------------- */

typedef enum {
    SOUP_VM_BF10 = 0,
    SOUP_VM_BF7,
    SOUP_VM_ABLATE,
} SoupVmKind;

enum {
    BF7_FEAT_AUTOWRITE = 1u << 0,
    BF7_FEAT_INERTIAL  = 1u << 1,
    BF7_FEAT_BOUNCE    = 1u << 2,
};

static inline const char *soup_vm_name(SoupVmKind vm)
{
    if (vm == SOUP_VM_BF7) return "bf7";
    if (vm == SOUP_VM_ABLATE) return "ablate";
    return "bf10";
}

static inline size_t bf7_ablate_soup_eval(
    uint8_t tape[BF10_PAIR_SIZE],
    size_t max_steps,
    size_t wstart,
    uint32_t feat_mask)
{
    const bool feat_autowrite = (feat_mask & BF7_FEAT_AUTOWRITE) != 0;
    const bool feat_inertial  = (feat_mask & BF7_FEAT_INERTIAL) != 0;
    const bool feat_bounce    = (feat_mask & BF7_FEAT_BOUNCE) != 0;

    size_t read_head = 0;
    size_t write_head = wstart & BF10_PAIR_MASK;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;
    size_t steps = 0;

    while (steps < max_steps && ins_head >= 0 && ins_head < BF10_PAIR_SIZE) {
        BF10Inst op = (BF10Inst)tape[ins_head];
        bool jumped = false;
        switch (op) {
            case BF10_O:
                break;
            case BF10_MRL:
                if (feat_inertial) read_dir = -1;
                else read_head = (read_head - 1) & BF10_PAIR_MASK;
                break;
            case BF10_MRR:
                if (feat_inertial) read_dir = 1;
                else read_head = (read_head + 1) & BF10_PAIR_MASK;
                break;
            case BF10_MWL:
                if (feat_inertial) write_dir = -1;
                else write_head = (write_head - 1) & BF10_PAIR_MASK;
                break;
            case BF10_MWR:
                if (feat_inertial) write_dir = 1;
                else write_head = (write_head + 1) & BF10_PAIR_MASK;
                break;
            case BF10_MIL:
                if (feat_bounce) {
                    if (tape[read_head] != 0) ins_dir = -1;
                } else if (tape[read_head] != 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos--;
                        if (pos < 0) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == BF10_MIL) depth++;
                        else if (c == BF10_MIR) depth--;
                    }
                    ins_head = pos + 1;
                    jumped = true;
                }
                break;
            case BF10_MIR:
                if (feat_bounce) {
                    if (tape[read_head] != 0) ins_dir = 1;
                } else if (tape[read_head] == 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos++;
                        if (pos >= BF10_PAIR_SIZE) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == BF10_MIR) depth++;
                        else if (c == BF10_MIL) depth--;
                    }
                    ins_head = pos + 1;
                    jumped = true;
                }
                break;
            case BF10_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case BF10_WP:
                if (feat_autowrite) {
                    write_delta = 1;
                } else {
                    uint8_t v = tape[read_head] + 1;
                    tape[write_head] = (v == BF10_INST_COUNT) ? 0 : v;
                }
                break;
            case BF10_WE:
                if (feat_autowrite) {
                    write_delta = 0;
                } else {
                    tape[write_head] = tape[read_head];
                }
                break;
            case BF10_WM:
                if (feat_autowrite) {
                    write_delta = -1;
                } else {
                    uint8_t v = tape[read_head];
                    tape[write_head] = (v == 0) ? (BF10_INST_COUNT - 1) : (v - 1);
                }
                break;
            case BF10_INST_COUNT:
            default:
                return steps + 1;
        }

        if (feat_autowrite) {
            int v = (int)tape[read_head] + write_delta;
            if (v < 0) v = BF10_INST_COUNT - 1;
            else if (v >= BF10_INST_COUNT) v = 0;
            tape[write_head] = (uint8_t)v;
        }
        if (feat_inertial) {
            read_head = (read_head + (size_t)read_dir) & BF10_PAIR_MASK;
            write_head = (write_head + (size_t)write_dir) & BF10_PAIR_MASK;
        }
        if (feat_bounce) {
            ins_head += ins_dir;
        } else if (!jumped) {
            ins_head++;
        }
        steps++;
    }
    return steps;
}

static inline size_t bf7_soup_eval(uint8_t tape[BF10_PAIR_SIZE], size_t max_steps, size_t wstart)
{
    size_t read_head = 0;
    size_t write_head = wstart & BF10_PAIR_MASK;
    int ins_head = 0;
    int read_dir = 1;
    int write_dir = 1;
    int ins_dir = 1;
    int write_delta = 0;
    size_t steps = 0;

    while (steps < max_steps && ins_head >= 0 && ins_head < BF10_PAIR_SIZE) {
        BF10Inst op = (BF10Inst)tape[ins_head];
        switch (op) {
            case BF10_O:
                break;
            case BF10_MRL:
                read_dir = -1;
                break;
            case BF10_MRR:
                read_dir = 1;
                break;
            case BF10_MWL:
                write_dir = -1;
                break;
            case BF10_MWR:
                write_dir = 1;
                break;
            case BF10_MIL:
                if (tape[read_head] != 0) ins_dir = -1;
                break;
            case BF10_MIR:
                if (tape[read_head] != 0) ins_dir = 1;
                break;
            case BF10_S: {
                size_t tmp = read_head;
                read_head = write_head;
                write_head = tmp;
                break;
            }
            case BF10_WP:
                write_delta = 1;
                break;
            case BF10_WE:
                write_delta = 0;
                break;
            case BF10_WM:
                write_delta = -1;
                break;
            case BF10_INST_COUNT:
            default:
                return steps + 1;
        }

        int v = (int)tape[read_head] + write_delta;
        if (v < 0) v = BF10_INST_COUNT - 1;
        else if (v >= BF10_INST_COUNT) v = 0;
        tape[write_head] = (uint8_t)v;

        read_head = (read_head + (size_t)read_dir) & BF10_PAIR_MASK;
        write_head = (write_head + (size_t)write_dir) & BF10_PAIR_MASK;
        ins_head += ins_dir;
        steps++;
    }
    return steps;
}

static inline size_t bf_soup_run_pair_ex(
    SoupVmKind vm,
    uint32_t ablate_mask,
    uint8_t tape[BF10_PAIR_SIZE],
    size_t max_steps,
    size_t wstart)
{
    if (vm == SOUP_VM_BF7) {
        return bf7_soup_eval(tape, max_steps, wstart);
    }
    if (vm == SOUP_VM_ABLATE) {
        return bf7_ablate_soup_eval(tape, max_steps, wstart, ablate_mask);
    }
    return bf10_run_pair(tape, max_steps, wstart);
}

static inline size_t bf_soup_run_pair(
    SoupVmKind vm,
    uint8_t tape[BF10_PAIR_SIZE],
    size_t max_steps,
    size_t wstart)
{
    return bf_soup_run_pair_ex(vm, 0, tape, max_steps, wstart);
}

#endif // BF10_VM_H_
