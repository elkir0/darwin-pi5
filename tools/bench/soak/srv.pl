# srv.pl DIR PORT: serve DIR on 127.0.0.1:PORT; GET /r?TEXT prints "R: TEXT" (a page's report)
use IO::Socket::INET; $|=1; my ($d,$port)=@ARGV;
my $s=IO::Socket::INET->new(LocalAddr=>'127.0.0.1',LocalPort=>$port,Listen=>32,ReuseAddr=>1) or die "listen: $!";
print "srv: listening on $port\n"; $SIG{CHLD}='IGNORE';
while(my $c=$s->accept){ my $pid=fork; if(!defined $pid){close $c; next} if($pid){close $c; next}
  alarm 10; my $l=<$c>; exit 0 unless defined $l; while(my $h=<$c>){last if $h=~/^\r?\n$/}
  my ($p)=$l=~m{^\w+ (\S+)}; $p//='/';
  if($p=~m{^/r\?(.*)}){ my $q=$1; $q=~s/\+/ /g; $q=~s/%([0-9A-Fa-f]{2})/chr hex $1/ge; print "R: $q\n";
    print $c "HTTP/1.0 204 No Content\r\nCache-Control: no-store\r\n\r\n"; }
  else { $p=~s/\?.*//; $p=~s/\.\.//g; my $f="$d$p"; if(-f $f && open(my $fh,'<',$f)){ local $/; my $b=<$fh>;
      my $t=$f=~/\.html$/?'text/html; charset=utf-8':$f=~/\.js$/?'text/javascript':$f=~/\.png$/?'image/png':'application/octet-stream';
      print $c "HTTP/1.0 200 OK\r\nContent-Type: $t\r\nContent-Length: ".length($b)."\r\nCache-Control: no-store\r\n\r\n$b"; }
    else { print $c "HTTP/1.0 404 Not Found\r\n\r\n"; } }
  close $c; exit 0; }
