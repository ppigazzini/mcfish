# Shell

Everything under [`src/shell/`](../src/shell): `main`, the UCI loop and option
table, and the benchmark. This is the process — the only zone that reads stdin,
writes stdout, or knows the protocol exists.

Audience: shell contributors. The zone rule this page depends on is in
[architecture.md](architecture.md).

### `stop` and `ponderhit`: what is adjudicated, and what cannot be

Both have transcript cases (`tools/cases/transcript/stop.uci`, `ponderhit.uci`), and
what those adjudicate is the **piped** form: the gate sends the whole script at once,
so the command overtakes the search and both engines return the same cut-short
answer. That is a real comparison against upstream and it is byte-exact.

It is not the interesting path. A `stop` that lands inside a **running** search ends
it wherever the clock got to, and the node count on the final `info` line moves run to
run — measured at 443388 and 460932 on two consecutive runs of the same binary. No
golden can hold that, and eliding the count would delete the only part that carries
information.

`./build.sh async-check` covers it on invariants instead: exactly one bestmove, that
move legal in the position, the engine still answering `isready`, and `quit` during a
search actually exiting. Those hold whatever the clock did, and they need no reference
— which is why they are the right shape here rather than an mcfish-authored
expectation of upstream's output.

Three of the ten are a different claim: the engine still **answers at all**. An
`export_net` arriving during a live search, a `go movetime 0` — unbounded here,
because zero means absent everywhere below the parse — and a critical error raised
while workers sit inside a tablebase probe. None of them changes an answer; each stops
there being one, and only a deadline the harness owns can tell that from a slow
search.

## The split

The zone is decomposed into single-responsibility modules, each owning one thing and
reaching the others only through a header. No file holds both the state and the
stream, which is the entanglement the split exists to remove.

**The dispatch and the transport:**

- [`uci.c`](../src/shell/uci.c) — **the command dispatch** ([`uci.h`](../src/shell/uci.h)).
  Reads a line, routes it to an `engine_*` call. Holds no engine state and no stream.
- [`uci_output.c`](../src/shell/uci_output.c) — **the stdio funnel and the debug-log
  tee** ([`uci_output.h`](../src/shell/uci_output.h)). The only module in the tree
  that writes to a stream.
- [`version.c`](../src/shell/version.c) — the name, the version, and the `compiler`
  block that the command of that name and `speedtest` both print.

**The session, behind the [`engine.h`](../src/shell/engine.h) facade:**

- [`engine.c`](../src/shell/engine.c) — **the session**: the position and its
  unbounded state chain, the search entry points, and the startup sequence that wires
  the rest together.
- [`engine_options.c`](../src/shell/engine_options.c) — **the option table**: the
  wire-order registration and every on-change callback.
- [`engine_nnue.c`](../src/shell/engine_nnue.c) — **the resident net**: the load, the
  status line, and the refuse-to-run check.

**The pieces they drive:**

- [`main.c`](../src/shell/main.c) — the composition root.
- [`ucioption.c`](../src/shell/ucioption.c) — the typed option-table container.
- [`benchmark.c`](../src/shell/benchmark.c) and its data
  [`bench_positions.c`](../src/shell/bench_positions.c) — the fixed bench.
- [`speedtest.c`](../src/shell/speedtest.c) and its data
  [`speedtest_positions.c`](../src/shell/speedtest_positions.c) — the throughput
  replay: five games, the movetime fit, and the three clamped arguments.
- [`command_runner.h`](../src/shell/command_runner.h) — the two calls a bench makes into
  the dispatch. `uci.c` starts both benches and hands them these, so neither includes
  the loop that starts it.
- [`syzygy_option.c`](../src/shell/syzygy_option.c) — the Syzygy option delegate.

`engine.h` is a facade: `uci.c` drives one seam (`engine_*`), and `engine.c` forwards
option and net calls to `engine_options.c` and `engine_nnue.c` behind it, so the
dispatch never learns there are three modules there.

## main as the composition root

[`main.c`](../src/shell/main.c) initialises the static tables in dependency order,
then enters the UCI loop:

```c
int main(int argc, char **argv) {
    bitboards_init();
    attacks_init();
    threats_init();  // build InverseRayPassBB, which reads the attack tables
    position_init();

    uci_loop(argc, argv);
    search_shutdown();
    eval_nnue_shutdown();
    return 0;
}
```

`eval_nnue_init()` is deliberately **not** called here. It allocates the eval
arena, and the host's arena source is not registered until `engine_init` runs,
inside `uci_loop` — calling it any earlier hands the arena to the plain-malloc
fallback and then frees it through `page_free` once `engine_init` rewires
`ArenaFree`, corrupting the free. `engine_init` calls it itself, right after the
arena source goes in.

It is the only file permitted to include across every zone, and nothing includes it.
The ordering constraint — and its silent failure mode — is spelled out in
[architecture.md](architecture.md); the short version is that a `Position`
built before `attacks_init` reads zeroed attack tables and generates no piece
moves, which presents as a search bug.

`uci_loop` announces the engine, installs the transport sinks with
`engine_set_output`, and hands the rest of the wiring to `engine_init`. Its own
first act is installing the host's seams — `search_set_arena_source`,
`search_set_time_source` — **before anything that allocates or reads a clock**;
only then does it build the NNUE feature tables and eval arena
(`eval_nnue_init`), hand the engine a real OS-thread worker set
(`worker_pool_install`), build the state chain, bind the tablebase seams,
register the option table, clear the search state, point the search at that
table, size the transposition table, establish the start position, resolve the
root directory from `argv[0]`, and load the net. Getting the seam order wrong is
the exact class of bug `worker_pool_install` and `eval_nnue_init`'s ordering
comment call out: a block obtained from one allocator and released through
another. See [architecture.md](architecture.md) and
[platform.md](platform.md) for what each seam supplies.

