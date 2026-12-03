#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NOB_IMPLEMENTATION
#include "nob.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define TAPE_SIZE          64
#define PAIR_SIZE          (TAPE_SIZE * 2)
#define PAIR_MASK          (PAIR_SIZE - 1)
#define DEFAULT_SOUP_SIZE  1024
#define DEFAULT_EPOCHS     20000
#define DEFAULT_MAX_STEPS  8192
#define DEFAULT_MUT_RATE   0.0002
#define DEFAULT_LOG_EVERY  1000
#define TIMELINE_COLS      8

static_assert((PAIR_SIZE & PAIR_MASK) == 0, "PAIR_SIZE must be a power of 2");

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

typedef struct {
    uint8_t r, g, b, a;
} RGBA32;

// Exact 11-color palette from ppix
static const RGBA32 PALETTE[BF_INST_COUNT] = {
    [O]   = {  0,   0,   0, 255}, // Black
    [MRL] = {255,   0,   0, 255}, // Red
    [MRR] = {  0,   0, 255, 255}, // Blue
    [MWL] = {  0, 180,   0, 255}, // Green
    [MWR] = {255, 140,   0, 255}, // Orange
    [MIL] = {147,   0, 211, 255}, // Purple
    [MIR] = {  0, 206, 209, 255}, // Turquoise
    [S]   = {255, 105, 180, 255}, // Pink
    [WP]  = {139,  69,  19, 255}, // Brown
    [WE]  = {255, 215,   0, 255}, // Yellow
    [WM]  = {255, 255, 255, 255}, // White
};

static const RGBA32 GAP_COLOR = { 36,  36,  44, 255};
static const RGBA32 PAD_COLOR = { 18,  18,  22, 255};

typedef struct {
    _Alignas(8) uint8_t bytes[TAPE_SIZE];
} Tape;

/* --------------------------------------------------------------------------
 * Fast PRNG (xoshiro256** seeded via splitmix64)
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

static inline uint32_t rng_bound_u32(Rng *rng, uint32_t bound)
{
    return (uint32_t)(((uint64_t)(uint32_t)rng_next(rng) * bound) >> 32);
}

/* --------------------------------------------------------------------------
 * BF10 Two-Tape In-Place Interaction VM (128-byte shared circular tape)
 * -------------------------------------------------------------------------- */

static size_t run_pair_bf10(uint8_t tape[PAIR_SIZE], size_t max_steps, size_t wstart)
{
    size_t read_head = 0;
    size_t write_head = wstart & PAIR_MASK;
    int ins_head = 0;
    size_t steps = 0;

    while (steps < max_steps && ins_head >= 0 && ins_head < PAIR_SIZE) {
        BFInst op = (BFInst)tape[ins_head];
        switch (op) {
            case O:
                ins_head++;
                break;
            case MRL:
                read_head = (read_head - 1) & PAIR_MASK;
                ins_head++;
                break;
            case MRR:
                read_head = (read_head + 1) & PAIR_MASK;
                ins_head++;
                break;
            case MWL:
                write_head = (write_head - 1) & PAIR_MASK;
                ins_head++;
                break;
            case MWR:
                write_head = (write_head + 1) & PAIR_MASK;
                ins_head++;
                break;
            case MIL:
                if (tape[read_head] != 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos--;
                        if (pos < 0) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == MIL) depth++;
                        else if (c == MIR) depth--;
                    }
                    ins_head = pos + 1;
                } else {
                    ins_head++;
                }
                break;
            case MIR:
                if (tape[read_head] == 0) {
                    int depth = 1;
                    int pos = ins_head;
                    while (depth > 0) {
                        pos++;
                        if (pos >= PAIR_SIZE) return steps + 1;
                        uint8_t c = tape[pos];
                        if (c == MIR) depth++;
                        else if (c == MIL) depth--;
                    }
                    ins_head = pos + 1;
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
                uint8_t v = tape[read_head] + 1;
                tape[write_head] = (v == BF_INST_COUNT) ? 0 : v;
                ins_head++;
                break;
            }
            case WE:
                tape[write_head] = tape[read_head];
                ins_head++;
                break;
            case WM: {
                uint8_t v = tape[read_head];
                tape[write_head] = (v == 0) ? (BF_INST_COUNT - 1) : (v - 1);
                ins_head++;
                break;
            }
            case BF_INST_COUNT:
            default:
                return steps + 1;
        }
        steps++;
    }
    return steps;
}

