#include "movepick.h"

#include "../board/legality.h"

#include "history.h"

#include "../board/attacks.h"
#include "../board/bitboard.h"
#include "../board/movegen.h"
#include "../board/position.h"
#include "../board/types.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __AVX512F__
    #include <immintrin.h>
#endif

// Index the piece values by PIECE, not by PieceType: the capture and evasion
// scorers read `PieceValue[pos.piece_on(to))]` straight off the board, so the
// table repeats for the black half and leaves the two encoding gaps at 0.
enum { PAWN_V = 208, KNIGHT_V = 781, BISHOP_V = 825, ROOK_V = 1276, QUEEN_V = 2538 };
static constexpr int PieceValues[PIECE_NB] = {
    0, PAWN_V, KNIGHT_V, BISHOP_V, ROOK_V, QUEEN_V, 0, 0,
    0, PAWN_V, KNIGHT_V, BISHOP_V, ROOK_V, QUEEN_V, 0, 0,
};

// Weigh a capture by 7 times the captured piece's value, multiplied here as below.
static constexpr int CaptureWeights[PIECE_NB] = {
    0, 7 * PAWN_V, 7 * KNIGHT_V, 7 * BISHOP_V, 7 * ROOK_V, 7 * QUEEN_V, 0, 0,
    0, 7 * PAWN_V, 7 * KNIGHT_V, 7 * BISHOP_V, 7 * ROOK_V, 7 * QUEEN_V, 0, 0,
};

// Weigh a quiet's step out of, or into, the reach of a cheaper piece: 20 times the
// mover's value, multiplied here so the scoring loop does not.
static constexpr int LesserThreatWeights[PIECE_TYPE_NB] = {
    0, 20 * PAWN_V, 20 * KNIGHT_V, 20 * BISHOP_V, 20 * ROOK_V, 20 * QUEEN_V, 0,
};

enum { KIND_CAPTURES = 0, KIND_QUIETS = 1, KIND_EVASIONS = 2 };

enum { GOOD_QUIET_THRESHOLD = -14000 };

// Sort the quiets down to this score per ply of depth. From FULL_QUIET_SORT_DEPTH on that
// is below GOOD_QUIET_THRESHOLD, so every good quiet is in the sorted part.
enum { QUIET_SORT_SCALE = -3560, FULL_QUIET_SORT_DEPTH = 4 };
static_assert(QUIET_SORT_SCALE * FULL_QUIET_SORT_DEPTH <= GOOD_QUIET_THRESHOLD
                && QUIET_SORT_SCALE * (FULL_QUIET_SORT_DEPTH - 1) > GOOD_QUIET_THRESHOLD,
              "the first depth whose sort reaches the good-quiet threshold");

// Return the squares from which PT gives check to the side not to move.
// Read the check squares cached by set_extra_bitboards (position.c). check_squares[KING]
// is 0, so a KING mover (castling is encoded king-captures-rook) reports no direct
// check, as upstream's zero KING entry does.
static Bitboard check_squares(const Position *pos, PieceType pt) {
    return pos->st->check_squares[pt];
}


static inline bool capture_stage(const Position *pos, Move m) {
    return is_capture(pos, m) || move_promotion(m) == QUEEN;
}

// Read one continuation plane at an ALREADY-FLATTENED element index. The six history
// planes a quiet move reads are all indexed at the same [pc][to], and each plane is one
// run of HIST_PIECETO entries, so pc * SQUARE_NB + to names the element directly. Taking
// the flat index as the argument lets the caller compute it once instead of six times:
// clang lowers `row[pc * SQUARE_NB + to]` as `row + pc * 128` plus an index of `to * 2`,
// so the addressing mode carries one term and an add carries the other, once per plane.
static inline int cont_hist_score(const MovePicker *mp, size_t slot, size_t hi) {
    return shared_stat_load(&mp->cont_hist[slot][hi]);
}

