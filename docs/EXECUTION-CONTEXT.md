# Passing execution state through Perl calls

The [follow-up on scalar ownership](SCALAR-OWNERSHIP.md) tested the
publication and read paths identified here. It cut four-executor backend
time from 310 to 131 ms in a new paired comparison.

The first parallel implementation is in `d41b0e1`, based on `e9bd761`.
Both builds include the [private hash change](REVIVAL.md). The root-only
diagnostic in that report cannot run child acts. These measurements use
the normal scheduler and the same shared interpreter for all acts.

## What changed

[The generator](../perl/context.pl) gives the root interpreter and child
tasks a common view of 35 fields through `comppad`. It reserves space for
interleaved shared fields, which still use the interpreter. Compile-time
checks compare every direct field offset with the native interpreter.
The main act uses the interpreter's existing storage. Child acts have their
own copies. This changes the private task layout. Rebuild any XS code that
includes the private headers.

The dispatcher selects a base pointer once and passes it alongside
`aTHX` to native entry, argument binding, return and multideref. It also
passes it into the block and subroutine context helpers and return-stack
adjustment. The generator takes these bodies from the patched Perl sources.
A replaced opcode address still gets control. Other native and XS callers
keep their ordinary Perl entry points. An act keeps its execution base
through a yield. Stack addresses can still change on growth, and allocator
and reader state must follow the destination executor.

[Parallel call resolution](../perl/core/wump_memory.c#L394) previously
took the metadata writer lock on every call. That also disrupted the
warmup needed for adjacent arithmetic. The new code uses one short read
for the callable and its possible referent, ending before callbacks.
A logical writer can outlive the lock. On conflict we release the read
and retry under the mutex to determine ownership. Calls by a foreign
act fail until release. The previous build ran the conflicting call in
the [regression test](../tests/perl/active.t). We also avoid a shared-value
lookup on a fresh mortal copy of a pad temporary.

## Measurement

Median wall ns per operation across five rotated runs on CPUs 0, 2, 4
and 6. Each worker used eight jobs. The [matrix worker](../bench/matrix-worker.pl)
checks the result of each job, and the runner validated each observation
against the matrix schema. The call loop includes argument arithmetic,
a signature, addition inside the subroutine, return and accumulation.
Four-slot numbers measure throughput across all workers.

| Operation | Stock | Unused before | Unused after | One slot before | One slot after | Four slots before | Four slots after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Calls | 152 | 525 | 296 | 775 | 590 | 745 | 208 |
| Hash updates | 242 | 688 | 527 | 972 | 855 | 279 | 254 |
| Arrays | 347 | 970 | 884 | 2020 | 1917 | 792 | 756 |
| JSON | 6111 | 20423 | 17754 | 49204 | 47788 | 46707 | 46395 |

Each job ran 50,000 call or hash iterations, 20,000 array iterations or
1,000 JSON iterations. A separate main-act control ran the call jobs
sequentially without spawning or collecting child results. Its median
fell from 817 to 571 ns. The unused and main-act results approach the
previous root-only diagnostic of 288 and 534 ns.

Four slots now deliver 2.84 times the throughput of one on the call loop.
The old build delivered 1.04 times. The remaining stock gap is substantial.
Even four slots take 37% longer per operation than one stock process.

An intermediate build with direct field access alone improved the unused
and single-slot call loop but barely moved four-slot throughput. With the
additional changes to callee resolution, mortal handling and GV/CV lookup,
the four-slot improvement reached 3.58 times. This comparison does not
isolate the contribution of each change. In separate cycle profiles of the
four-slot loop, pthread mutex acquisition and the metadata write lock
accounted for 7.5% and 4.7% of self samples before. Neither reached 1%
afterward. The native test also counts mutex calls directly and requires
zero on warmed, uncontended snapshots.

## What still costs time

[The dashboard backend](../bench/mojo-jobs.pl) verified eight jobs with
20 passes and four workers on each run. One slot took 462 ms before and
458 ms after. Four slots took 341 and 344 ms. The ranges overlap.
The application has no clear win. Four-slot JSON barely changed either.

In a separate four-slot dashboard profile at 100 passes, 23% of sampled
cycles included `pthread_mutex_lock`, 28% included `pp_match` and 12%
included `Perl_wump_pv_encoded`. These stacks overlap. JSON also showed
mutex acquisition on 20% of sampled stacks. Call dispatch alone cannot
explain these costs.

The next experiment should measure a worker constructing and scanning its
own input alongside a worker scanning the same data received from another
act. Count publication lookups and scalar read claims in each run. Test
whether private inputs can avoid registry access during regex matching
and encoding. Retain the existing rules for published, aliased and magical
values. Require a dashboard gain before extending the optimization.

## Verification and limits

The runtime and Perl suites, stock context and legacy comparisons, matrix
tests and a separate 217-assertion callee differential passed. A fresh
5.42.2 build passed 2,190 assertions in 15 upstream files covering calls,
signatures, methods, dereferencing, recursion and control flow. The full
upstream suite remains untested. ASan and TSan each covered ordinary
and active dispatch, callees, hash-key temporaries, element publication
and a parallel call loop. Leak detection with full teardown also passed
on that loop. These were focused sanitizer runs.

The smaller clean matrix comparison **failed** its existing +10% budget
on five of 82 checks. Each revision ran three rotations of 5,000
iterations and eight jobs. All failures were at four slots. A follow-up
alternated the binaries in nine pairs on the same CPUs and used the same
worker, iteration count and validation. Positive changes mean slower.

| Four-slot check | Matrix | Alternating pairs |
| --- | ---: | ---: |
| UTF-8 work | +16.40% | −3.04% |
| UTF-8 process | +14.90% | −2.52% |
| JSON work | +17.17% | +1.39% |
| JSON process | +16.61% | +1.65% |
| Yield work | +73.40% | −2.98% |

At 200,000 yields the paired result was −2.82%. The large regressions
did not reproduce. Keep the original failure on record. The paired
checks cover only those workloads. A default-size matrix comparison
and broader application evidence are still needed before merging.
