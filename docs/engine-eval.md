# Engine: the evaluation

Everything under [`src/engine/eval/`](../src/engine/eval): the static evaluation the
search calls at every leaf, the NNUE that produces it, and the classical term that
stands in when no net is resident.

Audience: engine contributors. The search's use of it — stand-pat, reverse futility,
null-move pruning — is in [engine-search.md](engine-search.md).

## The shape of this zone

[`evaluate.h`](../src/engine/eval/evaluate.h) states the invariant the whole page
turns on:

> **`evaluate` returns the NNUE score whenever a net is resident.** The classical
> material + piece-square term below it is a fallback for a netless run only.

`evaluate` is one branch on `NetLoaded`. With a net, it runs the forward pass and
scales the result; without one, it returns `evaluate_classical`. Both entry points —
`evaluate` and `evaluate_trace` — are side-relative, centipawn-scaled and free of
side effects, so the search never knows which path ran.

**The classical term is still scaffolding to be deleted, and it is not a second
evaluation to tune.** Do not extend it, do not give it callers NNUE will not
satisfy, and do not add a game-phase term to it. It exists so a build with no `.nnue`
file on disk still plays legal chess and still answers `eval`, which is what keeps
`bench` runnable on a machine that has not downloaded a net.

The NNUE modules and `evaluate.c` are all in [`../build.sh`](../build.sh)'s
`SOURCES` and `ENGINE_SOURCES`, so `./build.sh build`, `test`, `zone-check` and the
gate battery cover them.

| Module | Owns |
| --- | --- |
| [`evaluate.c`](../src/engine/eval/evaluate.c) | the dispatch, the NNUE runtime state, the arena ownership, the scaling, the traces, the classical fallback |
| [`network.c`](../src/engine/eval/nnue/network.c) | the net object, the load path, the verify report, the forward-pass entry |
| [`nnue_parse.c`](../src/engine/eval/nnue/nnue_parse.c) | the `.nnue` parse primitives and the transformer's in-memory byte layout |
| [`nnue_write.c`](../src/engine/eval/nnue/nnue_write.c) | the `.nnue` **write** primitives — the byte sink and the little-endian scalars `export_net` emits through. The mirror of `nnue_parse.c`, and the hazard is the mirroring: a read order and a write order are two statements of one format with nothing in the source relating them, and no gate that reads what the engine CONSUMES can see them diverge. `./build.sh net-roundtrip` is the weld |
| [`nnue_weight_storage.c`](../src/engine/eval/nnue/nnue_weight_storage.c) | the weight buffers and the loaded-net identity |
| [`nnue_hash.c`](../src/engine/eval/nnue/nnue_hash.c) | **two families, and only one is consumed.** The u32 ARCHITECTURE hashes (`nnue_network_hash_value` and friends) are built by `combine_hash` over dimensions and constants; the net reader compares them against the file header and the writer emits them. The MurmurHash2-64A CONTENT hashes are what upstream names a shared-memory segment with, and this tree has no such surface — all three have zero callers. That distinction is load bearing: the content hash's tail was sign-extended, faithfully reproducing an upstream defect that collapses 65536 two-byte inputs to 32896 digests, and it was safe to fix precisely BECAUSE nothing reads it. `test_nnue_hash_tail_bytes` pins the census |
| [`nnue_ft.c`](../src/engine/eval/nnue/nnue_ft.c) | the feature-transformer blob layout and its typed accessors |
| [`nnue_feature.c`](../src/engine/eval/nnue/nnue_feature.c), [`nnue_feature_bb.c`](../src/engine/eval/nnue/nnue_feature_bb.c) | the `K32H3`, `full_threats` and `pp_3wide` index producers |
| [`nnue_accumulator.c`](../src/engine/eval/nnue/nnue_accumulator.c) | the per-ply accumulator stack, the refresh cache, the transform to the first layer's input |
| [`nnue_acc_rowops.c`](../src/engine/eval/nnue/nnue_acc_rowops.c) | the weight-row add/sub SIMD kernels the accumulator's delta, refresh and hybrid paths call, split out because they carry no arena knowledge |
| [`nnue_affine.c`](../src/engine/eval/nnue/nnue_affine.c) | the affine kernel and the two activations |
| [`nnue_inference.c`](../src/engine/eval/nnue/nnue_inference.c) | the per-bucket forward pass |
| [`simd.h`](../src/engine/eval/nnue/simd.h) | the vector vocabulary, in two implementations |
| [`nnue_architecture.h`](../src/engine/eval/nnue/nnue_architecture.h) | the SFNNv20 dimensions |

