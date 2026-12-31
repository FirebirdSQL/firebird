/*
 *      PROGRAM:        JRD access method
 *      MODULE:         Database.cpp
 *      DESCRIPTION:    Common descriptions
 *
 * The contents of this file are subject to the Interbase Public
 * License Version 1.0 (the "License"); you may not use this file
 * except in compliance with the License. You may obtain a copy
 * of the License at http://www.Inprise.com/IPL.html
 *
 * Software distributed under the License is distributed on an
 * "AS IS" basis, WITHOUT WARRANTY OF ANY KIND, either express
 * or implied. See the License for the specific language governing
 * rights and limitations under the License.
 *
 * The Original Code was created by Inprise Corporation
 * and its predecessors. Portions created by Inprise Corporation are
 * Copyright (C) Inprise Corporation.
 *
 * All Rights Reserved.
 * Contributor(s): ______________________________________.
 *
 * Sean Leyne
 * Claudio Valderrama C.
 */

#include "firebird.h"
// Definition of block types for data allocation in JRD
#include "../include/fb_blk.h"

#include "../jrd/ods.h"
#include "../jrd/lck.h"
#include "../jrd/Database.h"
#include "../jrd/nbak.h"
#include "../jrd/tra.h"
#include "../jrd/met_proto.h"
#include "../jrd/pag_proto.h"
#include "../jrd/tpc_proto.h"
#include "../jrd/lck.h"
#include "../jrd/CryptoManager.h"
#include "../jrd/os/pio_proto.h"
#include "../common/os/os_utils.h"
#include "../jrd/met.h"
#include "../jrd/Statement.h"

// Thread data block
#include "../common/ThreadData.h"

using namespace Firebird;

namespace
{
	void unableToRunSweepException(ISC_STATUS reason)
	{
		ERR_post(Arg::Gds(isc_sweep_unable_to_run) << Arg::Gds(reason));
	}
}

namespace Jrd
{
	bool Database::onRawDevice() const
	{
		const auto pageSpace = dbb_page_manager.findPageSpace(DB_PAGE_SPACE);
		return pageSpace->onRawDevice();
	}

	ULONG Database::getIOBlockSize() const
	{
		const auto pageSpace = dbb_page_manager.findPageSpace(DB_PAGE_SPACE);
		fb_assert(pageSpace && pageSpace->file);

		if ((pageSpace->file->fil_flags & FIL_no_fs_cache) || pageSpace->onRawDevice())
			return DIRECT_IO_BLOCK_SIZE;

		return PAGE_ALIGNMENT;
	}

	AttNumber Database::generateAttachmentId()
	{
		fb_assert(dbb_tip_cache);
		return dbb_tip_cache->generateAttachmentId();
	}

	TraNumber Database::generateTransactionId()
	{
		fb_assert(dbb_tip_cache);
		return dbb_tip_cache->generateTransactionId();
	}

	/***
	void Database::assignLatestTransactionId(TraNumber number)
	{
		fb_assert(dbb_tip_cache);
		dbb_tip_cache->assignLatestTransactionId(number);
	}
	***/

	void Database::assignLatestAttachmentId(AttNumber number)
	{
		if (dbb_tip_cache && dbb_tip_cache->isInitialized())
			dbb_tip_cache->assignLatestAttachmentId(number);
	}

	StmtNumber Database::generateStatementId()
	{
		if (!dbb_tip_cache || !dbb_tip_cache->isInitialized())
			return 0;
		return dbb_tip_cache->generateStatementId();
	}

	FB_UINT64 Database::generateLocalTableId()
	{
		if (!dbb_tip_cache)
			return 0;
		return dbb_tip_cache->generateLocalTableId();
	}

	AttNumber Database::getLatestAttachmentId() const
	{
		if (!dbb_tip_cache || !dbb_tip_cache->isInitialized())
			return 0;
		return dbb_tip_cache->getLatestAttachmentId();
	}

	StmtNumber Database::getLatestStatementId() const
	{
		if (!dbb_tip_cache || !dbb_tip_cache->isInitialized())
			return 0;
		return dbb_tip_cache->getLatestStatementId();
	}

	ULONG Database::getMonitorGeneration() const
	{
		if (!dbb_tip_cache)
			return 0;
		return dbb_tip_cache->getMonitorGeneration();
	}

	ULONG Database::newMonitorGeneration() const
	{
		fb_assert(dbb_tip_cache);
		return dbb_tip_cache->newMonitorGeneration();
	}

