#!/usr/bin/env perl
# Run from the project root after building tests/perl/root-fixture.pl.
use v5.42;
use strict;
use warnings;
use lib 'bench/lib';
use Wump::BenchMatrix qw(validate_result);
use File::Basename 'dirname';
use Digest::SHA;
use JSON::PP;
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);

@ARGV == 4 or die "usage: perl $0 STOCK PREVIOUS CURRENT FIXTURE_DIR\n";
my %bin;
@bin{qw(stock previous current)} = @ARGV[0..2];
my $fixture = $ARGV[3];
delete @ENV{qw(PERL5LIB PERLLIB PERL5OPT PERL_UNICODE PERL_HASH_SEED PERL_PERTURB_KEYS PERLIO)};
$ENV{LANG} = $ENV{LC_ALL} = 'C';
my $encoder = JSON::PP->new->canonical;
sub digest ($file) {
	open my $in, '<', $file or die "$file: $!";
	my $hash = Digest::SHA->new(256)->addfile($in)->hexdigest;
	close $in or die $!;
	return $hash;
}

my $worker = 'bench/matrix-worker.pl';
my %hash = map { $_ => digest($bin{$_}) } keys %bin;
my $worker_hash = digest($worker);
my $probe = <<'PERL';
use v5.42;
use JSON::PP;
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);
BEGIN { CLOCK_MONOTONIC() }
my ($mode, $n) = @ARGV;
my $operand = 7;
if ($mode ne 'stock') {
	die "expected one slot" unless Wump::execution_slots() == 1;
	RootFixture::scalar_publish(\$operand) if $mode eq 'published';
	die "unexpected publication" if !!Wump::is_shared(\$operand) != ($mode eq 'published');
}
my ($single, $chain) = (0, 0);
my $start = clock_gettime(CLOCK_MONOTONIC);
for my $i (0..$n - 1) { $single += $operand }
my $middle = clock_gettime(CLOCK_MONOTONIC);
for my $i (0..$n - 1) { $chain += (($i + $operand) % 97 + $operand) % 19 + $operand }
my $end = clock_gettime(CLOCK_MONOTONIC);
print encode_json({single => $single, chain => $chain, iterations => $n,
	single_ns => ($middle - $start) * 1e9 / $n, chain_ns => ($end - $middle) * 1e9 / $n});
PERL

sub sample ($op, $n, $id, $run) {
	my ($build, $variant) = split m{/}, $id;
	my $path = $bin{$build};
	my $slots = Wump::BenchMatrix::slots($variant);
	local $ENV{WUMPPROCS} = $slots || 1;
	local $ENV{WUMP_MATRIX_MODE} = $slots ? (split /-/, $variant)[0] : 'plain';
	local $ENV{WUMP_MATRIX_SLOTS} = $slots;
	my @args;
	if ($op eq 'probe') {
		push @args, '-Iperl/lib', "-I$fixture", '-MWump', '-MRootFixture' if $build ne 'stock';
		push @args, '-e', $probe, $variant, $n;
	} else {
		@args = ($worker, $op, $n, 8);
	}
	my $start = clock_gettime(CLOCK_MONOTONIC);
	open my $in, '-|', 'timeout', '90', $path, '-I' . dirname($path) . '/lib', @args or die $!;
	my $out = do { local $/; <$in> };
	close $in or die "$op $id failed ($?)";
	my $elapsed = clock_gettime(CLOCK_MONOTONIC) - $start;
	my $r = decode_json($out);
	if ($op eq 'probe') {
		my $period = 0;
		$period += 7 + (($_ + 7) % 19) for 0..96;
		die "invalid probe" unless $r->{single} == $n * 7 && $n % 97 == 0
			&& $r->{chain} == $period * ($n / 97) && $r->{iterations} == $n
			&& $r->{single_ns} > 0 && $r->{chain_ns} > 0;
	} else {
		validate_result($r, $op, $variant, $n, 8);
		die "invalid time" unless $r->{wall_seconds} > 0 && $r->{wall_seconds} <= $elapsed;
	}
	return {run => $run, operation => $op, build => $build, variant => $variant,
		process_seconds => $elapsed, result => $r};
}

my @rows;
for my $op (qw(probe arithmetic arrays hashes)) {
	my $n = $op eq 'probe' ? 970000 : $op eq 'arithmetic' ? 250000 : 25000;
	my @order = $op eq 'probe'
		? qw(stock/stock previous/private current/private previous/published current/published)
		: qw(stock/stock previous/wump-4 current/wump-4 stock/fork-4 stock/ithreads-4 previous/wump-1 current/wump-1);
	my $count = @order;
	for my $run (1..2 * $count) {
		push @rows, sample($op, $n, $_, $run) for @order;
		push @order, shift @order;
		@order = reverse @order if $run == $count;
	}
}
for my $key (keys %bin) { die "binary changed" unless digest($bin{$key}) eq $hash{$key} }
die "worker changed" unless digest($worker) eq $worker_hash;
print $encoder->encode({builds => \%hash, worker => $worker_hash}), "\n" or die $!;
for my $row (@rows) { print $encoder->encode($row), "\n" or die $! }
