/*-------------------------------------------------------------------------
 *
 * walstorage.h
 *	  Experimental primary WAL storage provider interface.
 *
 * src/include/access/walstorage.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef WALSTORAGE_H
#define WALSTORAGE_H

#ifdef USE_WAL_STORAGE_MANAGER

#include "access/xlogdefs.h"

#define WAL_STORAGE_API_VERSION 1

/*
 * One contiguous batch within a segment.  Native I/O writes whole pages,
 * but only [start_lsn, end_lsn) is new, stable WAL.  Never retain the
 * buffer or inspect the unfinished suffix of a partially filled page.
 */
typedef struct WalStorageWrite
{
	TimeLineID	tli;
	XLogSegNo	segno;
	uint32		offset;
	const char *pages;
	Size		nbytes;
	XLogRecPtr	start_lsn;
	XLogRecPtr	end_lsn;
} WalStorageWrite;

/*
 * Called in a critical section under WALWriteLock.  Return only on complete
 * success; report failures with ereport(PANIC).  A flush can cover writes
 * by another process.  Version 1 requires calling the matching native
 * function exactly once with the original arguments: segment management
 * and recovery still use local files.
 */
typedef struct WalStorageProvider
{
	uint32		api_version;
	void		(*write) (const WalStorageWrite *request);
	void		(*flush) (TimeLineID tli, XLogRecPtr end_lsn);
} WalStorageProvider;

extern void RegisterWalStorageProvider(const WalStorageProvider *provider);
extern const WalStorageProvider *GetWalStorageProvider(void);
extern void WalStorageNativeWrite(const WalStorageWrite *request);
extern void WalStorageNativeFlush(TimeLineID tli, XLogRecPtr end_lsn);

#endif							/* USE_WAL_STORAGE_MANAGER */
#endif							/* WALSTORAGE_H */
