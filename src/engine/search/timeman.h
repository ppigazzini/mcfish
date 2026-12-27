// Own the think-time budget for one `go`: turn the clock on the UCI command into
// an optimum and a maximum time for this move, and answer how much of that budget
// has been spent.
//
// The budget arithmetic is a pure function of its input record — timeman_compute
// reads no clock, no option, and no position. The stateful wrapper is
// search_tm_init (search_setup.h), which reads the options and the carried state
// into that record and stores the result, so the formulas stay testable without a
// running search.
//
// Nothing here reads the clock. Callers read it on a node-count checkpoint, never in
// the recursion: that is what keeps a fixed-depth run reproducible at any machine speed.
//
// available_nodes is -1 until the first init of a `nodes as time` game and is
// carried across moves; timeman_clear resets it, and both budget bounds, at the
// start of a new game. cyclic_budget needs no reset of its own: it is re-derived
// on the same first init that leaves available_nodes behind.
//
// Upstream: timeman.h:34 (TimeManagement).

#ifndef MCFISH_TIMEMAN_H
#define MCFISH_TIMEMAN_H

#include "../board/types.h"

#include <stdint.h>

// Hold a point in time, or a duration, in milliseconds. In `nodes as time` mode
// the same type carries a node count instead — the conversion is what that mode
// is. The unit is milliseconds, matching upstream's TimePoint.
typedef int64_t TimePoint;

// Stand for "no budget was computed", in the budget's own type.
//
// A `go` whose side-to-move clock is zero still runs under time management when
// the OTHER side's clock is set, and both bounds are read on that path; without a
// value of their own they answer with the previous `go`'s budget. This is a
// TimePoint like every real deadline and nothing distinguishes them -- a value in
// the domain, not a state outside it, which docs/type-design.md records
// alongside the same limitation on the UNIT these bounds carry.
//
// Half of the range rather than all of it: a comparison may add to a bound, and
// signed overflow is undefined.
static constexpr TimePoint TIMEMAN_NO_BOUND = INT64_MAX / 2;

typedef struct {
    TimePoint start_time;
    TimePoint optimum_time;
    TimePoint maximum_time;
    // Related to `nodes as time` mode:
    int64_t available_nodes;     // -1 when no `nodes as time` game has started
    int32_t previous_movestogo;  // the last `go`'s movestogo, 0 before the first
    int64_t cyclic_budget;       // nodes one cycle of a cyclic control is worth
    bool use_nodes_time;         // true while in `nodes as time` mode
} TimeManagement;

// Mirror the pure core of Stockfish's TimeManagement::init.
typedef struct {
    TimePoint time;
    // The OPPONENT's clock. Read only by the time-advantage scale below, which is
    // the one term the budget takes from the other side.
    TimePoint time_them;
    TimePoint inc;
    TimePoint start_time;
    TimePoint npmsec;
    TimePoint move_overhead;
    int64_t available_nodes;
    int32_t previous_movestogo;
    int64_t cyclic_budget;
    TimePoint current_optimum_time;
    TimePoint current_maximum_time;
    int32_t movestogo;
    int32_t ply;
    double original_time_adjust;  // negative until the first move of the game
    bool ponder;
} TimemanInput;

typedef struct {
    TimePoint time;
    TimePoint inc;
    TimePoint start_time;
    TimePoint npmsec;
    int64_t available_nodes;
    int32_t previous_movestogo;
    int64_t cyclic_budget;
    TimePoint optimum_time;
    TimePoint maximum_time;
    double original_time_adjust;
    bool use_nodes_time;
} TimemanOutput;

// Compute the budget. With a zero clock, report both bounds as TIMEMAN_NO_BOUND;
// only start_time and use_nodes_time are otherwise established (upstream
// timeman.cpp:61).
TimemanOutput timeman_compute(TimemanInput input);

// Reset the carried-over node budget. Call at the start of a new game.
void timeman_clear(TimeManagement *tm);

// Spend NODES from the `nodes as time` budget, never below zero. Callers pass the
// nodes searched less this move's increment, matching upstream.
void timeman_advance_nodes_time(TimeManagement *tm, int64_t nodes);

#endif  // MCFISH_TIMEMAN_H
