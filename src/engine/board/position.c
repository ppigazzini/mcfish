#include "position.h"

#include "../search/history.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "movegen.h"
#include "repetition.h"
#include "threats.h"
#include "zobrist.h"

void position_init(void) {
    // The key tables and their draw order belong to zobrist.c, which owns the one
    // seeded PRNG in the engine. Everything downstream of a key -- the TT, the
    // repetition table, the bench signature, every golden -- is a function
    // of that draw order, so it lives in exactly one place.
    zobrist_init();

    // Build the repetition table from the keys just drawn, here and only here: it is a
    // pure function of the psq and side keys, and repetition.h requires it be
    // filled after them. Skipping it leaves the table all zeros, which makes
    // pos_upcoming_repetition answer "no" for every position it is asked about
    // (upstream position.cpp: Position::init).
    repetition_init(Zobrist_psq, Zobrist_side);
}

// Toggle PC on SQ in the auxiliary keys. XOR is its own inverse, so the same call
// adds and removes — do_move pairs one call per square a piece leaves or enters.
// Mirrors compute_key's classification exactly; if one changes, both must.
static void toggle_aux_keys(StateInfo *st, Piece pc, Square sq) {
    const PieceType pt = type_of_piece(pc);

    if (pt == PAWN) {
        st->pawn_key ^= Zobrist_psq[pc][sq];
    } else {
        st->non_pawn_key[color_of_piece(pc)] ^= Zobrist_psq[pc][sq];
        if (pt != KING && pt <= BISHOP)
            st->minor_piece_key ^= Zobrist_psq[pc][sq];
    }
}

// Mutate the boards, recording the threat delta into DTS when it is non-null.
//
// The threat call sits on the side of the board update that leaves `occupied`
// describing the OTHER half of the transition: before the boards change for a
// removal, after for a placement. That ordering is what makes the discovered-threat
// scan see the right occupancy in each direction, so it is not free to move.
// Golden: Stockfish/src/position.h:383-437.

// ABLATION, never a build mode (build.sh MCFISH_NO_THREAT_RECORD): drop the per-square
// SCAN that fills the dirty-threat record, and nothing else. pos_do_move still opens the
// record -- clears it, stamps `us`/`prev_ksq`, snapshots the pawn pairs -- so every
// structure downstream stays well-formed and the only thing removed is the work being
// priced. Valid ONLY under MCFISH_ACC_REFRESH_ONLY, which rebuilds the accumulator from
// the board and so reads no record; without it the threat features would be updated from
// a delta nobody wrote, which measures a different engine rather than the same one doing
// less bookkeeping.
#ifdef MCFISH_NO_THREAT_RECORD
    #ifndef MCFISH_ACC_REFRESH_ONLY
        #error "MCFISH_NO_THREAT_RECORD requires MCFISH_ACC_REFRESH_ONLY: the record is read"
    #endif
    #define THREATS_RECORD_RAY(...) ((void) 0)
    #define THREATS_RECORD_NO_RAY(...) ((void) 0)
    #define THREATS_RECORD_NO_RAY_AT(...) ((void) 0)
#else
    #define THREATS_RECORD_RAY(...) threats_update_piece_ray(__VA_ARGS__)
    #define THREATS_RECORD_NO_RAY(...) threats_update_piece_no_ray(__VA_ARGS__)
    #define THREATS_RECORD_NO_RAY_AT(...) threats_update_piece_no_ray_at(__VA_ARGS__)
    // At avx512icl a move and a swap record in ray space, through their own entry points
    // (threats.h). The ablation keeps the scalar flow, whose recording it compiles out.
    #ifdef MCFISH_THREAT_RAYSPACE
        #define POSITION_THREAT_RAYSPACE 1
    #endif
#endif

static void put_piece(Position *pos, Piece pc, Square s, DirtyThreats *dts) {
    pos->board[s] = pc;
    pos->by_type[ALL_PIECES] |= square_bb(s);
    pos->by_type[type_of_piece(pc)] |= square_bb(s);
    pos->by_color[color_of_piece(pc)] |= square_bb(s);
    pos->piece_count[pc]++;

    if (dts)
        THREATS_RECORD_RAY(pos, pc, true, s, dts, ALL_SQUARES_BB);
}

static void remove_piece(Position *pos, Square s, DirtyThreats *dts) {
    const Piece pc = pos->board[s];

    if (dts)
        THREATS_RECORD_RAY(pos, pc, false, s, dts, ALL_SQUARES_BB);

    pos->by_type[ALL_PIECES] ^= square_bb(s);
    pos->by_type[type_of_piece(pc)] ^= square_bb(s);
    pos->by_color[color_of_piece(pc)] ^= square_bb(s);
    pos->board[s] = NO_PIECE;
    pos->piece_count[pc]--;
}

static void move_piece(Position *pos, Square from, Square to, DirtyThreats *dts) {
    const Piece pc = pos->board[from];
    const Bitboard fromto = square_bb(from) | square_bb(to);

#ifdef POSITION_THREAT_RAYSPACE
    // Both squares in one pass, which also makes the move on the board.
    if (dts) {
        pos->by_type[ALL_PIECES] ^= fromto;
        pos->by_type[type_of_piece(pc)] ^= fromto;
        pos->by_color[color_of_piece(pc)] ^= fromto;
        threats_update_on_move(pos->board, pc, from, to, dts);
        return;
    }
#endif

    // Pass `from | to` as the no-rays mask so the mover's own vacated and occupied
    // squares do not register as a discovery.
    if (dts)
        THREATS_RECORD_RAY(pos, pc, false, from, dts, fromto);

    pos->by_type[ALL_PIECES] ^= fromto;
    pos->by_type[type_of_piece(pc)] ^= fromto;
    pos->by_color[color_of_piece(pc)] ^= fromto;
    pos->board[from] = NO_PIECE;
    pos->board[to] = pc;

    if (dts)
        THREATS_RECORD_RAY(pos, pc, true, to, dts, fromto);
}

// Replace the piece on S in place — the capture-and-promote square. The occupancy
// is unchanged across the swap, so no ray can be discovered: pass compute_ray=false
// and let the direct sliders fold into the incoming list instead.
static void swap_piece(Position *pos, Square s, Piece pc, DirtyThreats *dts) {
    const Piece old = pos->board[s];

#ifdef POSITION_THREAT_RAYSPACE
    // One scan of the unchanged occupancy records both pieces and makes the swap.
    if (dts) {
        pos->by_type[type_of_piece(old)] ^= square_bb(s);
        pos->by_color[color_of_piece(old)] ^= square_bb(s);
        pos->by_type[type_of_piece(pc)] ^= square_bb(s);
        pos->by_color[color_of_piece(pc)] ^= square_bb(s);
        pos->piece_count[old]--;
        pos->piece_count[pc]++;
        threats_update_on_mutate(pos->board, old, pc, s, dts);
        return;
    }
#endif

    remove_piece(pos, s, nullptr);
    put_piece(pos, pc, s, nullptr);

    // Both scans read the same board. Everything either of them reads off the position is
    // masked by an attack set computed FROM s, and no attack set from s contains s, so
    // the one bit the two orders disagree on cannot reach either result -- which is what
    // lets the scans move behind the swap and share one slider lookup between them.
    if (dts) {
        // maybe_unused: the MCFISH_NO_THREAT_RECORD ablation compiles the two scans out.
        [[maybe_unused]] const DualAttacks slider_attacks =
          both_attacks_bb(s, pos->by_type[ALL_PIECES]);
        THREATS_RECORD_NO_RAY_AT(pos, old, false, s, dts, ALL_SQUARES_BB, slider_attacks);
        THREATS_RECORD_NO_RAY_AT(pos, pc, true, s, dts, ALL_SQUARES_BB, slider_attacks);
    }
}

