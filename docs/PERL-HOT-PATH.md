# Interpreter cost on the dashboard analyzer

**Wump still loses to forks and ithreads.** The new interpreter cut
reused batch time by 21% against its predecessor when the two ran side
by side. Four workers still took twice as long as either stock pool.
Ordinary Perl execution on the inactive build remains 55% slower than
stock on this workload.

## Same-session comparison

The [previous measurement](PERL-COMPARISON.md) used an earlier session.
Parallel timings varied enough between sessions to warrant a second
control. We rebuilt the old interpreter from `4a5c6d4` and alternated
it with `47e6a1a` on the same host. Timings are median wall milliseconds
for eight jobs at 20 passes. The paired test used 12 rotations with the
two Wump builds adjacent, reversing their order on each rotation.
The pair rotated with stock, forks and ithreads. Both Wump builds ran
the unchanged [analysis worker](../bench/analysis-worker.pl).

| Workers | Timing | Previous Wump | New Wump | Stock | Forks | ithreads |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 4 | First | 116.03 | 92.86 | 133.37 | 40.97 | 53.58 |
| 4 | Reused | 120.73 | 95.21 | 132.93 | 47.94 | 47.62 |
| 4 | Process | 263.58 | 214.16 | 284.95 | 116.36 | 132.48 |
| 8 | First | 78.43 | 60.75 | 135.58 | 32.83 | 49.32 |
| 8 | Reused | 85.35 | 67.33 | 135.22 | 38.48 | 40.37 |
| 8 | Process | 193.91 | 156.54 | 290.47 | 97.32 | 127.29 |

On reuse, Wump beat both the earlier build and sequential stock Perl
in all 12 rotations at each worker count. It lost every rotation to
both stock pools.

## Standard comparison

The [standard driver](../bench/analysis.pl) ran ten rotations per
configuration. All four `--require-win` checks failed. The table gives
medians in milliseconds. Stock and unused are sequential. First includes
pool creation and collection. Reused measures a second batch. Process
includes both batches, launch, verification and teardown. The workload
uses the dashboard analyzer on whole jobs and excludes HTTP and the
dashboard's chunk dispatcher.

| Workers | Passes | Timing | Wump | Unused | Stock | Forks | ithreads |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 20 | First | 271.55 | 206.53 | 133.64 | 136.43 | 138.55 |
| 1 | 20 | Reused | 271.07 | 206.66 | 133.33 | 133.48 | 133.01 |
| 1 | 20 | Process | 568.53 | 433.61 | 285.05 | 296.52 | 298.51 |
| 4 | 20 | First | 88.88 | 206.18 | 132.69 | 41.29 | 53.16 |
| 4 | 20 | Reused | 96.78 | 205.31 | 132.81 | 44.36 | 47.15 |
| 4 | 20 | Process | 211.28 | 434.61 | 283.59 | 114.03 | 132.34 |
| 8 | 20 | First | 53.31 | 205.51 | 134.61 | 31.77 | 45.48 |
| 8 | 20 | Reused | 66.63 | 206.32 | 134.67 | 34.32 | 37.03 |
| 8 | 20 | Process | 147.76 | 433.64 | 289.50 | 94.71 | 123.67 |
| 4 | 1 | First | 6.49 | 10.82 | 7.02 | 5.25 | 12.47 |
| 4 | 1 | Reused | 5.68 | 10.77 | 6.98 | 4.05 | 3.58 |
| 4 | 1 | Process | 36.84 | 42.61 | 31.86 | 34.44 | 46.18 |

