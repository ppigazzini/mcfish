// Implement the weight-row add/sub kernels. See nnue_acc_rowops.h.

#include "nnue_acc_rowops.h"

#include <assert.h>

#include "nnue_architecture.h"
#include "nnue_feature.h"
#include "simd.h"

// Set the lane count for the feature-transformer weight-row add/sub tile, matching
// upstream SIMDTiling's budget of 8 native registers per tile at every x86 tier:
// 8 zmm = 256 u16 lanes on avx512, 8 ymm = 128 on avx2, 8 xmm = 64 on sse. A narrower
// tile re-walks each changed-row list once per extra tile pass, paying the loop
// control and per-row address setup again for the same math. The tile's type and ops
// are reached through width-selected macros so every tier shares one loop body.
#if defined(__AVX512F__)
enum { ROW_TILE_WIDTH = 256 };
    #define RowVecU16 NnueV256u16
    #define row_load nnue_v256u16_load_a
    #define row_store nnue_v256u16_store_a
    #define row_add nnue_v256u16_add
    #define row_sub nnue_v256u16_sub
    #define row_i8_load nnue_v256i8_load_a
    #define row_i8_to_i16 nnue_v256_i8_to_i16
    #define row_i16_as_u16 nnue_v256_i16_as_u16
#elif defined(__AVX2__)
enum { ROW_TILE_WIDTH = 128 };
    #define RowVecU16 NnueV128u16
    #define row_load nnue_v128u16_load_a
    #define row_store nnue_v128u16_store_a
    #define row_add nnue_v128u16_add
    #define row_sub nnue_v128u16_sub
    #define row_i8_load nnue_v128i8_load_a
    #define row_i8_to_i16 nnue_v128_i8_to_i16
    #define row_i16_as_u16 nnue_v128_i16_as_u16
#else
enum { ROW_TILE_WIDTH = 64 };
    #define RowVecU16 NnueV64u16
    #define row_load nnue_v64u16_load_a
    #define row_store nnue_v64u16_store_a
    #define row_add nnue_v64u16_add
    #define row_sub nnue_v64u16_sub
    #define row_i8_load nnue_v64i8_load_a
    #define row_i8_to_i16 nnue_v64_i8_to_i16
    #define row_i16_as_u16 nnue_v64_i16_as_u16
#endif
static_assert(NNUE_HALF_DIMENSIONS % ROW_TILE_WIDTH == 0,
              "NNUE_HALF_DIMENSIONS must be a multiple of ROW_TILE_WIDTH");

// Widen an int8 weight row tile to the int16 accumulator's lane width, carried as
// uint16_t so the accumulation wraps rather than overflowing (see simd.h).
static inline RowVecU16 load_row(const int8_t *w) {
    return row_i16_as_u16(row_i8_to_i16(row_i8_load(w)));
}

// Resolve the address of each row before the tile walk, which visits every row once per
// tile: upstream 3c56285fa lists addresses for the same reason. The four tiles of the
// 512-bit tiers save less than the list costs, so there the walk computes them.
enum { ROWS_RESOLVED = ROW_TILE_WIDTH <= 128 };

static inline void
resolve_rows(const int8_t **at, const uint32_t *rows, size_t row_count, const int8_t *weights) {
    for (size_t r = 0; ROWS_RESOLVED && r < row_count; r++)
        at[r] = weights + (size_t) rows[r] * NNUE_HALF_DIMENSIONS;
}

static inline const int8_t *
row_at(const int8_t *const *at, const uint32_t *rows, size_t r, const int8_t *weights) {
    return ROWS_RESOLVED ? at[r] : weights + (size_t) rows[r] * NNUE_HALF_DIMENSIONS;
}

static void acc_rows_i8(
  bool add, int16_t *target, const uint32_t *rows, size_t row_count, const int8_t *weights) {
    const int8_t *at[NNUE_THREAT_INDEX_CAPACITY];
    resolve_rows(at, rows, row_count, weights);

    for (size_t d = 0; d < NNUE_HALF_DIMENSIONS; d += ROW_TILE_WIDTH) {
        RowVecU16 acc = row_load((const uint16_t *) (target + d));
        for (size_t r = 0; r < row_count; r++) {
            const RowVecU16 w = load_row(row_at(at, rows, r, weights) + d);
            acc = add ? row_add(acc, w) : row_sub(acc, w);
        }
        row_store((uint16_t *) (target + d), acc);
    }
}

