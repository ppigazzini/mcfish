# References

Links only. Anything a reader could learn from one of these does not belong in
the rest of this set — see [writing.md](writing.md).

Audience: all developers.

## The repository that defines the work

mcfish is a C23 port of **Stockfish**, which is the reference implementation for
everything here.

- [Stockfish][stockfish] — the **golden**. It defines correct behaviour, and the
  differential gate compares against a pristine upstream build. Where mcfish and
  Stockfish disagree, Stockfish wins.
  - [Bench and the node signature][sf-bench] — the finish line for this port.
  - [Stockfish releases][sf-releases] — the `Bench:` line for a tagged commit.
    [Stockfish 19][sf-19] is where the pawn-pair features arrived and the secondary
    net went; [engine-eval.md](engine-eval.md) names the architecture ported here.

## Chess programming

- [Chess Programming Wiki][cpw] — the domain reference.
  - [Bitboards][cpw-bb] · [Magic bitboards][cpw-magic] — the slider lookup in
    [`../src/engine/board/attacks.c`](../src/engine/board/attacks.c).
  - [Perft results][cpw-perft] — the reference counts.
  - [Alpha-beta][cpw-ab] · [Quiescence search][cpw-qs] ·
    [Late move reductions][cpw-lmr] · [Null-move pruning][cpw-null]
  - [Transposition table][cpw-tt] · [Zobrist hashing][cpw-zobrist]
  - [Lazy SMP][cpw-lazysmp] — the threading model. The pool is ported into
  `src/platform/`, in the build and driven by the search: `Threads` above 1 runs
  that many workers over one root. See [multithreading.md](multithreading.md).
- [UCI protocol specification][uci] — the wire protocol.
- [Chess960 / Fischer Random][cpw-960] — the castling encoding the move format
  carries.

### NNUE

- [NNUE pytorch trainer docs][nnue-doc] — the canonical description of the
  architecture, the feature sets, and the quantization.
- [Stockfish NNUE sources][sf-nnue] — the golden for the evaluation port.
- [Leela Chess Zero training data][lc0-data] — what the networks are trained on,
  under the [ODbL][odbl].

### Syzygy tablebases