The earlier four-worker reused median was 98.44 ms. The new standalone
capture gave 96.78 ms. The old build measured 120.73 ms in the paired
session, so comparing just the two standalone medians understates the
change in this session. All captures used the same stock executable,
benchmark sources, workload sizes and affinity as their earlier controls.
See the [reproduction commands](PERL-COMPARISON.md#reproduce) and
[raw measurements](../bench/perl-hot-path/).

One active worker took 271.07 ms on reuse. Ideal four-way scaling
would give 67.77 ms. A 40 ms batch requires getting one worker below
160 ms at that scaling, plus headroom for parallel overhead. Even
inactive Wump takes over 205 ms. The next comparisons should isolate
the remaining inactive costs in calls, arrays and string handling
before adding more parallel machinery.

## Interpreter changes

The original inactive build spent time across regex execution, scope
cleanup, scalar access and dispatch. For example, on this x86-64 build
the regex capture push routine shrank from 1,264 bytes to 362
bytes. Stock compiled to 323 bytes. Sampling showed work in the
ownership checks even without
active acts. No single function accounted for the gap.

* [Native frames](../perl/context.pl) select the act's execution base on
  entry to match, capture push/pop, case folding, scope cleanup and
  warning checks. A nested callback can grow the stacks. The frame
  keeps the base, and subsequent field reads see the new storage.
* The [publication filter](../perl/core/wump_filter.h) lets a private
  PV read use Perl's cached string helper inline. Eligible mutations
  enter the patched implementation directly when the registry cannot
  contain the destination. Positive probes, including collisions,
  still go through the existing ownership checks. Mutable string
  conversion and metadata guards retain their original paths.
* The [task selector](../perl/apply.pl) on x86-64 ELF describes the
  specific TLS slot it reads to GCC and Clang. Adjacent field accesses
  can reuse the task until that slot may have changed. The load still
  uses the current thread's FS base. Allocator selection stays dynamic
  because the destination executor can change while an act is parked.

I also tried selecting the free list once per splice and using weaker
atomic stores for initial and final reference counts. Across seven
alternating runs that changed the one-worker median from 288.33 to
288.22 ms. The four-worker ranges overlapped. I dropped both changes.

## Verification

The [native scalar test](../tests/perl/read-cache.c) failed on the
previous build because private accesses entered the guarded paths.
It checks single evaluation and that an outstanding shared string
survives replacement. The [callback test](../tests/perl/regex-parallel.t)
grows the stack, yields during case folding, and checks capture
restoration after an exception. The [task test](../tests/perl/task-context.c)
switches between two children, another interpreter and the root.
Removing the TLS memory operand in a separate build made the test fail.
GCC and Clang passed the optimized test at `-O3 -fPIC`.

### Parallel startup race

ThreadSanitizer caught two acts entering `Perl_magic_existspack` while
checking named captures in separate matches. Perl's `SV_CONST(EXISTS)`
could lazily store two different pointers in the same interpreter slot.
Before the fix a deterministic startup probe also found the table
incomplete. [Parallel startup](../perl/core/wump_core.c) now calls
Perl's own initializer for all 35 tied method names before the executors
start. The patch generator checks the names against the pinned header's
slot count. The interpreter retains ownership through destruction.
Ordinary and single-slot execution keep lazy initialization.

The project runtime, Perl, stock context and legacy differentials,
state inventory, analyzer tests and dashboard CPU tests passed.
The selected upstream suite passed 548,693 tests across 172 scripts on
the task selector revision. The subsequent parallel startup fix was
tested in the project suite. It does not run in ordinary upstream scripts.
The parallel regex suite passed three consecutive runs with TSan.
The original AddressSanitizer build reported leaked allocations during
`miniperl` startup without full interpreter teardown. The rebuild and
focused tests passed with `PERL_DESTRUCT_LEVEL=2` and leak detection on.
Focused ASan and TSan coverage included native task switching, reader
contention, memory, ordinary Perl, the parallel regex suite and a short
four-worker analyzer run. The full upstream and whole-project sanitizer
suites were not run.

## Ordinary operations

The three-run matrix at 5,000 iterations and eight jobs passed all
82 comparable work and process checks under the existing +10% budget.
The [short comparison](../bench/perl-hot-path/short-check.txt) showed
four-slot JSON work **8.91% slower** against the earlier `de739b1`
capture. In six alternating pairs at the same size JSON took 38.76
microseconds per encoding before and 37.84 after. That difference
is too small to claim a reliable JSON gain.

A separate longer check ran the [matrix worker](../bench/matrix-worker.pl)
and its result validator for all eight ordinary operations. It used
four Wump slots, eight jobs and 50,000 iterations with the same binaries
as the paired analyzer comparison. Each of four rounds reversed the
order of the builds from the previous round. Values are median wall ns
per operation. This check omits coroutine primitives and the other
matrix columns. The full five-rotation matrix remains unmeasured on
the new build.

| Operation | Previous Wump | New Wump | Change in time |
| --- | ---: | ---: | ---: |
| arithmetic | 46.7 | 41.7 | -10.8% |
| calls | 208.9 | 192.6 | -7.8% |
| arrays | 613.9 | 533.6 | -13.1% |
| hashes | 281.5 | 216.6 | -23.0% |
| strings | 164.2 | 141.3 | -14.0% |
| regex | 530.7 | 414.2 | -21.9% |
| utf8 | 2081.8 | 2024.0 | -2.8% |
| json | 38287.5 | 35022.0 | -8.5% |