// Generate the KIND move list into OUT and fill each entry's ordering value.
// Return the number of moves written.
static size_t score_list(const MovePicker *mp, int kind, ExtMove *out) {
    const Position *pos = mp->pos;
    Histories *h = mp->hist;

    ExtMove *const end = kind == KIND_CAPTURES ? generate_captures(pos, out)
                       : kind == KIND_QUIETS   ? generate_quiets(pos, out)
                                               : generate_evasions(pos, out);
    const size_t count = (size_t) (end - out);

    const Color us = pos->side_to_move;

    // Collect, per moving piece type, the squares attacked by a strictly cheaper
    // enemy piece. Quiet scoring pays for stepping into one and rewards leaving one.
    // The per-type sets are the position's cached threats, which see through our
    // own king (movepick.cpp:197).
    Bitboard threat_by_lesser[PIECE_TYPE_NB] = { 0 };
    // Hoisted for the same reason as the pawn row below, but paid for by the ADDRESSING
    // rather than by the lookup. `pos->st->check_squares[pt]` is two dependent loads off
    // an `st` the move loop has no register left to hold -- the six history planes, the
    // board and the list cursor are already more live pointers than the machine has --
    // so `st` came back off the stack once a move. A local array beside threat_by_lesser
    // is addressed off the frame pointer and the read is one load. The values cannot
    // move: a position does not change while its own move list is scored.
    Bitboard check_square[PIECE_TYPE_NB];
    // Hoisted out of the move loop: the row is a function of the pawn key alone, which
    // does not change while one position's move list is scored, and the lookup masks and
    // scales the key. It was paid once per QUIET move.
    const SharedStat *pawn_row = nullptr;
    // Read the enemy's attacks once for the capture list, which keys its history on
    // whether `to` is attacked (upstream eb0403f1d); an empty list leaves them lazy.
    const Bitboard threats = kind == KIND_CAPTURES && count ? threats_by(pos, ALL_PIECES) : 0;
    if (kind == KIND_QUIETS) {
        threat_by_lesser[PAWN] = 0;
        threat_by_lesser[KNIGHT] = threats_by(pos, PAWN);
        threat_by_lesser[BISHOP] = threat_by_lesser[KNIGHT];
        threat_by_lesser[ROOK] =
          threats_by(pos, KNIGHT) | threats_by(pos, BISHOP) | threat_by_lesser[KNIGHT];
        threat_by_lesser[QUEEN] = threats_by(pos, ROOK) | threat_by_lesser[ROOK];
        threat_by_lesser[KING] = 0;

        pawn_row = pawn_history_row(h, mp->pawn_key);

        for (PieceType pt = NO_PIECE_TYPE; pt < PIECE_TYPE_NB; ++pt)
            check_square[pt] = check_squares(pos, pt);
    }

    for (size_t i = 0; i < count; ++i) {
        const Move m = out[i].move;
        const Square from = move_from(m);
        const Square to = move_to(m);
        const Piece pc = piece_on(pos, from);
        const PieceType pt = type_of_piece(pc);
        const Piece captured = piece_on(pos, to);

        int value = 0;

        if (kind == KIND_CAPTURES) {
            value =
              *capture_entry(h, pc, to, (threats & square_bb(to)) != 0, type_of_piece(captured))
              + CaptureWeights[captured];
        } else if (kind == KIND_QUIETS) {
            const size_t hi = (size_t) pc * SQUARE_NB + (size_t) to;

            const int main_history = h->main_history[(size_t) us * HIST_UINT16 + (size_t) m];
            const int pawn_history = shared_stat_load(&pawn_row[hi]);
            const int continuation_sum = cont_hist_score(mp, 0, hi) + cont_hist_score(mp, 1, hi)
                                       + cont_hist_score(mp, 2, hi) + cont_hist_score(mp, 3, hi)
                                       + cont_hist_score(mp, 5, hi);

            // Both threat tests are the same bit test on the same bitboard, but
            // `b & square_bb(s)` hands clang a VALUE to test where a shift hands it a bit
            // POSITION: from the `to` half it builds `1 << to` and tests that, where the
            // `from` half it already lowers to a `bt`. Written as shifts both are `bt`
            // and the difference falls out of the carry.
            const Bitboard threat = threat_by_lesser[pt];
            const int threat_term = (int) (threat >> from & 1) - (int) (threat >> to & 1);

            value = 2 * main_history + 2 * pawn_history + continuation_sum
                  + LesserThreatWeights[pt] * threat_term;

            // A statement rather than a multiply by the predicate. The short circuit is
            // already a branch, and the product makes its NOT-taken arm materialise a
            // zero and add it -- and that arm is almost every move scored, since the
            // check-square test in front of see_ge is false for the overwhelming
            // majority of quiets.
            if ((check_square[pt] & square_bb(to)) != 0 && see_ge(pos, m, -75))
                value += 16384;
        } else {
            if (capture_stage(pos, m)) {
                value = PieceValues[captured] + (1 << 28);
            } else {
                value = h->main_history[(size_t) us * HIST_UINT16 + (size_t) m]
                      + cont_hist_score(mp, 0, (size_t) pc * SQUARE_NB + (size_t) to);
            }
        }

        out[i].value = value;
    }

    // THE LOW-PLY TERM IS A SECOND PASS over the same list, and the reason is the loop
    // above rather than this one. `ply`, the row it selects and the divisor it forms
    // are all invariant across a move list, but see_ge a few lines up is opaque, so
    // the compiler may not hoist any of them across it and re-derived all three per
    // move. Here there is no call: the row address and the divisor are formed once,
    // and a list scored at a ply past the table pays no test at all.
    //
    // Each move's term is the same value added to the same accumulator with nothing
    // between, so the sum is identical -- the signature is what says so.
    if (kind == KIND_QUIETS && mp->ply < LOW_PLY_HISTORY_SIZE) {
        const int16_t *const low_ply_row = &h->low_ply_history[(size_t) mp->ply * HIST_UINT16];
        const int divisor = 1 + mp->ply;
        for (size_t i = 0; i < count; ++i) {
            out[i].value += 8 * (int) low_ply_row[(size_t) out[i].move] / divisor;
        }
    }

    return count;
}

