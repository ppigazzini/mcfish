// Implement the resident-net policy. See engine_nnue.h.

#include "engine_nnue.h"

#include "../engine/eval/evaluate.h"
#include "../platform/worker_pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The directory the binary was launched from, with its trailing separator.
static char RootDirectory[512];

// The last file we tried to load, kept so engine_nnue_verify can name it.
static char WantedFile[256];

static bool NetOk = false;
static void (*EmitLine)(const char *line) = nullptr;
static void (*EmitInfo)(const char *message) = nullptr;

void engine_nnue_set_output(void (*emit_line)(const char *line)) { EmitLine = emit_line; }

void engine_nnue_set_info(void (*emit_info)(const char *message)) { EmitInfo = emit_info; }

void engine_nnue_set_root(const char *argv0) {
    RootDirectory[0] = '\0';
    if (argv0 == nullptr)
        return;
    const char *slash = strrchr(argv0, '/');
    if (slash == nullptr)
        return;
    const size_t len = (size_t) (slash - argv0) + 1;
    if (len >= sizeof RootDirectory)
        return;
    memcpy(RootDirectory, argv0, len);
    RootDirectory[len] = '\0';
}

void engine_nnue_reload(const char *eval_file) {
    snprintf(WantedFile, sizeof WantedFile, "%s", eval_file);
    NetOk = eval_nnue_load(RootDirectory, eval_file);
}

void engine_nnue_report(void) {
    if (!EmitLine)
        return;
    char line[512];
    snprintf(line, sizeof line, "info string %s", eval_nnue_status());
    EmitLine(line);
}

// Announce the export on the PLAIN line sink, not the info one: upstream writes every
// outcome with sync_cout, so a GUI sees a bare line rather than `info string`.
void engine_nnue_export(const char *filename) {
    if (EmitLine != nullptr)
        EmitLine(eval_nnue_export(filename));
}

// Report where each NUMA node's copy of the net is, the lines upstream prints after the
// net summary (Engine::verify_network). A node no thread is bound to has none.
//
// Upstream says `Shared memory.` where it maps the net for every process on the host.
// mcfish has no such mapping, so its copies are `Local memory.`: the count and the shape
// of the lines are upstream's, the word is this engine's own.
static void report_copies(void) {
    for (size_t node = 0; node < worker_pool_numa_node_count(); ++node) {
        char line[80];
        snprintf(line, sizeof line, "info string Network replica %zu: %s", node + 1,
                 eval_net_is_on_node(node) ? "Local memory." : "No allocation.");
        EmitLine(line);
    }
}

// Refuse to run without a usable net, as upstream does (nnue/network.cpp:165-187,
// reached from `go`, `perft` and `eval`). The message is upstream's five lines
// verbatim, including the file name and the download URL.
void engine_nnue_verify(void) {
    if (NetOk) {
        if (EmitLine != nullptr)
            report_copies();
        return;
    }

    // Report through the INFO sink, not stderr. Upstream hands the whole block to
    // print_info_string (nnue/network.cpp:187 -> uci.cpp:55), which splits it and
    // prefixes each line with `info string` on stdout. A GUI reads stdout; writing a
    // fatal diagnostic to stderr unprefixed means it sees nothing at all before the
    // engine exits.
    char msg[1024];
    snprintf(msg, sizeof msg,
             "ERROR: Network evaluation parameters compatible with the engine must be "
             "available.\n"
             "ERROR: The network file %s was not loaded successfully.\n"
             "ERROR: The UCI option EvalFile might need to specify the full path, including "
             "the directory name, to the network file.\n"
             "ERROR: The default net can be downloaded from: "
             "https://tests.stockfishchess.org/api/nn/%s\n"
             "ERROR: The engine will be terminated now.",
             WantedFile, eval_nnue_default_file_name());
    if (EmitInfo != nullptr)
        EmitInfo(msg);
    exit(EXIT_FAILURE);
}
