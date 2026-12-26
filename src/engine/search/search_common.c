#include "search_common.h"

#include "../state/arena_source.h"
#include "option_source.h"
#include "output_sink.h"
#include "tb_source.h"
#include "time_source.h"

#include "../board/attacks.h"
#include "../board/bitboard.h"
#include "../board/legality.h"
#include "../board/movegen.h"
#include "../eval/evaluate.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// ---- injection seams ---------------------------------------------------
//
// The four seam headers declare only the pointers; their storage lives here so
// the whole search zone links with no extra translation unit. Every default is
// the headless answer documented in its header.

static void sink_drop_line(const char *str, size_t len) {
    (void) str;
    (void) len;
}
static bool sink_not_quiet(void) { return false; }
static void sink_ignore_nodes(uint64_t nodes) { (void) nodes; }

void (*OutputPrintLine)(const char *str, size_t len) = sink_drop_line;
bool (*OutputIsQuiet)(void) = sink_not_quiet;
void (*OutputSetLastNodesSearched)(uint64_t nodes) = sink_ignore_nodes;

static int option_zero_by_name(const char *name) {
    (void) name;
    return 0;
}
static int option_zero(void) { return 0; }
static bool option_false(void) { return false; }

int (*OptionIntByName)(const char *name) = option_zero_by_name;
int (*OptionSyzygyProbeDepth)(void) = option_zero;
int (*OptionSyzygyProbeLimit)(void) = option_zero;
bool (*OptionSyzygy50MoveRule)(void) = option_false;

// Back the arenas with plain aligned, zeroed memory when no host has registered.
//
// Correct but plain: it meets the two properties the callers actually depend on --
// 64-byte alignment and a zero fill -- and gives up the huge-page hint the live
// backend adds. Round the size up to the alignment, which aligned_alloc requires of
// its argument.
static void *arena_alloc_default(size_t size) {
    const size_t rounded = (size + 63u) & ~(size_t) 63u;
    void *const p = aligned_alloc(64, rounded);
    if (p != nullptr)
        memset(p, 0, rounded);
    return p;
}

static void arena_free_default(void *ptr) { free(ptr); }

void *(*ArenaAlloc)(size_t size) = arena_alloc_default;
void (*ArenaFree)(void *ptr) = arena_free_default;

// Provide a deterministic monotonic counter as the headless fallback. Reading a
// real OS clock is a platform service, so the engine cannot do it and stay
// portable; with no platform attached a per-call counter is a valid monotonic
// clock and keeps the run deterministic.
static int64_t HeadlessTicks = 0;
static int64_t time_default_now(void) { return ++HeadlessTicks; }

int64_t (*TimeNowMs)(void) = time_default_now;

static size_t tb_no_tablebases(void) { return 0; }
static TbProbeResult tb_unavailable(const char *fen, size_t fen_len, bool chess960) {
    (void) fen;
    (void) fen_len;
    (void) chess960;
    return (TbProbeResult) { 0, 0, 0, 0, 0 };
}
static TbProbeResult tb_unavailable_pos(Position *pos) {
    (void) pos;
    return (TbProbeResult) { 0, 0, 0, 0, 0 };
}

size_t (*TbMaxCardinality)(void) = tb_no_tablebases;
TbProbeResult (*TbProbeFen)(const char *fen, size_t fen_len, bool chess960) = tb_unavailable;
TbProbeResult (*TbProbeWdlPos)(Position *pos) = tb_unavailable_pos;

// ---- tuned tables ------------------------------------------------------

const int32_t PieceValueByPiece[PIECE_NB] = { 0, 208, 781, 825, 1276, 2538, 0, 0,
                                              0, 208, 781, 825, 1276, 2538, 0, 0 };

// ---- value model -------------------------------------------------------

Value search_value_draw(uint64_t nodes) {
    return (Value) (VALUE_DRAW - 1 + (int32_t) (nodes & 0x2));
}

