#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define NOB_IMPLEMENTATION
#include "nob.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#define NSV Nob_String_View
#define NSB Nob_String_Builder

#define EXPECTED_PROGRAM_WIDTH 64

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} RGBA32;

// Lookup table indexed by ASCII instruction byte; a == 0 indicates unknown instruction
static const RGBA32 instruction_colors[256] = {
    ['o'] = {  0,   0,   0, 255}, // Black
    ['<'] = {255,   0,   0, 255}, // Red
    ['>'] = {  0,   0, 255, 255}, // Blue
    ['{'] = {  0, 180,   0, 255}, // Green
    ['}'] = {255, 140,   0, 255}, // Orange
    ['l'] = {147,   0, 211, 255}, // Purple
    ['r'] = {  0, 206, 209, 255}, // Turquoise
    ['s'] = {255, 105, 180, 255}, // Pink
    ['p'] = {139,  69,  19, 255}, // Brown
    ['w'] = {255, 215,   0, 255}, // Yellow
    ['m'] = {255, 255, 255, 255}, // White
};

static const RGBA32 FOLD_GAP_COLOR = { 36,  36,  44, 255};
static const RGBA32 FOLD_PAD_COLOR = { 18,  18,  22, 255};

typedef struct {
    NSV *items;
    size_t count;
    size_t capacity;
} Programs;

typedef struct {
    size_t scale_x;
    size_t scale_y;
    size_t fold_cols;
    const char *explicit_out;
} RenderOpts;

typedef enum {
    TARGET_FILE = 0,
    TARGET_DIR,
} TargetKind;

typedef struct {
    TargetKind kind;
    const char *path;
} Target;

typedef struct {
    Target *items;
    size_t count;
    size_t capacity;
} Targets;

static void print_usage(const char *prog)
{
    printf("Usage: %s [options] (-f <file> | -d <dir>)...\n\n", prog);
    printf("Options:\n");
    printf("  -f <file>       Render a single BF6 program trace .txt file to PNG\n");
    printf("  -d <dir>        Render all .txt files in <dir> to PNG\n");
    printf("  -scale <k>      Uniform integer nearest-neighbor scale (default: 1)\n");
    printf("  -sx <k>         Horizontal integer scale factor (default: 1)\n");
    printf("  -sy <k>         Vertical integer scale factor (default: 1)\n");
    printf("  -fold <cols>    Fold tall traces into <cols> side-by-side columns (default: 1)\n");
    printf("  -out <path>     Explicit output PNG path (for -f; overwrites if present)\n");
    printf("  -h, --help      Show this help message\n");
}

static char *make_png_path(const char *file)
{
    size_t len = strlen(file);
    bool has_txt = (len > 4 && strcmp(file + len - 4, ".txt") == 0);
    size_t out_len = has_txt ? len : (len + 4);

    char *im_file = malloc(out_len + 1);
    if (!im_file) {
        nob_log(NOB_ERROR, "Failed to allocate output path");
        return NULL;
    }

    if (has_txt) {
        memcpy(im_file, file, len - 4);
        memcpy(im_file + len - 4, ".png", 5);
    } else {
        memcpy(im_file, file, len);
        memcpy(im_file + len, ".png", 5);
    }
    return im_file;
}

