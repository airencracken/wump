# Array and scalar lifetimes

Four Wump workers now beat sequential Perl on the larger array workload.
At 50,000 iterations per job, whole-process time fell from 224 to 151 ms.
Stock Perl took 165 ms. Forks took 70 ms and ithreads took 83 ms. At
5,000 iterations, startup costs still put Wump behind sequential Perl.
The [full samples](../bench/array-lifetimes/lifetimes.json) include
checksums and executable hashes for both sizes.

## Where the time went

The [phase benchmark](../bench/array-lifetimes.pl) holds 4,096 arrays
at a time and repeats each phase for 32 batches. The table gives median
nanoseconds per array over ten rotations. Unused runs leave Wump disabled.
Active runs use one execution slot in the main program. Creating an array
includes filling the outer slot and computing the values. Copying a reference
keeps the same array alive until the second reference is dropped. Each row
includes loop overhead. The last row measures a separate loop retaining
the most recent 32 arrays.

| Phase | Stock | Previous unused | Current unused | Previous active | Current active |
| --- | ---: | ---: | ---: | ---: | ---: |
| Create empty array | 51.4 | 131.2 | 98.5 | 223.3 | 175.9 |
| Create array of four integers | 180.9 | 319.0 | 260.8 | 630.3 | 556.9 |
| Copy reference | 41.5 | 93.7 | 66.7 | 248.1 | 168.3 |
| Drop first reference | 22.9 | 36.1 | 33.0 | 85.2 | 87.9 |
| Read and sum four elements | 94.1 | 187.0 | 65.6 | 710.2 | 218.7 |
| Drop last reference | 71.2 | 117.5 | 104.0 | 167.6 | 150.5 |
| 32-slot ring | 332.4 | 655.3 | 434.7 | 1536.5 | 958.3 |

Reading and summing four elements accounted for the largest improvement.
The unused interpreter even beat stock on that phase. Creating the four
integers and their array still cost 44% more than stock with Wump unused
and about three times as much with Wump active. Dropping the first
reference got slightly slower in active mode.

## Eight independent jobs

The [matrix worker](../bench/matrix-worker.pl) ran nine rotations at
each size. Each variant ran first once. Work time divides elapsed time
from worker setup through result collection by the total number of
iterations across all jobs. Process time includes launching Perl, loading
modules and exiting. Both columns give medians.

| Eight jobs | 5,000 work, ns | 5,000 process, ms | 50,000 work, ns | 50,000 process, ms |
| --- | ---: | ---: | ---: | ---: |
| Stock Perl | 344.96 | 40.61 | 343.90 | 164.55 |
| Four forks | 186.12 | 37.08 | 103.38 | 70.28 |
| Four ithreads | 510.12 | 50.50 | 133.54 | 83.28 |
| Previous unused | 661.43 | 59.06 | 658.76 | 295.85 |
| Current unused | 448.51 | 49.89 | 442.77 | 209.76 |
| Previous Wump 1 | 1620.00 | 101.81 | 1612.72 | 681.90 |
| Current Wump 1 | 981.17 | 75.71 | 977.45 | 427.48 |
| Previous Wump 4 | 472.92 | 55.72 | 466.98 | 224.26 |
| Current Wump 4 | 312.31 | 49.72 | 285.55 | 151.10 |

At 50,000 iterations four Wump workers beat sequential stock in all nine
rotations on work time and eight on process time. They lost to both pools
on both measures every time. At 5,000 iterations Wump beat ithreads in
all nine work measurements but only five whole processes. Forks won
every comparison against Wump at both sizes.

A [second run](../bench/array-lifetimes/reproduced.json) of all 212
measurements confirmed the ordering on large jobs. Whole-process
medians were 150.93 ms for Wump, 163.53 ms for sequential Perl,
69.76 ms for forks and 84.05 ms for ithreads. On small jobs the
order of Wump and ithreads reversed, with only 0.44 ms between them.

## Interpreter changes

* A private reference or array used to allocate a temporary scalar before
  checking whether it needed protection. A negative registry probe now
  returns immediately. Possible matches, including hash collisions, keep
  the original guarded path.
* For a single constant index like `$value->[0]`, Perl can read an existing
  slot directly after checking the lexical reference and the array
  separately. Weak references, objects, magic, holes, negative indices,
  writes and localization keep their existing handling.
