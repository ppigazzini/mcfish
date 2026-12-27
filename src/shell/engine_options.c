// Implement the option table and its on-change callbacks. See engine_options.h.

#include "engine_options.h"

#include "../platform/worker_pool.h"

#include "../engine/board/movegen.h"  // MAX_MOVES
#include "../engine/eval/evaluate.h"  // eval_nnue_default_file_name
#include "../engine/search/search.h"
#include "../engine/search/tt.h"
#include "engine_nnue.h"
#include "syzygy_option.h"
#include "uci_output.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static OptionsMap Options;
static char MessageBuf[256];

// ---------------------------------------------------------------------------
// On-change callbacks
//
// Each returns bare text for the info listener, or nullptr for silence, matching
// upstream's std::optional<std::string> OnChange.
// ---------------------------------------------------------------------------

// A table this size cannot be allocated, so there is no engine left to run: upstream
// prints ONE line on stderr and exits 1 from inside TranspositionTable::resize
// (tt.cpp:179-183), and it does so wherever the resize was reached from -- startup or
// a mid-session `setoption`.
//
// mcfish reported it as an `info string` on the option sink and CARRIED ON, which is
// worse than it looks: tt_resize leaves the table at its previous size on failure, so
// the engine kept playing on a table the user did not ask for while a GUI that read
// the info string had no reason to think the option had been refused. The startup path
// (engine.c) already exited; only this one did not, so the two disagreed about how
// fatal the same failure was.
static const char *on_hash(const UciOption *o) {
    const size_t mb = (size_t) strtoul(o->current_value, nullptr, 10);
    if (!search_dirty() && tt_size_mb() == mb)
        return nullptr;
    if (!tt_resize(mb)) {
        fprintf(stderr, "Failed to allocate %zuMB for transposition table.\n", mb);
        // Tear down through the same sequence as `quit` before exiting, exactly as
        // uci.c's terminate_on_critical_error does and for the same reason: the
        // sanitized binary must leave this path leak-clean, or the fuzz gate stops
        // being able to flag a REAL leak. Landing this without the teardown turned
        // the UCI fuzzer red on `Hash value 33554432` -- the advertised max, which
        // tools/uci_fuzz.py sends ON PURPOSE to reach exactly here -- reporting the
        // init-time worker arenas as leaked. Upstream's exit(EXIT_FAILURE) skips its
        // own destructors too, so this diverges only in memory the process was about
        // to abandon.
        search_stop();
        search_shutdown();
        eval_nnue_shutdown();
        exit(EXIT_FAILURE);
    }
    return nullptr;
}

// Clear the table AND the per-game state, as upstream's Engine::search_clear does
// (engine.cpp:172): the button and `ucinewgame` reach the same function.
static const char *on_clear_hash(const UciOption *o) {
    (void) o;
    syzygy_option_reinit();
    search_new_game();
    return nullptr;
}

static const char *on_debug_log_file(const UciOption *o) {
    uci_output_start_logger(o->current_value);
    return nullptr;
}

// Rebuild the worker set. Upstream reaches ThreadPool::set from the same option and
// rebuilds rather than resizes, because a thread must be created on the NUMA node it
// will run on. Owner: upstream `thread.cpp` (ThreadPool::set).
// Report the allocation on success, as upstream's callback does
// (engine.cpp:84-87 -> thread_allocation_information_as_string). The listener
// prefixes `info string`, so return the bare text.
static const char *thread_allocation_string(void) {
    const int n = options_get_int(&Options, "Threads");
    char *const bind = worker_pool_thread_binding_string();
    if (bind != nullptr)
        snprintf(MessageBuf, sizeof MessageBuf,
                 "Using %d thread%s with NUMA node thread binding: %s", n, n > 1 ? "s" : "", bind);
    else
        snprintf(MessageBuf, sizeof MessageBuf, "Using %d thread%s", n, n > 1 ? "s" : "");
    free(bind);
    return MessageBuf;
}

// A pool the host will not build leaves the engine on the PREVIOUS thread count while
// the user believes the option took, which is the same disagreement on_hash above was
// fixed for: upstream makes it fatal from inside the Thread constructor
// (thread.cpp:59-64), printing one line and exiting 1. Before upstream 3512dea6 it did
// not check pthread_create at all and hung forever on a `searching` flag no thread
// would clear; mcfish never had that hang -- thread_spawn has always returned the
// failure and the resize chain has always propagated it -- so what this takes from that
// commit is the verdict, not the check.
//
// The line names the count rather than the cause. The resize returns one bool for two
// distinct failures, a refused thread (RLIMIT_NPROC, a thread quota) and a refused
// allocation, and telling them apart means a cause out of thread_pool_set through
// pool_resize_impl -- more than this commit's change is, and the wording is at least
// not wrong about either.
static const char *on_threads(const UciOption *o) {
    const size_t n = (size_t) strtoul(o->current_value, nullptr, 10);
    if ((search_dirty() || search_threads() != n) && !search_set_threads(n)) {
        fprintf(stderr, "Failed to build %zu search thread(s).\n", n);
        // Tear down exactly as on_hash does, and for its reason: the sanitized binary
        // must leave this path leak-clean or the fuzz gate stops flagging real leaks.
        search_stop();
        search_shutdown();
        eval_nnue_shutdown();
        exit(EXIT_FAILURE);
    }
    return thread_allocation_string();
}