static bool image_from_file(const char *file, const RenderOpts *opts)
{
    bool ok = false;
    char *allocated_out = NULL;
    const char *im_file = opts->explicit_out;
    NSB buf = {0};
    Programs programs = {0};
    RGBA32 *pixels = NULL;

    if (!im_file) {
        allocated_out = make_png_path(file);
        if (!allocated_out) goto defer;
        im_file = allocated_out;

        struct stat st;
        if (stat(im_file, &st) == 0) {
            nob_log(NOB_INFO, "PNG file %s already exists, skipping", im_file);
            ok = true;
            goto defer;
        }
    }

    if (!nob_read_entire_file(file, &buf)) goto defer;
    nob_log(NOB_INFO, "Size of %s is %zu bytes", file, buf.count);

    NSV content = nob_sv_trim((NSV){ .data = buf.items, .count = buf.count });

    for (size_t line_idx = 0; content.count > 0; ++line_idx) {
        content = nob_sv_trim_left(content);
        if (content.count == 0) break;

        NSV program = nob_sv_chop_by_delim(&content, '\n');
        program = nob_sv_trim_right(program);
        if (program.count != EXPECTED_PROGRAM_WIDTH) {
            nob_log(NOB_INFO, "unexpected program size %zu, for program at line %zu",
                    program.count, line_idx);
            ok = true;
            goto defer;
        }
        nob_da_append(&programs, program);
    }

    if (programs.count == 0) {
        nob_log(NOB_INFO, "file %s contains no programs, skipping", file);
        ok = true;
        goto defer;
    }

    size_t width = programs.items[0].count;
    size_t height = programs.count;
    size_t sx = opts->scale_x;
    size_t sy = opts->scale_y;
    size_t fold = opts->fold_cols;
    if (fold > height) fold = height;

    size_t rows_per_col = (height + fold - 1) / fold;
    size_t col_w = width * sx;
    size_t gap = (fold > 1) ? ((sx * 2 > 4) ? sx * 2 : 4) : 0;
    size_t out_w = fold * col_w + (fold - 1) * gap;
    size_t out_h = rows_per_col * sy;

    if (out_w > 65535 || out_h > 65535) {
        nob_log(NOB_ERROR, "Output PNG dimensions too large (%zu x %zu)", out_w, out_h);
        goto defer;
    }

    pixels = malloc(out_h * out_w * sizeof(RGBA32));
    if (!pixels) {
        nob_log(NOB_ERROR, "Failed to allocate pixel buffer (%zu x %zu)", out_w, out_h);
        goto defer;
    }

    // Fill background for folded layouts (pad unused trailing cells & draw crisp column dividers)
    if (fold > 1) {
        for (size_t i = 0; i < out_h * out_w; ++i) {
            pixels[i] = FOLD_PAD_COLOR;
        }
        for (size_t c = 0; c + 1 < fold; ++c) {
            size_t gx0 = (c + 1) * col_w + c * gap;
            for (size_t y = 0; y < out_h; ++y) {
                RGBA32 *dst = pixels + y * out_w + gx0;
                for (size_t dx = 0; dx < gap; ++dx) {
                    dst[dx] = FOLD_GAP_COLOR;
                }
            }
        }
    }

    nob_log(NOB_INFO, "writing image to pixels (h: %zu, w: %zu)", out_h, out_w);

    for (size_t row = 0; row < height; ++row) {
        NSV prog = programs.items[row];
        if (prog.count != width) {
            nob_log(NOB_ERROR, "Inconsistent program sizes: %zu != %zu", prog.count, width);
            goto defer;
        }

        size_t col_idx = row / rows_per_col;
        size_t row_in_col = row % rows_per_col;
        size_t base_x = col_idx * (col_w + gap);
        size_t base_y = row_in_col * sy;

        RGBA32 *first_row = pixels + base_y * out_w + base_x;
        if (sx == 1) {
            for (size_t col = 0; col < width; ++col) {
                unsigned char ch = (unsigned char)prog.data[col];
                RGBA32 c = instruction_colors[ch];
                if (c.a == 0) {
                    nob_log(NOB_ERROR, "UNKNOWN INSTRUCTION '%c' (0x%02x) in %s at row %zu col %zu",
                            ch, ch, file, row, col);
                    goto defer;
                }
                first_row[col] = c;
            }
        } else {
            for (size_t col = 0; col < width; ++col) {
                unsigned char ch = (unsigned char)prog.data[col];
                RGBA32 c = instruction_colors[ch];
                if (c.a == 0) {
                    nob_log(NOB_ERROR, "UNKNOWN INSTRUCTION '%c' (0x%02x) in %s at row %zu col %zu",
                            ch, ch, file, row, col);
                    goto defer;
                }
                RGBA32 *dst = first_row + col * sx;
                for (size_t dx = 0; dx < sx; ++dx) {
                    dst[dx] = c;
                }
            }
        }

        // Duplicate scaled scanline vertically
        for (size_t dy = 1; dy < sy; ++dy) {
            memcpy(pixels + (base_y + dy) * out_w + base_x, first_row, col_w * sizeof(RGBA32));
        }
    }

    if (!stbi_write_png(im_file, (int)out_w, (int)out_h, 4, pixels, (int)(out_w * sizeof(RGBA32)))) {
        nob_log(NOB_ERROR, "Failed to write PNG file %s", im_file);
        goto defer;
    }

    nob_log(NOB_INFO, "found %zu programs", height);
    nob_log(NOB_INFO, "generated image file for %s -> %s", file, im_file);
    ok = true;

defer:
    free(pixels);
    free(allocated_out);
    nob_da_free(programs);
    nob_da_free(buf);
    return ok;
}