Upstream's `nnue/` sources are the golden.

## Startup, loading, and the netless run

Three things happen in three different places, and the split is deliberate.

**`eval_nnue_init()` runs from `engine_init` in
[`../src/shell/engine.c`](../src/shell/engine.c)**, not from `main.c` — it is
sequenced immediately after `search_set_arena_source` registers the host's arena
pair, because it allocates the eval arena through that seam and calling it any
earlier would hand the block to the engine's malloc fallback and then free it
through the host's `page_free`, corrupting the free. It builds the feature index
tables and allocates the two arenas. The zero-vs-garbage ordering constraint is
the same as the attack tables': **the feature tables are zero, not garbage, before
the call**, so a missing `nnue_feature_init` is a silent all-zero feature set
rather than a crash. See [architecture.md](architecture.md) and
[shell.md](shell.md) for `engine_init`'s full sequence.

**The net is loaded by the shell**, because the shell owns the `EvalFile` option.
`eval_nnue_load` searches `"<internal>"`, the working directory, then the root
directory the binary was launched from — which must carry its trailing separator,
because the concatenation inserts none. The net is a runtime input, never embedded;
it is downloaded, not committed.

This repository keeps it in `resources/`, beside the Syzygy tables, and every
`./build.sh` step that runs the engine runs it **from** `resources/` — so the file
is found through the second candidate, the working directory. The search order
itself is upstream's and gains no fourth entry for it.

`./build.sh net` names the file this build expects, lists those three directories,
and prints the download command. It deliberately does **not** fetch: the net is not
a build product, and a build step that downloads it makes every clean build a
network dependency.

**A failed load is not fatal at `eval_nnue_load` itself** — it leaves `NetLoaded`
false and returns, rather than exiting on the spot. But `go`, `perft` and `eval`
each call `engine_nnue_verify()` right after reporting the status line, and that
call **does** terminate the process with upstream's five error lines when no
usable net is loaded (`nnue/network.cpp:165-187`; see
[shell.md](shell.md)) — so those three commands are not a divergence from
upstream at all. `bench` is the one live UCI path that does not verify, which
combined with headless callers that link the engine zone with no shell (the unit
tests, `zone-check`) is why `evaluate`'s classical branch is reachable through the
shipped binary at all, and why the status line matters:

```c
const char *eval_nnue_status(void);
```

`uci.c` prints it through `info string` at the three sites upstream prints it —
`go`, `perft` and `eval` — so a user can always tell which evaluation produced a
number. **A silent fallback would
be the worse bug**: a bench run on a machine with no net would look like a
strength regression rather than a missing file.

`eval_nnue_available()` reports which path is live. Nothing in the search calls it —
the search does not need to know — but a harness comparing against upstream must.

## The accumulator bracket

**The accumulator is incremental, and the diffs are not optional bookkeeping.**
Slot `i` of the stack holds the accumulator after `i` plies *and* the diff that
produced it; evaluation walks from the nearest computed slot to the top applying
diffs. When neither perspective needs a refresh the two walks share their common
suffix and read each ply's diff once. A king move invalidates the PSQ features,
which `K32H3` buckets on the own king, but not the threat and pair ones unless it
also crosses the centre file, so a same-half king move is still incremental: it
swaps the PSQ half between the two king squares' refresh-cache entries instead of
rebuilding everything. The remaining king moves, and any ply that moves a
perspective into another of `K32H3`'s three blocks -- 2 while its opponent has a
queen, else 1 while any rook or queen is on the board, else 0 -- fall back to a full
refresh. Each block is its own contiguous run of weight rows, so an index is
relative to its block and the block picks the base. A slot records the blocks the
board had BEFORE its ply, which is what the walk down the stack compares against.

That imposes a contract on every caller that moves a piece:

```c
DirtyPiece   *dp;
DirtyThreats *dts;
eval_acc_push(arena, pos, &dp, &dts);  // records pos's blocks, hands back the slots
pos_do_move(pos, m, &st, gives_check, dp, dts, hist);
...
pos_undo_move(pos, m);
eval_acc_pop(arena);
```

