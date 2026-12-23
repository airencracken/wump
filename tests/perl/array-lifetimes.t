use v5.42;
use strict;
use warnings;
use Test::More;
use lib 'tests/perl/lib';
use WumpTest ();

for my $mode ('ordinary', 'active') {
	local $ENV{WUMPPROCS} = 1;
	my $setup = $mode eq 'ordinary' ? 'use Wump ();' : 'use Wump;';
	WumpTest::check_program($setup . q{
		use RootFixture;
		sub first ($ref) { my $x = $ref->[0]; return $x }
		my ($low, $high) = (-9223372036854775807 - 1, 18446744073709551615);
		my $values = [$low, $high, 0, $high, undef, "001"];
		$low = $high = 1;
		die "signed copy" unless first($values) == -9223372036854775807 - 1;
		die "unsigned copy" unless "$values->[1]" eq '18446744073709551615';
		$values->[1]--;
		die "alias" unless $values->[3] == 18446744073709551615;
		die "mixed values" if defined($values->[4]) || $values->[-1] ne '001';
		{ local $values->[0] = 77; die "local" unless first($values) == 77 }
		die "restore" unless first($values) < 0;
		delete $values->[0];
		die "hole materialized" if defined(first($values)) || exists $values->[0];
		$values->[0] = 31;
		RootFixture::scalar_publish($values);
		die "unpublished array" unless Wump::is_shared($values);
		die "published load" unless first($values) == 31;
		$values->[0] = {child => []};
		die "published store" unless Wump::is_shared(first($values)->{child});
		die "lifetime pin" if RootFixture::memory_stats()->[0];
		print "array copies and lifetimes preserved\n";
	}, 0, qr/\Aarray copies and lifetimes preserved\n\z/, "$mode signed and unsigned copies, aliases, holes, localization and publication");

	WumpTest::check_program($setup . q{
		package Fetch {
			sub TIEARRAY { bless {count => 0}, shift }
			sub FETCH { my ($self, $key) = @_; ++$self->{count}; die "fetch failed\n" if $key; 42 }
		}
		package Over {
			use overload '@{}' => sub { [73] }, fallback => 1;
		}
		sub read_first ($v) { my $x = $v->[0]; return $x }
		tie my @tied, 'Fetch';
		my $ref = \@tied;
		die "missed magic" unless read_first($ref) == 42 && tied(@tied)->{count} == 1;
		eval { my $lost = [99, $ref->[1], 77] };
		die "bad exception" unless $@ eq "fetch failed\n";
		die "extra fetch" unless tied(@tied)->{count} == 2;
		die "lost overload" unless read_first(bless [], 'Over') == 73;
		die "recovery" unless read_first([11, 22]) == 11;
		print "native fallbacks preserved\n";
	}, 0, qr/\Anative fallbacks preserved\n\z/, "$mode tied, throwing and overloaded reads retain Perl behavior");
}

done_testing;
