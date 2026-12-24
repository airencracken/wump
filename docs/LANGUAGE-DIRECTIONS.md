# From a shell pipeline to a deployed service

Perl was the glue of the early internet. It's still a language to reach for
when two programs almost fit together. Go is the one I'd reach for to build
the service that eventually replaces the pipeline. I'd like to see how much
of that gap one language could cover.

There are two things worth doing here. One is giving existing Perl 5 programs
real concurrency. The other is building a language I'd enjoy using at both
ends of that trip, even if I'm its only user. They might lead to different
projects. This is an open question. Wump's [current design](../DESIGN.md)
still pursues the first.

## Where would I have to rewrite it?

Someone asks how many log lines there are at each severity.

```sh
perl -ne '$n{/\b(ERROR|WARN|INFO|DEBUG)\b/ ? $1 : "OTHER"}++; END { print "$_ $n{$_}\n" for sort keys %n }' app.log
```

Tomorrow a second script needs the same rule. Give the interesting part a
name and a test. A line mentioning both WARN and ERROR counts once, under
whichever appeared first.

```perl
use v5.42;

sub level ($line) {
	my ($level) = $line =~ /\b(ERROR|WARN|INFO|DEBUG)\b/;
	return $level // 'OTHER';
}
```

Eventually there's an HTTP endpoint, large uploads and impatient clients.
Now the service needs bounded queues, workers with private counts, a way to
stop work when a client disconnects, explicit errors and a single executable
to ship. I'd happily write that plumbing. I'd like to keep the parsing code
and its tests. The [demo analyzer](../examples/mojo/lib/WumpDemo/Analysis.pm)
already uses this rule alongside Unicode word counting and cancellation.

The reverse trip matters too. When a production count looks wrong, can I run
the service's actual classifier over a few lines in a pipe?

That suggests a design rule. Let the command line supply the input loop,
the current record and the output stream. Keep those conveniences out of
the classifier's calling convention. In the service, a worker can pass a
line directly and get a value back. The one-liner can be clever and the
request handler can be boring.

## Three directions

### Keep changing the Perl 5 core

The original bet is that a working application could add an `act` around
existing code, keep its modules and let the interpreter worry about running
it on another core. Today's
[compatibility limits](COMPATIBILITY.md) show how far it has to go.

Take the [publication example](../examples/publication.pl). The sender
keeps a reference to a hash. After synchronization it sees the increment
made through the received reference. Silently copying the hash or giving the
receiver exclusive ownership would change the answer. The interpreter also
has to account for aliases that magic or an XS extension might expose.
Getting that right while keeping ordinary single-threaded Perl cheap is
an interesting enough problem to pursue for its own sake.

### Start a small Perl descendant

This feels like the easier way to get a useful first version. We could
choose what crosses a channel, when a value becomes shared and what native
code may retain. For example, a worker could explicitly hand off its final
counts and give up access. We'd still have to define what happens to other
references and what a cancelled send leaves behind.

I'd steal a little from each of these tools.

| Influence | What I'd keep |
| --- | --- |
| grep and sed | Filter or edit a stream with a pattern and very little setup. |
| awk | Make records, fields and end-of-input totals easy. |
| Perl | Sigils, context, regex captures, closures, `$_`, `local` and a useful `-e`. |
| C | A small set of building blocks with costs I can reason about. |
| Go | Cheap concurrent work, channels, explicit error handling, straightforward service code and one binary. |
| Raku | Gradual typing, with signatures and constraints where they earn their keep. |

The expensive part comes when the little language needs Unicode, a debugger,
an HTTP stack and a replacement for the one CPAN module the script depends
on. A quick start says very little about the cost of getting to the service.

### Treat Perl as a compatibility target

Keep writing Perl and compile a useful subset separately. Start with one
worker. Run unsupported code in Perl, or explain precisely why the worker
can't be compiled. This could also leave room for opt-in syntax shared with
a new language through a common intermediate representation.

The hard part is the boundary. If the worker calls back into Perl for every
match, or converts an entire hash twice per request, the cost could eat the
gain. Falling back after a partial update must never count a line twice.
We can test that boundary before building two front ends.

## What should the compiler emit?

This choice cuts across the three directions. Generating C would let us
reuse [Wump's runtime](RUNTIME.md) and keep experimenting with scheduling.
Generating Go could give us its scheduler, networking and deployment tools.
Either way we'd have to implement the source language's value and regex
semantics. Compiling and linking a fresh binary for every `-e` could make
even a very fast program feel slow. An interpreter for the same operations
is worth considering if startup dominates. A handwritten Go service would
help us measure the cost of those semantics and the effort of a rewrite.

## Let the profiler make the case for types

The one-liner should work without declarations. Inferring an integer from
what a variable holds today should leave it free to hold a string tomorrow.
An explicit integer constraint would be a promise the programmer chose.
Even a proven integer tells us nothing about who else can change it.

For `$counts{$word}++`, can the compiler prove the counts are private?
Can it specialize the increment while preserving the first increment of a
missing key? Would a typed hash or a different accessor help? I'd like the
compiler to do some of the work I'd otherwise do with NYTProf. Point at the
line, explain what prevented the optimization, suggest the smallest edit
and estimate its effect on the whole request from a measured trial. Say
when there's too little evidence to give a number.

## A cheap way to learn something

Try the classifier and word counter from the demo as one experiment. Keep
the same fixtures from stdin through the HTTP handler. Check mixed levels,
Unicode normalization, the distinct-word limit and cancellation. Record
which lines needed changing and which Perl behavior we had to give up.

Measure cold startup for the pipe, then throughput, tail latency and memory
under load. Compare with stock Perl, fork and ithread pools and handwritten
Go. The [operation matrix](../bench/operation-matrix-current.md) gives a
reason to measure both ends. Wump's four-slot regex result beat sequential
Perl there, while its hash operations took over 18 times as long.

Then try using it for a week. Did I reach for it at the shell? When the
script grew, was there a point where I wanted to start over in Go? That's
the point worth studying next.
