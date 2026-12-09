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
#include "bf10_vm.h"
#ifdef BFL_HAVE_BROTLI
#include <brotli/encode.h>
#endif

#define DEFAULT_SOUP_SIZE  1024
#define DEFAULT_EPOCHS     20000
#define DEFAULT_MAX_STEPS  8192
#define DEFAULT_MUT_RATE   0.0002
#define DEFAULT_LOG_EVERY  1000
#define TIMELINE_COLS      8

static const BF10RGBA GAP_COLOR = { 36,  36,  44, 255};
static const BF10RGBA PAD_COLOR = { 18,  18,  22, 255};

/* --------------------------------------------------------------------------
 * Persistent pthread worker pool for parallel pair evaluation per epoch
 * -------------------------------------------------------------------------- */

typedef struct {
    size_t a;
    size_t b;
} SoupPair;

typedef struct {
    BF10Tape *soup;
    SoupPair *pairs;
    size_t num_pairs;
    size_t max_steps;
    size_t wstart;
    SoupVmKind vm;
    uint32_t ablate_mask;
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

    uint8_t buf[BF10_PAIR_SIZE];
    size_t total_steps = 0;

    for (size_t p = start; p < end; ++p) {
        size_t a = sh->pairs[p].a;
        size_t b = sh->pairs[p].b;
        memcpy(buf, sh->soup[a].bytes, BF10_TAPE_SIZE);
        memcpy(buf + BF10_TAPE_SIZE, sh->soup[b].bytes, BF10_TAPE_SIZE);

        total_steps += bf_soup_run_pair_ex(sh->vm, sh->ablate_mask, buf, sh->max_steps, sh->wstart);

        memcpy(sh->soup[a].bytes, buf, BF10_TAPE_SIZE);
        memcpy(sh->soup[b].bytes, buf + BF10_TAPE_SIZE, BF10_TAPE_SIZE);
    }

    sh->thread_steps[tid] = total_steps;
}

static size_t build_local_pairs(SoupPair *pairs, size_t grid_w, size_t grid_h, BF10Rng *rng)
{
    uint32_t dir_kind = bf10_rng_bound_u32(rng, 4);
    size_t count = 0;

    if (dir_kind == 0) {
        size_t x_off = bf10_rng_bound_u32(rng, (uint32_t)grid_w);
        size_t pairs_per_row = grid_w / 2;
        for (size_t y = 0; y < grid_h; ++y) {
            size_t row_base = y * grid_w;
            for (size_t k = 0; k < pairs_per_row; ++k) {
                size_t x0 = (x_off + k * 2) % grid_w;
                size_t x1 = (x0 + 1) % grid_w;
                size_t a = row_base + x0;
                size_t b = row_base + x1;
                if (bf10_rng_next(rng) & 1) pairs[count++] = (SoupPair){ a, b };
                else                        pairs[count++] = (SoupPair){ b, a };
            }
        }
    } else if (dir_kind == 1) {
        size_t y_off = bf10_rng_bound_u32(rng, (uint32_t)grid_h);
        size_t pairs_per_col = grid_h / 2;
        for (size_t k = 0; k < pairs_per_col; ++k) {
            size_t y0 = (y_off + k * 2) % grid_h;
            size_t y1 = (y0 + 1) % grid_h;
            size_t row0 = y0 * grid_w;
            size_t row1 = y1 * grid_w;
            for (size_t x = 0; x < grid_w; ++x) {
                size_t a = row0 + x;
                size_t b = row1 + x;
                if (bf10_rng_next(rng) & 1) pairs[count++] = (SoupPair){ a, b };
                else                        pairs[count++] = (SoupPair){ b, a };
            }
        }
    } else {
        size_t dx = (dir_kind == 2) ? 1 : (grid_w - 1);
        size_t y_off = bf10_rng_bound_u32(rng, (uint32_t)grid_h);
        size_t pair_rows = grid_h / 2;
        for (size_t k = 0; k < pair_rows; ++k) {
            size_t y0 = (y_off + k * 2) % grid_h;
            size_t y1 = (y0 + 1) % grid_h;
            size_t row0 = y0 * grid_w;
            size_t row1 = y1 * grid_w;
            for (size_t x = 0; x < grid_w; ++x) {
                size_t x1 = (x + dx) % grid_w;
                size_t a = row0 + x;
                size_t b = row1 + x1;
                if (bf10_rng_next(rng) & 1) pairs[count++] = (SoupPair){ a, b };
                else                        pairs[count++] = (SoupPair){ b, a };
            }
        }
    }
    return count;
}

