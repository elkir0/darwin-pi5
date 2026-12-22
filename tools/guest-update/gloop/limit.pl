# limit.pl SECONDS COMMAND...: the command in a process group of its own, all of it killed when its time is over
# (and left behind 5 s later, should even that not end it: the caller never waits for ever)
use strict; my $t = shift; my $p = fork // die; if (!$p) { setpgrp(0, 0); exec @ARGV or exit 127 }
my $late; $| = 1;
$SIG{ALRM} = sub { exit 137 if $late++; print "too long: killed after $t s\n"; kill 'KILL', -$p; alarm 5; }; alarm $t;
waitpid($p, 0); my $s = $?; alarm 0; kill 'KILL', -$p; exit($s & 127 ? 128 + ($s & 127) : $s >> 8);