Value search_value_to_tt(Value v, int ply) {
    if (value_is_win(v))
        return (Value) (v + ply);
    if (value_is_loss(v))
        return (Value) (v - ply);
    return v;
}

Value search_value_from_tt(Value v, int ply, int r50c) {
    // Test the common case first: VALUE_NONE is outside this range too.
    if (v > VALUE_TB_LOSS_IN_MAX_PLY && v < VALUE_TB_WIN_IN_MAX_PLY)
        return v;

    if (!value_is_valid(v))
        return VALUE_NONE;

    // Handle a TB win or better.
    if (value_is_win(v)) {
        // Downgrade a potentially false mate score.
        if (value_is_mate(v) && VALUE_MATE - v > 100 - r50c)
            return (Value) (VALUE_TB_WIN_IN_MAX_PLY - 1);
        // Downgrade a potentially false TB score.
        if (VALUE_TB - v > 100 - r50c)
            return (Value) (VALUE_TB_WIN_IN_MAX_PLY - 1);
        return (Value) (v - ply);
    }

    // Handle a TB loss or worse.
    if (value_is_mated(v) && VALUE_MATE + v > 100 - r50c)
        return (Value) (VALUE_TB_LOSS_IN_MAX_PLY + 1);
    if (VALUE_TB + v > 100 - r50c)
        return (Value) (VALUE_TB_LOSS_IN_MAX_PLY + 1);
    return (Value) (v + ply);
}

Value to_corrected_static_eval(Value v, int cv) {
    const int adjusted = v + cv / 131072;
    const int lo = VALUE_TB_LOSS_IN_MAX_PLY + 1;
    const int hi = VALUE_TB_WIN_IN_MAX_PLY - 1;
    return (Value) (adjusted < lo ? lo : adjusted > hi ? hi : adjusted);
}

// ---- Step 8 / 9 / 10 / 12 -----------------------------------------------

int futility_margin(
  int depth, bool tt_hit, bool improving, bool opponent_worsening, int correction_value) {
    const int capped = 45 + depth * 4 < 87 ? 45 + depth * 4 : 87;
    const int futility_mult = capped - 20 * (int) (!tt_hit);
    const int imp = (int) improving;
    const int opp = (int) opponent_worsening;
    const int abs_corr = correction_value < 0 ? -correction_value : correction_value;
    return futility_mult * depth - (2790 * imp + 316 * opp) * futility_mult / 1024
         + abs_corr / 187260;
}

int futility_return(int beta, int eval) { return (702 * beta + 322 * eval) / 1024; }

int razor_margin(int depth) { return 339 * depth; }

int null_move_threshold(int beta, int depth, bool improving) {
    return beta - 14 * depth - 46 * (int) improving + 368;
}

// Clamp the static eval's share to ply / 2, so a large excess near the root cannot
// reduce the verification away (search.cpp:1040).
int null_move_reduction(int depth, int static_eval, int beta, int ply) {
    const int excess = (static_eval - beta) / 261;
    const int cap = ply / 2;
    return 7 + depth / 3 + (excess < 0 ? 0 : excess > cap ? cap : excess);
}

int nmp_min_ply_of(int ply, int depth, int r) { return ply + 3 * (depth - r) / 4; }

int probcut_beta(int beta, bool improving) { return beta + 242 - 66 * (int) improving; }

int probcut_beta_deep(int beta) { return beta + 404; }

// ---- Step 16 -----------------------------------------------------------

int move_count_limit(int depth, bool improving) {
    return (3 + depth * depth) / (2 - (int) improving);
}

int history_prune_threshold(int depth) { return -4346 * depth; }

int lmr_divisor(int depth) {
    const int d = depth < 16 ? depth : 16;
    return 2989 + 6 * (d - 9) * (d - 8);
}

int quiet_futility_value(int static_eval, int lmr_depth, bool eval_gt_alpha) {
    return static_eval + 112 * lmr_depth + 86 * (int) eval_gt_alpha + 152;
}