// Sort the entries whose value is at least LIMIT to the front, in descending
// order, leaving the rest where they are. Entry 0 is tested against LIMIT like any
// other, as upstream's partial_insertion_sort has since acfa0bb74.
#ifdef __AVX512F__
// Sort the first up-to-16 qualifying moves in two 512-bit registers, as upstream's
// MoveSorter does (movepick.cpp:54). Values and moves live in SEPARATE registers so
// an insertion is one masked expand each; `write_sorted` reassembles the 8-byte
// ExtMoves with a permute across the register pair.
//
// The ORDER this produces is the scalar order, exactly -- a difference of one swap
// changes the move loop and therefore the tree, which is what ./build.sh signature
// and arch-determinism gate. mcfish's ExtMove is 8 bytes with `move` at 0 and
// `value` at 4, matching what the reassembly below assumes.
enum { MOVE_SORTER_MAX = 16 };

typedef struct {
    __m512i sorted_values;
    __m512i sorted_moves;
} MoveSorter;

static void splat_extmove(ExtMove m, __m512i *move, __m512i *value) {
    *move = _mm512_set1_epi32((int) (unsigned) m.move);
    *value = _mm512_set1_epi32(m.value);
}

static MoveSorter move_sorter_init(ExtMove first) {
    MoveSorter s;
    splat_extmove(first, &s.sorted_moves, &s.sorted_values);
    // Every lane but the first sorts below any real move.
    s.sorted_values = _mm512_mask_set1_epi32(s.sorted_values, (__mmask16) ~1, INT32_MIN);
    return s;
}

// An empty sorter: every lane sorts below any real move.
static MoveSorter move_sorter_empty(void) {
    return (MoveSorter) { .sorted_values = _mm512_set1_epi32(INT32_MIN),
                          .sorted_moves = _mm512_setzero_si512() };
}

static void move_sorter_insert(MoveSorter *s, ExtMove m) {
    __m512i move, value;
    splat_extmove(m, &move, &value);

    const __mmask16 below = _mm512_cmplt_epi32_mask(s->sorted_values, value);

    // min picks the new score at the insertion point and the previous lane's score after it.
    const __m512i predecessors = _mm512_alignr_epi32(s->sorted_values, value, 15);
    s->sorted_values = _mm512_mask_min_epi32(s->sorted_values, below, value, predecessors);
    s->sorted_moves =
      _mm512_mask_expand_epi32(move, _kadd_mask16(below, (__mmask16) -1), s->sorted_moves);
}

static void move_sorter_write(const MoveSorter *s, ExtMove *moves, size_t count) {
    static_assert(sizeof(ExtMove) == 8, "the reassembly below packs two 32-bit lanes per move");

    // Values and moves are held apart, so interleave them back into ExtMoves.
    const __m512i lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i hi =
      _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);

    for (size_t offset = 0; offset < 16; offset += 8) {
        if (count <= offset)
            break;
        const __m512i ext =
          _mm512_permutex2var_epi32(s->sorted_moves, offset == 0 ? lo : hi, s->sorted_values);
        const size_t store_count = count - offset;
        _mm512_mask_storeu_epi64(moves + offset, (__mmask8) ((1u << store_count) - 1u), ext);
    }
}

    #if defined(__AVX512VBMI__) && defined(__AVX512VBMI2__) && defined(__BMI2__)
        #define MOVEPICK_ROUTE_QUIETS 1
    // Route up to 64 quiets to their final slots at once, as upstream's route_quiets does
    // (movepick.cpp:149, upstream 84420a41c). The moves at or above the limit are the
    // PREFIX: each becomes the key 64 * score - index, so a descending sort of the keys is
    // the insertion sort's order, ties included, and a bitonic network sorts them. The
    // rest are the SUFFIX: the scalar pass moves the entry at the sorted end into each
    // slot it takes a qualifying move from, so a slot's source is found by following that
    // chain, and six compositions of the byte map follow it through 64 slots. Both halves
    // then gather the moves and scores held in registers, so the writes cannot clobber
    // what is still to be read.

    // Return the lanes 0..15 whose index has bit B set, for the merge masks below.
        #define ROUTE_LANES_WITH(b) \
            ((b) == 1 ? 0xAAAA : (b) == 2 ? 0xCCCC : (b) == 4 ? 0xF0F0 : (b) == 8 ? 0xFF00 : 0)
    // Return the lanes that keep the maximum at step S of a length-L merge: those whose
    // index agrees on bits L and S.
        #define ROUTE_MAXIMA(l, s) ((__mmask16) ~(ROUTE_LANES_WITH(l) ^ ROUTE_LANES_WITH(s)))

