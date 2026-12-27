// The policy switches (system / hardware / none / explicit string) that replace the live
// topology, and the calls that place threads and work over it. A cohesive unit over the
// numa_config_* API in numa.c. Golden: upstream `numa.h`.

#include "numa.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// ---- the policy switches -----------------------------------------------------

static void install(NumaConfig *live, const NumaConfig *cfg) {
    numa_config_destroy(live);
    *live = *cfg;
}

void numa_set_system(NumaConfig *live) {
    NumaConfig cfg;
    if (!numa_config_from_system(&cfg, true))
        return;  // keep the previous topology rather than dropping to none on OOM
    install(live, &cfg);
}

void numa_set_hardware(NumaConfig *live) {
    // Read the topology WITHOUT the process affinity mask, as upstream's `hardware` does
    // (engine.cpp:227). This is the one thing that separates it from `system`: a run
    // pinned to half the box reports the whole box here.
    NumaConfig cfg;
    if (!numa_config_from_system(&cfg, false))
        return;
    cfg.custom_affinity = true;  // numa.h:657 -- opting out of the mask IS a custom config
    install(live, &cfg);
}

void numa_set_none(NumaConfig *live) {
    // "none" means one node holding every processor, to bind nothing.
    // Ignore the affinity mask, as upstream's default-constructed NumaConfig does
    // (numa.h:535) -- it adds the range 0..hardware_concurrency-1 unconditionally.
    NumaConfig cfg;
    if (!numa_config_from_system_single(&cfg, false))
        return;
    install(live, &cfg);
}

bool numa_set_from_string(NumaConfig *live, const char *s, size_t len) {
    NumaConfig cfg;
    if (!numa_config_from_string(&cfg, s, len))
        return false;
    install(live, &cfg);
    return true;
}

// ---- placement ---------------------------------------------------------------

size_t
numa_distribute_threads_among_nodes(const NumaConfig *cfg, size_t requested, size_t *out_nodes) {
    if (!numa_config_distribute_threads(cfg, requested, out_nodes)) {
        // Degrade to node 0 rather than abort a search on OOM.
        memset(out_nodes, 0, requested * sizeof *out_nodes);
    }
    return cfg->node_count > 1 ? cfg->node_count : 1;
}

// Carry one execute-on-node request to the throwaway thread that runs it.
typedef struct {
    const NumaConfig *config;
    size_t node;
    void (*callback)(void *ctx);
    void *callback_ctx;
} ExecuteOnNodeJob;

static void *execute_on_node_entry(void *arg) {
    const ExecuteOnNodeJob *job = (const ExecuteOnNodeJob *) arg;
    // Upstream ends the process on a refused binding (numa.h:838-860); so does the
    // pool's own bind_and_build_job.
    if (!numa_config_bind_current_thread(job->config, job->node))
        exit(EXIT_FAILURE);
    job->callback(job->callback_ctx);
    return nullptr;
}

void numa_execute_on_node(const NumaConfig *cfg,
                          size_t node,
                          void (*callback)(void *ctx),
                          void *callback_ctx) {
    // Run on a THROWAWAY thread and join it, as upstream's execute_on_numa_node does
    // (numa.h:957). The binding is the point of the call, and it must not survive the
    // call: binding the caller instead confines whoever asked -- the UCI thread during a
    // pool rebuild -- to one node's CPUs for the rest of the process, and every later
    // allocation it makes then first-touches that one node.
    ExecuteOnNodeJob job = { cfg, node, callback, callback_ctx };

    pthread_t handle;
    if (pthread_create(&handle, nullptr, execute_on_node_entry, &job) != 0) {
        // Fall back to running unbound on the caller rather than skipping the work: the
        // callback is a construction step, and its absence is a null reference later,
        // where a wrongly-placed allocation is only slower.
        callback(callback_ctx);
        return;
    }

    (void) pthread_join(handle, nullptr);
}