	const Firebird::string& Database::getUniqueFileId()
	{
		if (dbb_file_id.isEmpty())
		{
			const PageSpace* const pageSpace = dbb_page_manager.findPageSpace(DB_PAGE_SPACE);

			UCharBuffer buffer;
			os_utils::getUniqueFileId(pageSpace->file->fil_desc, buffer);

			dbb_file_id.reserve(2 * static_cast<size_t>(buffer.getCount()));
			char hex[3];
			for (const auto val : buffer)
			{
				snprintf(hex, sizeof(hex), "%02x", static_cast<unsigned>(val));
				dbb_file_id.append(hex);
			}
		}

		return dbb_file_id;
	}

	MemoryPool* Database::createPool(bool separateStats ALLOC_PARAMS_DEF)
	{
		MemoryPool* const pool = MemoryPool::createPool(dbb_permanent, dbb_memory_stats ALLOC_PASS_ARGS);

		if (separateStats)
		{
			auto stats = FB_NEW_POOL(*pool) MemoryStats(&dbb_memory_stats);
			pool->setStatsGroup(*stats);
		}

		Firebird::SyncLockGuard guard(&dbb_pools_sync, Firebird::SYNC_EXCLUSIVE, "Database::createPool");
		dbb_pools.add(pool);

#ifdef DEBUG_LOST_POOLS
		fprintf(stderr, "+ D: %p\n", pool);
#endif

		return pool;
	}

	void Database::deletePool(MemoryPool* pool)
	{
		if (pool)
		{
			{
				SyncLockGuard guard(&dbb_pools_sync, SYNC_EXCLUSIVE, "Database::deletePool");
				FB_SIZE_T pos;

				if (dbb_pools.find(pool, pos))
					dbb_pools.remove(pos);
			}

#ifdef DEBUG_LOST_POOLS
			fprintf(stderr, "- D: %p\n", pool);
#endif

			MemoryPool::deletePool(pool);
		}
	}

	Database::~Database()
	{
		if (dbb_linger_timer)
		{
			dbb_linger_timer->destroy();
		}

		{ // scope
			SyncLockGuard guard(&dbb_sortbuf_sync, SYNC_EXCLUSIVE, "Database::~Database");

			while (dbb_sort_buffers.hasData())
				delete[] dbb_sort_buffers.pop();
		}

		delete dbb_tip_cache;
		delete dbb_monitoring_data;
		delete dbb_backup_manager;
		delete dbb_crypto_manager;
		delete dbb_mdc;

		fb_assert(dbb_pools[0] == dbb_permanent);

		for (FB_SIZE_T i = 1; i < dbb_pools.getCount(); ++i)
		{
			MemoryPool::deletePool(dbb_pools[i]);
		}
	}

	int Database::blocking_ast_sweep(void* ast_object)
	{
		try
		{
			Database* dbb = static_cast<Database*>(ast_object);
			AsyncContextHolder tdbb(dbb, FB_FUNCTION);

			while (true)
			{
				AtomicCounter::counter_type old = dbb->dbb_flags;
				if ((old & DBB_sweep_in_progress) || !(old & DBB_sweep_starting))
				{
					SPTHR_DEBUG(fprintf(stderr, "blocking_ast_sweep %p false wrong flags %lx\n", dbb, old));
					break;
				}

				if (dbb->dbb_flags.compareExchange(old, old & ~DBB_sweep_starting))
				{
					SPTHR_DEBUG(fprintf(stderr, "blocking_ast_sweep true %p\n", dbb));
					dbb->dbb_thread_mutex.leave();
					LCK_release(tdbb, dbb->dbb_sweep_lock);
					break;
				}
			}
		}
		catch (const Exception&)
		{} // no-op

		return 0;
	}

	Lock* Database::createSweepLock(thread_db* tdbb)
	{
		if (!dbb_sweep_lock)
		{
			dbb_sweep_lock = FB_NEW_RPT(*dbb_permanent, 0)
				Lock(tdbb, 0, LCK_sweep, this, blocking_ast_sweep);
		}

		return dbb_sweep_lock;
	}