// Compare-exchange every lane with its partner STEP lanes away. Each shuffle is spelled
// with its own immediate, so the step folds away wherever it is a constant.
[[gnu::always_inline]] static inline __m512i
route_merge_step(__m512i x, int step, __mmask16 maxima) {
    __m512i y;
    if (step == 1)
        y = _mm512_shuffle_epi32(x, _MM_PERM_CDAB);
    else if (step == 2)
        y = _mm512_shuffle_epi32(x, _MM_PERM_BADC);
    else if (step == 4)
        y = _mm512_shuffle_i32x4(x, x, _MM_PERM_CDAB);
    else
        y = _mm512_shuffle_i32x4(x, x, _MM_PERM_BADC);
    return _mm512_mask_max_epi32(_mm512_min_epi32(x, y), maxima, x, y);
}

// Merge runs of LENGTH / 2 into sorted runs of LENGTH: upstream's merge_quiet_keys,
// with its recursion over the step unrolled by hand.
[[gnu::always_inline]] static inline __m512i route_merge(__m512i x, int length) {
    if (length >= 16)
        x = route_merge_step(x, 8, ROUTE_MAXIMA(length, 8));
    if (length >= 8)
        x = route_merge_step(x, 4, ROUTE_MAXIMA(length, 4));
    if (length >= 4)
        x = route_merge_step(x, 2, ROUTE_MAXIMA(length, 2));
    return route_merge_step(x, 1, ROUTE_MAXIMA(length, 1));
}

// Gather the 32-bit lanes SLOTS names from the four-register TABLE.
[[gnu::always_inline]] static inline __m512i
route_gather(const __m512i *table, __m512i slots, int n) {
    __m512i result = _mm512_permutex2var_epi32(table[0], slots, table[1]);
    if (n > 32) {
        const __m512i high = _mm512_permutex2var_epi32(table[2], slots, table[3]);
        result =
          _mm512_mask_mov_epi32(result, _mm512_test_epi32_mask(slots, _mm512_set1_epi32(32)), high);
    }
    return result;
}

