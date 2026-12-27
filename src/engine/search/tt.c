#include "tt.h"

#include "../state/arena_source.h"

#include <string.h>

// Define the singleton tt.h declares. The probe path lives in tt.h so it inlines
// into the node bodies; the allocation, clear and store paths stay here.
//
// Start on the one-cluster fallback below rather than a null table, so the
// per-node paths — probe, prefetch, save — carry no null test. Upstream's probe
// has none (tt.cpp:254): its table always exists. A caller that searches without
// tt_resize runs against this cluster instead of missing every probe.
TTCluster TTFallback[1];
TranspositionTable TT = { .cluster_count = 1, .table = TTFallback, .generation8 = 0 };

// Subtract from a stored depth, saturating at 0 — upstream's `std::max(int(depth8)
// - n, 0)`, commented "guard against racy underflows, default to unoccupied"
// (tt.cpp:121, tt.cpp:146). A wrapping subtract would turn the shallowest entry
// into the deepest one, and would also make a cleared slot read as occupied.
static uint8_t depth_saturating_sub(uint8_t depth8, int32_t n) {
    const int32_t d = (int32_t) depth8 - n;
    return d > 0 ? (uint8_t) d : 0u;
}

bool tt_resize(size_t mb) {
    tt_free();

    const size_t cluster_count = mb * 1024 * 1024 / sizeof(TTCluster);
    if (cluster_count == 0)
        return false;

    // Take the table from the page allocator, the route memory.h prescribes for the
    // engine's big arenas: it hands back a 64-byte-aligned, zeroed block -- a cluster is
    // half a cache line, so 64-byte alignment keeps every cluster line-contained -- and,
    // being a whole-megabyte anonymous mapping, it carries the transparent-huge-page hint
    // that a plain aligned_alloc off the heap does not. The 16 MiB default table is
    // exactly L3-sized and probed on every node, so its TLB footprint is the point.
    TTCluster *const table = ArenaAlloc(cluster_count * sizeof(TTCluster));
    if (!table)
        return false;

    TT.table = table;
    TT.cluster_count = cluster_count;
    tt_clear();
    return true;
}

size_t tt_size_mb(void) { return TT.cluster_count * sizeof(TTCluster) / (1024 * 1024); }

void tt_free(void) {
    if (TT.table != TTFallback)
        ArenaFree(TT.table);
    memset(TTFallback, 0, sizeof TTFallback);
    TT.table = TTFallback;
    TT.cluster_count = 1;
    TT.generation8 = 0;
}

TTClearThreads TTClearPool = { nullptr, nullptr, nullptr, nullptr };

// Carry the span count from the dispatcher to the jobs. Written before any job starts
// and read only after the thread-start handshake, which orders the write ahead of every
// reader.
static size_t ClearSpanCount = 1;

// Zero the INDEX-th of ClearSpanCount disjoint spans. The last span absorbs the
// division remainder, so the spans cover the table exactly.
static void clear_span(void *ctx) {
    const size_t index = (size_t) (uintptr_t) ctx;
    const size_t stride = TT.cluster_count / ClearSpanCount;
    const size_t start = stride * index;
    const size_t len = index + 1 != ClearSpanCount ? stride : TT.cluster_count - start;
    memset(&TT.table[start], 0, len * sizeof(TTCluster));
}

void tt_clear(void) {
    TT.generation8 = 0;

    const size_t threads =
      TTClearPool.thread_count != nullptr ? TTClearPool.thread_count(TTClearPool.ctx) : 1;
    if (threads <= 1 || TT.cluster_count < threads) {
        memset(TT.table, 0, TT.cluster_count * sizeof(TTCluster));
        return;
    }

    ClearSpanCount = threads;
    for (size_t i = 0; i < threads; ++i)
        TTClearPool.run_on_thread(TTClearPool.ctx, i, clear_span, (void *) (uintptr_t) i);
    TTClearPool.wait_all(TTClearPool.ctx);
}

void tt_new_search(void) {
    // Don't overflow into the other bits of gen_bound8 (tt.cpp:240).
    TT.generation8 = (uint8_t) ((TT.generation8 + 1u) & TT_GENERATION_MASK);
}