static size_t build_mixed_pairs(SoupPair *pairs, size_t *order, size_t n, BF10Rng *rng)
{
    for (size_t i = n - 1; i > 0; --i) {
        size_t j = bf10_rng_bound_u32(rng, (uint32_t)(i + 1));
        size_t tmp = order[i];
        order[i] = order[j];
        order[j] = tmp;
    }
    size_t num_pairs = n / 2;
    for (size_t p = 0; p < num_pairs; ++p) {
        pairs[p] = (SoupPair){ order[p * 2], order[p * 2 + 1] };
    }
    return num_pairs;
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

typedef struct {
    size_t index;
    uint64_t hash;
    size_t count;
} SpeciesEntry;

typedef struct {
    double byte_entropy;
    double pos_entropy;
    double high_order_entropy;
    double non_o_pct;
    double l0_shield_pct;
    double l1_shield_pct;
    double l03_shield_pct;
    size_t unique_tapes;
    size_t top_count;
    size_t top_index;
} SoupStats;

static const BF10Tape *g_sort_soup = NULL;

static int cmp_tape_order(const void *a, const void *b)
{
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    return memcmp(g_sort_soup[ia].bytes, g_sort_soup[ib].bytes, BF10_TAPE_SIZE);
}

static int cmp_species_desc(const void *a, const void *b)
{
    const SpeciesEntry *sa = (const SpeciesEntry *)a;
    const SpeciesEntry *sb = (const SpeciesEntry *)b;
    if (sb->count != sa->count) return (sb->count > sa->count) ? 1 : -1;
    if (sa->hash != sb->hash) return (sa->hash < sb->hash) ? -1 : 1;
    return 0;
}

static double compute_brotli_bpb(const BF10Tape *soup, size_t n)
{
#ifdef BFL_HAVE_BROTLI
    size_t raw_len = n * BF10_TAPE_SIZE;
    size_t max_out = BrotliEncoderMaxCompressedSize(raw_len);
    if (max_out == 0) max_out = raw_len + 1024;
    uint8_t *out = malloc(max_out);
    if (!out) return 0.0;
    size_t encoded_size = max_out;
    BROTLI_BOOL ok = BrotliEncoderCompress(
        2, BROTLI_DEFAULT_WINDOW, BROTLI_MODE_GENERIC,
        raw_len, (const uint8_t *)soup, &encoded_size, out);
    free(out);
    if (!ok) return 0.0;
    return (8.0 * (double)encoded_size) / (double)raw_len;
#else
    (void)soup;
    (void)n;
    return 0.0;
#endif
}

static SoupStats analyze_soup(
    const BF10Tape *soup,
    size_t n,
    size_t *scratch_idx,
    SpeciesEntry *species_out,
    size_t *species_count_out)
{
    SoupStats st = {0};

    size_t global_counts[BF10_INST_COUNT] = {0};
    size_t pos_counts[BF10_TAPE_SIZE][BF10_INST_COUNT];
    memset(pos_counts, 0, sizeof(pos_counts));

    size_t l0_cnt = 0;
    size_t l1_cnt = 0;
    size_t l03_cnt = 0;

    for (size_t i = 0; i < n; ++i) {
        scratch_idx[i] = i;
        const uint8_t *t = soup[i].bytes;
        if (t[0] == BF10_MIL) l0_cnt++;
        if (t[1] == BF10_MIL) l1_cnt++;
        if (t[0] == BF10_MIL || t[1] == BF10_MIL || t[2] == BF10_MIL || t[3] == BF10_MIL) l03_cnt++;
        for (size_t j = 0; j < BF10_TAPE_SIZE; ++j) {
            uint8_t op = t[j];
            global_counts[op]++;
            pos_counts[j][op]++;
        }
    }

    double total_bytes = (double)(n * BF10_TAPE_SIZE);
    double h_byte = 0.0;
    for (int op = 0; op < BF10_INST_COUNT; ++op) {
        if (global_counts[op] > 0) {
            double p = (double)global_counts[op] / total_bytes;
            h_byte -= p * log2(p);
        }
    }
    st.byte_entropy = h_byte;
    st.non_o_pct = 100.0 * (1.0 - (double)global_counts[BF10_O] / total_bytes);
    st.l0_shield_pct  = 100.0 * (double)l0_cnt  / (double)n;
    st.l1_shield_pct  = 100.0 * (double)l1_cnt  / (double)n;
    st.l03_shield_pct = 100.0 * (double)l03_cnt / (double)n;

    double h_pos_sum = 0.0;
    double dn = (double)n;
    for (size_t j = 0; j < BF10_TAPE_SIZE; ++j) {
        double hj = 0.0;
        for (int op = 0; op < BF10_INST_COUNT; ++op) {
            if (pos_counts[j][op] > 0) {
                double p = (double)pos_counts[j][op] / dn;
                hj -= p * log2(p);
            }
        }
        h_pos_sum += hj;
    }
    st.pos_entropy = h_pos_sum / (double)BF10_TAPE_SIZE;
    double bpb = compute_brotli_bpb(soup, n);
    st.high_order_entropy = (bpb > 0.0) ? (h_byte - bpb) : (h_byte - st.pos_entropy);

    g_sort_soup = soup;
    qsort(scratch_idx, n, sizeof(size_t), cmp_tape_order);

    size_t unique = 0;
    size_t best_count = 0;
    size_t best_index = 0;
    size_t i = 0;
    while (i < n) {
        size_t rep = scratch_idx[i];
        size_t j = i + 1;
        while (j < n && memcmp(soup[rep].bytes, soup[scratch_idx[j]].bytes, BF10_TAPE_SIZE) == 0) {
            j++;
        }
        size_t cnt = j - i;
        if (species_out) {
            species_out[unique] = (SpeciesEntry){
                .index = rep,
                .hash = bf10_tape_hash(soup[rep].bytes),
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

/* --------------------------------------------------------------------------
 * PNG Rendering: Evolution Timeline & Final Soup Mosaic
 * -------------------------------------------------------------------------- */

typedef struct {
    BF10Tape cols[TIMELINE_COLS];
} TimelineRow;

typedef struct {
    TimelineRow *items;
    size_t count;
    size_t capacity;
} Timeline;

static void capture_timeline_row(Timeline *tl, const BF10Tape *soup, size_t n, size_t top_index)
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
    const size_t col_w = BF10_TAPE_SIZE * sx;
    const size_t out_w = TIMELINE_COLS * col_w + (TIMELINE_COLS - 1) * gap;
    const size_t out_h = tl->count * sy;

    BF10RGBA *pixels = malloc(out_w * out_h * sizeof(BF10RGBA));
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
            BF10RGBA *first_row = pixels + base_y * out_w + base_x;
            const uint8_t *tape = tl->items[r].cols[c].bytes;
            for (size_t x = 0; x < BF10_TAPE_SIZE; ++x) {
                BF10RGBA col = BF10_PALETTE[tape[x] % BF10_INST_COUNT];
                first_row[x * 2]     = col;
                first_row[x * 2 + 1] = col;
            }
            for (size_t dy = 1; dy < sy; ++dy) {
                memcpy(pixels + (base_y + dy) * out_w + base_x, first_row, col_w * sizeof(BF10RGBA));
            }
        }
    }

    int ok = stbi_write_png(path, (int)out_w, (int)out_h, 4, pixels, (int)(out_w * sizeof(BF10RGBA)));
    free(pixels);
    if (!ok) {
        nob_log(NOB_ERROR, "Failed to write timeline PNG to %s", path);
        return false;
    }
    nob_log(NOB_INFO, "Wrote timeline PNG (%zux%zu, %zu epochs) -> %s", out_w, out_h, tl->count, path);
    return true;
}

static bool write_mosaic_png(const char *path, const BF10Tape *soup, size_t n)
{
    size_t *scratch = malloc(n * sizeof(size_t));
    SpeciesEntry *species = malloc(n * sizeof(SpeciesEntry));
    BF10Tape *sorted = malloc(n * sizeof(BF10Tape));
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
    const size_t col_w = BF10_TAPE_SIZE * sx;
    const size_t out_w = cols * col_w + (cols - 1) * gap;
    const size_t out_h = rows * sy;

    BF10RGBA *pixels = malloc(out_w * out_h * sizeof(BF10RGBA));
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
            BF10RGBA *dst = pixels + y * out_w + gx0;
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

        BF10RGBA *first_row = pixels + base_y * out_w + base_x;
        const uint8_t *tape = sorted[i].bytes;
        for (size_t x = 0; x < BF10_TAPE_SIZE; ++x) {
            BF10RGBA col = BF10_PALETTE[tape[x] % BF10_INST_COUNT];
            first_row[x * 2]     = col;
            first_row[x * 2 + 1] = col;
        }
        for (size_t dy = 1; dy < sy; ++dy) {
            memcpy(pixels + (base_y + dy) * out_w + base_x, first_row, col_w * sizeof(BF10RGBA));
        }
    }

    int ok = stbi_write_png(path, (int)out_w, (int)out_h, 4, pixels, (int)(out_w * sizeof(BF10RGBA)));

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
    printf("BFL Two-Tape Symbiogenesis Primordial Soup (bf10 / bf7 / ablate)\n\n");
    printf("Options:\n");
    printf("  --vm <bf10|bf7|ablate>  Interaction VM (default: bf10)\n");
    printf("  --ablate <0..7>         3-bit BF7 feature mask (1=autowrite, 2=inertial, 4=bounce)\n");
    printf("  -n <N>                  Soup size in 64-byte tapes (even, default: %d)\n", DEFAULT_SOUP_SIZE);
    printf("  --grid <W>x<H>          Use 2D toroidal spatial pairing on WxH grid (sets N=W*H)\n");
    printf("  -e <epochs>             Number of interaction epochs (default: %d)\n", DEFAULT_EPOCHS);
    printf("  --max-steps <N>         Max steps per paired interaction (default: %d)\n", DEFAULT_MAX_STEPS);
    printf("  --wstart <0..127>       Initial write_head position in 128-byte pair (default: 0)\n");
    printf("  --mut <rate>            Per-byte mutation rate per epoch (default: %.4f)\n", DEFAULT_MUT_RATE);
    printf("  --seed <u64>            Deterministic RNG seed (default: current time)\n");
    printf("  -j <N>                  Worker thread count (default: min(cores, 8))\n");
    printf("  --log-every <N>         Log telemetry every N epochs (default: %d)\n", DEFAULT_LOG_EVERY);
    printf("  --stop-after-ignite <N> Stop N epochs after H_high >= 1.0 (0 = disabled)\n");
    printf("  --quiet                 Suppress per-epoch logs\n");
    printf("  --summary-csv           Print single CSV summary line at end\n");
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

static bool parse_grid_arg(const char *arg, size_t *out_w, size_t *out_h)
{
    const char *sep = strchr(arg, 'x');
    if (!sep) sep = strchr(arg, 'X');
    if (!sep || sep == arg || sep[1] == '\0') {
        nob_log(NOB_ERROR, "Invalid --grid '%s' (expected WxH, e.g. 32x32)", arg);
        return false;
    }
    char wbuf[32];
    size_t wlen = (size_t)(sep - arg);
    if (wlen >= sizeof(wbuf)) return false;
    memcpy(wbuf, arg, wlen);
    wbuf[wlen] = '\0';
    uint64_t w = 0, h = 0;
    if (!parse_u64("--grid", wbuf, &w) || !parse_u64("--grid", sep + 1, &h)) return false;
    if (w < 2 || h < 2) {
        nob_log(NOB_ERROR, "--grid dimensions must be >= 2 (got %llux%llu)",
                (unsigned long long)w, (unsigned long long)h);
        return false;
    }
    *out_w = (size_t)w;
    *out_h = (size_t)h;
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
    size_t grid_w = 0, grid_h = 0;
    bool spatial_2d = false;
    size_t epochs = DEFAULT_EPOCHS;
    size_t max_steps = DEFAULT_MAX_STEPS;
    size_t wstart = 0;
    SoupVmKind vm = SOUP_VM_BF10;
    uint32_t ablate_mask = 0;
    size_t num_threads = default_soup_threads();
    size_t log_every = DEFAULT_LOG_EVERY;
    size_t stop_after_ignite = 0;
    bool quiet = false;
    bool summary_csv = false;
    double mut_rate = DEFAULT_MUT_RATE;
    uint64_t seed = (uint64_t)time(NULL);
    const char *timeline_out = NULL;
    const char *mosaic_out = NULL;

    while (argc > 0) {
        const char *flag = argv[0];
        if (strcmp(flag, "-h") == 0 || strcmp(flag, "--help") == 0) {
            print_usage(program_name);
            return 0;
        } else if (strcmp(flag, "--vm") == 0) {
            const char *vm_str = NULL;
            if (!flag_str(&argc, &argv, &vm_str)) return 1;
            if (strcmp(vm_str, "bf10") == 0) vm = SOUP_VM_BF10;
            else if (strcmp(vm_str, "bf7") == 0) vm = SOUP_VM_BF7;
            else if (strcmp(vm_str, "ablate") == 0) vm = SOUP_VM_ABLATE;
            else {
                nob_log(NOB_ERROR, "Unknown --vm '%s' (expected bf10, bf7, or ablate)", vm_str);
                return 1;
            }
        } else if (strcmp(flag, "--ablate") == 0) {
            size_t m = 0;
            if (!flag_size(&argc, &argv, &m)) return 1;
            if (m > 7) {
                nob_log(NOB_ERROR, "--ablate must be in 0..7 (got %zu)", m);
                return 1;
            }
            ablate_mask = (uint32_t)m;
            vm = SOUP_VM_ABLATE;
        } else if (strcmp(flag, "--grid") == 0) {
            const char *gstr = NULL;
            if (!flag_str(&argc, &argv, &gstr)) return 1;
            if (!parse_grid_arg(gstr, &grid_w, &grid_h)) return 1;
            spatial_2d = true;
            soup_size = grid_w * grid_h;
        } else if (strcmp(flag, "-n") == 0) {
            if (!flag_size(&argc, &argv, &soup_size)) return 1;
            spatial_2d = false;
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
        } else if (strcmp(flag, "--stop-after-ignite") == 0) {
            if (!flag_size(&argc, &argv, &stop_after_ignite)) return 1;
        } else if (strcmp(flag, "--quiet") == 0) {
            (void)nob_shift(argv, argc);
            quiet = true;
        } else if (strcmp(flag, "--summary-csv") == 0) {
            (void)nob_shift(argv, argc);
            summary_csv = true;
        } else if (strcmp(flag, "--timeline-out") == 0) {
            if (!flag_str(&argc, &argv, &timeline_out)) return 1;
        } else if (strcmp(flag, "--mosaic-out") == 0) {
            if (!flag_str(&argc, &argv, &mosaic_out)) return 1;
        } else {
            nob_log(NOB_ERROR, "Unknown flag: %s (use --help for usage)", flag);
            return 1;
        }
    }

    if (soup_size < 2 || (!spatial_2d && (soup_size & 1) != 0)) {
        nob_log(NOB_ERROR, "-n must be an even integer >= 2 (got %zu)", soup_size);
        return 1;
    }
    if (wstart >= BF10_PAIR_SIZE) {
        nob_log(NOB_ERROR, "--wstart must be in 0..%d (got %zu)", BF10_PAIR_SIZE - 1, wstart);
        return 1;
    }
    if (num_threads == 0) {
        nob_log(NOB_ERROR, "-j must be >= 1");
        return 1;
    }
    size_t max_pairs = soup_size / 2;
    if (num_threads > max_pairs) num_threads = max_pairs;
    if (log_every == 0) log_every = 1;

    BF10Tape *soup = malloc(soup_size * sizeof(BF10Tape));
    size_t *order = malloc(soup_size * sizeof(size_t));
    SoupPair *pairs = malloc(max_pairs * sizeof(SoupPair));
    size_t *scratch_idx = malloc(soup_size * sizeof(size_t));
    size_t *thread_steps = calloc(num_threads, sizeof(size_t));
    if (!soup || !order || !pairs || !scratch_idx || !thread_steps) {
        nob_log(NOB_ERROR, "Failed to allocate soup memory");
        free(soup);
        free(order);
        free(pairs);
        free(scratch_idx);
        free(thread_steps);
        return 1;
    }

    BF10Rng rng;
    bf10_rng_seed(&rng, seed);

    for (size_t i = 0; i < soup_size; ++i) {
        order[i] = i;
        for (size_t j = 0; j < BF10_TAPE_SIZE; ++j) {
            soup[i].bytes[j] = (uint8_t)bf10_rng_bound_u32(&rng, BF10_INST_COUNT);
        }
    }

    if (!quiet) {
        nob_log(NOB_INFO, "BFL Soup [%s%s]: N=%zu (%s), epochs=%zu, wstart=%zu, max_steps=%zu, mut=%.6f, seed=%llu, threads=%zu",
                soup_vm_name(vm), (vm == SOUP_VM_ABLATE) ? "/mask" : "",
                soup_size, spatial_2d ? "2D" : "0D", epochs, wstart, max_steps,
                mut_rate, (unsigned long long)seed, num_threads);
    }

    PoolShared shared = {
        .soup = soup,
        .pairs = pairs,
        .num_pairs = max_pairs,
        .max_steps = max_steps,
        .wstart = wstart,
        .vm = vm,
        .ablate_mask = ablate_mask,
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

    SoupStats last_stats = analyze_soup(soup, soup_size, scratch_idx, NULL, NULL);
    double last_mean_steps = 0.0;
    double min_h_pos = last_stats.pos_entropy;
    double max_h_high = last_stats.high_order_entropy;
    double peak_top_pct = 100.0 * (double)last_stats.top_count / (double)soup_size;
    long long ignite_ep_hhigh = -1;
    long long ignite_ep_hpos = -1;
    long long ignite_ep_steps = -1;
    size_t final_ep = 0;

    char genome[BF10_TAPE_SIZE + 1];
    if (!quiet) {
        bf10_format_tape(soup[last_stats.top_index].bytes, genome);
        printf("epoch %6zu | H_byte=%.3f H_pos=%.3f H_high=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | l0/1=%4.1f/%4.1f%% | steps/pair=%6.1f | %s\n",
               (size_t)0, last_stats.byte_entropy, last_stats.pos_entropy, last_stats.high_order_entropy,
               last_stats.unique_tapes, last_stats.top_count, peak_top_pct,
               last_stats.non_o_pct, last_stats.l0_shield_pct, last_stats.l1_shield_pct, 0.0, genome);
    }
    if (timeline_out) {
        capture_timeline_row(&timeline, soup, soup_size, last_stats.top_index);
    }

    size_t total_bytes_soup = soup_size * BF10_TAPE_SIZE;

    for (size_t ep = 1; ep <= epochs; ++ep) {
        final_ep = ep;
        if (spatial_2d) {
            shared.num_pairs = build_local_pairs(pairs, grid_w, grid_h, &rng);
        } else {
            shared.num_pairs = build_mixed_pairs(pairs, order, soup_size, &rng);
        }

        if (num_threads == 1) {
            execute_pair_range(&shared, 0);
        } else {
            pthread_barrier_wait(&shared.start_barrier);
            execute_pair_range(&shared, 0);
            pthread_barrier_wait(&shared.done_barrier);
        }

        if (mut_rate > 0.0) {
            double expected = mut_rate * (double)total_bytes_soup;
            size_t whole = (size_t)expected;
            double frac = expected - (double)whole;
            size_t num_muts = whole + (((double)(uint32_t)bf10_rng_next(&rng) < frac * 4294967296.0) ? 1 : 0);
            for (size_t m = 0; m < num_muts; ++m) {
                size_t byte_pos = bf10_rng_bound_u32(&rng, (uint32_t)total_bytes_soup);
                soup[byte_pos / BF10_TAPE_SIZE].bytes[byte_pos % BF10_TAPE_SIZE] =
                    (uint8_t)bf10_rng_bound_u32(&rng, BF10_INST_COUNT);
            }
        }

        bool do_log = (ep % log_every == 0) || (ep == epochs);
        bool do_tl  = (timeline_out != NULL) && ((ep % timeline_every == 0) || (ep == epochs));

        if (do_log || do_tl) {
            SoupStats st = analyze_soup(soup, soup_size, scratch_idx, NULL, NULL);
            size_t epoch_steps = 0;
            for (size_t t = 0; t < num_threads; ++t) epoch_steps += thread_steps[t];
            double mean_steps = (shared.num_pairs > 0) ? ((double)epoch_steps / (double)shared.num_pairs) : 0.0;
            double top_pct = 100.0 * (double)st.top_count / (double)soup_size;

            last_stats = st;
            last_mean_steps = mean_steps;
            if (st.pos_entropy < min_h_pos) min_h_pos = st.pos_entropy;
            if (st.high_order_entropy > max_h_high) max_h_high = st.high_order_entropy;
            if (top_pct > peak_top_pct) peak_top_pct = top_pct;
            if (ignite_ep_hhigh < 0 && st.high_order_entropy >= 1.0) ignite_ep_hhigh = (long long)ep;
            if (ignite_ep_hpos < 0 && st.pos_entropy <= 2.5) ignite_ep_hpos = (long long)ep;
            if (ignite_ep_steps < 0 && mean_steps >= 4000.0) ignite_ep_steps = (long long)ep;

            if (do_tl) {
                capture_timeline_row(&timeline, soup, soup_size, st.top_index);
            }
            if (do_log && !quiet) {
                bf10_format_tape(soup[st.top_index].bytes, genome);
                printf("epoch %6zu | H_byte=%.3f H_pos=%.3f H_high=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | l0/1=%4.1f/%4.1f%% | steps/pair=%6.1f | %s\n",
                       ep, st.byte_entropy, st.pos_entropy, st.high_order_entropy,
                       st.unique_tapes, st.top_count, top_pct,
                       st.non_o_pct, st.l0_shield_pct, st.l1_shield_pct, mean_steps, genome);
                fflush(stdout);
            }

            if (stop_after_ignite > 0 && ignite_ep_hhigh >= 0 &&
                ep >= (size_t)ignite_ep_hhigh + stop_after_ignite) {
                break;
            }
        }
    }

    if (summary_csv) {
        double final_top_pct = 100.0 * (double)last_stats.top_count / (double)soup_size;
        printf("CSV,%s,%u,%s,%zu,%zu,%.6f,%llu,%zu,%lld,%lld,%lld,%.4f,%.4f,%.4f,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.4f,%.4f,%.2f\n",
               soup_vm_name(vm), (unsigned)ablate_mask,
               spatial_2d ? "2D" : "0D", soup_size, wstart, mut_rate,
               (unsigned long long)seed, final_ep,
               ignite_ep_hhigh, ignite_ep_hpos, ignite_ep_steps,
               last_stats.byte_entropy, last_stats.pos_entropy, last_stats.high_order_entropy,
               last_stats.unique_tapes, final_top_pct, last_stats.non_o_pct,
               last_mean_steps,
               last_stats.l0_shield_pct, last_stats.l1_shield_pct, last_stats.l03_shield_pct,
               min_h_pos, max_h_high, peak_top_pct);
        fflush(stdout);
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
    free(pairs);
    free(order);
    free(soup);
    return exit_code;
}