Establishing a position before any command matters more than it looks: a `go` or
`d` arriving before any `position` command must operate on the start position, not
on a zeroed `Position` whose `king_square` would `lsb` an empty bitboard — which is
undefined behaviour, not a diagnosable error. See
[engine-board.md](engine-board.md).

### The net and the root directory

The shell owns the net because it owns the `EvalFile` option; the engine zone
allocates the arenas at startup and never touches the filesystem.
[`engine_nnue.c`](../src/shell/engine_nnue.c) keeps two strings for this: the file it
last tried to load, and the directory the binary was launched from, derived from
`argv[0]`. **That root must carry its trailing separator**, because `network_load`'s
concatenation inserts none.

`engine_nnue_report()` prints `eval_nnue_status()` through `info string` before every
`go`, `perft` and `eval`, **followed by one `Network replica N:` line per replica**,
which upstream emits right after the same summary. The count and the shape are
upstream's; the STATUS deliberately is not. Upstream maps the net system-wide and
answers `Shared memory.`, while mcfish holds its copies, one per NUMA node
([multithreading.md](multithreading.md)), in ordinary process memory and answers
`Local memory.` — one of upstream's own four strings, and the true one here.
Matching the byte would assert something false about the allocation. `engine_nnue_verify()` **terminates** the
process
right after when no usable net is loaded — upstream's five error lines verbatim, from
the same three sites (nnue/network.cpp:165-187). Those five lines go through the same
`info`-prefixing sink as every option-message callback (installed by
`engine_nnue_set_info`, wired from `engine_set_output`), landing on stdout, not raw
stderr. Refusing to run is the honest answer: a placeholder eval that plays legal
moves reads as a strength regression, not as a missing file. See
[engine-eval.md](engine-eval.md).

## The output sink

The engine zone never calls `printf`. `search_go` and `perft` emit through a
function pointer the shell installs — `uci_output_emit_line`, which writes the line
and a newline through the one funnel and tees it to the log:

```c
// src/shell/uci_output.c
void uci_output_emit_line(const char *line) {
    uci_output_write(line);
    uci_output_write("\n");
}
```

Three reasons this indirection is worth its cost:

- **It is what makes the zone rule hold.** `engine/` links without `shell/` because
  it never names a shell symbol. `./build.sh zone-check` and `./build.sh test` both
  link the engine sources with no shell object and would fail instantly on a direct
  `printf` of an `info` line.
- **A gate can capture search output in-process.** Any future harness that wants to
  read `info` lines installs its own sink instead of spawning a subprocess and
  parsing pipes.
- **The stream choice lives in one place.** `info` lines go to stdout because a GUI
  reads stdout; the bench banners go to stderr because upstream puts them there.
  Deciding that per call site is how an engine ends up with half its handshake on
  the wrong stream.

The sink defaults to `nullptr` and `emit_line` checks before calling, so an engine
zone used without a shell is silent rather than crashing. Note the flip side: a
harness that forgets to install a sink sees a search that runs and prints nothing,
which reads as a hang rather than as a wiring mistake.

`fflush` after every line is not optional. stdout to a pipe is block-buffered, and a
GUI waiting on `uciok` or `bestmove` would wait for a full buffer.

[`uci_output.c`](../src/shell/uci_output.c) is the only module in the tree that
writes to a stream. `uci_output_emit_line` (the search/status sink) and
`uci_output_emit_info` (the option-message sink) both funnel through
`uci_output_write`, which is also where the `Debug Log File` tee lives — so there is
one point at which every outgoing byte can be copied to the session log. `uci.c`
installs those two sinks on the session with `engine_set_output`.

## The command loop

`uci_loop` has two modes:

- **Argv mode.** With any argument, the words are joined into one line, executed,
  and the process exits without reading stdin. `./build/mcfish bench 8` and
  `./build/mcfish "go depth 5"` both work, which is what
  [`../build.sh`](../build.sh) relies on for the `bench` and `signature` steps.
- **Interactive mode.** `getline` reads a whole line however long, until `quit` or
  EOF — upstream's unbounded `std::getline` (uci.cpp:104), so a `position ... moves`
  line past any fixed bound is not split across reads and run as fragments.

`execute` skips leading whitespace, splits the first word off as the command, and
dispatches. Every handler gets the remainder of the line as a mutable buffer, which
is why `strtok` is usable at all.

### Every command handled

