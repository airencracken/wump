use v5.42;
use strict;
use warnings;
use Test::More;
use File::Temp qw(tempdir tempfile);
use File::Basename 'dirname';
use Cwd 'abs_path';
use IPC::Open3 'open3';
use JSON::PP 'decode_json';

@ARGV == 2 or die "usage: analysis-bench.t WUMP_PERL STOCK_PERL\n";
my ($wump, $stock) = map { abs_path($_) // die "$!" } @ARGV;
my @driver = ($^X, 'bench/analysis.pl', $wump, $stock);
my $scratch = tempdir(CLEANUP => 1);

sub run (@cmd) {
	my ($errors) = tempfile(UNLINK => 1);
	my ($in, $out);
	my $pid = open3($in, $out, '>&' . fileno($errors), 'timeout', '45s', @cmd);
	close $in or die $!;
	my $text = do { local $/; <$out> };
	close $out or die $!;
	waitpid($pid, 0) == $pid or die $!;
	my $status = $?;
	seek $errors, 0, 0 or die $!;
	my $diagnostics = do { local $/; <$errors> };
	return ($status, $text, $diagnostics);
}

for my $runs (2, 3) {
	my $gate = $runs == 3;
	my ($status, $output, $err) = run(@driver, '--workers', 2, '--jobs', 3, '--passes', 1,
		'--runs', $runs, $gate ? ('--require-win') : ());
	is $err, '', "quiet comparison over $runs runs";
	my $data = decode_json($output);
	is $data->{schema}, 'wump-analysis-v1', 'schema';
	is_deeply $data->{parameters}, {workers => 2, jobs => 3, passes => 1, runs => $runs}, 'work size';
	my @modes = qw(stock fork ithreads unused wump);
	my @samples = @{$data->{samples_ms}};
	is scalar @samples, 5 * $runs, 'one sample per mode per run';
	for my $run (1..$runs) {
		my @rows = grep { $_->{run} == $run } @samples;
		is_deeply [map { $_->{mode} } @rows], \@modes, "rotation $run";
		for my $row (@rows) {
			my $serial = $row->{mode} =~ /^(?:stock|unused)$/;
			is $row->{workers}, $serial ? 1 : 2, "$row->{mode} concurrency";
			ok $row->{first} > 0 && $row->{reused} > 0
				&& $row->{process} >= $row->{first} + $row->{reused}, 'both batches timed inside process';
		}
		push @modes, shift @modes;
	}
	my $win = 1;
	for my $metric (qw(first reused process)) {
		my %ms;
		for my $mode (@modes) {
			my @values = sort {$a <=> $b} map { $_->{$metric} } grep { $_->{mode} eq $mode } @samples;
			$ms{$mode} = $runs == 3 ? $values[1] : ($values[0] + $values[1]) / 2;
			cmp_ok abs($data->{summary}{$metric}{median_ms}{$mode} - $ms{$mode}), '<', 1e-6, "$mode $metric median";
		}
		for my $mode (qw(stock fork ithreads)) {
			my $beat = $ms{wump} < $ms{$mode} ? 1 : 0;
			is 0 + $data->{summary}{$metric}{beat}{$mode}, $beat, "$metric versus $mode";
			$win = 0 unless $beat;
		}
	}
	is 0 + $data->{beat_all}, $win, 'all three controls on every metric';
	is $status, $gate && !$win ? 256 : 0, 'status reflects requested gate';
}

sub rejected ($diagnostic, @cmd) {
	my ($status, $out, $err) = run(@cmd);
	ok $status && $status != 124 * 256, 'rejected without timeout';
	is $out, '', 'no partial result';
	like $err, $diagnostic, 'failure reason';
}
rejected(qr/at least three runs/, @driver, '--require-win', '--runs', 2);
rejected(qr/at least one job/, @driver, '--workers', 3, '--jobs', 2);
rejected(qr/invalid passes/, @driver, '--passes', 0);
rejected(qr/wrong wump interpreter/, $^X, 'bench/analysis.pl', $stock, $stock);

# Corrupt the worker's output before verification. Swapping two maps
# preserves all job IDs, totals, levels and the combined word counts.
open my $fh, '<', 'bench/analysis-worker.pl' or die $!;
my $source = do { local $/; <$fh> };
close $fh or die $!;
for my $fault (
	['pop @results;', qr/missing jobs/],
	['$results[1] = $results[0];', qr/repeated job/],
	['@results = ([$results[0][0], $results[1][1]], [$results[1][0], $results[0][1]]);', qr/wrong counts/],
	['$results[0][1]{levels}{INFO}++ if $results[0][0] > 2;', qr/wrong levels/],
) {
	my ($change, $reason) = @$fault;
	my $path = "$scratch/worker.pl";
	my $altered = $source;
	$altered =~ s/(?=return \\\@results;)/$change\n/ or die "missing result injection point\n";
	open my $out, '>', $path or die $!;
	print {$out} $altered or die $!;
	close $out or die $!;
	rejected($reason, $stock, '-I' . dirname($stock) . '/lib', '-Iexamples/mojo/lib', $path, 'stock', 1, 2, 1);
}
done_testing;