	bool Database::allowSweepThread(thread_db* tdbb)
	{
		SPTHR_DEBUG(fprintf(stderr, "allowSweepThread %p\n", this));
		if (readOnly())
			return false;

		Jrd::Attachment* const attachment = tdbb->getAttachment();
		if (attachment->att_flags & ATT_no_cleanup)
			return false;

		if (!dbb_thread_mutex.tryEnter(FB_FUNCTION))
		{
			SPTHR_DEBUG(fprintf(stderr, "allowSweepThread %p false, dbb_thread_mutex busy\n", this));
			return false;
		}

		while (true)
		{
			AtomicCounter::counter_type old = dbb_flags;
			if ((old & (DBB_sweep_in_progress | DBB_sweep_starting)) || isShutdown())
			{
				dbb_thread_mutex.leave();
				return false;
			}

			if (dbb_flags.compareExchange(old, old | DBB_sweep_starting))
				break;
		}

        SPTHR_DEBUG(fprintf(stderr, "allowSweepThread - set DBB_sweep_starting\n"));

		createSweepLock(tdbb);
		if (!LCK_lock(tdbb, dbb_sweep_lock, LCK_EX, LCK_NO_WAIT))
		{
			// clear lock error from status vector
			fb_utils::init_status(tdbb->tdbb_status_vector);

			clearSweepStarting();
			SPTHR_DEBUG(fprintf(stderr, "allowSweepThread - !LCK_lock\n"));
			return false;
		}

        SPTHR_DEBUG(fprintf(stderr, "allowSweepThread - TRUE\n"));
		return true;
	}

	bool Database::clearSweepStarting()
	{
		while (true)
		{
			AtomicCounter::counter_type old = dbb_flags;
			if (!(old & DBB_sweep_starting))
			{
				SPTHR_DEBUG(fprintf(stderr, "clearSweepStarting false %p\n", this));
				return false;
			}

			if (dbb_flags.compareExchange(old, old & ~DBB_sweep_starting))
			{
				SPTHR_DEBUG(fprintf(stderr, "clearSweepStarting true %p\n", this));
				dbb_thread_mutex.leave();
				return true;
			}
		}
	}

	void Database::initiateSweepRun(thread_db* tdbb)
	{
		SPTHR_DEBUG(fprintf(stderr, FB_FUNCTION " %p\n", this));

		if (readOnly())
			unableToRunSweepException(isc_sweep_read_only);

		Jrd::Attachment* const attachment = tdbb->getAttachment();
		if (attachment->att_flags & ATT_no_cleanup)
			unableToRunSweepException(isc_sweep_attach_no_cleanup);

		while (true)
		{
			AtomicCounter::counter_type old = dbb_flags;
			if (old & DBB_sweep_in_progress)
			{
				clearSweepStarting();
				unableToRunSweepException(isc_sweep_concurrent_instance);
			}

			if (dbb_flags.compareExchange(old, old | DBB_sweep_in_progress))
				break;
		}

		SPTHR_DEBUG(fprintf(stderr, FB_FUNCTION " - set DBB_sweep_in_progress\n"));

		if (!(dbb_flags & DBB_sweep_starting))
		{
			SPTHR_DEBUG(fprintf(stderr, FB_FUNCTION " - createSweepLock\n"));

			createSweepLock(tdbb);
			if (!LCK_lock(tdbb, dbb_sweep_lock, LCK_EX, -1))
			{
				// clear lock error from status vector
				fb_utils::init_status(tdbb->tdbb_status_vector);

				dbb_flags &= ~DBB_sweep_in_progress;
				unableToRunSweepException(isc_sweep_concurrent_instance);
			}
		}
		else
		{
			SPTHR_DEBUG(fprintf(stderr, FB_FUNCTION " - clearSweepStarting\n"));
			attachment->att_flags |= ATT_from_thread;
			clearSweepStarting();
		}
	}

	void Database::clearSweepFlags(thread_db* tdbb)
	{
		if (!(dbb_flags & DBB_sweep_in_progress))
			return;

		if (dbb_sweep_lock)
			LCK_release(tdbb, dbb_sweep_lock);

		dbb_flags &= ~DBB_sweep_in_progress;
	}

	void Database::registerModule(Module& module)
	{
		Sync sync(&dbb_modules_sync, FB_FUNCTION);
		sync.lock(SYNC_SHARED);
		if (dbb_modules.exist(module))
			return;

		sync.unlock();
		sync.lock(SYNC_EXCLUSIVE);
		if (!dbb_modules.exist(module))
			dbb_modules.add(module);
	}

