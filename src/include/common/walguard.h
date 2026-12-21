/* Guard external WAL ownership even in builds without provider support. */
#ifndef WALGUARD_H
#define WALGUARD_H

#define WAL_GUARD_NAME		"pg_wal.guard"
#define WAL_BINDING_NAME	"pg_wal.binding"
#define WAL_GUARD_FILE		"global/" WAL_GUARD_NAME
#define WAL_BINDING_FILE	"global/" WAL_BINDING_NAME

extern bool wal_storage_file_exists(const char *datadir, const char *filename);

#ifdef FRONTEND
extern void check_native_wal_storage(const char *datadir);
#else
struct ControlFileData;

#define WAL_STORAGE_NATIVE	0
#define WAL_STORAGE_PG_WSPD	1

extern int	wal_storage_provider;
extern void CheckWalStorageAdmission(const struct ControlFileData *control);
extern void CheckWalStoragePreload(void);
#endif

#endif							/* WALGUARD_H */
