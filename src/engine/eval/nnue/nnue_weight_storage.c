// Define _GNU_SOURCE before any header: madvise and MADV_HUGEPAGE are GNU
// extensions, and without it the constant is undefined and the huge-page hint
// below compiles away into a fallback that looks clean and does nothing.
#ifndef _GNU_SOURCE
    #define _GNU_SOURCE
#endif

#include "nnue_weight_storage.h"

#include "nnue_architecture.h"
#include "nnue_common.h"

#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
    #include <sys/mman.h>
#endif

#define NNUE_NAME_MAX 256

// Name the net in memory, as EvalFile spells it. The load path owns it.
static char NnCurrent[NNUE_NAME_MAX + 1];
static size_t NnCurrentLen = 0;

static NnueLayerStackTable LayerStackTable;

void nnue_set_layer_stack_table(const NnueLayerStackTable *table) { LayerStackTable = *table; }

const NnueLayerStackTable *nnue_layer_stack_table(void) { return &LayerStackTable; }

// Hold the inference storage. The parse writes the weights straight here;
// inference reads from the same memory.
static NnueWeights Loaded;
static size_t FtLen = 0;

// Hold the copy each NUMA node reads, by node. `Copies[0]` is `Loaded` once node 0 has
// its own, and null means the node has none.
static NnueWeights **Copies = nullptr;
static size_t CopyCount = 0;

// Return N uninitialised bytes aligned to the cache line, or nullptr. Round the
// request up to the alignment: aligned_alloc wants a size the alignment divides.
//
// Do not zero the block. A successful parse writes every byte a reader can
// reach: the four feature-transformer sections butt-join on 64-byte multiples
// with no padding between them, the layer biases are written linearly, and the
// layer weight scramble is a bijection on [0, n). Zeroing here would fault in
// and dirty the whole ~106 MB arena once just for the parse to overwrite every
// byte of it again — pure startup dead work. A FAILED parse leaves unwritten
// garbage, exactly as it left unread zeroes before: the loaded-state name is
// not set, so the verify gate refuses to search either way.
// Ask for transparent huge pages on blocks large enough to be worth one. The
// threat feature weights alone are ~62 MB and are indexed by a scattered feature
// row on every accumulator update, so at 4 KiB pages the walk spans roughly
// fifteen thousand TLB entries. The hint is advisory -- the kernel may decline,
// and it is a no-op where MADV_HUGEPAGE does not exist -- so it can only change
// performance, never a value. Alignment must be raised to the huge-page boundary
// for the kernel to be able to honour it at all.
//
// NOT VERIFIED ON THIS HOST. The WSL2 kernel here returns success from madvise and
// then backs nothing: AnonHugePages reads 0 for this process and for every other
// process on the system, with THP set to [madvise]. So the benefit is unmeasured,
// not measured-and-zero, and no throughput claim rests on it. It is here because
// upstream makes the call and because [madvise] means a process that
// does NOT ask is guaranteed to get nothing.
enum { HUGE_PAGE_SIZE = 2u << 20, HUGE_PAGE_MIN_BLOCK = 1u << 20 };

static uint8_t *aligned_uninit(size_t n) {
    if (n == 0)
        return nullptr;

    const bool huge = n >= HUGE_PAGE_MIN_BLOCK;
    const size_t align = huge ? (size_t) HUGE_PAGE_SIZE : (size_t) NNUE_CACHE_LINE_SIZE;
    const size_t total = NNUE_CEIL_TO_MULTIPLE(n, align);
    uint8_t *block = aligned_alloc(align, total);
    if (block == nullptr)
        return nullptr;

#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (huge)
        (void) madvise(block, total, MADV_HUGEPAGE);
#endif

    return block;
}

void nnue_set_loaded_state(const char *current, size_t current_len) {
    const size_t cl = current_len < NNUE_NAME_MAX ? current_len : NNUE_NAME_MAX;
    memcpy(NnCurrent, current, cl);
    NnCurrent[cl] = '\0';
    NnCurrentLen = cl;
}

bool nnue_equal_current_name(const char *target, size_t target_len) {
    return target_len == NnCurrentLen && memcmp(NnCurrent, target, target_len) == 0;
}

