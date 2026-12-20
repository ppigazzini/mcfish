#include "threats.h"

#include <assert.h>
#include <string.h>

#include "attacks.h"
#include "bitboard.h"

// Hold the ray-pass geometry, built once from the attack tables at startup and
// read-only during search. Without it every slider in every threat update
// re-ray-casts, and the threat update runs per piece touched per node.
//
// Stored TRANSPOSED, [s2][s1], as upstream's inverse_RayPassBB is (attacks.cpp:29):
// process_sliders reads it for one fixed square and every slider in turn, so that
// walk stays inside one 512-byte row instead of touching a row per slider.
static Bitboard InverseRayPassBB[SQUARE_NB][SQUARE_NB];

#ifdef MCFISH_THREAT_RAYSPACE
static void rayspace_init(void);
#endif

void threats_init(void) {
#ifdef MCFISH_THREAT_RAYSPACE
    rayspace_init();
#endif
    memset(InverseRayPassBB, 0, sizeof InverseRayPassBB);

    for (Square s1 = SQ_A1; s1 <= SQ_H8; ++s1) {
        const PieceType slider_types[2] = { BISHOP, ROOK };
        for (int t = 0; t < 2; ++t) {
            const PieceType pt = slider_types[t];
            const Bitboard from_empty = attacks_bb(pt, s1, 0);
            for (Square s2 = SQ_A1; s2 <= SQ_H8; ++s2) {
                if ((from_empty & square_bb(s2)) == 0)
                    continue;
                InverseRayPassBB[s2][s1] =
                  from_empty & (attacks_bb(pt, s2, square_bb(s1)) | square_bb(s2));
            }
        }
    }
}

Bitboard ray_pass_bb(Square s1, Square s2) { return InverseRayPassBB[s2][s1]; }

#ifdef MCFISH_THREAT_RAYSPACE
    #include <immintrin.h>

// Map each focus square to its 64 ray-space slots: eight rays (N, NE, E, SE, S, SW, W,
// NW) of eight bytes, slot 0 the knight square beside the ray and slots 1..7 the ray's
// squares by distance. An off-board slot holds SQ_NONE. Upstream's Permuations
// (geometry.h:30); built at startup here, as C has no constexpr loop.
static alignas(64) uint8_t RayspacePermutation[SQUARE_NB][64];

static const int8_t RayspaceOffsets[64][2] = {
    { 2, -1 },  { 1, 0 },   { 2, 0 },   { 3, 0 },   { 4, 0 },   { 5, 0 },   { 6, 0 },   { 7, 0 },
    { 2, 1 },   { 1, 1 },   { 2, 2 },   { 3, 3 },   { 4, 4 },   { 5, 5 },   { 6, 6 },   { 7, 7 },
    { 1, 2 },   { 0, 1 },   { 0, 2 },   { 0, 3 },   { 0, 4 },   { 0, 5 },   { 0, 6 },   { 0, 7 },
    { -1, 2 },  { -1, 1 },  { -2, 2 },  { -3, 3 },  { -4, 4 },  { -5, 5 },  { -6, 6 },  { -7, 7 },
    { -2, 1 },  { -1, 0 },  { -2, 0 },  { -3, 0 },  { -4, 0 },  { -5, 0 },  { -6, 0 },  { -7, 0 },
    { -2, -1 }, { -1, -1 }, { -2, -2 }, { -3, -3 }, { -4, -4 }, { -5, -5 }, { -6, -6 }, { -7, -7 },
    { -1, -2 }, { 0, -1 },  { 0, -2 },  { 0, -3 },  { 0, -4 },  { 0, -5 },  { 0, -6 },  { 0, -7 },
    { 1, -2 },  { 1, -1 },  { 2, -2 },  { 3, -3 },  { 4, -4 },  { 5, -5 },  { 6, -6 },  { 7, -7 },
};

// One bit per piece kind, so a byte mask selects kinds (geometry.h:58).
enum {
    PBIT_WHITE_PAWN = 0x01,
    PBIT_BLACK_PAWN = 0x02,
    PBIT_PAWN = 0x03,
    PBIT_KNIGHT = 0x04,
    PBIT_BISHOP = 0x08,
    PBIT_ROOK = 0x10,
    PBIT_QUEEN = 0x20,
    PBIT_KING = 0x40,
    PBIT_NONE = 0x80,
};

