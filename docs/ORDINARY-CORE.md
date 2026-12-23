# Ordinary Perl on the Wump interpreter

Compiling more of Perl's ordinary execution path against interpreter state
cut 7.8% from the median time for a reused Unicode analyzer batch. It still
took 42% longer than stock Perl. Four active workers showed no clear change
against the previous build. Both stock worker pools remain faster.

## Paired comparison

We rebuilt `240c5ed` and `5803e4d` and ran them with the same stock Perl
5.42.2 on CPUs 0, 2, 4 and 6. Each of 12 rotations launched stock and
both Wump builds. The order of the three builds rotated and reversed.
Each Wump build ran in two fresh processes, once with Wump unused and
once with four active workers. Their order alternated. Every process
ran the [analyzer](../bench/analysis-worker.pl) twice on eight jobs
at 20 passes and checked all the results.

| Median wall time, ms | Stock | Previous unused | Current unused | Previous active | Current active |
| --- | ---: | ---: | ---: | ---: | ---: |
| First batch | 134.41 | 206.03 | 191.29 | 80.63 | 79.57 |
| Reused batch | 133.83 | 205.86 | 189.78 | 81.84 | 80.76 |
| Whole process | 286.30 | 432.49 | 402.03 | 188.88 | 183.61 |

The current unused build beat its predecessor in all 12 rotations on
all three measures. It lost every comparison with stock. For the active
build the corresponding win counts against its predecessor were 6, 9
and 7. The [samples](../bench/ordinary-core/paired.json) use worker
count 1 for sequential execution with Wump unused and 4 for active
execution.

## Stock controls

