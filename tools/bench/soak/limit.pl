# limit.pl SECONDS COMMAND...: the command in a process group of its own, all of it killed when its time is over
use strict; my $t = shift; my $p = fork // die; if (!$p) { setpgrp(0, 0); exec @ARGV or exit 127 }
$SIG{ALRM} = sub { print "too long: killed after $t s\n"; kill 'KILL', -$p; }; $| = 1; alarm $t;
waitpid($p, 0); my $s = $?; alarm 0; kill 'KILL', -$p; exit($s & 127 ? 128 + ($s & 127) : $s >> 8);