static alignas(16) const uint8_t PieceToPieceBit[16] = {
    [W_PAWN] = PBIT_WHITE_PAWN, [B_PAWN] = PBIT_BLACK_PAWN, [W_KNIGHT] = PBIT_KNIGHT,
    [B_KNIGHT] = PBIT_KNIGHT,   [W_BISHOP] = PBIT_BISHOP,   [B_BISHOP] = PBIT_BISHOP,
    [W_ROOK] = PBIT_ROOK,       [B_ROOK] = PBIT_ROOK,       [W_QUEEN] = PBIT_QUEEN,
    [B_QUEEN] = PBIT_QUEEN,     [W_KING] = PBIT_KING,       [B_KING] = PBIT_KING,
};

    // The kinds that threaten the focus square from each slot. A king threatens
    // nothing, so it is in none of them (geometry.h:92).
    #define RS_ORTH (PBIT_QUEEN | PBIT_ROOK)
    #define RS_DIAG (PBIT_QUEEN | PBIT_BISHOP)
    #define RS_WPAWN (PBIT_QUEEN | PBIT_BISHOP | PBIT_WHITE_PAWN)
    #define RS_BPAWN (PBIT_QUEEN | PBIT_BISHOP | PBIT_BLACK_PAWN)
    #define RS_RAY(near, far) PBIT_KNIGHT, near, far, far, far, far, far, far
static alignas(64) const uint8_t IncomingThreatsMask[64] = {
    RS_RAY(RS_ORTH, RS_ORTH),  RS_RAY(RS_BPAWN, RS_DIAG), RS_RAY(RS_ORTH, RS_ORTH),
    RS_RAY(RS_WPAWN, RS_DIAG), RS_RAY(RS_ORTH, RS_ORTH),  RS_RAY(RS_WPAWN, RS_DIAG),
    RS_RAY(RS_ORTH, RS_ORTH),  RS_RAY(RS_BPAWN, RS_DIAG),
};
    #undef RS_RAY

    // The slots a slider of the ray's kind can stand on; never the knight slot
    // (geometry.h:127).
    #define RS_RAY(kind) PBIT_NONE, kind, kind, kind, kind, kind, kind, kind
static alignas(64) const uint8_t SliderMask[64] = {
    RS_RAY(RS_ORTH), RS_RAY(RS_DIAG), RS_RAY(RS_ORTH), RS_RAY(RS_DIAG),
    RS_RAY(RS_ORTH), RS_RAY(RS_DIAG), RS_RAY(RS_ORTH), RS_RAY(RS_DIAG),
};
    #undef RS_RAY
    #undef RS_ORTH
    #undef RS_DIAG
    #undef RS_WPAWN
    #undef RS_BPAWN

// The slots each piece threatens, one bit per slot (geometry.h:110).
static const uint64_t OutgoingThreatsMask[16] = {
    [W_PAWN] = 0x0200000000000200,   [B_PAWN] = 0x0000020002000000,
    [W_KNIGHT] = 0x0101010101010101, [B_KNIGHT] = 0x0101010101010101,
    [W_BISHOP] = 0xFE00FE00FE00FE00, [B_BISHOP] = 0xFE00FE00FE00FE00,
    [W_ROOK] = 0x00FE00FE00FE00FE,   [B_ROOK] = 0x00FE00FE00FE00FE,
    [W_QUEEN] = 0xFEFEFEFEFEFEFEFE,  [B_QUEEN] = 0xFEFEFEFEFEFEFEFE,
};

// The kinds each attacker's threats are recorded against, and the kinds each victim's
// are recorded from: the pairs the threat feature set encodes (geometry.h:142, 161).
static const uint8_t OutgoingInclusions[16] = {
    [W_PAWN] = PBIT_KNIGHT | PBIT_ROOK,
    [B_PAWN] = PBIT_KNIGHT | PBIT_ROOK,
    [W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK,
    [B_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK,
    [W_ROOK] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK,
    [B_ROOK] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK,
    [W_QUEEN] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_QUEEN] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_KING] = PBIT_NONE,
    [B_KING] = PBIT_NONE,
};

static const uint8_t IncomingInclusions[16] = {
    [W_PAWN] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_PAWN] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_ROOK] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [B_ROOK] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN,
    [W_QUEEN] = PBIT_KNIGHT | PBIT_QUEEN,
    [B_QUEEN] = PBIT_KNIGHT | PBIT_QUEEN,
    [W_KING] = PBIT_NONE,
    [B_KING] = PBIT_NONE,
};

