# Can Wump beat stock Perl?

**The dashboard analyzer beats sequential Perl with four or eight slots.
Forks and ithreads still win by more than 2× on reused workers.** At each
of those worker counts, all ten 20-pass rotations gave the same ordering
between Wump and each control, including startup and whole-process time.
Neither parallel control lost a single 20-pass batch to Wump.

## Dashboard analyzer

Medians in milliseconds for eight complete jobs. Lower is better. Stock
and unused always run sequentially. Unused runs the modified interpreter
without activating Wump. The worker count applies to each parallel mode.

| Workers | Passes | Timing | Stock | Unused | Forks | ithreads | Wump |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 20 | First | 134.79 | 257.59 | 136.75 | 138.46 | 342.32 |
| 1 | 20 | Reused | 133.96 | 257.72 | 133.87 | 134.48 | 341.14 |
| 1 | 20 | Process | 287.29 | 538.06 | 297.18 | 299.37 | 708.21 |
| 4 | 20 | First | 133.60 | 257.56 | 40.84 | 47.98 | 99.52 |
| 4 | 20 | Reused | 134.54 | 258.17 | 41.20 | 39.73 | 98.44 |
| 4 | 20 | Process | 287.01 | 538.28 | 107.93 | 117.87 | 224.51 |
| 8 | 20 | First | 134.30 | 260.24 | 32.20 | 42.76 | 64.85 |
| 8 | 20 | Reused | 133.99 | 260.01 | 30.45 | 30.56 | 69.24 |
| 8 | 20 | Process | 285.99 | 544.48 | 91.71 | 110.43 | 162.10 |
| 4 | 1 | First | 7.06 | 13.38 | 5.44 | 12.54 | 7.57 |
| 4 | 1 | Reused | 6.98 | 13.38 | 3.99 | 3.97 | 6.67 |
| 4 | 1 | Process | 32.19 | 48.89 | 34.38 | 46.61 | 40.68 |

At one pass, Wump beat new ithreads in all ten rotations and lost to
reused ithreads in all ten. Its small reused advantage over sequential
Perl held in only six rotations.

**The next target is the cost of one worker.** One Wump worker took
341.14 ms on the reused 20-pass batch. Dividing by four gives 85.29 ms
with ideal linear scaling, still well above 39.73 ms. At that scaling,
matching the faster pool requires about 159 ms for one worker. Even
the inactive interpreter took 257.72 ms. First measure the extra cost
of matching and Unicode handling with Wump inactive, then isolate what
activation adds. This estimate assumes unchanged work per job.

### What was timed

The [worker](../bench/analysis-worker.pl) runs the dashboard's
[Unicode analysis](../examples/mojo/lib/WumpDemo/Analysis.pm) on 128 lines
per job. One token carries a unique job number. After both batches, each
process checks IDs, totals, every word count and every level against the
reference. The test uses whole jobs and excludes HTTP, chunk dispatch,
progress and cancellation. The [earlier dashboard timings](SCALAR-OWNERSHIP.md)
include different work.

Each fresh process preloads dependencies and prepares both inputs.
First measures pool creation, submission, work and result collection.
Reused measures another batch on that pool. Process measures both batches
together with launch, loading, preparation, verification and teardown.
The two serial modes call the analyzer directly. Parallel modes assign
jobs round-robin and send one batch of strings per worker, returning
complete maps. Stock forks and ithreads use Storable over socket pairs.
Wump uses buffered channels between acts. Other transports may change
the comparison.

## Ordinary Perl operations

Median work in wall ns per operation across eight jobs, with 50,000
iterations each and five rotated runs. Parallel modes use four workers
and include creation and collection. The [matrix](BENCHMARKS.md#common-operation-matrix)
also measures three coroutine primitives without stock equivalents.

| Operation | Stock | Unused | Forks | ithreads | Wump |
| --- | ---: | ---: | ---: | ---: | ---: |
| Arithmetic | 38.3 | 35.8 | 18.2 | 50.7 | 46.5 |
| Calls | 151.8 | 305.7 | 50.1 | 83.2 | 187.2 |
| Arrays | 345.7 | 896.3 | 105.6 | 136.9 | 557.4 |
| Hashes | 243.4 | 524.5 | 74.6 | 107.5 | 253.2 |
| Strings | 134.0 | 253.6 | 44.6 | 80.4 | 161.5 |
| Regex | 549.1 | 1108.4 | 164.2 | 195.7 | 478.9 |
| UTF-8 | 535.0 | 1246.1 | 159.1 | 189.0 | 1928.4 |
| JSON | 6119.0 | 18000.5 | 1763.8 | 1827.1 | 36439.3 |

Wump beat sequential Perl on regex and ithreads on arithmetic. No
operation beat forks. Including process startup removes the arithmetic
win. All 82 comparable work and process checks passed against the
[prior capture](../bench/operation-matrix-current.json). The older
default anchor passed 78 checks and lacks two- and four-slot JSON timings.

## Reproduce

Use the [matched threaded stock build](BENCHMARKS.md#stock-control)
and run from the repository root. Both interpreters were Perl 5.42.2
built with GCC 14.2.1 and `-O2`. This host has an AMD Ryzen 7 PRO 4750U.
The four-CPU mask selects one hardware thread per physical core on four
cores. The eight-worker run extends that mask to all eight cores.

```sh
stock="$PWD/build/stock/perl/perl-5.42.2/perl"
wump="$PWD/build/perl/perl-5.42.2/perl"
make bench-analysis-test STOCK_PERL="$stock"
taskset -c 0,2,4,6 make bench-matrix STOCK_PERL="$stock"
taskset -c 0,2,4,6 perl bench/analysis.pl "$wump" "$stock" --require-win
```

The [driver](../bench/analysis.pl) rotates all five modes through every
position twice by default. Use `--workers 1` or `--passes 1` for the
diagnostics, and `--workers 8` with affinity `0,2,4,6,8,10,12,14` for
eight workers. The driver emits JSON with raw observations and medians.
With `--require-win` it exits 1 after emitting the report unless Wump
strictly beats all three stock medians on all three timings. This is
a comparison of observed medians on one host. Small gaps need repeat
measurements. All four captures failed that bar.

The [raw captures](../bench/perl-comparison/) include the operation
matrix at `7a2bf33` and the four analyzer reports at `9dc61ac` named
by worker count and passes. Both interpreter hashes match across all
five captures. The checked-in regression baselines are unchanged.