| Command | Behaviour |
| --- | --- |
| `uci` | Print `id name`, `id author`, the option lines, then `uciok`. |
| `isready` | Print `readyok`. |
| `ucinewgame` | Re-map the tablebases, then clear the transposition table and the history block, unless no search ran since they were last cleared. It does **not** touch the position: upstream's `Engine::search_clear` clears search state only, so a GUI that sends `ucinewgame` between `position` and `go` keeps the board it set. |
| `position` | `startpos` or `fen <fields>`, then any remaining tokens as moves. Anything else — including a bare `position` — returns without touching the board. |
| `go` | Emit the processor/thread `info string` lines and the net-status line, parse limits, hand the search to worker 0's thread, and return; the search emits its own `info` and `bestmove` lines through the sink. A perft is chosen after the whole line is parsed and on the VALUE of `perft`, so `go perft 0` is an ordinary search. |
| `setoption` | `setoption name <NAME> [value <VALUE>]`; see the table below. |
| `stop` | Raise the stop flag and return; the search thread ends and emits its `bestmove`. |
| `quit` | End the search (stop it if unbounded, else wait it out), leave the loop; `uci_loop` frees the table. |
| `flip` | Mirror the position color-flipped, via `engine_flip`. |
| `d` | Print the ASCII board, the FEN, and the Zobrist key via `pos_pretty`, then the `Tablebases WDL:`/`DTZ:` lines when the position is small enough and has no castling rights. The key printed is the **rule50-adjusted** one (`pos_adjust_key50_of`), which is what upstream's `Position::key()` returns; below a halfmove clock of 14 the adjustment is the identity, which is why every bench position and every golden case saw the raw key agree. See [tablebases.md](tablebases.md). |
| `bench` | `bench <tt> <threads> <limit> <fen file> <limit type>`, each field defaulting when the line runs dry. The limit type is upstream's own set — `depth`, `nodes`, `movetime`, `perft`, `eval` — and becomes the command run per position, so `perft` and `eval` are not searches at all. |
| `speedtest [threads] [ttSize] [seconds]` | Replay five real games — 258 positions, [`../src/shell/speedtest_positions.c`](../src/shell/speedtest_positions.c) — at a per-ply movetime scaled so the whole run lasts the requested time (default: the host's core count, 128 MiB per thread, 150 s), then report throughput. Not `bench`: that one fixes a **depth** and its node total is the anchor; this one fixes a **time** and reports nodes per second, which no golden can pin. The REPORT goes to **stderr**, and the search is silenced for the duration; the clamp notices and the option messages go to stdout, as upstream leaves them. Gated for shape by `./build.sh speedtest-check`. **Each of the three arguments is clamped to the range the thing it feeds accepts, and the clamp is reported**: `desiredTimeS * 1000` and `TT_SIZE_PER_THREAD * threads` are both `int` multiplications on a number a user typed, and both overflowed — the first making the scale factor negative so every `go movetime` got a negative argument, the second emitting `setoption name Hash value -84901888`, which the option table refused while the run measured whatever `Hash` was already set. The `User invocation` echo still shows what was typed; `Filled invocation` shows what ran. |
| `eval` | Print the evaluation trace via `evaluate_trace`. |
| `compiler` | Print the clang or gcc version and `__STDC_VERSION__` the binary was built with. |
| `ponderhit` | Clear the ponder flag, so a `go ponder` search begins enforcing its time limits. |
| `export_net [file]` | Print `No embedded network to export` and write nothing. Upstream writes out the net embedded in its binary (`5266764b1`), whatever net is loaded; this port embeds none, so it answers as upstream's `NNUE_EMBEDDING_OFF` build does. One token of argument is read, as upstream reads it, and ignored. |
| `help`, `--help`, `license`, `--license` | Print upstream's blurb, byte for byte — including its blank first and last lines, and its own name. The text is a citation of the project this is a clone of and points at that project's README; the identity line `uci_loop` prints is the one place the port names itself. |
| a blank line, or one whose first word starts with `#` | Nothing at all — not even the drain. Upstream hangs every arm off `!token.empty() && token[0] != '#'`, so a commented script can be piped at the engine; the shell returns before `engine_end_search`, so a comment between two `go` lines cannot end a search either. |
| anything else | Print `Unknown command: '<line>'. Type help for more information.`, quoting the **whole line** as typed — indent included — not the first word. |

The `help` that last row names is a command that answers, which it was not until
`tools/cases/shell.uci` went in: the message advertised a handler that did not exist,
so typing `help` printed the unknown-command message about itself.

`go` runs the search **off the UCI thread**. `go_line` hands the search to worker 0's
OS thread through `search_go_start` and returns, so the loop keeps reading stdin
while the search runs. That is what lets the four during-search commands — `stop`,
`quit`, `isready`, `ponderhit` — be seen and answered mid-search; `stop` raises the
pool's shared stop flag (the cross-thread protocol described in
[platform.md](platform.md)) and the search thread ends and emits its
`bestmove`. So `go infinite` now has an interruption path and terminates on `stop`.

Every **other** command drains the running search first (`engine_end_search` at the
top of `execute`, before the dispatch). A command either mutates state the search reads
(`position`, `setoption`, `ucinewgame`) or prints output that must land after the
search's lines (`d`, `eval`, the net banner `go` itself prints), so it waits the
search out rather than racing it — which also keeps a batch of back-to-back `go`
lines each running to completion, in order. Only the four during-search commands skip
that drain.

`setoption` goes one step further and STOPS the search, bounded or not, before the
drain, as upstream's `apply_idle` does: an option a non-conforming
GUI pushes mid-search applies now, and never changes under a search still reading
it. A script that wants a bounded search to finish before an option changes sends
something that waits it out first -- `ucinewgame` does, which is what
`tools/cases/netswap.uci` sends.

`quit` (and the EOF that substitutes it when a GUI vanishes) must not hang, so it does
not blindly wait: an **unbounded** search — `go infinite`, or a `go ponder` still
pondering — is *stopped*, while a bounded one (`go depth N`, `go movetime T`, …) is
*waited out* so its output stays complete and deterministic. `search_running_unbounded`
draws that line. The bench and the tests reach the search through the synchronous
`search_go`, which is `search_go_start` immediately followed by `search_wait`.

`ucinewgame` reaches `search_new_game`, which clears the history block; a `go` never
does. A search that starts from a blank history searches a different tree than
upstream's. See [engine-search.md](engine-search.md).

### position

