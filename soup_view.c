#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <raylib.h>

#define NOB_IMPLEMENTATION
#include "nob.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "bf10_vm.h"

#define DEFAULT_GRID_W     48
#define DEFAULT_GRID_H     27
#define TILE_DIM           8
#define DEFAULT_MAX_STEPS  8192
#define DEFAULT_MUT_RATE   0.0002
#define DEFAULT_EP_FRAME   8
#define DEFAULT_WSTART     64

#define FONT_PATH "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf"

typedef enum {
    VIEW_TILE = 0,
    VIEW_LINEAGE,
    VIEW_HEAT,
    VIEW_COUNT
} ViewMode;

static const char *const VIEW_NAMES[VIEW_COUNT] = {
    [VIEW_TILE]    = "TILE",
    [VIEW_LINEAGE] = "LINEAGE",
    [VIEW_HEAT]    = "HEAT",
};

typedef struct {
    size_t a;
    size_t b;
} CellPair;

typedef struct {
    double byte_entropy;
    double pos_entropy;
    double non_o_pct;
    double mean_steps;
    size_t unique_tapes;
    size_t top_count;
    size_t top_index;
} SoupStats;

/* --------------------------------------------------------------------------
 * Persistent pthread barrier pool for lock-free parallel 2D pair execution
 * -------------------------------------------------------------------------- */

typedef struct {
    BF10Tape *grid;
    uint16_t *last_steps;
    CellPair *pairs;
    size_t num_pairs;
    size_t max_steps;
    size_t wstart;
    SoupVmKind vm;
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

static void execute_pair_slice(PoolShared *sh, size_t tid)
{
    size_t start = (sh->num_pairs * tid) / sh->num_threads;
    size_t end   = (sh->num_pairs * (tid + 1)) / sh->num_threads;

    uint8_t buf[BF10_PAIR_SIZE];
    size_t sum_steps = 0;

    for (size_t p = start; p < end; ++p) {
        size_t a = sh->pairs[p].a;
        size_t b = sh->pairs[p].b;

        memcpy(buf, sh->grid[a].bytes, BF10_TAPE_SIZE);
        memcpy(buf + BF10_TAPE_SIZE, sh->grid[b].bytes, BF10_TAPE_SIZE);

        size_t steps = bf_soup_run_pair(sh->vm, buf, sh->max_steps, sh->wstart);
        sum_steps += steps;

        memcpy(sh->grid[a].bytes, buf, BF10_TAPE_SIZE);
        memcpy(sh->grid[b].bytes, buf + BF10_TAPE_SIZE, BF10_TAPE_SIZE);

        uint16_t s16 = (steps > 65535) ? 65535 : (uint16_t)steps;
        sh->last_steps[a] = s16;
        sh->last_steps[b] = s16;
    }

    sh->thread_steps[tid] = sum_steps;
}

static void *pool_worker_main(void *arg)
{
    PoolWorker *w = (PoolWorker *)arg;
    PoolShared *sh = w->shared;

    for (;;) {
        pthread_barrier_wait(&sh->start_barrier);
        if (sh->shutdown) break;
        execute_pair_slice(sh, w->tid);
        pthread_barrier_wait(&sh->done_barrier);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * 2D Spatial & Well-Mixed Disjoint Pair Generators
 * -------------------------------------------------------------------------- */

static size_t build_local_pairs(
    CellPair *pairs,
    size_t grid_w,
    size_t grid_h,
    BF10Rng *rng)
{
    size_t count = 0;
    uint32_t dir_kind = bf10_rng_bound_u32(rng, 4); // 0=horiz, 1=vert, 2=diag+, 3=diag-

    if (dir_kind == 0) {
        // Disjoint horizontal pairs on torus (handles odd grid_w cleanly via random offset)
        size_t x_off = bf10_rng_bound_u32(rng, (uint32_t)grid_w);
        size_t pairs_per_row = grid_w / 2;
        for (size_t y = 0; y < grid_h; ++y) {
            size_t row_base = y * grid_w;
            for (size_t k = 0; k < pairs_per_row; ++k) {
                size_t x0 = (x_off + k * 2) % grid_w;
                size_t x1 = (x0 + 1) % grid_w;
                size_t a = row_base + x0;
                size_t b = row_base + x1;
                if (bf10_rng_next(rng) & 1) {
                    pairs[count++] = (CellPair){ a, b };
                } else {
                    pairs[count++] = (CellPair){ b, a };
                }
            }
        }
    } else if (dir_kind == 1) {
        // Disjoint vertical pairs on torus (handles odd grid_h cleanly via random offset)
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
                if (bf10_rng_next(rng) & 1) {
                    pairs[count++] = (CellPair){ a, b };
                } else {
                    pairs[count++] = (CellPair){ b, a };
                }
            }
        }
    } else {
        // Disjoint diagonal pairs: (x, y) <-> (x +/- 1, y + 1) on torus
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
                if (bf10_rng_next(rng) & 1) {
                    pairs[count++] = (CellPair){ a, b };
                } else {
                    pairs[count++] = (CellPair){ b, a };
                }
            }
        }
    }

    return count;
}

static size_t build_mixed_pairs(CellPair *pairs, size_t *order, size_t n, BF10Rng *rng)
{
    for (size_t i = n - 1; i > 0; --i) {
        size_t j = bf10_rng_bound_u32(rng, (uint32_t)(i + 1));
        size_t tmp = order[i];
        order[i] = order[j];
        order[j] = tmp;
    }
    size_t num_pairs = n / 2;
    for (size_t p = 0; p < num_pairs; ++p) {
        pairs[p] = (CellPair){ order[p * 2], order[p * 2 + 1] };
    }
    return num_pairs;
}

/* --------------------------------------------------------------------------
 * Telemetry & Per-Cell Species Copy Counts
 * -------------------------------------------------------------------------- */

static const BF10Tape *g_sort_grid = NULL;

