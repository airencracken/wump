use strict;
use warnings;

# Both loops can call the same native bodies with an act-owned base pointer.
# Keep aTHX unchanged for callbacks, external calls and shared state.
my @hot = qw(entersub leavesub multideref);
my @args = qw(argcheck argdefelem argelem);
my @direct;

sub execution_layout {
	my ($intrp, $types, $vars) = @_;
	my %task = map { $_ => 1 } @$vars;
	my ($prefix) = $intrp =~ /^(PERLVAR\(I,\s*stack_sp,.*?^PERLVAR\(I,\s*comppad,[^\n]+)/ms
		or die "missing interpreter execution prefix\n";
	my $layout = '';
	for (split /\n/, $prefix) {
		# Keep the platform's conditional layout. Shared fields occupy the
		# same space but only have a meaningful value in the interpreter.
		if (/^#(?:if|else|endif)/) {
			$layout .= "$_\n";
		} elsif (/^PERLVAR/) {
			my ($name) = /^PERLVARI?\(I,\s*(\w+),/;
			defined $name && exists $types->{$name} or die "unknown prefix declaration: $_\n";
			my $member = $task{$name} ? "I$name" : "reserved_$name";
			push @direct, $name if $task{$name};
			$layout .= "\t$types->{$name} $member;\n";
		}
	}
	my $header = "struct wump_execution {\n$layout};\n";
	for my $op (@hot, @args) {
		$header .= "OP *Perl_wump_exec_$op(pTHX_ struct wump_execution *execution);\n";
	}
	$header .= "struct wump_perl_task {\n\tunion {\n\t\tstruct wump_execution execution;\n\t\tstruct {\n$layout\t\t};\n\t};\n";
	my %direct = map { $_ => 1 } @direct;
	return ($header, \%direct);
}

sub execution_macros {
	return join '', map { "#undef PL_$_\n#define PL_$_ (execution->I$_)\n" } @direct;
}

sub execution_cases {
	my ($next) = @_;
	my $cases = '';
	for my $op (@hot, @args) {
		# argelem's wrapper must handle reference counted stacks itself.
		$cases .= "#ifndef PERL_RC_STACK\n" if $op eq 'argelem';
		$cases .= "        case OP_\U$op\E:\n"
			. "            $next = op->op_ppaddr == Perl_pp_$op\n"
			. "                ? Perl_wump_exec_$op(aTHX_ execution) : op->op_ppaddr(aTHX);\n"
			. "            break;\n";
		$cases .= "#endif\n" if $op eq 'argelem';
	}
	return $cases;
}

sub execution_helpers {
	my ($source, $hot) = @_;
	my $inline = read_file("$source/inline.h");
	my $helpers = '';
	for my $name (qw(gimme_V cx_pushblock cx_popblock cx_pushsub
			cx_popsub_common cx_popsub_args cx_popsub leave_adjust_stacks)) {
		my $code = $name eq 'leave_adjust_stacks' ? $hot : $inline;
		my ($type, $params, $body) = $code =~ /^([^\n]+)\nPerl_\Q$name\E\(pTHX(_ [^\n]+)?\)\n(\{.*?^\})\n/ms
			or die "missing execution helper $name\n";
		$type = 'static void' if $name eq 'leave_adjust_stacks';
		my $args = $params ? ", " . substr($params, 2) : '';
		$helpers .= "$type\nS_wump_exec_$name(pTHX_ struct wump_execution *execution$args)\n$body\n";
		if ($name eq 'gimme_V') {
			$helpers .= "#undef GIMME_V\n#define GIMME_V S_wump_exec_gimme_V(aTHX_ execution)\n";
		} else {
			$helpers .= "#undef $name\n#define $name(...) S_wump_exec_$name(aTHX_ execution, __VA_ARGS__)\n";
		}
	}
	return $helpers;
}

sub apply_execution {
	my ($source) = @_;
	for my $spec (['pp_hot', @hot], ['pp', @args]) {
		my ($unit, @ops) = @$spec;
		my $file = "$source/$unit.c";
		my $text = read_file($file);
		my $header = "wump_exec_$unit.h";
		my $calls = "/* Generated from the fully patched native bodies. Include last. */\n";
		$calls .= execution_macros();
		if ($unit eq 'pp_hot') {
			for my $name (@direct) {
				$calls .= "STATIC_ASSERT_DECL(offsetof(struct wump_execution, I$name) == offsetof(PerlInterpreter, I$name));\n";
			}
			$calls .= execution_helpers($source, $text);
		}
		for my $name (@ops) {
			my $sig = $name eq 'argelem' ? qr/PP_wrapped\(pp_argelem,[^{}]+?\)/ : qr/PP\(pp_\Q$name\E\)/;
			my ($body) = $text =~ /^$sig\n(\{.*?^\})\n/ms or die "missing execution opcode $name\n";
			$calls .= "OP *\nPerl_wump_exec_$name(pTHX_ struct wump_execution *execution)\n$body\n";
		}
		write_file("$source/$header", $calls);
		my $include = "#include \"$header\"\n";
		# Earlier upgrade stages may have appended another region. Keep
		# these macro overrides strictly after all public Perl code.
		$text =~ s/^\n\Q$include\E//m;
		write_file($file, "$text\n$include");
	}
}
1;
