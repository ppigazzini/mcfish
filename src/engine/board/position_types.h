// Own the two records of the board, `StateInfo` and `Position`, and the readers that need
// nothing but their fields.
//
// Every other board module sits on this header: the threat delta, the repetition walk
// and the history keys read a position, and the make in position.c calls all three.
// Declare here only what reads the records. A function that needs a table, a generator
// or the make goes in a module above, or the board zone includes itself in a circle.
//
// Golden: `Stockfish/src/position.h` (struct StateInfo, class Position).

#ifndef MCFISH_POSITION_TYPES_H
#define MCFISH_POSITION_TYPES_H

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

static inline Key pos_key(const Position *pos) { return pos->st->key; }
static inline Key pos_material_key(const Position *pos) { return pos->st->material_key; }
static inline Piece captured_piece(const Position *pos) { return pos->st->captured_piece; }

static inline bool is_capture(const Position *pos, Move m) {
    return (!is_empty(pos, move_to(m)) && move_type(m) != CASTLING) || move_type(m) == EN_PASSANT;
}

#endif  // MCFISH_POSITION_TYPES_H