`engine_set_position` (and `engine_set_startpos`) is the single entry point for
establishing a position, and every path in `uci.c`'s `cmd_position` goes through it.
It calls `state_list_reset` before parsing, which returns the chain to its single
root and is what keeps it from accumulating across games.

The chain is an unbounded `StateList`, and deliberately so: `pos_undo_move` and the
repetition scan both follow `StateInfo::previous`, so a state allocated on a
handler's stack would leave the chain pointing into a dead frame the moment the
handler returned. See [engine-board.md](engine-board.md). Each record is its
own allocation that never moves once handed out, and the list has no bound —
upstream's chain is a deque (engine.cpp:210), so a long analysis line of coordinate
moves does not run into a cap.

**`cmd_position` reads the line the way upstream reads it: token by token, with one
branch per shape and no keyword search.** `startpos` sets the start position and then
consumes exactly ONE more token *whatever it is* — the `moves` keyword if there is
one — and everything after that is a move. `fen` accumulates words until it meets
`moves`. Anything else, including no argument at all, returns without touching the
board. Two shapes follow from the first rule and are not obvious:

- `position startpos fen <FEN>` is an **error**, not a position: `fen` is eaten as
  the keyword and the FEN's own words are read as moves, so it terminates on
  `Illegal move: <first field>`.
- `position moves e2e4` is ignored entirely, because `moves` matches neither branch.

The FEN branch reassembles the fields into one buffer, stopping at `moves` or end of
line, and bounded by the buffer size. **A separator follows every field, including
the last**, which is upstream's `fen += token + " "` and is load-bearing rather than
cosmetic: `pos_set_reason` reads the buffer as a character stream, so a record cut
short after the side-to-move field ends in whitespace there and is accepted, where
the same text without the trailing separator fails "Expected whitespace after side to
move". The two parsers must be handed the same bytes to be comparable at all. See
[engine-board.md](engine-board.md).

`engine_set_position` returns
the parse reason on a malformed record, and `cmd_position` **terminates** on it
(`terminate_on_critical_error`) rather than answering for some other board — the
`errors` golden case in [`../tools/cases/errors.uci`](../tools/cases/errors.uci) pins
what a malformed FEN produces.

Moves are applied one at a time by `engine_play_move`, which parses each token with
`move_from_uci` against the current position's legal moves and writes the move's NNUE
deltas into the position's scratch slots. An illegal move or an exhausted chain is a
**failed command** — `cmd_position` terminates on it, quoting the move, not a silent
truncation of the game.

### go

Before parsing limits, `go_line` calls `engine_report_threads()`, emitting
`Available processors: <topology>` (from `worker_pool_numa_config_string`) and
`Using N thread(s)`, the latter optionally suffixed ` with NUMA node thread
binding: <split>` when `worker_pool_thread_binding_string` reports binding in
effect. `engine_report_net()` follows later, after the parse. **`go perft N` gets
the first two as well**: upstream prints them on the `go` line, before it looks at
an argument and before it chooses between a search and a perft, so the choice
cannot affect them.

`go_line` takes an `announce` flag for that first call, and **bench passes false**.
Upstream's bench does not go through its command loop at all — it parses the limits
itself and calls `perft`/`engine.go` directly — so a bench position emits neither
line. `CommandRunner.go` is the entry point that reproduces that split.

Limits parsed — **upstream's whole grammar, with nothing left out**: `searchmoves`,
`wtime`, `btime`, `winc`, `binc`, `movestogo`, `depth`, `nodes`, `movetime`, `mate`,
`perft`, `infinite`, `ponder`. How they become a deadline is in
[engine-search.md](engine-search.md). `searchmoves` consumes the rest of the
line and is matched first for that reason; each token is lower-cased and resolved
against the position the `go` is about, and anything `move_from_uci` cannot resolve
is dropped, which is why no legality filter is needed downstream.

**There is no default depth.** Upstream's limit fields are plain integers and every
test of them is a truthiness check, so an absent limit and a zero limit are the same
thing and neither bounds the depth loop: a bare `go`, `go nodes 0`, `go depth 0` and
`go movetime 0` all run until `stop`. mcfish capped these at depth 8 — defensible
only while `go` ran on the UCI thread, where nothing could interrupt an unbounded
search, and a divergence from the moment the search moved onto worker 0.
`search_running_unbounded` covers the no-limit case for exactly that reason, or
`quit` would wait forever on a search that never ends.

**Each argument parses at the width of the field it goes into**, through
`go_value_int` and `go_value_u64`. `is >> field` fails when the text does not fit the
FIELD's type and upstream turns that failbit into a critical error on the next line,
so the width is observable from a GUI: `int` for `depth`/`perft`, and for
`mate`/`movestogo` a width check followed by a BOUND (below),
`TimePoint` (int64) for the five clocks — `movetime` and the four game clocks — `u64` for `nodes` — read the way a C++
stream reads one, where a leading minus is accepted and the magnitude wraps, so `go
nodes -1` is a budget of `UINT64_MAX`. `go depth 3000000000` is `Invalid argument for
'depth'` and terminates; `go nodes 18446744073709551615` searches.

**`movestogo` and `mate` are bounded where they enter too**, by the same shape as the
clocks and for the same reason: both are read into an `int` and both reach arithmetic
with no room for that type's extremes. `2 * limits_mate` is a signed overflow at
`INT_MAX` and, worse, wraps to `-2` so the stop condition can never hold — `go mate
2147483647` ran past a mate it already had, to depth 245, where `go mate 1` stops at
depth 1. `movestogo` needs a clock to reach: timeman widens it to `int64_t`, so
upstream's `mtg - 1` is safe here and only the product with an increment at the 1e12
bound overflows. The bounds are each field's own domain — `movestogo` counts moves, so
a negative is not a shorter time control and `0` is what timeman already reads as
absent; `mate` is halved because the condition doubles it. Outside the bound is
reported on an `info string`, never silently taken.

