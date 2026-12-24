# Sharing numeric read protection

Four Wump workers cut arithmetic work time by 16.7% from the
[previous build](ARRAY-LIFETIMES.md). They beat sequential Perl in all
14 rotations on work time but only five on whole-process time. Across
arithmetic, arrays and hashes, Wump lost every paired comparison with
four forks and four ithreads, including startup.

## One active slot

Each row shows median nanoseconds per iteration over ten rotations.
The first loop adds one lexical integer to an accumulator. The other
adds and takes remainders in a six-operation expression. The publication
fixture registers the same kind of integer before the timed loop and
checks whether it is shared. Neither loop includes a concurrent writer.
Stock Perl runs the same expressions without publication.

| Expression | Stock | Previous | Current | Change | Wins vs previous |
| --- | ---: | ---: | ---: | ---: | ---: |
| Single add, private | 23.03 | 72.67 | 73.39 | +1.0% | 2/10 |
| Single add, published | 23.03 | 76.84 | 79.36 | +3.3% | 3/10 |
| Chain, private | 85.71 | 246.43 | 176.00 | −28.6% | 10/10 |
| Chain, published | 85.71 | 263.62 | 185.18 | −29.8% | 10/10 |

The [first version](../bench/numeric-reads/first.jsonl) at `d78010c`
slowed single additions by 10.0% and 9.3% respectively. The final build
at `1929589` combines admission, execution and release in one call.
The remaining cost is 0.72 ns per private addition and 2.52 ns per
published addition in these loops. The first capture also shows large
timing shifts in the controls during the later matrix workloads. Use
each build's own paired controls when comparing results.

## Eight jobs

The [driver](../bench/numeric-reads/compare.pl) ran 250,000 iterations
per job for arithmetic and 25,000 for arrays and hashes. Work time is
median nanoseconds per iteration across eight jobs, including launching
workers and collecting results. Each row compares the two Wump builds
on the same slot count. The last three columns use sequential Perl and
four-worker pools on stock Perl.

| Workload | Slots | Previous | Current | Change | Wins vs previous | Stock | Forks | ithreads |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Arithmetic | 1 | 138.07 | 113.90 | -17.5% | 14/14 | 38.40 | 12.45 | 20.23 |
| Arithmetic | 4 | 41.13 | 34.25 | -16.7% | 14/14 | 38.40 | 12.45 | 20.23 |
| Arrays | 1 | 985.69 | 926.85 | -6.0% | 14/14 | 342.88 | 114.15 | 187.98 |
| Arrays | 4 | 300.33 | 286.78 | -4.5% | 9/14 | 342.88 | 114.15 | 187.98 |
| Hashes | 1 | 869.61 | 736.14 | -15.3% | 14/14 | 244.37 | 90.30 | 159.36 |
| Hashes | 4 | 284.52 | 245.59 | -13.7% | 13/14 | 244.37 | 90.30 | 159.36 |

Whole-process medians in milliseconds include launching Perl, loading
modules, running all eight jobs and exiting. The small difference between
Wump and stock for arrays split evenly across the 14 runs.

| Workload | Slots | Previous | Current | Change | Wins vs previous | Stock | Forks | ithreads |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Arithmetic | 4 | 119.84 | 105.91 | -11.6% | 14/14 | 103.54 | 54.53 | 71.06 |
| Arrays | 4 | 98.45 | 94.81 | -3.7% | 9/14 | 95.42 | 52.32 | 68.17 |
| Hashes | 4 | 96.27 | 89.04 | -7.5% | 13/14 | 76.99 | 48.60 | 62.33 |

## Dashboard analyzer

All four `--require-win` checks failed. This gate requires lower median
time than all three stock controls on the first batch, reused batch
and whole process. The [captures](../bench/numeric-reads/) include all
three measures. Reused batch medians follow in milliseconds.

| Workers | Passes | Wump | Unused | Stock | Forks | ithreads |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 4 | 20 | 95.03 | 190.02 | 132.97 | 47.03 | 47.80 |
| 4 | 1 | 6.33 | 9.98 | 6.96 | 3.80 | 3.55 |
| 8 | 20 | 67.62 | 191.49 | 132.81 | 37.94 | 36.09 |
| 1 | 20 | 266.74 | 189.87 | 132.89 | 133.02 | 133.22 |

## Regression checks

The [first short matrix](../bench/numeric-reads/short-check.txt)
passed 80 of 82 checks against the [previous repeat](../bench/array-lifetimes/repeat.json).
Four-worker JSON exceeded the 10% limit on both work (+15.10%) and
process time (+14.76%). The [full repeat](../bench/numeric-reads/repeat-check.txt)
passed all 82 checks with identical settings and limits. Four-worker JSON
then measured −0.91% and −0.84%. In [12 alternating pairs](../bench/numeric-reads/active-json.jsonl)
with eight jobs of 5,000 iterations, the current build was faster in
nine pairs on both metrics, with medians down 0.86% each. Both stock
pools also took longer in the first matrix. The cause remains uncertain.

