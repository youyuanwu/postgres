/* Shared by the server and offline tools, independent of provider support. */
#ifdef FRONTEND
#include "postgres_fe.h"
#include "common/logging.h"
#else
#include "postgres.h"
#endif

#include <sys/stat.h>

#include "common/walguard.h"

/* Only ENOENT means absent.  In particular, don't follow dangling symlinks. */
bool
wal_storage_file_exists(const char *datadir, const char *filename)
{
	char	   *path = psprintf("%s/%s", datadir, filename);
	struct stat st;
	bool		found;

	found = lstat(path, &st) == 0;
	if (!found && errno != ENOENT)
#ifdef FRONTEND
		pg_fatal("could not stat file \"%s\": %m", path);
#else
		ereport(FATAL,
				(errcode_for_file_access(),
				 errmsg("could not stat file \"%s\": %m", path)));
#endif
	pfree(path);
	return found;
}

#ifdef FRONTEND
void
check_native_wal_storage(const char *datadir)
{
	if (wal_storage_file_exists(datadir, WAL_GUARD_FILE) ||
		wal_storage_file_exists(datadir, WAL_BINDING_FILE))
		pg_fatal("cannot operate on cluster with external WAL storage metadata in \"%s\"",
				 datadir);
}
#endif