**A clock is bounded where it enters**, after that width check and without moving
it. The width is the accept/reject boundary a GUI can observe, so it stays what
upstream's failbit defines; the VALUE is then clamped to `[0, 1e12]` ms — about 31
years — and a clamp is reported, never silently taken. Without it `go wtime
4000000000000000000 winc 4000000000000000000 btime 1000` is signed overflow inside
`timeman`, which is not a defect in that arithmetic: it is asked to hold a number
the protocol never had a right to send, and the parser is the only place that knows
the number came from outside. The divergence is a clock between 1e12 ms and the
overflow threshold, where upstream is still defined — a time control no game has.

The valueless keywords (`infinite`, `ponder`) are matched **first** and `continue`
without reading a lookahead token, so they do not swallow the keyword that follows
them (`go infinite depth 2` honours the depth). Every other keyword reads its single
argument only once matched, upstream's shape (uci.cpp:192-225).

`go perft N` runs `engine_perft` with `root = true` and prints the per-move split
through
the sink, then a `Nodes searched:` total on stdout. That total is what
`./build.sh perft` greps.

**The perft is a dispatch, not a keyword arm.** Upstream parses every argument first
and only then tests `if (limits.perft)`, so a ZERO is not a perft at all but an
ordinary search with no limit, and a bad argument later on the line is still an
error: `go perft 2 depth zzz` terminates. Running the divide from inside the argument
loop, on the keyword's mere presence, made `go perft 0` print a depth-zero divide of
every root move — the same shape a GUI generates when a configured perft depth sits
at its default.

## The option table

There is one, [`ucioption.c`](../src/shell/ucioption.c): typed options with kind,
default, bounds, current value and an on-change callback.
[`engine_options.c`](../src/shell/engine_options.c)'s `engine_options_register` fills
it with upstream's full set, `uci.c`'s `cmd_uci` renders it via
`engine_render_options`, and `cmd_setoption` hands the whole command body to
`engine_setoption`.

**Registration order is the wire order.** A GUI parses the `uci` handshake in
emission order and [`../tools/handshake.golden`](../tools/handshake.golden) diffs
it byte for byte against the oracle, so `options_add` appends and `options_render`
walks the same sequence — never a sort, never a hash order. The order is upstream's
own registration order in `engine.cpp`; do not regroup related options. Storage is
fixed: no allocation, bounded names and values, and an add past `OPTION_MAX` is
dropped rather than silently overwriting.

### What each option actually does

The advertised spec — type, default, bounds — matches upstream for all nineteen.
What differs is whether anything reads the value.

| Option | Reaches | Notes |
| --- | --- | --- |
| `Debug Log File` | `uci_output_start_logger` | Tees the session to a file, input lines prefixed `>> ` and output `<< `, as upstream's `Tie` streambuf does. Exits when the path cannot be opened. |
| `NumaPolicy` | the thread pool | **Live.** Chooses the NUMA topology the worker set binds under. See below. |
| `Threads` | the thread pool | **Live.** Rebuilds the worker set. See below. |
| `Hash` | `tt_resize` | A table the host cannot allocate ends the process, from `setoption` (`on_hash`) as at startup (`engine_init`): one line on stderr and exit 1, as upstream's `TranspositionTable::resize` does. `tt_resize` frees the old table first and leaves the one-cluster fallback installed, so an engine that went on would answer UCI with every probe colliding in a single cluster. `tools/cases/hashfail.uci` holds the `setoption` half. |
| `Clear Hash` | `search_new_game` | What `ucinewgame` runs, as upstream's button does. It clears nothing when no search ran since the last clear, and `Threads` and `Hash` then do nothing at the value they already have. |
| `Ponder` | the time manager | Read through the option seam by `search_tm_init`. |
| `MultiPV` | the search | `search_id_state_init` and `search_emit_pv`. |
| `Skill Level` | the search | `search_skill_level`; below 20 it enables the handicapped move pick. |
| `Move Overhead` | the time manager | |
| `nodestime` | the time manager | Converts the clock to a node budget, which makes a clocked search reproducible. |
| `UCI_Chess960` | `pos_set` | Selects the Chess960 castling parse and move rendering. |
| `UCI_LimitStrength` / `UCI_Elo` | the search | Together they override `Skill Level` through upstream's Elo→level polynomial. |
| `UCI_ShowWDL` | the info line | Adds the `wdl` triple. |
| `SyzygyPath`, `SyzygyProbeDepth`, `Syzygy50MoveRule`, `SyzygyProbeLimit` | the prober and the root ranker | Live. `SyzygyPath` loads the tables; the other three reach the search through `option_source.h`. |
| `EvalFile` | `eval_nnue_load` | Re-loads the net and reports the outcome. |

**`Threads` is live.** The maximum advertised is upstream's
`max(1024, 4 * hardware_concurrency)` because a narrower one is a different
handshake, and the handshake is what a GUI configures against. The callback
rebuilds the worker set rather than resizing it — a thread must be created on the
NUMA node it will run on — and clears the transposition table with it, so the next
search starts from a new game, as after upstream's `Engine::resize_threads`.
`NumaPolicy` chooses the topology that rebuild binds under, and re-applies the
current thread count so the change takes effect at once.
Golden: upstream `thread.cpp`, `numa.h`.