	FB_UINT64 Database::getReplSequence(thread_db* tdbb)
	{
		USHORT length = sizeof(FB_UINT64);
		if (!PAG_get_clump(tdbb, Ods::HDR_repl_seq, &length, (UCHAR*) &dbb_repl_sequence))
			return 0;

		return dbb_repl_sequence;
	}

	void Database::setReplSequence(thread_db* tdbb, FB_UINT64 sequence)
	{
		if (dbb_repl_sequence != sequence)
		{
			PAG_set_repl_sequence(tdbb, sequence);
			dbb_repl_sequence = sequence;
		}
	}

	bool Database::isReplicating(thread_db* tdbb)
	{
		const auto config = replConfig();

		if (!config || (!config->isMaster() && config->pluginName.isEmpty()))
			return false;

		Sync sync(&dbb_repl_sync, FB_FUNCTION);
		sync.lock(SYNC_SHARED);

		if (dbb_repl_state.isUnknown())
		{
			sync.unlock();
			sync.lock(SYNC_EXCLUSIVE);

			if (dbb_repl_state.isUnknown())
			{
				if (!dbb_repl_state_lock)
				{
					dbb_repl_state_lock = FB_NEW_RPT(*dbb_permanent, 0)
						Lock(tdbb, 0, LCK_repl_state, this, replStateAst);
				}

				dbb_repl_state = MET_get_repl_state(tdbb, {});

				fb_assert(dbb_repl_state_lock->lck_logical == LCK_none);
				LCK_lock(tdbb, dbb_repl_state_lock, LCK_SR, LCK_WAIT);
			}
		}

		return dbb_repl_state.asBool();
	}

	void Database::invalidateReplState(thread_db* tdbb, bool broadcast)
	{
		SyncLockGuard guard(&dbb_repl_sync, SYNC_EXCLUSIVE, FB_FUNCTION);

		dbb_repl_state.reset();

		if (!dbb_repl_state_lock)
		{
			dbb_repl_state_lock = FB_NEW_RPT(*dbb_permanent, 0)
				Lock(tdbb, 0, LCK_repl_state, this, replStateAst);
		}

		LCK_release(tdbb, dbb_repl_state_lock);

		if (broadcast)
		{
			// Signal other processes about the changed state
			ThreadStatusGuard temp_status(tdbb);

			Lock tempLock(tdbb, 0, LCK_repl_state);
			LCK_lock(tdbb, &tempLock, LCK_EX, LCK_WAIT);
			LCK_release(tdbb, &tempLock);
		}
	}

	int Database::replStateAst(void* ast_object)
	{
		Database* const dbb = static_cast<Database*>(ast_object);

		try
		{
			AsyncContextHolder tdbb(dbb, FB_FUNCTION);

			dbb->invalidateReplState(tdbb, false);
		}
		catch (const Exception&)
		{} // no-op

		return 0;
	}

	void Database::checkReplSetLock(thread_db* tdbb)
	{
		while (dbb_ast_flags & DBB_repl_reset)
		{
			{	// scope
				SyncLockGuard guard(&dbb_repl_sync, SYNC_EXCLUSIVE, FB_FUNCTION);

				if (!(dbb_ast_flags & DBB_repl_reset))
					break;

				if (!dbb_repl_set_lock)
				{
					dbb_repl_set_lock = FB_NEW_RPT(*dbb_permanent, 0)
						Lock(tdbb, 0, LCK_repl_tables, this, blockingAstReplSet);
				}

				fb_assert(dbb_repl_set_lock->lck_logical == LCK_none);

				// Never wait with dbb_repl_set_lock itself. If its request is granted while
				// this thread sleeps inside the lock manager, the lock ID is not stored yet
				// and DBB_repl_reset is still set. A blocking AST that comes at that time
				// cannot release the lock, and the lock manager does not send it again.
				// This process then keeps LCK_SR and blocks every invalidateReplSet(broadcast).
				// So take the lock without a wait. The lock ID and the flag are changed
				// under dbb_repl_sync, and the blocking AST waits for dbb_repl_sync.

				ThreadStatusGuard temp_status(tdbb);

				if (LCK_lock(tdbb, dbb_repl_set_lock, LCK_SR, LCK_NO_WAIT))
				{
					dbb_ast_flags &= ~DBB_repl_reset;
					break;
				}
			}

			// Wait with a temporary lock that has no AST, then try again.
			// dbb_repl_sync is free during the wait, so the ASTs of this process are not delayed.

			Lock tempLock(tdbb, 0, LCK_repl_tables);

			if (!LCK_lock(tdbb, &tempLock, LCK_SR, LCK_WAIT))
				status_exception::raise(tdbb->tdbb_status_vector);

			LCK_release(tdbb, &tempLock);
		}
	}