// Apply removed and added in ONE tile sweep, as upstream's update_accumulator does: hold the tile
// in a register, subtract every removed row and add every added row into it, then store the
// refreshed tile to BOTH cache_dest (in place) and state_dest before moving on, so the value
// reaches the ply's state slot as a register store rather than a trailing 2KB memcpy.
// Bit-identical however grouped: uint16 wrap addition is associative and commutative.
void nnue_acc_apply_delta_dual(int16_t *cache_dest,
                               int16_t *state_dest,
                               const uint32_t *removed,
                               size_t removed_len,
                               const uint32_t *added,
                               size_t added_len,
                               const int8_t *weights) {
    const int8_t *removed_at[NNUE_PSQ_INDEX_CAPACITY];
    const int8_t *added_at[NNUE_PSQ_INDEX_CAPACITY];
    resolve_rows(removed_at, removed, removed_len, weights);
    resolve_rows(added_at, added, added_len, weights);

    for (size_t d = 0; d < NNUE_HALF_DIMENSIONS; d += ROW_TILE_WIDTH) {
        RowVecU16 acc = row_load((const uint16_t *) (cache_dest + d));
        for (size_t r = 0; r < removed_len; r++)
            acc = row_sub(acc, load_row(row_at(removed_at, removed, r, weights) + d));
        for (size_t r = 0; r < added_len; r++)
            acc = row_add(acc, load_row(row_at(added_at, added, r, weights) + d));
        row_store((uint16_t *) (cache_dest + d), acc);
        row_store((uint16_t *) (state_dest + d), acc);
    }
}

void nnue_acc_apply_hybrid_delta(int16_t *target,
                                 const int16_t *source,
                                 int16_t *new_entry,
                                 const int16_t *old_entry,
                                 const uint32_t *new_removed,
                                 size_t new_removed_len,
                                 const uint32_t *new_added,
                                 size_t new_added_len,
                                 const uint32_t *thr_removed,
                                 size_t thr_removed_len,
                                 const uint32_t *thr_added,
                                 size_t thr_added_len,
                                 const int8_t *psq_weights,
                                 const int8_t *thr_weights) {
    const int8_t *new_removed_at[NNUE_PSQ_INDEX_CAPACITY];
    const int8_t *new_added_at[NNUE_PSQ_INDEX_CAPACITY];
    const int8_t *thr_removed_at[NNUE_THREAT_INDEX_CAPACITY];
    const int8_t *thr_added_at[NNUE_THREAT_INDEX_CAPACITY];
    resolve_rows(new_removed_at, new_removed, new_removed_len, psq_weights);
    resolve_rows(new_added_at, new_added, new_added_len, psq_weights);
    resolve_rows(thr_removed_at, thr_removed, thr_removed_len, thr_weights);
    resolve_rows(thr_added_at, thr_added, thr_added_len, thr_weights);

    for (size_t d = 0; d < NNUE_HALF_DIMENSIONS; d += ROW_TILE_WIDTH) {
        RowVecU16 acc = row_load((const uint16_t *) (new_entry + d));
        for (size_t i = 0; i < new_removed_len; i++) {
            acc = row_sub(acc, load_row(row_at(new_removed_at, new_removed, i, psq_weights) + d));
        }
        for (size_t i = 0; i < new_added_len; i++) {
            acc = row_add(acc, load_row(row_at(new_added_at, new_added, i, psq_weights) + d));
        }
        // The destination king's cache entry now describes the live board: store it
        // before the tile picks up terms that belong to this ply alone.
        row_store((uint16_t *) (new_entry + d), acc);

        // The previous ply's combined accumulation carries the threat/pair rows this
        // move mostly keeps, plus PSQ rows bucketed on the OLD king square and block.
        // Subtracting the old cache entry, already brought up to date, removes exactly
        // those, leaving the new entry's rows already added above.
        acc = row_add(acc, row_load((const uint16_t *) (source + d)));
        acc = row_sub(acc, row_load((const uint16_t *) (old_entry + d)));

        for (size_t i = 0; i < thr_removed_len; i++) {
            acc = row_sub(acc, load_row(row_at(thr_removed_at, thr_removed, i, thr_weights) + d));
        }
        for (size_t i = 0; i < thr_added_len; i++) {
            acc = row_add(acc, load_row(row_at(thr_added_at, thr_added, i, thr_weights) + d));
        }
        row_store((uint16_t *) (target + d), acc);
    }
}

void nnue_acc_accumulate_rows_i8(int16_t *target,
                                 const uint32_t *rows,
                                 size_t row_count,
                                 const int8_t *weights) {
    acc_rows_i8(true, target, rows, row_count, weights);
}

