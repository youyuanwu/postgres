# Admission and offline safety must work even without provider support.
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $enabled = check_pg_config('#define USE_WAL_STORAGE_MANAGER 1');
my $node = PostgreSQL::Test::Cluster->new('guard');
$node->init;
$node->append_conf('postgresql.conf', q{
shared_preload_libraries = ''
max_replication_slots = 0
fsync = on
});
my $dir = $node->data_dir;
my $guard = "$dir/global/pg_wal.guard";
my $binding = "$dir/global/pg_wal.binding";
$node->start;
is($node->safe_psql('postgres',
	"SELECT setting, context FROM pg_settings WHERE name = 'wal_storage_provider'"),
	'native|postmaster', 'native by default, restart required');
my ($id, $seg, $block) = split /\|/, $node->safe_psql('postgres',
	'SELECT system_identifier, bytes_per_wal_segment, wal_block_size
	 FROM pg_control_system(), pg_control_init()');
$node->stop;
my $control = slurp_file("$dir/global/pg_control");

sub refuse
{
	my ($pattern, $description) = @_;
	my $offset = -s $node->logfile;
	ok(!$node->start(fail_ok => 1), $description);
	ok($node->log_contains($pattern, $offset), 'expected admission error');
}

my $other = PostgreSQL::Test::Cluster->new('other');
$other->init;
my $otherdir = $other->data_dir;
my $bin = $other->config_data('--bindir');
my $offline = qr/external WAL storage metadata/;
my $native = qr/cannot use native WAL with external WAL storage metadata/;

# Neither file may be ignored just because the other is missing or damaged.
append_to_file($binding, 'partial');
refuse($native, 'binding alone blocks native startup');
command_fails_like([ 'pg_resetwal', '-f', $dir ], $offline, 'forced reset');
command_fails_like([ 'postgres', '--single', '-D', $dir, 'postgres' ],
	$native, 'single-user mode');
unlink $binding or die $!;
append_to_file($guard, 'partial');
refuse($native, 'guard alone blocks native startup');
command_fails_like([ 'postgres', '--boot', '-D', $dir ],
	$native, 'bootstrap mode');
for my $pair ([$dir, $otherdir], [$otherdir, $dir])
{
	my ($src, $dst) = @$pair;
	command_fails_like(
		[ 'pg_rewind', '--source-pgdata', $src, '--target-pgdata', $dst ],
		$offline, 'rewind checks both directories');
	command_fails_like(
		[ 'pg_upgrade', '-b', $bin, '-B', $bin, '-d', $src, '-D', $dst ],
		$offline, 'upgrade checks both directories');
	ok(!-e "$dst/pg_upgrade_output.d", 'no upgrade output created');
}
unlink $guard or die $!;

$other->start;
append_to_file("$otherdir/global/pg_wal.binding", 'partial');
command_fails_like(
	[ 'pg_rewind', '--source-server', $other->connstr('postgres'),
	  '--target-pgdata', $dir ],
	$offline, 'rewind checks the remote source before modifying the target');
unlink "$otherdir/global/pg_wal.binding" or die $!;

sub write_guard
{
	my ($phase, $system, $size) = @_;
	my $body = pack('a8Q5L5', 'PGWALG01', $system, 1, 2, 3, 4,
		1, $phase, $size, $block, 1);
	my $hex = unpack('H*', $body);
	my $crc = $other->safe_psql('postgres', "SELECT crc32c(decode('$hex','hex'))");
	open my $fh, '>:raw', $guard or die $!;
	print $fh $body, pack('L', $crc);
	close $fh or die $!;
}

write_guard(1, $id, $seg);
append_to_file($binding, 'reserved');
refuse($native, 'pending conversion blocks native startup');
write_guard(4, $id, $seg);
refuse($native, 'active conversion blocks native startup');
$node->append_conf('postgresql.conf', 'wal_storage_provider = pg_wspd');
if ($enabled)
{
	my $missing = qr/no external WAL storage provider registered/;
	refuse($missing, 'matching guard does not authorize a missing provider');
	command_fails_like([ 'postgres', '--single', '-D', $dir, 'postgres' ],
		qr/external WAL storage requires postmaster startup/,
		'external selector cannot enable single-user mode');
	write_guard(4, 1, $seg);
	refuse(qr/guard does not match/, 'wrong system identifier');
	write_guard(4, $id, $seg * 2);
	refuse(qr/guard does not match/, 'wrong WAL geometry');
	write_guard(5, $id, $seg);
	refuse(qr/invalid external WAL storage conversion state/, 'unknown phase');
	open my $fh, '+<:raw', $guard or die $!;
	seek $fh, 8, 0 or die $!;
	print $fh pack('Q', 1);
	close $fh or die $!;
	refuse(qr/incorrect external WAL storage guard checksum/, 'guard corruption');
	append_to_file($guard, 'x');
	refuse(qr/invalid external WAL storage guard file/, 'trailing guard data');
	unlink $guard or die $!;
	refuse(qr/incomplete external WAL storage metadata/, 'missing guard');
	unlink $binding or die $!;
	refuse($missing, 'no preload on first start');
	$node->append_conf('postgresql.conf', 'fsync = off');
	refuse(qr/incompatible configuration/, 'unsafe external configuration');
	$node->append_conf('postgresql.conf', 'fsync = on');
	append_to_file("$dir/standby.signal", '');
	refuse(qr/requires a timeline 1 primary/, 'unsupported recovery');
	unlink "$dir/standby.signal" or die $!;
}
else
{
	refuse(qr/not supported by this build/, 'disabled build rejects selector');
	unlink $guard or die $!;
	unlink $binding or die $!;
}
$other->stop;
is(slurp_file("$dir/global/pg_control"), $control, 'control file untouched');
$node->append_conf('postgresql.conf', 'wal_storage_provider = native');
$node->start;
$node->stop;

done_testing();