static void rayspace_init(void) {
    for (int focus = 0; focus < SQUARE_NB; ++focus)
        for (int i = 0; i < 64; ++i) {
            const int r = (focus >> 3) + RayspaceOffsets[i][0];
            const int f = (focus & 7) + RayspaceOffsets[i][1];
            RayspacePermutation[focus][i] =
              (uint8_t) (r < 0 || r > 7 || f < 0 || f > 7 ? SQ_NONE : r * 8 + f);
        }
}

static inline uint64_t rs_non_zero(__m512i v) { return _mm512_test_epi8_mask(v, v); }

static inline uint64_t rs_non_king(__m512i v) {
    return rs_non_zero(_mm512_and_si512(v, _mm512_set1_epi8((char) ~PBIT_KING)));
}

// Swap each ray with its opposite.
static inline uint64_t rs_ray_flip(uint64_t br) { return (br << 32) | (br >> 32); }

// Fill slots 0..6 of every ray holding a bit in 1..7. Slot 7 cannot be needed: a piece
// seven squares out leaves no square on the opposite ray.
static inline uint64_t rs_ray_fill(uint64_t br) {
    br = (br + 0x7E7E7E7E7E7E7E7EULL) & 0x8080808080808080ULL;
    return br - (br >> 7);
}

static inline __m512i rs_permutation_for(Square s) {
    return _mm512_load_si512(RayspacePermutation[s]);
}

static inline __m512i rs_permute_board(__m512i squares, __m512i board) {
    return _mm512_permutexvar_epi8(squares, board);
}

static inline uint64_t rs_exclusion_mask(__m512i squares, Square s) {
    return _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8((char) s));
}

static inline __m512i rs_pieces_to_pbit(__m512i squares, __m512i pieces) {
    const uint64_t valid = _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8((char) SQ_NONE));
    return _mm512_maskz_shuffle_epi8(
      valid,
      _mm512_broadcast_i32x4(_mm_load_si128((const __m128i *) (const void *) PieceToPieceBit)),
      pieces);
}

// Return the knight slot and the nearest occupied slot of every ray.
static inline uint64_t rs_find_closest(__m512i pbit) {
    const uint64_t occupied = rs_non_zero(pbit);
    const uint64_t o = occupied | 0x8181818181818181ULL;
    return (o ^ (o - 0x0303030303030303ULL)) & occupied;
}

static inline uint64_t rs_outgoing_threats(Piece pc, __m512i pbit, uint64_t closest) {
    return OutgoingThreatsMask[pc]
         & rs_non_zero(_mm512_and_si512(pbit, _mm512_set1_epi8((char) OutgoingInclusions[pc])))
         & closest;
}

static inline uint64_t rs_incoming_threats(Piece pc, __m512i pbit, uint64_t closest) {
    return rs_non_zero(
             _mm512_and_si512(_mm512_and_si512(pbit, _mm512_load_si512(IncomingThreatsMask)),
                              _mm512_set1_epi8((char) IncomingInclusions[pc])))
         & closest;
}

static inline uint64_t rs_find_sliders(__m512i pbit, uint64_t closest) {
    return rs_non_zero(_mm512_and_si512(pbit, _mm512_load_si512(SliderMask))) & closest;
}

// Write one record per slot in BR for PC on S: PC threatening each slot's piece, or,
// INCOMING, each slot's piece threatening PC (position.cpp:1203).
//
// The 64-byte store is UNMASKED, as upstream's is: there are never more than 16
// records, and DIRTY_THREAT_MAX keeps a 16-slot tail so the store stays in bounds.
static inline void rs_write_dirties(__m512i squares,
                                    __m512i pieces,
                                    uint64_t br,
                                    Piece pc,
                                    Square s,
                                    bool put_piece,
                                    bool incoming,
                                    DirtyThreats *dts) {
    static_assert(sizeof(dts->list_values[0]) == 4, "a packed DirtyThreat is one 32-bit lane");

    const int count = popcount_bb(br);
    assert(count <= 16 && dts->list_size + 16 <= DIRTY_THREAT_MAX);

    const uint32_t template_word = incoming
                                   ? dirty_threat_make(put_piece, NO_PIECE, pc, (Square) 0, s)
                                   : dirty_threat_make(put_piece, pc, NO_PIECE, s, (Square) 0);

    __m512i threat_squares = _mm512_maskz_compress_epi8(br, squares);
    threat_squares = _mm512_cvtepi8_epi32(_mm512_castsi512_si128(threat_squares));
    __m512i threat_pieces = _mm512_maskz_compress_epi8(br, pieces);
    threat_pieces = _mm512_cvtepi8_epi32(_mm512_castsi512_si128(threat_pieces));

    threat_squares = incoming
                     ? _mm512_slli_epi32(threat_squares, DIRTY_THREAT_PC_SQ_OFFSET)
                     : _mm512_slli_epi32(threat_squares, DIRTY_THREAT_THREATENED_SQ_OFFSET);
    threat_pieces = incoming ? _mm512_slli_epi32(threat_pieces, DIRTY_THREAT_PC_OFFSET)
                             : _mm512_slli_epi32(threat_pieces, DIRTY_THREAT_THREATENED_PC_OFFSET);

    const __m512i dirties = _mm512_ternarylogic_epi32(_mm512_set1_epi32((int) template_word),
                                                      threat_squares, threat_pieces, 0xFE);
    _mm512_storeu_si512(dts->list_values + dts->list_size, dirties);
    dts->list_size += (size_t) count;
}