Both callbacks report through the same two strings `go` itself prints (see
*go* above): `worker_pool_numa_config_string()` renders `Available processors:
<topology>`, and `worker_pool_thread_binding_string()` renders the conditional
` with NUMA node thread binding: <split>` suffix on `Using N thread(s)`
(`thread_allocation_string` in `engine_options.c`). An invalid `NumaPolicy`
value is refused with `NumaPolicy: invalid value '<v>', keeping previous config.`,
and the session goes on: the topology and the policy accepted last stay installed
in `worker_pool.c`, and a later `Threads` binds by them. This is a deliberate
divergence. Upstream read the refused value back from the option and bound the
threads by it, and since `bdd7e18ed` it ends the process with a critical error.
`tools/cases/numarefused.uci` holds this tree's answer.

**The four Syzygy options are live.** `syzygy_option_install` binds the
`TbMaxCardinality` / `TbProbeFen` / `TbProbeWdlPos` seams in
[`../src/engine/search/tb_source.h`](../src/engine/search/tb_source.h) and the three
option readers in `option_source.h`, and it runs before the options are registered,
so a value set here reaches a prober that is already bound.

What still gates the whole path is the PATH: with no `SyzygyPath` the cardinality
stays 0, the root ranker never probes and the in-search Step 7 never fires. That is
the state `bench` runs in, which is why the anchor is blind to this block. See
[tablebases.md](tablebases.md).

### The seam the search reads options through

The search zone never includes a shell header. It reads options through the
function pointers in
[`../src/engine/search/option_source.h`](../src/engine/search/option_source.h),
and `uci_loop` installs the table behind them with `search_set_option_source`.

Without that install the search answers itself from
`facade_option_int` in [`../src/engine/search/search.c`](../src/engine/search/search.c),
which returns upstream's defaults so that a caller with no table — the bench
harness, the unit tests — still searches the right tree. **That fallback is not
neutral and must not be treated as one**: the zone's own default answers 0 to
everything, which reads as MultiPV 0 and Skill Level 0. A partial install is a
wrong search, not an absent one.

`install_seams` runs before every `go`, so the installed source is held separately
and re-applied there. Assigning `OptionIntByName` directly from the shell would be
overwritten on the first search, and every `setoption` a GUI sent would silently
stop taking effect.

### On-change callbacks

`on_hash`, `on_clear_hash`, `on_threads`, `on_numa_policy`, `on_syzygy`,
`on_debug_log_file` and `on_eval_file` (all in `engine_options.c`) are the seams through
which a subsystem becomes reachable from a `setoption`. Each returns bare text or
`nullptr`; the transport adds the `info string ` prefix, one line per line, as
upstream's `print_info_string` does. `on_debug_log_file` reaches back into `uci.c`'s
transport through `uci_output_start_logger`, because the log tees the stream the transport
owns.

**A callback whose subsystem is unported must say so.** Advertising a control that
does nothing, in silence, is the one outcome worse than not advertising it: a GUI
cannot tell a no-op from a working feature. The live callbacks answer for the
opposite reason — their subsystems work, so each reports what it did. `SyzygyPath`
reports the tables it found, `Threads` the worker set it rebuilt, and `NumaPolicy`
the topology it bound under, each of which is upstream's own line.

The live `uci.c` advertises and
handles all four Syzygy options today by delegating to
[`syzygy_option.c`](../src/shell/syzygy_option.c), which holds the values and binds
the engine's `tb_source.h` and `option_source.h` seams. They are registered in the
option table [`ucioption.c`](../src/shell/ucioption.c) owns and emitted **before**
`EvalFile`, which is upstream's order (`Stockfish/src/engine.cpp:125-138`) and what
`tools/handshake.golden` pins.

## bench and the signature

[`benchmark.c`](../src/shell/benchmark.c) runs a **fixed** set of upstream
Stockfish's bench positions, kept verbatim, at a fixed depth, and returns the node
total. The transposition table, the history block and the per-game manager scalars
are cleared **once**, by a single `ucinewgame` before the first position, and then
CARRY across every position in the run — clearing per position would be a
different search and a different number. Golden: `Stockfish/src/benchmark.cpp:435`
(the single `ucinewgame` in `setup_bench`, which opens at `:395`) and
`Stockfish/src/uci.cpp:248` (`UCIEngine::bench`).

That single clear is still what makes the total a property of the engine rather
than of the run: it is the same script every time, so the same TT/history state
enters position 1 on every run, and the anchor moves only when a search change
would move it — never because of run-to-run carry-over noise.

Output goes to **stderr**: the per-position banner, and the summary block with
`Total time (ms)`, `Nodes searched`, and `Nodes/second`. That matches upstream's
stream choice, and it is why `do_signature` in [`../build.sh`](../build.sh) reads
stderr and discards stdout.

The node total is the repo's anchor. `./build.sh signature` compares it against
[`../tools/signature.golden`](../tools/signature.golden); every change to move
generation, ordering, pruning, or evaluation moves it. **Read the expected value
from that file, never from memory and never from a doc** — which is why no number
for it appears anywhere in this documentation set, and why `./build.sh docs-lint`
fails a page that quotes it.

That anchor is **mcfish's current count, not the target.** The target is
upstream's own `Bench:` for the SHA pinned in
[`../tools/upstream/UPSTREAM_BASE`](../tools/upstream/UPSTREAM_BASE), and the
whole port exists to reach it. The anchor's job is narrower: stop a refactor
changing behaviour silently today. The gate, the trap in regenerating it, and the
distinction are in [tooling-ci.md](tooling-ci.md).

