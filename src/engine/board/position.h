// Own the transitions of the board: set, make and unmake, plus what only they can
// answer. The records they work on are in position_types.h.
//
// The split matters. `Position` holds what a move rewrites in place (the boards,
// the side to move); `StateInfo` holds what a move cannot recompute cheaply on
// the way back (the captured piece, the castling rights, the Zobrist key). Undo
// restores by popping a StateInfo, never by recomputing — so any field added to
// StateInfo must be written by pos_do_move before the recursion, or unmake will
// restore a stale value.

#ifndef MCFISH_POSITION_H
#define MCFISH_POSITION_H

#include "attacks.h"
#include "bitboard.h"
#include "position_types.h"
#include "types.h"

// Build the Zobrist tables. Call once, after bitboards_init.
void position_init(void);

// Set POS from a FEN record, anchoring its state chain at SI.
// Return false and leave POS unspecified when the record is malformed.
[[nodiscard]] bool pos_set(Position *pos, const char *fen, bool chess960, StateInfo *si);

// Set a position and, on failure, report why in upstream's words. `reason` may be
// nullptr, in which case this is exactly pos_set. The string is a literal with
// static lifetime; the caller does not own it.
[[nodiscard]] bool
pos_set_reason(Position *pos, const char *fen, bool chess960, StateInfo *si, const char **reason);

// Write POS's FEN into BUF (needs >= 128 bytes).
void pos_fen(const Position *pos, char *buf);

// Write the colour-reversed form of FEN into OUT (needs >= 128 bytes): ranks in
// reverse order, every piece and castling letter swapping case, and the
// en-passant rank mirrored. Return false and leave OUT unspecified when FEN has
// no board field to reverse. Purely textual -- the caller re-parses the result,
// as upstream's Position::flip ends by re-`set`ting it.
[[nodiscard]] bool pos_flip_fen(const char *fen, char *out);

// Render POS as an ASCII board plus the FEN and key, as UCI `d` prints it.
void pos_pretty(const Position *pos, char *buf, int buf_len);

// Make M, pushing NEW_ST onto the state chain and writing the move's NNUE deltas
// into DP and DTS. Both out-parameters are required: they are the slots
// nnue_acc_stack_push hands out, so the make-move writes through into the
// accumulator's arena and nothing is copied. Callers with no accumulator pass
// `&pos->scratch_dp` and `&pos->scratch_dts`.
//
// GIVES_CHECK selects the new checkers set, exactly as upstream's parameter does
// (position.cpp:815,1038): zero when false, one attackers scan when true. It is
// TRUSTED, never re-derived — it must equal pos_gives_check(pos, m) on the
// pre-move position, and a wrong value corrupts the child's checkers and every
// evasion/movegen decision below it.
// HISTORY is the worker's history block, or null. Non-null means "this make is a
// search make": the child's four correction bundles and its pawn-history row are
// prefetched from INSIDE the make, at the point the keys become final, which is where
// upstream issues them (position.cpp:978-982). It is a hint and changes no value; a
// caller with no search behind it -- perft, the root builder, the tablebase PV walk --
// passes null and pays nothing. The child's transposition cluster is prefetched by
// the search before the make (search_do_move), and only there.
//
// Issuing them here rather than after the make is the whole point. Everything the
// make still has to do afterwards -- the checkers scan, set_extra_bitboards, the
// repetition walk -- is lead time the memory system gets for free, and a prefetch
// issued after the make returns has none of it.
//
// Forward-declared rather than included: the search zone owns the block's layout,
// and all the make does with it is compute five addresses.
typedef struct Histories Histories;

// Hash the halfmove clock into K past move 14, so a position reached with a
// different rule50 count cannot reuse a TT entry the rule invalidates. Upstream
// keeps this on Position (position.h:326); the search reads it through
// `adjust_key50`, and `d` prints it.
static inline Key pos_adjust_key50_of(Key k, int rule50) {
    if (rule50 < 14)
        return k;
    const Key seed = (Key) ((rule50 - 14) / 8);
    // Shifted clear of bit 0, the side to move (position.h:327).
    return k ^ (seed * 6364136223846793005ULL + 1442695040888963407ULL) << 1;
}

void pos_do_move(Position *pos,
                 Move m,
                 StateInfo *new_st,
                 bool gives_check,
                 DirtyPiece *dp,
                 DirtyThreats *dts,
                 Histories *history);
void pos_undo_move(Position *pos, Move m);

// Approximate the key the position would have AFTER M, cheaply enough to prefetch its
// TT cluster before the make. Models the from/to/captured psq toggles and the side
// flip only: castling, en passant and promotion keys are left wrong, so for those rare
// moves the prefetch lands on an unused line -- harmless, it is only a hint. Applies
// the rule50 key adjustment for the post-move counter (upstream prefetch_key /
// adjust_key50<true>).
Key pos_prefetch_key(const Position *pos, Move m);

// Flip the side to move without touching a piece. DP and DTS are filled with the
// empty delta, so the incremental accumulator step is a no-op rather than a read of
// a stale ply's diff.
void pos_do_null_move(Position *pos, StateInfo *new_st, DirtyPiece *dp, DirtyThreats *dts);
void pos_undo_null_move(Position *pos);

// Legality, the check test and the static exchange evaluation live in
// legality.h: they are questions ABOUT a position rather than transitions of one.

// Return the set of pieces of either color attacking S, given OCCUPIED.
Bitboard pos_attackers_to_occ(const Position *pos, Square s, Bitboard occupied);

// Fill POS's threat sets, which marks them filled. A cache fill, not a change of
// position, which is why it takes the position const: it writes only through `st`.
void pos_compute_threats(const Position *pos);

// Return the squares the side not to move attacks with PT, or with every piece at
// ALL_PIECES -- upstream Position::threats_by (position.h:311).
//
// Computed on FIRST READ, as upstream's are. A node that never generates -- a TT
// cutoff, a stand-pat, a pruned leaf -- never reads them, and those are most of the
// nodes a make reaches, so the make pays for them only where a generator does.
static inline Bitboard threats_by(const Position *pos, PieceType pt) {
    if (!pos->st->threats[ALL_PIECES])
        pos_compute_threats(pos);
    return pos->st->threats[pt];
}

// Count the non-pawn material of C in centipawn-equivalent units.
Value pos_non_pawn_material(const Position *pos, Color c);

#endif  // MCFISH_POSITION_H