int quiet_see_margin(int lmr_depth) { return 25 * lmr_depth * lmr_depth; }

int capture_futility_value(int static_eval, int lmr_depth, int piece_val, int capt_hist) {
    return static_eval + 234 + 238 * lmr_depth + piece_val + 117 * capt_hist / 1024;
}

// upstream e4a635486: drop the max(.., 0) clamp.
int capture_see_margin(int depth, int capt_hist) { return 173 * depth + capt_hist * 33 / 1024; }

// ---- Step 16 -----------------------------------------------------------

// Share abs(correctionValue)/201447 between both singular margins.
static int corr_val_adj(int correction_value) {
    const int a = correction_value < 0 ? -correction_value : correction_value;
    return a / 201447;
}

int singular_beta(int tt_value, bool ttpv_and_not_pv, int depth) {
    return tt_value - (947 * depth + 970 * (int) ttpv_and_not_pv * depth) / 1024;
}

int singular_double_margin(
  bool pv_node, bool not_tt_capture, int correction_value, int tt_move_history, bool ply_gt_root) {
    return -2 + 191 * (int) pv_node - 161 * (int) not_tt_capture - corr_val_adj(correction_value)
         - 383 * tt_move_history / 32768 - (int) ply_gt_root * 37;
}

int singular_triple_margin(
  bool pv_node, bool not_tt_capture, bool ttpv, int correction_value, bool ply_gt_root) {
    return 70 + 267 * (int) pv_node - 198 * (int) not_tt_capture + 79 * (int) ttpv
         - corr_val_adj(correction_value) - (int) ply_gt_root * 42;
}

// ---- Step 18 ------------------------------------------------------

// The entries are int(2872 / 128.0 * log(i)) -- a scaled logarithm, 0 through 124
// across the whole table and never negative. u16 is what says so: as int32_t that is a
// fact no compiler can use, so the `/ 512` in reduction_of has to allow for a negative
// dividend and pays the round-toward-zero correction on every move the search reduces.
// Both factors of the product below are then provably non-negative and the shift stands
// alone. The table halves too, 1024 bytes to 512; nothing here measures that.
void search_fill_reductions(uint16_t *reductions, size_t count) {
    for (size_t i = 1; i < count; ++i)
        reductions[i] = (uint16_t) (2872.0 / 128.0 * log((double) i));
}

const uint16_t *search_reductions_table(void) {
    // Fill on first use. The values are a pure function of the index, so a benign
    // race would write byte-identical entries; first use is single-threaded anyway
    // (the main thread's per-worker setup runs before siblings start).
    static uint16_t table[MAX_MOVES];
    static bool filled = false;
    if (!filled) {
        search_fill_reductions(table, MAX_MOVES);
        filled = true;
    }
    return table;
}

int reduction_of(const uint16_t *reductions, int depth, int move_number, bool improving) {
    const int reduction_scale = reductions[depth] * reductions[move_number];
    // Upstream adds `!i * reductionScale * 193 / 512` (search.cpp:1902). For a whole number
    // x, x + x * 193 / 512 is x * 705 / 512, so the flag picks the factor of one multiply.
    // It must stay a pick and not a branch: `improving` is not predictable from the
    // branch address alone.
    return reduction_scale * (improving ? 512 : 512 + 193) / 512 + 961;
}

int lmr_ttpv_reduction(bool pv_node, bool value_gt_alpha, bool depth_ge, bool cut_node) {
    return 3188 + (int) pv_node * 986 + (int) value_gt_alpha * 889
         + (int) depth_ge * (834 + (int) cut_node * 933);
}

int lmr_corr_reduction(int correction_value) {
    const int a = correction_value < 0 ? -correction_value : correction_value;
    return a / 25622;
}

int lmr_stat_score_reduction(int stat_score) { return stat_score * 429 / 4096; }

