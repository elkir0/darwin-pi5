# gtftp.pl HOST FILE OUT: one file by TFTP from a host of the local network, in Ethernet frames of its own (root only).
#
# The script loop's second transport.  macOS's local network privacy is a set of NECP policies, which the kernel applies to
# sockets and to IP output (bsd/net/necp.c); a frame written to /dev/bpf with its header goes from bpfwrite() to
# dlil_output(DLIL_OUTPUT_FLAGS_RAW), and one read there is copied before IP sees it: no policy, no dialog, whatever the
# program.  The addresses and the interface are the kernel's; so is the UDP port, held by a socket that is never read, or
# the kernel would answer the server's packets with "port unreachable".
#
# The server of the bench (dnsmasq 2.93) mixes its files up while a transfer that nobody ends is still open on its side: the
# first block of the next one is the block it sent last, of another file (seen on the wire, 2026-12-22).  A curl that the
# policy stops leaves such transfers.  So the size of the file is asked for (tsize) and checked, a transfer that went wrong is
# ended with an error, and so is any other one that the server still sends blocks for.  Nothing else on the machine may use
# TFTP while this runs: the loop does one thing at a time.
use strict;
use warnings;

sub fail { print STDERR "gtftp: @_\n"; exit 1 }

# The Internet checksum (RFC 1071)
sub sum {
	my ($data) = @_;
	my $s = 0;
	$s += $_ for unpack 'n*', length($data) & 1 ? "$data\0" : $data;
	$s = ($s & 0xffff) + ($s >> 16) while $s >> 16;
	return ~$s & 0xffff;
}

# A BPF device on the interface, and the size that each read of it must have (the numbers: <net/bpf.h>)
sub open_bpf {
	my ($if) = @_;
	my ($fh, $size, $found) = (undef, pack 'L', 65536);
	for my $n (0 .. 255) { last if $found = open $fh, '+<', "/dev/bpf$n" }
	$found or fail("no BPF device: $!");
	ioctl $fh, 0xc0044266, $size or fail("BIOCSBLEN: $!");
	# (variables: perl folds a pack of constants into a read-only value, which ioctl refuses)
	my ($name, $on, $off) = (pack('a32', $if), pack('L', 1), pack('L', 0));
	ioctl $fh, 0x8020426c, $name or fail("BIOCSETIF $if: $!");
	ioctl $fh, 0x80044270, $on or fail("BIOCIMMEDIATE: $!");
	ioctl $fh, 0x80044275, $on or fail("BIOCSHDRCMPLT: $!");
	ioctl $fh, 0x80044277, $off or fail("BIOCSSEESENT: $!");
	return ($fh, unpack 'L', $size);
}

