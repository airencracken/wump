# wump

Stackful coroutines and parallel execution for Perl 5, inspired by Go's tasks
and channels. Wump combines a standalone C runtime with an experimental Perl
5.42.2 fork on Linux x86-64. Acts share one interpreter and compiled code,
with separate execution state for supported paths.

The project is a parallel preview. General Perl/XS compatibility, ordinary
stock-Perl performance and standalone deployment remain unfinished.

## Current status

| Area | Working today | Remaining work |
| --- | --- | --- |
| Tasks | Stackful C tasks; Perl closures on multiple slots; channels, wait groups, yielding and compute checkpoints | Native core language surface and broader execution-context coverage |
| Perl state | Audited stacks, pads, exceptions, captures, localization and shared-value paths | Remaining interpreter globals, magic, weak references and XS/compiler boundaries |
| XS and modules | Audited native entries, guarded UTF-8 conversion, and tested JSON::PP/Carp paths across acts | Broader module audits, runtime loading and native affinity |
| I/O | C epoll sockets/pipes and explicit blocking-call handoff; a tested Mojolicious fixture | General Perl I/O integration and transparent native-call handling |
| Performance | Verified comparisons against stock Perl, forks, ithreads and Go, with saved regression baselines | Lower ordinary-Perl and task overhead, cheaper spawn, larger-scale validation |
| Deployment | A private interpreter build | Static application bundles, dependency tooling and portability |

See the [design](DESIGN.md) for the goals and architecture. The
[compatibility reference](docs/COMPATIBILITY.md) and
[invariants](docs/INVARIANTS.md) define supported boundaries; passing selected
tests does not establish general CPAN compatibility or thread safety.

## Build and run

The C runtime requires GCC or Clang with C11 support, GNU Make, pthreads and
GNU `timeout`:

```sh
make
make test
./build/hello
```

Build the private Perl fork separately. Source acquisition verifies the pinned
release archive; this does not replace system Perl.

```sh
make perl-fetch
make perl-build
make perl-test
WUMPPROCS=4 build/perl/perl-5.42.2/perl \
	-Ibuild/perl/perl-5.42.2/lib -Iperl/lib examples/tasks.pl
```

Use `PERL_TARBALL=/path/to/perl-5.42.2.tar.xz` with `make perl-build` when the
archive is already available. `PERL_JOBS=4` controls compilation. Run Perl
build/test targets serially against a generated tree.

## Perl tasks

```perl
use v5.42;
use Wump;

my $results = chan(4);
for my $number (1..4) {
	act { $results->send($number * $number) };
}
say scalar $results->recv for 1..4;
```

`use Wump` runs top-level Perl as the main act. `WUMPPROCS` selects execution
slots and defaults to one. `act` spawns a closure; channels copy scalars and
preserve reference identity. Main return ends the runtime, so applications
must receive results or explicitly wait for registered work. An uncaught act
exception stops the process; `eval` catches exceptions within an act.

Bare `yield` and imported `act`, `chan`, `sleep` and `sel` compile to native core
operations in `use Wump` scope. Qualified task/constructor calls and custom wrappers retain
compatibility dispatch. Channel `send`, `recv` and `close` resolve methods
normally, then enter the core directly for the original methods. Overrides
retain ordinary dispatch. Wait groups still use functions.
`sel` chooses one channel operation, with optional timeout and done-channel
cancellation. The design's full block syntax and deployment tool are pending. See the
[Perl integration reference](docs/PERL-INTEGRATION.md) for APIs, examples,
localization, memory rules and explicit restrictions.

The optional [Mojolicious dashboard](examples/mojo/README.md) exercises bounded
jobs, HTTP/WebSocket progress and shutdown on one/four slots.

## Performance matrix

The [direct Perl comparison](docs/PERL-COMPARISON.md) measures the dashboard
analyzer with fresh and reused workers. The [interpreter follow-up](docs/PERL-HOT-PATH.md)
cut median batch time by 21% in paired runs with four reused workers.
The [ordinary execution split](docs/ORDINARY-CORE.md) cut 7.8%
from the inactive interpreter's time, which remains 42% above stock on
the 20-pass batch. Four active workers beat sequential stock Perl,
but forks and ithreads still take about half as long as Wump. Run
`make bench-analysis-check` with the matched stock interpreter to check
all three controls.

The [array lifetime study](docs/ARRAY-LIFETIMES.md) measures creation,
reference copies, reads and release. With four workers on the larger array
workload, whole-process time fell from 224 to 151 ms. Sequential Perl took
165 ms, forks 70 ms and ithreads 83 ms.

[Sharing numeric reads](docs/NUMERIC-READS.md) reduced four-worker
arithmetic work time by 16.7%. Single additions still cost slightly
more. Forks and ithreads remain faster on all three measured workloads.

The matrix requires Go 1.21 or later. Go is a reference point. Progress is
measured against previous Wump captures, without requiring a fixed Go speed
ratio. The matrix covers ordinary operations
and coroutine primitives, retaining unsupported cells and every raw sample.

```sh
make bench-matrix STOCK_PERL=/absolute/path/to/stock/perl
make bench-matrix-check \
	MATRIX_BASELINE=/path/to/compatible/earlier-capture.json
```

The default columns are sequential stock Perl, stock Perl forks and ithreads
on one/two/four workers, Wump unused or on one/two/four slots, and Go on
one/two/four slots. Work and whole-process timing stay separate.
Coroutine-only fixtures are N/A for stock Perl, forks and ithreads. The checker
flags regressions
against the saved baseline; it never turns unsupported work into a fast result.
The [current matrix](bench/operation-matrix-current.md) includes fork and
ithread controls. JSON work takes 48.50/42.35/40.49 microseconds on one/two/four
executors, about 1%/4%/4% less than the preceding build.
The [default regression check](bench/operation-matrix-check.txt) passes with
its existing baseline. The [benchmark guide](docs/BENCHMARKS.md) records
comparison results, workload definitions and the
[three optimization lanes](docs/BENCHMARKS.md#three-optimization-lanes).
JSON scaling and ordinary active Perl overhead remain substantial gaps.
Use a local baseline when your machine, CPU mask or controls differ.

## Development references

- [C runtime and lifetime rules](docs/RUNTIME.md), [public header](runtime/include/wump.h)
- [Perl APIs and implementation details](docs/PERL-INTEGRATION.md)
- [Tests, sanitizers and known tooling failures](docs/VALIDATION.md)
- [Benchmark workloads and regression checks](docs/BENCHMARKS.md)
- [Execution and memory invariants](docs/INVARIANTS.md), [state inventory](docs/state-inventory.tsv)
- [Architecture and milestones](DESIGN.md)

Build products stay under `build/`. Keep fork changes in the tracked patch
sources under `perl/`; `make clean` removes generated source trees and binaries.
