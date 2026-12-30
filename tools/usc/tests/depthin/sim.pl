# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# sim.pl WxH S T F C P PCF COPY.code ONE.code TWO.code: see check.sh. Prints the state and "ok", or what is wrong.
use strict;
my ($size, $s, $t, $f, $c, $p, $pcf, @code) = @ARGV;
# SGX_DEPTH_PCF unset (check.sh PCF_UNSET): the driver's default form, SGX_DEPTH_PCF_VAL_DEFAULT, which filters
my ($PCF_UNSET, $PCF_DEFAULT_FORM) = ('-', 2);
my $form = $pcf eq $PCF_UNSET ? $PCF_DEFAULT_FORM : $pcf;
my ($w, $h) = split /x/, $size;
my @size = ($w, $h);
my @wrap = ($s, $t); # 0 clamp, 1 repeat, 2 mirror
# the reference and the coordinate's span and start: depthin's, or SIM_REF, SIM_SPAN and SIM_START (the pcf case's); SIM_POINTS coordinates (10)
my ($BLOCK, $Z24_MAX, $POINTS) = (32, 16777215, $ENV{SIM_POINTS} // 10);
my ($REF, $SPAN, $START) = ($ENV{SIM_REF} // 0.5, $ENV{SIM_SPAN} // 4, $ENV{SIM_START} // -1.5);
my $name = join ' ', $size, qw(clamp repeat mirror)[$s, $t], (qw(nearest linear))[$f],
	$c < 0 ? 'none' : (qw(never less equal lequal greater notequal gequal always))[$c], $p ? 'proj' : 'plain', $pcf eq $PCF_UNSET ? 'pcf unset' : $pcf ? "pcf$pcf" : 'one', defined $ENV{SIM_REF} ? "ref $REF" : ();

sub f32 { unpack 'f<', pack 'f<', $_[0] }
sub bits { unpack 'V', pack 'f<', $_[0] }
# pixel (x, y)'s depth: 24 bits of a hash, one in eight of them the compare's reference
sub z24 { my ($x, $y) = @_; my $k = (($y * 4099 + $x) * 2654435761) % 4294967296;
	return ($k >> 7) % 8 ? $k >> 8 : 8388608 }
sub depth { f32(z24(@_) / $Z24_MAX) }
sub texel { my ($i, $n, $wrap) = @_;
	return $i < 0 ? 0 : $i >= $n ? $n - 1 : $i if $wrap == 0;
	return $i % $n if $wrap == 1;
	$i %= 2 * $n;
	return $i < $n ? $i : 2 * $n - 1 - $i }
sub fl { my $i = int $_[0]; $i > $_[0] ? $i - 1 : $i }
# what a read at (u, v) puts in its registers: the copy's bytes as F32, or the stored word
sub fetch { my ($way, $u, $v, $ret) = @_;
	if (!$way) {
		$ret == 12 or die "the copy's read returns $ret\n";
		my $z = z24(map { texel(fl(($u, $v)[$_] * $size[$_]), $size[$_], $wrap[$_]) } 0, 1);
		return map { bits(($z >> 8 * $_ & 255) / 255) } 0 .. 3;
	}
	$ret == 0 or die "the read in place returns $ret\n";
	my $across = int(($w + $BLOCK - 1) / $BLOCK);
	my $per = $way;
	my ($iw, $ih) = ($BLOCK * $BLOCK * $per, int(($across * int(($h + $BLOCK - 1) / $BLOCK) + $per - 1) / $per));
	my ($x, $y) = ($u * $iw, $v * $ih);
	# (the texture unit rounds: a coordinate must be well inside its texel)
	for ($x, $y) { my $in = $_ - fl($_); $in > 0.25 && $in < 0.75 or die sprintf "coordinate %.4f is near a texel's edge\n", $_ }
	($x, $y) = (fl($x), fl($y));
	$x >= 0 && $x < $iw && $y >= 0 && $y < $ih or die "texel $x, $y of ${iw}x$ih\n";
	my $word = $y * $iw + $x;
	my ($block, $in) = (int($word / $BLOCK ** 2), $word % $BLOCK ** 2);
	return bits(depth($block % $across * $BLOCK + $in % $BLOCK, int($block / $across) * $BLOCK + int($in / $BLOCK)));
}

my @prog;
for my $k (0 .. 2) {
	open my $d, '<', ($code[$k] =~ s{([^/]*)$}{text.$1}r) or die;
	my @l = <$d>; close $d;
	open my $o, '<', "$code[$k].consts" or die;
	my @sa = map { /^65535 (\d+) \d+ (\d+)/ ? "sa$1=$2" : () } <$o>; close $o;
	push @prog, {way => $k, text => \@l, sa => \@sa, dir => $code[$k] =~ s{/[^/]*$}{}r};
}
# the registers $out after the lines
sub sim { my ($g, $lines, $in, @out) = @_;
	my $n = "$g->{dir}/run";
	open my $o, '>', "$n.text" or die; print $o @$lines; close $o;
	if (!-e "$n.sh") { open $o, '>', "$n.sh"; print $o "#!/bin/sh\ncat $n.text\n"; close $o; chmod 0755, "$n.sh" }
	open my $r, '-|', 'env', 'USSE_SIM_B3_AS_SA=1', 'python3', '-I', $ENV{SIM}, $code[$g->{way}], @$in, @{$g->{sa}}, '--disasm', "$n.sh", '-o', join(',', @out)
		or die;
	my $got = join ' ', <$r>; close $r;
	my @v = map { hex } $got =~ /o\d+ (?:=\s*)?(0x[0-9a-f]+)/g;
	@v >= @out or die "the simulator: $got\n";
	return @v }
sub run { my ($g, @in) = @_;
	my @l = @{$g->{text}};
	for my $i (0 .. $#l) {
		$l[$i] =~ /^smp\.2d (r|pa)(\d+), (r|pa)(\d+), \S+(?: \[h12_15=(\d+)\S*\])?/ or do { die "$l[$i]" if $l[$i] =~ /^smp/; next };
		my ($db, $dn, $cb, $cn, $ret) = ($1, $2, $3, $4, $5 // 0);
		my ($u, $v) = map { unpack 'f<', pack 'V', $_ } sim($g, [@l[0 .. $i - 1], "or o0, $cb$cn, #0\n", "or o1, $cb" . ($cn + 1) . ", #0\n"], \@in, 'o0', 'o1');
		my $k = 0;
		$l[$i] = join '', map { "limm $db" . ($dn + $k++) . ", #$_\n" } fetch($g->{way}, $u, $v, $ret);
	}
	return (sim($g, [grep { !/^wdf/ } @l], \@in, 'o0'))[0] }

sub cmp1 { my $d = shift;
	return $d if $c < 0;
	return (0, $REF < $d, $REF == $d, $REF <= $d, $REF > $d, $REF != $d, $REF >= $d, 1)[$c] ? 1 : 0 }

srand 7;
my $bad = '';
for my $n (1 .. $POINTS) {
	my (@uv, @at, @fr);
	for my $a (0, 1) {
		my $i = fl($START * $size[$a]) + 1 + int rand($SPAN * $size[$a] - 2);
		$i = (0, $size[$a] - 1, -1, $size[$a])[$n - 1] if $n <= 4;
		$fr[$a] = 0.1 + rand 0.8;
		$at[$a] = $i;
		$uv[$a] = (($i + $fr[$a]) / $size[$a] - $START) / $SPAN;
	}
	my $want;
	if ($form && $f) {
		my @b = map { fl($at[$_] + $fr[$_] - 0.5) } 0, 1;
		my @m = map { $at[$_] + $fr[$_] - 0.5 - $b[$_] } 0, 1;
		$want += cmp1(depth(texel($b[0] + ($_ & 1), $w, $s), texel($b[1] + ($_ >> 1), $h, $t))) *
			($_ & 1 ? $m[0] : 1 - $m[0]) * ($_ >> 1 ? $m[1] : 1 - $m[1]) for 0 .. 3;
	} else {
		$want = cmp1(depth(texel($at[0], $w, $s), texel($at[1], $h, $t)));
	}
	# (0.5 itself is 8388608 / 16777215 in 24 bits, above it: the reference is not equal either way)
	my @o = map { my $g = $_; my $v = eval { run($g, map { "pa$_=f:" . sprintf '%.9g', $uv[$_] } 0, 1) }; defined $v ? $v : do { $bad ||= "way $g->{way}: $@"; 0 } } @prog;
	last if $bad;
	for my $k (0 .. 2) {
		my ($r, $gr) = ($o[$k] >> 16 & 255, $o[$k] >> 8 & 255);
		my ($r0, $gr0) = ($o[0] >> 16 & 255, $o[0] >> 8 & 255);
		my $dg = abs($gr - $gr0);
		$bad ||= sprintf 'way %d at texel %d+%.2f, %d+%.2f: %08x, the copy %08x, want red %.2f', $k, $at[0], $fr[0], $at[1], $fr[1], $o[$k], $o[0], $want * 255
			if abs($r - $want * 255) > 1 || abs($r - $r0) > 1 || ($dg > 1 && $dg < 254);
	}
	last if $bad;
}
chomp $bad;
print $bad ? "$name: $bad\n" : "$name ok\n";