The bench position set is kept **verbatim** from upstream because it is the position
set the eventual differential comparison runs on. The ported
[`bench_positions.c`](../src/shell/bench_positions.c) holds the same script as pure
data with no search, no stdio and no dependency, and its invariant is that table
identity: changing an entry is a behaviour change that cannot be compared against
upstream afterwards.

`BenchDefaults` and `BenchDefaultsCount` are exported from `bench_positions.h` so other
harnesses can walk the same script. `benchmark.c` drives the run **through the engine's
own UCI surface** (`CommandRunner.execute`), handing every script line to the same dispatcher a
GUI's input reaches, so the signature measures the shipped command path rather than a
private one that could drift from it.

## The gates

The shell is the only zone with an observable surface, so most of what holds it
compares BYTES. Seven are this page's own: three are differentials against the
oracle or against a committed transcript, two hold the corpus those differentials
read, and two — `speedtest-check` and `async-check` — assert invariants over
output no golden can pin.

| step | what it proves here | owned by |
|---|---|---|
| `golden` | the observable UCI surface, byte for byte after normalization | this page |
| `upstream-transcript` | the same surface against the ORACLE, which `golden` structurally cannot do | this page |
| `golden-audit` | each committed golden is upstream's bytes rather than a photograph of mcfish | this page |
| `golden-coverage` | every `tools/*.golden` has a reader, and every case has a golden | this page |
| `fixture-coverage` | the input domain is written down: each property the engine branches on has a fixture that still presents it | this page |
| `speedtest-check` | the `speedtest` command, whose every number is a property of the machine | this page |
| `async-check` | the interrupted-search path, which no byte-golden can hold | this page |
| `signature` | that the command loop still drives the same search — `benchmark.c` goes through `CommandRunner.execute`, so the anchor measures the shipped dispatcher | [engine-search.md](engine-search.md) |
| `tb` | the `d` command's tablebase lines, and the four Syzygy options | [tablebases.md](tablebases.md) |

### The golden-diff harness

`do_golden` runs each script in `tools/cases/` through the binary, merges stdout
and stderr, pipes the result through `normalize()`, and diffs against
`tools/<name>.golden`.

The cases in `tools/cases/` cover the board dump, the handshake, malformed
input and FEN boundaries, the position parser, the `go` grammar and its argument
widths, the eval trace, perft output, search transcripts, Chess960, `compiler`,
net swap, hash failure, a refused `NumaPolicy`, `ucinewgame` and the rule50 key. `golden-coverage` holds
the set in both directions.

#### normalize(), and what it costs

It lives in [`../tools/lib/normalize.sh`](../tools/lib/normalize.sh) — one
definition, sourced by `build.sh` for `golden`/`golden-update` and by
`upstream_golden_audit.sh` for the oracle run. Both must see the same filter or
the two gates stop meaning the same thing, and a second copy would drift exactly
when it matters: when a gap closes and its line must stop being dropped.

```bash
sed -E 's/ nps [0-9]+//; s/ time [0-9]+//;
        s/^Total time \(ms\) *: [0-9]+$/Total time (ms) : <elided>/;
        s/^Nodes\/second *: [0-9]+$/Nodes\/second    : <elided>/'
```

That is the first of eight stages, and ten substitutions in all. These four are
wall-clock derived; the rest replace what the MACHINE or the TOOLCHAIN decides —
the identity banner, the two `compiler` identity lines, the processor list, the
NUMA binding suffix — plus one declared GAP, the `Network replica N` backing
word, which `do_golden` expires by asserting the raw line still says
`Local memory.`. A golden must pin **behaviour**, not the speed or the make of
the machine that produced it; read the whole file as the list of what no golden
guards.

**`nodes` is deliberately not normalized.** The node count is a deterministic
function of the search, so it is exactly the field a golden should hold — eliding
it would leave the search transcripts asserting little more than that the engine
printed some lines.

Keep the list minimal, and read it as a list of things no golden guards. Every
field added here is a field that can drift forever without a gate noticing.

### `./build.sh upstream-transcript`

Drives both engines over [`../tools/cases/transcript/`](../tools/cases/transcript)
and diffs the whole output. It holds the UCI surface against the golden, which
`golden` structurally cannot do — that gate pins what mcfish printed last time, so
both sides move together when a golden is re-derived.

Machine-dependent fields are elided and nothing else; accepted divergences carry an
argued reason in
[`../tools/transcript_known.txt`](../tools/transcript_known.txt). **LOCAL** — it
needs the oracle build.

Upstream's `Network replica N: Shared memory.` is rewritten to mcfish's
`Local memory.`, on the oracle's side alone. An accepted divergence drops its line
from the diff, so it would also pass a replica only one engine printed. The case
`numa_replicas.uci` asks for the lines over one to three nodes.

A case holds stdin open for five seconds unless it declares `# hold <seconds>`,
which both engines read as a comment: the root `currmove` line only prints past ten
million nodes, so the case that reaches it needs about a minute and everything
shorter would compare two truncated searches. A case that declares a hold must reach
`bestmove` inside it, or the run is a rig fault rather than a diff.

### `./build.sh golden-audit`

[`../tools/upstream_golden_audit.sh`](../tools/upstream_golden_audit.sh) drives every
`tools/cases/*.uci` script through a **pristine** upstream build and diffs the result
against the committed golden, so each golden is held to being upstream's bytes rather
than a photograph of mcfish.

