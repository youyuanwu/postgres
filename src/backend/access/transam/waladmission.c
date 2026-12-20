/*-------------------------------------------------------------------------
 * waladmission.c
 *	  External WAL admission runs before any shared-memory provider hook.
 *	  Never compile out the native fallback guard.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access/twophase.h"
#include "access/walstorage.h"
#include "access/xlog.h"
#include "catalog/pg_control.h"
#include "common/walguard.h"
#include "miscadmin.h"
#include "port/pg_crc32c.h"
#include "postmaster/walsummarizer.h"
#include "replication/slot.h"
#include "replication/slotsync.h"
#include "replication/walsender.h"
#include "storage/fd.h"
#include "utils/guc.h"
#include "utils/guc_hooks.h"

int			wal_storage_provider = WAL_STORAGE_NATIVE;

/* Startup checks all settings together. Don't let a subsequent reload
 * invalidate that decision while the external provider owns WAL. */
bool
check_wal_storage_fsync(bool *newval, void **extra, GucSource source)
{
	if (process_shared_preload_libraries_done &&
		wal_storage_provider != WAL_STORAGE_NATIVE && !*newval)
	{
		GUC_check_errdetail("External WAL storage requires fsync.");
		return false;
	}
	return true;
}

bool
check_wal_storage_consumer(bool *newval, void **extra, GucSource source)
{
	if (process_shared_preload_libraries_done &&
		wal_storage_provider != WAL_STORAGE_NATIVE && *newval)
	{
		GUC_check_errdetail("This WAL consumer does not support external WAL storage.");
		return false;
	}
	return true;
}

/* Native byte order, like pg_control.  The version is part of the magic. */
typedef struct WalStorageGuard
{
	char		magic[8];
	uint64		system_id;
	uint64		conversion_id[2];
	uint64		store_id[2];
	uint32		provider;
	uint32		phase;
	uint32		segment_size;
	uint32		block_size;
	uint32		timeline;
	pg_crc32c	crc;
} WalStorageGuard;

StaticAssertDecl(sizeof(WalStorageGuard) == 72, "unexpected WAL guard layout");

typedef enum WalStoragePhase
{
	WAL_GUARD_PENDING = 1,
	WAL_GUARD_VERIFIED,
	WAL_GUARD_RETIRING,
	WAL_GUARD_ACTIVE
} WalStoragePhase;

static WalStoragePhase
CheckWalGuard(const ControlFileData *control)
{
	WalStorageGuard guard;
	struct stat st;
	pg_crc32c	crc;
	int			fd;
	ssize_t		nread;

	if (lstat(WAL_GUARD_FILE, &st) < 0)
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not stat file \"%s\": %m", WAL_GUARD_FILE)));
	if (!S_ISREG(st.st_mode) || st.st_size != sizeof(guard))
		ereport(FATAL, (errmsg("invalid external WAL storage guard file")));

	fd = OpenTransientFile(WAL_GUARD_FILE, O_RDONLY | PG_BINARY);
	if (fd < 0)
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not open file \"%s\": %m", WAL_GUARD_FILE)));
	nread = read(fd, &guard, sizeof(guard));
	if (nread < 0)
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not read file \"%s\": %m", WAL_GUARD_FILE)));
	if (CloseTransientFile(fd) != 0)
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not close file \"%s\": %m", WAL_GUARD_FILE)));
	if (nread != sizeof(guard) || memcmp(guard.magic, "PGWALG01", 8) != 0)
		ereport(FATAL, (errmsg("invalid external WAL storage guard version or length")));

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, &guard, offsetof(WalStorageGuard, crc));
	FIN_CRC32C(crc);
	if (!EQ_CRC32C(crc, guard.crc))
		ereport(FATAL, (errmsg("incorrect external WAL storage guard checksum")));
	if (guard.phase < WAL_GUARD_PENDING || guard.phase > WAL_GUARD_ACTIVE ||
		(guard.conversion_id[0] == 0 && guard.conversion_id[1] == 0) ||
		(guard.phase != WAL_GUARD_PENDING &&
		 guard.store_id[0] == 0 && guard.store_id[1] == 0))
		ereport(FATAL, (errmsg("invalid external WAL storage conversion state")));
	if (guard.provider != wal_storage_provider ||
		guard.system_id != control->system_identifier ||
		guard.segment_size != control->xlog_seg_size ||
		guard.block_size != control->xlog_blcksz ||
		guard.timeline != control->checkPointCopy.ThisTimeLineID)
		ereport(FATAL, (errmsg("external WAL storage guard does not match this cluster or provider")));
	return (WalStoragePhase) guard.phase;
}

