// Own the board state: the piece placement, the incrementally-maintained derived
// state, and the make/unmake transition.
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
#include "types.h"

typedef struct StateInfo {
    // COPIED forward when a move is made: pos_do_move reads these from the parent
    // and updates them incrementally. The copy length is offsetof(StateInfo, key),
    // so only this prefix is memcpy'd; everything from `key` on is recomputed and
    // must not be copied (upstream's StateInfo prefix/tail split, position.cpp:831).

    // Hash the MATERIAL only — every piece of each kind, counted, with no square
    // information: `Zobrist_psq[pc][8 + cnt]` for cnt in [0, count). Syzygy looks
    // its tables up by this, so it must be maintained incrementally by pos_do_move
    // and stay equal to the from-scratch definition in compute_key.
    // Upstream: Position::material_key (position.cpp:530 compute_material_key).
    Key material_key;
    // Index the history and correction tables. Semantics are upstream's
    // (position.cpp: set_state), NOT "everything of that kind":
    //   pawn_key        pawns ONLY
    //   non_pawn_key    every non-pawn of that color, kings INCLUDED
    //   minor_piece_key knights and bishops only, kings EXCLUDED
    // Putting a king in or out of the wrong one silently mis-indexes a history
    // table, which costs strength without ever failing a gate. Stored WITHOUT the
    // side to move: upstream's readers xor it into bit 0, which the correction
    // history's [us] column is, and which the pawn history shifts out.
    Key pawn_key;
    Key minor_piece_key;
    Key non_pawn_key[COLOR_NB];
    // Sum of each colour's non-pawn, non-king piece values, maintained
    // incrementally by pos_do_move (capture subtracts, promotion adds) so callers
    // read one cached value instead of re-summing the piece counts every time.
    // Upstream: StateInfo::nonPawnMaterial (position.cpp:895,981).
    Value non_pawn_material[COLOR_NB];
    int rule50;  // halfmove clock, in plies
    // Plies back to the last capture, pawn move or null move: exactly the window a
    // repetition can lie in, so min(rule50, plies since the null) read once
    // (position.h: repWindow). Unclamped, unlike upstream's MAX_HIST - 1: the walk
    // here follows `previous` to the root rather than indexing a 512-slot ring.
    int rep_window;
    Square ep_square;  // SQ_NONE when no en-passant capture is available
    uint8_t castling_rights;

    // RECOMPUTED by pos_do_move / set_extra_bitboards, NOT copied. `key` is the first of
    // these, so offsetof(StateInfo, key) is the copy boundary above.
    // FIELD ORDER FROM HERE IS UPSTREAM'S, AND IT IS LOAD-BEARING. `key` and
    // `previous` must share a cache line: the repetition walk steps
    // `st = st->previous` and reads `st->key` at every step, and it runs on the
    // order of a million times a search (pos_is_draw, pos_upcoming_repetition,
    // pos_has_repeated). With `previous` moved to the end of the struct -- which is
    // where it used to be -- each step of that walk touched TWO lines where
    // upstream's touches one. Upstream: key 64, checkersBB 72, previous 80.
    Key key;
    Bitboard checkers;  // pieces of the side NOT to move giving check
    struct StateInfo *previous;
    Bitboard blockers[COLOR_NB];  // own pieces whose move could expose our king
    Bitboard pinners[COLOR_NB];
    // Squares from which a piece of each type would check the enemy king, cached
    // once per position by set_extra_bitboards (upstream StateInfo::checkSquares).
    // Read per move by movepick scoring and search_gives_check instead of
    // re-deriving the slider rings from magic lookups on every move.
    Bitboard check_squares[PIECE_TYPE_NB];
    // Squares the side NOT to move attacks, per piece type and in total at
    // [ALL_PIECES] (upstream StateInfo::threats). The sliders see THROUGH the
    // mover's own king, so a king stepping back along a checking ray is still
    // refused. Movegen reads the total to keep the king off attacked squares; quiet
    // scoring reads the per-type sets. Read them through threats_by only: they are
    // filled on first read, and an empty total says they have not been -- never a real
    // value, because the side not to move always has a king, and a king attacks three
    // squares at least.
    Bitboard threats[PIECE_TYPE_NB];
    Piece captured_piece;
    // Distance in plies back to the previous occurrence of this position:
    // positive for the first repetition, NEGATIVE when that earlier occurrence
    // was itself a repetition (i.e. this is the threefold), 0 when never
    // repeated. The sign is the whole encoding — upstream position.cpp:1046.
    int repetition;
    // The board two squares to a byte (upstream piecePlacement): byte i holds square
    // i's piece in its low nibble and square i + 32's in its high one. A repetition
    // needs this AND `key` to match, so a Zobrist collision cannot score a false
    // draw. pos_set and pos_do_move write it; the null move carries its parent's.
    uint8_t piece_placement[32];
} StateInfo;

