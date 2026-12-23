#!/usr/bin/env perl
use v5.42;
use strict;
use warnings;
use FindBin;
use lib "$FindBin::Bin/../perl/lib", "$FindBin::Bin/../examples/mojo/lib";

BEGIN {
	my $mode = $ARGV[0] // '';
	if ($mode eq 'wump') {
		require Wump;
		Wump->import;
	} else {
		eval 'sub act :prototype(&); sub chan :prototype(;$); 1' or die $@;
	}
	require threads if $mode eq 'ithreads';
	if ($mode eq 'fork' || $mode eq 'ithreads') {
		require Storable;
		require Socket;
		require IO::Handle;
		$SIG{PIPE} = 'IGNORE';
		require POSIX if $mode eq 'fork';
	}
}
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);
use WumpDemo::Analysis qw(lines analyze_chunk reference);
BEGIN { CLOCK_MONOTONIC() }

my ($mode, $workers, $jobs, $passes) = @ARGV;
@ARGV == 4 && $mode =~ /\A(?:stock|unused|fork|ithreads|wump)\z/
	&& $workers =~ /\A[1-9][0-9]*\z/ && $workers <= 64
	&& $jobs =~ /\A[1-9][0-9]*\z/ && $jobs <= 256 && $jobs >= $workers
	&& $passes =~ /\A[1-9][0-9]*\z/ && $passes <= 100
	or die "usage: analysis-worker.pl MODE WORKERS JOBS PASSES\n";
my $serial = $mode eq 'stock' || $mode eq 'unused';
die "serial mode requires one worker\n" if $serial && $workers != 1;
die "wrong interpreter for $mode\n"
	if !!defined(&Wump::_enable) != !!($mode eq 'wump' || $mode eq 'unused');
die "wrong executor count\n" if $mode eq 'wump' && Wump::execution_slots() != $workers;

# Use the dashboard's Unicode input and worker algorithm. Both batches
# cross the same boundary with complete input strings and result maps.
my $text = "INFO Caf\x{e9} cafe\x{301} Stra\x{df}e cache hit\nWARN can't can\x{2019}t cache miss\n" x 64;
my @batches;
for my $round (0, 1) {
	my @parts;
	for my $id (1..$jobs) {
		# A stale or swapped map must fail even with a fresh job ID.
		my $tag = $round * $jobs + $id;
		my $input = $text =~ s/cache hit/cache hit$tag/r;
		push @{$parts[($id - 1) % $workers]}, [$tag, $input, $passes];
	}
	push @batches, \@parts;
}

sub analyze ($part) {
	my @results;
	for my $request (@$part) {
		my ($id, $input, $repetitions) = @$request;
		push @results, [$id, analyze_chunk(lines($input), $repetitions, sub { 0 })];
	}
	return \@results;
}

# Use the same framed transport for both stock pools. Each worker has
# its own full-duplex socket, with one outstanding request at a time.
sub serve ($socket) {
	my $ok = eval {
		for (1..2) {
			my $part = Storable::fd_retrieve($socket);
			Storable::store_fd(analyze($part), $socket) or die "write results: $!\n";
		}
		1;
	};
	warn $@ unless $ok;
	close $socket or die "close worker socket: $!\n";
	return $ok ? 1 : 0;
}

my (@pool, @children, @threads);
sub start_pool () {
	return if $serial;
	for (1..$workers) {
		if ($mode eq 'wump') {
			my ($input, $output) = (chan(1), chan(1));
			act {
				for (1..2) { $output->send(analyze(scalar $input->recv)) }
			};
			push @pool, [$input, $output];
			next;
		}
		socketpair(my $parent, my $child, Socket::AF_UNIX(), Socket::SOCK_STREAM(), 0)
			or die "socketpair: $!\n";
		$parent->autoflush(1);
		$child->autoflush(1);
		if ($mode eq 'fork') {
			my $pid = fork();
			defined $pid or die "fork: $!\n";
			if (!$pid) {
				close $parent or POSIX::_exit(1);
				close $_ or POSIX::_exit(1) for @pool;
				POSIX::_exit(serve($child) ? 0 : 1);
			}
			push @children, $pid;
		} else {
			push @threads, threads->create(\&serve, $child);
		}
		push @pool, $parent;
		close $child or die "close worker endpoint: $!\n";
	}
}

sub submit ($parts) {
	return analyze($parts->[0]) if $serial;
	for my $i (0..$#pool) {
		if ($mode eq 'wump') { $pool[$i][0]->send($parts->[$i]) }
		else { Storable::store_fd($parts->[$i], $pool[$i]) or die "write jobs: $!\n" }
	}
	my @results;
	for my $peer (@pool) {
		my $part = $mode eq 'wump' ? $peer->[1]->recv : Storable::fd_retrieve($peer);
		push @results, @$part;
	}
	return \@results;
}

my (@times, @responses);
my $start = clock_gettime(CLOCK_MONOTONIC);
my $ok = eval {
	start_pool();
	for my $batch (@batches) {
		push @responses, submit($batch);
		my $end = clock_gettime(CLOCK_MONOTONIC);
		push @times, $end - $start;
		$start = $end;
	}
	1;
};
my $error = $ok ? '' : $@ || "worker failure\n";
if ($mode eq 'fork' || $mode eq 'ithreads') {
	for my $socket (@pool) {
		shutdown $socket, 2 if !$ok;
		close $socket or $error ||= "close parent socket: $!\n";
	}
	for my $pid (@children) {
		if (waitpid($pid, 0) != $pid || $?) { $error ||= "fork worker failed\n" }
	}
	for my $thread (@threads) {
		my $success = eval { $thread->join };
		$error ||= "ithread worker failed\n" if !$success || $thread->error;
	}
}
die $error if length $error;

my $base = reference($text, $passes);
$base->{counts}{hit} -= $passes;
for my $round (0, 1) {
	my %seen;
	for my $row (@{$responses[$round]}) {
		my ($id, $got) = @$row;
		die "wrong or repeated job\n" unless defined($id) && $id =~ /\A[1-9][0-9]*\z/
			&& $id > $round * $jobs && $id <= ($round + 1) * $jobs && !$seen{$id}++;
		my $expected = {%$base, counts => {%{$base->{counts}}, "hit$id" => $passes}};
		for my $field (qw(lines words)) {
			die "wrong $field\n" unless $got->{$field} == $expected->{$field};
		}
		for my $field (qw(counts levels)) {
			my ($have, $want) = ($got->{$field}, $expected->{$field});
			die "wrong $field keys\n" unless keys(%$have) == keys(%$want);
			for my $key (keys %$want) {
				die "wrong $field count\n" unless exists $have->{$key} && $have->{$key} == $want->{$key};
			}
		}
	}
	die "missing jobs\n" unless keys(%seen) == $jobs;
}
printf "%s %d %d %d %.9f %.9f\n", $mode, $workers, $jobs, $passes, @times;