// Scale the reduction by how far alpha sits from the static eval. The result is
// SIGNED and is added to r, where a larger r searches shallower: a node whose eval
// already beats alpha keeps depth, and one that would have to climb to alpha is
// cut harder. The clamp is asymmetric, so climbing costs more than beating pays.
int lmr_alpha_gap_reduction(int alpha, int eval) {
    const int gap = alpha - eval;
    return 3 * (gap < -64 ? -64 : gap > 96 ? 96 : gap);
}

int lmr_all_node_scale(int r, int depth) { return r * 268 / (256 * depth + 286); }

int capture_stat_score(int piece_val, int capture_hist) {
    return (973 * piece_val + 124 * capture_hist) / 128;
}

// Upstream reweighted this from `2*main + cont0 + cont1` to a /1024 blend
// (search.cpp). C and C++ both truncate toward zero, so the division needs no
// adjustment -- but it is a division now, and dropping it would silently scale
// every reduction by 1024.
int quiet_stat_score(int main_hist, int cont0, int cont1) {
    return (2236 * main_hist + 1160 * cont0 + 1082 * cont1) / 1024;
}

// ---- post-loop bonuses -------------------------------------------------

int tt_move_history_depth_bonus(int depth) { return -396 - 102 * depth; }

int tt_move_history_match_bonus(bool best_is_tt) { return best_is_tt ? 948 : -786; }

int prior_bonus_scale(
  int prev_stat_score, int depth, bool prev_movecount_gt8, bool cond_a, bool cond_b) {
    const int capped = 59 * depth < 431 ? 59 * depth : 431;
    const int s = -235 - prev_stat_score / 109 + capped + 200 * (int) prev_movecount_gt8
                + 152 * (int) cond_a + 153 * (int) cond_b;
    return s > 0 ? s : 0;
}

int prior_scaled_bonus_base(int depth) {
    const int v = 148 * depth - 83;
    return v < 1217 ? v : 1217;
}

int prior_conthist_scale(int scaled_bonus) { return scaled_bonus * 286 / 16384; }
int prior_mainhist_scale(int scaled_bonus) { return scaled_bonus * 212 / 32768; }
int prior_pawnhist_scale(int scaled_bonus) { return scaled_bonus * 329 / 8192; }

int correction_history_bonus(int eval_delta, int depth, bool has_best_move) {
    const int w = has_best_move ? 12 : 19;
    const int raw = eval_delta * depth * w / 128;
    const int clamped = raw < -256 ? -256 : raw > 256 ? 256 : raw;
    return 1057 * clamped / 1024;
}

int multicut_correction_bonus(int eval_delta) {
    const int raw = eval_delta * 704 / 1024;
    const int limit = CORRECTION_HISTORY_LIMIT / 4;
    const int clamped = raw < -limit ? -limit : raw > limit ? limit : raw;
    return 1098 * clamped / 1024;
}

int correction_value_blend(
  int pcv, int micv, int wnpcv, int bnpcv, int cch2, int cch4, int cch6, bool m_ok) {
    const int cntcv = m_ok ? 8335 * cch2 + 8337 * cch4 + 6237 * cch6 : 76511;
    return 14120 * pcv + 9650 * micv + 12401 * (wnpcv + bnpcv) + cntcv;
}

int eval_diff(int static_eval_diff) {
    const int raw = -static_eval_diff;
    const int hi = raw < 177 ? raw : 177;
    return (hi > -191 ? hi : -191) + 60;
}

// ---- qsearch blends ----------------------------------------------------

int qsearch_stand_pat_blend(int best_value, int beta) {
    return (478 * best_value + 546 * beta) / 1024;
}

int qsearch_fail_high_blend(int best_value, int beta) {
    return (482 * best_value + 542 * beta) / 1024;
}

int qsearch_futility_base(int static_eval) { return static_eval + 316; }

// ---- aspiration --------------------------------------------------------

