#!/usr/bin/perl
# Generates zlib test vectors shaped like RFB traffic: one deflate stream,
# each chunk terminated by Z_SYNC_FLUSH and prefixed by a big-endian u32 length.
#   perl tests/gen_vectors.pl <outdir>
use strict;
use warnings;
use Compress::Raw::Zlib;

my $out = shift or die "usage: gen_vectors.pl <outdir>\n";
mkdir $out unless -d $out;
srand(20261121);

sub rnd_bytes { my $n = shift; join '', map { chr(int(rand(256))) } 1 .. $n }

sub text {
    my $n = shift;
    my @w = qw(lorem ipsum dolor sit amet mac remote frame buffer tile pixel zlib huffman window);
    my $s = '';
    $s .= $w[int(rand(@w))] . (rand() < 0.1 ? "\n" : ' ') while length($s) < $n;
    substr($s, 0, $n);
}

sub pixels {    # runs of 3-byte "CPIXELs", like ZRLE tiles
    my $n = shift;
    my $s = '';
    while (length($s) < $n) {
        my $px = rnd_bytes(3);
        $s .= $px x (1 + int(rand(rand() < 0.5 ? 4 : 80)));
    }
    substr($s, 0, $n);
}

sub gen {
    my ($name, $level, $strategy, @chunks) = @_;
    my ($d, $st) = Compress::Raw::Zlib::Deflate->new(-Level => $level, -Strategy => $strategy,
                                                     -AppendOutput => 1, -Bufsize => 1 << 16);
    die "deflate init: $st" unless $st == Z_OK;
    open my $fc, '>:raw', "$out/$name.z" or die;
    open my $fe, '>:raw', "$out/$name.raw" or die;
    for my $c (@chunks) {
        my $o = '';
        $d->deflate($c, $o) == Z_OK or die "deflate";
        $d->flush($o, Z_SYNC_FLUSH) == Z_OK or die "flush";
        print $fc pack('N', length $o), $o;
        print $fe $c;
    }
    close $fc;
    close $fe;
}

gen('text_l6', 6, Z_DEFAULT_STRATEGY, map { text(1 + int(rand(40000))) } 1 .. 40);
gen('pixels_l1', 1, Z_DEFAULT_STRATEGY, map { pixels(1 + int(rand(200000))) } 1 .. 30);
gen('pixels_l9', 9, Z_DEFAULT_STRATEGY, map { pixels(1 + int(rand(200000))) } 1 .. 30);
gen('random_stored', 0, Z_DEFAULT_STRATEGY, map { rnd_bytes(1 + int(rand(100000))) } 1 .. 10);
gen('random_l6', 6, Z_DEFAULT_STRATEGY, map { rnd_bytes(1 + int(rand(70000))) } 1 .. 10);
gen('fixed', 6, Z_FIXED, map { text(1 + int(rand(5000))) . pixels(1000) } 1 .. 30);
gen('rle', 6, Z_RLE, map { pixels(1 + int(rand(50000))) } 1 .. 20);
gen('huffonly', 6, Z_HUFFMAN_ONLY, map { text(1 + int(rand(20000))) } 1 .. 20);
gen('tiny', 6, Z_DEFAULT_STRATEGY, map { text(1 + int(rand(3))) } 1 .. 500);
gen('big', 6, Z_DEFAULT_STRATEGY, pixels(3_000_000), text(1_000_000), pixels(10));
print "vectors written to $out\n";