	void Database::invalidateReplSet(thread_db* tdbb, bool broadcast)
	{
		SyncLockGuard guard(&dbb_repl_sync, SYNC_EXCLUSIVE, FB_FUNCTION);

		if (!dbb_repl_set_lock)
		{
			dbb_repl_set_lock = FB_NEW_RPT(*dbb_permanent, 0)
				Lock(tdbb, 0, LCK_repl_tables, this, blockingAstReplSet);
		}

		if (!(dbb_ast_flags & DBB_repl_reset))
		{
			dbb_ast_flags |= DBB_repl_reset;
			dbb_mdc->invalidateReplSet(tdbb);
			LCK_release(tdbb, dbb_repl_set_lock);
		}

		if (broadcast)
		{
			fb_assert(dbb_repl_set_lock->lck_logical == LCK_none);

			// Signal others about the changed state
			ThreadStatusGuard temp_status(tdbb);

			Lock tempLock(tdbb, 0, LCK_repl_tables);
			LCK_lock(tdbb, &tempLock, LCK_EX, LCK_WAIT);
			LCK_release(tdbb, &tempLock);
		}
	}

	int Database::blockingAstReplSet(void* ast_object)
	{
		Database* const dbb = static_cast<Database*>(ast_object);

		try
		{
			// The lock is not passed here: a check of its ID without dbb_repl_sync
			// can skip the AST of a lock that is already granted.
			// invalidateReplSet() checks the state of the lock under dbb_repl_sync.
			AsyncContextHolder tdbb(dbb, FB_FUNCTION);

			dbb->invalidateReplSet(tdbb, false);
		}
		catch (const Exception&)
		{} // no-op

		return 0;
	}

	void Database::initGlobalObjects()
	{
		dbb_gblobj_holder.assignRefNoIncr(GlobalObjectHolder::init(getUniqueFileId(),
			dbb_filename, dbb_config));
	}

	// Find an inactive incarnation of a system request.
	Request* Database::findSystemRequest(thread_db* tdbb, USHORT id, InternalRequest which)
	{
		fb_assert(which == IRQ_REQUESTS || which == DYN_REQUESTS || which == CACHED_REQUESTS);

		auto* stPtr = &(which == IRQ_REQUESTS ? dbb_internal : dbb_dyn_req)[id];
		if (which == CACHED_REQUESTS)
		{
			auto readAccessor = dbb_internal_cached_statements.readAccessor();
			if (id >= readAccessor->getCount())
				return nullptr;

			stPtr = &(readAccessor->value(id));
		}

		Statement* statement = stPtr->load(std::memory_order_relaxed);

		// If the request hasn't been compiled, there're nothing to do.
		if (!statement)
			return nullptr;

		return statement->findRequest(tdbb);
	}

	// Store newly compiled request in the cache
	Request* Database::cacheRequest(InternalRequest which, USHORT id, Request* req)
	{
		bool ok = req->setUsed();
		fb_assert(ok);

		MutexEnsureUnlock g(dbb_internal_cached_mutex, FB_FUNCTION);

		auto* stPtr = &(which == IRQ_REQUESTS ? dbb_internal : dbb_dyn_req)[id];
		if (which == CACHED_REQUESTS)
		{
			g.enter();
			auto writeAccessor = dbb_internal_cached_statements.writeAccessor();
			if (id >= writeAccessor->getCount())
			{
				dbb_internal_cached_statements.grow(id + 1, true);
				writeAccessor = dbb_internal_cached_statements.writeAccessor();
			}
			stPtr = &(writeAccessor->value(id));
		}

		Statement* existingStmt = stPtr->load(std::memory_order_acquire);
		Statement* const compiledStmt = req->getStatement();
		if (!existingStmt)
		{
			if (stPtr->compare_exchange_strong(existingStmt, compiledStmt,
				std::memory_order_release, std::memory_order_acquire))
			{
				return req;
			}
		}

		// Someone else already stored system request in the cache
		// Let's use it
		fb_assert(existingStmt);

		thread_db* tdbb = JRD_get_thread_data();
		req->setUnused();
		compiledStmt->release(tdbb);

		return existingStmt->findRequest(tdbb);
	}

	// Methods encapsulating operations with vectors of known pages