// Pack BOARD into PLACEMENT the way StateInfo::piece_placement holds it (upstream
// pack_pieces): the upper half's bytes shifted a nibble up and or-ed onto the lower
// half's. Every piece code is below 16, so shifting 16-bit lanes moves no bit across a
// byte, and the 32 bytes go as one vector -- two 16-byte steps at sse41, one at avx2,
// where the word-at-a-time form upstream spells is four scalar steps at every tier.
typedef uint16_t PlacementLanes __attribute__((vector_size(32), aligned(1)));

static inline void pos_pack_placement(uint8_t placement[static 32], const Piece *board) {
    PlacementLanes lo;
    PlacementLanes hi;
    __builtin_memcpy(&lo, board, sizeof lo);
    __builtin_memcpy(&hi, board + 32, sizeof hi);
    lo |= hi << 4;
    __builtin_memcpy(placement, &lo, sizeof lo);
}

typedef struct Position {
    // `board` FIRST, as upstream declares it. It is exactly 64 bytes -- one cache
    // line -- and only if it starts at offset 0 does `piece_on` touch a single line
    // per read. Declared after the bitboards it began at offset 72 and straddled the
    // 64/128 boundary, so a random square read could land on either of two lines.
    Piece board[SQUARE_NB];
    Bitboard by_type[PIECE_TYPE_NB];  // index 0 (ALL_PIECES) is the occupancy
    Bitboard by_color[COLOR_NB];
    int piece_count[PIECE_NB];
    Color side_to_move;
    int game_ply;
    // Track the rook origin per castling right so Chess960 castling is a data
    // lookup, not a special case in movegen.
    Square castling_rook_square[16];

    // The squares the king and rook must find EMPTY for each castling right, minus
    // the two movers themselves. Precomputed with the right, as upstream's
    // `castlingPath` is (position.cpp:462), so the test is one AND against the
    // occupancy instead of two random BetweenBB lookups and five bitboard ops
    // rebuilt at every castling generation.
    Bitboard castling_path[16];
    uint8_t castling_rights_mask[SQUARE_NB];
    bool chess960;
    StateInfo *st;
    // Hold the per-move NNUE deltas for callers that have no accumulator arena to
    // write into. They live only between pos_do_move and the read of them;
    // pos_undo_move does not restore them. Upstream Position::scratch_dp /
    // scratch_dts (position.h:439).
    DirtyPiece scratch_dp;
    DirtyThreats scratch_dts;
} Position;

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
// legality.h: they are questions ABOUT a position rather than transitions of one,
// and keeping them here is what made this header the whole board zone's surface.

// Return the set of pieces of either color attacking S, given OCCUPIED.
Bitboard pos_attackers_to_occ(const Position *pos, Square s, Bitboard occupied);

static inline Piece piece_on(const Position *pos, Square s) { return pos->board[s]; }
static inline bool is_empty(const Position *pos, Square s) { return pos->board[s] == NO_PIECE; }
static inline Bitboard pieces(const Position *pos) { return pos->by_type[ALL_PIECES]; }
static inline Bitboard pieces_p(const Position *pos, PieceType pt) { return pos->by_type[pt]; }
static inline Bitboard pieces_c(const Position *pos, Color c) { return pos->by_color[c]; }

static inline Bitboard pieces_cp(const Position *pos, Color c, PieceType pt) {
    return pos->by_color[c] & pos->by_type[pt];
}

static inline int count_p(const Position *pos, Color c, PieceType pt) {
    return pos->piece_count[make_piece(c, pt)];
}

static inline Square king_square(const Position *pos, Color c) {
    return lsb(pieces_cp(pos, c, KING));
}

static inline Bitboard checkers(const Position *pos) { return pos->st->checkers; }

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
static inline Key pos_key(const Position *pos) { return pos->st->key; }
static inline Key pos_material_key(const Position *pos) { return pos->st->material_key; }
static inline Piece captured_piece(const Position *pos) { return pos->st->captured_piece; }

static inline bool is_capture(const Position *pos, Move m) {
    return (!is_empty(pos, move_to(m)) && move_type(m) != CASTLING) || move_type(m) == EN_PASSANT;
}

// Count the non-pawn material of C in centipawn-equivalent units.
Value pos_non_pawn_material(const Position *pos, Color c);

#endif  // MCFISH_POSITION_H
