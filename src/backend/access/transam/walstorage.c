/*-------------------------------------------------------------------------
 *
 * walstorage.c
 *	  Registration of the cluster-wide primary WAL storage provider.
 *
 * src/backend/access/transam/walstorage.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/walstorage.h"
#include "miscadmin.h"

static WalStorageProvider provider;

void
RegisterWalStorageProvider(const WalStorageProvider *callbacks)
{
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR,
				(errmsg("WAL storage provider must be registered during shared_preload_libraries processing")));
	if (provider.write != NULL)
		ereport(ERROR,
				(errmsg("a WAL storage provider is already registered")));
	if (callbacks == NULL || callbacks->api_version != WAL_STORAGE_API_VERSION)
		ereport(ERROR,
				(errmsg("incompatible WAL storage provider API version")));
	if (callbacks->init_process == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires an init_process callback")));
	if (callbacks->write == NULL || callbacks->flush == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires write and flush callbacks")));
	if (callbacks->read == NULL || callbacks->finish_recovery == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires read and finish_recovery callbacks")));

	provider = *callbacks;
}

const WalStorageProvider *
GetWalStorageProvider(void)
{
	return provider.write ? &provider : NULL;
}
