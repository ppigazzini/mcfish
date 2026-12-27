// Own the StateInfo arena: the chain of per-ply records that backs a position and
// the moves applied to it from the UCI `position ... moves ...` line.
//
// POINTER STABILITY IS THE WHOLE CONTRACT. `pos_do_move` writes into the newest
// record while every earlier one stays referenced — by `st->previous`, by the
// repetition walk, and by the search's own frames. A record's address must
// therefore never change once handed out. That rules out the obvious
// implementation (one growable array of StateInfo), because a reallocation would
// move records that are still live and turn the whole chain into dangling
// pointers. Each record here is its own allocation, which is stable by
// construction.
//
// The list starts non-empty: one zeroed root. `state_list_reset` returns it to
// exactly that. A root with `rep_window == 0` is what bounds every backward
// walk in `repetition.c`, so a root that is not zeroed is a read off the end of
// the chain.
//
// Every allocating call returns nullptr on failure and leaves the list unchanged and
// usable — the list is legitimately growable (bounded by the move list a client
// sends, not by MAX_PLY), so out-of-memory is an error to propagate, not to
// assert on.
//
// Golden: `Stockfish/src/uci.h` (`StateListPtr`) and
// `Stockfish/src/uci.cpp: UCIEngine::position`.

#ifndef MCFISH_STATE_LIST_H
#define MCFISH_STATE_LIST_H

#include <stddef.h>

#include "position_types.h"
#include "types.h"

typedef struct StateList StateList;

// Create a list holding a single zeroed root StateInfo. Return nullptr on failure.
[[nodiscard]] StateList *state_list_create(void);

// Free the list and every StateInfo in it. Accept nullptr.
void state_list_destroy(StateList *list);

// Drop to a single fresh zeroed root and return its address. Cannot fail: the root
// block already exists, so this only frees and zeroes.
StateInfo *state_list_reset(StateList *list);

// Append one zeroed StateInfo and return its address. Return nullptr on failure,
// leaving the list unchanged.
[[nodiscard]] StateInfo *state_list_push(StateList *list);

#endif  // MCFISH_STATE_LIST_H
