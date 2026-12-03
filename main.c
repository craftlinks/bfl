#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NOB_IMPLEMENTATION
#include "nob.h"

#define MAX_TAPE_SIZE      64
#define TAPE_MASK          (MAX_TAPE_SIZE - 1)
#define MAX_INST_COUNT     25600
#define MAX_EX_NUMBER      2000000
#define DO_SEARCH          10000000
#define RANDOM_PROGRAM_LEN 48

static_assert((MAX_TAPE_SIZE & TAPE_MASK) == 0, "MAX_TAPE_SIZE must be a power of 2");
static_assert(RANDOM_PROGRAM_LEN <= MAX_TAPE_SIZE, "RANDOM_PROGRAM_LEN exceeds MAX_TAPE_SIZE");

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
} BF6;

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
 * Reusable generation-stamped, dynamically-growing hash set for cycle detection
 * -------------------------------------------------------------------------- */

#define TAPE_SET_BASE_CAP         64
#define TAPE_SET_SHRINK_THRESHOLD 4096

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
 * Dynamic, leak-free Histogram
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

static void hist_print(const Histogram *hist)
{
    for (size_t i = 1; i < hist->capacity; ++i) {
        if (hist->items[i].occupied) {
            printf("%zu: %zu\n", i, hist->items[i].counter);
        }
    }
}

/* --------------------------------------------------------------------------
 * File Output
 * -------------------------------------------------------------------------- */

static bool write_programs_to_file(const Programs *programs, size_t ex_number, size_t cycle_number, BFL bf)
{
    char dir_path[64];
    snprintf(dir_path, sizeof(dir_path), "./%s_programs", bfl_names[bf]);
    if (!nob_mkdir_if_not_exists(dir_path)) {
        nob_log(NOB_ERROR, "Could not create directory %s", dir_path);
        return false;
    }

    char file_path[256];
    FILE *file = NULL;
    for (int discriminator = 0; discriminator < 1000; ++discriminator) {
        if (discriminator == 0) {
            snprintf(file_path, sizeof(file_path), "%s/%zu-%zu.txt",
                     dir_path, cycle_number, ex_number);
        } else {
            snprintf(file_path, sizeof(file_path), "%s/%zu-%zu_%d.txt",
                     dir_path, cycle_number, ex_number, discriminator);
        }

        FILE *test = fopen(file_path, "r");
        if (test == NULL) {
            file = fopen(file_path, "w");
            break;
        }
        fclose(test);
    }

    if (file == NULL) {
        nob_log(NOB_ERROR, "Could not create unique file name or open file %s", file_path);
        return false;
    }

    char line[MAX_TAPE_SIZE + 1];
    line[MAX_TAPE_SIZE] = '\n';
    for (size_t i = 0; i < programs->count; ++i) {
        const uint8_t *tape = programs->items[i].tape;
        for (size_t j = 0; j < MAX_TAPE_SIZE; ++j) {
            line[j] = ins_chars[tape[j] % BF_INST_COUNT];
        }
        if (fwrite(line, 1, sizeof(line), file) != sizeof(line)) {
            nob_log(NOB_ERROR, "Failed writing to %s", file_path);
            fclose(file);
            return false;
        }
    }

    fclose(file);
    return true;
}

static bool dump_histo_to_file(const Histogram *hist, size_t cutoff, size_t min_count, BFL bf)
{
    char dir_path[64];
    snprintf(dir_path, sizeof(dir_path), "./%s_init_programs", bfl_names[bf]);
    if (!nob_mkdir_if_not_exists(dir_path)) {
        nob_log(NOB_ERROR, "Could not create directory %s", dir_path);
        return false;
    }

    const char *hist_type = (hist->kind == PCL) ? "cycle" : "seq";
    char line[MAX_TAPE_SIZE + 1];
    line[MAX_TAPE_SIZE] = '\n';

    for (size_t i = cutoff; i < hist->capacity; ++i) {
        const HistBucket *bucket = &hist->items[i];
        if (!bucket->occupied || bucket->counter < min_count) continue;

        char file_path[256];
        snprintf(file_path, sizeof(file_path), "%s/%s-%zu-%zu.txt",
                 dir_path, hist_type, i, bucket->counter);

        FILE *file = fopen(file_path, "w");
        if (file == NULL) {
            nob_log(NOB_ERROR, "Could not open file %s", file_path);
            return false;
        }

        for (size_t k = 0; k < bucket->count; ++k) {
            const uint8_t *tape = bucket->items[k].tape;
            for (size_t j = 0; j < MAX_TAPE_SIZE; ++j) {
                line[j] = ins_chars[tape[j] % BF_INST_COUNT];
            }
            if (fwrite(line, 1, sizeof(line), file) != sizeof(line)) {
                nob_log(NOB_ERROR, "Failed writing to %s", file_path);
                fclose(file);
                return false;
            }
        }
        fclose(file);
    }
    return true;
}

