# What the dashboard paid for recycled scalar addresses

This experiment continues the [execution-context work](EXECUTION-CONTEXT.md)
from `fac6856`. It changes the Perl fork's publication registry, scalar
read claims and borrowed storage accounting. The scheduler, dashboard,
channel semantics and worker count are unchanged.

## Diagnosis

The old 128 KiB filter remembered every scalar address that had ever
been announced. Each positive probe went to the shared registry under
a mutex. Perl aggressively reuses scalar heads. An address that once
held a message could turn thousands of future private scalar operations
into locked lookups. The previous index also ignored high address bits
that distinguish allocator arenas.

In an instrumented four-slot run of [the backend](../bench/mojo-jobs.pl)
with eight jobs and 20 passes, 603,181 of 607,507 mutation lookups
found no registration. Shared-state queries also acquired a second
recursive lock while already inside the registry mutex.

A separate counter intercepted calls to `pthread_mutex_lock` from
the main executable. Subtracting a one-pass run from a 20-pass run
estimates additional lock calls as the analysis workload grows. These
are acquisition attempts, including recursive calls. They do not measure
wait time. Timing trials ran without instrumentation.

| Stage | Additional mutex calls |
| --- | ---: |
| Execution-context baseline | 3,743,463 |
| Recycle filter bits | 1,761,380 |
| Announce registry reads and scalar claims | 508,082 |
| Include pin accounting | 15,804 |

## Changes and boundaries

1. **Reclaim the address bit on final unlink.** The index mixes in high
   address bits. Every node mapping to the same bit shares a bucket.
   First publication reserves a node before installing magic. Pending and
   rolled-back registrations keep their bit. With writers serialized,
   unlink scans only that bucket and clears the bit when its final occupant
   leaves. A positive probe still requires an authoritative lookup.
2. **Let readers share the registry.** After warmup an executor announces
   a short read using its existing numeric reader slot. Writers close the
   gate and drain those slots. A scalar read increments its logical claim
   before dropping the announcement. A writer may finish outside the gate,
   so a reader seeing the writer bit withdraws, locks and repeats the lookup
   before checking the owner. Cold probes, allocation failure and recursive
   metadata operations retain the mutex path.
3. **Keep borrowed storage alive across migration.** A capture allocates
   its cleanup token outside admission and checks membership again afterward.
   Concurrent pins use atomic counts. Writer exclusion still protects
   generation changes and retirement. A pin on the previous generation
   retains its storage without decrementing the current generation's count.
   The interpreter-wide count remains conservative. One long-lived pin can
   delay unrelated reclamation.

See [the memory invariants](INVARIANTS.md#values-access-and-reclamation)
and [the implementation](../perl/core/wump_memory.c). An unregistered
address alone cannot establish exclusive ownership. Implicit shared
globs and stashes retain their own classification checks.

## Performance

Seven rotated runs per configuration on CPUs 0, 2, 4 and 6. Each run
verified all eight jobs with 20 analysis passes and four worker acts.
The numbers measure the backend, including dispatch and collection.
They exclude HTTP and browser time.

| Backend | Median wall ms | Range in ms |
| --- | ---: | ---: |
| One executor before | 459.86 | 455.71–479.66 |
| One executor after | 425.98 | 423.93–445.96 |
| Four executors before | 309.66 | 289.92–324.48 |
| Four with filter changes | 181.58 | 173.89–190.82 |
| Four with filter and registry reads | 139.00 | 133.91–152.84 |
| Four with all changes | 131.27 | 127.79–142.51 |

Throughput on four executors rose **2.36×** over the previous build.
Scaling from one to four executors improved from 1.49× to 3.25×.
The final two ranges overlap. The filter and read changes account for
most of the improvement. The mutex count fell much further than wall time.

A diagnostic that sends text and splits lines inside workers took 240 ms
before and 115 ms after on four executors. That changes message shape
and allocation as well as publication. It remains a separate experiment.
With the dispatcher and collector removed, the same analysis on eight
whole jobs took 131 ms for published lines and 114 ms for worker-built
lines on the new four-slot build. One stock Perl process took 135 ms
for the same whole jobs. Only those last three numbers compare the
analyzer directly.

The [matrix worker](../bench/matrix-worker.pl) also ran five rotations
with eight jobs. Values below are median wall ns per operation. A
four-slot figure measures combined throughput across all workers.

| Work per job | Stock | Unused before | Unused after | One before | One after | Four before | Four after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 50,000 calls | 153 | 298 | 305 | 593 | 588 | 192 | 196 |
| 10,000 UTF-8 iterations | 538 | 1236 | 1249 | 2588 | 2512 | 3881 | 1985 |
| 1,000 JSON iterations | 6149 | 17732 | 17787 | 47994 | 46574 | 39755 | 35204 |

The call loop changed little. UTF-8 improved substantially but still
costs 3.7 times stock at four slots. JSON gained about 13% in four-slot
throughput and remains over five times slower than stock.

## Verification

The native tests failed on the respective preceding builds for recycled
addresses, warmed claims and pin accounting. The final tests cover
colliding registrations, pending and cleared states, recursive writers,
concurrent pin counts, conflicting mutations, migration and deferred
reclamation. Twelve repeated runs of the native reclamation and read
contention fixtures passed.

The project runtime, Perl, stock context and legacy comparisons and
benchmark tests passed. Thirty selected upstream files passed 5,441
assertions. Focused ASan and TSan runs passed the native memory, reader,
ownership and numeric admission fixtures, the Perl memory, retirement,
claim and element publication tests, four-slot JSON and the dashboard.
A separate four-slot run of the dashboard with full teardown and leak
detection passed. The full upstream and whole-project sanitizer suites
remain untested.

The clean three-run operation matrix used 5,000 iterations and eight
jobs on each revision. All 82 work and process checks passed the existing
+10% regression budget. The largest increase was 3.16% for unused string
process time. This is a smaller comparison than the default five runs
at 50,000 iterations.

## Next experiment

In a separate four-slot backend profile at 100 passes, `pp_match` appeared
on 29% of sampled stacks and `Perl_wump_pv_encoded` on 7%. The mutex
acquisition function dropped below the 1% reporting threshold. In JSON,
`wump_short_read_try` took 9% of self samples and `wump_local_find` took
5%. Stack percentages overlap.

Measure how often one native operation reclassifies the same scalar.
Start with the matching and encoding path for worker-built and published
lines. Try sharing one classification across adjacent callback-free
checks. Stop at any point that can invoke Perl, change the representation,
release the owner or move to another executor.