// Write one record per discovered slider: each slider in SLIDERS now threatens, or no
// longer threatens, the victim on the opposite ray in VICTIMS (position.cpp:1236). A
// piece put down hides the threat, one lifted reveals it.
static inline void rs_write_slider_dirties(__m512i squares,
                                           __m512i pieces,
                                           uint64_t sliders,
                                           uint64_t victims,
                                           bool put_piece,
                                           DirtyThreats *dts) {
    const int count = popcount_bb(victims);
    assert(popcount_bb(sliders) == count && count <= 8 && dts->list_size + 8 <= DIRTY_THREAT_MAX);

    // Swap each ray with its opposite.
    const __m512i flipped_pieces = _mm512_shuffle_i64x2(pieces, pieces, 0x4E);
    const __m512i flipped_squares = _mm512_shuffle_i64x2(squares, squares, 0x4E);

    __m256i p1 =
      _mm256_cvtepu8_epi32(_mm512_castsi512_si128(_mm512_maskz_compress_epi8(sliders, pieces)));
    __m256i sq1 =
      _mm256_cvtepu8_epi32(_mm512_castsi512_si128(_mm512_maskz_compress_epi8(sliders, squares)));
    __m256i p2 = _mm256_cvtepu8_epi32(
      _mm512_castsi512_si128(_mm512_maskz_compress_epi8(victims, flipped_pieces)));
    __m256i sq2 = _mm256_cvtepu8_epi32(
      _mm512_castsi512_si128(_mm512_maskz_compress_epi8(victims, flipped_squares)));

    p1 = _mm256_slli_epi32(p1, DIRTY_THREAT_PC_OFFSET);
    sq1 = _mm256_slli_epi32(sq1, DIRTY_THREAT_PC_SQ_OFFSET);
    p2 = _mm256_slli_epi32(p2, DIRTY_THREAT_THREATENED_PC_OFFSET);
    sq2 = _mm256_slli_epi32(sq2, DIRTY_THREAT_THREATENED_SQ_OFFSET);

    __m256i dirties = _mm256_or_si256(_mm256_or_si256(p1, sq1), _mm256_or_si256(p2, sq2));
    if (!put_piece)
        dirties =
          _mm256_or_si256(dirties, _mm256_set1_epi32((int) (1U << DIRTY_THREAT_ADD_OFFSET)));
    _mm256_storeu_si256((__m256i *) (void *) (dts->list_values + dts->list_size), dirties);
    dts->list_size += (size_t) count;
}

// Return the discovered sliders, and their victims on the opposite rays, among the
// CLOSEST2 slots around a focus square. A king is never a victim, and the knight slots
// hold neither.
typedef struct {
    uint64_t sliders;
    uint64_t victims;
} RsDiscoveries;

static inline RsDiscoveries rs_discoveries(__m512i pbit, uint64_t closest2) {
    const uint64_t victims = rs_ray_flip(closest2 & rs_non_king(pbit) & 0xFEFEFEFEFEFEFEFEULL);
    const uint64_t sliders = rs_find_sliders(pbit, closest2);
    const uint64_t discoveries = rs_ray_fill(victims) & rs_ray_fill(sliders);
    return (RsDiscoveries) { .sliders = sliders & discoveries, .victims = victims & discoveries };
}