/* --------------------------------------------------------------------------
 * Persistent pthread worker pool for parallel pair evaluation per epoch
 * -------------------------------------------------------------------------- */

typedef struct {
    Tape *soup;
    size_t *order;
    size_t num_pairs;
    size_t max_steps;
    size_t wstart;
    size_t num_threads;
    bool shutdown;

    pthread_barrier_t start_barrier;
    pthread_barrier_t done_barrier;
    size_t *thread_steps;
} PoolShared;

typedef struct {
    PoolShared *shared;
    size_t tid;
} PoolWorker;

static void execute_pair_range(PoolShared *sh, size_t tid)
{
    size_t start = (sh->num_pairs * tid) / sh->num_threads;
    size_t end   = (sh->num_pairs * (tid + 1)) / sh->num_threads;

    uint8_t buf[PAIR_SIZE];
    size_t total_steps = 0;

    for (size_t p = start; p < end; ++p) {
        size_t a = sh->order[p * 2];
        size_t b = sh->order[p * 2 + 1];
        memcpy(buf, sh->soup[a].bytes, TAPE_SIZE);
        memcpy(buf + TAPE_SIZE, sh->soup[b].bytes, TAPE_SIZE);

        total_steps += run_pair_bf10(buf, sh->max_steps, sh->wstart);

        memcpy(sh->soup[a].bytes, buf, TAPE_SIZE);
        memcpy(sh->soup[b].bytes, buf + TAPE_SIZE, TAPE_SIZE);
    }

    sh->thread_steps[tid] = total_steps;
}