`golden-update` drives MCFISH, so every resync silently converts oracle-derived
goldens back into self-photographs — which is what happened to six of the eight
during the c5aef2bf1 sync. `--write` re-derives from the oracle instead, and is what
to reach for in place of `golden-update`. A case whose first line starts with
`# not upstream's: ` is reported and left alone: `numarefused` is the only one.
**LOCAL** — it needs the oracle build. See
[`../tools/GOLDEN_PROVENANCE.md`](../tools/GOLDEN_PROVENANCE.md).

### `./build.sh golden-coverage`

Globs `tools/*.golden` from the **tree** and holds each to a reader: a
`tools/cases/<name>.uci` the `golden` gate diffs it against, or an owner row naming
the file that reads it and arguing why no case can. **A golden nobody diffs is a
file, not a check.** `lane-coverage` holds every step to a lane; nothing held the
other half of the battery, and the failure is silent by construction — the gate that
stopped reading a golden is not the gate that goes red.

It asks both directions: an unclaimed golden, and a case with no golden (checkable
without a binary, where `golden` catches it only after a build). The universe is
**globbed, never listed** — a second list would rot exactly as this exists to catch.

Owner rows expire three ways: the golden gone, a case appearing that covers it, or an
owner that does not NAME it. "Gone" means gone **and not gitignored** — a LOCAL
golden like `instr_budget.golden` is absent from every fresh checkout by design, and
reading that as retired split the gate by machine (green where the file happened to
sit, red in CI). An absent golden still owes the same witness, so retiring one means
deleting the row, the file and its ignore. In `parity`.

### `./build.sh fixture-coverage`

[`../tools/fixture_coverage.sh`](../tools/fixture_coverage.sh) holds
[`../tools/fixture_properties.tsv`](../tools/fixture_properties.tsv) to the tree, so
that the input domain is written down. Each row names a property the engine branches
on, the file that branches, the fixture that presents it and a **witness** regex that
must still match — so a fixture which stops presenting its property reddens. Fires in
BOTH directions: a property with no fixture, and a `cases/*.uci` no row claims. In
`parity`.

**Limit**: it cannot prove the branch is exercised — that needs coverage data this
tree does not collect.

### `./build.sh speedtest-check`

Drives `speedtest 1 8 1` and reads the report back. Every NUMBER in that report is a
property of the machine and so can never be a golden; what is assertable is asserted:
that the run reaches the last position, that all sixteen report fields are present,
that both invocation echoes come back, and that the node count is positive.

The expected position count is read from
[`../src/shell/speedtest_positions.c`](../src/shell/speedtest_positions.c), not
written here, so a game dropped from the table fails this gate instead of quietly
shortening the run — nothing else in the tree reads that table.

### `./build.sh async-check`

The only instrument that reaches the interrupted-search path. A `stop` inside a
running search ends it wherever the clock got to — the final info line's node count
moved 443388 → 460932 between two runs of one binary — so no byte-golden can hold it.
**LOCAL**, ~40s.

It drives a real interrupted search and asserts sixteen invariants. Five are the shapes a
GUI sends: a stopped search returns exactly one **legal** bestmove and leaves an
engine that still answers `isready`; a `stop` with no search running answers nothing;
`quit` mid-search exits; and the same `stop` and `quit` again in the ZERO-WAIT shape —
piped in the same buffer as the `go` they interrupt, so the command is readable before
the search has begun, which is what every harness actually sends and what the first
three cannot reach because they sleep first.

Three more the first five structurally cannot see, because all five interrupt with
`stop` or `quit`, the commands dispatched BEFORE the end-search call: that a
`setoption` arriving during `go infinite` does not WEDGE, and that one arriving
during a BOUNDED search stops it too, inside a deadline a 200M-node budget cannot
meet when it is waited out, and that a `ucinewgame` arriving during one does NOT
stop it, asserted on the node count. The wedge was upstream's own defect until its
`apply_idle` -- its `setoption` waited for a search only the UCI thread can stop,
and that thread was inside `setoption` -- and stopping the search is upstream's
fix and this tree's, for that command only: every other command still waits a
bounded search out, which the `ucinewgame` invariant holds.

The last three are the remaining HANG shapes from the upstream defect register, each
closed in this tree's code and reached by no gate until they were added: an
`export_net` arriving during a live search (upstream rebuilt the network replicas
under its own workers for it until `5266764b1`), a `go movetime 0` — which is an UNBOUNDED search here, because
zero means absent everywhere below the parse — being stoppable, and a CRITICAL ERROR
raised mid-search exiting rather than hanging on a join, with `SyzygyPath` set so the
workers may be inside a probe. None of the three changes an answer; each one stops
there being an answer, which is why the deadline is the whole assertion.

Three more hold the WAIT a pondering or infinite search owes the GUI: on a stalemate
under `go infinite` and under `go ponder`, and on a forced mate whose depth loop
reaches its cap in milliseconds, the bestmove must not come before `stop` or
`ponderhit`. An `isready` sent in between is answered at once, so the order of its
`readyok` and the bestmove is the whole assertion. The last is upstream's own: a `stop`
piped with its `go` at MultiPV 218, so the first iteration is still running when it
lands, must leave no info line with an empty `pv`. Upstream's suite added the
stalemate pair and the `pv` case with their fixes (`22586d22a`); the forced mate is
this tree's, and every one of the four was red before this sweep's three fixes.

The sixteenth is upstream's too (`64e2b0cea`): a running `go ponder` ended by `stop`
rather than `ponderhit` answers exactly one legal bestmove. The first invariant stops
`go infinite`, and the `ponderhit` transcript ends a ponder the other way, so nothing
here had stopped one.