	ULONG Database::getKnownPagesCount(SCHAR ptype)
	{
		fb_assert(ptype == pag_transactions || ptype == pag_ids);

		SyncLockGuard guard(&dbb_pages_sync, SYNC_SHARED, FB_FUNCTION);

		const auto vector =
			(ptype == pag_transactions) ? dbb_tip_pages :
			(ptype == pag_ids) ? dbb_gen_pages :
			nullptr;

		return vector ? (ULONG) vector->count() : 0;
	}

	ULONG Database::getKnownPage(SCHAR ptype, ULONG sequence)
	{
		fb_assert(ptype == pag_transactions || ptype == pag_ids);

		SyncLockGuard guard(&dbb_pages_sync, SYNC_SHARED, FB_FUNCTION);

		const auto vector =
			(ptype == pag_transactions) ? dbb_tip_pages :
			(ptype == pag_ids) ? dbb_gen_pages :
			nullptr;

		if (!vector || sequence >= vector->count())
			return 0;

		return (*vector)[sequence];
	}

	void Database::setKnownPage(SCHAR ptype, ULONG sequence, ULONG value)
	{
		fb_assert(ptype == pag_transactions || ptype == pag_ids);

		SyncLockGuard guard(&dbb_pages_sync, SYNC_EXCLUSIVE, FB_FUNCTION);

		auto& rvector = (ptype == pag_transactions) ? dbb_tip_pages : dbb_gen_pages;

		rvector = vcl::newVector(*dbb_permanent, rvector, sequence + 1);

		(*rvector)[sequence] = value;
	}

	void Database::copyKnownPages(SCHAR ptype, ULONG count, ULONG* data)
	{
		fb_assert(ptype == pag_transactions || ptype == pag_ids);

		SyncLockGuard guard(&dbb_pages_sync, SYNC_EXCLUSIVE, FB_FUNCTION);

		auto& rvector = (ptype == pag_transactions) ? dbb_tip_pages : dbb_gen_pages;

		rvector = vcl::newVector(*dbb_permanent, rvector, count);

		memcpy(rvector->memPtr(), data, count * sizeof(ULONG));
	}

	// Database::Linger class implementation

	void Database::Linger::handler()
	{
		if (active)
			JRD_shutdown_database(dbb, SHUT_DBB_RELEASE_POOLS);
	}

	void Database::Linger::reset()
	{
		if (active)
		{
			FbLocalStatus s;
			TimerInterfacePtr()->stop(&s, this);
			if (!(s->getState() & IStatus::STATE_ERRORS))
				active = false;
		}
	}

	void Database::Linger::set(unsigned seconds)
	{
		if (dbb && !active)
		{
			FbLocalStatus s;
			TimerInterfacePtr()->start(&s, this, seconds * 1000 * 1000);
			check(&s);
			active = true;
		}
	}

	void Database::Linger::destroy()
	{
		dbb = NULL;
		reset();
	}

	// Database::GlobalObjectHolder class implementation

	int Database::GlobalObjectHolder::release() const
	{
		// Release should be executed under g_mutex protection
		// in order to modify reference counter & hash table atomically
		MutexLockGuard guard(g_mutex, FB_FUNCTION);

		return RefCounted::release();
	}

	Database::GlobalObjectHolder* Database::GlobalObjectHolder::init(const string& id,
																	 const PathName& filename,
																	 RefPtr<const Config> config)
	{
		MutexLockGuard guard(g_mutex, FB_FUNCTION);

		// Get entry with incrementing ref counter, so if someone is currently destroying it, the object itself
		// will remain alive.
		RefPtr<Database::GlobalObjectHolder::DbId> entry(g_hashTable->lookup(id));
		if (entry)
		{
			auto& shutdownMutex = entry->shutdownMutex;
			// Check if someone else currently destroying GlobalObject.
			if (shutdownMutex.tryEnter(FB_FUNCTION))
			{
				// No one is destroying GlobalObject, continue init routine.
				shutdownMutex.leave();
			}
			else
			{
				// Someone is currently destroying GlobalObject, wait until he finish it to eliminate potential
				// race conditions.
				{
					MutexUnlockGuard unlockGuard(g_mutex, FB_FUNCTION);

					MutexLockGuard guard(shutdownMutex, FB_FUNCTION);
				}
				// Now we are the one who owned DbId object.
				// It also was removed from hash table, so simply delete it and recreate it next.
				fb_assert(entry->holder == nullptr);
				entry = nullptr;
			}
		}
		if (!entry)
		{
			const auto holder = FB_NEW Database::GlobalObjectHolder(id, filename, config);
			entry = makeRef(FB_NEW Database::GlobalObjectHolder::DbId(id, holder));
			g_hashTable->add(entry);
			entry->addRef();
		}

		entry->holder->addRef();
		return entry->holder;
	}