Bitboard pos_attackers_to_occ(const Position *pos, Square s, Bitboard occupied) {
    // Both ray sets in one pass, as upstream's attackers_to does (position.cpp:645).
    const DualAttacks slider_attacks = both_attacks_bb(s, occupied);
    return (PawnAttacksBB[BLACK][s] & pieces_cp(pos, WHITE, PAWN))
         | (PawnAttacksBB[WHITE][s] & pieces_cp(pos, BLACK, PAWN))
         | (PseudoAttacks[KNIGHT][s] & pos->by_type[KNIGHT])
         | (slider_attacks.rook & (pos->by_type[ROOK] | pos->by_type[QUEEN]))
         | (slider_attacks.bishop & (pos->by_type[BISHOP] | pos->by_type[QUEEN]))
         | (PseudoAttacks[KING][s] & pos->by_type[KING]);
}

// Fill blockers[c] with the pieces standing between C's king and an enemy slider,
// and pinners[c] with those sliders. A blocker may be either color: an enemy
// blocker is the one that can discover a check by moving away.
static void slider_blockers(const Position *pos, Color c, Bitboard *blockers, Bitboard *pinners) {
    const Square ksq = king_square(pos, c);
    const Color them = flip_color(c);
    *blockers = 0;
    *pinners = 0;

    // Consider only sliders that would attack ksq on an empty board.
    Bitboard snipers =
      ((PseudoAttacks[ROOK][ksq] & (pos->by_type[ROOK] | pos->by_type[QUEEN]))
       | (PseudoAttacks[BISHOP][ksq] & (pos->by_type[BISHOP] | pos->by_type[QUEEN])))
      & pieces_c(pos, them);
    const Bitboard occupancy = pieces(pos) ^ snipers;

    while (snipers) {
        const Square sniper_sq = pop_lsb(&snipers);
        // BetweenBB includes the sniper's own square, but `occupancy` already has
        // every sniper removed, so the AND strips it — no explicit XOR needed,
        // exactly as upstream update_slider_blockers (position.cpp:628) relies on.
        const Bitboard b = BetweenBB[ksq][sniper_sq] & occupancy;

        // Exactly one piece in the way makes a pin; two or more block each other.
        if (b && !bb_more_than_one(b)) {
            *blockers |= b;
            if (b & pieces_c(pos, c))
                *pinners |= square_bb(sniper_sq);
        }
    }
}

// Return the attacks of C's PT pieces through OCCUPIED -- upstream's xattacks_by
// (position.h:295). Pawns resolve as a set in two shifts; the other types walk
// piece by piece.
static inline Bitboard xattacks_by(const Position *pos, PieceType pt, Color c, Bitboard occupied) {
    if (pt == PAWN)
        return pawn_attacks_bb(c, pieces_cp(pos, c, PAWN));

    Bitboard threats = 0;
    Bitboard attackers = pieces_cp(pos, c, pt);
    while (attackers)
        threats |= attacks_bb(pt, pop_lsb(&attackers), occupied);
    return threats;
}

// Upstream Position::compute_threats (position.cpp:487).
void pos_compute_threats(const Position *pos) {
    const Color them = flip_color(pos->side_to_move);
    const Bitboard xocc = pieces(pos) ^ pieces_cp(pos, pos->side_to_move, KING);
    Bitboard *const threats = pos->st->threats;
    threats[PAWN] = xattacks_by(pos, PAWN, them, xocc);
    threats[KNIGHT] = xattacks_by(pos, KNIGHT, them, xocc);
    threats[BISHOP] = xattacks_by(pos, BISHOP, them, xocc);
    threats[ROOK] = xattacks_by(pos, ROOK, them, xocc);
    threats[QUEEN] = xattacks_by(pos, QUEEN, them, xocc);
    threats[KING] = xattacks_by(pos, KING, them, xocc);
    threats[ALL_PIECES] = threats[PAWN] | threats[KNIGHT] | threats[BISHOP] | threats[ROOK]
                        | threats[QUEEN] | threats[KING];
}

static void set_extra_bitboards(Position *pos) {
    slider_blockers(pos, WHITE, &pos->st->blockers[WHITE], &pos->st->pinners[BLACK]);
    slider_blockers(pos, BLACK, &pos->st->blockers[BLACK], &pos->st->pinners[WHITE]);

    // `st->checkers` is NOT set here. pos_do_move derives it from its gives_check
    // argument — zero on the no-check majority path, one attackers scan otherwise —
    // and pos_set computes it from the board once, exactly as upstream splits the
    // work between Position::do_move (position.cpp:1038) and set_state (:493).

    // Cache the check squares for the enemy king once here, so movepick scoring and
    // search_gives_check read a bitboard per move instead of rebuilding the slider
    // rings with magic lookups (upstream Position::set_extra_bitboards, position.cpp:479).
    const Color them = flip_color(pos->side_to_move);
    const Square tksq = king_square(pos, them);
    const Bitboard occ = pieces(pos);
    pos->st->check_squares[PAWN] = PawnAttacksBB[them][tksq];
    pos->st->check_squares[KNIGHT] = attacks_bb(KNIGHT, tksq, occ);
    // One pass for both, as upstream's set_extra_bitboards does (position.cpp:473).
    const DualAttacks king_slider_attacks = both_attacks_bb(tksq, occ);
    pos->st->check_squares[BISHOP] = king_slider_attacks.bishop;
    pos->st->check_squares[ROOK] = king_slider_attacks.rook;
    pos->st->check_squares[QUEEN] = pos->st->check_squares[BISHOP] | pos->st->check_squares[ROOK];
    pos->st->check_squares[KING] = 0;

    // The threat sets are filled on first read; see threats_by.
    pos->st->threats[ALL_PIECES] = 0;
}