// Install the NUMA topology the next pool binds under, then re-apply the thread count
// so the policy takes effect now. Owner: upstream `numa.h`, engine.cpp:227.
static const char *on_numa_policy(const UciOption *o) {
    if (!search_set_numa_policy(o->current_value)) {
        // Upstream's wording verbatim (engine.cpp:78), and its semantics: the previous
        // config stays installed rather than the engine degrading to no topology.
        snprintf(MessageBuf, sizeof MessageBuf,
                 "NumaPolicy: invalid value '%s', keeping previous config.", o->current_value);
        return MessageBuf;
    }
    (void) search_set_threads((size_t) options_get_int(&Options, "Threads"));

    // Upstream returns the topology AND the allocation, joined by a newline
    // (engine.cpp:79-80); the listener splits it into two info strings.
    char *const cfg = worker_pool_numa_config_string();
    char head[192];
    snprintf(head, sizeof head, "Available processors: %s", cfg != nullptr ? cfg : "");
    free(cfg);

    // Upstream returns the topology AND the allocation joined by a newline
    // (engine.cpp:79-80); the listener splits it into two info strings.
    char tail[192];
    snprintf(tail, sizeof tail, "%s", thread_allocation_string());
    snprintf(MessageBuf, sizeof MessageBuf, "%s\n%s", head, tail);
    return MessageBuf;
}

// Hand a Syzygy option to the module that owns the four of them and the tablebase
// seams. The table has range-checked the value already. Golden: engine.cpp:125-134.
static const char *on_syzygy(const UciOption *o) {
    (void) syzygy_option_set(o->name, o->current_value);
    return nullptr;
}

static const char *on_eval_file(const UciOption *o) {
    engine_nnue_reload(o->current_value);
    // Drop the search state the previous net produced, as upstream follows every
    // load with threads.clear() (engine.cpp:313). The resident net is announced by
    // engine_nnue_report on the next go/perft/eval, so report nothing here.
    search_clear();
    return nullptr;
}

// ---------------------------------------------------------------------------
// Registration
//
// The order below IS the wire order, upstream's registration order in engine.cpp:69
// onward. tools/handshake.golden diffs it byte for byte, so do not reorder.
// ---------------------------------------------------------------------------

enum { SKILL_LOWEST_ELO = 1320, SKILL_HIGHEST_ELO = 3190 };

// Upstream's max(1024, 4 * get_hardware_concurrency()) (engine.cpp:52), ported as
// the expression so the advertised maximum tracks upstream past 256 cores.
int engine_options_max_threads(void) {
    long online = 0;
#if defined(_SC_NPROCESSORS_ONLN)
    online = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    const long scaled = online > 0 ? 4 * online : 0;
    return scaled > 1024 ? (int) scaled : 1024;
}

// Upstream's MaxHashMB = Is64Bit ? 33554432 : 2048 (engine.cpp:51).
int engine_options_max_hash_mb(void) { return sizeof(size_t) >= 8 ? 33554432 : 2048; }

void engine_options_register(void) {
    char elo[16];

    options_clear(&Options);

    options_add(&Options, "Debug Log File", OPTION_STRING, "", 0, 0, on_debug_log_file);
    options_add(&Options, "NumaPolicy", OPTION_STRING, "auto", 0, 0, on_numa_policy);
    options_add(&Options, "Threads", OPTION_SPIN, "1", 1, engine_options_max_threads(), on_threads);
    options_add(&Options, "Hash", OPTION_SPIN, "16", 1, engine_options_max_hash_mb(), on_hash);
    options_add(&Options, "Clear Hash", OPTION_BUTTON, "", 0, 0, on_clear_hash);
    options_add(&Options, "Ponder", OPTION_CHECK, "false", 0, 0, nullptr);
    options_add(&Options, "MultiPV", OPTION_SPIN, "1", 1, MAX_MOVES, nullptr);
    options_add(&Options, "Skill Level", OPTION_SPIN, "20", 0, 20, nullptr);
    options_add(&Options, "Move Overhead", OPTION_SPIN, "10", 0, 5000, nullptr);
    options_add(&Options, "nodestime", OPTION_SPIN, "0", 0, 10000, nullptr);
    options_add(&Options, "UCI_Chess960", OPTION_CHECK, "false", 0, 0, nullptr);
    options_add(&Options, "UCI_LimitStrength", OPTION_CHECK, "false", 0, 0, nullptr);

    snprintf(elo, sizeof elo, "%d", SKILL_LOWEST_ELO);
    options_add(&Options, "UCI_Elo", OPTION_SPIN, elo, SKILL_LOWEST_ELO, SKILL_HIGHEST_ELO,
                nullptr);

    options_add(&Options, "UCI_ShowWDL", OPTION_CHECK, "false", 0, 0, nullptr);
    options_add(&Options, "SyzygyPath", OPTION_STRING, "", 0, 0, on_syzygy);
    options_add(&Options, "SyzygyProbeDepth", OPTION_SPIN, "1", 1, 100, on_syzygy);
    options_add(&Options, "Syzygy50MoveRule", OPTION_CHECK, "true", 0, 0, on_syzygy);
    options_add(&Options, "SyzygyProbeLimit", OPTION_SPIN, "7", 0, 7, on_syzygy);
    options_add(&Options, "EvalFile", OPTION_STRING, eval_nnue_default_file_name(), 0, 0,
                on_eval_file);
}

void engine_options_set_info(void (*emit_info)(const char *message)) {
    options_set_info(&Options, emit_info);
}

OptionsMap *engine_options_map(void) { return &Options; }

int engine_options_get_int(const char *name) { return options_get_int(&Options, name); }

const char *engine_options_get_string(const char *name) {
    return options_get_string(&Options, name);
}

int engine_options_apply(const char *args, char name[OPTION_NAME_MAX]) {
    return options_setoption(&Options, args, name);
}

void engine_options_render(char *buf, size_t buf_len) {
    (void) buf_len;
    options_render(&Options, buf, buf_len);
}
