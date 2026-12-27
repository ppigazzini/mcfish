# AGENTS.md

mcfish is a **C23 port of Stockfish**, built with clang by `./build.sh`. The goal
is a **bit-exact 1:1 clone** — same bench signature, NNUE, Syzygy, Lazy-SMP.

Read [docs/](docs/index.md) for the architecture, and
[CONTRIBUTING.md](CONTRIBUTING.md) for the workflow. This file is only what an agent
gets wrong before it has read either.

## The golden

`../Stockfish` is the **golden** — it defines correct behaviour and the differential
gate compares mcfish against a pristine upstream build. Where mcfish and Stockfish
disagree, Stockfish wins.

## The siblings

There are **four** peer ports of the same golden beside this one, and none of them
is a source:

| tree | language | what it is |
|---|---|---|
| `../zfish` | Zig | the tree mcfish was first ported FROM; that relationship is over |
| `../rfish` | Rust | a peer port, swept four times into this tree |
| `../fcfish` | C17 | a peer port written to parse under Frama-C |
| `../Stockfish` branch `refish` | C++ | a refactor of the golden IN the golden's own checkout, rebased onto upstream master on its own schedule |

**`refish` is the one that does not look like a sibling.** It lives in
`../Stockfish` -- the golden's checkout -- as a branch, so `git log` there answers
for it unless you say `upstream/master`. It is NOT the golden: `origin` is a fork,
and `refish` carries hundreds of commits on top of upstream (`git -C ../Stockfish
rev-list --count upstream/master..refish`). Everything below applies to it
exactly as to the other three, and its untracked dev notes carry a register of
**thirty-four confirmed defects in upstream Stockfish**, each with a reproducer that
was run. All thirty-four are closed or refuted in this tree as of 2026-08-18: the
first twenty on 2026-08-15, and the second campaign's fourteen on 2026-08-18.

The consequences an agent gets wrong before reading
[tools/upstream/README.md](tools/upstream/README.md):

- **No tree is behind another.** There is no pin for any sibling and `sync-status`
  does not mention them. Most of any of those logs is language work that will never
  have a counterpart, so a "78 commits behind" line would be a false alarm by
  construction. None of them pins mcfish either.
- **Sweeps run BOTH ways, and the log does not tell you which.** The trees
  cross-port constantly and none of them cites the others reliably. In the
  2026-08-01 sweep the numa insert, the `NumaPolicy` parse and the `setoption`
  grammar all turned out to flow mcfish → zfish; the fuzz-lane split and the
  whole-file tablebase harness flowed mcfish → rfish. Read the code, not the
  subjects.
- **A sibling finding is a hypothesis about this tree, not a bug report.** Probe it
  against the oracle before writing a fix: of the eleven behaviours the fourth rfish
  sweep named, seven were already correct here, and the fifth (2026-08-03, rfish's
  NNUE campaign) took **nothing** — the hop-by-hop walk-back, the king-move hybrid
  and the per-perspective refresh set were already upstream's shape here, and its
  remaining wins are Rust bounds-check removal with no C analogue. Most of that
  sweep flowed the OTHER way: rfish's instruction budget, its `native` tier
  selector and its compared-nothing guard each cite a mcfish commit. `git log
  --grep=rfish` and `--grep=zfish` find what each past sweep took and, in the
  bodies, what it probed and left alone.
- **A whole class can be closed here and still hide one hole.** The sixth sweep
  (2026-08-05) probed both siblings' corrupt-table hardening — four bounds across
  `zfish 74bb9431/aa899257/6873200b` and `rfish 13040bd`. Three were already
  bounded here (the empty lead-pawn collection, the group walk past `size`, and
  the range-checked geometry accessors in `encode.h`), and the fourth was a live
  out-of-bounds — but **not where either sibling hit it**. Both siblings trap
  inside the tablebase zone, which is bounded here; the unbounded consumer in this
  tree is one zone over, in the search's root ranking, and no sibling names it.
  Take the CLASS as the hypothesis, then find this tree's own consumers of it.
  rfish's 2026-08-05 NNUE work again took nothing: its tiered fold tile cites
  mcfish's `ROW_TILE_WIDTH` as the source, and its constant-trip-count win is Rust
  slices carrying no length past a borrow — C arrays already carry their extent.
- **A sibling's GATE is a hypothesis about what this tree does not instrument.**
  The seventh sweep (2026-08-06) took rfish's `989079b`, which gates that its net
  survives `export_net`, and asked the same question here. The answer was larger
  than the question: mcfish had no writer at all — no `export_net`, no
  `Network::save`, no LEB128 encoder — and pulling that thread found that the UCI
  dispatch had never been diffed against upstream's arm for arm. Four commands
  were missing or wrong (`export_net`, `help`/`license`, `#` comment lines, and
  the unknown-command reply quoting the token instead of the line), each visible
  in one `printf` and none of them caught by any gate. `speedtest` — which no
  sweep found, because rfish does not have it either — was the fifth, and the
  dispatch now answers all twenty of upstream's commands. When a sibling builds
  an instrument, check what this tree points at that surface — not only whether
  the same defect is here.