// Recompute every key from the board. do_move maintains them incrementally; this
// is the from-scratch definition both pos_set and the round-trip test compare against.
static Key compute_key(Position *pos) {
    Key k = 0;

    pos->st->pawn_key = 0;
    pos->st->minor_piece_key = 0;
    pos->st->non_pawn_key[WHITE] = 0;
    pos->st->non_pawn_key[BLACK] = 0;
    pos->st->material_key = 0;

    // Hash the material by COUNT, not by square: slot `8 + cnt` of the piece's own
    // Zobrist row, for each of its cnt copies. Offsetting by 8 keeps the slots off
    // the squares a real board uses, so a material key never collides with a
    // position key (Stockfish/src/position.cpp:530).
    for (Piece pc = W_PAWN; pc <= B_KING; ++pc)
        for (int cnt = 0; cnt < pos->piece_count[pc]; ++cnt)
            pos->st->material_key ^= Zobrist_psq[pc][8 + cnt];

    for (Square s = SQ_A1; s <= SQ_H8; ++s) {
        const Piece pc = pos->board[s];
        if (pc == NO_PIECE)
            continue;

        k ^= Zobrist_psq[pc][s];
        const PieceType pt = type_of_piece(pc);

        if (pt == PAWN) {
            pos->st->pawn_key ^= Zobrist_psq[pc][s];
        } else {
            pos->st->non_pawn_key[color_of_piece(pc)] ^= Zobrist_psq[pc][s];
            if (pt != KING && pt <= BISHOP)
                pos->st->minor_piece_key ^= Zobrist_psq[pc][s];
        }
    }

    if (pos->st->ep_square != SQ_NONE)
        k ^= Zobrist_enpassant[file_of(pos->st->ep_square)];

    if (pos->side_to_move == BLACK)
        k ^= Zobrist_side;

    return k ^ Zobrist_castling[pos->st->castling_rights];
}

// Record the rook origin for CR and mark the squares whose vacation clears it, so
// do_move can drop the right by masking on both the from- and to-square.
static void set_castling_right(Position *pos, Color c, Square rfrom) {
    const Square kfrom = king_square(pos, c);
    const CastlingRights cr =
      (CastlingRights) ((c == WHITE ? WHITE_OO : BLACK_OO) << (rfrom < kfrom));

    // ONE RIGHT, ONE ROOK. castling_rook_square holds a single square per right, so
    // a second token resolving to the SAME CastlingRights overwrites it while the
    // first rook keeps its mask bit -- and do_move clears the rights of whatever
    // square a piece leaves, so moving the rook the position had discarded destroyed
    // the right the surviving rook owns. Clear the outgoing rook's bit first.
    // `4k3/8/8/8/8/8/8/RR1K4 w AB - 0 1` then `a1a2` kept the `B` right instead of
    // losing it. Only a malformed castling field reaches this, since a well-formed
    // one names each side once, and pos_is_ok cannot see it: the mask is not among
    // the things it re-derives.
    if (pos->st->castling_rights & cr)
        pos->castling_rights_mask[pos->castling_rook_square[cr]] &= (uint8_t) ~cr;

    pos->st->castling_rights |= cr;
    pos->castling_rights_mask[kfrom] |= cr;
    pos->castling_rights_mask[rfrom] |= cr;
    pos->castling_rook_square[cr] = rfrom;

    // Precompute the path this right needs clear, as upstream does when it sets the
    // right (position.cpp:462). Both movers are excluded: in Chess960 either may
    // already stand on a square the other must cross.
    const Square kto = make_square(cr & (WHITE_OO | BLACK_OO) ? 6 : 2, rank_of(kfrom));
    const Square rto = make_square(cr & (WHITE_OO | BLACK_OO) ? 5 : 3, rank_of(kfrom));
    pos->castling_path[cr] =
      (BetweenBB[rfrom][rto] | BetweenBB[kfrom][kto] | square_bb(kto) | square_bb(rto))
      & ~(square_bb(kfrom) | square_bb(rfrom));
}

// Report WHY a FEN was rejected, in upstream's words.
//
// Upstream does not fall back or ignore: it returns a reason from set() and the UCI
// layer prints it and exits (uci.cpp:684). mcfish silently reset to the start
// position instead, which is worse than a wrong answer -- the engine went on
// answering `go` about a board the operator never asked for, and two goldens were
// generated over it and pinned it.
//
// The messages are upstream's verbatim (position.cpp), because a diagnostic that
// only approximates the reference is not comparable against it.
#define FEN_FAIL(msg) \
    do { \
        if (reason) \
            *reason = (msg); \
        return false; \
    } while (0)

// Three of upstream's messages name the offending character. Format into a static
// buffer: the reason outlives this frame (the shell prints it after the return) and
// a caller never owns it, matching the plain-literal cases above. One position is
// set at a time, so a single buffer cannot be contended.
static char FenFailBuf[64];

#define FEN_FAIL_CH(fmt, ch) \
    do { \
        snprintf(FenFailBuf, sizeof FenFailBuf, (fmt), (ch)); \
        if (reason) \
            *reason = FenFailBuf; \
        return false; \
    } while (0)

static Value compute_non_pawn_material(const Position *pos, Color c);

bool pos_set(Position *pos, const char *fen, bool chess960, StateInfo *si) {
    return pos_set_reason(pos, fen, chess960, si, nullptr);
}

