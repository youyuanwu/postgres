use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('provider');
$node->init;
$node->start;
my ($status, $out, $err) =
  $node->psql('postgres', "LOAD 'test_wal_storage'");
isnt($status, 0, 'late registration rejected');
like($err, qr/must be registered during shared_preload_libraries/,
	'late registration explains preload requirement');
$node->stop;

$node->append_conf('postgresql.conf', q{
shared_preload_libraries = 'test_wal_storage'
wal_writer_delay = '10s'
wal_writer_flush_after = '1MB'
fsync = on
restart_after_crash = on
});
$node->append_conf('postgresql.conf', q{
max_replication_slots = 0
wal_storage_provider = pg_wspd
});
my $admission_offset = -s $node->logfile;
ok(!$node->start(fail_ok => 1), 'v3 is not an external provider');
ok($node->log_contains(qr/native WAL storage provider cannot supply external WAL/,
	$admission_offset), 'reject native delegation before recovery');
$node->append_conf('postgresql.conf', 'wal_storage_provider = native');
for my $case (
	['version', qr/incompatible WAL storage provider API version/],
	['missing_init', qr/requires an init_process callback/],
	['missing', qr/requires write and flush callbacks/],
	['missing_read', qr/requires read and finish_recovery callbacks/],
	['missing_finish', qr/requires read and finish_recovery callbacks/],
	['bootstrap_wrong', qr/requires the matching clean primary checkpoint/],
	['bootstrap_short', qr/invalid WAL bootstrap page from provider/],
	['skip_read', qr/did not delegate read/],
	['double_read', qr/unexpected native WAL read delegation/],
	['duplicate', qr/a WAL storage provider is already registered/])
{
	local $ENV{PG_TEST_WAL_STORAGE} = $case->[0];
	my $offset = -s $node->logfile;
	ok(!$node->start(fail_ok => 1), "reject $case->[0] registration");
	ok($node->log_contains($case->[1], $offset), 'expected startup error');
}

$node->start;
$node->safe_psql('postgres', q{
CREATE FUNCTION test_wal_storage() RETURNS void
  AS 'test_wal_storage' LANGUAGE C;
CREATE FUNCTION test_wal_storage_skip(bool) RETURNS void
  AS 'test_wal_storage' LANGUAGE C STRICT;
CREATE TABLE committed(i int);
CHECKPOINT;
});
$node->safe_psql('postgres', 'SELECT test_wal_storage()');
pass('partial page, segment switch, buffered write and flush-only dispatch');
$node->safe_psql('postgres', 'INSERT INTO committed VALUES (42)');
$node->stop('immediate');
my $crash_offset = -s $node->logfile;
$node->start;
ok($node->log_contains(qr/test_wal_storage: recovered through/, $crash_offset),
	'startup provider read the checkpoint and reported the recovery boundary');
is($node->safe_psql('postgres', 'TABLE committed'), '42',
	'committed row survives crash recovery with native delegation');

for my $operation ('write', 'flush')
{
	my $offset = -s $node->logfile;
	my $skip_write = $operation eq 'write' ? 'true' : 'false';
	my $rc = $node->psql('postgres', "SELECT test_wal_storage_skip($skip_write)");
	isnt($rc, 0, "reject missing native $operation");
	ok($node->log_contains(qr/PANIC: .*did not delegate $operation/, $offset),
		"missing $operation prevents WAL progress");
	$node->wait_for_log(qr/database system is ready to accept connections/,
		$offset);
}
$node->stop;

my $tail = PostgreSQL::Test::Cluster->new('tail');
my $size = 1024 * 1024;
$tail->init(extra => ['--wal-segsize=1']);
$tail->append_conf('postgresql.conf', q{
shared_preload_libraries = 'test_wal_storage'
wal_level = minimal
autovacuum = off
checkpoint_timeout = '30min'
});
$tail->start;

sub message_end
{
	my ($len) = @_;
	return $tail->safe_psql('postgres',
		"SELECT pg_logical_emit_message(false, 'tail', repeat('x', $len), true) - '0/0'");
}

sub verify_tail
{
	my ($end, $success, $pattern, $description) = @_;
	local $ENV{PG_TEST_WAL_END} = $end;
	my $offset = -s $tail->logfile;
	is(!!$tail->start(fail_ok => 1), !!$success, $description);
	ok($tail->log_contains($pattern, $offset), 'expected snapshot evidence');
}

$tail->safe_psql('postgres', 'CHECKPOINT; SELECT pg_switch_wal()');
my $prev = message_end(5);
my $start = message_end(5);
my $end = message_end(128);
my $later = message_end(5);
$tail->stop('immediate');
$tail->write_wal(1, $end - 8, $size, '!');
verify_tail($later, 0, qr/rejected WAL record is not an incomplete tail/,
	'never discard a complete CRC failure and later WAL');
verify_tail($start - 1, 0, qr/invalid WAL recovery snapshot boundary/,
	'reject a snapshot missing previously replayed WAL');

# Keep just two bytes of the next record header.
$tail->write_wal(1, $start + 2, $size, "\0" x ($later - $start - 2));
my $cut = $start + 2;
verify_tail($cut, 1,
	qr/incomplete previous $prev rejected $start length 0 missing $cut insert $start/,
	'partial xl_tot_len has no invented length');

$tail->safe_psql('postgres', 'CHECKPOINT; SELECT pg_switch_wal()');
$prev = message_end(5);
$start = message_end(5);
$end = message_end(128);
$tail->stop('immediate');
$cut = $start + 32;
$tail->write_wal(1, $cut, $size, "\0" x ($end - $cut));
verify_tail($cut, 1,
	qr/incomplete previous $prev rejected $start length 1\d\d missing $cut insert $start/,
	'validated length requires more data than the partial payload');

$tail->safe_psql('postgres', 'CHECKPOINT; SELECT pg_switch_wal()');
$prev = message_end(5);
$start = message_end(5);
$end = message_end(1100000);
my $boundary = int($end / $size) * $size;
my $last = $tail->safe_psql('postgres',
	"SELECT pg_walfile_name('0/0'::pg_lsn + $end)");
$tail->stop('immediate');
rename($tail->data_dir . "/pg_wal/$last", $tail->basedir . '/withheld')
  or die "could not withhold test continuation: $!";
verify_tail($boundary, 1,
	qr/incomplete previous $prev rejected $start length 11000\d+ missing $boundary insert $boundary/,
	'retain earlier fragments up to the missing segment');

$tail->safe_psql('postgres', 'CHECKPOINT; SELECT pg_switch_wal()');
$prev = message_end(5);
$end = message_end(5);
$tail->stop('immediate');
{
	local $ENV{PG_TEST_WAL_STORAGE} = 'evidence_short';
	verify_tail($end, 0, qr/invalid WAL recovery snapshot page/,
		'short provider reads are never evidence of a clean end');
}
verify_tail($end, 1,
	qr/: complete previous $prev rejected 0 length 0 missing 0 insert $end/,
	'complete prefix has no stale rejected record');
$tail->stop;

done_testing();
