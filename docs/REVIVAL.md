# Where to change the Perl core first

The [parallel implementation and results](EXECUTION-CONTEXT.md) follow
up on the first experiment below. The four-slot call loop gained 3.58×
in throughput. Dashboard performance stayed flat.

Keep one interpreter and shared code. Prototype **one execution context per
act, selected at call boundaries**. Measure it first on subroutine calls.
Make private message data the second experiment. The scheduler already runs
independent work on multiple cores. The costs below apply even to programs
with no work to schedule.

## What a direct execution context could buy

The [current bridge](../DESIGN.md#51-athx-becomes-the-task) redirects 63
fields through [generated accessors](../perl/apply.pl). A single call can
select the task many times across the stack, pad, argument and scope helpers.
Even in an ordinary program, inlined accessors test the sticky activation
flag. Specializing a few opcodes leaves the rest of that call path intact.

The following medians are ns per operation across five rotated runs. The
[matrix worker](../bench/matrix-worker.pl) ran its eight jobs sequentially
in the root interpreter or the main act. Both configurations use the same
job loop, with no child scheduling or result channels. Each sample passed
the matrix result validator. Wump here includes the private hash experiment.

| Operation | Stock | Wump unused | Direct unused | Main act | Direct main | Direct main with plain SV counts |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Calls | 152 | 513 | 288 | 827 | 534 | 530 |
| Arrays | 347 | 986 | 723 | 1949 | 1524 | 1500 |
| Hash updates | 247 | 684 | 458 | 953 | 687 | 699 |
| Regex | 549 | 1075 | 773 | 1617 | 1228 | 1171 |
| JSON | 6120 | 20420 | 12074 | 48947 | 37160 | 37078 |

The direct control compiled the 63 task field accessors to return root field
addresses and aborted on child activation. The main act already uses those
fields. The allocator, explicit task checks, publication, hash key protection
and guarded Perl APIs remained in place. A second diagnostic also substituted
plain scalar head counts in the C core and rejected multiple slots. Both
controls are disposable single-thread experiments. Neither is safe to use as
a parallel interpreter. The branch retains atomic counts and task selection.

Direct access saved 27–44% unused and 22–35% in the main act, including any
compiler optimizations enabled by removing the checks. This is an estimate
of opportunity. A real context pointer costs something to pass, and child
acts need their own storage. Even the direct control takes about six times
stock for active JSON. Plain counts moved the main-act medians by less than
5% either way. These runs say little about atomic contention between cores.

## Why a private hash could scale backwards

The compiled keys of a private hash can be published through a CV pad. In a
four-slot profile of the original hash fixture, about 70% of sampled cycles
included `pp_multideref`. The shared-element probe copied the key before
discovering that the hash was private. Ordinary lookup then acquired another
pin on the same key. These operations contended on interpreter metadata.

Commit `2669fc4` reuses the short reader protocol to compare interned keys
for existing private entries. The [invariants](INVARIANTS.md#values-access-and-reclamation)
describe exclusions and fallback. The unmodified matrix hash worker, eight
jobs of 50,000 updates each, gave these five-run medians.

| Work ns per update sequence | One slot | Four slots |
| --- | ---: | ---: |
| Original Wump | 4024 | 4521 |
| Private hash experiment | 1005 | 283 |

Sequential stock took 239 ns and four stock forks took 75 ns. Almost 16×
higher four-slot throughput on this fixture still leaves Wump behind both.
This result depends on repeated hits with interned keys. It gives no reason
to expect similar gains on dynamic keys, shared containers or whole services.

## Where data becomes shared matters

The [dashboard CPU workload](../bench/mojo-jobs.pl) runs eight 128-line jobs,
20 passes and four workers. The dispatcher normally sends arrays of lines.
In a diagnostic variant it joined each chunk into one newline-terminated
string and the recipient split it back into private lines. This includes the
cost of joining and splitting. Every sample verified all eight job summaries.
Medians below are milliseconds from nine rotated runs, excluding HTTP.

| Interpreter and payload | One slot | Four slots |
| --- | ---: | ---: |
| Original, array | 465 | 288 |
| Original, text | 419 | 235 |
| Hash change, array | 466 | 294 |
| Hash change, text | 422 | 238 |

The hash change produced no service improvement. An earlier five-run check
also moved the four-slot median the wrong way, from 284 to 301 ms. Ranges
overlapped. Changing where the lines were built saved about 19% at four slots
on both interpreters. Message shape, allocation and publication all changed.
This experiment does not isolate their individual costs.

As a cross-check, eight acts ran the same analyzer on whole jobs with no
dispatcher, polling, cancellation work or collector. At four slots, creating
the lines in the worker took 121 ms versus 167 ms when capturing the arrays
from the parent. Sequential stock took 136 ms and the inactive fork took
260 ms. These five-run medians cover the analyzer only. They show where
parallel work can beat one stock process and how easily that gain disappears.

## A bounded redesign

1. **Pass the context once.** Start with native call entry, argument binding
   and return. Give the root and child acts the same execution-state layout.
   Pass its pointer through the internal call helpers, keeping a link to the
   owning interpreter. Keep allocator lookup tied to the current executor
   after migration. Preserve the public interpreter and XS boundary during
   this test. Compare inactive, main-act and child calls against the table.
   Test nested callbacks, custom opcode hooks, activation inside a callback,
   exceptions, migration and multiple embedded interpreters. Expand only if
   callers outside the isolated loop also benefit.
2. **Separate immutable metadata from mutable values.** Interned keys and
   prepared call targets are good candidates. Cache only identities with a
   proven lifetime and invalidation rule. Profile the per-call metadata lock
   in [callee resolution](../perl/parallel.pl) separately from task selection.
   Keep logical writer exclusion and lifetime protection on mutable values.
3. **Make private message handling explicit.** Compare receiver-built data
   with a bounded transfer of a freshly constructed buffer. Preserve reference
   identity on existing channels. A scalar reference count of one cannot
   establish that no aliases, borrows or native pointers exist in its graph.
   Test aliases, cancellation, failed sends, destruction and retained memory
   before considering any implicit transfer.

Measure each change against stock, the frozen Wump build and the verified
dashboard backend. Keep the ordinary Perl acceptance criterion and the
existing regression budget. A faster isolated operation alone is insufficient
to land a redesign.

## Scope and reproduction notes

Linux x86-64, Ryzen 7 PRO 4750U, CPUs 0,2,4,6 on distinct physical cores,
GCC 14.2.1, Perl 5.42.2 with threads, multiplicity, 64-bit integers and
`-O2`. The original interpreter was freshly built at `20890d2`. The direct
controls used copies of the patched source tree. Main-only iterations per job
were 50,000 calls, 20,000 arrays, 30,000 hashes, 20,000 regexes and 1,000 JSON
encodes. Work timing excludes process startup. The local evidence directory
`build/checkpoint-revive-2669fc4/` contains the runners, diagnostic diffs,
raw samples, profiles and validation logs. The tracked performance baselines
are unchanged.

Both clean revisions completed a smaller matrix of three runs, 5,000
iterations and eight jobs (462 observations each). All 82 supported Wump
work and process medians passed the existing +10% budget. Four-slot string
work rose 7.44%, channels 4.12% and JSON 3.66%. These short runs do not
replace the default five-run comparison at 50,000 iterations.

The C and Perl project suites, context and legacy differentials, and matrix
tests passed. The new native fixture failed on the original build at the
private lookup and passed after the change. Scoped ASan and TSan runs
covered active dispatch, hash key temporaries, element publication and the
four-slot hash worker. The initial ASan build reported leaks in the miniperl
smoke check with default teardown. The documented separate ASan build passed.
With full teardown and leak detection enabled, both that smoke check and the
four-slot hash worker passed. Full upstream and whole-project sanitizer
runs remain outside this experiment.