- [Syzygy tablebases][syzygy] — the format and the probing rules.
- [Stockfish's Syzygy prober][sf-syzygy] — the golden for the tablebase port.

## C23

- [N3220][n3220] — the C23 working draft, the practical reference for the standard
  as published.
- [cppreference: C][cppref-c] — the day-to-day lookup for library and language
  behaviour, with per-version notes.
- [clang diagnostics reference][clang-diag] — what each flag in the warning set
  actually catches.
- [WG14 document log][wg14-log] — every proposal's latest revision and the current
  C2y working draft, which is where a feature newer than the standard above is read.
- [GCC releases][gcc-releases] · [LLVM releases][llvm-releases] — each release's
  changes, to read before CI's compiler moves. A `gcc` given no `-std`
  compiles gnu23 only from GCC 15, so a probe run outside `build.sh` names
  `-std=c23`.

## Type theory and type design

Background for [type-design.md](type-design.md). Six groups, each here for
one job; two of them are carried to mark a **limit** rather than to support a
claim, and neither is a claim that this port implements anything.

**What a type denotes.** The frame the design page assumes — a type is a set of
values, and membership is construction.

- [Harper, *Practical Foundations for Programming Languages*, 2nd ed.][pfpl] —
  the textbook treatment of sum types, refinement, and what a type does and does
  not carry.

**Boolean blindness.** The argument for replacing a boolean with a named
alternative, and the one to make when proposing one: a boolean gives 2ⁿ states for
*n* meanings, and branching on it loses what was tested.

- [Harper, "Boolean Blindness"][boolblind] — *"There is no information carried by
  a Boolean beyond its value. To make use of one you have to know its
  provenance."* This is what `NodeType` rests on, and what `cut_node` still
  violates knowingly.

**Units of measure.** The line the clock's two units would need. Kennedy's design
gives *unit polymorphism* — a function generic in the unit it returns — which is
exactly the property a `Depth` type would need and cannot have.

- [Kennedy, "Types for Units-of-Measure"][kennedy] — the reference treatment,
  still the reference. Library-level encodings in other languages give the
  checking and lose the inference.

**Strong typedefs in C specifically.** The thing C does not yet have, and the
reason this port's enum tier is a promoted warning rather than a language rule.

- [WG14 N3587, "Strong typedefs"][n3587] — the `[[strong]]` attribute: a type that
  mixes with no other strong type and still propagates through arithmetic. A plain
  integer converts into one without a cast, so it would stop a swap and not a raw
  value. **A proposal, implemented by no compiler this port builds with.** Watch it;
  do not plan on it.
- [MISRA C essential type model][misra-essential] — the industrial precedent for
  the same idea enforced by a checker rather than by the compiler.

**The zero-cost-abstraction claim, and where it fails.** Carried as a limit. The
usual argument is that a wrapper compiles away; the measured finding across the
sibling ports is that it compiles away *when the value is carried* and perturbs
register allocation when many instances are live in one large function.

- [Stroustrup, "Foundations of C++"][zero-overhead] — the canonical statement of
  the principle the cost rule qualifies.

**Cost in the type system.** Carried as a limit, with its refutation attached.
This is the research line that would answer "why can't the compiler tell me what
this type will cost".

- [Hoffmann & Jost, "Two decades of automatic amortized resource
  analysis"][aara] — types carry *potential*; the type system performs the
  physicist's method of amortized analysis. **The limit is total:** AARA bounds
  algorithmic resource use — allocations, steps, heap — not register pressure
  inside an inlined function, which is what every regression these ports measured
  actually was. Do not cite it as applicable until it can say something about this
  tree.

[pfpl]: https://www.cs.cmu.edu/~rwh/pfpl.html
[boolblind]: https://existentialtype.wordpress.com/2011/03/15/boolean-blindness/
[kennedy]: https://doi.org/10.1007/978-3-642-17685-2_8
[n3587]: https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3587.htm
[misra-essential]: https://misra.org.uk/
[zero-overhead]: https://www.stroustrup.com/ETAPS-corrected-draft.pdf
[aara]: https://www.cs.cmu.edu/~janh/assets/pdf/HoffmannJ21.pdf

## Architecture

Background for [architecture.md](architecture.md).

- [Parnas, "On the Criteria To Be Used in Decomposing Systems into Modules"][parnas]
  — a module is a decision hidden from the rest, not a step of the program. Each
  seam hides one: which host the engine runs in.
- Lakos, *Large-Scale C++ Software Design* (1996) and *Large-Scale C++ Volume I*
  (2019) — physical design: a dependency is what the linker sees. C has no import
  graph to lint, so `./build.sh zone-check` asks the linker.
- [Seemann, "Composition Root"][comp-root] — one place that may name every
  implementation and that nothing names, which is
  [`../src/shell/main.c`](../src/shell/main.c).
- [Kladov, "ARCHITECTURE.md"][arch-md] — a map answering where a thing lives,
  holding only what seldom changes.

## Translation units, LTO and layout

Background for the file-split rule in
[idiomatic-c.md](idiomatic-c.md#split-files-at-the-cold-seam-keep-hot-bodies-in-headers):
link-time optimisation inlines across translation-unit boundaries under explicit
budgets and skips most other cross-module optimisations, which is why a hot body
must live in a header while a cold one may split freely.

- [LTO architecture, cross-TU optimisations and limitations][lto-survey] — the
  survey of what each toolchain's LTO actually does and refuses.
- [ThinLTO: scalable and incremental LTO][thinlto] — the import-budget model
  (functions cross a boundary only under a size limit).
- [LTO, PGO and unity builds compared][jb-lto] — measured head-to-head: with LTO
  and PGO on, a unity build adds nothing significant, which is why this tree
  keeps per-file units and puts hot bodies in headers instead.
- [Link-time optimisation guide][lto-guide] — the practitioner's setup and
  pitfalls reference.
- [Structuring C projects][c-structure] — the conventional layout this tree's
  zone structure follows.

## Codegen: attributes, alignment and vectorisation

Background for the levers in
[idiomatic-c.md](idiomatic-c.md#the-c23-spellings-that-measured), which is
where this tree's own measurements live.

- [clang attribute reference][clang-attr] — what `always_inline`, `noinline` and
  `aligned` are, and are not, a request for.
- [GCC common function attributes][gcc-attr] — the same set as the
  second-compiler lane sees it.
- [clang vector extensions][clang-vec] — the `vector_size` vocabulary, and the
  alignment a vector type claims by default.
- [LLVM auto-vectorization][llvm-vec] — the loop and SLP vectorizers, their cost
  models, and the `-Rpass` remarks that report both.
- [LLVM atomics and optimisation][llvm-atomics] — which transforms an atomic
  access blocks.
- [Agner Fog's optimisation resources][agner] — measured on the hardware rather
  than taken from vendor documents, and kept current. How this tree reads them is
  in [performance.md](performance.md#what-one-instruction-costs-which-no-column-here-weighs).
  - [Instruction tables][agner-tables] — macro-ops, latency and reciprocal
    throughput per instruction and operand width, AMD Zen 1–5 and Intel through
    Tiger Lake.
  - [Microarchitecture guide][agner-uarch] — a pipeline chapter per core: how
    Zen 4 executes 512-bit vectors, its mispredict penalty, its store-forwarding
    and misalignment stalls.
  - [Optimizing subroutines in assembly][agner-asm] — why a legacy-SSE memory
    operand folds only when it is 16-byte aligned, the reason for `simd.h`'s
    aligned load forms.
- [uops.info][uops] — measured latency, throughput and port use, searched by
  instruction: the second source to read before arguing from one of Agner's rows.
- [llvm-mca][llvm-mca] — port pressure and throughput of one block, computed. It
  models no cache hierarchy, no front end and no branch prediction, so it cannot
  price a table or a branch.
- [Bakhvalov, *Performance Analysis and Tuning on Modern CPUs*][perf-book] — the
  top-down method, for turning PMU counters into a named bottleneck.
- [Mytkowicz et al., "Producing Wrong Data Without Doing Anything Obviously
  Wrong!"][wrong-data] — link order and the size of the environment can each move a
  timing by more than the change under test.
- [Lemire, "Same instructions, different speed: code placement"][placement] — that
  effect isolated: three instructions, twice the time when the loop crosses a page.
  An equal instruction count does not promise an equal clock.
- [Lemire, "The x86-64 levels do not match the hardware"][x86-levels] — the psABI
  levels leave out instructions every part at that level has, so a tier is a feature
  set and not a level.
- [Intel intrinsics guide][intel-intrinsics] — the lookup for upstream's per-ISA
  kernels.
- [What every programmer should know about memory][drepper] — cache lines,
  alignment and data layout.
- [Transparent hugepages][thp] — the alignment and size `MADV_HUGEPAGE` requires.

## Gates, CI and testing

Background for [tooling-ci.md](tooling-ci.md).

- [libFuzzer][libfuzzer] — the engine behind `./build.sh fuzz-search` and
  `fuzz-tb`. It is maintained for bug fixes only and takes no new features.
- [Kladov, "Finding Bugs"][finding-bugs] — a bug the fuzzer missed is a defect in the
  fuzzer, and a generated input is worth what its oracle is worth.
- [How SQLite Is Tested][sqlite-testing] — malformed files, failed allocations and
  I/O errors each driven by a harness of its own, the shape of
  [`../tools/malformed.sh`](../tools/malformed.sh).
- [Petrović et al., "Practical Mutation Testing at Scale"][mutation-scale] — few
  mutants, chosen and only in changed code, over mutating a whole tree. A row of
  `./build.sh negative-control` is one such mutant.
- [GitHub Actions: workflow dependency lockfiles][gha-lock] — what `actions.lock`
  records and what the runner refuses. It pins actions, transitive ones included, and
  no reusable workflow; [locking a workflow's dependencies][gha-lock-howto] is the
  procedure.
- [GitHub Actions: secure use][gha-secure] — token permissions, untrusted input and
  third-party actions. [zizmor's audits][zizmor] are those rules as CI checks them,
  one page per finding.
- [ShellCheck][shellcheck] — each `SC` code has a page saying what the warning means.

## Licensing

- [GNU GPL v3][gpl3] — mcfish is a derivative of Stockfish and inherits it. See
  [`../Copying.txt`](../Copying.txt) and [`../AUTHORS`](../AUTHORS).

[agner]:        https://www.agner.org/optimize/
[agner-asm]:    https://www.agner.org/optimize/optimizing_assembly.pdf
[agner-tables]: https://www.agner.org/optimize/instruction_tables.pdf
[agner-uarch]:  https://www.agner.org/optimize/microarchitecture.pdf
[arch-md]:      https://matklad.github.io/2021/02/06/ARCHITECTURE.md.html
[c-structure]:  https://www.lucavallin.com/blog/how-to-structure-c-projects-my-experience-best-practices
[clang-attr]:   https://clang.llvm.org/docs/AttributeReference.html
[clang-diag]:   https://clang.llvm.org/docs/DiagnosticsReference.html
[clang-vec]:    https://clang.llvm.org/docs/LanguageExtensions.html#vectors-and-extended-vectors
[comp-root]:    https://blog.ploeh.dk/2011/07/28/CompositionRoot/
[cppref-c]:     https://en.cppreference.com/c
[drepper]:      https://www.akkadia.org/drepper/cpumemory.pdf
[finding-bugs]: https://matklad.github.io/2026/09/19/finding-bugs.html
[gcc-attr]:     https://gcc.gnu.org/onlinedocs/gcc/Common-Function-Attributes.html
[gcc-releases]: https://gcc.gnu.org/releases.html
[gha-lock]:     https://docs.github.com/en/actions/concepts/security/workflow-dependency-lockfiles
[gha-lock-howto]: https://docs.github.com/en/actions/how-tos/secure-your-work/lock-workflow-dependencies
[gha-secure]:   https://docs.github.com/en/actions/reference/security/secure-use
[intel-intrinsics]: https://www.intel.com/content/www/us/en/docs/intrinsics-guide/index.html
[jb-lto]:       https://blog.jetbrains.com/clion/2022/05/testing-3-approaches-performance-cpp_apps/
[libfuzzer]:    https://llvm.org/docs/LibFuzzer.html
[llvm-atomics]: https://llvm.org/docs/Atomics.html
[llvm-mca]:     https://llvm.org/docs/CommandGuide/llvm-mca.html
[llvm-releases]: https://releases.llvm.org/
[llvm-vec]:     https://llvm.org/docs/Vectorizers.html
[lto-guide]:    https://convolv.es/guides/lto/
[lto-survey]:   https://gist.github.com/MangaD/2822580b199c605009bb53c892383d93
[mutation-scale]: https://arxiv.org/abs/2102.11378
[parnas]:       https://doi.org/10.1145/361598.361623
[perf-book]:    https://github.com/dendibakh/perf-book
[placement]:    https://lemire.me/blog/2026/12/08/same-instructions-different-speed-code-placement/
[shellcheck]:   https://www.shellcheck.net/wiki/
[sqlite-testing]: https://www.sqlite.org/testing.html
[thinlto]:      https://storage.googleapis.com/gweb-research2023-media/pubtools/pdf/af0a39422b19fbbe063479f5d3a71d9278677314.pdf
[thp]:          https://docs.kernel.org/admin-guide/mm/transhuge.html
[uops]:         https://uops.info/
[wg14-log]:     https://www.open-std.org/jtc1/sc22/wg14/www/wg14_document_log
[wrong-data]:   https://doi.org/10.1145/1508244.1508275
[x86-levels]:   https://lemire.me/blog/2026/12/09/the-x86-64-levels-do-not-match-the-hardware/
[zizmor]:       https://docs.zizmor.sh/audits/
[cpw]:          https://www.chessprogramming.org/Main_Page
[cpw-960]:      https://www.chessprogramming.org/Chess960
[cpw-ab]:       https://www.chessprogramming.org/Alpha-Beta
[cpw-bb]:       https://www.chessprogramming.org/Bitboards
[cpw-lazysmp]:  https://www.chessprogramming.org/Lazy_SMP
[cpw-lmr]:      https://www.chessprogramming.org/Late_Move_Reductions
[cpw-magic]:    https://www.chessprogramming.org/Magic_Bitboards
[cpw-null]:     https://www.chessprogramming.org/Null_Move_Pruning
[cpw-perft]:    https://www.chessprogramming.org/Perft_Results
[cpw-qs]:       https://www.chessprogramming.org/Quiescence_Search
[cpw-tt]:       https://www.chessprogramming.org/Transposition_Table
[cpw-zobrist]:  https://www.chessprogramming.org/Zobrist_Hashing
[gpl3]:         https://www.gnu.org/licenses/gpl-3.0.html
[lc0-data]:     https://storage.lczero.org/files/training_data
[n3220]:        https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf
[nnue-doc]:     https://github.com/official-stockfish/nnue-pytorch/blob/master/docs/nnue.md
[odbl]:         https://opendatacommons.org/licenses/odbl/odbl-10.txt
[sf-19]:        https://stockfishchess.org/blog/2026/stockfish-19/
[sf-bench]:     https://github.com/official-stockfish/Stockfish/wiki/Regression-Tests
[sf-nnue]:      https://github.com/official-stockfish/Stockfish/tree/master/src/nnue
[sf-releases]:  https://github.com/official-stockfish/Stockfish/releases
[sf-syzygy]:    https://github.com/official-stockfish/Stockfish/tree/master/src/syzygy
[stockfish]:    https://github.com/official-stockfish/Stockfish
[syzygy]:       https://www.chessprogramming.org/Syzygy_Bases
[uci]:          https://backscattering.de/chess/uci/