static void *pool_worker_main(void *arg)
{
    PoolWorker *w = (PoolWorker *)arg;
    PoolShared *sh = w->shared;

    for (;;) {
        pthread_barrier_wait(&sh->start_barrier);
        if (sh->shutdown) break;
        execute_pair_range(sh, w->tid);
        pthread_barrier_wait(&sh->done_barrier);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Telemetry: byte entropy, positional entropy, unique tapes, top species
 * -------------------------------------------------------------------------- */

static inline uint64_t tape_hash(const uint8_t bytes[TAPE_SIZE])
{
    uint64_t words[TAPE_SIZE / sizeof(uint64_t)];
    memcpy(words, bytes, TAPE_SIZE);
    uint64_t h = 0x517cc1b727220a95ULL;
    for (size_t i = 0; i < TAPE_SIZE / sizeof(uint64_t); ++i) {
        h ^= words[i];
        h *= 0x9e3779b97f4a7c15ULL;
        h ^= h >> 32;
    }
    return h;
}

typedef struct {
    size_t index;
    uint64_t hash;
    size_t count;
} SpeciesEntry;

typedef struct {
    double byte_entropy;
    double pos_entropy;
    double non_o_pct;
    size_t unique_tapes;
    size_t top_count;
    size_t top_index;
} SoupStats;

typedef struct {
    const Tape *soup;
} SortCtx;

static const Tape *g_sort_soup = NULL;

static int cmp_tape_order(const void *a, const void *b)
{
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    return memcmp(g_sort_soup[ia].bytes, g_sort_soup[ib].bytes, TAPE_SIZE);
}

static int cmp_species_desc(const void *a, const void *b)
{
    const SpeciesEntry *sa = (const SpeciesEntry *)a;
    const SpeciesEntry *sb = (const SpeciesEntry *)b;
    if (sb->count != sa->count) return (sb->count > sa->count) ? 1 : -1;
    if (sa->hash != sb->hash) return (sa->hash < sb->hash) ? -1 : 1;
    return 0;
}

static SoupStats analyze_soup(
    const Tape *soup,
    size_t n,
    size_t *scratch_idx,
    SpeciesEntry *species_out,
    size_t *species_count_out)
{
    SoupStats st = {0};

    size_t global_counts[BF_INST_COUNT] = {0};
    size_t pos_counts[TAPE_SIZE][BF_INST_COUNT];
    memset(pos_counts, 0, sizeof(pos_counts));

    for (size_t i = 0; i < n; ++i) {
        scratch_idx[i] = i;
        const uint8_t *t = soup[i].bytes;
        for (size_t j = 0; j < TAPE_SIZE; ++j) {
            uint8_t op = t[j];
            global_counts[op]++;
            pos_counts[j][op]++;
        }
    }

    double total_bytes = (double)(n * TAPE_SIZE);
    double h_byte = 0.0;
    for (int op = 0; op < BF_INST_COUNT; ++op) {
        if (global_counts[op] > 0) {
            double p = (double)global_counts[op] / total_bytes;
            h_byte -= p * log2(p);
        }
    }
    st.byte_entropy = h_byte;
    st.non_o_pct = 100.0 * (1.0 - (double)global_counts[O] / total_bytes);

    double h_pos_sum = 0.0;
    double dn = (double)n;
    for (size_t j = 0; j < TAPE_SIZE; ++j) {
        double hj = 0.0;
        for (int op = 0; op < BF_INST_COUNT; ++op) {
            if (pos_counts[j][op] > 0) {
                double p = (double)pos_counts[j][op] / dn;
                hj -= p * log2(p);
            }
        }
        h_pos_sum += hj;
    }
    st.pos_entropy = h_pos_sum / (double)TAPE_SIZE;

    // Group identical tapes by sorting index array
    g_sort_soup = soup;
    qsort(scratch_idx, n, sizeof(size_t), cmp_tape_order);

    size_t unique = 0;
    size_t best_count = 0;
    size_t best_index = 0;
    size_t i = 0;
    while (i < n) {
        size_t rep = scratch_idx[i];
        size_t j = i + 1;
        while (j < n && memcmp(soup[rep].bytes, soup[scratch_idx[j]].bytes, TAPE_SIZE) == 0) {
            j++;
        }
        size_t cnt = j - i;
        if (species_out) {
            species_out[unique] = (SpeciesEntry){
                .index = rep,
                .hash = tape_hash(soup[rep].bytes),
                .count = cnt,
            };
        }
        if (cnt > best_count) {
            best_count = cnt;
            best_index = rep;
        }
        unique++;
        i = j;
    }

    st.unique_tapes = unique;
    st.top_count = best_count;
    st.top_index = best_index;
    if (species_count_out) *species_count_out = unique;
    return st;
}

static void format_tape(const uint8_t bytes[TAPE_SIZE], char out[TAPE_SIZE + 1])
{
    for (size_t i = 0; i < TAPE_SIZE; ++i) {
        out[i] = ins_chars[bytes[i] % BF_INST_COUNT];
    }
    out[TAPE_SIZE] = '\0';
}

/* --------------------------------------------------------------------------
 * PNG Rendering: Evolution Timeline & Final Soup Mosaic
 * -------------------------------------------------------------------------- */

typedef struct {
    Tape cols[TIMELINE_COLS];
} TimelineRow;

typedef struct {
    TimelineRow *items;
    size_t count;
    size_t capacity;
} Timeline;

static void capture_timeline_row(Timeline *tl, const Tape *soup, size_t n, size_t top_index)
{
    TimelineRow row;
    row.cols[0] = soup[top_index];
    for (size_t c = 1; c < TIMELINE_COLS; ++c) {
        size_t idx = ((c - 1) * n) / (TIMELINE_COLS - 1);
        if (idx >= n) idx = n - 1;
        row.cols[c] = soup[idx];
    }
    nob_da_append(tl, row);
}

static bool write_timeline_png(const char *path, const Timeline *tl)
{
    if (tl->count == 0) return true;

    const size_t sx = 2;
    const size_t sy = (tl->count <= 450) ? 2 : 1;
    const size_t gap = 4;
    const size_t col_w = TAPE_SIZE * sx;
    const size_t out_w = TIMELINE_COLS * col_w + (TIMELINE_COLS - 1) * gap;
    const size_t out_h = tl->count * sy;

    RGBA32 *pixels = malloc(out_w * out_h * sizeof(RGBA32));
    if (!pixels) {
        nob_log(NOB_ERROR, "Failed to allocate timeline PNG buffer");
        return false;
    }

    for (size_t i = 0; i < out_w * out_h; ++i) {
        pixels[i] = GAP_COLOR;
    }

    for (size_t r = 0; r < tl->count; ++r) {
        size_t base_y = r * sy;
        for (size_t c = 0; c < TIMELINE_COLS; ++c) {
            size_t base_x = c * (col_w + gap);
            RGBA32 *first_row = pixels + base_y * out_w + base_x;
            const uint8_t *tape = tl->items[r].cols[c].bytes;
            for (size_t x = 0; x < TAPE_SIZE; ++x) {
                RGBA32 col = PALETTE[tape[x] % BF_INST_COUNT];
                first_row[x * 2]     = col;
                first_row[x * 2 + 1] = col;
            }
            for (size_t dy = 1; dy < sy; ++dy) {
                memcpy(pixels + (base_y + dy) * out_w + base_x, first_row, col_w * sizeof(RGBA32));
            }
        }
    }

    int ok = stbi_write_png(path, (int)out_w, (int)out_h, 4, pixels, (int)(out_w * sizeof(RGBA32)));
    free(pixels);
    if (!ok) {
        nob_log(NOB_ERROR, "Failed to write timeline PNG to %s", path);
        return false;
    }
    nob_log(NOB_INFO, "Wrote timeline PNG (%zux%zu, %zu epochs) -> %s", out_w, out_h, tl->count, path);
    return true;
}

// Writes all N tapes grouped by species frequency descending into an 8-column tiled mosaic
static bool write_mosaic_png(const char *path, const Tape *soup, size_t n)
{
    size_t *scratch = malloc(n * sizeof(size_t));
    SpeciesEntry *species = malloc(n * sizeof(SpeciesEntry));
    Tape *sorted = malloc(n * sizeof(Tape));
    if (!scratch || !species || !sorted) {
        free(scratch);
        free(species);
        free(sorted);
        nob_log(NOB_ERROR, "Failed to allocate mosaic scratch buffers");
        return false;
    }

    size_t num_species = 0;
    (void)analyze_soup(soup, n, scratch, species, &num_species);
    qsort(species, num_species, sizeof(SpeciesEntry), cmp_species_desc);

    size_t pos = 0;
    for (size_t s = 0; s < num_species; ++s) {
        for (size_t k = 0; k < species[s].count && pos < n; ++k) {
            sorted[pos++] = soup[species[s].index];
        }
    }

    const size_t cols = 8;
    const size_t rows = (n + cols - 1) / cols;
    const size_t sx = 2;
    const size_t sy = (rows <= 160) ? 4 : 2;
    const size_t gap = 4;
    const size_t col_w = TAPE_SIZE * sx;
    const size_t out_w = cols * col_w + (cols - 1) * gap;
    const size_t out_h = rows * sy;

    RGBA32 *pixels = malloc(out_w * out_h * sizeof(RGBA32));
    if (!pixels) {
        free(scratch);
        free(species);
        free(sorted);
        nob_log(NOB_ERROR, "Failed to allocate mosaic PNG buffer");
        return false;
    }

    for (size_t i = 0; i < out_w * out_h; ++i) {
        pixels[i] = PAD_COLOR;
    }
    for (size_t c = 0; c + 1 < cols; ++c) {
        size_t gx0 = (c + 1) * col_w + c * gap;
        for (size_t y = 0; y < out_h; ++y) {
            RGBA32 *dst = pixels + y * out_w + gx0;
            for (size_t dx = 0; dx < gap; ++dx) {
                dst[dx] = GAP_COLOR;
            }
        }
    }

    for (size_t i = 0; i < n; ++i) {
        size_t col_idx = i / rows;
        size_t row_idx = i % rows;
        size_t base_x = col_idx * (col_w + gap);
        size_t base_y = row_idx * sy;

        RGBA32 *first_row = pixels + base_y * out_w + base_x;
        const uint8_t *tape = sorted[i].bytes;
        for (size_t x = 0; x < TAPE_SIZE; ++x) {
            RGBA32 col = PALETTE[tape[x] % BF_INST_COUNT];
            first_row[x * 2]     = col;
            first_row[x * 2 + 1] = col;
        }
        for (size_t dy = 1; dy < sy; ++dy) {
            memcpy(pixels + (base_y + dy) * out_w + base_x, first_row, col_w * sizeof(RGBA32));
        }
    }

    int ok = stbi_write_png(path, (int)out_w, (int)out_h, 4, pixels, (int)(out_w * sizeof(RGBA32)));

    free(pixels);
    free(scratch);
    free(species);
    free(sorted);

    if (!ok) {
        nob_log(NOB_ERROR, "Failed to write mosaic PNG to %s", path);
        return false;
    }
    nob_log(NOB_INFO, "Wrote final soup mosaic PNG (%zux%zu, %zu tapes, %zu species) -> %s",
            out_w, out_h, n, num_species, path);
    return true;
}

/* --------------------------------------------------------------------------
 * CLI parsing
 * -------------------------------------------------------------------------- */

static void print_usage(const char *prog)
{
    printf("Usage: %s [options]\n\n", prog);
    printf("BF10 Two-Tape Symbiogenesis Primordial Soup\n\n");
    printf("Options:\n");
    printf("  -n <N>                  Soup size in 64-byte tapes (even, default: %d)\n", DEFAULT_SOUP_SIZE);
    printf("  -e <epochs>             Number of interaction epochs (default: %d)\n", DEFAULT_EPOCHS);
    printf("  --max-steps <N>         Max steps per paired interaction (default: %d)\n", DEFAULT_MAX_STEPS);
    printf("  --wstart <0|64>         Initial write_head position in 128-byte pair (default: 0)\n");
    printf("  --mut <rate>            Per-byte mutation rate per epoch (default: %.4f)\n", DEFAULT_MUT_RATE);
    printf("  --seed <u64>            Deterministic RNG seed (default: current time)\n");
    printf("  -j <N>                  Worker thread count (default: min(cores, 8))\n");
    printf("  --log-every <N>         Log telemetry every N epochs (default: %d)\n", DEFAULT_LOG_EVERY);
    printf("  --timeline-out <path>   Write evolution timeline PNG to <path>\n");
    printf("  --mosaic-out <path>     Write final species-sorted soup mosaic PNG to <path>\n");
    printf("  -h, --help              Show this help message\n");
}

static bool parse_u64(const char *flag, const char *arg, uint64_t *value)
{
    if (!arg || arg[0] == '\0' || arg[0] == '-') {
        nob_log(NOB_ERROR, "Invalid non-negative integer for %s: %s", flag, arg ? arg : "(null)");
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0') {
        nob_log(NOB_ERROR, "Invalid integer for %s: %s", flag, arg);
        return false;
    }
    *value = (uint64_t)v;
    return true;
}

static bool flag_size(int *argc, char ***argv, size_t *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument for %s", flag);
        return false;
    }
    uint64_t v = 0;
    if (!parse_u64(flag, nob_shift(*argv, *argc), &v)) return false;
    *out = (size_t)v;
    return true;
}

static bool flag_u64(int *argc, char ***argv, uint64_t *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument for %s", flag);
        return false;
    }
    return parse_u64(flag, nob_shift(*argv, *argc), out);
}