bool pos_set_reason(
  Position *pos, const char *fen, bool chess960, StateInfo *si, const char **reason) {
    memset(pos, 0, sizeof(Position));
    memset(si, 0, sizeof(StateInfo));
    pos->st = si;
    si->ep_square = SQ_NONE;
    pos->chess960 = chess960;

    // A FEN IS A CHARACTER STREAM, not a list of whitespace-separated fields.
    // Upstream sets `ss >> std::noskipws` (position.cpp:213) and reads one character
    // at a time, so every field boundary is exactly the one character that ends it
    // and the character after it already belongs to the next field. Splitting on
    // whitespace instead accepts strings upstream rejects -- `w -K - 0 1` reads `K`
    // as an EN-PASSANT square there and as a castling right here.
    const char *p = fen;
    int f = 0, r = 7, num_pieces = 0;

    for (; *p && !isspace((unsigned char) *p); ++p) {
        if (*p == '/') {
            if (f != 8)
                FEN_FAIL("Invalid FEN. Trying to end rank when not at the end of it.");
            if (r == 0)
                FEN_FAIL("Invalid FEN. Invalid rank reached.");
            f = 0;
            --r;
        } else if (*p >= '0' && *p <= '9') {
            if (*p == '0' || *p == '9')
                FEN_FAIL("Invalid FEN. Invalid number of squares to skip.");
            f += *p - '0';
            if (f > 8)
                FEN_FAIL("Invalid FEN. Invalid file reached.");
        } else {
            const char *hit = strchr(PieceToChar, *p);
            if (!hit || *p == ' ')
                FEN_FAIL_CH("Invalid FEN. Invalid piece: %c", *p);
            if (f >= 8)
                FEN_FAIL("Invalid FEN. Invalid file reached.");
            if (r < 0)
                FEN_FAIL("Invalid FEN. Invalid rank reached.");
            if (++num_pieces > 32)
                FEN_FAIL("Invalid FEN. More than 32 pieces on the board.");
            put_piece(pos, (Piece) (hit - PieceToChar), make_square(f, r), nullptr);
            ++f;
        }
    }
    // The stream running dry inside the board field is upstream's own first error
    // (position.cpp:222-223), and it is reported BEFORE the shape check: `8/8/8` is
    // an unexpected end of stream there, not a half-drawn board.
    if (*p == '\0')
        FEN_FAIL("Invalid FEN. Unexpected end of stream.");
    if (f != 8 || r != 0)
        FEN_FAIL("Invalid FEN. Board state encoding ended but cursor not at end.");

    // A pawn cannot stand on the first or eighth rank -- it would have promoted.
    // Upstream rejects such a FEN before the king check (position.cpp:271-273), and
    // mcfish had no equivalent, so it accepted the position and then hashed it with
    // the promotion-rank Zobrist entries that position_init deliberately ZEROES.
    // Two distinct boards would collide on one key.
    if (pos->by_type[PAWN] & (rank_bb(0) | rank_bb(7)))
        FEN_FAIL("Unsupported position. Pawns on the first or eighth rank.");

    // Exactly one king per side, or every downstream king_square() reads garbage.
    if (count_p(pos, WHITE, KING) != 1 || count_p(pos, BLACK, KING) != 1)
        FEN_FAIL("Unsupported position. Incorrect number of kings.");

    // Reject impossible material per side: more than 8 pawns, or more promoted
    // pieces than the missing pawns could account for (position.cpp:279-289).
    for (int ci = 0; ci < 2; ++ci) {
        const Color c = (Color) ci;
        if (count_p(pos, c, PAWN) > 8)
            FEN_FAIL(c == WHITE ? "Unsupported position. WHITE has more than 8 pawns."
                                : "Unsupported position. BLACK has more than 8 pawns.");
        const int extra_knights = count_p(pos, c, KNIGHT) - 2;
        const int extra_bishops = count_p(pos, c, BISHOP) - 2;
        const int extra_rooks = count_p(pos, c, ROOK) - 2;
        const int extra_queens = count_p(pos, c, QUEEN) - 1;
        const int additional =
          (extra_knights > 0 ? extra_knights : 0) + (extra_bishops > 0 ? extra_bishops : 0)
          + (extra_rooks > 0 ? extra_rooks : 0) + (extra_queens > 0 ? extra_queens : 0);
        if (additional > 8 - count_p(pos, c, PAWN))
            FEN_FAIL(c == WHITE ? "Unsupported position. Too many pieces for WHITE."
                                : "Unsupported position. Too many pieces for BLACK.");
    }

    // The board loop broke ON the separator, which upstream had already extracted:
    // step over exactly that one character, never over a run of them.
    ++p;

    if (*p == '\0')
        FEN_FAIL("Invalid FEN. Unexpected end of stream.");
    if (*p != 'w' && *p != 'b')
        FEN_FAIL_CH("Invalid FEN. Invalid side to move: %c", *p);
    pos->side_to_move = (*p == 'w') ? WHITE : BLACK;
    ++p;
    // One separator is REQUIRED here and it is an error to find anything else
    // (position.cpp:296-297), so `w-` is rejected rather than read as a right.
    if (*p == '\0' || !isspace((unsigned char) *p))
        FEN_FAIL("Invalid FEN. Expected whitespace after side to move.");
    ++p;
    // Resolve each castling right to a ROOK SQUARE, upstream's way (position.cpp).
    //
    // Two things here are not obvious and mcfish had both wrong.
    //
    // First, K/Q do not mean h-file/a-file. They mean "scan inward from that corner
    // and take the FIRST rook, stopping at the king" -- the king must come later
    // than the rook, or the right is not real. Taking msb/lsb of every back-rank
    // rook instead, as mcfish did, grants a kingside right to a rook sitting on the
    // far side of the king: with Kh1 and Ra1, upstream drops the right and mcfish
    // granted it with the a1 rook. That is a legal-move difference, not a message.
    //
    // Second, a right whose king or rook is missing is DROPPED, not an error
    // ("Only apply castling rights if they can be valid"). Only an unrecognised
    // character is an error. mcfish rejected the whole FEN, so a position upstream
    // accepts was refused outright.
    //
    // Third, `-` is a right-hand FIELD TERMINATOR and only in first position
    // (position.cpp:319-323): it ends the castling field, skips the whitespace after
    // it, and hands the cursor to the en-passant field -- so `w -K - 0 1` fails on
    // `K` as an en-passant square. A `-` anywhere else is an unrecognised right and
    // an error, not a separator to skip over.
    int cr_seen = 0;
    while (*p != '\0') {
        if (isspace((unsigned char) *p)) {
            ++p;  // upstream's isspace break, which has already extracted it
            break;
        }
        if (cr_seen == 0 && *p == '-') {
            ++p;
            while (isspace((unsigned char) *p))  // upstream's `ss >> std::ws`
                ++p;
            break;
        }
        if (++cr_seen > 4)
            FEN_FAIL("Invalid FEN. Maximum of 4 castling rights can be specified.");

        const Color c = (*p >= 'a' && *p <= 'z') ? BLACK : WHITE;
        const char t = (char) (*p >= 'a' ? *p - 32 : *p);
        const int back = c == WHITE ? 0 : 7;
        const Piece rook = make_piece(c, ROOK);
        const Piece king = make_piece(c, KING);
        Square rsq = SQ_NONE, ksq = SQ_NONE;

        if (t == 'K' || t == 'Q') {
            const int dir = t == 'K' ? -1 : 1;
            int file = t == 'K' ? 7 : 0;
            // Seven steps: with a castling right available the king is always on
            // files 2..7, so the last square never needs testing.
            for (int i = 0; i < 7; ++i, file += dir) {
                const Piece pc = piece_on(pos, make_square(file, back));
                if (pc == king) {
                    ksq = make_square(file, back);
                    break;
                }
                if (pc == rook && rsq == SQ_NONE)
                    rsq = make_square(file, back);
            }
        } else if (t >= 'A' && t <= 'H') {
            const Square cand = make_square(t - 'A', back);
            if (piece_on(pos, cand) == rook)
                rsq = cand;
            for (int file = 1; file < 7; ++file)
                if (piece_on(pos, make_square(file, back)) == king)
                    ksq = make_square(file, back);
        } else {
            FEN_FAIL_CH("Invalid FEN. Expected castling rights. Got: %c", *p);
        }

        if (ksq != SQ_NONE && rsq != SQ_NONE)
            set_castling_right(pos, c, rsq);
        ++p;
    }

    // 4. En-passant square. Two characters, read unconditionally: a stream that has
    // run dry leaves upstream's `col` at its initial `-` and is the same as none
    // (position.cpp:386-388). The RANK is checked against the side to move rather
    // than accepted as either 3 or 6 -- a square on the wrong one is not a square
    // this side could ever capture on, and upstream rejects the whole FEN for it.
    if (*p != '\0' && *p != '-') {
        const int ef = *p - 'a';
        const char col = *p;
        ++p;
        if (*p == '\0')
            FEN_FAIL("Invalid FEN. Unexpected end of stream.");
        const char row = *p;
        ++p;
        if (!(col >= 'a' && col <= 'h') || row != (pos->side_to_move == WHITE ? '6' : '3'))
            FEN_FAIL("Invalid FEN. Invalid en-passant square.");
        const Square ep = make_square(ef, row - '1');

        // Keep the ep square only when the capture is actually LEGAL. A FEN that
        // states one unconditionally perturbs the key and desynchronises every
        // golden built on it, and so does one that stops at "a pawn attacks the
        // square": the capturer can be pinned to its own king, in which case no
        // capture exists and upstream drops the square. pos_do_move applies the
        // same rule, so a position keys identically whether it was parsed or
        // played into (Stockfish/src/position.cpp:388-418).
        const Color stm = pos->side_to_move;
        const Color other = flip_color(stm);
        const Direction up = stm == WHITE ? NORTH : SOUTH;

        Bitboard capturers = pieces_cp(pos, stm, PAWN) & PawnAttacksBB[other][ep];

        // The double-pushed pawn that would be taken, and the occupancy the
        // capture leaves: that pawn goes, and the ep square becomes occupied.
        const Bitboard target = pieces_cp(pos, other, PAWN) & square_bb(sq_sub(ep, up));
        const Bitboard occ = pieces(pos) ^ target ^ square_bb(ep);

        // a) a pawn threatens the ep square, b) the pushed pawn stands in front of
        // it, c) neither the ep square nor the one behind it is occupied.
        const bool available = capturers != 0 && target != 0
                            && (pieces(pos) & (square_bb(ep) | square_bb(sq_add(ep, up)))) == 0;

        // Record it only if some capturer can execute the capture without leaving
        // its own king in check.
        bool legal = false;
        while (capturers != 0) {
            const Bitboard after = occ ^ square_bb(pop_lsb(&capturers));
            legal |= (pos_attackers_to_occ(pos, king_square(pos, stm), after) & pieces_c(pos, other)
                      & ~target)
                  == 0;
        }

        if (available && legal)
            si->ep_square = ep;
    } else if (*p == '-') {
        ++p;
    }

    int rule50 = 0, fullmove = 1;
    if (sscanf(p, " %d %d", &rule50, &fullmove) < 1)
        rule50 = 0;
    // rule50 is used multiplicatively with the eval during search, so upstream caps
    // it at 2**15; the raw fullmove maps to gamePly (position.cpp:425-429).
    if (rule50 < 0 || rule50 > 32767)
        FEN_FAIL("Unsupported position. Rule50 counter out of range.");
    if (fullmove < 0 || fullmove > 100000)
        FEN_FAIL("Unsupported position. Game ply out of range.");
    si->rule50 = rule50;
    pos->game_ply = 2 * (fullmove > 0 ? fullmove - 1 : 0) + (pos->side_to_move == BLACK);

    si->non_pawn_material[WHITE] = compute_non_pawn_material(pos, WHITE);
    si->non_pawn_material[BLACK] = compute_non_pawn_material(pos, BLACK);
    si->key = compute_key(pos);
    pos_pack_placement(si->piece_placement, pos->board);

    // Compute the checkers from the board here, the one place with no move to
    // derive them from — upstream set_state (position.cpp:493). set_extra_bitboards no
    // longer writes them.
    si->checkers = pos_attackers_to_occ(pos, king_square(pos, pos->side_to_move), pieces(pos))
                 & pieces_c(pos, flip_color(pos->side_to_move));
    set_extra_bitboards(pos);

    // Refuse a position where the side NOT to move is in check. It could only be
    // reached by a move that left its own king en prise, so it is unreachable in a
    // real game. Upstream rejects it after set_state (position.cpp:438); mcfish
    // accepted it, and the search would then happily generate a king capture --
    // nothing downstream prevents that, because every generator assumes this
    // invariant already holds.
    if (pos_attackers_to_occ(pos, king_square(pos, flip_color(pos->side_to_move)), pieces(pos))
        & pieces_c(pos, pos->side_to_move))
        FEN_FAIL("Unsupported position. King can be captured.");

    return true;
}