sub main {
	my ($host, $file, $out) = @_;
	defined $out && $host =~ /^\d+(\.\d+){3}$/ or fail('usage: gtftp.pl HOST FILE OUT');
	my ($if) = `route -n get $host` =~ /interface: (\S+)/ or fail("no route to $host");
	my $conf = `ifconfig $if`;
	my ($mac) = $conf =~ /ether ([0-9a-f:]{17})/ or fail("$if has no Ethernet address");
	my ($ip) = $conf =~ /inet (\d+(?:\.\d+){3}) / or fail("$if has no IPv4 address");
	my ($me, $from, $to) = (pack('H12', $mac =~ tr/://dr), map { pack 'C4', split /\./ } $ip, $host);
	socket(my $hold, 2, 2, 17) or fail("no UDP socket: $!");
	bind($hold, pack 'C2 x14', 16, 2) or fail("no UDP port: $!");
	my $port = unpack 'x2 n', getsockname $hold;
	my ($fh, $size) = open_bpf($if);

	my @in;    # frames read and not looked at yet
	my $next = sub {    # the next frame, or nothing once the time is past
		my ($until) = @_;
		while (!@in) {
			return if time >= $until;
			vec(my $ready = '', fileno $fh, 1) = 1;
			next if select($ready, undef, undef, 1) <= 0;
			my $got = sysread($fh, my $buf, $size) // fail("read: $!");
			for (my $at = 0; $at + 18 <= $got;) {    # struct bpf_hdr
				my ($caplen, $hdrlen) = unpack "x$at x8 L x4 S", $buf;
				push @in, substr $buf, $at + $hdrlen, $caplen;
				$at += ($hdrlen + $caplen + 3) & ~3;
			}
		}
		return shift @in;
	};
	my $ask = sub {    # send a frame, again when nothing comes, until $answer finds its own in what comes
		my ($frame, $answer) = @_;
		for (1 .. 4) {
			defined syswrite $fh, $frame or fail("write: $!");
			my $until = time + 2;
			while (defined(my $f = $next->($until))) {
				my @found = $answer->($f);
				return @found if @found;
			}
		}
		fail("no answer from $host");
	};

	my $arp = pack 'n3 C2', 0x0806, 1, 0x0800, 6, 4;
	my ($peer) = $ask->("\xff" x 6 . $me . $arp . pack('n', 1) . $me . $from . "\0" x 6 . $to, sub {
		my ($f) = @_;
		return if length $f < 42 || substr($f, 12, 10) ne $arp . pack('n', 2) || substr($f, 28, 4) ne $to;
		return substr $f, 22, 6;
	});

	my $udp = sub {
		my ($dport, $data, $sport) = @_;
		my $u = pack('n4', $sport // $port, $dport, 8 + length $data, 0) . $data;
		substr($u, 6, 2) = pack 'n', sum($from . $to . pack('n2', 17, length $u) . $u) || 0xffff;
		my $h = pack 'C2 n3 C2 n a4 a4', 0x45, 0, 20 + length $u, 0, 0, 64, 17, 0, $from, $to;
		substr($h, 10, 2) = pack 'n', sum($h);
		return $peer . $me . pack('n', 0x0800) . $h . $u;
	};
	my $end = sub { my ($dport, $sport) = @_; syswrite $fh, $udp->($dport, pack('n2', 5, 0) . "gone\0", $sport) };
	my ($body, $block, $server, $packet, $total) = ('', 0, 69, pack('n', 1) . "$file\0octet\0tsize\0000\0");
	while (1) {
		my $want = ($block + 1) & 0xffff;
		my ($op, $data, $sport) = $ask->($udp->($server, $packet), sub {
			my ($f) = @_;
			return if length $f < 46 || substr($f, 12, 2) ne "\x08\0" || substr($f, 26, 4) ne $to;
			my $p = substr $f, 14, unpack 'n', substr $f, 16, 2;    # without the frame's padding
			my ($vihl, $proto) = unpack 'C x8 C', $p;
			my $head = ($vihl & 15) * 4;
			return if $proto != 17 || length $p < $head + 12;
			my ($sport, $dport, $op, $n) = unpack "x$head n2 x4 n2", $p;
			if ($dport != $port) {    # a block for somebody who left
				$end->($sport, $dport) if $op == 3 && $sport > 1023;
				return;
			}
			return if $server != 69 && $sport != $server;
			fail("$file: the server answers error $n") if $op == 5;
			return ($op, substr($p, $head + 10), $sport) if $op == 6 && $server == 69;    # the options it takes
			return $op == 3 && $n == $want ? ($op, substr($p, $head + 12), $sport) : ();
		});
		if ($op == 6) {
			($total) = $data =~ /tsize\0(\d+)\0/i;
			($server, $packet) = ($sport, pack 'n2', 4, 0);
			next;
		}
		($body, $block, $server, $packet) = ($body . $data, $want, $sport, pack 'n2', 4, $want);
		last if length $data < 512;
	}
	if (defined $total && length $body != $total) {
		$end->($server);
		fail("$file: " . length($body) . " bytes instead of $total");
	}
	syswrite $fh, $udp->($server, $packet);
	open my $o, '>', $out or fail("$out: $!");
	print $o $body and close $o or fail("$out: $!");
	return 0;
}

exit main(@ARGV) unless caller;
1;