## Next experiment

Four slots reduced JSON work time from 1,525 to 1,220 ms in the repeat.
Sequential stock Perl took 245 ms. We sampled user cycles on CPUs 0,
2, 4 and 6 at 5,555 Hz using eight jobs of 10,000 iterations each.
The share in `wump_short_read_try` rose from
[3.69% with one slot](../bench/numeric-reads/profile-json-1.txt)
to [10.63% with four](../bench/numeric-reads/profile-json-4.txt).
On four slots `wump_memory_write_lock` and `pthread_mutex_lock`
accounted for another 4.45% and 3.94%. These samples measure running
CPU time and cannot quantify time asleep on a lock.

The next useful test is to count how often each kind of registry
write closes the reader gate and how long other workers wait. Compare
those counts on the analyzer and JSON before changing synchronization.

## How the interpreter changed

The active interpreter used to enter and leave a protected read for
each integer operation. It now holds that protection through up to 12
additional native opcodes. Eligible sequences include nonnegative signed
integer addition and remainder, constants, ordinary lexical reads and
existing constant-index slots of private arrays. Each arithmetic operation
still checks its target, inputs and numerical limits. The preceding
result stays a known private signed integer until the interval ends.
A separate change resolves an existing global scalar such as `$_` once
per load while preserving native creation of a missing slot.

Every consumed opcode counts toward the usual 256-op scheduling
checkpoint. A replaced opcode handler, stack extension, unsupported
operation or failed eligibility test returns control to the dispatcher
with protection released. Unsafe signals, taint, destruction and
reference-counted stacks retain their previous exclusions. Debug,
DTrace and forced stack reallocation builds use single-op dispatch.
The same publication and writer gates cover private and published
readers. No reader announcement spans a callback or a suspension.

## Correctness checks

The previous build failed the new native test for sharing one admission
across three adjacent operations. The new build passed, including a
replacement opcode that must run after release and a long expression
with a checkpoint exactly at the 256-op boundary. Two simultaneous
readers delayed first publication of a private integer. An independent
test held off mutation of a published integer. Omitting one reader's
announcement let a writer through early, as expected.

The project suite, both stock compatibility comparisons, benchmark
harnesses, dashboard CPU tests and 548,693 upstream assertions across
172 scripts passed. A mock build initially lacked the new array header.
It now verifies that a header change invalidates both Perl link targets.
Fresh and incrementally patched sources matched for the changed units.

Focused TSan and ASan runs covered admission, first publication,
operands, scalar lookup, concurrent reads, task switching, memory,
references, array lifetimes, parallel regexes and four-worker jobs.
ASan ran with full teardown and leak detection. The full upstream suite
and running every project test under sanitizers remain outside this run.

## Instruction counts

We counted retired user instructions with `perf stat -e instructions:u`
on CPU 2 for the [matrix worker](../bench/matrix-worker.pl). Each of
three rotations put a different executable first. Each process ran eight
jobs at 100,000 iterations on one slot, including startup and shutdown.
The table gives median instructions per iteration.
[Raw counts](../bench/numeric-reads/instructions.jsonl) include
executable hashes and all job results.

| Operation | Stock | Previous | Current | Change |
| --- | ---: | ---: | ---: | ---: |
| Arithmetic | 653.50 | 1,807.25 | 1,356.72 | −24.9% |
| Arrays | 4,209.55 | 9,924.58 | 8,678.98 | −12.6% |
| Hashes | 3,029.52 | 7,305.21 | 7,127.94 | −2.4% |

The counts were collected separately during validation. Only instruction
counts from these processes are compared. Each Wump workload still
executes more than twice the instructions of sequential Perl.

## Reproduce

Use the [comparison script](../bench/numeric-reads/compare.pl) from
the project root with the three matched Perl 5.42.2 executables.
The previous binary matches the [array lifetime study](ARRAY-LIFETIMES.md).
Both Wump builds use the same native publication fixture. The executable
paths must have sibling `lib` directories.

```sh
"$WUMP_PERL" -I"$(dirname "$WUMP_PERL")/lib" tests/perl/root-fixture.pl \
    "$(dirname "$WUMP_PERL")" build &&
taskset -c 0,2,4,6 perl bench/numeric-reads/compare.pl \
    "$STOCK_PERL" "$PREVIOUS_PERL" "$WUMP_PERL" build > build/numeric.jsonl
```

The [raw measurements](../bench/numeric-reads/numeric.jsonl) start with
binary and worker hashes. Each following line records a fresh process.
The driver rotates and then reverses the order so each variant starts
twice. It checks publication status, arithmetic sums and all eight job
results. The [standard analyzer](PERL-COMPARISON.md#reproduce) used
ten rotations per configuration and added CPUs 8, 10, 12 and 14 for
eight workers.
