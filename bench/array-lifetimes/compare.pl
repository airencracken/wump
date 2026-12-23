#!/usr/bin/env perl
# Run from the checkout root so both builds use the same workers.
use v5.42;
use strict;
use warnings;
use lib 'bench/lib';
use Wump::BenchMatrix qw(validate_result);
use JSON::PP;
use File::Basename 'dirname';
use Digest::SHA;
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);

@ARGV == 3 or die "usage: perl $0 STOCK PREVIOUS CURRENT\n";
my %bin;
@bin{qw(stock previous current)} = @ARGV;
delete @ENV{qw(PERL5LIB PERLLIB PERL5OPT PERL_UNICODE PERL_HASH_SEED PERL_PERTURB_KEYS PERLIO)};
$ENV{LC_ALL} = $ENV{LANG} = 'C';

sub digest ($file) {
	open my $in, '<', $file or die "$file: $!";
	my $id = Digest::SHA->new(256)->addfile($in)->hexdigest;
	close $in or die $!;
	return $id;
}

my @workers = qw(bench/matrix-worker.pl bench/array-lifetimes.pl);
my @files = (values %bin, @workers);
my %start = map { $_ => digest($_) } @files;
my @samples;
my ($size, $batches) = (4096, 32);
my $checksum = 0;
for my $b (1..$batches) {
	for my $i (0..$size - 1) {
		$checksum += 4 * ($i + $b) + 4 * ((($b - 1) * $size + $i) % 97) + 12;
	}
}

sub measure ($run, $id, $iterations) {
	my ($role, $variant) = split m{/}, $id;
	my $binary = $bin{$role};
	my $slots = $iterations ? Wump::BenchMatrix::slots($variant) : 1;
	local $ENV{WUMP_MATRIX_MODE} = $iterations
		? ($variant =~ /^(wump|fork|ithreads)-[14]$/ ? $1 : 'plain') : $variant;
	local $ENV{WUMP_MATRIX_SLOTS} = $slots;
	local $ENV{WUMPPROCS} = $slots || 1;
	my @args = $iterations ? ('bench/matrix-worker.pl', 'arrays', $iterations, 8)
		: ('bench/array-lifetimes.pl', $variant, $size, $batches);
	my $t = clock_gettime(CLOCK_MONOTONIC);
	open my $in, '-|', 'timeout', '90', $binary, '-I' . dirname($binary) . '/lib', @args or die $!;
	my $out = do { local $/; <$in> };
	close $in or die "$id failed ($?)";
	my $elapsed = clock_gettime(CLOCK_MONOTONIC) - $t;
	my $r = decode_json($out);
	$r->{process_seconds} = $elapsed;
	if ($iterations) {
		validate_result($r, 'arrays', $variant, $iterations, 8);
		die "invalid wall time" unless $r->{wall_seconds} > 0 && $r->{wall_seconds} <= $elapsed;
	} else {
		die "bad phase data" unless $r->{mode} eq $variant && $r->{size} == $size
			&& $r->{batches} == $batches && $r->{checksum} == $checksum;
		for (qw(construct empty index copy_ref drop_last drop_ref ring)) {
			die "bad phase $_" unless $r->{ns}{$_} > 0;
		}
	}
	push @samples, {run => $run, build => $role, variant => $variant, result => $r};
}

# Give each variant every starting position. Reverse the second phase sweep.
for my $n (0, 5000, 50000) {
	my @order = $n
		? qw(stock/stock previous/wump-4 current/wump-4 stock/fork-4 stock/ithreads-4
			previous/wump-1 current/wump-1 previous/wump-unused current/wump-unused)
		: qw(stock/stock previous/unused current/unused previous/active current/active);
	for my $run (1..($n ? 9 : 10)) {
		measure($run, $_, $n) for @order;
		push @order, shift @order;
		@order = reverse @order if !$n && $run == 5;
	}
}
die "binary or source changed" if grep { digest($_) ne $start{$_} } @files;
my %builds = map { $_ => $start{$bin{$_}} } keys %bin;
print JSON::PP->new->canonical->pretty->encode({
	builds => \%builds, workers => {map { $_ => $start{$_} } @workers}, samples => \@samples
}) or die $!;
