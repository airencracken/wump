#!/usr/bin/env perl
use v5.42;
use strict;
use warnings;
use FindBin;
use lib "$FindBin::Bin/../perl/lib";
BEGIN {
	if (($ARGV[0] // '') eq 'active') {
		require Wump;
		Wump->import;
	}
}
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);
use JSON::PP ();
BEGIN { CLOCK_MONOTONIC() }

my ($mode, $size, $batches) = @ARGV;
@ARGV == 3 && $mode =~ /\A(?:stock|unused|active)\z/
	&& $size =~ /\A[1-9][0-9]*\z/ && $size <= 65536
	&& $batches =~ /\A[1-9][0-9]*\z/ && $batches <= 1000
	or die "usage: array-lifetimes.pl stock|unused|active SIZE BATCHES\n";
die "wrong interpreter for $mode\n" if !!defined(&Wump::_enable) != !!($mode ne 'stock');
die "expected one execution slot\n" if $mode eq 'active' && Wump::execution_slots() != 1;

# Separate the lifetime phases by holding a batch live. Keep the outer
# slots allocated between phases. The ring below exercises steady reuse.
my (%seconds, @held, @copies);
my $checksum = 0;
for my $batch (1..$batches) {
	my $start = clock_gettime(CLOCK_MONOTONIC);
	for my $i (0..$size - 1) {
		$held[$i] = [];
	}
	$seconds{empty} += clock_gettime(CLOCK_MONOTONIC) - $start;
	die "wrong empty array\n" unless @held == $size && !@{$held[-1]};
	undef $_ for @held;

	$start = clock_gettime(CLOCK_MONOTONIC);
	for my $i (0..$size - 1) {
		my $x = $i + $batch;
		$held[$i] = [$x, $x + 1, $x + 2, $x + 3];
	}
	$seconds{construct} += clock_gettime(CLOCK_MONOTONIC) - $start;
	$start = clock_gettime(CLOCK_MONOTONIC);
	for my $i (0..$size - 1) {
		$copies[$i] = $held[$i];
	}
	$seconds{copy_ref} += clock_gettime(CLOCK_MONOTONIC) - $start;
	$start = clock_gettime(CLOCK_MONOTONIC);
	undef $_ for @held;
	$seconds{drop_ref} += clock_gettime(CLOCK_MONOTONIC) - $start;

	my $sum = 0;
	$start = clock_gettime(CLOCK_MONOTONIC);
	for my $value (@copies) {
		$sum += $value->[0] + $value->[1] + $value->[2] + $value->[3];
	}
	$seconds{index} += clock_gettime(CLOCK_MONOTONIC) - $start;
	die "copied values changed\n" unless $sum == $size * (2 * ($size - 1) + 4 * $batch + 6);
	$checksum += $sum;
	$start = clock_gettime(CLOCK_MONOTONIC);
	undef $_ for @copies;
	$seconds{drop_last} += clock_gettime(CLOCK_MONOTONIC) - $start;
	die "retained a slot\n" if grep { defined } @held, @copies;
}
my $units = $size * $batches;
my ($sum, @ring) = (0);
my $start = clock_gettime(CLOCK_MONOTONIC);
for my $i (0..$units - 1) {
	my $x = $i % 97;
	my $value = [$x, $x + 1, $x + 2, $x + 3];
	$ring[$i % 32] = $value;
	$sum += $value->[0] + $value->[1] + $value->[2] + $value->[3];
}
$seconds{ring} = clock_gettime(CLOCK_MONOTONIC) - $start;
my $tail = $units % 97;
die "ring values changed\n" unless $sum == 6 * $units + 4 * (int($units / 97) * 4656 + $tail * ($tail - 1) / 2);
print JSON::PP->new->canonical->encode({mode => $mode, size => 0 + $size, batches => 0 + $batches,
	checksum => $checksum + $sum, ns => {map { $_ => $seconds{$_} * 1e9 / $units } keys %seconds}}), "\n";