int aspiration_initial_delta(size_t thread_idx, int mean_squared_score) {
    const int tmod = (int) (thread_idx % 8);
    const int abs_mss = mean_squared_score < 0 ? -mean_squared_score : mean_squared_score;
    return 5 + tmod + abs_mss / 11172;
}

int aspiration_delta_grow(int delta) { return delta + 49 * delta / 128; }

// ---- board predicates --------------------------------------------------

bool search_gives_check(const Position *pos, Move m) {
    // The predicate lives in the board zone (legality.c): pos_do_move trusts its
    // gives_check argument to equal it, so every do_move caller — search or not —
    // must reach the one definition.
    return pos_gives_check(pos, m);
}

// ---- node-level primitives ---------------------------------------------

void search_update_sel_depth(SearchCtx *ctx, int ply) {
    if (ctx->sel_depth < ply + 1)
        ctx->sel_depth = ply + 1;
}

#ifdef MCFISH_EVAL_MATERIAL
// Score the position by material alone, ignoring every network.
//
// MEASUREMENT HARNESS, off in every shipped build. It isolates the spine — move
// generation, movepick, the histories, the TT and the pruning arithmetic — from
// the NNUE, so a differential against an oracle patched with the SAME formula
// measures the search and nothing else. The weights are written here rather than
// read from either engine's tables precisely so the two sides cannot drift: the
// trees must stay identical or the differential is void.
static Value material_only_eval(const Position *pos) {
    static constexpr int weight[QUEEN + 1] = { 0, 100, 320, 330, 500, 900 };
    const Color us = pos->side_to_move;
    const Color them = flip_color(us);
    int v = 0;
    for (PieceType pt = PAWN; pt <= QUEEN; ++pt)
        v += weight[pt]
           * (popcount_bb(pieces_cp(pos, us, pt)) - popcount_bb(pieces_cp(pos, them, pt)));
    return (Value) v;
}
#endif

Value search_evaluate(SearchCtx *ctx, const Position *pos) {
#ifdef MCFISH_EVAL_MATERIAL
    (void) ctx;
    return material_only_eval(pos);
#else
    // Branch on the per-go readiness byte, not on the eval zone's global load
    // state plus the arena pointer: the answer cannot change inside a go, and
    // upstream's Worker::evaluate carries no per-node re-test at all.
    if (ctx->eval_nnue_ready)
        return evaluate_nnue(ctx->eval_arena, pos);
    return evaluate_with_arena(ctx->eval_arena, pos);
#endif
}

// ---- history-update family (upstream search.cpp:1928-2030) --------------
//
// Read the search Stack directly, as upstream's update_all_stats /
// update_quiet_histories / update_continuation_histories do; history.c keeps
// only the table primitives. Walking the real stack frames here removes the
// per-call frame gather the old history.c seam copied.

// Test move validity as upstream's Move::is_ok does — by the two reserved
// encodings, not by from != to.
static inline bool hist_move_ok(Move m) { return m != MOVE_NONE && m != MOVE_NULL; }

static inline PieceType hist_piece_type_on(const Position *pos, Square s) {
    return type_of_piece(piece_on(pos, s));
}

// Scale the quiet-history bonus (update_quiet_histories). Each is bonus * N / 1024
// with toward-zero division; the pawn-history scale picks its weight by sign.
static inline int quiet_low_ply_scale(int bonus) { return bonus * 734 / 1024; }
static inline int quiet_cont_scale(int bonus) { return bonus * 795 / 1024; }

static inline int quiet_pawn_scale(int bonus) {
    const int weight = bonus > -5 ? 1056 : 423;
    return bonus * weight / 1024;
}

// Compute the base stat bonus/malus applied at the end of search() when a
// bestMove is found (update_all_stats).
static inline int stat_bonus(int depth, bool is_tt_move, int prev_stat_score) {
    const int base = 133 * depth - 85;
    return (base < 1379 ? base : 1379) + 378 * (int) is_tt_move + 38 * prev_stat_score / 1024;
}

static inline int stat_malus(int depth) {
    const int base = 968 * depth - 235;
    return base < 2244 ? base : 2244;
}

