/*-------------------------------------------------------------------------
 *
 * aio_io.c
 *    AIO - Low Level IO Handling
 *
 * Functions related to associating IO operations to IO Handles and IO-method
 * independent support functions for actually performing IO.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *    src/backend/storage/aio/aio_io.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "miscadmin.h"
#include "storage/aio.h"
#include "storage/aio_internal.h"
#include "storage/fd.h"
#ifdef USE_PG_SPD
#include "storage/bufmgr.h"
#include "storage/smgr.h"
#endif
#include "utils/wait_event.h"


static void pgaio_io_before_start(PgAioHandle *ioh);



/* --------------------------------------------------------------------------------
 * Public IO related functions operating on IO Handles
 * --------------------------------------------------------------------------------
 */

/*
 * Scatter/gather IO needs to associate an iovec with the Handle. To support
 * worker mode this data needs to be in shared memory.
 */
int
pgaio_io_get_iovec(PgAioHandle *ioh, struct iovec **iov)
{
	Assert(ioh->state == PGAIO_HS_HANDED_OUT);

	*iov = &pgaio_ctl->iovecs[ioh->iovec_off];

	return PG_IOV_MAX;
}

PgAioOp
pgaio_io_get_op(PgAioHandle *ioh)
{
	return ioh->op;
}

PgAioOpData *
pgaio_io_get_op_data(PgAioHandle *ioh)
{
	return &ioh->op_data;
}



/* --------------------------------------------------------------------------------
 * "Start" routines for individual IO operations
 *
 * These are called by the code actually initiating an IO, to associate the IO
 * specific data with an AIO handle.
 *
 * Each of the "start" routines first needs to call pgaio_io_before_start(),
 * then fill IO specific fields in the handle and then finally call
 * pgaio_io_stage().
 * --------------------------------------------------------------------------------
 */

void
pgaio_io_start_readv(PgAioHandle *ioh,
					 int fd, int iovcnt, uint64 offset)
{
	pgaio_io_before_start(ioh);

	ioh->op_data.read.fd = fd;
	ioh->op_data.read.offset = offset;
	ioh->op_data.read.iov_length = iovcnt;

	pgaio_io_stage(ioh, PGAIO_OP_READV);
}

#ifdef USE_PG_SPD
/*
 * Use ordinary staging to transfer pins and notify waiters, but supply the
 * caller's result instead of issuing another read.
 */
void
pgaio_io_complete_readv_sync(PgAioHandle *ioh, int result)
{
	if (io_method != IOMETHOD_SYNC)
		ereport(ERROR,
				(errmsg("non-FD synchronous reads require io_method=sync")));

	pgaio_io_set_flag(ioh, PGAIO_HF_SYNCHRONOUS);
	ioh->op_data.sync_result = result;
	pgaio_io_stage(ioh, PGAIO_OP_READV_SYNC);
}

void
pgaio_io_start_smgr_readv(PgAioHandle *ioh, SMgrRelation reln,
						  ForkNumber forknum, BlockNumber blocknum,
						  void **buffers, BlockNumber nblocks)
{
	struct iovec *iov;

	if (io_method != IOMETHOD_WORKER || SmgrIsTemp(reln) ||
		!smgrget(reln->smgr_which)->smgr_worker_readv)
		elog(ERROR, "unsupported storage manager worker read");
	if (nblocks == 0 || nblocks > io_max_combine_limit)
		elog(ERROR, "invalid storage manager worker read length: %u", nblocks);

	pgaio_io_set_target_smgr(ioh, reln, forknum, blocknum, nblocks, false);
	pgaio_io_before_start(ioh);
	pgaio_io_register_callbacks(ioh, PGAIO_HCB_SMGR_READV, 0);
	ioh->op_data.smgr_which = reln->smgr_which;
	pgaio_io_get_iovec(ioh, &iov);
	for (int i = 0; i < nblocks; i++)
	{
		iov[i].iov_base = buffers[i];
		iov[i].iov_len = BLCKSZ;
	}
	pgaio_io_stage(ioh, PGAIO_OP_SMGR_READV);
}
#endif

void
pgaio_io_start_writev(PgAioHandle *ioh,
					  int fd, int iovcnt, uint64 offset)
{
	pgaio_io_before_start(ioh);

	ioh->op_data.write.fd = fd;
	ioh->op_data.write.offset = offset;
	ioh->op_data.write.iov_length = iovcnt;

	pgaio_io_stage(ioh, PGAIO_OP_WRITEV);
}



/* --------------------------------------------------------------------------------
 * Internal IO related functions operating on IO Handles
 * --------------------------------------------------------------------------------
 */

/*
 * Execute IO operation synchronously. This is implemented here, not in
 * method_sync.c, because other IO methods also might use it / fall back to
 * it.
 */