// The put/remove scan: PC put on, or lifted from, S on BOARD (position.cpp:1265).
static inline void rs_update_piece(
  const Piece board[SQUARE_NB], Piece pc, bool put_piece, Square s, DirtyThreats *dts) {
    const __m512i squares = rs_permutation_for(s);
    const __m512i pieces = rs_permute_board(squares, _mm512_loadu_si512(board));
    const __m512i pbit = rs_pieces_to_pbit(squares, pieces);
    const uint64_t closest = rs_find_closest(pbit);

    if (type_of_piece(pc) != KING) {
        const uint64_t outgoing = rs_outgoing_threats(pc, pbit, closest);
        const uint64_t incoming = rs_incoming_threats(pc, pbit, closest);
        rs_write_dirties(squares, pieces, outgoing, pc, s, put_piece, false, dts);
        rs_write_dirties(squares, pieces, incoming, pc, s, put_piece, true, dts);
    }

    const RsDiscoveries d = rs_discoveries(pbit, closest);
    rs_write_slider_dirties(squares, pieces, d.sliders, d.victims, put_piece, dts);
}

void threats_update_on_move(
  Piece board[SQUARE_NB], Piece pc, Square from, Square to, DirtyThreats *dts) {
    __m512i mb = _mm512_loadu_si512(board);
    const __m512i src_board = mb;

    mb = _mm512_mask_blend_epi8(square_bb(from), mb, _mm512_set1_epi8((char) NO_PIECE));
    mb = _mm512_mask_blend_epi8(square_bb(to), mb, _mm512_set1_epi8((char) pc));
    _mm512_storeu_si512(board, mb);
    const __m512i dst_board = mb;

    const __m512i src_squares = rs_permutation_for(from);
    const __m512i dst_squares = rs_permutation_for(to);
    const __m512i src_pieces = rs_permute_board(src_squares, src_board);
    const __m512i dst_pieces = rs_permute_board(dst_squares, dst_board);
    const __m512i src_pbit = rs_pieces_to_pbit(src_squares, src_pieces);
    const __m512i dst_pbit = rs_pieces_to_pbit(dst_squares, dst_pieces);
    const uint64_t src_closest = rs_find_closest(src_pbit);
    const uint64_t dst_closest = rs_find_closest(dst_pbit);
    const RsDiscoveries src_disc =
      rs_discoveries(src_pbit, src_closest & rs_exclusion_mask(src_squares, to));
    const RsDiscoveries dst_disc =
      rs_discoveries(dst_pbit, dst_closest & rs_exclusion_mask(dst_squares, from));

    if (type_of_piece(pc) != KING) {
        const uint64_t src_outgoing = rs_outgoing_threats(pc, src_pbit, src_closest);
        const uint64_t dst_outgoing = rs_outgoing_threats(pc, dst_pbit, dst_closest);
        const uint64_t src_incoming = rs_incoming_threats(pc, src_pbit, src_closest);
        const uint64_t dst_incoming = rs_incoming_threats(pc, dst_pbit, dst_closest);

        rs_write_dirties(src_squares, src_pieces, src_outgoing, pc, from, false, false, dts);
        rs_write_dirties(src_squares, src_pieces, src_incoming, pc, from, false, true, dts);
        rs_write_dirties(dst_squares, dst_pieces, dst_outgoing, pc, to, true, false, dts);
        rs_write_dirties(dst_squares, dst_pieces, dst_incoming, pc, to, true, true, dts);
    }

    rs_write_slider_dirties(src_squares, src_pieces, src_disc.sliders, src_disc.victims, false,
                            dts);
    rs_write_slider_dirties(dst_squares, dst_pieces, dst_disc.sliders, dst_disc.victims, true, dts);
}

void threats_update_on_mutate(
  Piece board[SQUARE_NB], Piece old_pc, Piece pc, Square s, DirtyThreats *dts) {
    const __m512i src_board = _mm512_loadu_si512(board);
    _mm512_storeu_si512(
      board, _mm512_mask_blend_epi8(square_bb(s), src_board, _mm512_set1_epi8((char) pc)));

    const __m512i squares = rs_permutation_for(s);
    const __m512i pieces = rs_permute_board(squares, src_board);
    const __m512i pbit = rs_pieces_to_pbit(squares, pieces);
    const uint64_t closest = rs_find_closest(pbit);

    const uint64_t old_outgoing = rs_outgoing_threats(old_pc, pbit, closest);
    const uint64_t old_incoming = rs_incoming_threats(old_pc, pbit, closest);
    const uint64_t new_outgoing = rs_outgoing_threats(pc, pbit, closest);
    const uint64_t new_incoming = rs_incoming_threats(pc, pbit, closest);

    rs_write_dirties(squares, pieces, old_outgoing, old_pc, s, false, false, dts);
    rs_write_dirties(squares, pieces, old_incoming, old_pc, s, false, true, dts);
    rs_write_dirties(squares, pieces, new_outgoing, pc, s, true, false, dts);
    rs_write_dirties(squares, pieces, new_incoming, pc, s, true, true, dts);
}
#endif