// Index the continuation-history positive-consistency multipliers by the running
// positive_count in search_update_continuation_histories.
static constexpr int CmhcMultipliers[6] = { 95, 98, 113, 108, 123, 119 };

typedef struct {
    int i;  // plies back from the walk's base
    int w;
} ConthistBonus;

static constexpr ConthistBonus ConthistBonuses[5] = {
    { 1, 511 }, { 2, 345 }, { 3, 151 }, { 4, 257 }, { 6, 203 },
};

// Fold the weight and the consistency multiplier into ONE u16 scale.
//
// THE TYPE IS THE WHOLE POINT. `shared_stats_update` clamps its delta to
// +-HIST_LIMIT_CONTINUATION, and until upstream's `47be34c5` no compiler emitted
// that clamp here: the product was an `int`, signed overflow is undefined so its
// range is INT_MAX, and the divisor of 131072 carried that down to 16383 -- under
// the limit, so the comparison's ranges could not meet and the clamp folded away.
// Halving the divisor to 65536 doubles the bound to 32767, which is ABOVE the
// limit of 30000, and the unrolled copies of the clamp came back.
//
// A u16 scale restores the proof soundly. It bounds the multiplier at 65535 where
// an `int` bounds it only at INT_MAX, so a caller that bounds the bonus bounds the
// quotient: |bonus * scale / 65536| <= |bonus|. The widest entry is 511 * 123 =
// 62853, so the fold costs no range.
//
// THE PRODUCTS ARE WRITTEN OUT, and that is a portability requirement rather than
// a preference: building this table by subscripting the two arrays above is an
// integer constant expression to clang and is NOT one to gcc, which refuses the
// `constexpr` initializer outright. Folding at run time instead is portable and
// was measured -- it costs 0.030% of instructions and, because the two-multiply
// chain inflates the unrolled steps, 2.6% of L1 instruction misses. A table
// is worth keeping at the price of writing its entries down.
//
// The price is a SECOND OWNER for every weight and multiplier, and that is what
// `test_conthist_scale_table` retires: it recomputes every product from the two
// arrays and compares. A retune that moves one number and forgets the other is a
// test failure rather than a silently wrong history update.
//
// Do NOT restore the old divisor to get the old proof back -- that bound was never
// sound. Upstream's own reproducer overflows the product under `-ftrapv`, which is
// what `47be34c5` fixed; the speed it bought was undefined behaviour rather than
// work avoided.
static constexpr uint16_t ConthistScale[5][6] = {
    { 48545, 50078, 57743, 55188, 62853, 60809 },  // 511
    { 32775, 33810, 38985, 37260, 42435, 41055 },  // 345
    { 14345, 14798, 17063, 16308, 18573, 17969 },  // 151
    { 24415, 25186, 29041, 27756, 31611, 30583 },  // 257
    { 19285, 19894, 22939, 21924, 24969, 24157 },  // 203
};

// Report whether every entry above is still the product the two arrays name.
// Exported for the unit suite alone; nothing in the engine calls it.
bool conthist_scale_table_agrees(void) {
    for (size_t b = 0; b < 5; ++b)
        for (size_t m = 0; m < 6; ++m)
            if ((int) ConthistScale[b][m] != ConthistBonuses[b].w * CmhcMultipliers[m])
                return false;
    return true;
}

// The tail the delta adds after the divide, at the two nearest frames.
static constexpr int CONTHIST_NEAR_FRAME_BONUS = 73;

// The largest bonus for which the delta provably cannot reach the clamp, derived
// from the limit rather than written down: with a u16 scale the quotient is at
// most the bonus itself, so the tail is all that has to be left over.
static constexpr int CONTHIST_BONUS_BOUND = HIST_LIMIT_CONTINUATION.v - CONTHIST_NEAR_FRAME_BONUS;

