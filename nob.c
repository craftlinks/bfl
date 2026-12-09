#define NOB_IMPLEMENTATION
#define NOB_STRIP_PREFIX
#include "nob.h"

#include <stdio.h>

// Folders must end with forward slash /
#define BUILD_FOLDER "build/"
#define SRC_FOLDER "./"

#define builder_cc(cmd) \
    cmd_append(cmd, "cc")
#define builder_flags(cmd) \
    cmd_append(cmd, "-Wall", "-Wextra", "-Wswitch-enum", "-O3", "-ggdb", "-I.")
#define builder_output(cmd, output_path) \
    cmd_append(cmd, "-o", output_path)
#define builder_inputs(cmd, ...) \
    cmd_append(cmd, __VA_ARGS__)
#define builder_libs(cmd) \
    cmd_append(cmd, "-lm", "-pthread")

static bool append_pkg_config_flags(Cmd *cmd, const char *pkg_cmd, String_Builder *storage)
{
    FILE *fp = popen(pkg_cmd, "r");
    if (!fp) return false;

    size_t start = storage->count;
    char buf[256];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        da_append_many(storage, buf, n);
    }
    int status = pclose(fp);
    if (status != 0) return false;

    da_append(storage, '\0');
    char *p = storage->items + start;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') *p++ = '\0';
        if (!*p) break;
        cmd_append(cmd, p);
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    }
    return true;
}

int main(int argc, char **argv)
{
    NOB_GO_REBUILD_URSELF(argc, argv);

    Cmd cmd = {0};
    String_Builder cflags_buf = {0};
    String_Builder libs_buf = {0};
    const char *program_name = shift(argv, argc);
    (void)program_name;

    if (!mkdir_if_not_exists(BUILD_FOLDER)) return 1;

    // 1. Single-tape cycle detector & variants lab (bf6, bf7, bf8, bf9)
    builder_cc(&cmd);
    builder_flags(&cmd);
    builder_inputs(&cmd, SRC_FOLDER"main.c");
    builder_output(&cmd, BUILD_FOLDER"detect_cycles");
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

    // 2. Two-tape symbiogenesis soup CLI (bf10 / bf7 / ablate, optional Brotli H_high)
    builder_cc(&cmd);
    builder_flags(&cmd);
    bool have_brotli = append_pkg_config_flags(&cmd, "pkg-config --cflags libbrotlienc 2>/dev/null", &cflags_buf);
    if (have_brotli) {
        cmd_append(&cmd, "-DBFL_HAVE_BROTLI=1");
    }
    builder_inputs(&cmd, SRC_FOLDER"soup.c");
    builder_output(&cmd, BUILD_FOLDER"bfl_soup");
    if (have_brotli) {
        append_pkg_config_flags(&cmd, "pkg-config --libs libbrotlienc 2>/dev/null", &libs_buf);
    }
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

    // 3. Live Raylib 2D spatial soup visualizer (bf10)
    builder_cc(&cmd);
    builder_flags(&cmd);
    if (!append_pkg_config_flags(&cmd, "pkg-config --cflags raylib 2>/dev/null", &cflags_buf)) {
        // Fallback: standard system headers in /usr/include
    }
    builder_inputs(&cmd, SRC_FOLDER"soup_view.c");
    builder_output(&cmd, BUILD_FOLDER"bfl_soup_view");
    if (!append_pkg_config_flags(&cmd, "pkg-config --libs raylib 2>/dev/null", &libs_buf)) {
        cmd_append(&cmd, "-lraylib");
    }
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

    // 4. BFL-Stream dedicated 1D research lab (wide tapes, damage cones, hill-climbing)
    builder_cc(&cmd);
    builder_flags(&cmd);
    builder_inputs(&cmd, SRC_FOLDER"bfl_stream_lab.c");
    builder_output(&cmd, BUILD_FOLDER"bfl_stream_lab");
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

    // 5. BFL-Stream frontier experiments (open boundaries, programmable circuits, MAP-Elites)
    builder_cc(&cmd);
    builder_flags(&cmd);
    builder_inputs(&cmd, SRC_FOLDER"bfl_frontier.c");
    builder_output(&cmd, BUILD_FOLDER"bfl_frontier");
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

    da_free(cflags_buf);
    da_free(libs_buf);

    if (argc > 0) {
        const char *command_name = shift(argv, argc);
        if (strcmp(command_name, "run") == 0) {
            cmd_append(&cmd, BUILD_FOLDER "detect_cycles");
            da_append_many(&cmd, argv, argc);
            if (!cmd_run_sync_and_reset(&cmd)) return 1;
        } else if (strcmp(command_name, "soup") == 0) {
            cmd_append(&cmd, BUILD_FOLDER "bfl_soup");
            da_append_many(&cmd, argv, argc);
            if (!cmd_run_sync_and_reset(&cmd)) return 1;
        } else if (strcmp(command_name, "view") == 0) {
            cmd_append(&cmd, BUILD_FOLDER "bfl_soup_view");
            da_append_many(&cmd, argv, argc);
            if (!cmd_run_sync_and_reset(&cmd)) return 1;
        } else {
            nob_log(ERROR, "Unknown command %s (expected `run`, `soup`, or `view`)", command_name);
            return 1;
        }
    }

    return 0;
}