// Swap the case of one ASCII letter and pass anything else through, so digits and
// `/` survive the board field untouched.
static char flip_case(char c) {
    if (c >= 'a' && c <= 'z')
        return (char) (c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z')
        return (char) (c - 'A' + 'a');
    return c;
}

// Read one whitespace-delimited field starting at *P, advancing *P past it.
// Report its length, which is zero once the record is exhausted.
static int fen_field(const char **p, const char **start) {
    while (**p == ' ')
        ++*p;
    *start = *p;
    while (**p != '\0' && **p != ' ')
        ++*p;
    return (int) (*p - *start);
}

// Golden: `Stockfish/src/position.cpp: Position::flip` (1603-1634).
//
// Upstream builds the flipped record by inserting each rank at the FRONT of the
// string, which reverses their order, appends the side to move and the castling
// rights, and only then swaps the case of everything written so far. Doing the
// swap per character on the way out is the same transformation -- the fields it
// covers are exactly the board, the colour and the rights -- and it keeps the
// en-passant square and the counters out of it, which is what upstream's ordering
// achieves by appending them afterwards.
bool pos_flip_fen(const char *fen, char *out) {
    const char *p = fen;
    const char *field = nullptr;
    const int board_len = fen_field(&p, &field);
    if (board_len == 0)
        return false;

    // Split the board into ranks first: they have to be emitted back to front.
    const char *rank[8];
    int rank_len[8];
    int ranks = 0;
    for (const char *s = field; s < field + board_len && ranks < 8;) {
        const char *e = s;
        while (e < field + board_len && *e != '/')
            ++e;
        rank[ranks] = s;
        rank_len[ranks] = (int) (e - s);
        ++ranks;
        s = e < field + board_len ? e + 1 : e;
    }

    int n = 0;
    for (int i = ranks - 1; i >= 0; --i) {
        for (int k = 0; k < rank_len[i]; ++k)
            out[n++] = flip_case(rank[i][k]);
        if (i > 0)
            out[n++] = '/';
    }
    out[n++] = ' ';

    // Side to move. Upstream writes the OPPOSITE letter uppercase and lets the
    // case swap lowercase it, so `w` becomes `b` and anything else becomes `w`.
    const int stm_len = fen_field(&p, &field);
    out[n++] = stm_len == 1 && *field == 'w' ? 'b' : 'w';
    out[n++] = ' ';

    // Castling rights, case-swapped: `KQkq` names Black's rights after the flip,
    // and under Chess960 the same swap carries a rook file between the two cases.
    const int cr_len = fen_field(&p, &field);
    if (cr_len == 0)
        out[n++] = '-';
    else
        for (int i = 0; i < cr_len; ++i)
            out[n++] = flip_case(field[i]);
    out[n++] = ' ';

    // En passant. Mirror the rank between the two sides' third ranks; the file
    // letter is lowercase in both records, so it must NOT be swapped.
    const int ep_len = fen_field(&p, &field);
    if (ep_len == 2) {
        out[n++] = field[0];
        out[n++] = field[1] == '3' ? '6' : '3';
    } else
        out[n++] = '-';

    // The halfmove clock and the fullmove number describe the game, not a side,
    // and cross unchanged.
    while (*p == ' ')
        ++p;
    if (*p != '\0') {
        out[n++] = ' ';
        while (*p != '\0')
            out[n++] = *p++;
    }

    out[n] = '\0';
    return true;
}


// Move the king and rook to their castled squares, reporting the rook's origin and
// destination through RFROM_OUT / RTO_OUT because `*to` is overwritten with the
// king's destination and no longer identifies the side castled — in Chess960 the
// king may move toward a lower file while castling king-side.
//
// Both pieces may already sit on their destination in Chess960, so lift both before
// placing either. The Do direction records into DP and DTS; Undo passes neither,
// because the accumulator pops its stack rather than replaying deltas backwards.
// Golden: Stockfish/src/position.cpp:1342.
static void do_castling(Position *pos,
                        Color us,
                        Square from,
                        Square *to,
                        bool undo,
                        Square *rfrom_out,
                        Square *rto_out,
                        DirtyPiece *dp,
                        DirtyThreats *dts) {
    const bool king_side = *to > from;
    const Square rfrom = *to;
    const Square rto = make_square(king_side ? 5 : 3, rank_of(from));
    const Square kto = make_square(king_side ? 6 : 2, rank_of(from));
    *to = kto;
    *rfrom_out = rfrom;
    *rto_out = rto;

    if (dp) {
        dp->to = (uint8_t) kto;
        dp->remove_pc = dp->add_pc = (uint8_t) make_piece(us, ROOK);
        dp->remove_sq = (uint8_t) rfrom;
        dp->add_sq = (uint8_t) rto;
    }

    // THE ROOK LEAVES FIRST, and the order is the whole of it. Take the king out
    // first and every slider whose line to the rook the king was blocking reports
    // the rook as a newly discovered target; the rook's own removal one call later
    // withdraws the same threat, and the accumulator sums its rows, so the pair
    // nets to nothing after two rows of work. With the king still standing no
    // slider is revealed to the rook's square at all and neither row is written.
    //
    // Both removals still precede both puts, which is what the Chess960 overlap
    // needs: a king or rook destination may be the other's origin.
    remove_piece(pos, undo ? rto : rfrom, dts);
    remove_piece(pos, undo ? kto : from, dts);
    put_piece(pos, make_piece(us, KING), undo ? from : kto, dts);
    put_piece(pos, make_piece(us, ROOK), undo ? rfrom : rto, dts);
}

void pos_do_move(Position *pos,
                 Move m,
                 StateInfo *new_st,
                 bool gives_check,
                 DirtyPiece *dp,
                 DirtyThreats *dts,
                 Histories *history) {
    const Color us = pos->side_to_move;
    const Color them = flip_color(us);
    const Square from = move_from(m);
    Square to = move_to(m);
    const Piece pc = piece_on(pos, from);
    const MoveType mt = move_type(m);

    // Copy only the incrementally-carried prefix forward (offsetof(key)); the tail
    // from `key` on is recomputed below and by set_extra_bitboards, so copying it would
    // be wasted store traffic. Undo pops the chain, so anything the tail leaves
    // unwritten this move is never read (every tail field IS written here).
    Key key = pos->st->key ^ Zobrist_side;
    memcpy(new_st, pos->st, offsetof(StateInfo, key));
    new_st->previous = pos->st;
    pos->st = new_st;
    new_st->rule50++;
    new_st->rep_window++;
    pos->game_ply++;

    Piece captured = (mt == EN_PASSANT) ? make_piece(them, PAWN) : piece_on(pos, to);

    // Open the NNUE deltas before any piece moves: prev_ksq is the pre-move king
    // square, and the threat list must start empty.
    dp->pc = (uint8_t) pc;
    dp->from = (uint8_t) from;
    dp->to = (uint8_t) to;
    dp->add_sq = (uint8_t) SQ_NONE;
    dirty_threats_clear(dts);
    dts->us = us;
    dts->prev_ksq = king_square(pos, us);
    // Snapshot the pawn placement for the pawn-pair delta. The PP_3Wide feature set is a
    // pure function of the two pawn bitboards, so the before/after pair IS the whole
    // diff; the after-snapshot is taken once every mutation has landed.
    // Read both planes before storing either: `dts` is not provably disjoint from
    // `pos`, so a store to the first would force `by_type[PAWN]` to be fetched again
    // for the second.
    const Bitboard pawns = pos->by_type[PAWN];
    const Bitboard white_pawns = pos->by_color[WHITE] & pawns;
    const Bitboard black_pawns = pos->by_color[BLACK] & pawns;
    dts->pp_before[WHITE] = white_pawns;
    dts->pp_before[BLACK] = black_pawns;

    if (mt == CASTLING) {
        Square rfrom, rto;
        do_castling(pos, us, from, &to, false, &rfrom, &rto, dp, dts);
        const Piece rook = make_piece(us, ROOK);
        key ^= Zobrist_psq[rook][rfrom] ^ Zobrist_psq[rook][rto];
        toggle_aux_keys(new_st, rook, rfrom);
        toggle_aux_keys(new_st, rook, rto);
        captured = NO_PIECE;
    } else if (captured != NO_PIECE) {
        Square cap_sq = to;

        // Lift an en-passant victim here — it does not stand on `to`, so the
        // piece-mutation block below cannot reach it. Every other capture is
        // removed there, by the swap onto `to`.
        if (type_of_piece(captured) == PAWN && mt == EN_PASSANT) {
            cap_sq = sq_sub(to, us == WHITE ? NORTH : SOUTH);
            remove_piece(pos, cap_sq, dts);
        }

        key ^= Zobrist_psq[captured][cap_sq];
        toggle_aux_keys(new_st, captured, cap_sq);
        dp->remove_pc = (uint8_t) captured;
        dp->remove_sq = (uint8_t) cap_sq;

        // Retire the victim's LAST material slot. The count is still pre-capture
        // for a normal capture and already post-capture for en passant, which the
        // `- (mt != EN_PASSANT)` term reconciles (Stockfish/src/position.cpp:906).
        new_st->material_key ^=
          Zobrist_psq[captured][8 + pos->piece_count[captured] - (mt != EN_PASSANT ? 1 : 0)];
        new_st->rule50 = 0;
        new_st->rep_window = 0;

        // A captured non-pawn leaves its side's material sum (position.cpp:895); a
        // pawn/en-passant victim never contributed to it.
        if (type_of_piece(captured) != PAWN)
            new_st->non_pawn_material[them] -= piece_value(type_of_piece(captured));
    } else {
        dp->remove_sq = (uint8_t) SQ_NONE;
    }

    // Key the mover from-to. For castling `to` is now the king's destination, so
    // this covers the king half of the move as well.
    key ^= Zobrist_psq[pc][from] ^ Zobrist_psq[pc][to];
    toggle_aux_keys(new_st, pc, from);
    toggle_aux_keys(new_st, pc, to);

    // Clear the previous ep square unconditionally: it is a one-ply right. Read it
    // through NEW_ST, which is the same object `pos->st` now points at and whose
    // address arrived in a register: the memcpy above copied ep_square forward, and
    // every store since has been opaque enough that the member pointer is reloaded.
    if (new_st->ep_square != SQ_NONE) {
        key ^= Zobrist_enpassant[file_of(new_st->ep_square)];
        new_st->ep_square = SQ_NONE;
    }

    if (new_st->castling_rights
        && (pos->castling_rights_mask[from] | pos->castling_rights_mask[to])) {
        key ^= Zobrist_castling[new_st->castling_rights];
        new_st->castling_rights &=
          (uint8_t) ~(pos->castling_rights_mask[from] | pos->castling_rights_mask[to]);
        key ^= Zobrist_castling[new_st->castling_rights];
    }

    if (type_of_piece(pc) == PAWN) {
        new_st->rule50 = 0;
        new_st->rep_window = 0;

        // Set the ep square only when the capture is actually LEGAL, not merely
        // geometrically available. A pawn that stands to take en passant can still be pinned
        // to its own king, and the double push itself can be the piece that
        // discovers the check; in either case no capture exists and upstream
        // leaves the square unset. Recording it anyway keys the position
        // differently from upstream, which moves TT slots and correction-history
        // buckets and desynchronises the search
        // (Stockfish/src/position.cpp:936-956).
        if ((to ^ from) == 16) {
            const Square ep_sq = sq_sub(to, us == WHITE ? NORTH : SOUTH);
            const Bitboard capturers =
              pawn_attacks_bb(us, square_bb(ep_sq)) & pieces_cp(pos, them, PAWN);

            if (capturers) {
                const Square ksq = king_square(pos, them);
                const Bitboard not_blockers = ~new_st->previous->blockers[them];

                // The pushed pawn discovers a check unless it was not a blocker
                // for the enemy king, or it stays on the king's file by pushing.
                const bool no_discovery =
                  (square_bb(from) & not_blockers) != 0 || file_of(from) == file_of(ksq);

                // A capture exists when some capturer is not itself a blocker, or
                // one lies on the king's line through the ep square, so that
                // taking keeps it on its pin ray.
                if (no_discovery && (capturers & (not_blockers | LineBB[ep_sq][ksq]))) {
                    new_st->ep_square = ep_sq;
                    key ^= Zobrist_enpassant[file_of(ep_sq)];
                }
            }
        } else if (mt == PROMOTION) {
            const Piece promoted = make_piece(us, move_promotion(m));

            dp->add_pc = (uint8_t) promoted;
            dp->add_sq = (uint8_t) to;
            dp->to = (uint8_t) SQ_NONE;  // the pawn never lands on `to`

            // Undo the pawn's arrival on `to` that the from-to key above assumed,
            // and place the promoted piece there instead. Zobrist_psq[pawn][promotion
            // rank] is zero -- zobrist.c zeroes it, as upstream does -- so the pawn term
            // is a no-op and this reduces to upstream's single promoted-piece XOR.
            key ^= Zobrist_psq[pc][to] ^ Zobrist_psq[promoted][to];
            toggle_aux_keys(new_st, pc, to);
            toggle_aux_keys(new_st, promoted, to);

            // Both counts are still pre-move here — the piece mutation is below —
            // so the new piece takes slot `count` and the pawn gives up slot
            // `count - 1` (Stockfish/src/position.cpp:973).
            new_st->material_key ^= Zobrist_psq[promoted][8 + pos->piece_count[promoted]]
                                  ^ Zobrist_psq[pc][8 + pos->piece_count[pc] - 1];

            // The new piece joins its side's material sum (position.cpp:981); the
            // pawn it replaces never contributed.
            new_st->non_pawn_material[us] += piece_value(move_promotion(m));
        }
    }

    // Mutate the boards LAST, and in upstream's shape: a promoting pawn goes
    // straight from `from` to the promoted piece on `to` and is never routed
    // through `to` as a pawn, and a capture replaces the victim in place rather
    // than moving onto a vacated square. The final position is the same either
    // way; the dirty-threat list is not, and it is the accumulator's input rather
    // than a derived fact (Stockfish/src/position.cpp:1013).
    if (mt != CASTLING) {
        const Piece to_pc = (mt == PROMOTION) ? make_piece(us, move_promotion(m)) : pc;

        if (captured != NO_PIECE && mt != EN_PASSANT) {
            remove_piece(pos, from, dts);
            swap_piece(pos, to, to_pc, dts);
        } else if (pc == to_pc) {
            move_piece(pos, from, to, dts);
        } else {
            remove_piece(pos, from, dts);
            put_piece(pos, to_pc, to, dts);
        }
    }

    new_st->captured_piece = captured;
    new_st->key = key;

    // Preload the lines the child will read, now that every key it is indexed by
    // is final (upstream position.cpp:978-982). The make is not finished: the
    // checkers scan, set_extra_bitboards and the repetition walk all still run below,
    // and that is the lead time these hints are issued to buy. The child's TT cluster
    // is not among them: search_do_move prefetches it before the make, and upstream
    // ed2f9bdce dropped this second hint for the same line.
    if (history != nullptr) {
        __builtin_prefetch(
          &pawn_history_row(history, new_st->pawn_key)[(size_t) pc * SQUARE_NB + (size_t) to], 0,
          3);
        __builtin_prefetch(corr_pawn_hint(history, new_st, them), 0, 3);
        __builtin_prefetch(corr_minor_entry(history, new_st, them), 0, 3);
        __builtin_prefetch(corr_nonpawn_white_entry(history, new_st, them), 0, 3);
        __builtin_prefetch(corr_nonpawn_black_entry(history, new_st, them), 0, 3);
    }

    // Derive the child's checkers from GIVES_CHECK rather than re-scanning the
    // board: zero on the no-check majority path, one attackers scan otherwise
    // (upstream position.cpp:1038). The argument is trusted — it must equal
    // pos_gives_check(m) on the pre-move position, and every caller passes that.
    new_st->checkers = gives_check ? pos_attackers_to_occ(pos, king_square(pos, them), pieces(pos))
                                       & pieces_c(pos, us)
                                   : 0;

    pos->side_to_move = them;
    set_extra_bitboards(pos);

    pos_pack_placement(new_st->piece_placement, pos->board);

    // Record the repetition distance. Walk back two plies at a time — only
    // same-side-to-move positions can repeat — bounded by the last irreversible
    // move, beyond which no position can recur. Mirrors position.cpp:1046. The
    // placement test makes a key collision unable to fake one (position.cpp:1098).
    new_st->repetition = 0;
    const int end = new_st->rep_window;
    if (end >= 4) {
        const StateInfo *stp = new_st->previous->previous;
        for (int i = 4; i <= end; i += 2) {
            stp = stp->previous->previous;
            if (stp->key == new_st->key
                && memcmp(stp->piece_placement, new_st->piece_placement,
                          sizeof new_st->piece_placement)
                     == 0) {
                new_st->repetition = stp->repetition ? -i : i;
                break;
            }
        }
    }

    // Close the threat delta with the post-move king square. The accumulator
    // compares it against prev_ksq to decide whether the block must be rebuilt.
    dts->ksq = king_square(pos, us);
    const Bitboard end_pawns = pos->by_type[PAWN];
    const Bitboard end_white_pawns = pos->by_color[WHITE] & end_pawns;
    const Bitboard end_black_pawns = pos->by_color[BLACK] & end_pawns;
    dts->pp_after[WHITE] = end_white_pawns;
    dts->pp_after[BLACK] = end_black_pawns;
}

Key pos_prefetch_key(const Position *pos, Move m) {
    const Square from = move_from(m);
    const Square to = move_to(m);
    const Piece pc = piece_on(pos, from);
    const Piece captured = piece_on(pos, to);

    Key k = pos->st->key ^ Zobrist_side;
    k ^= Zobrist_psq[pc][to] ^ Zobrist_psq[pc][from];
    if (captured != NO_PIECE)
        k ^= Zobrist_psq[captured][to];

    // Pawn moves and captures zero the rule50 counter, so the child key needs no
    // adjustment. Every other move increments it: apply the same key mix
    // adjust_key50 does, but against the post-move counter -- threshold 14 - 1 and
    // the pre-move rule50 (upstream adjust_key50<AfterMove=true>).
    if (captured != NO_PIECE || type_of_piece(pc) == PAWN)
        return k;

    const int rule50 = pos->st->rule50;
    if (rule50 < 13)
        return k;
    const Key seed = (Key) ((rule50 - 13) / 8);
    return k ^ (seed * 6364136223846793005ULL + 1442695040888963407ULL) << 1;
}

void pos_undo_move(Position *pos, Move m) {
    pos->side_to_move = flip_color(pos->side_to_move);

    const Color us = pos->side_to_move;
    const Square from = move_from(m);
    Square to = move_to(m);
    const MoveType mt = move_type(m);

    // Record nothing on the way back: the accumulator pops its stack rather than
    // replaying the deltas in reverse, so every mutator here takes a null DTS.
    if (mt == PROMOTION)
        swap_piece(pos, to, make_piece(us, PAWN), nullptr);

    if (mt == CASTLING) {
        Square rfrom, rto;
        do_castling(pos, us, from, &to, true, &rfrom, &rto, nullptr, nullptr);
    } else {
        move_piece(pos, to, from, nullptr);

        if (pos->st->captured_piece != NO_PIECE) {
            Square cap_sq = to;
            if (mt == EN_PASSANT)
                cap_sq = sq_sub(to, us == WHITE ? NORTH : SOUTH);
            put_piece(pos, pos->st->captured_piece, cap_sq, nullptr);
        }
    }

    pos->st = pos->st->previous;
    pos->game_ply--;
}

void pos_do_null_move(Position *pos, StateInfo *new_st, DirtyPiece *dp, DirtyThreats *dts) {
    // Fill both deltas with the empty move. A null move touches no piece, so the
    // incremental accumulator step must be a no-op — leaving these unwritten would
    // make it replay the previous ply's diff instead.
    dp->pc = (uint8_t) NO_PIECE;
    dp->from = (uint8_t) SQ_NONE;
    dp->to = (uint8_t) SQ_NONE;
    dp->remove_sq = (uint8_t) SQ_NONE;
    dp->add_sq = (uint8_t) SQ_NONE;
    dp->remove_pc = (uint8_t) NO_PIECE;
    dp->add_pc = (uint8_t) NO_PIECE;

    dirty_threats_clear(dts);
    dts->us = pos->side_to_move;
    dts->prev_ksq = dts->ksq = king_square(pos, pos->side_to_move);
    // A null move moves no pawn, so before == after and the pawn-pair delta is empty.
    const Bitboard null_pawns = pos->by_type[PAWN];
    const Bitboard null_white_pawns = pos->by_color[WHITE] & null_pawns;
    const Bitboard null_black_pawns = pos->by_color[BLACK] & null_pawns;
    dts->pp_before[WHITE] = dts->pp_after[WHITE] = null_white_pawns;
    dts->pp_before[BLACK] = dts->pp_after[BLACK] = null_black_pawns;

    memcpy(new_st, pos->st, offsetof(StateInfo, key));
    new_st->previous = pos->st;
    pos->st = new_st;

    // key is in the not-copied tail, so seed it from the parent (previous) rather
    // than the stale child slot.
    new_st->key = new_st->previous->key ^ Zobrist_side;
    if (new_st->ep_square != SQ_NONE) {
        new_st->key ^= Zobrist_enpassant[file_of(new_st->ep_square)];
        new_st->ep_square = SQ_NONE;
    }
    // Do NOT touch rule50. Upstream's do_null_move (position.cpp) resets
    // repWindow to 0 and leaves rule50 unchanged; a null move is not a real
    // ply for the fifty-move counter. Incrementing it here inflates the counter
    // for the whole subtree
    // below the null and compounds with every null on the path, which feeds the
    // rule50 > 99 draw test, the eval's rule50 damping and is_shuffling -- so
    // subtrees get declared drawn early, worst in the low-material positions
    // where null-move pruning fires most.
    new_st->rep_window = 0;
    new_st->captured_piece = NO_PIECE;

    // Carry the parent's checkers, as upstream's whole-StateInfo memcpy does
    // (position.cpp:1380): `checkers` sits in the recomputed tail, which the
    // prefix copy above skips. A null move is only available out of check, and
    // no legal position has the side NOT to move in check, so the carried zero
    // is the new mover's checkers too.
    new_st->checkers = new_st->previous->checkers;
    // The null move moves no piece; the placement is the tail's other carried field.
    memcpy(new_st->piece_placement, new_st->previous->piece_placement,
           sizeof new_st->piece_placement);

    pos->side_to_move = flip_color(pos->side_to_move);
    set_extra_bitboards(pos);

    // A null move cannot repeat a position: it is not reachable by legal play.
    new_st->repetition = 0;
}

void pos_undo_null_move(Position *pos) {
    pos->st = pos->st->previous;
    pos->side_to_move = flip_color(pos->side_to_move);
}


// Re-sum a colour's non-pawn material from the piece counts. Used only to seed the
// cached StateInfo::non_pawn_material at pos_set; the search reads the cache.
static Value compute_non_pawn_material(const Position *pos, Color c) {
    return (Value) (count_p(pos, c, KNIGHT) * KNIGHT_VALUE + count_p(pos, c, BISHOP) * BISHOP_VALUE
                    + count_p(pos, c, ROOK) * ROOK_VALUE + count_p(pos, c, QUEEN) * QUEEN_VALUE);
}

Value pos_non_pawn_material(const Position *pos, Color c) { return pos->st->non_pawn_material[c]; }