void
pgaio_io_perform_synchronously(PgAioHandle *ioh)
{
	ssize_t		result = 0;
	struct iovec *iov = &pgaio_ctl->iovecs[ioh->iovec_off];

#ifdef USE_PG_SPD
	if (ioh->op == PGAIO_OP_SMGR_READV)
	{
		const f_smgr *mgr = smgrget(ioh->op_data.smgr_which);
		PgAioTargetData *td = pgaio_io_get_target_data(ioh);
		void	   *buffers[PG_IOV_MAX];
		bool		local = ioh->owner_procno == MyProcNumber;
		bool		ok;

		/*
		 * Workers can prepare local resources under worker error recovery.
		 * The issuer must already be prepared: queue overflow runs here
		 * inside submission, and forced synchronous IO is already staged.
		 */
		for (int i = 0; i < td->smgr.nblocks; i++)
			buffers[i] = iov[i].iov_base;
		if (local)
			START_CRIT_SECTION();
		ok = mgr->smgr_worker_readv(td->smgr.rlocator, td->smgr.forkNum,
									td->smgr.blockNum, buffers, td->smgr.nblocks);
		if (!local)
			START_CRIT_SECTION();
		pgaio_io_process_completion(ioh, ok ? (int) td->smgr.nblocks : -EIO);
		END_CRIT_SECTION();
		return;
	}
#endif

	START_CRIT_SECTION();

	/* Perform IO. */
	switch ((PgAioOp) ioh->op)
	{
		case PGAIO_OP_READV:
			pgstat_report_wait_start(WAIT_EVENT_DATA_FILE_READ);
			result = pg_preadv(ioh->op_data.read.fd, iov,
							   ioh->op_data.read.iov_length,
							   ioh->op_data.read.offset);
			pgstat_report_wait_end();
			break;
		case PGAIO_OP_WRITEV:
			pgstat_report_wait_start(WAIT_EVENT_DATA_FILE_WRITE);
			result = pg_pwritev(ioh->op_data.write.fd, iov,
								ioh->op_data.write.iov_length,
								ioh->op_data.write.offset);
			pgstat_report_wait_end();
			break;
#ifdef USE_PG_SPD
		case PGAIO_OP_READV_SYNC:
			pgaio_io_process_completion(ioh, ioh->op_data.sync_result);
			END_CRIT_SECTION();
			return;
		case PGAIO_OP_SMGR_READV:
			pg_unreachable();
#endif
		case PGAIO_OP_INVALID:
			elog(ERROR, "trying to execute invalid IO operation");
	}

	ioh->result = result < 0 ? -errno : result;

	pgaio_io_process_completion(ioh, ioh->result);

	END_CRIT_SECTION();
}

/*
 * Helper function to be called by IO operation preparation functions, before
 * any data in the handle is set.  Mostly to centralize assertions.
 */
static void
pgaio_io_before_start(PgAioHandle *ioh)
{
	Assert(ioh->state == PGAIO_HS_HANDED_OUT);
	Assert(pgaio_my_backend->handed_out_io == ioh);
	Assert(pgaio_io_has_target(ioh));
	Assert(ioh->op == PGAIO_OP_INVALID);

	/*
	 * Otherwise the FDs referenced by the IO could be closed due to interrupt
	 * processing.
	 */
	Assert(!INTERRUPTS_CAN_BE_PROCESSED());
}

/*
 * Could be made part of the public interface, but it's not clear there's
 * really a use case for that.
 */
const char *
pgaio_io_get_op_name(PgAioHandle *ioh)
{
	Assert(ioh->op >= 0 && ioh->op < PGAIO_OP_COUNT);

	switch ((PgAioOp) ioh->op)
	{
		case PGAIO_OP_INVALID:
			return "invalid";
		case PGAIO_OP_READV:
			return "readv";
		case PGAIO_OP_WRITEV:
			return "writev";
#ifdef USE_PG_SPD
		case PGAIO_OP_READV_SYNC:
			return "readv_sync";
		case PGAIO_OP_SMGR_READV:
			return "smgr_readv";
#endif
	}

	return NULL;				/* silence compiler */
}

/*
 * Used to determine if an IO needs to be waited upon before the file
 * descriptor can be closed.
 */
bool
pgaio_io_uses_fd(PgAioHandle *ioh, int fd)
{
	Assert(ioh->state >= PGAIO_HS_DEFINED);

	switch ((PgAioOp) ioh->op)
	{
		case PGAIO_OP_READV:
			return ioh->op_data.read.fd == fd;
		case PGAIO_OP_WRITEV:
			return ioh->op_data.write.fd == fd;
		case PGAIO_OP_INVALID:
#ifdef USE_PG_SPD
		case PGAIO_OP_READV_SYNC:
		case PGAIO_OP_SMGR_READV:
#endif
			return false;
	}

	return false;				/* silence compiler */
}

/*
 * Return the iovec and its length. Currently only expected to be used by
 * debugging infrastructure
 */
int
pgaio_io_get_iovec_length(PgAioHandle *ioh, struct iovec **iov)
{
	Assert(ioh->state >= PGAIO_HS_DEFINED);

	*iov = &pgaio_ctl->iovecs[ioh->iovec_off];

	switch ((PgAioOp) ioh->op)
	{
		case PGAIO_OP_READV:
			return ioh->op_data.read.iov_length;
		case PGAIO_OP_WRITEV:
			return ioh->op_data.write.iov_length;
#ifdef USE_PG_SPD
		case PGAIO_OP_READV_SYNC:
			return 0;			/* no iovec is associated with a completed read */
		case PGAIO_OP_SMGR_READV:
			return ioh->target_data.smgr.nblocks;
#endif
		default:
			pg_unreachable();
			return 0;
	}
}