static bool images_from_directory(const char *dir, const RenderOpts *opts)
{
    DIR *d = opendir(dir);
    if (!d) {
        nob_log(NOB_ERROR, "Could not open directory %s", dir);
        return false;
    }

    RenderOpts dir_opts = *opts;
    dir_opts.explicit_out = NULL;

    size_t dir_len = strlen(dir);
    bool has_trailing_slash = (dir_len > 0 && dir[dir_len - 1] == '/');

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        size_t name_len = strlen(name);
        if (name_len < 4 || strcmp(name + name_len - 4, ".txt") != 0) continue;

        char *full_path = malloc(dir_len + name_len + 2);
        if (!full_path) {
            nob_log(NOB_ERROR, "Failed to allocate path buffer");
            closedir(d);
            return false;
        }
        if (has_trailing_slash) {
            sprintf(full_path, "%s%s", dir, name);
        } else {
            sprintf(full_path, "%s/%s", dir, name);
        }

        bool is_reg = (ent->d_type == DT_REG);
        if (ent->d_type == DT_UNKNOWN) {
            struct stat st;
            is_reg = (stat(full_path, &st) == 0 && S_ISREG(st.st_mode));
        }
        if (!is_reg) {
            free(full_path);
            continue;
        }

        bool success = image_from_file(full_path, &dir_opts);
        free(full_path);
        if (!success) {
            closedir(d);
            return false;
        }
    }

    closedir(d);
    nob_log(NOB_INFO, "processed images for directory %s", dir);
    return true;
}

static const char *cmd_value(int *argc, char ***argv, const char *flag)
{
    if (*argc <= 0) {
        nob_log(NOB_ERROR, "No argument is provided for %s", flag);
        return NULL;
    }
    return nob_shift(*argv, *argc);
}

static bool parse_positive_size(int *argc, char ***argv, const char *flag, size_t *out)
{
    const char *arg = cmd_value(argc, argv, flag);
    if (!arg) return false;
    if (arg[0] == '\0' || arg[0] == '-') {
        nob_log(NOB_ERROR, "Invalid positive integer for %s: %s", flag, arg);
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || v == 0) {
        nob_log(NOB_ERROR, "Invalid positive integer for %s: %s", flag, arg);
        return false;
    }
    *out = (size_t)v;
    return true;
}

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);

    RenderOpts opts = {
        .scale_x = 1,
        .scale_y = 1,
        .fold_cols = 1,
        .explicit_out = NULL,
    };
    Targets targets = {0};

    while (argc > 0) {
        const char *flag = nob_shift(argv, argc);
        if (strcmp(flag, "-h") == 0 || strcmp(flag, "--help") == 0) {
            print_usage(program_name);
            nob_da_free(targets);
            return 0;
        } else if (strcmp(flag, "-d") == 0) {
            const char *dir = cmd_value(&argc, &argv, flag);
            if (!dir) {
                nob_da_free(targets);
                return 1;
            }
            nob_da_append(&targets, ((Target){ .kind = TARGET_DIR, .path = dir }));
        } else if (strcmp(flag, "-f") == 0) {
            const char *file = cmd_value(&argc, &argv, flag);
            if (!file) {
                nob_da_free(targets);
                return 1;
            }
            nob_da_append(&targets, ((Target){ .kind = TARGET_FILE, .path = file }));
        } else if (strcmp(flag, "-scale") == 0) {
            size_t k = 1;
            if (!parse_positive_size(&argc, &argv, flag, &k)) {
                nob_da_free(targets);
                return 1;
            }
            opts.scale_x = k;
            opts.scale_y = k;
        } else if (strcmp(flag, "-sx") == 0) {
            if (!parse_positive_size(&argc, &argv, flag, &opts.scale_x)) {
                nob_da_free(targets);
                return 1;
            }
        } else if (strcmp(flag, "-sy") == 0) {
            if (!parse_positive_size(&argc, &argv, flag, &opts.scale_y)) {
                nob_da_free(targets);
                return 1;
            }
        } else if (strcmp(flag, "-fold") == 0) {
            if (!parse_positive_size(&argc, &argv, flag, &opts.fold_cols)) {
                nob_da_free(targets);
                return 1;
            }
        } else if (strcmp(flag, "-out") == 0) {
            opts.explicit_out = cmd_value(&argc, &argv, flag);
            if (!opts.explicit_out) {
                nob_da_free(targets);
                return 1;
            }
        } else {
            nob_log(NOB_ERROR, "Unknown flag %s (use --help for usage)", flag);
            nob_da_free(targets);
            return 1;
        }
    }

    if (opts.explicit_out && targets.count != 1) {
        nob_log(NOB_ERROR, "-out requires exactly one -f <file> target");
        nob_da_free(targets);
        return 1;
    }

    int exit_code = 0;
    for (size_t i = 0; i < targets.count; ++i) {
        if (targets.items[i].kind == TARGET_DIR) {
            if (opts.explicit_out) {
                nob_log(NOB_ERROR, "-out cannot be used with -d <dir>");
                exit_code = 1;
                break;
            }
            nob_log(NOB_INFO, "processing directory %s", targets.items[i].path);
            if (!images_from_directory(targets.items[i].path, &opts)) {
                exit_code = 1;
                break;
            }
        } else {
            nob_log(NOB_INFO, "processing file %s", targets.items[i].path);
            if (!image_from_file(targets.items[i].path, &opts)) {
                exit_code = 1;
                break;
            }
        }
    }

    nob_da_free(targets);
    return exit_code;
}
