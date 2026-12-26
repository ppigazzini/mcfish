// Own the per-move threat deltas the NNUE `full_threats` feature set consumes: the
// packed DirtyThreat word, the bounded list a single make/unmake fills, and the
// ray-pass geometry the discovered-threat scan needs.
//
// A DirtyThreat is one (attacker, attacked) pair that appeared or disappeared
// because a piece landed on or left a square. The scalar path records EXACTLY the
// pairs the feature indexer encodes: its filters (can_slider_threat, and the
// per-piece-type masks on `threatened`) drop the combinations the index mapping
// sends out of range and the accumulator then discards. The ray-space path below
// filters the direct pairs the same way but not the discovered ones, as upstream's
// does: a rook's discovered threat on a queen, or a discovery the moving piece
// hides again on arrival, is recorded and then dropped or cancelled by the
// accumulator. Adding a pair here that upstream rejects moves the eval.
//
// The list is bounded at 96 and never checked. A non-castling move changes at most
// (8 + 16) * 3 + 8 = 80 features and a castling move at most (5 + 1 + 3 + 9) * 2 =
// 36, so 80 bounds it; the remaining 16 slots exist so an unmasked vector store
// near the end of the list stays in bounds (Stockfish types.h:334).
//
// Golden: `Stockfish/src/position.cpp:1183` (Position::update_piece_threats),
// `Stockfish/src/types.h:309` (DirtyThreat), and
// `Stockfish/src/nnue/features/full_threats.cpp` (what the pairs must contain).
//
// `DirtyThreats` itself, its packed-word offsets and its accessors live in
// `types.h`: this header names `Position`, `position.h` names `DirtyThreats`, and
// the record depends on neither. That is upstream's split exactly.

#ifndef MCFISH_THREATS_H
#define MCFISH_THREATS_H

#include <stddef.h>

#include "attacks.h"
#include "position_types.h"
#include "types.h"

// Compute the threat updates in RAY SPACE at avx512icl, as upstream does under
// USE_AVX512ICL (position.cpp:1201, upstream fe7fd5b10). The board around a focus
// square is permuted into eight rays of eight bytes, a knight square first in each,
// so the closest piece on every ray, the threats it makes or takes, and the sliders
// a vacated square discovers are each a handful of byte-mask operations with no
// branch per piece. permutexvar_epi8 needs VBMI and compress_epi8 needs VBMI2.
#if defined(__AVX512VBMI__) && defined(__AVX512VBMI2__)
    #define MCFISH_THREAT_RAYSPACE 1
#endif

// Build the ray-pass table, and the ray-space permutations where they are used.
// Call once, after attacks_init and before any position exists.
void threats_init(void);

// Return the ray pass of S1 through S2: from s1's empty-board attacks along the line,
// the squares at or beyond s2, with s1 removed from the occupancy. Zero when the
// two squares are not aligned.
Bitboard ray_pass_bb(Square s1, Square s2);

// Append to DTS every threat pair that PC on S creates (PUT_PIECE) or destroys.
//
// Call this with POS already holding the OTHER side of the transition: for a
// removal, before the boards are updated; for a placement, after. That ordering is
// what makes `occupied` correct for both directions.
//
// Two entry points, one per discovered-threat scan, as upstream instantiates
// `update_piece_threats<true>` and `<false>` (position.cpp:1194) and names the
// instantiation at each call site. `_ray` is the one the mover takes when it
// leaves or fills a square on the board (remove/put/move); `_no_ray` is the
// in-place swap-piece path, where the occupancy does not change and no ray can be
// discovered -- there `directSliders` are folded into the incoming list instead.
//
// NEITHER IS `noinline`. Upstream's are ordinary functions its link-time optimizer
// inlines into `put_piece`, `move_piece` and `do_move` at most call sites while
// keeping both symbols for the rest; forbidding that here bought each variant its
// own register allocation and charged a call plus the spills around it to every
// piece touch in every make.
//
// NO_RAYS suppresses a discovered threat whose ray covers the whole given set:
// pass `from | to` for the two halves of a piece move, so the piece's own vacated
// and occupied squares do not register as a discovery, and all-ones otherwise.
void threats_update_piece_ray(
  const Position *pos, Piece pc, bool put_piece, Square s, DirtyThreats *dts, Bitboard no_rays);

void threats_update_piece_no_ray(
  const Position *pos, Piece pc, bool put_piece, Square s, DirtyThreats *dts, Bitboard no_rays);

// The no-ray scan with the slider pair supplied. The one caller that scans a square TWICE
// -- the capture-and-promote swap, which records the piece leaving and the piece arriving
// on one square -- pays two `both_attacks_bb(s, occupied)` for a pair neither scan can
// tell apart: every set either of them reads is masked by an attack set computed FROM s,
// and no attack set from s contains s, so "s is empty" and "s holds pc" are the same
// board to both. Adjacency alone does not reach it -- neither compiler
// common-subexpressions the lookup across the stores the first scan makes into the dirty
// list -- so the pair is passed rather than recomputed.
void threats_update_piece_no_ray_at(const Position *pos,
                                    Piece pc,
                                    bool put_piece,
                                    Square s,
                                    DirtyThreats *dts,
                                    Bitboard no_rays,
                                    DualAttacks slider_attacks);

#ifdef MCFISH_THREAT_RAYSPACE
// Record the threats a move of PC from FROM to TO changes, and make the move on BOARD:
// the vacated and the occupied square are each scanned once, against the board before
// and after the move, as upstream's update_piece_threats_on_move does
// (position.cpp:1306). The caller updates the bitboards; TO must be empty.
void threats_update_on_move(
  Piece board[SQUARE_NB], Piece pc, Square from, Square to, DirtyThreats *dts);

// Record the threats replacing OLD_PC with PC on S changes, and make the swap on BOARD,
// as upstream's update_piece_threats_on_mutate does (position.cpp:1356). The occupancy
// does not change, so no ray is discovered. The caller updates the bitboards and counts.
void threats_update_on_mutate(
  Piece board[SQUARE_NB], Piece old_pc, Piece pc, Square s, DirtyThreats *dts);
#endif

#endif  // MCFISH_THREATS_H
