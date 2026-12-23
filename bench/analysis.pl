#!/usr/bin/env perl
use v5.42;
use strict;
use warnings;
use FindBin;
use lib "$FindBin::Bin/lib";
use Wump::BenchMatrix 'median';
use Cwd 'abs_path';
use Digest::SHA 'sha256_hex';
use File::Basename 'dirname';
use File::Temp 'tempfile';
use Getopt::Long 'GetOptions';
use IPC::Open3 'open3';
use JSON::PP 'decode_json';
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC);

my $usage = "usage: perl $0 WUMP_PERL STOCK_PERL [--workers 4] [--jobs 8] [--passes 20] [--runs 10] [--require-win]\n";
my %params = (workers => 4, jobs => 8, passes => 20, runs => 10);
my $require_win;
GetOptions(\%params, qw(workers=i jobs=i passes=i runs=i), 'require-win' => \$require_win)
	&& @ARGV == 2 or die $usage;
for my $spec ([workers => 64], [jobs => 256], [passes => 100], [runs => 20]) {
	my ($key, $max) = @$spec;
	$params{$key} >= 1 && $params{$key} <= $max or die "invalid $key\n";
}
die "need at least one job per worker\n" if $params{jobs} < $params{workers};
die "need at least three runs for a win check\n" if $require_win && $params{runs} < 3;
delete @ENV{qw(PERL5LIB PERLLIB PERL5OPT PERL_UNICODE PERL_HASH_SEED PERL_PERTURB_KEYS PERLIO WUMPPROCS)};
$ENV{LANG} = $ENV{LC_ALL} = 'C';
my $worker = "$FindBin::Bin/analysis-worker.pl";
my $root = abs_path("$FindBin::Bin/..");

sub contents ($file) {
	open my $fh, '<', $file or die "$file: $!\n";
	local $/;
	return scalar <$fh>;
}

sub capture (@cmd) {
	my ($errors) = tempfile(UNLINK => 1);
	my ($in, $out);
	my $start = clock_gettime(CLOCK_MONOTONIC);
	my $pid = open3($in, $out, '>&' . fileno($errors), 'timeout', '180s', @cmd);
	close $in or die $!;
	my $text = do { local $/; <$out> };
	close $out or die $!;
	waitpid($pid, 0) == $pid or die $!;
	my $status = $?;
	my $elapsed = clock_gettime(CLOCK_MONOTONIC) - $start;
	seek $errors, 0, 0 or die $!;
	my $diagnostics = do { local $/; <$errors> };
	die "command failed ($status): @cmd\n$diagnostics$text" if $status || length $diagnostics;
	return wantarray ? ($text, $elapsed) : $text;
}

my (%builds, %commands);
for my $role (qw(wump stock)) {
	my $binary = abs_path(shift) // die "missing $role interpreter\n";
	die "invalid $role interpreter\n" unless -f $binary && -x $binary;
	$commands{$role} = [$binary, '-I' . dirname($binary) . '/lib'];
	my $config = decode_json(scalar capture(@{$commands{$role}}, '-MConfig', '-MJSON::PP', '-e',
		q{print JSON::PP::encode_json({version => "$^V", wump => defined(&Wump::_enable) ? 1 : 0,
		map {$_ => $Config::Config{$_} // ''} qw(archname cc gccversion ccflags ldflags lddlflags optimize usemultiplicity useithreads use64bitall)})}));
	die "wrong $role interpreter\n" unless $config->{version} eq 'v5.42.2'
		&& $config->{wump} == ($role eq 'wump' ? 1 : 0) && $config->{useithreads} eq 'define';
	die "instrumented interpreter\n" if join(' ', values %$config) =~ /-fsanitize|--coverage|-fprofile/;
	$builds{$role} = {path => $binary, sha256 => sha256_hex(contents($binary)), config => $config};
}
for my $key (keys %{$builds{stock}{config}}) {
	next if $key eq 'wump';
	die "mismatched Perl builds: $key\n" unless $builds{stock}{config}{$key} eq $builds{wump}{config}{$key};
}
chomp(my $revision = capture('git', '-C', $root, 'rev-parse', 'HEAD'));
my $dirty = capture('git', '-C', $root, 'status', '--porcelain');
my ($affinity) = contents('/proc/self/status') =~ /^Cpus_allowed_list:\s*(\S+)/m;
my ($cpu) = contents('/proc/cpuinfo') =~ /^model name\s*:\s*(.+)$/m;
die "CPU identity unavailable\n" unless $cpu && defined $affinity;
chomp(my $kernel = capture('uname', '-srmo'));
sub fixture_hash () {
	return sha256_hex(join '', map { contents($_) } $worker, $0, "$root/perl/lib/Wump.pm",
		"$root/examples/mojo/lib/WumpDemo/Analysis.pm", "$FindBin::Bin/lib/Wump/BenchMatrix.pm");
}
my $fixture = fixture_hash();

my @modes = qw(stock fork ithreads unused wump);
my (@samples, %summary);
for my $run (1..$params{runs}) {
	for my $mode (@modes) {
		my $role = $mode eq 'wump' || $mode eq 'unused' ? 'wump' : 'stock';
		my $workers = $mode eq 'stock' || $mode eq 'unused' ? 1 : $params{workers};
		local $ENV{WUMPPROCS} = $workers;
		my @args = ($mode, $workers, @params{qw(jobs passes)});
		my ($line, $seconds) = capture(@{$commands{$role}}, $worker, @args);
		my $prefix = join ' ', @args;
		my ($cold, $warm) = $line =~ /\A\Q$prefix\E (\d+\.\d+) (\d+\.\d+)\n\z/;
		die "invalid $mode observation\n" unless defined $warm && $cold > 0 && $warm > 0 && $seconds >= $cold + $warm;
		push @samples, {run => $run, mode => $mode, workers => $workers,
			first => 1000 * $cold, reused => 1000 * $warm, process => 1000 * $seconds};
	}
	push @modes, shift @modes;
}

die "benchmark changed during capture\n" unless $fixture eq fixture_hash();
for my $build (values %builds) {
	die "interpreter changed during capture\n" unless $build->{sha256} eq sha256_hex(contents($build->{path}));
}
my $pass = 1;
for my $metric (qw(first reused process)) {
	my %ms;
	for my $mode (@modes) {
		$ms{$mode} = median(map { $_->{$metric} } grep { $_->{mode} eq $mode } @samples);
	}
	my %beat = map { $_ => $ms{wump} < $ms{$_} ? JSON::PP::true : JSON::PP::false } qw(stock fork ithreads);
	my $win = !grep { !$_ } values %beat;
	$pass = 0 if !$win;
	$summary{$metric} = {median_ms => \%ms, beat => \%beat};
}
print JSON::PP->new->canonical->pretty->encode({
	schema => 'wump-analysis-v1', source => {revision => $revision, dirty => $dirty ? JSON::PP::true : JSON::PP::false,
		fixture_sha256 => $fixture}, machine => {affinity => $affinity, cpu_model => $cpu, kernel => $kernel},
	builds => \%builds, parameters => \%params,
	samples_ms => \@samples, summary => \%summary, beat_all => $pass ? JSON::PP::true : JSON::PP::false,
}) or die "write analysis report: $!\n";
exit($require_win && !$pass ? 1 : 0);
