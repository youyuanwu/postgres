/*-------------------------------------------------------------------------
 *
 * childhooks.c
 *	  Supervision of direct children launched by preloaded extensions.
 *
 * src/backend/postmaster/childhooks.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#ifndef WIN32

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nodes/pg_list.h"
#include "postmaster/postmaster.h"
#include "storage/ipc.h"
#include "utils/memutils.h"

typedef struct ChildHooks
{
	PostmasterChildExitHook exited;
	PostmasterChildPidHook child_pid;
} ChildHooks;

static List *subscribers = NIL;

/* Also cover FATAL startup failures that bypass ExitPostmaster(). */
static void
cleanup_children(int code, Datum arg)
{
	if (!IsUnderPostmaster)
		CheckPostmasterChildren(true);
}

void
RegisterPostmasterChildHooks(PostmasterChildExitHook exited,
							 PostmasterChildPidHook child_pid)
{
	ChildHooks *hooks;
	MemoryContext old;

	if (!process_shared_preload_libraries_in_progress || IsUnderPostmaster ||
		!IsPostmasterEnvironment || !exited || !child_pid)
		elog(ERROR, "postmaster child hooks require shared preload in the postmaster");

	old = MemoryContextSwitchTo(TopMemoryContext);
	if (subscribers == NIL)
		on_proc_exit(cleanup_children, 0);
	hooks = palloc_object(ChildHooks);
	hooks->exited = exited;
	hooks->child_pid = child_pid;
	subscribers = lappend(subscribers, hooks);
	MemoryContextSwitchTo(old);
}

PostmasterChildExitAction
DispatchPostmasterChildExit(pid_t pid, int status, bool stop_requested)
{
	foreach_ptr(ChildHooks, hooks, subscribers)
	{
		PostmasterChildExitAction action = hooks->exited(pid, status, stop_requested);

		if (action != PM_CHILD_UNCLAIMED)
			return action;
	}
	return PM_CHILD_UNCLAIMED;
}

static pid_t
check_child(pid_t pid, int *status)
{
	pid_t		result;

	do
		result = waitpid(pid, status, WNOHANG);
	while (result < 0 && errno == EINTR);
	return result;
}

/*
 * Outside ServerLoop, check only the subscriber's PID.  At final exit the
 * other WAL users are gone, and there is no event loop left to reap it.
 */
static bool
check_or_stop_child(pid_t pid, bool stopping)
{
	int			status;
	pid_t		result;
	bool		forced = false;

	if (pid <= 1 || FindPostmasterChildByPid(pid))
	{
		elog(LOG, "invalid extension child PID %d", (int) pid);
		return false;
	}

	result = check_child(pid, &status);
	if (result < 0)
	{
		elog(LOG, "could not check extension child %d: %m", (int) pid);
		return false;
	}
	if (result == pid)
	{
		DispatchPostmasterChildExit(pid, status, false);
		elog(LOG, "extension child %d exited unexpectedly (status %d)",
			 (int) pid, status);
		return false;
	}
	if (!stopping)
		return true;

	if (kill(pid, SIGTERM) < 0 && errno != ESRCH)
	{
		elog(LOG, "could not signal extension child %d: %m", (int) pid);
		return false;
	}

	/* Allow five seconds for SIGTERM and one more to reap after SIGKILL. */
	for (int i = 0; i < 600; i++)
	{
		result = check_child(pid, &status);
		if (result == pid)
		{
			PostmasterChildExitAction action = DispatchPostmasterChildExit(pid, status, true);

			if (!forced && action == PM_CHILD_HANDLED &&
				WIFEXITED(status) && WEXITSTATUS(status) == 0)
				return true;
			elog(LOG, "extension child %d failed to stop cleanly (status %d)",
				 (int) pid, status);
			return false;
		}
		if (result < 0)
		{
			elog(LOG, "could not reap extension child %d: %m", (int) pid);
			return false;
		}
		if (i == 500)
		{
			elog(LOG, "forcing shutdown of extension child %d", (int) pid);
			forced = true;
			if (kill(pid, SIGKILL) < 0 && errno != ESRCH)
				elog(LOG, "could not kill extension child %d: %m", (int) pid);
		}
		pg_usleep(10000L);
	}
	elog(LOG, "timed out reaping extension child %d", (int) pid);
	return false;
}

bool
CheckPostmasterChildren(bool stopping)
{
	bool		ok = true;

	foreach_ptr(ChildHooks, hooks, subscribers)
	{
		pid_t		pid = hooks->child_pid(stopping);

		if (pid != 0 && !check_or_stop_child(pid, stopping))
			ok = false;
	}
	if (stopping)
		subscribers = NIL;
	return ok;
}

#endif							/* !WIN32 */