- **A sibling's BUG can be this tree's ungated correctness.** The eighth sweep
  (2026-08-06, rfish `989079b..2d39b83`) took no code: `2d39b83` is `speedtest`,
  which mcfish shipped first in `e2d0a5eb`, and `a5b4ace` fixes a root `currmove`
  announcement rfish had never wired up — where this tree has all three of
  upstream's call sites and one owner for the threshold. But rfish's line about
  it holds here word for word: nothing prints past ten million nodes under any
  gate, so deleting the call left every one of them green. Ask "would a gate here
  have caught the sibling's bug?" even when the answer to "is the bug here?" is
  no. It is now adjudicated (22 lines, identical to the oracle) and gated, in
  `48c2f747`.
- **A capability the sibling built a MODULE for can already be a function here.**
  The ninth sweep (2026-08-09) probed zfish's headless engine — its `headless.zig`
  build root, its headless lint and its single-position search module — and took
  no code. Its
  structural half is `zone-check` plus `engine-standalone` here, and this tree's
  is stronger: a linker ratchet at an empty baseline, not a text-parsed import
  graph. Its headless-search module exists because zfish had no way to search
  one position without the platform thread orchestrator; here that entry is
  `search_go`, which is what the unit tests and both fuzzers already call. What
  transferred was the sibling's REASON: its lint asserts `headless.zig` imports
  every engine module because a hand-maintained proof root cannot report that it
  got smaller — and `zone-check` proved exactly what `ENGINE_SOURCES` listed, with
  a shell file smuggled into that array making it pass (verified against HEAD:
  `zone check passed`, exit 0). Both are gated in `d04334ed`. Its always-run
  search-from-a-reached-position test transferred the same way: the class, not the
  bug — the root-setup defect zfish's version caught cannot occur here, but the
  suite's searches all ran before the net loaded, so **nothing in it had ever
  entered the accumulator from inside a search** (`shared 0 split 0 refresh 0`
  before the new test). Closed in `5dbc9d9c`.
- **A curated fixture cannot hold the case nobody thought of.** The tenth sweep
  (2026-08-09, rfish) probed the same headless class and again took no code — the
  crate graph makes rfish's zone check a compile error rather than a gate, its
  engine-side search harness is `search_go` here, and its unenforced intra-crate
  module direction has no counterpart because this tree declares no layering
  rule inside `engine/` and says why. What transferred was three randomised
  shapes its harness runs and this tree's always-run suite had only in curated
  form: unwinding a 60-ply line (`d378e071` — a castling-key toggle skipped once
  the halfmove clock reaches 4 is invisible to every other gate, including the
  depth-3 exhaustive round-trip), random and mutated FEN strings (`e5bbd3b2` —
  dropping the placement parser's file bound is a UBSan out-of-bounds this walk
  raises and the reject table cannot, because the curated overflow lands INSIDE
  the board array), and the zero-wait `stop`/`quit` (`68e882c1` — every existing
  async invariant sleeps first, so none of them drove the shape every harness
  sends). Ask what a sibling's harness EXPLORES that this tree only enumerates.
- **A defect you DECLINE to port needs the same evidence as one you take.** The
  eleventh sweep (2026-08-15, the first of `refish`) closed the last two of the
  twenty upstream defects still open here, and both had been deferred earlier in
  the same session on reasoning that did not survive being checked. `nodestime`
  making `movetime` mean nodes was declined as "a defined-behaviour divergence the
  bench and goldens depend on" — a claim carried over from a sibling where it was
  true; here `nodestime` appears in `tools/` exactly once, as the handshake option
  line, so the conversion is inert in every gated path (`5fd1e1aa`). The net content
  hash's sign-extended tail was declined as "reproduced on purpose, and its consumers are
  dead" — and dead is precisely why it was safe, since the net reader compares the
  u32 ARCHITECTURE hashes and never reaches that function (`4f53b96d`). A decision
  to leave a defect alone is a claim about this tree, and it rots the same way a
  port does.
- **A gate ported from a sibling reports on THIS tree's instruments first.** The
  same sweep took `refish`'s corrupt-table fixtures, and the first run found the
  reader refusing a crafted header without saying which file (`622c82a2`) — its
  judge asks four things of a refusal and this tree answered three. Then two of the
  seven fixtures turned out to gate nothing here, because they PASS this parser by
  design and were scored as refusals by a second per-side header landing in zero
  padding (`77fe4557`). Re-derive what a borrowed fixture actually trips, against
  an instrumented build; a green gate over a hollow fixture is the failure mode a
  sibling cannot warn you about, because in ITS tree the fixture is real.