#ifdef USE_WAL_STORAGE_MANAGER
/* Conversion can advance the guard after the initial postmaster checks. */
void
WalStorageRequireActiveGuard(const ControlFileData *control)
{
	if (!wal_storage_file_exists(".", WAL_BINDING_FILE) ||
		CheckWalGuard(control) != WAL_GUARD_ACTIVE)
		elog(FATAL, "external WAL recovery requires an active binding");
}
#endif

/*
 * Called under the data directory lock, including shared-memory resets.
 * Bootstrap mode has no control file and must never initialize a bound
 * cluster.  A partial binding is not permission to start natively.
 */
void
CheckWalStorageAdmission(const ControlFileData *control)
{
	bool		guard = wal_storage_file_exists(".", WAL_GUARD_FILE);
	bool		binding = wal_storage_file_exists(".", WAL_BINDING_FILE);

	if (wal_storage_provider == WAL_STORAGE_NATIVE)
	{
		if (guard || binding)
			ereport(FATAL, (errmsg("cannot use native WAL with external WAL storage metadata")));
		return;
	}

#ifndef USE_WAL_STORAGE_MANAGER
	ereport(FATAL, (errmsg("external WAL storage is not supported by this build")));
#endif
	if (!control || !IsPostmasterEnvironment)
		ereport(FATAL, (errmsg("external WAL storage requires postmaster startup")));
	if (guard != binding)
		ereport(FATAL, (errmsg("incomplete external WAL storage metadata")));
	if (guard)
		CheckWalGuard(control);

	if (control->checkPointCopy.ThisTimeLineID != 1 ||
		wal_storage_file_exists(".", STANDBY_SIGNAL_FILE) ||
		wal_storage_file_exists(".", RECOVERY_SIGNAL_FILE) ||
		wal_storage_file_exists(".", BACKUP_LABEL_FILE))
		ereport(FATAL, (errmsg("external WAL storage requires a timeline 1 primary without archive recovery or backup restore")));
	if (!enableFsync || wal_level != WAL_LEVEL_MINIMAL ||
		max_wal_senders != 0 || max_replication_slots != 0 ||
		max_prepared_xacts != 0 || XLogArchiveMode != ARCHIVE_MODE_OFF ||
		summarize_wal || sync_replication_slots)
		ereport(FATAL,
				(errmsg("incompatible configuration for external WAL storage"),
				 errdetail("Require fsync=on, wal_level=minimal, max_wal_senders=0, max_replication_slots=0, max_prepared_transactions=0, archive_mode=off, summarize_wal=off and sync_replication_slots=off.")));
}

void
CheckWalStoragePreload(void)
{
	if (wal_storage_provider == WAL_STORAGE_NATIVE)
		return;

#ifdef USE_WAL_STORAGE_MANAGER
	if (WalStorageExternalActive())
		return;
	/* API v3 always delegates to native files, even with a bootstrap reader. */
	if (GetWalStorageProvider() != NULL)
		ereport(FATAL, (errmsg("native WAL storage provider cannot supply external WAL")));
#endif
	ereport(FATAL, (errmsg("no external WAL storage provider registered for \"pg_wspd\"")));
}
