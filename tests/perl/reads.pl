use strict;
use warnings;
use Config;
use Cwd 'abs_path';
use Text::ParseWords 'shellwords';

@ARGV == 2 or die "usage: $0 SOURCE BUILD\n";
my ($source, $build) = map { abs_path($_) // die "$_: $!\n" } @ARGV;
for my $spec (['read-cache', 'c'], ['read-cache', 'c++'], ['readers', 'c'], ['read-claims', 'c']) {
	my ($fixture, $language) = @$spec;
	my $target = "$build/$fixture" . ($language eq 'c++' ? '-cpp' : '');
	my @probe = $fixture eq 'read-cache'
		? ('-DWUMP_ACCESS_PROBE', map { "-Wl,--wrap=Perl_wump_$_" } qw(pv pv_encoded mutation_begin)) : ();
	my @command = ($language eq 'c++' ? shellwords($ENV{CXX} // 'c++') : shellwords($Config{cc}), shellwords($Config{ccflags}),
		'-O2', '-g', '-pthread', @probe, "-I$source", '-x', $language, "tests/perl/$fixture.c", '-x', 'none',
		"$source/libperl.a", shellwords($Config{ldflags}), shellwords($Config{perllibs}), '-o', $target);
	system @command;
	$? == 0 or die "$fixture failed to compile: $?\n";
	system 'timeout', '90s', $target;
	$? == 0 or die "$fixture failed: $?\n";
}