`search_do_move` / `search_undo_move` in
[`../src/engine/search/search_common.h`](../src/engine/search/search_common.h) are
the bracket, and both node bodies — the main move loop in `search_main.c` and the
qsearch loop in `search_qsearch.c` — make every move through them.
`worker_root_setup` in
[`../src/engine/search/search.c`](../src/engine/search/search.c) calls
`eval_acc_reset()` once per `go` per worker, not once per iteration, so the first
evaluation of a search refreshes from the board rather than from the previous
search's diffs.

`perft` is deliberately **not** bracketed. It makes and unmakes moves but never
evaluates, so pushing a slot per node would be pure work; it keeps writing its
deltas into `Position`'s scratch records.

**A missing bracket does not crash. It silently evaluates a different position than
the board holds**, and nothing in the gate battery distinguishes that from a
legitimate node-count change. That is the failure mode to write against when adding
a new call site.

Two details that make the contract cheap to honour:

- **`eval_acc_push` always hands back writable records.** Without a net, or when the
  stack is at its bound, it returns private scratch storage instead — so a call site
  never needs a branch and `pos_do_move`'s out-parameters are never null.
- **The null move is deliberately NOT bracketed.** A null move moves no piece, so
  the child evaluates against the parent's own slot — which is what upstream does.
  Pushing a slot carrying `pos_do_null_move`'s empty delta is *not* equivalent: the
  empty diff is applied rather than skipped, and the resulting accumulator disagrees
  with a full refresh of the same position. That divergence is invisible to perft,
  which never evaluates; it shows up only as evaluations that differ from a
  refresh-per-node control run, which is what
  [`../tests/test_main.c`](../tests/test_main.c)'s `test_nnue_accumulator_paths`
  runs — see [the four update paths](#the-four-update-paths) below.

`NNUE_MAX_STACK_SIZE` bounds the per-ply slots so a push can never run past the
arena — one root slot plus one per ply. The
search's `ply >= MAX_PLY` guard already bounds it; the check exists so a future
caller that loses that guard degrades to a stale evaluation rather than writing
outside the arena.

### The four update paths

`nnue_acc_evaluate` has four ways up to the top slot, and **they all produce the
same numbers**. Which one runs changes only how much work it costs:

| path | when | what it does |
|---|---|---|
| shared walk | neither perspective needs a refresh | one forward pass takes both, reading each ply's diff once |
| split walk | otherwise | one pass per perspective |
| hybrid | the newest refresh point is a king move that stayed on its half, or a `K32H3` block change | swaps the PSQ half between the two refresh-cache entries, old and new king square and block, and carries the threat/pair accumulation over |
| refresh | everything else | rebuilds the top slot from the board |

The hybrid step is the one worth understanding. A king move or a block change
rebuckets every PSQ index, but the threat and pair features only change orientation
when the king crosses the **centre file** — so while it stays on its half that
whole accumulation carries over, and only the PSQ half has to move buckets. Both
buckets are available from the refresh cache, so the step is

```
target = computed − <old-entry PSQ> + <new-entry PSQ>
         + <this ply's threat/pair delta>
```

It runs at the newest slot that forces a refresh, which need not be the top: the
plies above it are undone on a copy of the piece array to recover the board after
it, and one more undo gives the board before it — the only boards
`nnue_accumulator.c` builds rather than reads. Each cache entry is brought up to
date against its board and stored, so a sibling move or a move back finds it ready.
A slot below that was never computed is first walked forward under the old king
square and block. The step is bounded below by `MIN_PC_COUNT_HYBRID` pieces, under
which summing the threat/pair features outright is cheaper, and it declines a
Chess960 castling that leaves the king where it was.

**That they agree is exactly what makes a broken one hard to see.** A path that
stops running is answered correctly by its own fallback: the bench anchor, the UCI
goldens and the upstream node differential all stay green while a whole branch is
dead. So the suite makes two separate claims, and needs both:

- **agreement** — `test_nnue_accumulator_paths` walks move sequences through the
  bracket and compares every ply's incremental evaluation against a second arena
  that is reset before each evaluation and must therefore rebuild from the board.
- **coverage** — the same test asserts each path was *taken*, against the counters
  `nnue_accumulator.h` exposes under `MCFISH_ACC_STATS`. `build.sh` defines that
  macro for the `test` and `tsan` binaries and for nothing else, so the release
  binary carries no counter in its hottest function.

Assert only on counters the incremental arena can move. The control arena refreshes
on purpose, twice per comparison, so `refresh` carries both arenas' work and says
nothing about the path under test; "did not take the hybrid" is the same claim seen
from the side the counter can see.

### And separately: do they pay?

"The path fires" and "the change is worth having" are a third pair of claims that
fail independently, and the coverage counters answer only the first. A hot-path
restructure can run, produce the right values, and still cost time — an avx2 tile
measured in the sibling port once came in at −7.4% instructions and **+1.9%
cycles**.

Measured here by disabling both routes and A/B-ing the two binaries, which is a
clean experiment precisely because the four routes agree: both sides bench the
same node count (`./build.sh signature`), so the comparison is one tree with two
amounts of work. `bench 16 1 13`, x86-64-vnni512, whole-process (startup is
identical on both sides and cancels):

| axis | ratio, hybrid+shared vs neither |
|---|---|
| instructions | **0.981** (−238M) |
| macro-ops | 0.982 |
| branch misses | 0.978 |
| cache misses | 1.005 |
| cycles | 0.968 |

The paired *time* run over 9 alternating rounds read a median 0.9855 with a
0.930–1.205 spread that straddles 1.000, on a box under load — so it agrees in
direction and establishes nothing on its own. The instruction and macro-op axes
are what carry this result; they are near-deterministic under load, which is why
they are the ones quoted.

**What has already been falsified, so it is not re-derived.** The whole-engine
cycle ratio against upstream is close to parity while the spine's is well ahead,
which puts an IPC deficit in the inference path — mcfish retires fewer
instructions there but more slowly. The obvious suspect is the accumulator
apply's dependency-chain shape. **In the sibling Zig port that suspect is
measured and dead**: matching upstream's chain count exactly was bit-exact and
moved instructions 1.001 and cycles 0.990, inside the noise floor (zfish
`65ffb867`). A measurement does not transfer between the two trees, so that is
not a fact about this one — but it is a strong prior, and it says to look
elsewhere before spending a quiet box on the chain count. The same note records
that symbol boundaries cannot say WHICH component differs, because upstream
inlines its transform and affine into one `simd.h` body while this tree keeps
them apart; splitting that needs a finer instrument than callgrind's file
attribution.

### And what the delta itself is worth

The section above prices the two *routes* against each other. The prior question —
what the incremental accumulator is worth against not having one at all — is
answered by two build-time ablations, which are measurement knobs and never build
modes:

```sh
MCFISH_ACC_REFRESH_ONLY=1                             # rebuild from the board every eval
MCFISH_ACC_REFRESH_ONLY=1 MCFISH_NO_THREAT_RECORD=1   # ... and stop recording the delta
```

The second refuses to compile without the first (`#error`), because a threat
feature updated from a record nobody wrote is a different engine rather than the
same one doing less bookkeeping. Both are **bit-exact**: all three binaries bench
the same node total, so this is one tree measured at three amounts of work — the
precondition `perf_counters` now enforces on every round, not just the first.

`bench 16 1 13`, x86-64-sse41-popcnt, median of 5 rounds, with all three binaries
benching the anchor node total (`./build.sh signature`):

| variant | instructions | vs shipped |
|---|---:|---:|
| **A** incremental + recording (shipped) | 23,940,547,487 | 1.0000x |
| **B** rebuild every eval + recording | 32,700,363,835 | 1.3659x |
| **C** rebuild every eval, no recording | 31,954,458,837 | 1.3347x |

- **The delta is worth 8.01e9 instructions** — C − A, or **25.1% cheaper** than
  rebuilding.
- **The recording costs 0.75e9** — B − C, 2.33% of the rebuild baseline and 3.12%
  of the shipped binary. It is the smaller term by an order of magnitude.

**The same architecture inverts across the ports, which is why this had to be
measured here.** zfish measures its delta 26.1% cheaper and rfish measures its own
**7.1% dearer** than a rebuild — a 33-point swing on what looks like one design.
The explanation is the data model, not the recording: mcfish and zfish apply dirty
records straight into the accumulator rows and never materialise a feature set
outside a refresh, so the delta skips the whole active-set construction, while
rfish's materialised list has to derive the child's set on the delta path too and
pays the rebuild's dominant cost either way. mcfish landing within a point of
zfish is the prediction that structure makes.

### Which way up the stack the traffic actually goes

The suite asserts each of the four routes is **reached**, which is a different claim
from which one carries the work. `MCFISH_ACC_STATS=1` compiles the counters into the
engine and makes `bench` print them — bit-exact and off by default, the macro
compiling to nothing in the shipped binary:

```sh
MCFISH_ACC_STATS=1 ./build.sh build && (cd resources && ../build/mcfish bench 16 1 13)
```

On the anchor workload, one worker, benching the anchor node total:

| route | count | share of evaluations |
|---|---:|---:|
| shared walk (both perspectives forward) | 743,573 | 68.4% |
| split walk (one pass per perspective) | 343,055 | 31.6% |
| hybrid | 98,963 | — |
| refresh | 276,894 | — |

The shared walk takes two thirds of all evaluations and averages **1.20 plies**, so
the common case is one ply of forward diff for both sides at once. A split walk runs
`evaluate_side` **twice**, and the two side-evaluations under those 343,055 splits
divide into 276,894 refreshes, 98,963 hybrids and 310,253 plain one-side walks.

**A refresh is the dearest of the four** — it materialises the whole feature set
where the others apply a diff — so what still forces one is where a lever would be.
The hybrid takes 26.3% of the refresh points, upstream's reach since `d1579d706`:
taken only from the immediate parent of the top slot, as before, the same workload
gives 29,009 hybrids, 7.7%. What is left is the king crossing the centre file, a
first slot with nothing computed below it, and positions under `MIN_PC_COUNT_HYBRID`.

### The two records are byte-identical by contract

The board zone writes `DirtyPiece` and `DirtyThreats`; the accumulator reads the
same bytes back as `NnueDirtyPiece` and `NnueDirtyThreats`. They are **the same
memory**, not a copy — `eval_acc_push` hands the make-move a pointer straight into
the accumulator's arena.

`evaluate.c` pins that with a block of `static_assert`s over the sizes, the
alignment and every field offset the decoders address. Those assertions are the only
thing standing between a field reordering in
[`../src/engine/board/types.h`](../src/engine/board/types.h) and an accumulator that
decodes garbage, so **add an assertion when you add a field.**

## The properties that make the network correct

Each is stated as an invariant in the owning header, and each has a silent failure
mode:

- **The scalar path must be bit-identical to the vector path.** `simd.h` provides
  one vocabulary in two implementations: compiler vector extensions
  (`vector_size`) and a lane-loop fallback. Every operation IN THAT VOCABULARY is
  element-wise and total — lane `i` of the result depends only on lane `i` of the
  operands, by the same per-lane C expression in both bodies, which sit adjacent
  under a single `#if` so they are read together, and nothing there reduces,
  reassociates, rounds, saturates or reorders lanes. That invariant is scoped to
  `simd.h` itself; it does not extend to every ISA-gated kernel outside it. The
  512-bit arm of the transform's packus/pack step (`nnue_accumulator.c`) and the
  AVX-512 non-zero-index expansion (`nnue_affine.c`) are named, deliberate
  exceptions that genuinely saturate and reorder lanes, proven equivalent to the
  scalar path by a written correctness argument rather than by sharing one C
  expression — see [idiomatic-c.md](idiomatic-c.md)'s ISA-gated-paths
  section. **A machine without the ISA must still produce the same node count**,
  which is exactly what the gcc lane in [tooling-ci.md](tooling-ci.md) and
  `./build.sh simd-scalar`/`arch-determinism` exist to catch, exceptions included.
- **The affine accumulation is exact int32 with no rounding and no overflow**,
  because inputs are bounded by 127 and weights by 128. Integer addition therefore
  commutes, which is what lets the kernel accumulate in the interleaved `OUT*4`
  domain and fold each output's four sublanes together at the end — and that
  reassociation is precisely what keeps the vector and scalar paths equal.
- **The excluded threat pairs are excluded by an out-of-range index, not by an
  error.** `nnue_full_make_index` returns a value `>= NNUE_FULL_DIMENSIONS` for a
  pair the feature set does not encode, and the caller drops it. That return *is*
  the exclusion mechanism, and it is what upstream does. Treating it as a failure,
  or "fixing" it by clamping, changes the feature set.
- **The pair features are CONCATENATED onto the threats, not stored beside them.**
  `pp_3wide` numbers every unordered pair of pawns on the same or an adjacent file
  (ranks 2-7), and its indices start at `NNUE_PAIR_INDEX_BASE`, which must equal
  `NNUE_THREAT_DIMENSIONS`. That equality is what lets one index address either
  feature set's row in a single shared weight region, and it is why the two sets
  fill one changed/active index list and are applied in one pass. The stream still
  frames the two weight blocks separately, so the parse writes the pair block onto
  the tail of the threat region. Splitting the region, or letting the two counts
  drift apart, silently reads pair weights as threat weights.
- **The architecture hash is the file's admission test.**
  [`nnue_architecture.h`](../src/engine/eval/nnue/nnue_architecture.h)'s dimensions
  are the architecture, not a tuning knob: the `.nnue` header commits to them, so a
  net of a different shape is rejected at load rather than mis-parsed.
- **The weight blob's offsets have one definition.**
  [`nnue_ft.h`](../src/engine/eval/nnue/nnue_ft.h) is the sole owner of where each
  region starts. The blob stays a raw byte arena because its shape is fixed by the
  file and by SIMD access, but the handle is a distinct incomplete type rather than
  `void *`, so an accumulator or refresh-cache arena cannot be passed where a
  transformer is wanted.

## Scaling the network output

`nnue_scaled_value` takes the network's single value, scales it by total material,
then damps for the halfmove clock. Upstream dropped the material-correlation term
that weighted the value against the material balance with `88337401b`.

The trap in it is the order of truncations, which is easy to "clean up" into a
different number: **every divide truncates, one term at a time.** The material
term and the clock damping are separate divides, and folding them into one moves
the node count. Widths are upstream's:
`int` throughout except the material product, which upstream widens to `i64`, and
the FEN parser's 2^15 cap on rule50 is what keeps the clock product inside `int`.
Golden is upstream `evaluate.cpp`.

**The scaling does not depend on the search.** `search_evaluate` reaches it through
`evaluate_nnue` and the `eval` command through `evaluate`, so a static evaluation
read inside a search is the value `eval` reports for the same position. The
classical placeholder produces no network value, so there is nothing to blend and it
takes the fallback path unchanged.

The result is bounded away from the tablebase range. The bound is derived from
`VALUE_MATE` and `MAX_PLY` rather than pinned as a literal, so it stays correct
whatever the TB band is — see [platform.md](platform.md).

### Range and the mate window

`evaluate` must never return a value in the mate range, on either path. The search
relies on it: `VALUE_MATE_IN_MAX_PLY` and `VALUE_MATED_IN_MAX_PLY` are how the
reverse-futility guard, the null-move return check, and the TT re-basing tell a mate
from a positional score. A static eval that reached the mate window would be re-based
as a mate on TT store and reported as a mate that does not exist.

## The classical fallback

`evaluate_classical` sums material and one signed byte per square from `PSQT`, adds a
bishop-pair bonus, and adds a tempo term.

### Material

`piece_value(pt)` in [`../src/engine/board/types.h`](../src/engine/board/types.h)
supplies the base values, and `evaluate_side` multiplies each by the piece count.
The king contributes nothing — `piece_value(KING)` is 0 — because both sides always
have exactly one and the term would cancel.

The same constants back `pos_non_pawn_material` in
[`../src/engine/board/position.c`](../src/engine/board/position.c), which the search
reads as its zugzwang guard before null-move pruning. **Those constants are shared,
so they are not part of what gets deleted with the fallback.**

### Orientation is the error-prone line

```c
v += PSQT[pt][c == WHITE ? s : flip_rank(s)];
```

White reads the square directly; Black reads `flip_rank(s)`, which is `s ^ SQ_A8` —
the vertical mirror. One table serves both colours.

Mirror it wrongly and the failure is not a crash: Black's pawns are rewarded for
retreating while White's are rewarded for advancing. The engine still plays legal
chess, still passes perft, and simply plays one side badly. The guard is
`test_evaluate` in [`../tests/test_main.c`](../tests/test_main.c), which asserts the
start position evaluates identically with White or Black to move.

The mirror is vertical only. There is no horizontal flip, so a table that is not
left-right symmetric encodes a genuine file preference; the king table's back-rank
corners are the deliberate case.

The king table has no game-phase interpolation, so its back-rank preference applies
in the endgame too, where it is wrong. **Do not add a phase term**: the network has
no concept of one, so a phase interpolation added here is a term the fallback's
deletion has to remove anyway.

### Why the tempo bonus is not cosmetic

`+28`, added *after* the side-relative difference, so it does **not** cancel. It is
the reason the classical path is not symmetric under a null move.

Consider a perfectly symmetric evaluation `e`. From a position, `e = 0`. Make a null
move; the side to move flips, the material difference is unchanged, and `e` is still
0. The null-move search then reports "even after giving my opponent a free move I am
not worse" — from a term that carries no information about the free move at all.
The tempo bonus makes moving worth something, so passing costs something.

Two constraints follow: **the term must stay outside `evaluate_side`**, or it
cancels and the symmetry returns silently; and **it must stay small** relative to
the pruning margins in `search.c`. It is a perturbation, not a positional term.

NNUE is not symmetric under a null move either, so the property survives the
fallback's removal — but the constant must come out in the same commit the fallback
does.

`test_evaluate` pins the magnitude loosely — the start position must evaluate above
0 and below 100 — which catches both the term disappearing and the term being scaled
into something that distorts play.

## The eval trace

`evaluate_trace` branches the same way `evaluate` does.

`trace_nnue` prints each bucket's evaluation, marks the bucket this position
actually selects, and follows with the three summary lines. It matches upstream byte
for byte. The transform does not depend on the bucket, so the trace runs it once and
propagates every stored layer stack from it.

**The net decides how many stacks there are.** `bucket_of` in
[`nnue_inference.c`](../src/engine/eval/nnue/nnue_inference.c) forms upstream's
192-key selector -- the piece-count band, which side holds a queen, whether the
pawns stand on both board halves, one or none, and whether either side has two or
more officers -- and the table the file carries after its header maps every key onto
one of the stacks it stores. So the table prints one row per STORED stack, and
`nnue_parse_layer_stack_table` refuses a table whose fallbacks do not all land on a
stored stack: a key mapped anywhere else would read weights the file never had.

Every figure in the table goes through `uci_wdl_to_cp` before it is printed. That
is what the header's "(Normalized, ...)" means, and it is the whole of what the
block used to get wrong: the earlier version divided the raw internal value by 100
under that same header, which misreported every cell by the win-rate `a` factor for
the position's material — at the start position, -2.56 where upstream prints -0.67.

`format_cp_aligned_dot` reads the sign off the **raw internal value**, not off the
normalized pawn figure. A small negative value that normalizes to a rounded 0.00
still prints `-`; taking the sign from the rounded double would print `+`.

In check there is no static evaluation to decompose, so `evaluate_trace` returns
`Final evaluation: none (in check)` and nothing else. That string carries one
trailing newline where the NNUE block carries two — upstream's `sync_endl` supplies
the only newline for the in-check string, and a second one for the block, which
already ends in a newline of its own.

`trace_classical` prints one row labelled **Material**, whose value is
`evaluate_side` in full — material *plus* PSQT *plus* the bishop pair. The label is
narrower than the content; fix the label if it misleads, but do not split the terms
into rows. That layout dies with the fallback.

`trace_nnue` calls `eval_acc_reset()` before each of its passes, because a
standalone `eval` must refresh from the board rather than inherit a search's diffs.

The trace's exact bytes are pinned by the `eval` golden, which is derived **from
the oracle** — see [`../tools/cases/eval.uci`](../tools/cases/eval.uci),
[`../tools/GOLDEN_PROVENANCE.md`](../tools/GOLDEN_PROVENANCE.md) and
[tooling-ci.md](tooling-ci.md). Because it is oracle-derived, regenerating it
from mcfish would convert a red gate into a recorded bug; regenerate it from the
oracle or not at all.

## What is still missing here

- **The classical fallback is still in the tree**, and its deletion waits on the
  point where a netless run is no longer something mcfish needs to support.
- **Bit-exactness with upstream is anchored, not yet proven end to end.** The
  evaluation feeds the ported node bodies (`search.c` is only the facade), and the
  count in [`../tools/signature.golden`](../tools/signature.golden) now equals
  upstream's own `Bench:` at the SHA in
  [`../tools/upstream/UPSTREAM_BASE`](../tools/upstream/UPSTREAM_BASE) — the target,
  not merely a current total. What the anchor cannot prove is faithfulness off the
  fixed bench list; that is the per-position differential's job. See
  [tooling-ci.md](tooling-ci.md).

## The gates

The evaluation is where a second way to compute an answer is cheapest to add and
hardest to gate, because a dead path answers correctly through its fallback. Two of
the rows below exist for that reason alone.

| step | what it proves here | owned by |
|---|---|---|
| `net-roundtrip` | the .nnue **writer**, which every other gate is structurally blind to | this page |
| `simd-scalar` | that `simd.h`'s two implementations are value-identical | this page |
| `net` / `net-fetch` | nothing — one reports where the net must be, the other fetches and sha256-verifies it | this page |
| `test` | that each accumulator update path AGREES with a control, and separately that it RAN | this page |
| `golden` | the `eval` trace, byte for byte, against a golden derived from the ORACLE | [shell.md](shell.md) |
| `arch-determinism` | that the tiers, which now run different ALGORITHMS, agree on one node count | [idiomatic-c.md](idiomatic-c.md) |

### `./build.sh net-roundtrip`

Drives `export_net` and compares the exported file with the net in `resources/`,
byte for byte. That holds the **writer**, which every other gate is structurally
blind to: the rest of the battery reads only what the engine CONSUMES, and
`export_net` is not on the eval path — so a writer that drifts from its reader keeps
the anchor, `simd-scalar` and every golden green.

The shipped net was written by upstream's own exporter, which makes the comparison a
differential against upstream's bytes rather than against a second derivation: it
checks every section's byte order, every split point, every component hash and the
inverse of the tier's SIMD permutation at once.

It writes outside `resources/` — a half-written file there is a net the next run
loads — refuses a zero-byte subject, and **skips** with a red note when no net is
present.

### `./build.sh simd-scalar`

Rebuilds with `MCFISH_SIMD_SCALAR`, every vector type and intrinsic compiled out, and
re-asserts the anchor. In `parity`, and the only gate that can see a
portable-spelling/scalar divergence.

### `./build.sh net` and `./build.sh net-fetch`

`net` names the `.nnue` this build expects, lists the directories the engine
searches, prints the download command, and says whether the file is present. It
deliberately does not fetch, so that `build` never becomes a network dependency.
`net-fetch` is the separate step that downloads it into `resources/` and
**sha256-verifies** it, and is what the CI lanes run before a gate that needs a net.

### A path that agrees is not a path that ran

Some ports add a second way to compute an answer the tree already computes: the
accumulator's hybrid king-move step and its shared both-perspectives walk are both
"no functional change" by construction. **Every value gate in this repository is
blind to one of those going dead.** The fallback answers correctly in its place, so
the anchor, the goldens, `simd-scalar`, `arch-determinism` and even the upstream
node differential all stay green while the new code never executes.

The value gates cannot close that, because agreement is what they test. Two claims
are needed and they are separate:

- **the path agrees with a control.** `test_nnue_accumulator_paths` walks move
  sequences through the accumulator bracket and compares every ply against a second
  arena reset before each evaluation, which must therefore rebuild from the board.
- **the path was taken.** The same test asserts the counters
  `nnue_accumulator.h` exposes under `MCFISH_ACC_STATS`, which `build.sh` defines
  for `test` and `tsan` and for nothing else — a release binary must not carry a
  counter in the engine's hottest function.

Both halves were checked against deliberate mutations before being trusted: killing
the hybrid condition fails only the coverage assertion (every value still correct),
and flipping a sign in its arithmetic fails only the comparison. A gate that has
never failed for the right reason has not been shown to be a gate.

When you add a third way to compute something here, add both halves. And assert
only on counters the path under test can move: the control arena refreshes on
purpose, so the `refresh` counter carries both arenas' work and proves nothing.
