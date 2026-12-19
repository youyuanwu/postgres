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
for my $case (
	['version', qr/incompatible WAL storage provider API version/],
	['missing', qr/requires write and flush callbacks/],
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
$node->start;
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

done_testing();