static int cmp_grid_tapes(const void *a, const void *b)
{
    size_t ia = *(const size_t *)a;
    size_t ib = *(const size_t *)b;
    return memcmp(g_sort_grid[ia].bytes, g_sort_grid[ib].bytes, BF10_TAPE_SIZE);
}

static SoupStats analyze_grid(
    const BF10Tape *grid,
    size_t n,
    size_t *scratch_idx,
    uint32_t *copy_counts_out,
    double mean_steps)
{
    SoupStats st = { .mean_steps = mean_steps };

    size_t global_counts[BF10_INST_COUNT] = {0};
    size_t pos_counts[BF10_TAPE_SIZE][BF10_INST_COUNT];
    memset(pos_counts, 0, sizeof(pos_counts));

    for (size_t i = 0; i < n; ++i) {
        scratch_idx[i] = i;
        const uint8_t *t = grid[i].bytes;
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

    g_sort_grid = grid;
    qsort(scratch_idx, n, sizeof(size_t), cmp_grid_tapes);

    size_t unique = 0;
    size_t best_count = 0;
    size_t best_index = 0;
    size_t i = 0;
    while (i < n) {
        size_t rep = scratch_idx[i];
        size_t j = i + 1;
        while (j < n && memcmp(grid[rep].bytes, grid[scratch_idx[j]].bytes, BF10_TAPE_SIZE) == 0) {
            j++;
        }
        size_t cnt = j - i;
        if (copy_counts_out) {
            for (size_t k = i; k < j; ++k) {
                copy_counts_out[scratch_idx[k]] = (uint32_t)cnt;
            }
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
    return st;
}

/* --------------------------------------------------------------------------
 * Pure-C Pixel Rendering for TILE / LINEAGE / HEAT (shared by GPU & PNG snaps)
 * -------------------------------------------------------------------------- */

static inline BF10RGBA hsv_to_rgba(float h_deg, float s, float v)
{
    float c = v * s;
    float hp = fmodf(h_deg, 360.0f) / 60.0f;
    if (hp < 0.0f) hp += 6.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float m = v - c;
    float r = 0, g = 0, b = 0;
    if      (hp < 1.0f) { r = c; g = x; b = 0; }
    else if (hp < 2.0f) { r = x; g = c; b = 0; }
    else if (hp < 3.0f) { r = 0; g = c; b = x; }
    else if (hp < 4.0f) { r = 0; g = x; b = c; }
    else if (hp < 5.0f) { r = x; g = 0; b = c; }
    else                { r = c; g = 0; b = x; }

    return (BF10RGBA){
        .r = (uint8_t)((r + m) * 255.0f + 0.5f),
        .g = (uint8_t)((g + m) * 255.0f + 0.5f),
        .b = (uint8_t)((b + m) * 255.0f + 0.5f),
        .a = 255,
    };
}

static inline BF10RGBA heat_ramp(float t, float micro)
{
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    // 4-stop thermal palette: abyssal blue -> crimson/magenta -> ember orange -> white-hot
    static const float stops[4][3] = {
        {  8.0f,  14.0f,  34.0f},
        {135.0f,  22.0f,  98.0f},
        {248.0f, 122.0f,  18.0f},
        {255.0f, 252.0f, 232.0f},
    };
    float scaled = t * 3.0f;
    int idx = (int)scaled;
    if (idx >= 3) idx = 2;
    float frac = scaled - (float)idx;

    float r = (stops[idx][0] + (stops[idx + 1][0] - stops[idx][0]) * frac) * micro;
    float g = (stops[idx][1] + (stops[idx + 1][1] - stops[idx][1]) * frac) * micro;
    float b = (stops[idx][2] + (stops[idx + 1][2] - stops[idx][2]) * frac) * micro;
    if (r > 255.0f) r = 255.0f;
    if (g > 255.0f) g = 255.0f;
    if (b > 255.0f) b = 255.0f;
    return (BF10RGBA){ (uint8_t)r, (uint8_t)g, (uint8_t)b, 255 };
}

static void render_grid_pixels(
    BF10RGBA *pixels,
    const BF10Tape *grid,
    const uint16_t *last_steps,
    size_t grid_w,
    size_t grid_h,
    size_t max_steps,
    ViewMode mode)
{
    size_t tex_w = grid_w * TILE_DIM;
    float inv_max = (max_steps > 0) ? (1.0f / (float)max_steps) : 1.0f;

    for (size_t gy = 0; gy < grid_h; ++gy) {
        for (size_t gx = 0; gx < grid_w; ++gx) {
            size_t cell = gy * grid_w + gx;
            const uint8_t *tape = grid[cell].bytes;
            float activity = sqrtf((float)last_steps[cell] * inv_max);
            if (activity > 1.0f) activity = 1.0f;

            size_t px0 = gx * TILE_DIM;
            size_t py0 = gy * TILE_DIM;

            if (mode == VIEW_TILE) {
                float gain = 0.62f + 0.38f * activity;
                for (size_t ty = 0; ty < TILE_DIM; ++ty) {
                    BF10RGBA *dst = pixels + (py0 + ty) * tex_w + px0;
                    const uint8_t *src = tape + ty * TILE_DIM;
                    for (size_t tx = 0; tx < TILE_DIM; ++tx) {
                        BF10RGBA base = BF10_PALETTE[src[tx] % BF10_INST_COUNT];
                        dst[tx] = (BF10RGBA){
                            (uint8_t)((float)base.r * gain),
                            (uint8_t)((float)base.g * gain),
                            (uint8_t)((float)base.b * gain),
                            255,
                        };
                    }
                }
            } else if (mode == VIEW_LINEAGE) {
                uint64_t sig = bf10_telomere_hash(tape);
                float hue = (float)(sig % 360ULL);
                bool active = last_steps[cell] >= 128;
                float sat = active ? (0.72f + 0.23f * activity) : 0.18f;
                float val_base = active ? (0.42f + 0.34f * activity) : 0.14f;
                float val_span = active ? 0.24f : 0.14f;

                for (size_t ty = 0; ty < TILE_DIM; ++ty) {
                    BF10RGBA *dst = pixels + (py0 + ty) * tex_w + px0;
                    const uint8_t *src = tape + ty * TILE_DIM;
                    for (size_t tx = 0; tx < TILE_DIM; ++tx) {
                        uint8_t op = src[tx] % BF10_INST_COUNT;
                        float v = (op == BF10_O)
                            ? (val_base * 0.35f)
                            : (val_base + val_span * ((float)op / (float)(BF10_INST_COUNT - 1)));
                        if (v > 1.0f) v = 1.0f;
                        dst[tx] = hsv_to_rgba(hue, sat, v);
                    }
                }
            } else { // VIEW_HEAT
                for (size_t ty = 0; ty < TILE_DIM; ++ty) {
                    BF10RGBA *dst = pixels + (py0 + ty) * tex_w + px0;
                    const uint8_t *src = tape + ty * TILE_DIM;
                    for (size_t tx = 0; tx < TILE_DIM; ++tx) {
                        uint8_t op = src[tx] % BF10_INST_COUNT;
                        float micro = 0.88f + 0.14f * ((float)op / (float)(BF10_INST_COUNT - 1));
                        dst[tx] = heat_ramp(activity, micro);
                    }
                }
            }
        }
    }
}

static bool write_scaled_snapshot_png(
    const char *path,
    const BF10RGBA *src_pixels,
    size_t src_w,
    size_t src_h,
    size_t scale)
{
    size_t out_w = src_w * scale;
    size_t out_h = src_h * scale;
    BF10RGBA *out = malloc(out_w * out_h * sizeof(BF10RGBA));
    if (!out) return false;

    for (size_t y = 0; y < src_h; ++y) {
        BF10RGBA *first = out + (y * scale) * out_w;
        const BF10RGBA *srow = src_pixels + y * src_w;
        for (size_t x = 0; x < src_w; ++x) {
            BF10RGBA c = srow[x];
            for (size_t dx = 0; dx < scale; ++dx) {
                first[x * scale + dx] = c;
            }
        }
        for (size_t dy = 1; dy < scale; ++dy) {
            memcpy(out + (y * scale + dy) * out_w, first, out_w * sizeof(BF10RGBA));
        }
    }

    int ok = stbi_write_png(path, (int)out_w, (int)out_h, 4, out, (int)(out_w * sizeof(BF10RGBA)));
    free(out);
    if (!ok) {
        nob_log(NOB_ERROR, "Failed to write snapshot PNG %s", path);
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Simulation State & Helpers
 * -------------------------------------------------------------------------- */

typedef struct {
    size_t grid_w;
    size_t grid_h;
    size_t cell_count;
    size_t max_steps;
    size_t wstart;
    SoupVmKind vm;
    size_t num_threads;
    double mut_rate;
    uint64_t seed;
    bool well_mixed;

    size_t epoch;
    BF10Rng rng;
    BF10Tape *grid;
    uint16_t *last_steps;
    CellPair *pairs;
    size_t *order;
    size_t *scratch_idx;
    uint32_t *copy_counts;

    PoolShared pool;
    pthread_t *threads;
    PoolWorker *workers;
    size_t *thread_steps;

    SoupStats stats;
} Sim;

static void sim_randomize(Sim *sim, uint64_t new_seed)
{
    sim->seed = new_seed;
    sim->epoch = 0;
    bf10_rng_seed(&sim->rng, new_seed);
    for (size_t i = 0; i < sim->cell_count; ++i) {
        sim->order[i] = i;
        sim->last_steps[i] = 0;
        for (size_t j = 0; j < BF10_TAPE_SIZE; ++j) {
            sim->grid[i].bytes[j] = (uint8_t)bf10_rng_bound_u32(&sim->rng, BF10_INST_COUNT);
        }
    }
    sim->stats = analyze_grid(sim->grid, sim->cell_count, sim->scratch_idx, sim->copy_counts, 0.0);
}

static bool sim_init(
    Sim *sim,
    size_t grid_w,
    size_t grid_h,
    size_t max_steps,
    size_t wstart,
    SoupVmKind vm,
    double mut_rate,
    uint64_t seed,
    size_t num_threads,
    bool well_mixed)
{
    memset(sim, 0, sizeof(*sim));
    sim->grid_w = grid_w;
    sim->grid_h = grid_h;
    sim->cell_count = grid_w * grid_h;
    sim->max_steps = max_steps;
    sim->wstart = wstart;
    sim->vm = vm;
    sim->mut_rate = mut_rate;
    sim->well_mixed = well_mixed;

    size_t max_pairs = sim->cell_count / 2;
    if (num_threads == 0) num_threads = 1;
    if (num_threads > max_pairs) num_threads = max_pairs;
    sim->num_threads = num_threads;

    sim->grid         = malloc(sim->cell_count * sizeof(BF10Tape));
    sim->last_steps   = calloc(sim->cell_count, sizeof(uint16_t));
    sim->pairs        = malloc(max_pairs * sizeof(CellPair));
    sim->order        = malloc(sim->cell_count * sizeof(size_t));
    sim->scratch_idx  = malloc(sim->cell_count * sizeof(size_t));
    sim->copy_counts  = calloc(sim->cell_count, sizeof(uint32_t));
    sim->thread_steps = calloc(sim->num_threads, sizeof(size_t));
    if (!sim->grid || !sim->last_steps || !sim->pairs || !sim->order ||
        !sim->scratch_idx || !sim->copy_counts || !sim->thread_steps) {
        return false;
    }

    sim->pool = (PoolShared){
        .grid = sim->grid,
        .last_steps = sim->last_steps,
        .pairs = sim->pairs,
        .num_pairs = 0,
        .max_steps = sim->max_steps,
        .wstart = sim->wstart,
        .vm = sim->vm,
        .num_threads = sim->num_threads,
        .shutdown = false,
        .thread_steps = sim->thread_steps,
    };

    if (sim->num_threads > 1) {
        pthread_barrier_init(&sim->pool.start_barrier, NULL, (unsigned)sim->num_threads);
        pthread_barrier_init(&sim->pool.done_barrier, NULL, (unsigned)sim->num_threads);
        sim->threads = calloc(sim->num_threads - 1, sizeof(pthread_t));
        sim->workers = calloc(sim->num_threads - 1, sizeof(PoolWorker));
        for (size_t t = 1; t < sim->num_threads; ++t) {
            sim->workers[t - 1] = (PoolWorker){ .shared = &sim->pool, .tid = t };
            if (pthread_create(&sim->threads[t - 1], NULL, pool_worker_main, &sim->workers[t - 1]) != 0) {
                return false;
            }
        }
    }

    sim_randomize(sim, seed);
    return true;
}

static void sim_free(Sim *sim)
{
    if (sim->num_threads > 1) {
        sim->pool.shutdown = true;
        pthread_barrier_wait(&sim->pool.start_barrier);
        for (size_t t = 1; t < sim->num_threads; ++t) {
            pthread_join(sim->threads[t - 1], NULL);
        }
        pthread_barrier_destroy(&sim->pool.start_barrier);
        pthread_barrier_destroy(&sim->pool.done_barrier);
        free(sim->threads);
        free(sim->workers);
    }
    free(sim->grid);
    free(sim->last_steps);
    free(sim->pairs);
    free(sim->order);
    free(sim->scratch_idx);
    free(sim->copy_counts);
    free(sim->thread_steps);
}

static double sim_step_epoch(Sim *sim)
{
    sim->pool.wstart = sim->wstart;
    sim->pool.max_steps = sim->max_steps;
    sim->pool.vm = sim->vm;

    size_t np = sim->well_mixed
        ? build_mixed_pairs(sim->pairs, sim->order, sim->cell_count, &sim->rng)
        : build_local_pairs(sim->pairs, sim->grid_w, sim->grid_h, &sim->rng);
    sim->pool.num_pairs = np;

    if (sim->num_threads == 1) {
        execute_pair_slice(&sim->pool, 0);
    } else {
        pthread_barrier_wait(&sim->pool.start_barrier);
        execute_pair_slice(&sim->pool, 0);
        pthread_barrier_wait(&sim->pool.done_barrier);
    }

    size_t total_steps = 0;
    for (size_t t = 0; t < sim->num_threads; ++t) {
        total_steps += sim->thread_steps[t];
    }

    if (sim->mut_rate > 0.0) {
        size_t total_bytes = sim->cell_count * BF10_TAPE_SIZE;
        double expected = sim->mut_rate * (double)total_bytes;
        size_t whole = (size_t)expected;
        double frac = expected - (double)whole;
        size_t num_muts = whole + (((double)(uint32_t)bf10_rng_next(&sim->rng) < frac * 4294967296.0) ? 1 : 0);
        for (size_t m = 0; m < num_muts; ++m) {
            size_t bpos = bf10_rng_bound_u32(&sim->rng, (uint32_t)total_bytes);
            sim->grid[bpos / BF10_TAPE_SIZE].bytes[bpos % BF10_TAPE_SIZE] =
                (uint8_t)bf10_rng_bound_u32(&sim->rng, BF10_INST_COUNT);
        }
    }

    sim->epoch++;
    return (np > 0) ? ((double)total_steps / (double)np) : 0.0;
}

static void sim_plant_3x3(Sim *sim, int cx, int cy, const BF10Tape *genome)
{
    int gw = (int)sim->grid_w;
    int gh = (int)sim->grid_h;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            int x = (cx + dx + gw) % gw;
            int y = (cy + dy + gh) % gh;
            size_t idx = (size_t)y * sim->grid_w + (size_t)x;
            sim->grid[idx] = *genome;
            sim->last_steps[idx] = (uint16_t)sim->max_steps;
        }
    }
}

static void sim_nuke_3x3(Sim *sim, int cx, int cy)
{
    int gw = (int)sim->grid_w;
    int gh = (int)sim->grid_h;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            int x = (cx + dx + gw) % gw;
            int y = (cy + dy + gh) % gh;
            size_t idx = (size_t)y * sim->grid_w + (size_t)x;
            for (size_t j = 0; j < BF10_TAPE_SIZE; ++j) {
                sim->grid[idx].bytes[j] = (uint8_t)bf10_rng_bound_u32(&sim->rng, BF10_INST_COUNT);
            }
            sim->last_steps[idx] = 0;
        }
    }
}

/* --------------------------------------------------------------------------
 * CLI parsing
 * -------------------------------------------------------------------------- */

static void print_usage(const char *prog)
{
    printf("Usage: %s [options]\n\n", prog);
    printf("BFL Live 2D Spatial Primordial Soup Visualizer (Raylib, bf10 / bf7)\n\n");
    printf("Options:\n");
    printf("  --vm <bf10|bf7>       Interaction VM (default: bf10)\n");
    printf("  --grid <WxH>          Toroidal grid dimensions (default: %dx%d)\n", DEFAULT_GRID_W, DEFAULT_GRID_H);
    printf("  --seed <u64>          Deterministic RNG seed (default: current time)\n");
    printf("  --wstart <0|64>       Initial write_head offset in 128-byte pair (default: %d)\n", DEFAULT_WSTART);
    printf("  --mut <rate>          Per-byte mutation rate per epoch (default: %.4f)\n", DEFAULT_MUT_RATE);
    printf("  --max-steps <N>       Max VM steps per paired interaction (default: %d)\n", DEFAULT_MAX_STEPS);
    printf("  --epf <N>             Initial epochs per frame (default: %d)\n", DEFAULT_EP_FRAME);
    printf("  --mixed               Start in well-mixed global pairing mode (default: 2D local)\n");
    printf("  -j <N>                Worker thread count (default: min(cores, 8))\n");
    printf("  --bench <epochs>      Run headless benchmark for <epochs> without opening a window\n");
    printf("  --snap <dir>          With --bench: save TILE/LINEAGE/HEAT PNG snapshots to <dir>\n");
    printf("  --snap-every <N>      With --snap: snapshot interval in epochs (default: epochs/4)\n");
    printf("  --log-every <N>       With --bench: telemetry log interval (default: 1000)\n");
    printf("  -h, --help            Show this help message\n");
}

static bool parse_u64(const char *flag, const char *arg, uint64_t *out)
{
    if (!arg || arg[0] == '\0' || arg[0] == '-') {
        nob_log(NOB_ERROR, "Invalid integer for %s: %s", flag, arg ? arg : "(null)");
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0') {
        nob_log(NOB_ERROR, "Invalid integer for %s: %s", flag, arg);
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static bool flag_size(int *argc, char ***argv, size_t *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) { nob_log(NOB_ERROR, "Missing argument for %s", flag); return false; }
    uint64_t v = 0;
    if (!parse_u64(flag, nob_shift(*argv, *argc), &v)) return false;
    *out = (size_t)v;
    return true;
}

static bool flag_u64(int *argc, char ***argv, uint64_t *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) { nob_log(NOB_ERROR, "Missing argument for %s", flag); return false; }
    return parse_u64(flag, nob_shift(*argv, *argc), out);
}

static bool flag_double(int *argc, char ***argv, double *out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) { nob_log(NOB_ERROR, "Missing argument for %s", flag); return false; }
    const char *arg = nob_shift(*argv, *argc);
    errno = 0;
    char *end = NULL;
    double v = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || v < 0.0 || v > 1.0) {
        nob_log(NOB_ERROR, "Invalid probability for %s: %s", flag, arg);
        return false;
    }
    *out = v;
    return true;
}