TTProbeResult tt_probe(Key key) {
    // Use the low 21 bits as the key inside the cluster; the high bits already
    // chose the cluster. TT.table always points at a real table — the one-cluster
    // fallback before any resize — so the probe carries no null test, exactly as
    // upstream's probe carries none (tt.cpp:266).
    TTCluster *const cluster = &TT.table[tt_mul_hi64(key, TT.cluster_count)];
    TTEntry *const tte = cluster->entry;
    const uint64_t key21 = key & TT_KEY_MASK;

    // Compare all three keys at once (tt.cpp:274-281). keyXors is zero in exactly
    // the blocks that match, and the borrow trick sets bit 20 of the FIRST zero
    // block; blocks after it may carry garbage, so only the lowest set bit means
    // anything.
    constexpr uint64_t KeyLsb =
      UINT64_C(1) | (UINT64_C(1) << TT_KEY_BITS) | (UINT64_C(1) << (2 * TT_KEY_BITS));
    constexpr uint64_t KeyMsb = KeyLsb << (TT_KEY_BITS - 1);
    const uint64_t keys = TT_LOAD(cluster->keys);
    const uint64_t key_xors = keys ^ (KeyLsb * key21);
    const uint64_t matches = (key_xors - KeyLsb) & ~key_xors & KeyMsb;

    if (matches != 0) {
        // The match bit is bit 20 of its block, at 20, 41 or 62: >> 4 maps those to
        // 1, 2 and 3 with no divide (tt.cpp:285-286).
        static_assert(TT_KEY_BITS == 21, "the index below assumes 21-bit keys");
        const int32_t i = (int32_t) ((uint32_t) __builtin_ctzll(matches) >> 4) - 1;
        // This gap is the main place for read races. Once tt_entry_read
        // returns, the copy is final, though it may be self-inconsistent.
        // Read depth8 once; it answers both the occupancy test and the
        // entry's stored depth. An unoccupied entry whose key matched answers
        // the empty data, as a miss does (tt.cpp:286).
        const uint8_t depth8 = TT_LOAD(tte[i].depth8);
        if (depth8 != 0)
            return (TTProbeResult) { .found = true,
                                     .data = tt_entry_read(&tte[i], depth8),
                                     .writer = { cluster, i } };
        return (
          TTProbeResult) { .found = false, .data = tt_empty_data(), .writer = { cluster, i } };
    }

    // Pick the entry to replace: the least valuable one, where value is depth
    // minus eight times relative age (tt.cpp:292). Carry the running minimum rather
    // than re-reading the incumbent's fields at every comparison.
    int32_t replace = 0;
    int32_t replace_value = (int32_t) TT_LOAD(tte[0].depth8)
                          - 8 * (int32_t) tt_entry_relative_age(&tte[0], TT.generation8);
    for (int32_t i = 1; i < TT_CLUSTER_SIZE; ++i) {
        const int32_t value = (int32_t) TT_LOAD(tte[i].depth8)
                            - 8 * (int32_t) tt_entry_relative_age(&tte[i], TT.generation8);
        if (replace_value > value) {
            replace = i;
            replace_value = value;
        }
    }

    return (
      TTProbeResult) { .found = false, .data = tt_empty_data(), .writer = { cluster, replace } };
}

void tt_prefetch(Key key) {
    // Read-hint (rw=0), highest temporal locality (locality=3): the cluster is about
    // to be probed and its entries re-read on a hit.
    __builtin_prefetch(&TT.table[tt_mul_hi64(key, TT.cluster_count)], 0, 3);
}

void tt_save(TTWriter writer, Key k, Value v, bool pv, Bound b, int32_t d, Move m, Value ev) {
    TTCluster *const cluster = writer.cluster;
    TTEntry *const entry = &cluster->entry[writer.index];
    const int32_t shift = TT_KEY_BITS * writer.index;
    const uint64_t keys = TT_LOAD(cluster->keys);
    // The stored tag xor the new one: zero when they match, and xoring it back in at
    // the slot's shift turns the stored tag into the new one (tt.cpp:116-119).
    const uint64_t key_diff = ((keys >> shift) ^ k) & TT_KEY_MASK;

    // Preserve the old ttmove if we don't have a new one.
    if (m != MOVE_NONE || key_diff != 0)
        TT_STORE(entry->move16, m);

    // Overwrite less valuable entries, cheapest checks first (tt.cpp:125).
    if (b == BOUND_EXACT || key_diff != 0
        || d - DEPTH_ENTRY_OFFSET + 2 * (int32_t) pv > (int32_t) TT_LOAD(entry->depth8) - 4
        || tt_entry_relative_age(entry, TT.generation8) != 0) {
        TT_STORE(cluster->keys, keys ^ (key_diff << shift));
        TT_STORE(entry->depth8, (uint8_t) (d - DEPTH_ENTRY_OFFSET));
        TT_STORE(entry->gen_bound8, (uint8_t) (TT.generation8 | ((uint8_t) b << TT_BOUND_SHIFT)
                                               | ((uint8_t) pv << TT_PV_SHIFT)));
        TT_STORE(entry->value16, (int16_t) v);
        TT_STORE(entry->eval16, (int16_t) ev);
    }
    // Secondary aging. Important for elementary mate finding. Age a deep, decisive,
    // non-exact entry that this store is NOT overwriting (tt.cpp:142).
    else if ((int32_t) TT_LOAD(entry->depth8) + DEPTH_ENTRY_OFFSET >= 5
             && (Bound) ((TT_LOAD(entry->gen_bound8) & TT_BOUND_MASK) >> TT_BOUND_SHIFT)
                  != BOUND_EXACT) {
        // Keep upstream's inner test whole (tt.cpp:149): the `abs < VALUE_INFINITE`
        // half excludes an entry holding +/-VALUE_INFINITE, and is not the same
        // condition as the else-if above it.
        const Value v16 = (Value) TT_LOAD(entry->value16);
        const Value abs16 = v16 < 0 ? -v16 : v16;
        if (abs16 < VALUE_INFINITE && value_is_decisive(v16))
            TT_STORE(entry->depth8, depth_saturating_sub(entry->depth8, 1));
    }
}

void tt_penalize(TTWriter writer, int32_t penalty) {
    TTEntry *const entry = &writer.cluster->entry[writer.index];
    // Guard against racy underflows, defaulting to "unoccupied" (tt.cpp:175).
    TT_STORE(entry->depth8, depth_saturating_sub(entry->depth8, penalty));
}

int32_t tt_hashfull(int32_t max_age) {
    // Sample the first thousand clusters rather than the whole table: the figure is
    // a UCI display value and a full scan is O(table) on every info line.
    int32_t cnt = 0;
    const size_t limit = TT.cluster_count < 1000 ? TT.cluster_count : 1000;

    for (size_t i = 0; i < limit; ++i)
        for (size_t j = 0; j < TT_CLUSTER_SIZE; ++j) {
            const TTEntry *const entry = &TT.table[i].entry[j];
            if (tt_entry_is_occupied(entry)
                && (int32_t) tt_entry_relative_age(entry, TT.generation8) <= max_age)
                ++cnt;
        }

    return cnt / TT_CLUSTER_SIZE;
}