uint8_t *nnue_ft_storage(size_t n) {
    if (n == 0)
        return nullptr;
    if (Loaded.ft != nullptr && FtLen != n) {
        free(Loaded.ft);
        Loaded.ft = nullptr;
        FtLen = 0;
    }
    if (Loaded.ft == nullptr) {
        Loaded.ft = aligned_uninit(n);
        if (Loaded.ft == nullptr)
            return nullptr;
        FtLen = n;
    }
    return Loaded.ft;
}

uint8_t *nnue_layer_storage(size_t bucket, size_t idx, NnueLayerPart part, size_t n) {
    if (bucket >= NNUE_LAYER_STACKS || idx >= NNUE_LAYERS_PER_STACK || n == 0)
        return nullptr;
    uint8_t **slot = &Loaded.layers[bucket][idx][part];
    if (*slot == nullptr)
        *slot = aligned_uninit(n);
    return *slot;
}

// ---- one copy per NUMA node ---------------------------------------------------

// Free the blocks of NET, not the record itself.
static void weights_release(NnueWeights *net) {
    free(net->ft);
    for (size_t bucket = 0; bucket < NNUE_LAYER_STACKS; ++bucket)
        for (size_t idx = 0; idx < NNUE_LAYERS_PER_STACK; ++idx)
            for (size_t part = 0; part < NNUE_LAYER_PARTS; ++part)
                free(net->layers[bucket][idx][part]);
    *net = (NnueWeights) { 0 };
}

static bool block_copy(uint8_t **dst, const uint8_t *src, size_t n) {
    if (src == nullptr)
        return true;
    if (*dst == nullptr)
        *dst = aligned_uninit(n);
    if (*dst == nullptr)
        return false;
    memcpy(*dst, src, n);
    return true;
}

// Write the loaded net into NET, allocating the blocks NET lacks.
static bool weights_copy(NnueWeights *net) {
    bool ok = block_copy(&net->ft, Loaded.ft, FtLen);
    for (size_t bucket = 0; bucket < NNUE_LAYER_STACKS; ++bucket)
        for (size_t idx = 0; idx < NNUE_LAYERS_PER_STACK; ++idx) {
            uint8_t *const *src = Loaded.layers[bucket][idx];
            uint8_t **dst = net->layers[bucket][idx];
            ok = ok
              && block_copy(&dst[NNUE_LAYER_BIASES], src[NNUE_LAYER_BIASES],
                            nnue_layer_biases_bytes(idx))
              && block_copy(&dst[NNUE_LAYER_WEIGHTS], src[NNUE_LAYER_WEIGHTS],
                            nnue_layer_weights_bytes(idx));
        }
    return ok;
}

const NnueWeights *nnue_weights_loaded(void) { return &Loaded; }

const NnueWeights *nnue_weights_on_node(size_t node) {
    if (node < CopyCount && Copies[node] != nullptr)
        return Copies[node];

    if (node >= CopyCount) {
        NnueWeights **grown = realloc(Copies, (node + 1) * sizeof *grown);
        if (grown == nullptr)
            return nullptr;
        for (size_t i = CopyCount; i <= node; ++i)
            grown[i] = nullptr;
        Copies = grown;
        CopyCount = node + 1;
    }

    NnueWeights *net = calloc(1, sizeof *net);
    if (net == nullptr)
        return nullptr;
    if (!weights_copy(net)) {
        weights_release(net);
        free(net);
        return nullptr;
    }
    if (node == 0) {
        weights_release(&Loaded);
        Loaded = *net;
        free(net);
        net = &Loaded;
    }
    Copies[node] = net;
    return net;
}

bool nnue_weights_are_on_node(size_t node) {
    return node == 0 || (node < CopyCount && Copies[node] != nullptr);
}

bool nnue_weights_refresh_copies(void) {
    bool ok = true;
    for (size_t node = 1; node < CopyCount; ++node)
        if (Copies[node] != nullptr)
            ok = weights_copy(Copies[node]) && ok;
    return ok;
}

void nnue_weights_drop_copies(void) {
    for (size_t node = 1; node < CopyCount; ++node)
        if (Copies[node] != nullptr) {
            weights_release(Copies[node]);
            free(Copies[node]);
        }
    free(Copies);
    Copies = nullptr;
    CopyCount = 0;
}

void nnue_weight_storage_free(void) {
    nnue_weights_drop_copies();
    weights_release(&Loaded);
    FtLen = 0;
    LayerStackTable = (NnueLayerStackTable) { 0 };
    NnCurrent[0] = '\0';
    NnCurrentLen = 0;
}