	Database::GlobalObjectHolder::~GlobalObjectHolder()
	{
		// dtor is executed under g_mutex protection

		// Stole the object from the hash table without incrementing ref counter, so we will be the one who will delete the object
		// at the end of this function.
		RefPtr<Database::GlobalObjectHolder::DbId> entry(REF_NO_INCR, g_hashTable->lookup(m_id));
		fb_assert(entry);
		fb_assert(entry->holder == this);
		// We need to unlock the global mutex to safely shutdown some managers, so lock shutdown mutex to make sure that
		// other threads will wait until we done our shutdown routine.
		// This is done to eliminate potential race conditions involving global objects, such as shared memory.
		//! Be careful with order of mutex locking: first - `g_mutex`, second - `shutdownMutex`, but after `MutexUnlockGuard`
		//! this order will be reversed, so potentially a deadlock situation may occur here.
		MutexLockGuard guard(entry->shutdownMutex, FB_FUNCTION);

		{ // scope
			// here we cleanup what should not be globally protected
			MutexUnlockGuard guard(g_mutex, FB_FUNCTION);
			if (m_replMgr)
				m_replMgr->shutdown();
		}

		m_lockMgr = nullptr;
		m_eventMgr = nullptr;
		m_replMgr = nullptr;

		if (!g_hashTable->remove(m_id))
			fb_assert(false);

		entry->holder = nullptr;

		fb_assert(m_tempCacheUsage == 0);
	}

	LockManager* Database::GlobalObjectHolder::getLockManager()
	{
		if (!m_lockMgr)
		{
			MutexLockGuard guard(m_mutex, FB_FUNCTION);

			if (!m_lockMgr)
				m_lockMgr = FB_NEW LockManager(m_id, m_config);
		}
		return m_lockMgr;
	}

	EventManager* Database::GlobalObjectHolder::getEventManager()
	{
		if (!m_eventMgr)
		{
			MutexLockGuard guard(m_mutex, FB_FUNCTION);

			if (!m_eventMgr)
				m_eventMgr = FB_NEW EventManager(m_id, m_config);
		}
		return m_eventMgr;
	}

	Replication::Manager* Database::GlobalObjectHolder::getReplManager(bool create)
	{
		if (!m_replConfig)
			return nullptr;

		if (!m_replMgr && create)
		{
			MutexLockGuard guard(m_mutex, FB_FUNCTION);

			if (!m_replMgr)
				m_replMgr = FB_NEW Replication::Manager(m_id, m_replConfig);
		}
		return m_replMgr;
	}

	Database::Database(MemoryPool* p, Firebird::IPluginConfig* pConf, bool shared)
	:	dbb_permanent(p),
		dbb_guid(Firebird::Guid::empty()),
		dbb_page_manager(this, *p),
		dbb_tablespaces(*p),
		dbb_file_id(*p),
		dbb_modules(*p),
		dbb_internal(*p),
		dbb_dyn_req(*p),
		dbb_extManager(nullptr),
		dbb_flags(shared ? DBB_shared : 0),
		dbb_shutdown_mode(shut_mode_online),
		dbb_filename(*p),
		dbb_database_name(*p),
#ifdef HAVE_ID_BY_NAME
		dbb_id(*p),
#endif
		dbb_owner(*p),
		dbb_pools(*p, 4),
		dbb_sort_buffers(*p),
		dbb_gc_fini(*p, garbage_collector, THREAD_medium),
		dbb_stats(*p),
		dbb_lock_owner_id(getLockOwnerId()),
		dbb_tip_cache(NULL),
		dbb_creation_date(Firebird::TimeZoneUtil::getCurrentGmtTimeStamp()),
		dbb_external_file_directory_list(NULL),
		dbb_init_fini(FB_NEW_POOL(*getDefaultMemoryPool()) ExistenceRefMutex()),
		dbb_linger_seconds(0),
		dbb_linger_end(0),
		dbb_plugin_config(pConf),
		dbb_repl_sequence(0),
		dbb_replica_mode(REPLICA_NONE),
		dbb_compatibility_index(~0U),
		dbb_dic(*p),
		dbb_mdc(FB_NEW_POOL(*p) MetadataCache(*p)),
		dbb_user_ids(*p),
		dbb_del_pages(*p)
	{
		dbb_pools.add(p);

		dbb_internal.grow(irq_MAX);
		dbb_dyn_req.grow(drq_MAX);

		// The replication set lock is not taken yet, so the first call of
		// checkReplSetLock() must take it. Otherwise this process caches
		// the replication state of relations without the lock and never gets
		// the AST when another process changes the replication set.
		dbb_ast_flags |= DBB_repl_reset;
	}