// Hold the derivation the fast arm below rests on, in the widest type, so a retune
// of either constant is a compile error rather than a silently returning clamp.
static_assert((int64_t) CONTHIST_BONUS_BOUND * UINT16_MAX / 65536 + CONTHIST_NEAR_FRAME_BONUS
                <= HIST_LIMIT_CONTINUATION.v,
              "a bounded conthist bonus must not reach the continuation limit");

// Compute the per-entry continuation-history update delta.
//
// The weights and this divisor are halved together against the values upstream
// carried before `47be34c5`, which is exact for both signs -- truncation toward
// zero commutes with the exact halving of the product -- and it buys the headroom
// that made the old form overflow `int` on a deep enough bonus. Leave the
// arithmetic signed and unguarded, as upstream does: a future retune that
// overflows it again is a UBSan failure in `./build.sh test` rather than a silent
// wrap this port would then have to reproduce.
static inline int conthist_delta(int bonus, size_t b, int positive_count, int i) {
    return bonus * ConthistScale[b][positive_count] / 65536
         + CONTHIST_NEAR_FRAME_BONUS * (int) (i < 2);
}

// Walk the five frames. Taken twice below, so it must inline at both call sites:
// the whole point is that ONE of the two copies carries a proved bound on `bonus`
// and the other does not.
[[gnu::always_inline]] static inline void
conthist_walk(const Stack *ss, Piece pc, Square to, int bonus, bool bounded) {
    int positive_count = 0;

    for (size_t b = 0; b < 5; ++b) {
        if (ss->in_check && ConthistBonuses[b].i > 2)
            break;

        const Stack *const frame = ss - ConthistBonuses[b].i;
        if (!hist_move_ok(frame->current_move))
            continue;

        SharedStat *entry = &frame->continuation_history[(size_t) pc * SQUARE_NB + (size_t) to];
        if (shared_stat_load(entry) > 0)
            ++positive_count;

        const int delta = conthist_delta(bonus, b, positive_count, ConthistBonuses[b].i);
        // `bounded` is a constant at both call sites and the walk is always_inline,
        // so this selects the entry point rather than branching on it.
        if (bounded)
            shared_stats_update_bounded(entry, delta, HIST_LIMIT_CONTINUATION);
        else
            shared_stats_update(entry, delta, HIST_LIMIT_CONTINUATION);
    }
}

// The same walk with the clamp kept, out of line because it is the arm the bonus
// does not reach.
[[gnu::noinline, gnu::cold]] static void
conthist_walk_unbounded(const Stack *ss, Piece pc, Square to, int bonus) {
    conthist_walk(ss, pc, to, bonus, false);
}

void search_update_continuation_histories(const Stack *ss, Piece pc, Square to, int bonus) {
    // Two arms running the same walk. The bonus reaching here is far below the
    // bound -- the whole default bench peaks at 17276 -- so the second arm is the
    // one that is never taken, and the branch buys the first arm a range the clamp
    // in `shared_stats_update` cannot meet.
    //
    // A clamp on the bonus would NOT do: the scales differ, so clamping would
    // change the frames whose scale is small and whose delta never approached the
    // limit. The bound has to be proved, not imposed.
    if (bonus >= -CONTHIST_BONUS_BOUND && bonus <= CONTHIST_BONUS_BOUND)
        conthist_walk(ss, pc, to, bonus, true);
    else
        conthist_walk_unbounded(ss, pc, to, bonus);
}