static bool flag_double(int *argc, char ***argv, double *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument for %s", flag);
        return false;
    }
    const char *arg = nob_shift(*argv, *argc);
    errno = 0;
    char *end = NULL;
    double v = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || v < 0.0 || v > 1.0) {
        nob_log(NOB_ERROR, "Invalid probability in [0, 1] for %s: %s", flag, arg);
        return false;
    }
    *out = v;
    return true;
}

static bool flag_str(int *argc, char ***argv, const char **out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument for %s", flag);
        return false;
    }
    *out = nob_shift(*argv, *argc);
    return true;
}

static size_t default_soup_threads(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 1) return 1;
    return (n > 8) ? 8 : (size_t)n;
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);

    size_t soup_size = DEFAULT_SOUP_SIZE;
    size_t epochs = DEFAULT_EPOCHS;
    size_t max_steps = DEFAULT_MAX_STEPS;
    size_t wstart = 0;
    size_t num_threads = default_soup_threads();
    size_t log_every = DEFAULT_LOG_EVERY;
    double mut_rate = DEFAULT_MUT_RATE;
    uint64_t seed = (uint64_t)time(NULL);
    const char *timeline_out = NULL;
    const char *mosaic_out = NULL;

    while (argc > 0) {
        const char *flag = argv[0];
        if (strcmp(flag, "-h") == 0 || strcmp(flag, "--help") == 0) {
            print_usage(program_name);
            return 0;
        } else if (strcmp(flag, "-n") == 0) {
            if (!flag_size(&argc, &argv, &soup_size)) return 1;
        } else if (strcmp(flag, "-e") == 0) {
            if (!flag_size(&argc, &argv, &epochs)) return 1;
        } else if (strcmp(flag, "--max-steps") == 0) {
            if (!flag_size(&argc, &argv, &max_steps)) return 1;
        } else if (strcmp(flag, "--wstart") == 0) {
            if (!flag_size(&argc, &argv, &wstart)) return 1;
        } else if (strcmp(flag, "--mut") == 0) {
            if (!flag_double(&argc, &argv, &mut_rate)) return 1;
        } else if (strcmp(flag, "--seed") == 0) {
            if (!flag_u64(&argc, &argv, &seed)) return 1;
        } else if (strcmp(flag, "-j") == 0) {
            if (!flag_size(&argc, &argv, &num_threads)) return 1;
        } else if (strcmp(flag, "--log-every") == 0) {
            if (!flag_size(&argc, &argv, &log_every)) return 1;
        } else if (strcmp(flag, "--timeline-out") == 0) {
            if (!flag_str(&argc, &argv, &timeline_out)) return 1;
        } else if (strcmp(flag, "--mosaic-out") == 0) {
            if (!flag_str(&argc, &argv, &mosaic_out)) return 1;
        } else {
            nob_log(NOB_ERROR, "Unknown flag: %s (use --help for usage)", flag);
            return 1;
        }
    }

    if (soup_size < 2 || (soup_size & 1) != 0) {
        nob_log(NOB_ERROR, "-n must be an even integer >= 2 (got %zu)", soup_size);
        return 1;
    }
    if (wstart >= PAIR_SIZE) {
        nob_log(NOB_ERROR, "--wstart must be in 0..%d (got %zu)", PAIR_SIZE - 1, wstart);
        return 1;
    }
    if (num_threads == 0) {
        nob_log(NOB_ERROR, "-j must be >= 1");
        return 1;
    }
    size_t num_pairs = soup_size / 2;
    if (num_threads > num_pairs) num_threads = num_pairs;
    if (log_every == 0) log_every = 1;

    Tape *soup = malloc(soup_size * sizeof(Tape));
    size_t *order = malloc(soup_size * sizeof(size_t));
    size_t *scratch_idx = malloc(soup_size * sizeof(size_t));
    size_t *thread_steps = calloc(num_threads, sizeof(size_t));
    if (!soup || !order || !scratch_idx || !thread_steps) {
        nob_log(NOB_ERROR, "Failed to allocate soup memory");
        free(soup);
        free(order);
        free(scratch_idx);
        free(thread_steps);
        return 1;
    }

    Rng rng;
    rng_seed(&rng, seed);

    for (size_t i = 0; i < soup_size; ++i) {
        order[i] = i;
        for (size_t j = 0; j < TAPE_SIZE; ++j) {
            soup[i].bytes[j] = (uint8_t)rng_bound_u32(&rng, BF_INST_COUNT);
        }
    }

    nob_log(NOB_INFO, "BF10 Soup: N=%zu tapes, epochs=%zu, wstart=%zu, max_steps=%zu, mut=%.6f, seed=%llu, threads=%zu",
            soup_size, epochs, wstart, max_steps, mut_rate, (unsigned long long)seed, num_threads);

    // Prepare persistent worker pool if num_threads > 1
    PoolShared shared = {
        .soup = soup,
        .order = order,
        .num_pairs = num_pairs,
        .max_steps = max_steps,
        .wstart = wstart,
        .num_threads = num_threads,
        .shutdown = false,
        .thread_steps = thread_steps,
    };
    pthread_t *threads = NULL;
    PoolWorker *workers = NULL;

    if (num_threads > 1) {
        pthread_barrier_init(&shared.start_barrier, NULL, (unsigned)num_threads);
        pthread_barrier_init(&shared.done_barrier, NULL, (unsigned)num_threads);
        threads = calloc(num_threads - 1, sizeof(pthread_t));
        workers = calloc(num_threads - 1, sizeof(PoolWorker));
        for (size_t t = 1; t < num_threads; ++t) {
            workers[t - 1] = (PoolWorker){ .shared = &shared, .tid = t };
            if (pthread_create(&threads[t - 1], NULL, pool_worker_main, &workers[t - 1]) != 0) {
                nob_log(NOB_ERROR, "Failed to spawn soup worker %zu", t);
                return 1;
            }
        }
    }

    Timeline timeline = {0};
    size_t timeline_every = 1;
    if (timeline_out && epochs > 400) {
        timeline_every = epochs / 400;
        if (timeline_every == 0) timeline_every = 1;
    }

    // Initial epoch 0 telemetry & timeline frame
    SoupStats init_stats = analyze_soup(soup, soup_size, scratch_idx, NULL, NULL);
    char genome[TAPE_SIZE + 1];
    format_tape(soup[init_stats.top_index].bytes, genome);
    printf("epoch %6zu | H_byte=%.3f H_pos=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | steps/pair=%6.1f | %s\n",
           (size_t)0, init_stats.byte_entropy, init_stats.pos_entropy,
           init_stats.unique_tapes, init_stats.top_count,
           100.0 * (double)init_stats.top_count / (double)soup_size,
           init_stats.non_o_pct, 0.0, genome);
    if (timeline_out) {
        capture_timeline_row(&timeline, soup, soup_size, init_stats.top_index);
    }

    size_t total_bytes_soup = soup_size * TAPE_SIZE;
    uint64_t mut_thresh = (mut_rate > 0.0) ? (uint64_t)(mut_rate * 4294967296.0) : 0;

    for (size_t ep = 1; ep <= epochs; ++ep) {
        // Fisher-Yates shuffle indices for random pairing
        for (size_t i = soup_size - 1; i > 0; --i) {
            size_t j = rng_bound_u32(&rng, (uint32_t)(i + 1));
            size_t tmp = order[i];
            order[i] = order[j];
            order[j] = tmp;
        }

        if (num_threads == 1) {
            execute_pair_range(&shared, 0);
        } else {
            pthread_barrier_wait(&shared.start_barrier);
            execute_pair_range(&shared, 0);
            pthread_barrier_wait(&shared.done_barrier);
        }

        // Background point mutations (expected mut_rate * N * 64 mutations per epoch)
        if (mut_thresh > 0) {
            // Fast geometric-like / binomial approx via direct sampling when rate is small
            double expected = mut_rate * (double)total_bytes_soup;
            size_t whole = (size_t)expected;
            double frac = expected - (double)whole;
            size_t num_muts = whole + (((double)(uint32_t)rng_next(&rng) < frac * 4294967296.0) ? 1 : 0);
            for (size_t m = 0; m < num_muts; ++m) {
                size_t byte_pos = rng_bound_u32(&rng, (uint32_t)total_bytes_soup);
                soup[byte_pos / TAPE_SIZE].bytes[byte_pos % TAPE_SIZE] =
                    (uint8_t)rng_bound_u32(&rng, BF_INST_COUNT);
            }
        }

        bool do_log = (ep % log_every == 0) || (ep == epochs);
        bool do_tl  = (timeline_out != NULL) && ((ep % timeline_every == 0) || (ep == epochs));

        if (do_log || do_tl) {
            SoupStats st = analyze_soup(soup, soup_size, scratch_idx, NULL, NULL);
            if (do_tl) {
                capture_timeline_row(&timeline, soup, soup_size, st.top_index);
            }
            if (do_log) {
                size_t epoch_steps = 0;
                for (size_t t = 0; t < num_threads; ++t) epoch_steps += thread_steps[t];
                double mean_steps = (double)epoch_steps / (double)num_pairs;
                format_tape(soup[st.top_index].bytes, genome);
                printf("epoch %6zu | H_byte=%.3f H_pos=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | steps/pair=%6.1f | %s\n",
                       ep, st.byte_entropy, st.pos_entropy,
                       st.unique_tapes, st.top_count,
                       100.0 * (double)st.top_count / (double)soup_size,
                       st.non_o_pct, mean_steps, genome);
                fflush(stdout);
            }
        }
    }

    if (num_threads > 1) {
        shared.shutdown = true;
        pthread_barrier_wait(&shared.start_barrier);
        for (size_t t = 1; t < num_threads; ++t) {
            pthread_join(threads[t - 1], NULL);
        }
        pthread_barrier_destroy(&shared.start_barrier);
        pthread_barrier_destroy(&shared.done_barrier);
        free(threads);
        free(workers);
    }

    int exit_code = 0;
    if (timeline_out && !write_timeline_png(timeline_out, &timeline)) {
        exit_code = 1;
    }
    if (mosaic_out && !write_mosaic_png(mosaic_out, soup, soup_size)) {
        exit_code = 1;
    }

    nob_da_free(timeline);
    free(thread_steps);
    free(scratch_idx);
    free(order);
    free(soup);
    return exit_code;
}