	bool Database::GlobalObjectHolder::incTempCacheUsage(FB_SIZE_T size)
	{
		if (m_tempCacheUsage + size > m_tempCacheLimit)
			return false;

		const auto old = m_tempCacheUsage.fetch_add(size);
		if (old + size > m_tempCacheLimit)
		{
			m_tempCacheUsage.fetch_sub(size);
			return false;
		}

		return true;
	}

	void Database::GlobalObjectHolder::reserveTempCache(FB_SIZE_T size)
	{
		m_tempCacheUsage.fetch_add(size);
	}

	void Database::GlobalObjectHolder::decTempCacheUsage(FB_SIZE_T size)
	{
		fb_assert(m_tempCacheUsage >= size);

		m_tempCacheUsage.fetch_sub(size);
	}

	GlobalPtr<Database::GlobalObjectHolder::DbIdHash>
		Database::GlobalObjectHolder::g_hashTable;
	GlobalPtr<Mutex> Database::GlobalObjectHolder::g_mutex;

	void Database::releaseSystemRequests(thread_db* tdbb)
	{
		for (auto& itr : dbb_internal)
		{
			auto* stmt = itr.load(std::memory_order_relaxed);
			if (stmt)
				stmt->release(tdbb);
		}

		for (auto& itr : dbb_dyn_req)
		{
			auto* stmt = itr.load(std::memory_order_relaxed);
			if (stmt)
				stmt->release(tdbb);
		}

		auto writeAccessor = dbb_internal_cached_statements.writeAccessor();
		for (unsigned int n = 0; n < writeAccessor->getCount(); ++n)
		{
			auto* stmt = writeAccessor->value(n).load(std::memory_order_relaxed);
			if (stmt)
				stmt->release(tdbb);
		}
	}

	UserId* Database::getUserId(const MetaString& userName)
	{
		UserId* result = NULL;
		if (!dbb_user_ids.get(userName, result))
		{
			result = FB_NEW_POOL(*dbb_permanent) UserId(*dbb_permanent);
			result->setUserName(userName);
			dbb_user_ids.put(userName, result);
		}
		return result;
	}

	void Database::markForDelete(RelationPermanent* relation)
	{
		MutexLockGuard g(dbb_del_pages_mutex, FB_FUNCTION);

#ifdef DEV_BUILD
		FB_SIZE_T dummy;
		bool rc = dbb_del_pages.findEx(
			[relation](const DelPagesMarker& item) -> int
			{
				return item.relation == relation ? 0 : 1;
			},
			dummy);
		fb_assert(!rc);
#endif

		dbb_del_pages.add({dbb_next_transaction, relation});
	}

	void Database::clearDeleteMark(RelationPermanent* relation)
	{
		MutexLockGuard guard(dbb_del_pages_mutex, FB_FUNCTION);

		FB_SIZE_T pos;
		bool found = dbb_del_pages.findEx(
			[relation](const DelPagesMarker& item) -> int
			{
				return item.relation == relation ? 0 : 1;
			},
			pos);

		if (found)
			dbb_del_pages.remove(pos);
	}

	void Database::deleteTempPages(thread_db* tdbb, TraNumber oldestActive)
	{
		// check for data presence is safe even w/o mutex locked
		// normally there is no data in array
		if (!dbb_del_pages.hasData())
			return;

		MutexLockGuard g(dbb_del_pages_mutex, FB_FUNCTION);
		while (dbb_del_pages.hasData() && dbb_del_pages[0].tran < oldestActive)
		{
			auto* relation = dbb_del_pages[0].relation;
			dbb_del_pages.remove(0u);

			MutexUnlockGuard checkout(dbb_del_pages_mutex, FB_FUNCTION);
			relation->freePages(tdbb);
		}
	}


} // namespace