* Array construction can copy an unregistered integer directly into a
  fresh scalar after fetching magic. It preserves the unsigned flag and
  keeps Perl's cleanup on exceptions.
* Private bodyless scalars can skip a shared-owner lookup on stores.
  Returning a scalar to the free list still unlinks possible registry
  entries even after Perl has removed magic.

## Regression checks and analyzer

The [first matrix](../bench/array-lifetimes/short-check.txt) passed 81
of 82 checks against the [previous build](../bench/ordinary-core/short.json).
Regex work with four workers took 14.98, 19.87 and 20.06 ms, a 28.70%
median increase. A [full repeat](../bench/array-lifetimes/repeat-check.txt)
passed all 82 checks with the same 10% limit. The regex median was then
1.29% above baseline. In [12 alternating pairs](../bench/array-lifetimes/active-regex.jsonl)
per size the change was −3.69% at 5,000 iterations and +2.52% at 50,000.
The large slowdown did not reproduce. The cause of the two slow samples
remains unknown.

All four analyzer configurations failed `--require-win`. The gate requires
beating stock, forks and ithreads on the first batch, reused batch and
whole process. These are median milliseconds for the reused batch over
ten rotations of eight jobs.

| Workers | Passes | Wump | Unused | Stock | Forks | ithreads |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 4 | 20 | 78.25 | 189.45 | 133.70 | 39.29 | 38.62 |
| 4 | 1 | 6.01 | 9.86 | 7.01 | 3.78 | 3.95 |
| 8 | 20 | 53.87 | 189.75 | 133.99 | 31.13 | 33.45 |
| 1 | 20 | 267.87 | 188.42 | 133.47 | 132.72 | 134.71 |

## Reproduction

The [driver](../bench/array-lifetimes/compare.pl) uses matched Perl
5.42.2 builds. The previous executable matches the saved `5803e4d`
baseline byte for byte. The new build is `46d1851`. Run from the project
root with the path to each executable. Each needs its own sibling `lib`
directory. The driver rotates the order, launches each measurement in
a fresh process and verifies the phase and per-job checksums.

```sh
taskset -c 0,2,4,6 perl bench/array-lifetimes/compare.pl \
    "$STOCK_PERL" "$PREVIOUS_PERL" "$WUMP_PERL" > build/lifetimes.json
```

The [matrix](../README.md#performance-matrix) used three runs of eight
jobs at 5,000 iterations with the same affinity. The
[analyzer](PERL-COMPARISON.md#reproduce) added CPUs 8, 10, 12 and 14
for eight workers. The [captures](../bench/array-lifetimes/) include
the machine and build settings.

## Verification

The native regression test failed on the old build when the first
private load left a temporary on Perl's stack. It now passes in C and
C++. Perl tests cover signed and unsigned limits, aliasing, holes,
localization, tied and overloaded reads, exceptions and native publication.
Fresh and upgraded Perl sources matched for the affected files.

The project suite, stock context and legacy comparisons, benchmark
tests and dashboard CPU tests passed. The selected upstream suite
passed 548,693 tests in 172 scripts. Focused TSan and ASan runs covered
reader contention, task switching, memory, references, array lifetimes,
parallel regexes and four-worker array and analyzer jobs. ASan used
full interpreter destruction and leak detection. Coverage excludes
the rest of upstream Perl and running every project test under sanitizers.

## Next experiment

We sampled user cycles on CPU 2 at 7,777 Hz with eight jobs of 250,000
array iterations. With [one active slot](../bench/array-lifetimes/profile-wump.txt),
`Perl_wump_numeric_enter`, `wump_short_read_try` and `wump_numeric_source`
accounted for 20.9% combined. With [Wump unused](../bench/array-lifetimes/profile-plain.txt),
`Perl_sv_clear` accounted for 9.3%. The run loops include inlined
operations, so their samples cannot measure dispatch alone.

The next experiment should separate the cost of protecting numeric
reads from the arithmetic itself. Compare private and published operands
under contention and test first publication during a read. Even removing
the entire measured 20.9% would leave a substantial gap to the stock pools.

The [numeric read experiments](NUMERIC-READS.md) measure private and
published operands, first publication and bounded arithmetic sequences.
