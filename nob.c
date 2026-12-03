#define NOB_IMPLEMENTATION
#define NOB_STRIP_PREFIX
#include "nob.h"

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

int main(int argc, char **argv)
{
    NOB_GO_REBUILD_URSELF(argc, argv);

    Cmd cmd = {0};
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

    // 2. Two-tape symbiogenesis soup (bf10)
    builder_cc(&cmd);
    builder_flags(&cmd);
    builder_inputs(&cmd, SRC_FOLDER"soup.c");
    builder_output(&cmd, BUILD_FOLDER"bfl_soup");
    builder_libs(&cmd);
    if (!cmd_run_sync_and_reset(&cmd)) return 1;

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
        } else {
            nob_log(ERROR, "Unknown command %s (expected `run` or `soup`)", command_name);
            return 1;
        }
    }

    return 0;
}