static bool flag_str(int *argc, char ***argv, const char **out)
{
    const char *flag = nob_shift(*argv, *argc);
    if (*argc <= 0) { nob_log(NOB_ERROR, "Missing argument for %s", flag); return false; }
    *out = nob_shift(*argv, *argc);
    return true;
}

static bool parse_grid_dim(const char *arg, size_t *w_out, size_t *h_out)
{
    unsigned long long w = 0, h = 0;
    if (sscanf(arg, "%llux%llu", &w, &h) != 2 && sscanf(arg, "%lluX%llu", &w, &h) != 2) {
        nob_log(NOB_ERROR, "Invalid --grid format '%s' (expected WxH, e.g. 48x27)", arg);
        return false;
    }
    if (w < 2 || h < 2 || w > 256 || h > 256) {
        nob_log(NOB_ERROR, "--grid dimensions must be in 2..256 (got %llux%llu)", w, h);
        return false;
    }
    *w_out = (size_t)w;
    *h_out = (size_t)h;
    return true;
}

static size_t default_threads(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 1) return 1;
    return (n > 8) ? 8 : (size_t)n;
}

/* --------------------------------------------------------------------------
 * Headless Benchmark & Snapshot Mode
 * -------------------------------------------------------------------------- */

static int run_headless_bench(
    Sim *sim,
    size_t bench_epochs,
    size_t log_every,
    const char *snap_dir,
    size_t snap_every)
{
    size_t tex_w = sim->grid_w * TILE_DIM;
    size_t tex_h = sim->grid_h * TILE_DIM;
    BF10RGBA *pixels = NULL;

    if (snap_dir) {
        if (!nob_mkdir_if_not_exists(snap_dir)) return 1;
        pixels = malloc(tex_w * tex_h * sizeof(BF10RGBA));
        if (!pixels) return 1;
        if (snap_every == 0) {
            snap_every = (bench_epochs >= 4) ? (bench_epochs / 4) : 1;
        }
    }

    char genome[BF10_TAPE_SIZE + 1];
    bf10_format_tape(sim->grid[sim->stats.top_index].bytes, genome);
    printf("epoch %6zu | H_byte=%.3f H_pos=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | steps/p=%6.1f | %s\n",
           sim->epoch, sim->stats.byte_entropy, sim->stats.pos_entropy,
           sim->stats.unique_tapes, sim->stats.top_count,
           100.0 * (double)sim->stats.top_count / (double)sim->cell_count,
           sim->stats.non_o_pct, 0.0, genome);

    if (snap_dir) {
        char path[512];
        render_grid_pixels(pixels, sim->grid, sim->last_steps, sim->grid_w, sim->grid_h, sim->max_steps, VIEW_TILE);
        snprintf(path, sizeof(path), "%s/ep%06zu_tile.png", snap_dir, (size_t)0);
        write_scaled_snapshot_png(path, pixels, tex_w, tex_h, 3);
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (size_t ep = 1; ep <= bench_epochs; ++ep) {
        double mean_steps = sim_step_epoch(sim);

        bool do_log  = (ep % log_every == 0) || (ep == bench_epochs);
        bool do_snap = (snap_dir != NULL) && ((ep % snap_every == 0) || (ep == bench_epochs));

        if (do_log) {
            sim->stats = analyze_grid(sim->grid, sim->cell_count, sim->scratch_idx, sim->copy_counts, mean_steps);
            bf10_format_tape(sim->grid[sim->stats.top_index].bytes, genome);
            printf("epoch %6zu | H_byte=%.3f H_pos=%.3f | uniq=%4zu | top=%4zu (%5.1f%%) | non_o=%5.1f%% | steps/p=%6.1f | %s\n",
                   ep, sim->stats.byte_entropy, sim->stats.pos_entropy,
                   sim->stats.unique_tapes, sim->stats.top_count,
                   100.0 * (double)sim->stats.top_count / (double)sim->cell_count,
                   sim->stats.non_o_pct, mean_steps, genome);
            fflush(stdout);
        }

        if (do_snap) {
            char path[512];
            for (int m = 0; m < VIEW_COUNT; ++m) {
                render_grid_pixels(pixels, sim->grid, sim->last_steps, sim->grid_w, sim->grid_h, sim->max_steps, (ViewMode)m);
                const char *tag = (m == VIEW_TILE) ? "tile" : (m == VIEW_LINEAGE) ? "lineage" : "heat";
                snprintf(path, sizeof(path), "%s/ep%06zu_%s.png", snap_dir, ep, tag);
                write_scaled_snapshot_png(path, pixels, tex_w, tex_h, 3);
            }
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    nob_log(NOB_INFO, "Bench finished: %zu epochs (%zux%zu %s, vm=%s, wstart=%zu) in %.3fs (%.1f ep/s)",
            bench_epochs, sim->grid_w, sim->grid_h,
            sim->well_mixed ? "MIXED" : "LOCAL", soup_vm_name(sim->vm), sim->wstart,
            elapsed, (elapsed > 0.0) ? ((double)bench_epochs / elapsed) : 0.0);

    free(pixels);
    return 0;
}

/* --------------------------------------------------------------------------
 * Live Raylib 2D Interactive GUI
 * -------------------------------------------------------------------------- */

static const double MUT_LADDER[] = {
    0.0, 0.00005, 0.0001, 0.0002, 0.0005, 0.001, 0.002, 0.005
};

static int find_nearest_mut_idx(double rate)
{
    int best = 0;
    double best_diff = fabs(rate - MUT_LADDER[0]);
    int count = (int)(sizeof(MUT_LADDER) / sizeof(MUT_LADDER[0]));
    for (int i = 1; i < count; ++i) {
        double d = fabs(rate - MUT_LADDER[i]);
        if (d < best_diff) {
            best_diff = d;
            best = i;
        }
    }
    return best;
}

static int run_gui(Sim *sim, int epf)
{
    const int top_bar_h = 54;
    const int bot_bar_h = 74;
    const int win_w = 1536;
    const int win_h = top_bar_h + 864 + bot_bar_h; // 992px (exact 4x for 48x27 = 384x216!)

    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT);
    InitWindow(win_w, win_h, "BFL-10 Spatial Primordial Soup");
    SetTargetFPS(60);

    Font font = GetFontDefault();
    bool custom_font = false;
    if (FileExists(FONT_PATH)) {
        Font loaded = LoadFontEx(FONT_PATH, 20, NULL, 95);
        if (loaded.texture.id > 0) {
            font = loaded;
            SetTextureFilter(font.texture, TEXTURE_FILTER_BILINEAR);
            custom_font = true;
        }
    }

    size_t tex_w = sim->grid_w * TILE_DIM;
    size_t tex_h = sim->grid_h * TILE_DIM;
    BF10RGBA *pixels = calloc(tex_w * tex_h, sizeof(BF10RGBA));
    if (!pixels) {
        if (custom_font) UnloadFont(font);
        CloseWindow();
        return 1;
    }

    Image img = {
        .data = pixels,
        .width = (int)tex_w,
        .height = (int)tex_h,
        .mipmaps = 1,
        .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
    };
    Texture2D tex = LoadTextureFromImage(img);
    SetTextureFilter(tex, TEXTURE_FILTER_POINT);

    ViewMode view = VIEW_TILE;
    bool paused = false;
    bool has_brush = false;
    BF10Tape brush_tape = {0};
    int mut_idx = find_nearest_mut_idx(sim->mut_rate);
    int mut_count = (int)(sizeof(MUT_LADDER) / sizeof(MUT_LADDER[0]));

    double last_mean_steps = 0.0;
    double last_stats_time = GetTime();
    char hovered_genome[BF10_TAPE_SIZE + 1] = {0};
    char top_genome[BF10_TAPE_SIZE + 1] = {0};
    bf10_format_tape(sim->grid[sim->stats.top_index].bytes, top_genome);

    while (!WindowShouldClose()) {
        // --- Keyboard controls ---
        if (IsKeyPressed(KEY_SPACE)) paused = !paused;
        if (IsKeyPressed(KEY_V)) view = (ViewMode)((view + 1) % VIEW_COUNT);
        if (IsKeyPressed(KEY_T)) sim->vm = (sim->vm == SOUP_VM_BF10) ? SOUP_VM_BF7 : SOUP_VM_BF10;
        if (IsKeyPressed(KEY_M)) sim->well_mixed = !sim->well_mixed;
        if (IsKeyPressed(KEY_W)) sim->wstart = (sim->wstart == 0) ? 64 : 0;
        if (IsKeyPressed(KEY_R)) {
            uint64_t next_seed = bf10_rng_next(&sim->rng) ^ (uint64_t)time(NULL);
            sim_randomize(sim, next_seed);
            last_mean_steps = 0.0;
            bf10_format_tape(sim->grid[sim->stats.top_index].bytes, top_genome);
        }
        if (IsKeyPressed(KEY_LEFT_BRACKET) && epf > 1) epf /= 2;
        if (IsKeyPressed(KEY_RIGHT_BRACKET) && epf < 64) epf *= 2;
        if (IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD)) {
            if (mut_idx + 1 < mut_count) mut_idx++;
            sim->mut_rate = MUT_LADDER[mut_idx];
        }
        if (IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT)) {
            if (mut_idx > 0) mut_idx--;
            sim->mut_rate = MUT_LADDER[mut_idx];
        }

        // Compute letterboxed/crisp viewport rectangle
        int cur_w = GetScreenWidth();
        int cur_h = GetScreenHeight();
        float avail_w = (float)cur_w;
        float avail_h = (float)(cur_h - top_bar_h - bot_bar_h);
        if (avail_h < 64.0f) avail_h = 64.0f;

        float scale_x = avail_w / (float)tex_w;
        float scale_y = avail_h / (float)tex_h;
        float scale = (scale_x < scale_y) ? scale_x : scale_y;
        if (scale >= 1.0f) scale = floorf(scale); // crisp integer pixel scaling!
        float dst_w = (float)tex_w * scale;
        float dst_h = (float)tex_h * scale;
        Rectangle dst_rect = {
            .x = floorf((avail_w - dst_w) * 0.5f),
            .y = (float)top_bar_h + floorf((avail_h - dst_h) * 0.5f),
            .width = dst_w,
            .height = dst_h,
        };

        // Hover cell calculation & mouse sandbox tools
        Vector2 mouse = GetMousePosition();
        bool hover_valid = CheckCollisionPointRec(mouse, dst_rect);
        int hover_gx = -1, hover_gy = -1;
        size_t hover_idx = 0;
        if (hover_valid) {
            hover_gx = (int)(((mouse.x - dst_rect.x) / dst_rect.width) * (float)sim->grid_w);
            hover_gy = (int)(((mouse.y - dst_rect.y) / dst_rect.height) * (float)sim->grid_h);
            if (hover_gx < 0) hover_gx = 0;
            if (hover_gx >= (int)sim->grid_w) hover_gx = (int)sim->grid_w - 1;
            if (hover_gy < 0) hover_gy = 0;
            if (hover_gy >= (int)sim->grid_h) hover_gy = (int)sim->grid_h - 1;
            hover_idx = (size_t)hover_gy * sim->grid_w + (size_t)hover_gx;

            if (IsKeyPressed(KEY_G)) {
                brush_tape = sim->grid[hover_idx];
                has_brush = true;
            }
            if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
                const BF10Tape *plant = has_brush ? &brush_tape : &sim->grid[sim->stats.top_index];
                sim_plant_3x3(sim, hover_gx, hover_gy, plant);
            }
            if (IsMouseButtonDown(MOUSE_BUTTON_RIGHT)) {
                sim_nuke_3x3(sim, hover_gx, hover_gy);
            }
        }

        // --- Simulation step ---
        if (!paused) {
            double step_sum = 0.0;
            for (int i = 0; i < epf; ++i) {
                step_sum += sim_step_epoch(sim);
            }
            last_mean_steps = step_sum / (double)epf;
        }

        // Refresh global telemetry at ~5 Hz (or immediately when paused/edited)
        double now = GetTime();
        if (now - last_stats_time >= 0.2 || paused) {
            sim->stats = analyze_grid(sim->grid, sim->cell_count, sim->scratch_idx,
                                      sim->copy_counts, last_mean_steps);
            bf10_format_tape(sim->grid[sim->stats.top_index].bytes, top_genome);
            last_stats_time = now;
        }

        // --- Update single GPU texture ---
        render_grid_pixels(pixels, sim->grid, sim->last_steps,
                           sim->grid_w, sim->grid_h, sim->max_steps, view);
        UpdateTexture(tex, pixels);

        // --- Draw frame ---
        BeginDrawing();
        ClearBackground((Color){ 10, 12, 18, 255 });

        // Top HUD Bar
        DrawRectangle(0, 0, cur_w, top_bar_h, (Color){ 15, 18, 26, 255 });
        DrawLine(0, top_bar_h - 1, cur_w, top_bar_h - 1, (Color){ 42, 50, 68, 255 });

        const Color col_accent = paused ? (Color){ 255, 190, 64, 255 } : (Color){ 72, 235, 165, 255 };
        char hud_line1[256];
        snprintf(hud_line1, sizeof(hud_line1),
                 "BFL-10 SPATIAL  |  %-6s  |  EP %7zu  |  FPS %3d  |  EP/F %2d  |  H_POS %.3f  |  UNIQ %4zu/%zu  |  TOP %5.1f%%  |  STEPS %6.0f",
                 paused ? "PAUSED" : "RUN",
                 sim->epoch,
                 GetFPS(),
                 epf,
                 sim->stats.pos_entropy,
                 sim->stats.unique_tapes,
                 sim->cell_count,
                 100.0 * (double)sim->stats.top_count / (double)sim->cell_count,
                 sim->stats.mean_steps);
        DrawTextEx(font, hud_line1, (Vector2){ 14, 8 }, 17, 0.5f, col_accent);

        char hud_line2[256];
        snprintf(hud_line2, sizeof(hud_line2),
                 "VM: %-4s  |  MODE: %-5s  |  VIEW: %-7s  |  WSTART: %2zu  |  MUT: %.5f  |  NON-O: %5.1f%%  |  SEED: %llu",
                 (sim->vm == SOUP_VM_BF7) ? "BF7" : "BF10",
                 sim->well_mixed ? "MIXED" : "LOCAL",
                 VIEW_NAMES[view],
                 sim->wstart,
                 sim->mut_rate,
                 sim->stats.non_o_pct,
                 (unsigned long long)sim->seed);
        DrawTextEx(font, hud_line2, (Vector2){ 14, 30 }, 15, 0.5f, (Color){ 175, 188, 210, 255 });

        // 2D Soup Viewport
        Rectangle src_rect = { 0, 0, (float)tex_w, (float)tex_h };
        DrawTexturePro(tex, src_rect, dst_rect, (Vector2){ 0, 0 }, 0.0f, WHITE);

        // Hover highlight reticle
        if (hover_valid) {
            float cell_w = dst_rect.width / (float)sim->grid_w;
            float cell_h = dst_rect.height / (float)sim->grid_h;
            Rectangle cell_rec = {
                dst_rect.x + (float)hover_gx * cell_w,
                dst_rect.y + (float)hover_gy * cell_h,
                cell_w,
                cell_h,
            };
            DrawRectangleLinesEx(cell_rec, 2.0f, (Color){ 255, 255, 255, 235 });
        }

        // Bottom Microscope & Controls Bar
        int bot_y = cur_h - bot_bar_h;
        DrawRectangle(0, bot_y, cur_w, bot_bar_h, (Color){ 15, 18, 26, 255 });
        DrawLine(0, bot_y, cur_w, bot_y, (Color){ 42, 50, 68, 255 });

        const BF10Tape *inspect_tape = hover_valid ? &sim->grid[hover_idx] : &sim->grid[sim->stats.top_index];
        bf10_format_tape(inspect_tape->bytes, hovered_genome);

        char insp_line[256];
        if (hover_valid) {
            uint32_t copies = sim->copy_counts[hover_idx];
            snprintf(insp_line, sizeof(insp_line),
                     "HOVER (%2d,%2d)  STEPS:%4u  COPIES:%4u (%4.1f%%)  DNA: %s",
                     hover_gx, hover_gy,
                     (unsigned)sim->last_steps[hover_idx],
                     (unsigned)copies,
                     100.0 * (double)copies / (double)sim->cell_count,
                     hovered_genome);
        } else {
            snprintf(insp_line, sizeof(insp_line),
                     "TOP SPECIES   COPIES:%4zu (%4.1f%%)  DNA: %s",
                     sim->stats.top_count,
                     100.0 * (double)sim->stats.top_count / (double)sim->cell_count,
                     top_genome);
        }
        DrawTextEx(font, insp_line, (Vector2){ 14, (float)(bot_y + 8) }, 16, 0.5f, (Color){ 235, 240, 250, 255 });

        // Mini color-coded DNA strip for inspected genome
        int strip_x = 14;
        int strip_y = bot_y + 30;
        for (size_t i = 0; i < BF10_TAPE_SIZE; ++i) {
            BF10RGBA c = BF10_PALETTE[inspect_tape->bytes[i] % BF10_INST_COUNT];
            DrawRectangle(strip_x + (int)i * 8, strip_y, 7, 10, (Color){ c.r, c.g, c.b, 255 });
        }

        const char *brush_str = has_brush ? "BRUSH: SAMPLED" : "BRUSH: TOP SPECIES";
        DrawTextEx(font, brush_str, (Vector2){ (float)(strip_x + BF10_TAPE_SIZE * 8 + 18), (float)(bot_y + 27) },
                   14, 0.5f, has_brush ? (Color){ 105, 225, 255, 255 } : (Color){ 140, 154, 178, 255 });

        const char *keys_line =
            "[SPACE] Pause  [[/]] Speed  [V] View  [T] VM(BF10/BF7)  [M] Local/Mixed  [W] WStart  [R] Reseed  [+/-] Mut  [G] Sample  [LMB] Plant  [RMB] Nuke";
        DrawTextEx(font, keys_line, (Vector2){ 14, (float)(bot_y + 49) }, 14, 0.5f, (Color){ 132, 146, 170, 255 });

        EndDrawing();
    }

    UnloadTexture(tex);
    free(pixels);
    if (custom_font) UnloadFont(font);
    CloseWindow();
    return 0;
}

