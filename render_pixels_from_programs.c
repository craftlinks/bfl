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

typedef struct {
    NSV *items;
    size_t count;
    size_t capacity;
} Programs;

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

static bool image_from_file(const char *file)
{
    bool ok = false;
    char *im_file = NULL;
    NSB buf = {0};
    Programs programs = {0};
    RGBA32 *pixels = NULL;

    im_file = make_png_path(file);
    if (!im_file) goto defer;

    struct stat st;
    if (stat(im_file, &st) == 0) {
        nob_log(NOB_INFO, "PNG file %s already exists, skipping", im_file);
        ok = true;
        goto defer;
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
    pixels = malloc(height * width * sizeof(RGBA32));
    if (!pixels) {
        nob_log(NOB_ERROR, "Failed to allocate pixel buffer (%zu x %zu)", width, height);
        goto defer;
    }

    nob_log(NOB_INFO, "writing image to pixels (h: %zu, w: %zu)", height, width);

    for (size_t row = 0; row < height; ++row) {
        NSV prog = programs.items[row];
        if (prog.count != width) {
            nob_log(NOB_ERROR, "Inconsistent program sizes: %zu != %zu", prog.count, width);
            goto defer;
        }
        RGBA32 *dst_row = pixels + row * width;
        for (size_t col = 0; col < width; ++col) {
            unsigned char ch = (unsigned char)prog.data[col];
            RGBA32 c = instruction_colors[ch];
            if (c.a == 0) {
                nob_log(NOB_ERROR, "UNKNOWN INSTRUCTION '%c' (0x%02x) in %s at row %zu col %zu",
                        ch, ch, file, row, col);
                goto defer;
            }
            dst_row[col] = c;
        }
    }

    if (!stbi_write_png(im_file, (int)width, (int)height, 4, pixels, (int)(width * sizeof(RGBA32)))) {
        nob_log(NOB_ERROR, "Failed to write PNG file %s", im_file);
        goto defer;
    }

    nob_log(NOB_INFO, "found %zu programs", height);
    nob_log(NOB_INFO, "generated image file for %s", file);
    ok = true;

defer:
    free(pixels);
    free(im_file);
    nob_da_free(programs);
    nob_da_free(buf);
    return ok;
}

static bool images_from_directory(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        nob_log(NOB_ERROR, "Could not open directory %s", dir);
        return false;
    }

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

        bool success = image_from_file(full_path);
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

int main(int argc, char **argv)
{
    const char *program_name = nob_shift(argv, argc);
    (void)program_name;

    while (argc > 0) {
        const char *flag = nob_shift(argv, argc);
        if (strcmp(flag, "-d") == 0) {
            const char *dir = cmd_value(&argc, &argv, flag);
            if (!dir) return 1;
            nob_log(NOB_INFO, "processing directory %s", dir);
            if (!images_from_directory(dir)) return 1;
        } else if (strcmp(flag, "-f") == 0) {
            const char *file = cmd_value(&argc, &argv, flag);
            if (!file) return 1;
            nob_log(NOB_INFO, "processing file %s", file);
            if (!image_from_file(file)) return 1;
        } else {
            nob_log(NOB_ERROR, "Unknown flag %s (expected -d <dir> or -f <file>)", flag);
            return 1;
        }
    }

    return 0;
}