static inline void add_dirty_threat(
  DirtyThreats *dts, bool put_piece, Piece pc, Piece threatened, Square s, Square threatened_sq) {
    dts->list_values[dts->list_size] =
      dirty_threat_make(put_piece, pc, threatened, s, threatened_sq);
    dts->list_size++;
}

// Count a threatened queen as a threat feature only when the slider is itself a
// queen; every other threatened type always counts. Mirrors upstream
// can_slider_threat (position.cpp:1178). Rejecting here is what keeps the dirty
// list to the set the feature indexer accepts — the combinations filtered out are
// exactly those the index mapping sends out of range and the accumulator then
// discards, so recording them was pure work.
static inline bool can_slider_threat(Piece pc, Piece slider) {
    return type_of_piece(pc) != QUEEN || type_of_piece(slider) == QUEEN;
}

static void process_sliders(const Position *pos,
                            DirtyThreats *dts,
                            Bitboard sliders_in,
                            Square s,
                            Piece pc,
                            bool put_piece,
                            Bitboard no_rays,
                            Bitboard r_attacks,
                            Bitboard b_attacks,
                            Bitboard occupied_no_k,
                            bool add_direct) {
    Bitboard sliders = sliders_in;
    while (sliders != 0) {
        const Square slider_sq = pop_lsb(&sliders);
        const Piece slider = pos->board[slider_sq];

        const Bitboard ray = InverseRayPassBB[s][slider_sq];
        const Bitboard discovered = ray & (r_attacks | b_attacks) & occupied_no_k;

        if (discovered != 0 && (ray & no_rays) != no_rays) {
            const Square tsq = lsb(discovered);
            const Piece tpc = pos->board[tsq];
            if (can_slider_threat(tpc, slider))
                add_dirty_threat(dts, !put_piece, slider, tpc, slider_sq, tsq);
        }

        if (add_direct && can_slider_threat(pc, slider))
            add_dirty_threat(dts, put_piece, slider, pc, slider_sq, s);
    }
}