// Port upstream's incremental update_accumulator: ONE combined accumulator (PSQ +
// Threats), loaded per tile once into a register, with both feature sets' removed/added weight
// rows applied in-register, then stored once. Integer add/sub commute under two's-complement
// wrap, so the final tile value equals
// source + Σpsq_added − Σpsq_removed + Σthr_added − Σthr_removed regardless of order.
static inline __attribute__((always_inline)) void combined_delta(int16_t *target,
                                                                 const int16_t *source,
                                                                 const uint32_t *psq_removed,
                                                                 size_t psq_removed_len,
                                                                 const uint32_t *psq_added,
                                                                 size_t psq_added_len,
                                                                 const uint32_t *thr_removed,
                                                                 size_t thr_removed_len,
                                                                 const uint32_t *thr_added,
                                                                 size_t thr_added_len,
                                                                 const int8_t *psq_weights,
                                                                 const int8_t *thr_weights) {
    // Peel the PSQ lists' first row and make the second conditional, as upstream's
    // apply_psq_features<sign, Incremental> does. Both callers of this function are the
    // incremental step, and psq_changed_indices routes at most four diff sites into the
    // two lists -- `from` and `remove_sq` one way, `to` and `add_sq` the other -- so each
    // list holds one row or two, never none and never three. A count the compiler cannot
    // see costs a test and a taken branch per tile for a trip count that is always one or
    // two; peeled, the first row's load issues with no control dependency ahead of it.
    assert(psq_removed_len == 1 || psq_removed_len == 2);
    assert(psq_added_len == 1 || psq_added_len == 2);

    const int8_t *thr_removed_at[NNUE_THREAT_INDEX_CAPACITY];
    const int8_t *thr_added_at[NNUE_THREAT_INDEX_CAPACITY];
    resolve_rows(thr_removed_at, thr_removed, thr_removed_len, thr_weights);
    resolve_rows(thr_added_at, thr_added, thr_added_len, thr_weights);

    for (size_t d = 0; d < NNUE_HALF_DIMENSIONS; d += ROW_TILE_WIDTH) {
        RowVecU16 acc = row_load((const uint16_t *) (source + d));
        acc =
          row_sub(acc, load_row(psq_weights + (size_t) psq_removed[0] * NNUE_HALF_DIMENSIONS + d));
        if (psq_removed_len > 1) {
            acc = row_sub(
              acc, load_row(psq_weights + (size_t) psq_removed[1] * NNUE_HALF_DIMENSIONS + d));
        }
        acc =
          row_add(acc, load_row(psq_weights + (size_t) psq_added[0] * NNUE_HALF_DIMENSIONS + d));
        if (psq_added_len > 1) {
            acc = row_add(acc,
                          load_row(psq_weights + (size_t) psq_added[1] * NNUE_HALF_DIMENSIONS + d));
        }
        for (size_t i = 0; i < thr_removed_len; i++) {
            acc = row_sub(acc, load_row(row_at(thr_removed_at, thr_removed, i, thr_weights) + d));
        }
        for (size_t i = 0; i < thr_added_len; i++) {
            acc = row_add(acc, load_row(row_at(thr_added_at, thr_added, i, thr_weights) + d));
        }
        row_store((uint16_t *) (target + d), acc);
    }
}

void nnue_acc_apply_combined_delta(int16_t *target,
                                   const int16_t *source,
                                   const uint32_t *psq_removed,
                                   size_t psq_removed_len,
                                   const uint32_t *psq_added,
                                   size_t psq_added_len,
                                   const uint32_t *thr_removed,
                                   size_t thr_removed_len,
                                   const uint32_t *thr_added,
                                   size_t thr_added_len,
                                   const int8_t *psq_weights,
                                   const int8_t *thr_weights) {
    // One body for each pair of PSQ counts, upstream's 428d7c76b: 1 and 1 for a quiet move or a
    // promotion, 2 and 1 for a capture, 1 and 2 for a capture walked backward, 2 and 2 for
    // castling. A tile of 256 lanes leaves so few tests that the extra bodies cost more than
    // they save.
    if (ROW_TILE_WIDTH > 128) {
        combined_delta(target, source, psq_removed, psq_removed_len, psq_added, psq_added_len,
                       thr_removed, thr_removed_len, thr_added, thr_added_len, psq_weights,
                       thr_weights);
    } else if (psq_removed_len == 1) {
        if (psq_added_len == 1) {
            combined_delta(target, source, psq_removed, 1, psq_added, 1, thr_removed,
                           thr_removed_len, thr_added, thr_added_len, psq_weights, thr_weights);
        } else {
            combined_delta(target, source, psq_removed, 1, psq_added, 2, thr_removed,
                           thr_removed_len, thr_added, thr_added_len, psq_weights, thr_weights);
        }
    } else if (psq_added_len == 1) {
        combined_delta(target, source, psq_removed, 2, psq_added, 1, thr_removed, thr_removed_len,
                       thr_added, thr_added_len, psq_weights, thr_weights);
    } else {
        combined_delta(target, source, psq_removed, 2, psq_added, 2, thr_removed, thr_removed_len,
                       thr_added, thr_added_len, psq_weights, thr_weights);
    }
}