/* --------------------------------------------------------------------------
 * Main
 * -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);

    size_t grid_w = DEFAULT_GRID_W;
    size_t grid_h = DEFAULT_GRID_H;
    size_t max_steps = DEFAULT_MAX_STEPS;
    size_t wstart = DEFAULT_WSTART;
    SoupVmKind vm = SOUP_VM_BF10;
    size_t num_threads = default_threads();
    size_t epf = DEFAULT_EP_FRAME;
    size_t bench_epochs = 0;
    size_t snap_every = 0;
    size_t log_every = 1000;
    double mut_rate = DEFAULT_MUT_RATE;
    uint64_t seed = (uint64_t)time(NULL);
    bool well_mixed = false;
    const char *snap_dir = NULL;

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
            else {
                nob_log(NOB_ERROR, "Unknown --vm '%s' (expected bf10 or bf7)", vm_str);
                return 1;
            }
        } else if (strcmp(flag, "--grid") == 0) {
            const char *dim = NULL;
            if (!flag_str(&argc, &argv, &dim)) return 1;
            if (!parse_grid_dim(dim, &grid_w, &grid_h)) return 1;
        } else if (strcmp(flag, "--seed") == 0) {
            if (!flag_u64(&argc, &argv, &seed)) return 1;
        } else if (strcmp(flag, "--wstart") == 0) {
            if (!flag_size(&argc, &argv, &wstart)) return 1;
        } else if (strcmp(flag, "--mut") == 0) {
            if (!flag_double(&argc, &argv, &mut_rate)) return 1;
        } else if (strcmp(flag, "--max-steps") == 0) {
            if (!flag_size(&argc, &argv, &max_steps)) return 1;
        } else if (strcmp(flag, "--epf") == 0) {
            if (!flag_size(&argc, &argv, &epf)) return 1;
        } else if (strcmp(flag, "--mixed") == 0) {
            (void)nob_shift(argv, argc);
            well_mixed = true;
        } else if (strcmp(flag, "-j") == 0) {
            if (!flag_size(&argc, &argv, &num_threads)) return 1;
        } else if (strcmp(flag, "--bench") == 0) {
            if (!flag_size(&argc, &argv, &bench_epochs)) return 1;
        } else if (strcmp(flag, "--snap") == 0) {
            if (!flag_str(&argc, &argv, &snap_dir)) return 1;
        } else if (strcmp(flag, "--snap-every") == 0) {
            if (!flag_size(&argc, &argv, &snap_every)) return 1;
        } else if (strcmp(flag, "--log-every") == 0) {
            if (!flag_size(&argc, &argv, &log_every)) return 1;
        } else {
            nob_log(NOB_ERROR, "Unknown flag: %s (use --help for usage)", flag);
            return 1;
        }
    }

    if (wstart >= BF10_PAIR_SIZE) {
        nob_log(NOB_ERROR, "--wstart must be in 0..%d", BF10_PAIR_SIZE - 1);
        return 1;
    }
    if (epf == 0) epf = 1;
    if (epf > 64) epf = 64;
    if (log_every == 0) log_every = 1;

    Sim sim;
    if (!sim_init(&sim, grid_w, grid_h, max_steps, wstart, vm, mut_rate, seed, num_threads, well_mixed)) {
        nob_log(NOB_ERROR, "Failed to initialize BF10 spatial soup");
        return 1;
    }

    int rc = 0;
    if (bench_epochs > 0) {
        rc = run_headless_bench(&sim, bench_epochs, log_every, snap_dir, snap_every);
    } else {
        rc = run_gui(&sim, (int)epf);
    }

    sim_free(&sim);
    return rc;
}