The [standard comparison](../bench/analysis.pl) ran ten rotations for
each configuration with eight jobs. All four `--require-win` checks
failed. A win requires beating sequential stock, forks and ithreads on
all three measures. Reuse times below are median milliseconds. The
[evidence](../bench/ordinary-core/) also includes first-batch and
whole-process times. See the [reproduction commands](PERL-COMPARISON.md#reproduce).

| Workers | Passes | Wump | Unused | Stock | Forks | ithreads |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 20 | 268.88 | 190.15 | 134.08 | 134.33 | 133.20 |
| 4 | 20 | 77.80 | 189.33 | 133.26 | 39.75 | 39.44 |
| 8 | 20 | 54.58 | 191.06 | 134.94 | 34.95 | 33.83 |
| 4 | 1 | 5.75 | 9.95 | 6.99 | 3.71 | 3.63 |

## Ordinary operations

We rotated the two inactive builds and stock Perl through all six
orders on CPU 2. Each run used the [matrix worker](../bench/matrix-worker.pl)
in plain mode for eight jobs of 20,000 iterations each. These are medians
of work time in nanoseconds per iteration. The [raw rows](../bench/ordinary-core/ordinary-matrix.jsonl)
include the process measurements and checked results.

| Operation | Stock | Previous | Current | Change from previous |
| --- | ---: | ---: | ---: | ---: |
| arithmetic | 38.67 | 39.44 | 36.46 | -7.6% |
| calls | 152.39 | 258.05 | 211.10 | -18.2% |
| arrays | 345.75 | 719.98 | 661.96 | -8.1% |
| hashes | 238.25 | 440.78 | 368.00 | -16.5% |
| strings | 138.31 | 201.00 | 177.87 | -11.5% |
| regex | 552.67 | 864.30 | 811.58 | -6.1% |
| utf8 | 539.37 | 1011.86 | 956.56 | -5.5% |
| json | 6101.72 | 14337.61 | 12230.98 | -14.7% |

## A regression in the first build

The first split (`b120a3a`) failed the three-run matrix for single-worker
hashes by [13.79%](../bench/ordinary-core/first-order/short-check.txt) against the [earlier capture](../bench/perl-hot-path/short.json).
We alternated the two binaries twelve times on CPUs 0, 2, 4 and 6
with one active worker and eight jobs. The slowdown reproduced at both
5,000 and 50,000 iterations. The active loop, core runloop, hot opcodes,
hash and scalar object files matched the previous build byte for byte.

Growing ordinary dispatch moved the active loop from `0x280920` to
`0x280fa0` in the executable.
Changing the archive order alone put active dispatch ahead of ordinary
dispatch. The trial relink and the build produced by the new rule had
identical SHA-256 digests. A second paired experiment showed that the
slowdown disappeared on this machine. These data establish sensitivity
to link order. They do not identify a specific hardware cause.

| Iterations | First split vs previous | Active first vs previous |
| ---: | ---: | ---: |
| 5,000 | +13.01% | -1.32% |
| 50,000 | +11.53% | -1.35% |

The measurements use medians of work time. See the [first results](../bench/ordinary-core/first-order/active-hash.jsonl)
and [final results](../bench/ordinary-core/active-hash.jsonl).
The build now tracks changes to the makefile that specifies the order.

The [final short matrix](../bench/ordinary-core/short.json) passed
[all 82 checks](../bench/ordinary-core/short-check.txt) against the
earlier capture with the existing 10% regression budget. The harness used
three runs, 5,000 iterations, eight jobs and CPUs 0, 2, 4 and 6.

## Where ordinary execution still spends time

The [ordinary loop](../perl/ordinary.pl) in `5803e4d` keeps ten small
opcode bodies inline. It calls 47 more native opcodes compiled with direct
access to the interpreter, including calls, argument binding, nested
lookups, assignment, case folding and matches. The two translation units
added 66,114 bytes of text on this build. Total executable text grew
from 4,649,128 to 4,719,885 bytes, about 1.5%.

The generator uses the already patched Perl sources. It changes the names
of definitions and internal helpers while preserving references to public
opcode addresses. Only a native entry can take the specialized path.
A replacement hook still receives control. First activation inside a
callback switches dispatch at the next opcode boundary. The active task
loop is unchanged.

On x86-64, neither generated opcode object had a relocation for task TLS,
task CV or regex slot lookup, or the parallel predicate. Out-of-line
calls can still reach these mechanisms. The [root selectors](../perl/core/wump_root.h)
keep the error for `pocket` outside a running task and retain array length
magic. Refcounts, publication, storage claims and interned keys keep their
existing protections.

### Instruction profiles

We [profiled the first split](../bench/ordinary-core/first-order/instructions.json)
before changing link order. For each operation
we ran the [matrix worker](../bench/matrix-worker.pl)
in plain mode with eight jobs at 250,000 iterations on CPU 14. These are
user-space instruction counts reported by `perf stat -e instructions:u`
for a whole process divided by two million iterations. They include startup
and result handling. A separate sampling run with
`perf record -e instructions:u -c 200003` identified the remaining costs.

| Operation | Stock | Previous | First split | Reduction from previous |
| --- | ---: | ---: | ---: | ---: |
| Calls | 1,910 | 2,862 | 2,458 | 14.1% |
| Arrays | 4,132 | 7,272 | 6,486 | 10.8% |
| Strings | 1,627 | 2,141 | 1,911 | 10.8% |

* In calls, entering and leaving a subroutine accounted for 18.5% of
  samples together. Scope exit and temporary cleanup took another 8.4%.
* In arrays, scalar cleanup took 7.0%. Checking released heads against
  the ownership registry and testing source readability took another
  7.0% together. The worker replaces array references in a 32-slot ring.
* In strings, concatenation took 11.0%. Perl optimized the substring
  expression to `pp_substr_left`, which still uses general dispatch
  and took 9.0%.

The ordinary loop also contains native inline work, so its full profile
share cannot be attributed to dispatch. The largest remaining instruction
gap of these three operations is array turnover. The next useful experiment
is to separate allocation, copying, indexing and retirement in that loop
and measure each against stock. A test for first publication has to cover
native code publishing a value before any task starts.

The [array lifetime study](ARRAY-LIFETIMES.md) follows up on this
experiment with separate timings and native publication tests.

### Verification

A fresh build and a cached build produced identical generated opcode
sources. The upgrade test caught a stray blank line where an old include
had moved, and passed after the generator removed the complete insertion.
The new incremental build test failed all four opcode relink checks against the
previous rules. It passed with the new rules. A separate mutation forcing
native match dispatch past a custom hook failed the new callback test.
GCC built the interpreter and Clang syntax-checked all three ordinary units.

The project tests, stock context and legacy differentials, state inventory,
benchmark harnesses and dashboard CPU tests passed. Focused ASan and TSan
runs exercised task switching, reader contention, memory, ordinary
execution, parallel regexes and a short four-worker analyzer batch.
ASan ran with full interpreter teardown and leak detection enabled.
The parallel regex suite passed three consecutive TSan runs before the
link order change and another run afterward. The selected
upstream Perl suite passed 548,693 tests across 172 scripts. We did not run
the full upstream distribution or every project test under sanitizers.