/* --------------------------------------------------------------------------
 * BF6 Virtual Machine (strict feature parity with original evaluator)
 * -------------------------------------------------------------------------- */

static void evaluate_bf6(const Program *restrict source, Program *restrict result)
{
    const uint8_t *restrict src = source->tape;
    uint8_t *restrict dst = result->tape;

    memset(dst, 0, MAX_TAPE_SIZE);
    result->ex_number = source->ex_number + 1;

    size_t read_head = 0;
    size_t write_head = 0;
    size_t ins_head = 0;
    size_t ins_count = 0;

    // Lazy bracket jump target cache: 0xFF = uncomputed, MAX_TAPE_SIZE = halt/OOB
    uint8_t jump_cache[MAX_TAPE_SIZE];
    bool cache_ready = false;

    while (ins_count < MAX_INST_COUNT && ins_head < MAX_TAPE_SIZE) {
        BF6 instruction = (BF6)src[ins_head];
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
                    if (ins_head == 0) {
                        // src and read_head are immutable; spinning at 0 is an infinite no-op
                        return;
                    }
                    if (!cache_ready) {
                        memset(jump_cache, 0xFF, sizeof(jump_cache));
                        cache_ready = true;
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
                    ins_head = target;
                } else {
                    ins_head++;
                }
                break;
            case MIR:
                if (src[read_head] == 0) {
                    if (ins_head == 0) {
                        // Preserves original `ins_head > 0` guard (infinite no-op spin at 0)
                        return;
                    }
                    if (!cache_ready) {
                        memset(jump_cache, 0xFF, sizeof(jump_cache));
                        cache_ready = true;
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

/* --------------------------------------------------------------------------
 * Program buffer helpers & cycle runner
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

static size_t run_program_until_cycle(
    Programs *programs,
    TapeSet *seen,
    const Program *init_p,
    size_t *out_ex_number)
{
    programs->count = 0;
    programs_reserve_one(programs);
    programs->items[0] = *init_p;
    programs->count = 1;

    tape_set_reset(seen);

    size_t ex_number = 0;
    size_t cycle_number = 0;
    while (ex_number < MAX_EX_NUMBER) {
        programs_reserve_one(programs);
        size_t src_idx = programs->count - 1;
        size_t dst_idx = programs->count;
        evaluate_bf6(&programs->items[src_idx], &programs->items[dst_idx]);
        programs->count++;

        cycle_number = tape_set_insert(seen, programs, dst_idx);
        if (cycle_number) break;
        ++ex_number;
    }

    *out_ex_number = ex_number;
    return cycle_number;
}

/* --------------------------------------------------------------------------
 * CLI parsing
 * -------------------------------------------------------------------------- */

static bool flag_size(int *argc, char ***argv, size_t *value)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument is provided for %s", flag);
        return false;
    }
    const char *arg = nob_shift(*argv, *argc);
    if (arg[0] == '\0' || arg[0] == '-') {
        nob_log(NOB_ERROR, "Invalid non-negative integer for %s: %s", flag, arg);
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0') {
        nob_log(NOB_ERROR, "Invalid integer for %s: %s", flag, arg);
        return false;
    }
    *value = (size_t)parsed;
    return true;
}

static void init_char_lut(int8_t lut[256])
{
    memset(lut, -1, 256);
    for (int i = 0; i < BF_INST_COUNT; ++i) {
        lut[(unsigned char)ins_chars[i]] = (int8_t)i;
    }
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);
    (void)program_name;

    size_t do_search = DO_SEARCH;
    size_t highest_cycle_number = 66;
    size_t highest_execution_number = 200;
    size_t cutoff_cycle_length = 30;
    size_t cutoff_sequence_length = 100;
    size_t cutoff_counter = 1;
    BFL bfl = BFL6;
    size_t start_idx = 0;
    const char *file_name = NULL;

    while (argc > 0) {
        const char *flag = argv[0];
        if (strcmp(flag, "-e") == 0) {
            if (!flag_size(&argc, &argv, &do_search)) return 1;
        } else if (strcmp(flag, "-hc") == 0) {
            if (!flag_size(&argc, &argv, &highest_cycle_number)) return 1;
        } else if (strcmp(flag, "-he") == 0) {
            if (!flag_size(&argc, &argv, &highest_execution_number)) return 1;
        } else if (strcmp(flag, "-s") == 0) {
            if (!flag_size(&argc, &argv, &start_idx)) return 1;
        } else if (strcmp(flag, "-f") == 0) {
            const char *f_flag = nob_shift(argv, argc);
            if (argc <= 0) {
                nob_log(NOB_ERROR, "No argument is provided for %s", f_flag);
                return 1;
            }
            file_name = nob_shift(argv, argc);
        } else {
            break;
        }
    }
    (void)start_idx;

    Histogram psls = {0};
    Histogram pcls = {0};
    if (!hist_init(&psls, 256, PSL) || !hist_init(&pcls, 256, PCL)) {
        hist_free(&psls);
        hist_free(&pcls);
        return 1;
    }

    TapeSet seen;
    tape_set_init(&seen);

    Programs programs = {0};
    int exit_code = 0;

    if (file_name != NULL) {
        nob_log(NOB_INFO, "Evaluating programs from file %s", file_name);

        FILE *file = fopen(file_name, "r");
        if (file == NULL) {
            nob_log(NOB_ERROR, "Could not open file %s", file_name);
            exit_code = 1;
            goto cleanup;
        }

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

            size_t ex_number = 0;
            size_t cycle_number = run_program_until_cycle(&programs, &seen, &init_p, &ex_number);

            hist_add(&pcls, cycle_number, cutoff_cycle_length, &init_p);
            hist_add(&psls, ex_number, cutoff_sequence_length, &init_p);

            if (cycle_number >= highest_cycle_number) {
                write_programs_to_file(&programs, ex_number, cycle_number, bfl);
                nob_log(NOB_INFO, "Cycle detected with size: %zu, after %zu program executions",
                        cycle_number, programs.items[programs.count - 1].ex_number);
                highest_cycle_number = cycle_number;
            }
            if (ex_number >= highest_execution_number) {
                write_programs_to_file(&programs, ex_number, cycle_number, bfl);
                nob_log(NOB_INFO, "%zu unique program executions, cycle_size: %zu",
                        ex_number, cycle_number);
                highest_execution_number = ex_number;
            }
        }

        fclose(file);
    } else {
        Rng rng;
        rng_seed(&rng, (uint64_t)time(NULL));
        size_t total_search = do_search;

        nob_log(NOB_INFO, "Starting Experiment...");

        while (do_search > 0) {
            if (do_search % 500000 == 0) {
                nob_log(NOB_INFO, "Cycle length histogram:");
                hist_print(&pcls);
                nob_log(NOB_INFO, "Program execution sequence length histogram");
                hist_print(&psls);
                nob_log(NOB_INFO, "experiments: %zu", total_search - do_search);
            }

            Program init_p;
            generate_random_program(&rng, &init_p, RANDOM_PROGRAM_LEN);

            size_t ex_number = 0;
            size_t cycle_number = run_program_until_cycle(&programs, &seen, &init_p, &ex_number);

            hist_add(&pcls, cycle_number, cutoff_cycle_length, &init_p);
            hist_add(&psls, ex_number, cutoff_sequence_length, &init_p);

            if (cycle_number > highest_cycle_number) {
                write_programs_to_file(&programs, ex_number, cycle_number, bfl);
                nob_log(NOB_INFO, "Cycle detected with size: %zu, after %zu program executions",
                        cycle_number, programs.items[programs.count - 1].ex_number);
                highest_cycle_number = cycle_number;
            }
            if (ex_number > highest_execution_number) {
                write_programs_to_file(&programs, ex_number, cycle_number, bfl);
                nob_log(NOB_INFO, "%zu unique program executions, cycle_size: %zu",
                        ex_number, cycle_number);
                highest_execution_number = ex_number;
            }

            if (programs.capacity > 4096) {
                free(programs.items);
                programs.items = NULL;
                programs.count = 0;
                programs.capacity = 0;
            }

            --do_search;
        }
    }

    nob_log(NOB_INFO, "Cycle length histogram:");
    hist_print(&pcls);
    nob_log(NOB_INFO, "Program execution sequence length histogram");
    hist_print(&psls);
    dump_histo_to_file(&pcls, cutoff_cycle_length, cutoff_counter, bfl);
    dump_histo_to_file(&psls, cutoff_sequence_length, cutoff_counter, bfl);

cleanup:
    nob_da_free(programs);
    tape_set_free(&seen);
    hist_free(&pcls);
    hist_free(&psls);
    return exit_code;
}