void search_update_quiet_histories(
  SearchCtx *ctx, const Position *pos, const Stack *ss, Move m, int bonus) {
    Histories *const h = ctx->hist;
    const size_t raw = m;
    int16_t *main_entry = &h->main_history[(size_t) pos->side_to_move * HIST_UINT16 + raw];
    const Piece pc = piece_on(pos, move_from(m));
    const Square to = move_to(m);
    SharedStat *pawn_entry =
      &pawn_history_row(h, pos->st->pawn_key)[(size_t) pc * SQUARE_NB + (size_t) to];

    stats_update(main_entry, bonus, HIST_LIMIT_MAIN);

    if (ss->ply < LOW_PLY_HISTORY_SIZE) {
        int16_t *lowply_entry = &h->low_ply_history[(size_t) ss->ply * HIST_UINT16 + raw];
        stats_update(lowply_entry, quiet_low_ply_scale(bonus), HIST_LIMIT_LOW_PLY);
    }

    search_update_continuation_histories(ss, pc, to, quiet_cont_scale(bonus));
    shared_stats_update(pawn_entry, quiet_pawn_scale(bonus), HIST_LIMIT_PAWN);
}

void search_update_all_stats(SearchCtx *ctx,
                             const Position *pos,
                             const Stack *ss,
                             Move best_move,
                             Square prev_sq,
                             const Move *quiets,
                             size_t n_quiets,
                             const Move *captures,
                             size_t n_captures,
                             int depth,
                             Move tt_move) {
    Histories *const h = ctx->hist;
    const bool is_tt = best_move == tt_move;
    int bonus = stat_bonus(depth, is_tt, (ss - 1)->stat_score);
    const int malus = stat_malus(depth);

    // Scale the best-move bonus by the number of searched moves, at every node
    // (search.cpp:1998). Match upstream's `bonus += bonus * uint64_t(N) / 256`
    // EXACTLY: the mul/div are UNSIGNED (int promoted to uint64_t), which differs
    // from signed when bonus < 0; the u64 sum narrows back to i32.
    const uint64_t n = (uint64_t) (n_quiets + n_captures);
    const uint64_t bu = (uint64_t) (int64_t) bonus;
    bonus = (int32_t) (uint32_t) (bu + bu * n / 256);

    // Key every capture's history on whether the enemy attacks its target square.
    const Bitboard threats = threats_by(pos, ALL_PIECES);
    const bool capture_best = search_capture_stage(pos, best_move);

    if (!capture_best) {
        search_update_quiet_histories(ctx, pos, ss, best_move, bonus * 903 / 1024);

        int actual_malus = malus * 1168 / 1024;
        for (size_t i = 0; i < n_quiets; ++i) {
            actual_malus = actual_malus * 922 / 1024;
            search_update_quiet_histories(ctx, pos, ss, quiets[i], -actual_malus);
        }
    } else {
        const Piece moved_pc = piece_on(pos, move_from(best_move));
        const Square to = move_to(best_move);
        stats_update(capture_entry(h, moved_pc, to, (threats & square_bb(to)) != 0,
                                   hist_piece_type_on(pos, to)),
                     bonus * 1423 / 1024, HIST_LIMIT_CAPTURE);
    }

    // A move count of 1 + tt_hit implies a real previous move: a null-move frame and
    // the root's pad frame both carry 0.
    if ((ss - 1)->move_count == 1 + (int) (ss - 1)->tt_hit && captured_piece(pos) == NO_PIECE) {
        // Walk from (ss - 1), as upstream's update_continuation_histories(ss - 1, ...).
        search_update_continuation_histories(ss - 1, piece_on(pos, prev_sq), prev_sq,
                                             -malus * 704 / 1024);
    }

    for (size_t j = 0; j < n_captures; ++j) {
        const Move move = captures[j];
        const Piece moved_pc = piece_on(pos, move_from(move));
        const Square to = move_to(move);
        stats_update(capture_entry(h, moved_pc, to, (threats & square_bb(to)) != 0,
                                   hist_piece_type_on(pos, to)),
                     -malus * 1380 / 1024, HIST_LIMIT_CAPTURE);
    }
}

// ---- transposition-table adapter ---------------------------------------

void search_tt_save(
  TTWriter writer, Key key, Value v, bool is_pv, Bound b, int depth, Move m, Value ev) {
    tt_save(writer, key, v, is_pv, b, depth, m, ev);
}

void search_tt_penalize(TTWriter writer, int amount) { tt_penalize(writer, amount); }
