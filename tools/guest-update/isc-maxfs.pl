#!/usr/bin/perl
# isc-maxfs.pl DEVICE_OR_IMAGE N [write]: how many volumes a small APFS container may hold.
#
# apfs_boot_util looks for the volumes "Preboot" and "Hardware" of the iSC container at each boot, and waits 30 s
# for each one that is missing: a minute of every boot. A new container gets one volume for each 512 MiB of its size
# (nx_max_file_systems), and ours is 512 MiB; a Mac's, of the same size, has three. This writes N in that field of
# each valid copy of the container's superblock (block 0 and the checkpoint area) and their checksums, nothing else.
# Nothing of the container may be mounted. Without "write" it only shows what it would do.
#
# SPDX-License-Identifier: MIT
use strict;
use warnings;
use Fcntl qw(:DEFAULT SEEK_SET);

my ($path, $want, $mode) = @ARGV;
die "usage: isc-maxfs.pl DEVICE N [write]\n" unless defined $want && $want =~ /^[1-9][0-9]?$/;
my $write = defined $mode && $mode eq 'write';
sysopen(my $fh, $path, $write ? O_RDWR : O_RDONLY) or die "$path: $!\n";

sub block {    # one block of 4096 bytes
	my ($n) = @_;
	sysseek($fh, $n * 4096, SEEK_SET) or die "$path: seek: $!\n";
	my $got = sysread($fh, my $b, 4096);
	die "$path: block $n cannot be read\n" unless defined $got && $got == 4096;
	return $b;
}

sub checksum {    # Fletcher-64 of bytes 8 to 4095, as tools/rootimage/apfsrole.py
	my ($b) = @_;
	my ($s1, $s2) = (0, 0);
	for my $w (unpack('V*', substr($b, 8))) { $s1 = ($s1 + $w) % 4294967295; $s2 = ($s2 + $s1) % 4294967295; }
	my $c1 = 4294967295 - (($s1 + $s2) % 4294967295);
	my $c2 = 4294967295 - (($s1 + $c1) % 4294967295);
	return pack('VV', $c1, $c2);
}

sub is_super {    # a copy of the container's superblock with a right checksum
	my ($b) = @_;
	return substr($b, 32, 4) eq 'NXSB' && substr($b, 0, 8) eq checksum($b);
}

my $first = block(0);
is_super($first) or die "$path: no valid APFS container superblock in block 0\n";
my ($size, $lo, $hi) = unpack('V V V', substr($first, 36, 12));
$size == 4096 or die "$path: blocks of $size bytes\n";
my $total = $lo + $hi * 4294967296;
$total <= 524288 or die "$path: $total blocks: more than 2 GiB, not the iSC container\n";
my ($count) = unpack('V', substr($first, 0x68, 4));
my ($blo, $bhi) = unpack('V V', substr($first, 0x70, 8));
($count & 0x80000000) == 0 && ($bhi & 0x80000000) == 0 or die "$path: a scattered checkpoint area\n";
my $base = $blo + $bhi * 4294967296;
$count > 0 && $count <= 1024 && $base > 0 && $base + $count <= $total or die "$path: a strange checkpoint area\n";

my $n = 0;
for my $i (0, $base .. $base + $count - 1) {
	my $b = block($i);
	next unless is_super($b);
	my ($have) = unpack('V', substr($b, 0xB4, 4));
	die "$path: block $i says $have volumes\n" if $have < 1 || $have > 100;
	next if $have >= $want;
	substr($b, 0xB4, 4) = pack('V', $want);
	substr($b, 0, 8) = checksum($b);
	if ($write) {
		sysseek($fh, $i * 4096, SEEK_SET) or die "$path: seek: $!\n";
		(syswrite($fh, $b, 4096) // 0) == 4096 or die "$path: block $i not written: $!\n";
	}
	print "block $i: $have -> $want volumes", ($write ? '' : ' (not written)'), "\n";
	$n++;
}
close($fh) or die "$path: $!\n";
print "$n copies of the superblock ", ($write ? 'changed' : 'to change'), "\n";