static void route_quiets(ExtMove *dst, int n, int limit) {
    static_assert(offsetof(ExtMove, move) == 0 && offsetof(ExtMove, value) == 4,
                  "the deinterleave takes the move from the even lanes and the value from the odd");
    assert(1 < n && n <= 64);

    __m512i scores[4] = { }, moves[4] = { };
    alignas(64) int keys[64 + 16];
    uint64_t selected = 0;
    int count = 0;

    // Bytes 0..63: the identity map, and its low sixteen as the lane indices.
    const __m512i all_squares = _mm512_set_epi8(
      63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53, 52, 51, 50, 49, 48, 47, 46, 45, 44, 43, 42, 41,
      40, 39, 38, 37, 36, 35, 34, 33, 32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18,
      17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
    const __m512i lanes = _mm512_cvtepu8_epi32(_mm512_castsi512_si128(all_squares));
    const __m512i move_lanes = _mm512_slli_epi32(lanes, 1);
    const __m512i value_lanes = _mm512_add_epi32(move_lanes, _mm512_set1_epi32(1));

    for (int i = 0; i < n; i += 16) {
        const __m512i index = _mm512_add_epi32(lanes, _mm512_set1_epi32(i));
        const __mmask16 valid = _mm512_cmplt_epi32_mask(index, _mm512_set1_epi32(n));
        const __m512i lo = _mm512_maskz_loadu_epi64((__mmask8) valid, dst + i);
        const __m512i hi = _mm512_maskz_loadu_epi64((__mmask8) _kshiftri_mask16(valid, 8),
                                                    dst + (i + 8 < n ? i + 8 : n));
        moves[i / 16] = _mm512_permutex2var_epi32(lo, move_lanes, hi);
        const __m512i v = _mm512_permutex2var_epi32(lo, value_lanes, hi);
        const __mmask16 keep = _mm512_mask_cmpge_epi32_mask(valid, v, _mm512_set1_epi32(limit));
        scores[i / 16] = v;
        selected |= (uint64_t) keep << i;

        // A quiet scores at most 624000, so every key fits in 32 bits
        // (64 * 624000 + 63 is about 40M).
        const __m512i key = _mm512_sub_epi32(_mm512_slli_epi32(v, 6), index);
        _mm512_storeu_si512(keys + count, _mm512_maskz_compress_epi32(keep, key));
        count += __builtin_popcount(keep);
    }
    _mm512_storeu_si512(keys + count, _mm512_set1_epi32(INT32_MIN));

    // Suffix: map each slot to the slot its entry comes from.
    __m512i source = _mm512_mask_expand_epi8(all_squares, selected, all_squares);
        #pragma clang loop unroll(full)
    for (int i = 0; i < 6; ++i)
        source = _mm512_permutexvar_epi8(source, source);

    const __m512i unused = _mm512_set1_epi32(INT32_MIN);
    const __m512i reverse = _mm512_sub_epi32(_mm512_set1_epi32(15), lanes);
    __m512i sorted[4] = { unused, unused, unused, unused };

    // Prefix: sort the keys with a bitonic network, merging each block into the ones
    // before it.
    for (int i = 0; i < count; i += 16) {
        __m512i first = route_merge(
          route_merge(route_merge(route_merge(_mm512_load_si512(keys + i), 2), 4), 8), 16);

        for (int j = i / 16; j > 0; --j) {
            const __m512i last = _mm512_permutexvar_epi32(reverse, first);
            const __m512i prev = sorted[j - 1];
            sorted[j] = route_merge(_mm512_min_epi32(prev, last), 16);
            first = route_merge(_mm512_max_epi32(prev, last), 16);
        }
        sorted[0] = first;
    }

    // Combine: a sorted key names its own source slot in its low six bits, and every
    // other slot takes the suffix's.
    for (int i = 0; i < n; i += 16) {
        const __m512i suffix = _mm512_cvtepu8_epi32(_mm512_castsi512_si128(source));
        source = _mm512_shuffle_i32x4(source, source, _MM_SHUFFLE(0, 3, 2, 1));
        const __m512i prefix = sorted[i / 16];
        const __m512i slots = _mm512_mask_sub_epi32(suffix, _mm512_cmpgt_epi32_mask(prefix, unused),
                                                    _mm512_setzero_si512(), prefix);

        const MoveSorter routed = { .sorted_values = route_gather(scores, slots, n),
                                    .sorted_moves = route_gather(moves, slots, n) };
        move_sorter_write(&routed, dst + i, (size_t) (n - i < 16 ? n - i : 16));
    }
}
    #endif
#elif defined(__GNUC__) && defined(__SSE2__)
    #define MOVE_SORTER_RANKED 1
// Sort up to 32 qualifying moves by rank below AVX-512, as upstream's generic-vector
// MoveSorter does (movepick.cpp, upstream 88fe5abc3): gather the moves at or above the
// limit with a branchless filter, then write each to the slot its rank names. A move's
// rank counts the moves scoring above it, plus the earlier ones scoring the same, so ties
// keep their order and the result is the insertion sort's.
enum { MOVE_SORTER_MAX = 32 };

    #ifdef __AVX2__
typedef int SortVec __attribute__((vector_size(32)));
    #else
typedef int SortVec __attribute__((vector_size(16)));
    #endif
enum { SORT_LANES = (int) (sizeof(SortVec) / sizeof(int)) };

// Bound the scores, so that no key overflows, and pad the unused lanes below every key.
enum { MOVE_SORTER_PADDING = -(1 << 25) };

typedef struct {
    int values[MOVE_SORTER_MAX];
    ExtMove moves[MOVE_SORTER_MAX];
} MoveSorter;

static inline void move_sorter_clear(MoveSorter *s) {
    for (int i = 0; i < MOVE_SORTER_MAX; ++i)
        s->values[i] = MOVE_SORTER_PADDING;
}

[[gnu::always_inline]] static inline void
move_sorter_write_ranked(const MoveSorter *s, ExtMove *dst, int n, const int chunks) {
    // The key is value * 32 - index. No two are equal and a tie keeps its order, so one
    // compare a lane ranks a move.
    SortVec keys[MOVE_SORTER_MAX / SORT_LANES];

    for (int k = 0; k < chunks; ++k) {
        SortVec index;
        for (int l = 0; l < SORT_LANES; ++l)
            index[l] = k * SORT_LANES + l;
        memcpy(&keys[k], s->values + k * SORT_LANES, sizeof(SortVec));
        keys[k] = keys[k] * MOVE_SORTER_MAX - index;
    }

    for (int i = 0; i < n; ++i) {
        const int key = s->values[i] * MOVE_SORTER_MAX - i;
        SortVec above = { 0 };

        assert(s->values[i] > MOVE_SORTER_PADDING && s->values[i] < -MOVE_SORTER_PADDING);
        for (int k = 0; k < chunks; ++k)
            above -= (SortVec) (keys[k] > key);

        int rank = 0;
        for (int l = 0; l < SORT_LANES; ++l)
            rank += above[l];

        dst[rank] = s->moves[i];
    }
}

static void move_sorter_write(MoveSorter *s, ExtMove *dst, size_t count) {
    assert(count <= MOVE_SORTER_MAX);

    // The filter wrote one rejected value past the kept ones.
    if (count < MOVE_SORTER_MAX)
        s->values[count] = MOVE_SORTER_PADDING;

    if (count <= 8)
        move_sorter_write_ranked(s, dst, (int) count, 8 / SORT_LANES);
    else if (count <= 16)
        move_sorter_write_ranked(s, dst, (int) count, 16 / SORT_LANES);
    else
        move_sorter_write_ranked(s, dst, (int) count, 32 / SORT_LANES);
}
#endif

// Sort every entry into descending order. Two of the three call sites pass a limit
// no score can fail -- INT32_MIN -- and under it the general form above degenerates:
// `sorted_end` advances on every move, so it tracks `scan` exactly and
// `entries[scan] = entries[++sorted_end]` copies a slot onto itself. clang emits that
// copy: it reloads the eight bytes and stores them back to the address it read them
// from, once per move, and pays the limit test beside it.
//
// The order out is the order in: the ladder starts at `scan`, which is the slot
// `sorted_end` names in the general form, and the vector prefix takes the same
// first min(count, MOVE_SORTER_MAX) moves. ./build.sh signature is what says so --
// one swap of difference moves the move loop and therefore the tree.
static void sort_all(ExtMove *entries, size_t count) {
    if (count == 0)
        return;

    size_t scan = 1;

#ifdef __AVX512F__
    // The general form breaks out when the sorter is full, which under an admitting
    // limit is exactly `scan == MOVE_SORTER_MAX`.
    const size_t vector_count = count < (size_t) MOVE_SORTER_MAX ? count : (size_t) MOVE_SORTER_MAX;
    MoveSorter sorter = move_sorter_init(entries[0]);
    for (; scan < vector_count; ++scan)
        move_sorter_insert(&sorter, entries[scan]);
    move_sorter_write(&sorter, entries, vector_count);
#endif

    for (; scan < count; ++scan) {
        const ExtMove current = entries[scan];

        size_t insert_at = scan;
        while (insert_at != 0 && entries[insert_at - 1].value < current.value) {
            entries[insert_at] = entries[insert_at - 1];
            --insert_at;
        }
        entries[insert_at] = current;
    }
}

static void partial_insertion_sort(ExtMove *entries, size_t count, int limit) {
    if (count <= 1)
        return;

#ifdef MOVEPICK_ROUTE_QUIETS
    // sort_all takes the admitting limit, so every call here can route. A single
    // move is already in place.
    assert(limit != INT32_MIN);
    if (count <= 64) {
        if (count > 1)
            route_quiets(entries, (int) count, limit);
        return;
    }
#endif

    size_t sorted_end = 0;
    size_t scan = 0;

#ifdef __AVX512F__
    // Vector pass over the leading run, then the scalar loop finishes the tail --
    // upstream's shape at movepick.cpp:95.
    MoveSorter sorter = move_sorter_empty();
    for (; scan < count; ++scan) {
        if (entries[scan].value >= limit) {
            if (sorted_end >= (size_t) MOVE_SORTER_MAX)  // sorter full
                break;
            move_sorter_insert(&sorter, entries[scan]);
            entries[scan] = entries[sorted_end++];
        }
    }
    move_sorter_write(&sorter, entries, sorted_end);
#elif defined(MOVE_SORTER_RANKED)
    MoveSorter sorter;
    move_sorter_clear(&sorter);
    for (; scan < count && sorted_end < (size_t) MOVE_SORTER_MAX; ++scan) {
        const bool keep = entries[scan].value >= limit;

        sorter.values[sorted_end] = entries[scan].value;
        sorter.moves[sorted_end] = entries[scan];

        // A kept move's slot takes the entry at the sorted end; a rejected one keeps its
        // own, without a branch.
        entries[scan] = entries[scan + ((sorted_end - scan) & -(size_t) keep)];
        sorted_end += keep;
    }
    move_sorter_write(&sorter, entries, sorted_end);
#endif

    for (; scan < count; ++scan) {
        if (entries[scan].value >= limit) {
            const ExtMove current = entries[scan];
            entries[scan] = entries[sorted_end];

            size_t insert_at = sorted_end++;
            while (insert_at != 0 && entries[insert_at - 1].value < current.value) {
                entries[insert_at] = entries[insert_at - 1];
                --insert_at;
            }
            entries[insert_at] = current;
        }
    }
}

static void init_common(MovePicker *mp, const Position *pos, Histories *h, Move tt_move) {
    mp->pos = pos;
    mp->hist = h;
    mp->pawn_key = 0;
    mp->cont_hist = nullptr;
    mp->ply = 0;
    mp->tt_move = tt_move;
    mp->threshold = 0;
    mp->depth = 0;
    mp->skip_quiets = false;
    // Leave the cursor/span fields (cur, end_cur, end_bad_captures, end_bad_moves)
    // unset, as upstream's constructor does: every stage of
    // movepick_next writes each one before any stage reads it, and movepick_next
    // is an out-of-line call, so a zero-fill here is five stores per picker the
    // optimizer cannot prove dead.
}

void movepick_init(MovePicker *mp,
                   const Position *pos,
                   Histories *h,
                   Key pawn_key,
                   Move tt_move,
                   int depth,
                   int ply,
                   const SharedStat *const *cont_hist) {
    init_common(mp, pos, h, tt_move);
    mp->pawn_key = pawn_key;
    mp->cont_hist = cont_hist;
    mp->ply = ply;
    mp->depth = depth;
}

void movepick_init_probcut(
  MovePicker *mp, const Position *pos, Histories *h, Move tt_move, int threshold) {
    init_common(mp, pos, h, tt_move);
    mp->threshold = threshold;
}

// Return the next entry that is not the TT move, or MOVE_NONE when the current
// span is exhausted.
static Move select_any(MovePicker *mp) {
    while (mp->cur < mp->end_cur) {
        const ExtMove entry = mp->moves[mp->cur++];
        if (entry.move != mp->tt_move)
            return entry.move;
    }
    return MOVE_NONE;
}

// Return the next capture that survives SEE, copying the losing ones into the
// [0, end_bad_moves) prefix for MP_BAD_MOVES to replay later. The prefix never
// overtakes the cursor, so the copy only ever lands on an entry already consumed.
static Move select_good_capture(MovePicker *mp) {
    while (mp->cur < mp->end_cur) {
        const ExtMove entry = mp->moves[mp->cur++];

        if (entry.move != mp->tt_move) {
            if (see_ge(mp->pos, entry.move, -entry.value / 18))
                return entry.move;
            mp->moves[mp->end_bad_moves++] = entry;
        }
    }
    return MOVE_NONE;
}

// Return the next quiet scoring above GOOD_QUIET_THRESHOLD -- upstream's GOOD_QUIET
// filter (movepick.cpp:323). From FULL_QUIET_SORT_DEPTH on every move behind the first
// loser is a loser too, so stop there, with the cursor on it. Below that depth copy each
// loser behind the bad captures, in the order they are met.
static Move select_good_quiet(MovePicker *mp) {
    while (mp->cur < mp->end_cur) {
        const ExtMove entry = mp->moves[mp->cur++];

        if (entry.move != mp->tt_move) {
            if (entry.value > GOOD_QUIET_THRESHOLD)
                return entry.move;
            if (__builtin_expect(mp->depth >= FULL_QUIET_SORT_DEPTH, 1)) {
                --mp->cur;
                break;
            }
            mp->moves[mp->end_bad_moves++] = entry;
        }
    }
    return MOVE_NONE;
}

static Move select_probcut(MovePicker *mp) {
    while (mp->cur < mp->end_cur) {
        const ExtMove entry = mp->moves[mp->cur++];
        if (entry.move != mp->tt_move && see_ge(mp->pos, entry.move, mp->threshold))
            return entry.move;
    }
    return MOVE_NONE;
}

// The four stages that only walk a list. Reached by a range test rather than through
// the jump table, so more than half of the dispatches are a direct branch and the table
// keeps the rest.
//
// Naming them AHEAD of the switch while they were still cases of it does nothing: clang
// folds a test whose target is a case label back into the jump table and emits a
// byte-identical dispatch. They have to LEAVE the switch for the test to survive -- and
// leaving the FUNCTION is what drops the frame, which is the other half of the cost.
static Move walk_lists(MovePicker *mp) {
    if (mp->stage == MP_GOOD_QUIET) {
        const Move walk_move = select_good_quiet(mp);
        if (walk_move != MOVE_NONE)
            return walk_move;

        // Replay the losers: the bad captures, then the bad quiets.
        if (mp->cur < mp->end_cur) {
            // The quiets stay where the sort left them. Move the bad captures up against
            // them, last one first: the slots in front of the cursor are consumed.
            size_t from = mp->end_bad_captures;
            mp->end_bad_captures = mp->cur;
            while (from != 0)
                mp->moves[--mp->cur] = mp->moves[--from];
        } else {
            mp->cur = 0;
            mp->end_cur = mp->end_bad_moves;
        }
        mp->stage = MP_BAD_MOVES;
    }

    // MP_BAD_MOVES, MP_QSEARCH and MP_EVASION take every move left in the span.
    return select_any(mp);
}

// The stages that have no list to walk yet: the TT move, the one that generates the
// first list, and the two that filter a list through see_ge.
//
// It is out of line and never inlined because of what it costs its CALLER to hold. The
// generating arms inline score_list, whose per-list locals -- the threat and check-square
// planes, and the two 512-bit halves of the move sorter above them -- need a 216-byte
// frame and six callee-saved registers at avx512icl. Folding this back into
// movepick_next charges that prologue and epilogue to every call, and more than half of
// them reach nothing but walk_lists.
[[gnu::noinline]] static Move generate_stage(MovePicker *mp) {
    for (;;) {
        switch (mp->stage) {
        case MP_TT :
            mp->stage = MP_INIT_FIRST_STAGE;
            return mp->tt_move;

        case MP_INIT_FIRST_STAGE : {
            mp->cur = 0;
            mp->end_bad_moves = 0;

            const int kind = mp->first_stage == MP_EVASION ? KIND_EVASIONS : KIND_CAPTURES;
            const size_t count = score_list(mp, kind, mp->moves);

            mp->end_cur = count;
            sort_all(mp->moves, count);
            mp->stage = mp->first_stage;
            // Re-dispatch, as upstream's `goto dispatch` does here (movepick.cpp:297):
            // four kinds of picker share this block and each has a different successor,
            // so the successor has to be read back off the stage.
            continue;
        }

        case MP_GOOD_CAPTURE : {
            const Move m = select_good_capture(mp);
            if (m != MOVE_NONE)
                return m;

            mp->end_bad_captures = mp->end_bad_moves;

            if (!mp->skip_quiets) {
                // Score the quiets over the good captures, right behind the bad ones.
                mp->cur = mp->end_bad_moves;
                const size_t count = score_list(mp, KIND_QUIETS, mp->moves + mp->cur);

                mp->end_cur = mp->cur + count;
                partial_insertion_sort(mp->moves + mp->cur, count, QUIET_SORT_SCALE * mp->depth);
                mp->stage = MP_GOOD_QUIET;
                return walk_lists(mp);
            }

            mp->cur = 0;
            mp->end_cur = mp->end_bad_moves;
            mp->stage = MP_BAD_MOVES;
            return select_any(mp);
        }

        // Reached only from the init's re-dispatch: movepick_next sends every later call
        // for these two straight to walk_lists.
        case MP_QSEARCH :
        case MP_EVASION :
            return select_any(mp);

        case MP_PROBCUT :
            return select_probcut(mp);

        default :
            return MOVE_NONE;
        }
    }
}

// Emit one new legal move per call, highest-scoring first, until the list runs out.
//
// Essentially every indirect mispredict this engine pays is the jump table in
// generate_stage. Over a warm game the dispatch is entered several times a node, and
// more than half of those entries ask for one of the four CONSECUTIVE stages that do
// nothing but walk a list, which the range test below answers without reaching it.
Move movepick_next(MovePicker *mp) {
    if ((unsigned) (mp->stage - MP_GOOD_QUIET) <= (unsigned) (MP_EVASION - MP_GOOD_QUIET))
        return walk_lists(mp);

    return generate_stage(mp);
}