- **A sibling's OWN numbers already tell you which half transfers.** The twelfth
  sweep (2026-08-18, `refish`'s second upstream campaign, defects 21-34) landed six
  fixes and four perf commits, and every perf decision was made by reading the
  sibling's per-COMPILER columns before writing any code. This tree is clang: the
  pairing-tree repack reads gcc -0.79% and clang -0.15%, so it was refused rather
  than measured — a structural rewrite of a hostile-input parser is not worth a
  clang tenth. `50db0afd`'s arena zeroing and `2faa286a`'s accumulator were already
  this tree's shape, and `2faa286a`'s remaining half is worth clang -0.0007% by its
  own note. What DID transfer transferred larger than advertised, because the
  corpus differs: the bucket-table length lookup measured **-7.09%** here against
  refish's -4.78%, and resuming the escape walk **-4.00%** against its -0.66%/-1.72%
  — this tree's probing lane opens 5-man tables whose `max_sym_len` reaches 20
  against a twelve-bit cap, so the walk it deletes was doing more. Read the columns,
  then re-measure what survives them.
- **The instruction axis and the clock can disagree, and only one tool settles it.**
  The same sweep's `2e3dd920` port reads a clean -0.412% on `perf-budget` with a
  0.00001% floor, while a hand-rolled timing loop called it a 1.3% REGRESSION on
  three consecutive pairs. `tools/nps_ab.sh`, which pins a core and alternates the
  order, put the median at 1.0077-1.0087 in the change's favour over 9 and 17 rounds
  and printed that the spread straddles 1.000 — this host cannot resolve under 1% on
  the clock. Never take a timing number from a loop you wrote yourself. And the
  refutation half is the same instrument: `daa06206`'s `save` hoist measured
  **+0.018%** here, 5.0M instructions above the floor, and was reverted.

- **`refish` is REWRITTEN WHOLESALE, so neither a SHA nor a subject is an
  identifier.** `git reflog show refish` names the mechanism: a `filter-branch:
  rewrite` moved every SHA on the branch, and a `msgfix` step before it rewrote
  MESSAGES — one commit reads `... as avx2 already does` in the reflog and
  `... as avx2 does` on the branch. Cite the CONTENT: the file and the shape of
  the change. Treat a subject as a `git log --grep` stem, and derive the unswept
  range the same way — find the sibling commit whose change this tree already
  carries and range from there. `cite-check` cannot warn you: it reads docs
  pages, so a rotted SHA in a commit BODY is silent. Two things make this
  survivable: refish's base is an upstream master commit at or past the pin this
  tree tracks, so its whole log is comparable; and it MOVES UNDER YOU — three
  commits landed mid-sweep, after the opening `git log`, so re-read the tip before
  calling a range swept.
- **Read the sibling's own per-compiler columns before writing a line.** The
  thirteenth sweep (2026-08-23) took five perf commits and refused thirteen, and
  every refusal was decided before any code was written. Five read NEUTRAL OR
  WORSE on the clang instruction axis this tree gates on — the sparse-affine pin,
  the all-node reciprocal, the fail-high divisor, the lmr-divisor reciprocal, and
  the root-window reciprocal, which quotes no budget figure at all and whose
  premise this tree's own window-term hoist had already removed. Six were already
  this tree's shape or absent: the psq ordering, both pair-activation clamps
  (mcfish has no `USE_PAIR_ACTIVATIONS` at any tier), the eval-bucket shift
  (`piece_count_of` already returns `size_t`), the ASCII option fold, and the
  worker-root install. Two claim LATENCY or PREDICTION and cost instructions to
  buy it, which no instrument here can price. The threat-index fold is half
  present and stronger — `ThreatIndexTables` already merges the offsets into a u16
  plane AND colocates `lut1`. Its row dedup was left as a hypothesis about cache
  footprint, and upstream shipped it as `b877fbde5`: measured at the 2026-10-17
  sync, it costs instructions in both layouts tried and callgrind's D1mr does not
  move, so it is refused. `git log --grep=refish` finds each with its evidence.
- **The sibling's column decides WHETHER; only this tree's decides HOW MUCH.** The
  fourteenth sweep (2026-08-23) took seven commits, worth -0.67% at sse41 and -2.4%
  at avx512icl on `perf-budget`, and every one of them read a different number here
  than the sibling advertised — in both directions. The check-square hoist read
  -0.141% at avx512icl against its -0.095%, because a wider tier holds more and the
  register the hoist frees is the one that was spilling `st`. The sort
  specialization read -0.015% against its -0.53%, because `build.sh` passes
  `-fno-unroll-loops` at every 512-bit tier, so there was one self-copy chain to
  delete rather than fifteen. Read the columns to decide; re-measure to size.
- **Price the idea before building the machinery it needs.** The widening history
  load wanted the first inline asm in this tree, under a clang/x86-64 guard that
  excludes every sanitizer. Making `shared_stat_load` a plain non-atomic load and
  reading `perf-budget` priced the whole idea at -0.49%/-0.96% before a line of asm
  existed, and the asm then delivered 70% of that ceiling. A probe that is not
  shippable still answers whether a shippable form is worth writing.
- **A sibling's "only one of these may be taken" is a claim to re-run, not to
  believe.** The same sweep declined the tt-entry half of that widening because it
  was MEASURED here, not because the sibling declined it: +0.049% at sse41 and
  -0.004% at avx512icl on top of the history half, against the sibling's +0.044%
  for the pair. Also refused, with reasons that must not be re-derived: the gcc
  `idiv` spelling and the gcc count-down accumulator loops, both neutral or worse
  on the sibling's own clang column; the scored-list index walk and the
  load/update narrowing, both already this tree's shape. Its warm-game axis
  (`ltcreplay.py`/`ltcab.sh`) is a named GAP here rather than a defect — it is what
  makes `perf-budget`'s cold bench a lower bound, and this tree has no counterpart.
- **When a sibling's win rests on a primitive this tree spells differently, the
  column cannot warn you.** The fifteenth sweep (2026-08-29) read every one of
  refish's 17 perf commits and wrote code for four. Ten were refused BEFORE any
  code, on clang cells of ±0.0000% — several are literally guarded on
  `!defined(__clang__)`, so they are gcc barriers with no clang analogue by
  construction. Two more of the four were then refused on measurements taken
  here, and both failed for the same reason the sibling's column could not
  express: the operation its change avoids is cheaper in this tree. Carrying a
  node's slider attack sets from its capture list to its quiet list is worth
  clang -0.10% there, where an attack set is a twenty-instruction hyperbola pass;
  here `attacks_bb` is `_pext_u64` plus a table read (`attacks.c:142`), so the
  cache read -0.002% at sse41 and **+0.013% at avx512icl**. Folding the
  continuation weight into its consistency multiplier read -0.025% at sse41 and
  **+0.043% at avx512icl** — a table load traded for an `imul` goes the wrong way
  on the wider machine — and its other half, reading the shared counter once, was
  flat at BOTH tiers because clang already collapses the two loads that gcc kept
  apart. Ask what the sibling's change AVOIDS, then price that operation here.
- **A COUNT of branches is not a count of MISPREDICTS, and only one of them is
  the claim.** The sixteenth sweep (2026-09-13) read refish's 14 unswept perf
  commits and landed three, worth **-0.35% at sse41** and -0.03% at avx512icl on
  `perf-budget`, with the assembled stack reading Ir 0.99828, **Bcm 0.99118** and
  **I1mr 0.99302** under callgrind. Its refusal is the lesson. Scanning the quiet
  sort's limit a block at a time is sold as removing "the branch a predictor
  cannot learn" — 34% taken, 24.4% miss — and it does remove the branches: 259,290
  fewer conditional branches executed. It buys **zero** mispredicts, `Bcm` 1.00018,
  while costing +0.14% of instructions and 1.4% more L1 instruction misses, because
  at this tree's gated tiers the block is two lanes wide and the `while (hits)` walk
  is exactly as unpredictable as the test it replaced. Take the prediction claim to
  `perf-decomp`'s Bcm column before paying instructions for it.
- **A sibling's perf commit can be half port and half re-refusal, and only the
  source says which.** The same sweep's largest win (-0.24% sse41) is one half of
  refish's nnz fold: this tree's AVX2 step already exploited the same [0, 127]
  bound, and the comment `ed620bb1` left on it records that refish's exact
  spelling — `vpackssdw + vpacksswb + vpshufd + vpmovmskb` — was measured here as
  TWO OPS LONGER under clang. The sse41 step had never been given the bound and
  took it. Read the comment on the code the sibling's commit touches before
  deciding the commit is new. Three more were refused on this tree's binary rather
  than on a column: `both_attacks_bb` is fully inlined at every tier here (zero
  out-of-line copies, no symbol), the picker's generators already write `ExtMove`
  slots with no staging buffer, and the stack-canary commits are inert because
  clang emits no guard.
- **A flag the reader did not check can hide half of an upstream commit.** The
  seventeenth sweep (2026-11-22) rode a 52-commit resync. The previous sync refused
  upstream's `unroll(full)` on the paired row loops as already this tree's shape,
  and "Unroll important loops" (`7feac571c`) reads the same way for the row kernels;
  its affine half did not, because `build.sh` passes `-fno-unroll-loops` at the
  512-bit tiers only, so the sse41 and avx2 binaries were byte-identical with or
  without it. Forced there, the chain loops read **-0.77%** at avx512icl. refish's
  own resync report priced what this tree did not build: its ring buffer makes a
  144,424-byte Position copied per worker, and the ring's one observable effect, a
  511-ply walk clamp, measured +0.041% here and was refused. Its threat-before-PSQ
  list order transferred at -0.018%; its slider-cache, inline-pin and fc_0-seed
  commits had nothing here to change.
- **Run a fix's reproducer one shape over.** The eighteenth sweep (2026-12-12)
  rode a 51-commit resync. Upstream's `8ba621c88` makes a mated root wait for
  `stop` under `go infinite`. Its reproducer, pointed at a mate-in-one instead,
  found that this tree had never had upstream's other wait, the one after the depth
  loop, so any short forced mate reported at once (`1fcf5e23`). Upstream's tests
  for the fix (`22586d22a`) became async-check invariants, and all four were red
  before the sweep. The same sweep took a sort the clock could not settle in either
  of two runs: each straddled 1.000, but 29 of the 36 rounds pooled favoured it (a
  sign test gives p = 0.0002), and the Bcm column moved -5.9% to explain why.
- **Write the derivation into a refusal, not only the verdict.** The nineteenth
  sweep (2026-12-13) rode a nine-commit resync and wrote code for two of them.
  Upstream's `71f1a50c6` stops permuting the int8 rows wherever it pairs them,
  because the pair's unpacks undo the packus order. `46cfde26` had refused that
  pairing above ssse3 two months earlier, and its body had already worked out
  that the two permutations compose to the identity, so one read classified the
  commit. Upstream's `702af649a` fixes a tablebase bucket index that wasted the
  key bit reserved for the side to move. This tree's registry hashes material
  with a private table that reserves no bit and wraps its probe, so the defect
  has no consumer here.
- **A tier-gated port proves nothing until the binary holds it.** The twentieth
  sweep (2026-12-20) rode a 26-commit resync and took upstream's ray-space threat
  updates (`fe7fd5b10`), worth **-1.45%** at avx512icl. The ICL writer they replaced
  had been ported in July under `#ifdef MCFISH_DIRTY_THREAT_VECTOR`, a macro nothing
  defines: the avx512icl binary held no `vpcompressb`, and that commit's
  arch-determinism "proof" compared the scalar path with itself. No gate can see a
  dead arm, because it benches exactly as the live one does; counting the arm's own
  instruction in `objdump -d` can. The test step builds at baseline x86-64 and
  compiles no ICL arm at all, so this sweep's evidence was `upstream-nodes` run on
  an ICL build and the suite rebuilt at that tier under ASan+UBSan.
- **Read what the siblings' commits say about the same upstream change first.** The
  twenty-first sweep (2026-12-27) rode a 36-commit resync. Upstream calls `358d19486`
  a redundant condition; rfish's port of it names a position where the search
  differs, and the bench agrees with both. `2146aeb` there is the defect this tree
  had too: `Threads` and `NumaPolicy` kept the old game's transposition table
  (`2e881406`). And give a new case a mutant before trusting it: the first one
  written for `288d1d9fd` passed with the seed it was meant to hold set to zero.
- **A measurement does not transfer, in any direction.** A win in one language's
  codegen can be flat or negative in another's — zfish's runBack inline won 1.0%
  there and measured FLAT here. Re-measure or do not take it, and search the
  commit log first: a refutation is recorded in the body of the commit that
  refused it, so `git log --grep=zfish`/`--grep=rfish` finds what has already
  been tried and measured negative here.

Only Stockfish is an authority. Where a sibling and Stockfish disagree, that is a bug
report for the sibling.

## Known limitations

Do not document, gate, or optimise around the current shape as if it were the
intended end state. Check the state against the tree before acting on it — the
reliable test is whether a file appears in `build.sh`'s `SOURCES`, because a module
outside it is unwired, not deferred:

- **Syzygy tablebases** — wired. All six `src/platform/syzygy/` files plus
  `tablebase.c` are in `SOURCES` **and** `ENGINE_SOURCES`, the four UCI options
  are live, and `./build.sh tb` gates discovery and the root probe against the
  oracle. `./build.sh tb-fetch` gets the 3-man set into `resources/syzygy/`;
  without it the gate checks
  discovery only and says so. The `d` command prints `Tablebases WDL:`/`DTZ:` lines
  once a `SyzygyPath` covers the position. Cursed-win / blessed-loss is covered by
  `./build.sh tb-cursed`, which needs `./build.sh tb-fetch 5` and is deliberately
  **not** in `parity` — a gate that is usually skipped stops being read — so the
  parity workflow fetches the 5-man set and runs it as its own step, and you run it
  by hand when touching the prober.

  Two more instruments own this reader, and both exist because the bench list
  cannot reach it: every bench position has more men on it than any table
  `tb-fetch` installs, so `registry.c`, `do_probe_table` and the decode loop are
  absent from `signature`, `perf-budget` and every counter this tree records.
  `./build.sh malformed` (in `parity`, 2.4 s) drives crafted headers and mutated
  real tables past the sanitized binary and judges refusal and survival — without
  the corpus it NARROWS to the half that needs no tables and says so, the way `tb`
  does, rather than failing;
  `./build.sh perf-budget-tb` measures a PROBING workload against its own
  `<tier>+syzygy` budget row. **Run `perf-budget-tb` on any edit to
  `src/platform/syzygy/`** — it caught a 0.13% regression in a diagnostic that
  `perf-budget` read as free (`e389e63f`).
- **Lazy-SMP threading and NUMA** — **wired.** `Threads` builds a worker set,
  `NumaPolicy` chooses the topology it binds under, and a `go` runs N workers over
  one root. `worker_pool.c` is the driver; every piece of per-worker state that
  was a file-scope static now lives in the `SearchWorker` block, and the pool's
  totals reach the search only through `pool_source.h`, which answers with thread
  0's own values at `Threads 1`. Each node of a bound pool reads its own copy of the
  net. See
  [docs/multithreading.md](docs/multithreading.md).
- **The option model** — wired, and no longer a subset: the `uci` handshake
  advertises exactly upstream's option set, which the `golden` gate pins byte for
  byte, and `engine.c` points the search's seam at the live table
  (`search_set_option_source`), so an option a caller sets is the value the search
  reads. The zero-returning defaults in `search_common.c` are the headless fallback
  for the engine zone linked without a shell, not what the binary runs on.
- **`go nodes N` matches upstream exactly**, and rests on two invariants: the
  time-check counter starts every `go` at zero, so the first node checks the limits,
  and a no-legal-move root still bumps the TT generation (upstream runs
  `tt.new_search()` before its `rootMoves.empty()` check). `bench <tt> 1 <N>
  default nodes` equals the golden's total at every N tested, including the
  full 51-position suite at N=100000.

The bench signature in `tools/signature.golden` is **upstream's number**, and
mcfish currently produces it — matching Stockfish at
`tools/upstream/UPSTREAM_BASE`, which `./build.sh upstream-parity` is what
checks. The sibling's anchor is not evidence about this one — it syncs on its own
schedule and is often at a different commit. It is a bit-exactness anchor,
not a local snapshot; run `./build.sh signature` for the value. A change that moves it is a behaviour change and must say
what moved it.

Bit-exactness is not the same as faithfulness, and the anchor cannot tell them
apart: the bench is a fixed position list, so a divergence that never fires on
those 51 positions is invisible to it. `tools/upstream_nodes.py` is the check that
is not fooled — it drives both engines over positions reached by random legal
moves, which appear in no bench list and no golden.

## Working here

The rest of this file is about the code. This section is about you.

**Deliver what was asked, at the scope intended.** Make the routine calls yourself
and check in only where two readings of the request would produce materially
different work. If the ask looks mistaken, say so in a sentence and build it anyway
under a stated assumption — quietly narrowing, widening or transforming it is the
failure mode. Finish the whole task; if one part is blocked, finish every other part
and say plainly which one you left and why. Scaling the work down is the user's call.

**The gates ARE the verification — do not invent a second one.** A behaviour-changing
edit runs `./build.sh parity`, an ISA-gated edit runs `./build.sh arch-determinism`,
a thread edit runs `./build.sh tsan`: those are not optional, and the exit code is
the only evidence anyone reads. Re-running a gate that is already green, bolting a
"final check" pass onto a finished task, or having something review your own diff
proves nothing the gate did not.

**Delegate only what is genuinely parallel and large.** A wide multi-file
investigation, or a perf fleet with disjoint charters, earns subagents; work you can
finish in a handful of tool calls does not, and nothing earns a subagent whose job is
to check your work. If one agent can do it, use one. Past two, the fleet rules below
bind.

**Lead with the outcome.** One sentence before the first tool call saying what you
are about to do, then quiet until something changes the plan, then a first sentence
that answers what happened — the node count, the exit code, the ratio — with the
detail after it for whoever wants it. The full evidence goes in the commit body,
which is the ledger a fresh clone gets; the reply is the summary of it.

**Correct only what changes a decision.** If an earlier statement would send a reader
to the wrong file or the wrong number, fix it in a sentence and carry on. For a slip
that changes nothing, fix it and say nothing — a running tally of your own mistakes
buries the correction that mattered.

**Match a document's length to what it must carry**, whether it is a page in
[docs/](docs/index.md) or a report in the reply. Cover the substance and stop: no
restated summary, no recap of what a gate prints, no next-steps list nobody asked
for. Length is not thoroughness; it is where rot hides
([docs/writing.md](docs/writing.md)).

## Setup

```sh
./build.sh              # binary is `mcfish`, at build/mcfish
./build.sh help         # every step
./build.sh parity       # the aggregate gate — run before calling anything done
```

There is **no Makefile and no build system**. A new `.c` file must be added to
`SOURCES` in `build.sh` — and, if it belongs to `engine/` or `platform/`, to
`ENGINE_SOURCES` too, or `zone-check` and the test binary will not see it.

## Gates

**A behaviour-changing edit is not done until a gate says so.**

```sh
./build.sh parity       # the aggregate: twenty-two gates. build, zone-check,
                        # engine-standalone, fmt, docs-lint, shellcheck,
                        # cite-check, commit-lint, type-check, the four
                        # coverage gates, tools-smoke, test,
                        # signature, speedtest-check, simd-scalar, perft, golden,
                        # tb, malformed, attribution
./build.sh signature    # just the anchor
./build.sh test         # unit + property suite, ASan+UBSan
```

`parity` names any gate it skipped for a missing tool. A skipped gate proves
nothing — never report it as a pass.

## Performance work

Read [docs/idiomatic-c.md](docs/idiomatic-c.md) (porting patterns,
measurement discipline) and [docs/performance.md](docs/performance.md)
(the instruments and their blind spots) before proposing any optimisation —
they carry every rule this tree has paid to learn, and each perf commit carries
its measured evidence in its body: **the commit log is the ledger; search it
before re-deriving an idea.** The rules that outrank intuition here:

- **Establish the effect with `tools/nps_ab.sh` BEFORE opening a counter.** It reads
  the engines' own search clocks, so no startup is in it and nothing has to be
  subtracted. Alternate the order, sum over a position set (bench's 4th argument
  takes a FEN file), and measure the binaries that actually play — tier and PGO change
  the answer, and one deficit here doubled between sse41-plain and icl-PGO.
- **Run `perf_fingerprint.py compare --calls` SECOND.** It is inlining-immune and
  answers "do we run Stockfish's algorithm?". On the spine it comes back exact,
  symbol for symbol, which retires every "we must be doing extra work" theory in
  one command. A call-count divergence is an algorithm bug and outranks every
  cost finding.
- **Subtract startup, by measurement, or the instruction axis will lie to you.**
  `perf_counters.sh` counts the whole process and mcfish parses the net in about
  half upstream's time. In the spine standing docs/performance.md records, the
  instruction ratio read 0.940 whole-process and **1.002** startup-subtracted — the
  entire apparent lead was the net load, and every standing taken before the
  correction carried it.
  `tools/perf_delta.py` does the subtraction on absolutes, the only place it can
  be done — **for instructions and macro-ops**. For CYCLES the same subtraction
  removes a term whose error rivals the effect, and it reported a 4.3% search
  deficit that direct measurement (bench's own `Total time`, which contains no
  startup by construction) put at 1.004 and 1.018. Time the search, do not
  subtract it.
- **Isolate the component instead of attributing it.** `./build.sh perf-decomp <base>
  <head>` attributes DIRECTLY -- callgrind over both binaries, SELF cost per symbol,
  grouped by `tools/perf_components.tsv`, deterministic to the instruction. It
  localised the low-ply hoist to `movepick 0.9417` with every other row at 1.0000.
  Where it cannot reach, `perft` is the board zone alone and `MCFISH_EVAL_MATERIAL=1`
  is the spine and search with the network gone; comparing the same pair over both
  localises an effect to a zone in two commands. Attribution BY HAND across two
  differently-inlined binaries is void by construction -- that is what the tool exists
  to replace. Read its cache columns as a model that RANKS locality, never as time.
- **Measure the threads too, and only with `tools/nps_threads.sh`.** Every other axis
  here runs one thread. That tool is the only one that does not, and it works because
  the node count is its INPUT: a threaded fixed-DEPTH bench is not reproducible even
  against itself -- three runs of `bench 128 8 10` read 3.77 M, 6.14 M and 4.46 M
  nodes, a 62.8% spread, against 0.05% for the same runs under a node budget. Read
  `r(T)/r(1)`, never the A/B column: the latter carries the single-thread speed
  difference inside it, so a binary that is merely faster looks like it scales better.
- **Size an Elo run BEFORE you start it.** Speed converts at ~70 Elo per doubling,
  so a 6% per-node change is ~6 Elo and needs ~10,000 games/cell to see; a
  1000-game cell carries ±18. Two runs of the same binaries at the same TC here
  differed by 21 Elo on the opening seed alone (−18.43 vs +2.78). A cell that
  cannot resolve your effect does not return "no change", it returns a coin flip
  with a sign — and cells that each carry ±18 must never be compared to each other.
  For a few-percent change `tools/nps_ab.sh` is the STRONGER measurement.
- **Gate on the clock, and validate any counter before believing it.** A change
  can be instruction-neutral, cache-better and branch-level and still cost 4% in
  cycles. And a counter opened by name is a hypothesis —
  `tools/perf_counter_validate.c` checks it against two known bottlenecks; two
  conclusions in this tree have died there. The instruction counter is also
  **blind to `rep stosb`** and to software prefetch.

Measure every edit **whole-binary**. The specialized node bodies swing under
register-allocation changes and tt.c micro-edits flip LTO inlining; instruction
arithmetic over a diff is a guess, never a measurement.

## Fleets and subagents

Multi-agent perf fleets are a standing pattern. Each rule below was paid for here
or in zfish's fleet campaigns:

- **The assembled stack figure belongs to the INTEGRATOR, and is not a product.**
  Every agent measures from the base it was chartered on, so none of their ratios
  is the stack's and the set of them does not add. Measured here: of five commits
  in one sweep, two could not be measured against the shared base AT ALL — they
  need their predecessors to apply — and the three that could each read a
  different number from the one they pay assembled, by up to 1% of the effect.
  Re-measure the assembled stack, and re-run the gates on it. See
  [docs/performance.md](docs/performance.md).
- **Charter a fleet only above the bar in *Working here*** — independent, sizeable
  tracks. Below it one agent working end to end beats three coordinating, and a fleet
  spawned to double-check a finished change buys nothing.
- **Never `git stash`** — the stash is repo-wide across worktrees; pop only a stash
  you created, by index, immediately.
- **Check a gate's EXIT CODE, never a piped fragment** — `./build.sh fmt | tail -1`
  reads exit 0 from tail while the gate is red; this has laundered red gates in
  both ports. Test `$?` of the gate itself, or run it unpiped.
- **`./build.sh build` explicitly before every measurement** — `signature` does not
  always rebuild, and a stale binary has produced false conclusions twice.
- **Charter disjoint FILES, not just disjoint metrics** — two lanes converging on
  the same function from different charters produce conflicting or subsumed
  patches the integrator must untangle.
- **Unique scratch filenames, and verify profile provenance** — concurrent agents
  sharing a scratchpad have clobbered each other's callgrind outputs; check the
  `cmd:` header names your binary and the run carries its `Nodes searched` line
  before trusting any profile.
- **Worktree agents deliver patches, never commits** — and gitignored local note
  directories do not exist inside a worktree: findings travel in the final
  report, and the integrator lands them.
- **A subagent is not re-woken by its own background jobs** — wait on a
  measurement with a foreground `until` loop, or the agent stalls silently until
  someone nudges it.
- A worktree starts where its branch last was, not at your HEAD — reset it to the
  intended base and re-verify with `git log` before building a baseline.

## Traps that cost real time

| trap | where |
|---|---|
| `signature-update` / `golden-update` on a **red** gate launders a bug into the anchor. Fix the code, then re-derive. | [CONTRIBUTING.md](CONTRIBUTING.md) |
| `tools/perft.table` is **not** a golden. Those counts are facts about chess; a mismatch is always a movegen bug. | [CONTRIBUTING.md](CONTRIBUTING.md) |
| "Improving" on upstream. A cleaner formulation that moves a rounding boundary moves the node count. | [docs/idiomatic-c.md](docs/idiomatic-c.md) |
| Integer semantics differ across C++/C at the edges, and upstream relies on wrapping in places. | [docs/idiomatic-c.md](docs/idiomatic-c.md) |
| Comments are **imperative mood**; never pin a number a gate computes. | [docs/writing.md](docs/writing.md) |
| `perf-budget` measures the EXISTING `build/mcfish`. The stamp rebuild and the tier-keyed budget close the old fake-2x-regression trap between tiers; what is left is a rebuild landing inside the timed step, so run `./build.sh build` first anyway. | [docs/performance.md](docs/performance.md) |
| `tools/perf_callgrind.sh` prepends `bench` itself — pass only the bench ARGS, or it profiles a startup-only error run that looks plausible. | [docs/performance.md](docs/performance.md) |

## Commits

**One logical change per commit** — a commit that touches three modules cannot be
bisected when the node count moves.

Conventional subject ≤72 chars, blank line, body wrapped at 80 carrying the
evidence: gate output and exit code, not "should work". **Don't** `git push` —
commit locally and stop unless asked. **Don't** add co-author or generated-by
trailers.

## Before you reply

Keep it short and lead with the outcome: what moved, what the gate said, what is
left. The long form belongs in the commit body.
