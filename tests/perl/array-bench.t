use v5.42;
use strict;
use warnings;
use Test::More;
use JSON::PP 'decode_json';
use File::Basename 'dirname';

my ($private, $stock) = @ARGV;
local $ENV{WUMPPROCS} = 1;
sub run ($bin, @args) {
	open my $in, '-|', $bin, '-I' . dirname($bin) . '/lib', 'bench/array-lifetimes.pl', @args or die $!;
	my $text = do { local $/; <$in> };
	close $in;
	return ($?, $text);
}

for my $mode (qw(stock unused active)) {
	my $bin = $mode eq 'stock' ? $stock : $private;
	for my $size (1, 33, 97) {
		my ($status, $output) = run($bin, $mode, $size, 3);
		is($status, 0, "$mode size $size completes") or next;
		my $row = decode_json($output);
		my $sum = 0;
		for my $i (0..3 * $size - 1) {
			my $x = $i % $size + 1 + int($i / $size);
			$sum += $x + $_ + $i % 97 + $_ for 0..3;
		}
		is($row->{checksum}, $sum, 'both loops include every array');
		is_deeply([sort keys %{$row->{ns}}], [qw(construct copy_ref drop_last drop_ref empty index ring)],
			'each phase has a timing');
	}
}
for my $bad ([$private, 'stock', 1, 1], [$stock, 'unused', 1, 1],
	[$private, 'unused', 0, 1], [$private, 'unused', 1, 1001]) {
	my ($status, $text) = run(@$bad);
	ok($status && !($status & 127), 'bad identity or dimensions rejected');
	is($text, '', 'invalid run emits no measurements');
}
done_testing;