// Compile the body once per compute_ray value, as upstream's template
// instantiation does (position.cpp:1183 update_piece_threats<ComputeRay>). A
// merged runtime-bool body keeps both variants' state live across the whole
// function — the no-ray-only direct_sliders value survives the ray path and the
// register allocator spills for the union of both paths — where a specialized
// copy lets the ray variant drop it entirely.
__attribute__((always_inline)) static inline void
threats_update_piece_impl(bool compute_ray,
                          const Position *pos,
                          Piece pc,
                          bool put_piece,
                          Square s,
                          DirtyThreats *dts,
                          Bitboard no_rays,
                          DualAttacks slider_attacks) {
    const PieceType pt = type_of_piece(pc);
    const Bitboard occupied = pos->by_type[ALL_PIECES];
    const Bitboard rook_queens = pos->by_type[ROOK] | pos->by_type[QUEEN];
    const Bitboard bishop_queens = pos->by_type[BISHOP] | pos->by_type[QUEEN];
    const Bitboard r_attacks = slider_attacks.rook;
    const Bitboard b_attacks = slider_attacks.bishop;
    const Bitboard occupied_no_k = occupied ^ pos->by_type[KING];

    const Bitboard sliders = (rook_queens & r_attacks) | (bishop_queens & b_attacks);
    // Apply can_slider_threat in bitboard form: a threatened queen only counts
    // against a queen.
    const Bitboard direct_sliders = (pt == QUEEN) ? sliders & pos->by_type[QUEEN] : sliders;

    if (pt == KING) {
        if (compute_ray)
            process_sliders(pos, dts, sliders, s, pc, put_piece, no_rays, r_attacks, b_attacks,
                            occupied_no_k, false);
        return;
    }

    const Bitboard knights = pos->by_type[KNIGHT];
    const Bitboard white_pawns = pos->by_color[WHITE] & pos->by_type[PAWN];
    const Bitboard black_pawns = pos->by_color[BLACK] & pos->by_type[PAWN];

    // Reuse the prologue's magic lookups for the slider types instead of
    // re-deriving attacks_bb(pt, s, occupied): r_attacks/b_attacks ARE those
    // values. Upstream's compiled update_piece_threats does the same reuse (clang
    // CSEs the template's attacks_bb switch against the prologue); spelling it out
    // keeps the C build from re-running a masked magic multiply per slider call.
    Bitboard threatened = (pt == PAWN     ? PawnAttacksBB[color_of_piece(pc)][s]
                           : pt == BISHOP ? b_attacks
                           : pt == ROOK   ? r_attacks
                           : pt == QUEEN  ? (r_attacks | b_attacks)
                                          : PseudoAttacks[pt][s])
                        & occupied_no_k;
    Bitboard incoming = PseudoAttacks[KNIGHT][s] & knights;

    // Restrict both directions to the (attacker, attacked) pairs the threat feature
    // set actually encodes — upstream rejects the rest here rather than letting the
    // feature indexer drop them later. With SFNNv16 the pawn-pawn relationships moved
    // to the PP_3Wide feature set, so a pawn is no longer a threat target and only a
    // knight or a rook records an incoming pawn threat. The pusher block is gone.
    if (pt == KNIGHT || pt == ROOK)
        incoming |=
          (PawnAttacksBB[WHITE][s] & black_pawns) | (PawnAttacksBB[BLACK][s] & white_pawns);

    switch (pt) {
    case PAWN :
        threatened &= pos->by_type[KNIGHT] | pos->by_type[ROOK];
        break;
    case BISHOP :
    case ROOK :
        threatened &=
          pos->by_type[PAWN] | pos->by_type[KNIGHT] | pos->by_type[BISHOP] | pos->by_type[ROOK];
        break;
    default :
        break;  // already masked by occupied_no_k
    }

    while (threatened != 0) {
        const Square tsq = pop_lsb(&threatened);
        add_dirty_threat(dts, put_piece, pc, pos->board[tsq], s, tsq);
    }

    if (compute_ray) {
        process_sliders(pos, dts, sliders, s, pc, put_piece, no_rays, r_attacks, b_attacks,
                        occupied_no_k, true);
    } else {
        incoming |= direct_sliders;
    }

    while (incoming != 0) {
        const Square src_sq = pop_lsb(&incoming);
        add_dirty_threat(dts, put_piece, pos->board[src_sq], pc, src_sq, s);
    }
}

// The two instantiations upstream's template emits. Left inlinable: see threats.h.
//
// Both ray sets come in one pass, as upstream's update_piece_threats does
// (position.cpp:1203, `both_attacks_bb(s, occupied)`). They are a PARAMETER of the body
// rather than a line in it so that a caller scanning the same square twice can hand the
// same pair to both -- see threats_update_piece_no_ray_at.
void threats_update_piece_ray(
  const Position *pos, Piece pc, bool put_piece, Square s, DirtyThreats *dts, Bitboard no_rays) {
#ifdef MCFISH_THREAT_RAYSPACE
    // A move takes threats_update_on_move here, so only a put or a remove reaches this,
    // and neither leaves a ray out.
    assert(no_rays == ALL_SQUARES_BB);
    (void) no_rays;
    rs_update_piece(pos->board, pc, put_piece, s, dts);
#else
    threats_update_piece_impl(true, pos, pc, put_piece, s, dts, no_rays,
                              both_attacks_bb(s, pos->by_type[ALL_PIECES]));
#endif
}

void threats_update_piece_no_ray(
  const Position *pos, Piece pc, bool put_piece, Square s, DirtyThreats *dts, Bitboard no_rays) {
    threats_update_piece_impl(false, pos, pc, put_piece, s, dts, no_rays,
                              both_attacks_bb(s, pos->by_type[ALL_PIECES]));
}

void threats_update_piece_no_ray_at(const Position *pos,
                                    Piece pc,
                                    bool put_piece,
                                    Square s,
                                    DirtyThreats *dts,
                                    Bitboard no_rays,
                                    DualAttacks slider_attacks) {
    threats_update_piece_impl(false, pos, pc, put_piece, s, dts, no_rays, slider_attacks);
}
