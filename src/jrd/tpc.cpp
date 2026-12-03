/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		tpc.cpp
 *	DESCRIPTION:	TIP Cache for Database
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
 */

#include "firebird.h"
#include "../jrd/jrd.h"
#include "../jrd/ods.h"
#include "../jrd/tra.h"
#include "../jrd/pag.h"
#include "../jrd/cch_proto.h"
#include "../jrd/lck_proto.h"
#include "../jrd/ods_proto.h"
#include "../jrd/tpc_proto.h"
#include "../jrd/tra_proto.h"
#include "../jrd/replication/Publisher.h"
#include "../common/isc_proto.h"

#include <sys/stat.h>

using namespace Firebird;

namespace Jrd {

static int stateFromCommitNumber(CommitNumber stateCn)
{
	switch (stateCn)
	{
	case CN_ACTIVE:
		return tra_active;

	case CN_LIMBO:
		return tra_limbo;

	case CN_DEAD:
		return tra_dead;

	default:
		return tra_committed;
	}
}

void TipCache::MemoryInitializer::mutexBug(int osErrorCode, const char* text)
{
	string msg;
	msg.printf("TPC: mutex %s error, status = %d", text, osErrorCode);
	fb_utils::logAndDie(msg.c_str());
}

bool TipCache::GlobalTpcInitializer::initialize(Firebird::SharedMemoryBase* sm, bool initFlag)
{
	GlobalTpcHeader* header = static_cast<GlobalTpcHeader*>(sm->sh_mem_header);
	thread_db* tdbb = JRD_get_thread_data();
	Database* dbb = tdbb->getDatabase();

	if (!initFlag)
	{
		m_cache->initTransactionsPerBlock(header->tpc_block_size);
		m_cache->mapInventoryPages(tdbb, header);
		return true;
	}

	// Initialize the shared data header
	header->init(SharedMemoryBase::SRAM_TPC_HEADER, TPC_VERSION);

	header->latest_commit_number.store(CN_PREHISTORIC, std::memory_order_relaxed);
	header->latest_statement_id.store(0, std::memory_order_relaxed);
	header->tpc_block_size = dbb->dbb_config->getTipCacheBlockSize();

	AutoSetRestore<bool> setExcl(&m_cache->m_exclusive, true);
	m_cache->initTransactionsPerBlock(header->tpc_block_size);
	m_cache->loadInventoryPages(tdbb, header);
	return true;
}

bool TipCache::SnapshotsInitializer::initialize(Firebird::SharedMemoryBase* sm, bool initFlag)
{
	if (!initFlag)
		return true;

	SnapshotList* header = static_cast<SnapshotList*>(sm->sh_mem_header);

	// Initialize the shared data header
	header->init(SharedMemoryBase::SRAM_TPC_SNAPSHOTS, TPC_VERSION);

	header->slots_used.store(0, std::memory_order_relaxed);
	header->min_free_slot = 0;
	const ULONG dataSize = sm->sh_mem_length_mapped - offsetof(SnapshotList, slots[0]);
	header->slots_allocated.store(dataSize / sizeof(SnapshotData), std::memory_order_relaxed);

	memset(header->slots, 0, dataSize);

	return true;
}

bool TipCache::MemBlockInitializer::initialize(Firebird::SharedMemoryBase* sm, bool initFlag)
{
	if (!initFlag)
		return true;

	TransactionStatusBlock* header = static_cast<TransactionStatusBlock*>(sm->sh_mem_header);

	// If mapped file exists already, check its contents to make sure it is ok to use it
	const bool doInit = !m_fileExists || (sm->sh_mem_length_mapped < m_blockSize) || !checkHeader(header);

	if (doInit)
	{
		// Initialize the shared data header
		header->init(SharedMemoryBase::SRAM_TPC_BLOCK, TPC_VERSION);
		memset(header->data, 0, sm->sh_mem_length_mapped - offsetof(TransactionStatusBlock, data[0]));
	}

	fb_assert(header->data->is_lock_free());

	return true;
}

bool TipCache::MemBlockInitializer::checkHeader(const TransactionStatusBlock* header)
{
	return (header->mhb_type == SharedMemoryBase::SRAM_TPC_BLOCK &&
			header->mhb_header_version == MemoryHeader::HEADER_VERSION &&
			header->mhb_version == TPC_VERSION);
}


TipCache::TipCache(Database* dbb)
	: m_tpcHeader(NULL), m_snapshots(NULL), m_transactionsPerBlock(0),
	  m_lock(nullptr), m_exclusive(false),
	  globalTpcInitializer(this), snapshotsInitializer(this),
	  m_blocks_memory(*dbb->dbb_permanent)
{
}

TipCache::~TipCache()
{
	// Make sure that object is finalized before being deleted
	fb_assert(!m_blocks_memory.getFirst());
	fb_assert(!m_snapshots);
	fb_assert(!m_tpcHeader);
	fb_assert(m_transactionsPerBlock == 0);
	fb_assert((!m_lock.hasData()) || m_lock->lck_logical == LCK_none);

	// Avoid worse case
	if (m_lock.hasData() && (m_lock->lck_logical != LCK_none))
		LCK_release(JRD_get_thread_data(), m_lock);
}

void TipCache::finalizeTpc(thread_db* tdbb)
{
	// check for finalizeTpc() called more than once
	if (!m_lock.hasData())
		return;

	// To avoid race conditions, this function might only
	// be called during database shutdown when AST delivery is already disabled

	// wait for all initializing processes (PR)
	if (!LCK_convert(tdbb, m_lock, LCK_SW, LCK_WAIT))
		ERR_bugcheck_msg("Unable to convert TPC lock (SW)");

	m_exclusive = LCK_convert(tdbb, m_lock, LCK_EX, LCK_NO_WAIT);

	// Release locks and deallocate all shared memory structures
	if (m_blocks_memory.getFirst())
	{
		do
		{
			StatusBlockData* cur = m_blocks_memory.current();
			delete cur;
		} while (m_blocks_memory.getNext());
	}

	if (m_exclusive && m_tpcHeader)
		releaseSharedMemory(tdbb, 0, 0);

	if (m_snapshots)
	{
		if (m_exclusive)
			m_snapshots->removeMapFile();

		delete m_snapshots;
		m_snapshots = NULL;
	}

	if (m_tpcHeader)
	{
		if (m_exclusive)
			m_tpcHeader->removeMapFile();

		delete m_tpcHeader;
		m_tpcHeader = NULL;
	}

	m_blocks_memory.clear();
	m_transactionsPerBlock = 0;

	LCK_release(tdbb, m_lock);
	m_lock.reset();
}

CommitNumber TipCache::cacheState(TraNumber number)
{
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	TraNumber oldest = header->oldest_transaction.load(std::memory_order_relaxed);

	if (number < oldest)
		return CN_PREHISTORIC;

	// It is possible to amortize barrier in getTransactionStatusBlock
	// over large number of operations, if our callers are made aware of
	// TransactionStatusBlock granularity and iterate over transactions
	// directly. But since this function is not really called too frequently,
	// it should not matter and we leave interface "as is" for now.
	TpcBlockNumber blockNumber = number / m_transactionsPerBlock;
	ULONG offset = number % m_transactionsPerBlock;
	TransactionStatusBlock* block = getTransactionStatusBlock(header, blockNumber);

	// This should not really happen ever
	fb_assert(block);

	if (!block)
		return CN_PREHISTORIC;

	// Barrier is not needed here when we are reading state from cache
	// because all callers of this function are prepared to handle
	// slightly out-dated information and will take slow path if necessary
	CommitNumber state = block->data[offset];

	return state;
}

void TipCache::initializeTpc(thread_db *tdbb)
{
	Database* dbb = tdbb->getDatabase();

	// Initialization can only be called on a TipCache that is not initialized
	fb_assert(!m_transactionsPerBlock);

	m_lock = FB_NEW_RPT(*dbb->dbb_permanent, 0) Lock(tdbb, 0, LCK_tpc_init);

	// wait for finalizers (SW) locks
	if (!LCK_lock(tdbb, m_lock, LCK_PR, LCK_WAIT))
		ERR_bugcheck_msg("Unable to obtain TPC lock (PR)");

	string fileName;
	fileName.printf(TPC_HDR_FILE, dbb->getUniqueFileId().c_str());

	try
	{
		m_tpcHeader = FB_NEW_POOL(*dbb->dbb_permanent) SharedMemory<GlobalTpcHeader>(
			fileName.c_str(), sizeof(GlobalTpcHeader), &globalTpcInitializer);
	}
	catch (const Exception& ex)
	{
		iscLogException("TPC: Cannot initialize the shared memory region (header)", ex);

		LCK_convert(tdbb, m_lock, LCK_SR, LCK_WAIT);	// never fails
		finalizeTpc(tdbb);
		throw;
	}

	fb_assert(m_tpcHeader->getHeader()->mhb_version == TPC_VERSION);

	try
	{
		fileName.printf(SNAPSHOTS_FILE, dbb->getUniqueFileId().c_str());
		m_snapshots = FB_NEW_POOL(*dbb->dbb_permanent) SharedMemory<SnapshotList>(
			fileName.c_str(), dbb->dbb_config->getSnapshotsMemSize(), &snapshotsInitializer);
	}
	catch (const Exception& ex)
	{
		iscLogException("TPC: Cannot initialize the shared memory region (snapshots)", ex);

		LCK_convert(tdbb, m_lock, LCK_SR, LCK_WAIT);	// never fails
		finalizeTpc(tdbb);
		throw;
	}

	fb_assert(m_snapshots->getHeader()->mhb_version == TPC_VERSION);

	LCK_convert(tdbb, m_lock, LCK_SR, LCK_WAIT);	// never fails
}

void TipCache::initTransactionsPerBlock(ULONG blockSize)
{
	if (m_transactionsPerBlock)
		return;

	const ULONG dataOffset = static_cast<ULONG>(offsetof(TransactionStatusBlock, data[0]));
	m_transactionsPerBlock = (blockSize - dataOffset) / sizeof(CommitNumber);
}

void TipCache::loadInventoryPages(thread_db* tdbb, GlobalTpcHeader* header)
{
	// check the header page for the oldest and newest transaction numbers

#ifdef SUPERSERVER_V2
	Database* dbb = tdbb->getDatabase();
	const TraNumber top = dbb->dbb_next_transaction;
	const TraNumber hdr_oldest = dbb->dbb_oldest_transaction;
#else
	WIN window(HEADER_PAGE_NUMBER);
	const Ods::header_page* header_page = (Ods::header_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_header);
	const TraNumber hdr_oldest_transaction = Ods::getOIT(header_page);
	const TraNumber hdr_next_transaction = Ods::getNT(header_page);
	const AttNumber hdr_attachment_id = Ods::getAttID(header_page);
	CCH_RELEASE(tdbb, &window);
#endif

	header->oldest_transaction.store(hdr_oldest_transaction, std::memory_order_relaxed);
	header->latest_attachment_id.store(hdr_attachment_id, std::memory_order_relaxed);
	header->latest_transaction_id.store(hdr_next_transaction, std::memory_order_relaxed);

	// Check if TIP has any interesting transactions.
	// At database creation time, it doesn't and the code below breaks
	// if there isn't a single one transaction to care about.
	if (hdr_oldest_transaction >= hdr_next_transaction)
		return;

	// Round down the oldest to a multiple of four, which puts the
	// transaction in temporary buffer on a byte boundary
	TraNumber base = hdr_oldest_transaction & ~TRA_MASK;

	const FB_SIZE_T buffer_length = (hdr_next_transaction + 1 - base + TRA_MASK) / 4;
	Firebird::Array<UCHAR> transactions(buffer_length);

	UCHAR* buffer = transactions.begin();
	TRA_get_inventory(tdbb, buffer, base, hdr_next_transaction);

	static const CommitNumber init_state_mapping[4] = {CN_ACTIVE, CN_LIMBO, CN_DEAD, CN_PREHISTORIC};

	TpcBlockNumber blockNumber = hdr_oldest_transaction / m_transactionsPerBlock;
	ULONG transOffset = hdr_oldest_transaction % m_transactionsPerBlock;
	TransactionStatusBlock* statusBlock = getTransactionStatusBlock(header, blockNumber);

	for (TraNumber t = hdr_oldest_transaction; ; )
	{
		int state = TRA_state(buffer, base, t);
		CommitNumber cn = init_state_mapping[state];

		// Barrier is not needed as our thread is the only one here.
		// At the same time, simple write to a volatile variable is not good
		// as it is not deterministic. Some compilers generate barriers and some do not.
		(statusBlock->data + transOffset)->store(cn, std::memory_order_relaxed);

		if (++t > hdr_next_transaction)
			break;

		if (++transOffset == m_transactionsPerBlock)
		{
			blockNumber++;
			transOffset = 0;
			statusBlock = getTransactionStatusBlock(header, blockNumber);
		}
	}
}

void TipCache::mapInventoryPages(thread_db* tdbb, GlobalTpcHeader* header)
{
	const Database* dbb = tdbb->getDatabase();

	TpcBlockNumber blockNumber = header->oldest_transaction / m_transactionsPerBlock;
	const TpcBlockNumber lastNumber =
		MAX(header->latest_transaction_id.load(), dbb->dbb_next_transaction) / m_transactionsPerBlock;

	for (; blockNumber <= lastNumber; blockNumber++)
		getTransactionStatusBlock(header, blockNumber);
}

TipCache::StatusBlockData::StatusBlockData(thread_db* tdbb, TipCache* tipCache, ULONG blockSize, TpcBlockNumber blkNumber)
	: blockNumber(blkNumber),
	  memory(NULL),
	  existenceLock(tdbb, sizeof(TpcBlockNumber), LCK_tpc_block, this, tpc_block_blocking_ast),
	  cache(tipCache),
	  acceptAst(false)
{
	Database* dbb = tdbb->getDatabase();

	existenceLock.setKey(blockNumber);

	if (!LCK_lock(tdbb, &existenceLock, LCK_PR, LCK_WAIT))
		ERR_bugcheck_msg("Unable to obtain memory block lock");

	PathName fileName = makeSharedMemoryFileName(dbb, blockNumber, false);

	// File for block "blockNumber" may have already been created by another process.
	// If that process has gone, it could be that nobody holds lock on that file and
	// we will be asked to initialize new memory mapping.
	// Take care to not clear contents of a valid file in such case.

	bool fileExists = false;
	if (!cache->m_exclusive)
	{
		PathName fullName = makeSharedMemoryFileName(dbb, blockNumber, true);
		struct stat fileStat;

		if (os_utils::stat(fullName.c_str(), &fileStat) == 0)
			fileExists = (fileStat.st_size >= blockSize);
	}

	try
	{
		MemBlockInitializer initializer(cache, blockSize, fileExists);

		memory = FB_NEW_POOL(*dbb->dbb_permanent) Firebird::SharedMemory<TransactionStatusBlock>(
			fileName.c_str(),
			fileExists ? 0 : blockSize,		// pass zero to preserve contents of existing file
			&initializer);

		LCK_convert(tdbb, &existenceLock, LCK_SR, LCK_WAIT);	// never fails
		acceptAst = true;
	}
	catch (const Exception& ex)
	{
		iscLogException("TPC: Cannot initialize the shared memory region (header)", ex);
		LCK_release(tdbb, &existenceLock);
		throw;
	}

	fb_assert(MemBlockInitializer::checkHeader(memory->getHeader()));
}

PathName TipCache::StatusBlockData::makeSharedMemoryFileName(Database* dbb, TpcBlockNumber n, bool fullPath)
{
	PathName fileName;
	fileName.printf(TPC_BLOCK_FILE, dbb->getUniqueFileId().c_str(), n);
	if (!fullPath)
		return fileName;

	TEXT expanded_filename[MAXPATHLEN];
	iscPrefixLock(expanded_filename, fileName.c_str(), false);
	return PathName(expanded_filename);
}

TipCache::StatusBlockData::~StatusBlockData()
{
	thread_db* tdbb = JRD_get_thread_data();
	clear(tdbb);
}

void TipCache::StatusBlockData::clear(thread_db* tdbb)
{
	// memory could be already released at tpc_block_blocking_ast
	PathName fName;
	if (memory)
	{
		// wait for all initializing processes (PR)
		acceptAst = false;

		TraNumber oldest;
		if (cache->m_tpcHeader)
			oldest = cache->m_tpcHeader->getHeader()->oldest_transaction.load(std::memory_order_relaxed);
		else
		{
			Database* dbb = tdbb->getDatabase();
			if (dbb->dbb_flags & DBB_shared)
				oldest = dbb->dbb_oldest_transaction;
			else
			{
				WIN window(HEADER_PAGE_NUMBER);
				const Ods::header_page* header_page = (Ods::header_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_header);
				oldest = Ods::getOIT(header_page);
				CCH_RELEASE(tdbb, &window);
			}
		}

		const bool oldBlock = blockNumber < (oldest / cache->m_transactionsPerBlock);

		// old block => send AST
		if (oldBlock && !LCK_convert(tdbb, &existenceLock, LCK_SW, LCK_WAIT))
		{
			ERR_bugcheck_msg("Unable to convert TPC lock (SW)");
		}

		if (oldBlock || cache->m_exclusive)
		{
			if (LCK_lock(tdbb, &existenceLock, LCK_EX, LCK_NO_WAIT))
				memory->removeMapFile();
			else
				tdbb->tdbb_status_vector->init();
		}

		delete memory;
		memory = NULL;
	}

	LCK_release(tdbb, &existenceLock);
}

TipCache::TransactionStatusBlock* TipCache::createTransactionStatusBlock(ULONG blockSize, TpcBlockNumber blockNumber)
{
	fb_assert(m_sync_status.ourExclusiveLock());

	thread_db* tdbb = JRD_get_thread_data();
	Database* dbb = tdbb->getDatabase();

	StatusBlockData* blockData = FB_NEW_POOL(*dbb->dbb_permanent)
		StatusBlockData(tdbb, this, blockSize, blockNumber);

	m_blocks_memory.add(blockData);

	return blockData->memory->getHeader();
}

TipCache::TransactionStatusBlock* TipCache::getTransactionStatusBlock(GlobalTpcHeader* header, TpcBlockNumber blockNumber)
{
	// This is a double-checked locking pattern. SyncLockGuard uses atomic ops internally and should be cheap
	TransactionStatusBlock* block = NULL;
	{
		SyncLockGuard sync(&m_sync_status, SYNC_SHARED, "TipCache::getTransactionStatusBlock");
		BlocksMemoryMap::ConstAccessor acc(&m_blocks_memory);
		if (acc.locate(blockNumber))
			block = acc.current()->memory->getHeader();
	}

	if (!block)
	{
		SyncLockGuard sync(&m_sync_status, SYNC_EXCLUSIVE, "TipCache::getTransactionStatusBlock");
		BlocksMemoryMap::ConstAccessor acc(&m_blocks_memory);
		if (acc.locate(blockNumber))
			block = acc.current()->memory->getHeader();
		else
		{
			// Check if block might be too old to be created.
			const TraNumber oldest = header->oldest_transaction.load(std::memory_order_relaxed);
			if (blockNumber >= oldest / m_transactionsPerBlock)
			{
				block = createTransactionStatusBlock(header->tpc_block_size, blockNumber);

				// Check if the block is not obsolete at the moment
				const TraNumber oldest2 = header->oldest_transaction.load(std::memory_order_relaxed);

				if (blockNumber < oldest2 / m_transactionsPerBlock)
				{
					if (m_blocks_memory.locate(blockNumber))
					{
						auto data = m_blocks_memory.current();
						m_blocks_memory.fastRemove();
						delete data;
					}

					sync.unlock();
					return nullptr;
				}
			}
			else
				sync.unlock();
		}
	}
	return block;
}

TraNumber TipCache::findStates(TraNumber minNumber, TraNumber maxNumber, ULONG mask, int& state)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	TransactionStatusBlock* statusBlock;
	TpcBlockNumber blockNumber;
	ULONG transOffset;

	do
	{
		TraNumber oldest = header->oldest_transaction.load(std::memory_order_relaxed);

		if (minNumber < oldest)
			minNumber = oldest;

		blockNumber = minNumber / m_transactionsPerBlock;
		transOffset = minNumber % m_transactionsPerBlock;
		statusBlock = getTransactionStatusBlock(header, blockNumber);
	} while (!statusBlock);

	for (TraNumber t = minNumber; ; )
	{
		// Barrier is not needed here. Slightly out-dated information shall be ok here.
		// Such transaction shall already be considered active by our caller.
		// TODO: check if this assumption is indeed correct.

		CommitNumber cn = (statusBlock->data + transOffset)->load(std::memory_order_relaxed);
		switch (cn)
		{
		case CN_ACTIVE:
			state = tra_active;
			break;

		case CN_LIMBO:
			state = tra_limbo;
			break;

		case CN_DEAD:
			state = tra_dead;
			break;

		case CN_MAX_NUMBER:
			fb_assert(false);	// fall thru

		default:
			state = tra_committed;
			break;
		}

		if (((1 << state) & mask) != 0)
			return t;

		if (++t >= maxNumber)
			break;

		if (++transOffset == m_transactionsPerBlock)
		{
			blockNumber++;
			transOffset = 0;
			statusBlock = getTransactionStatusBlock(header, blockNumber);
		}
	}

	return 0;
}

CommitNumber TipCache::setState(TraNumber number, int state)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// over large number of operations, if our callers are made aware of
	// TransactionStatusBlock granularity and iterate over transactions
	// directly. But since this function is not really called too frequently,
	// it should not matter and we leave interface "as is" for now.
	TpcBlockNumber blockNumber = number / m_transactionsPerBlock;
	ULONG offset = number % m_transactionsPerBlock;
	TransactionStatusBlock* block = getTransactionStatusBlock(header, blockNumber);

	// This should not really happen
	if (!block)
		ERR_bugcheck_msg("TPC: Attempt to change state of old transaction");

	std::atomic<CommitNumber>* statePtr = block->data + offset;
	CommitNumber oldStateCn = statePtr->load(std::memory_order_relaxed);
	switch (state)
	{
		case tra_committed:
		{
			if (oldStateCn == CN_DEAD)
				ERR_bugcheck_msg("TPC: Attempt to commit dead transaction");

			// If transaction is already committed - do nothing
			if (oldStateCn >= CN_PREHISTORIC && oldStateCn <= CN_MAX_NUMBER)
				return oldStateCn;

			// We verified for all other cases, transaction must either be Active or in Limbo
			fb_assert(oldStateCn == CN_ACTIVE || oldStateCn == CN_LIMBO);

			// Paranoid check against CN_ACTIVE state got from obsolete re-created TPC block.
			if ((oldStateCn == CN_ACTIVE) && (number < header->oldest_transaction.load(std::memory_order_relaxed)))
			{
				gds__log("TPC BUG: Rejected attempt to generate new CN for old committed transaction %" UQUADFORMAT, number);
				fb_assert(false);
				return CN_PREHISTORIC;
			}

			// Generate new commit number
			CommitNumber newCommitNumber = header->latest_commit_number++ + 1;

			statePtr->store(newCommitNumber, std::memory_order_relaxed);
			return newCommitNumber;
		}

		case tra_limbo:
			if (oldStateCn == CN_LIMBO)
				return CN_LIMBO;

			if (oldStateCn != CN_ACTIVE)
				ERR_bugcheck_msg("TPC: Attempt to mark inactive transaction to be in limbo");

			statePtr->store(CN_LIMBO, std::memory_order_relaxed);

			return CN_LIMBO;

		case tra_dead:
			if (oldStateCn == CN_DEAD)
				return CN_DEAD;

			if (oldStateCn != CN_ACTIVE && oldStateCn != CN_LIMBO)
				ERR_bugcheck_msg("TPC: Attempt to mark inactive transaction to be dead");

			statePtr->store(CN_DEAD, std::memory_order_relaxed);

			return CN_DEAD;

		default:
			ERR_bugcheck_msg("TPC: Attempt to mark invalid transaction state");
			return CN_ACTIVE; // silence the compiler
	}
}

CommitNumber TipCache::snapshotState(thread_db* tdbb, TraNumber number)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);

	// Get data from cache
	CommitNumber stateCn = cacheState(number);

	// Transaction is committed or dead?
	if (stateCn == CN_DEAD || (stateCn >= CN_PREHISTORIC && stateCn <= CN_MAX_NUMBER))
		return stateCn;

	// We excluded all other cases above
	fb_assert(stateCn == CN_ACTIVE || stateCn == CN_LIMBO);

	// Query lock data for a transaction; if we can then we know it is still active.
	//
	// This logic differs from original TPC implementation as follows:
	// 1. We use read_data instead of taking a lock, to avoid possible race conditions
	//    (they were probably not causing much harm, but consistency is a good thing)
	// 2. Old TPC returned tra_active for transactions in limbo, which was not correct
	//
	// hvlad: tra_active is correct here as it allows caller to wait for prepared but
	// still active transaction
	Lock temp_lock(tdbb, sizeof(TraNumber), LCK_tra);
	temp_lock.setKey(number);

	if (LCK_read_data(tdbb, &temp_lock))
		return CN_ACTIVE;

	// Transaction in limbo could be reconnected (by gfix, for example) and then
	// committed or rolled back while we read its state from TIP. Reconnected
	// transaction holds its lock in write mode, so take the lock in read mode to
	// make sure the state does not change until it is put into the cache.
	// Do not wait for the lock: caller could hold a page latch.
	{	// scope
		ThreadStatusGuard temp_status(tdbb);

		if (!LCK_lock(tdbb, &temp_lock, LCK_read, LCK_NO_WAIT))
			return CN_ACTIVE;
	}

	Cleanup releaseLock([&]
	{
		LCK_release(tdbb, &temp_lock);
	});

	return lockedState(tdbb, number);
}

CommitNumber TipCache::lockedState(thread_db* tdbb, TraNumber number)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);

	// The state could be put into the cache before the caller got the lock
	const CommitNumber stateCn = cacheState(number);

	if (stateCn == CN_DEAD || (stateCn >= CN_PREHISTORIC && stateCn <= CN_MAX_NUMBER))
		return stateCn;

	// Go to disk, and obtain state of our transaction from TIP
	const int state = TRA_fetch_state(tdbb, number);

	if (state == tra_active)
	{
		// We already know for sure that this transaction cannot be active,
		// so mark it dead now to avoid more work in the future
		REPL_trans_cleanup(tdbb, number);
		TRA_set_state(tdbb, 0, number, tra_dead); // This will update TIP cache
		return CN_DEAD;
	}

	// Update cache and return new state
	return setState(number, state);
}

void TipCache::updateOldestTransaction(thread_db *tdbb, TraNumber oldest, TraNumber oldestSnapshot)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	TraNumber oldestNew = MIN(oldest, oldestSnapshot);
	TraNumber oldestNow = header->oldest_transaction.load(std::memory_order_relaxed);
	if (oldestNew > oldestNow)
	{
		header->oldest_transaction.store(oldestNew, std::memory_order_relaxed);
		releaseSharedMemory(tdbb, oldestNow, oldestNew);
	}
}

int TipCache::tpc_block_blocking_ast(void* arg)
{
	StatusBlockData* data = static_cast<StatusBlockData*>(arg);

	try
	{
		Database* dbb = data->existenceLock.lck_dbb;
		AsyncContextHolder tdbb(dbb, FB_FUNCTION);

		// Should we try to process AST?
		if (!data->acceptAst)
			return 0;

		TipCache* cache = data->cache;
		TraNumber oldest =
			cache->m_tpcHeader->getHeader()->oldest_transaction.load(std::memory_order_relaxed);

		// Is data block really old?
		if (data->blockNumber >= oldest / cache->m_transactionsPerBlock)
			return 0;

		// Release shared memory
		if (data->memory)
		{
			delete data->memory;
			data->memory = NULL;
		}
		LCK_release(tdbb, &data->existenceLock);
	}
	catch (const Exception&)
	{ }

	return 0;
}

void TipCache::releaseSharedMemory(thread_db* tdbb, TraNumber oldest_old, TraNumber oldest_new)
{
	Database* dbb = tdbb->getDatabase();

	TpcBlockNumber lastInterestingBlockNumber;
	if (m_exclusive)
	{
		lastInterestingBlockNumber =
			MAX(dbb->dbb_next_transaction, m_tpcHeader->getHeader()->latest_transaction_id.load()) /
			m_transactionsPerBlock;
	}
	else
	{
		lastInterestingBlockNumber = oldest_new / m_transactionsPerBlock;

		// If we didn't cross block boundary - there is nothing to do.
		// Note that due to the fuzziness of our caller's memory access to variables
		// there is an unlikely possibility that we might lose one such event.
		// This is not too bad, and next such event will clean things up.
		if (oldest_old / m_transactionsPerBlock == lastInterestingBlockNumber)
			return;

		if (lastInterestingBlockNumber < SAFETY_GAP_BLOCKS + 1)
			return;

		lastInterestingBlockNumber -= SAFETY_GAP_BLOCKS + 1;
	}

	// Populate array of blocks that might be unmapped and deleted.
	// We scan for blocks to clean up in descending order, but delete them in
	// ascending order to ensure for robust operation.
	HalfStaticArray<TpcBlockNumber, 16> blocksToCleanup;

	for (TpcBlockNumber blockNumber = lastInterestingBlockNumber; ;)
	{
		PathName fileName = StatusBlockData::makeSharedMemoryFileName(dbb, blockNumber, true);

		struct stat st;
		// If file is not found -- look no further
		if (os_utils::stat(fileName.c_str(), &st) != 0)
			break;

		blocksToCleanup.add(blockNumber);

		if (blockNumber-- == 0)
			break;
	}

	if (blocksToCleanup.isEmpty())
		return;

	SyncLockGuard sync(&m_sync_status, SYNC_EXCLUSIVE, "TipCache::releaseSharedMemory");
	while (blocksToCleanup.hasData())
	{
		TpcBlockNumber blockNumber = blocksToCleanup.pop();

		if (m_blocks_memory.locate(blockNumber))
		{
			StatusBlockData* block = m_blocks_memory.current();
			m_blocks_memory.fastRemove();
			delete block;
		}

		// Signal other processes to release resources
		Lock temp(tdbb, sizeof(TpcBlockNumber), LCK_tpc_block);
		temp.setKey(blockNumber);
		if (!LCK_lock(tdbb, &temp, LCK_EX, LCK_WAIT))
		{
			gds__log("TPC BUG: Unable to obtain cleanup lock for block %" UQUADFORMAT, blockNumber);
			fb_assert(false);
			break;
		}

		// Always delete file when EX lock is taken
		PathName fileName = StatusBlockData::makeSharedMemoryFileName(dbb, blockNumber, true);
		unlink(fileName.c_str());

		LCK_release(tdbb, &temp);
	}
}

SnapshotHandle TipCache::allocateSnapshotSlot(SnapshotHandle minSlot)
{
	// Try finding available slot
	SnapshotList* snapshots = m_snapshots->getHeader();

	// Scan previously used slots first
	SnapshotHandle slotNumber;

	ULONG slots_used = snapshots->slots_used.load(std::memory_order_relaxed);
	for (slotNumber = MAX(snapshots->min_free_slot, minSlot); slotNumber < slots_used; slotNumber++)
	{
		if (!snapshots->slots[slotNumber].attachment_id.load(std::memory_order_relaxed))
			return slotNumber;
	}

	// See if we have some space left in the snapshots block
	if (slotNumber < snapshots->slots_allocated.load(std::memory_order_relaxed))
	{
		snapshots->slots_used.store(slotNumber + 1, std::memory_order_release);
		return slotNumber;
	}

#ifdef HAVE_OBJECT_MAP
	LocalStatus ls;
	CheckStatusWrapper localStatus(&ls);
	if (!m_snapshots->remapFile(&localStatus, m_snapshots->sh_mem_length_mapped * 2, true))
	{
		status_exception::raise(&localStatus);
	}

	snapshots = m_snapshots->getHeader();

	const auto oldAllocated = snapshots->slots_allocated.load(std::memory_order_relaxed);

	snapshots->slots_allocated.store(
		static_cast<ULONG>((m_snapshots->sh_mem_length_mapped - offsetof(SnapshotList, slots[0])) / sizeof(SnapshotData)),
		std::memory_order_release);

	const auto nowAllocated = snapshots->slots_allocated.load(std::memory_order_relaxed);
	memset(snapshots->slots + oldAllocated, 0, (nowAllocated - oldAllocated) * sizeof(SnapshotData));

#else
	// NS: I do not intend to assign a code to this condition, because I think that we do not
	// support platforms without HAVE_OBJECT_MAP capability, and the code below needs to be cleaned out
	// sooner or later. And even if need to support such a platform suddenly appears we shall make it
	// fail in remapFile code and not here.
	(Arg::Gds(isc_random) <<
		"Snapshots shared memory block is full on a platform that does not support shared memory remapping").raise();
#endif

	fb_assert(slotNumber < snapshots->slots_allocated.load(std::memory_order_relaxed));
	snapshots->slots_used.store(slotNumber + 1, std::memory_order_release);
	return slotNumber;
}

void TipCache::remapSnapshots(bool sync)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);

	SnapshotList* snapshots = m_snapshots->getHeader();

	if (snapshots->slots_allocated.load(std::memory_order_acquire) !=
		(m_snapshots->sh_mem_length_mapped - offsetof(SnapshotList, slots[0])) / sizeof(SnapshotData))
	{
		SharedMutexGuard guard(m_snapshots, false);
		if (sync)
			guard.lock();

		LocalStatus ls;
		CheckStatusWrapper localStatus(&ls);
		if (!m_snapshots->remapFile(&localStatus,
			static_cast<ULONG>(
				snapshots->slots_allocated.load(std::memory_order_relaxed) * sizeof(SnapshotData) +
					offsetof(SnapshotList, slots[0])), false))
		{
			status_exception::raise(&localStatus);
		}
	}
}


SnapshotHandle TipCache::beginSnapshot(thread_db* tdbb, AttNumber attachmentId, CommitNumber& commitNumber)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	fb_assert(attachmentId);

	// Lock mutex
	SharedMutexGuard guard(m_snapshots);

	// Remap snapshot list if it has been grown by someone else
	remapSnapshots(false);

	SnapshotList* snapshots = m_snapshots->getHeader();

	// A snapshot with a shared commitNumber takes a slot above the slot of an existing
	// snapshot with the same number. updateActiveSnapshots() reads the slots in ascending
	// order without the mutex. If the existing snapshot is released while the slots are
	// read, the new one is still ahead of the reader, thus the number is not missed.
	SnapshotHandle minSlot = 0;

	if (commitNumber != 0)
	{
		ULONG slotsUsed = snapshots->slots_used.load(std::memory_order_relaxed);
		bool found = false;

		for (SnapshotHandle slotNumber = 0; slotNumber < slotsUsed; ++slotNumber)
		{
			if (snapshots->slots[slotNumber].attachment_id.load(std::memory_order_relaxed) != 0 &&
				snapshots->slots[slotNumber].snapshot.load(std::memory_order_relaxed) == commitNumber)
			{
				found = true;
				minSlot = slotNumber + 1;
				break;
			}
		}

		if (!found)
			ERR_post(Arg::Gds(isc_tra_snapshot_does_not_exist));
	}

	// Free slots below minSlot are not checked, thus the watermark can be moved
	// only if the search starts at the watermark
	const bool moveWatermark = (minSlot <= snapshots->min_free_slot);

	SnapshotHandle slotNumber = allocateSnapshotSlot(minSlot);

	// Note, that allocateSnapshotSlot might remap memory and thus invalidate pointers
	snapshots = m_snapshots->getHeader();

	SnapshotData* slot = snapshots->slots + slotNumber;
	fb_assert(slot->snapshot.load(std::memory_order_relaxed) == 0);

	// The order of the next steps is important for updateActiveSnapshots(), which reads
	// the list without the mutex:
	// 1. Take the slot. With snapshot == 0 it is seen as a snapshot that is being created.
	// 2. Signal that the list has changed. A slot can be reused, thus slots_used
	//    does not show every new snapshot.
	// 3. Only then read the commit number. So a reader that did not see step 1 or 2
	//    has read latest_commit_number before us, and our number is not less than its one.
	// Steps 2 and 3 must be sequentially consistent with the reads in updateActiveSnapshots()
	// and with the increment of latest_commit_number in setState().

	slot->attachment_id.store(attachmentId, std::memory_order_release);
	header->snapshot_change_count++;

	if (commitNumber == 0)
		commitNumber = header->latest_commit_number.load(std::memory_order_seq_cst);

	// Store snapshot commit number and return handle
	slot->snapshot.store(commitNumber, std::memory_order_release);

	// And now move allocator watermark position after we used slot for sure
	if (moveWatermark)
		snapshots->min_free_slot = slotNumber + 1;

	return slotNumber;
}

void TipCache::deallocateSnapshotSlot(SnapshotHandle slotNumber)
{
	// Note: callers of this function assume that it cannot remap
	// shared memory (as they keep shared memory pointers).

	SnapshotList* snapshots = m_snapshots->getHeader();

	// At first, make slot available for allocator (this is always safe)
	if (snapshots->min_free_slot > slotNumber)
		snapshots->min_free_slot = slotNumber;

	SnapshotData* slot = snapshots->slots + slotNumber;

	slot->snapshot.store(0, std::memory_order_release);
	slot->attachment_id.store(0, std::memory_order_release);

	// After we completed deallocation, update used slots count, if necessary
	if (slotNumber == snapshots->slots_used.load(std::memory_order_relaxed) - 1)
	{
		do {
			slot--;
		} while (slot >= snapshots->slots && slot->attachment_id.load(std::memory_order_relaxed) == 0);

		snapshots->slots_used.store(static_cast<ULONG>(slot - snapshots->slots + 1), std::memory_order_release);
	}
}

void TipCache::endSnapshot(thread_db* tdbb, SnapshotHandle handle, AttNumber attachmentId)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// Lock mutex
	SharedMutexGuard guard(m_snapshots);

	// We don't care to perform remap here, because we release a slot that was
	// allocated by this process and we do not access any data past it during
	// deallocation.

	// Perform some sanity checks on a handle
	SnapshotList* snapshots = m_snapshots->getHeader();
	SnapshotData* slot = snapshots->slots + handle;

	if (handle >= snapshots->slots_used.load(std::memory_order_relaxed))
		ERR_bugcheck_msg("Incorrect snapshot deallocation - too few slots");

	if (slot->attachment_id.load(std::memory_order_relaxed) != attachmentId)
		ERR_bugcheck_msg("Incorrect snapshot deallocation - attachment mismatch");

	// Deallocate slot
	deallocateSnapshotSlot(handle);

	// Increment release event count
	header->snapshot_change_count++;
}

void TipCache::releaseDeadSnapshots(thread_db* tdbb)
{
	// Release the slots of dead attachments, to prevent GC inhibition in case of
	// sudden death of attachment process

	SnapshotList* snapshots = m_snapshots->getHeader();

	ULONG slots_used_org = snapshots->slots_used.load(std::memory_order_acquire);

	// Remap snapshot list if it has been grown by someone else
	remapSnapshots(true);

	snapshots = m_snapshots->getHeader();

	GenericMap<Pair<NonPooled<AttNumber, bool> > > att_states;

	// We modify snapshots list only while holding a mutex
	SharedMutexGuard guard(m_snapshots, false);

	for (ULONG slotNumber = 0; slotNumber < slots_used_org; slotNumber++)
	{
		SnapshotData* slot = snapshots->slots + slotNumber;
		AttNumber slot_attachment_id = slot->attachment_id.load(std::memory_order_acquire);
		if (slot_attachment_id)
		{
			bool isAttachmentDead;
			if (!att_states.get(slot_attachment_id, isAttachmentDead))
			{
				ThreadStatusGuard temp_status(tdbb);
				Lock temp_lock(tdbb, sizeof(AttNumber), LCK_attachment);
				temp_lock.setKey(slot_attachment_id);
				if ((isAttachmentDead = LCK_lock(tdbb, &temp_lock, LCK_EX, LCK_NO_WAIT)))
					LCK_release(tdbb, &temp_lock);
				att_states.put(slot_attachment_id, isAttachmentDead);
			}

			if (isAttachmentDead)
			{
				if (!guard.isLocked())
				{
					guard.lock();

					// Check if slot was reused while we waited for the mutex
					AttNumber slot_attachment_id2 = slot->attachment_id.load(std::memory_order_acquire);
					if (slot_attachment_id != slot_attachment_id2)
					{
						slotNumber--;
						continue;
					}
				}

				deallocateSnapshotSlot(slotNumber);
			}
		}
	}
}

void TipCache::updateActiveSnapshots(thread_db* tdbb, ActiveSnapshots* activeSnapshots)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	fb_assert(activeSnapshots);

	// This function is quite tricky as it reads snapshots list without locks (using atomics)

	const bool populated = (activeSnapshots->m_lastCommit != CN_ACTIVE);

	// Slow path. Initialization.
	if (!populated)
		releaseDeadSnapshots(tdbb);

	SnapshotList* snapshots = m_snapshots->getHeader();

	// The rule to keep: a snapshot with CN less than m_lastCommit must not be missed
	// at activeSnapshots. Else two record versions, that are different for this snapshot,
	// get the same snapshot number and the older one is garbage collected.
	//
	// beginSnapshot() takes a slot and increments snapshot_change_count before it reads
	// the commit number. We read latest_commit_number first. Therefore:
	// - if the counters are not changed since the last read of the slots, every snapshot
	//   created after that read has CN not less than the value that we read now;
	// - a slot that we see as free can get only a snapshot with such CN, or a snapshot
	//   with a shared CN. The latter takes a slot above its source, see beginSnapshot(),
	//   thus we read the slots in ascending order and up to the current slots_used.
	// The reads of latest_commit_number and of snapshot_change_count must not be reordered
	// with regard to the increments in beginSnapshot() and in setState(), thus they are
	// sequentially consistent. Acquire or release ordering is not enough for it on CPUs
	// with weak memory ordering.

	const CommitNumber lastCommit = header->latest_commit_number.load(std::memory_order_seq_cst);
	const ULONG slots_used_org = snapshots->slots_used.load(std::memory_order_acquire);
	const ULONG change_count = header->snapshot_change_count.load(std::memory_order_seq_cst);

	// Fast path. If no snapshots were created or released since we were last called,
	// update m_lastCommit only, to prevent active snapshots list from stalling.
	// Stalled list of active snapshots could stop intermediate garbage collection
	// by current list owner (attachment).

	if (populated &&
		activeSnapshots->m_changeCount == change_count &&
		activeSnapshots->m_slots_used == slots_used_org)
	{
		activeSnapshots->m_lastCommit = lastCommit;
		return;
	}

	// Remap snapshot list if it has been grown by someone else
	remapSnapshots(true);

	snapshots = m_snapshots->getHeader();

	// How many times a slot in a transitional state is read again before we give up
	const int SLOT_SPIN_COUNT = 100;

	activeSnapshots->m_snapshots.clear();

	ULONG slots_used = slots_used_org;
	for (ULONG slotNumber = 0; ; slotNumber++)
	{
		if (slotNumber >= slots_used)
		{
			// A snapshot with a shared CN could get a slot above our limit
			const ULONG slots_used_now = snapshots->slots_used.load(std::memory_order_acquire);
			if (slots_used_now <= slots_used)
				break;

			remapSnapshots(true);

			snapshots = m_snapshots->getHeader();
			slots_used = slots_used_now;
		}

		SnapshotData* const slot = snapshots->slots + slotNumber;

		// A slot with attachment_id != 0 and snapshot == 0 is in a transitional state:
		// beginSnapshot() has not stored the CN yet, or deallocateSnapshotSlot() has not
		// cleared attachment_id yet. The owner of such slot holds the mutex and is
		// between two stores, thus read the slot again a few times.

		CommitNumber slot_snapshot = 0;
		bool used = false;

		for (int spin = 0; spin < SLOT_SPIN_COUNT; spin++)
		{
			used = (slot->attachment_id.load(std::memory_order_acquire) != 0);
			if (!used)
				break;

			slot_snapshot = slot->snapshot.load(std::memory_order_acquire);
			if (slot_snapshot)
				break;
		}

		if (!used)
			continue;

		if (!slot_snapshot)
		{
			// The snapshot number in this slot is not known, thus we have no complete list.
			// The owner of the slot could be killed in the middle. Go back to the slow path,
			// which releases the slots of dead attachments. No intermediate garbage collection
			// is done by this attachment until then.

			activeSnapshots->m_snapshots.clear();
			activeSnapshots->m_lastCommit = CN_ACTIVE;
			return;
		}

		// A snapshot with CN above lastCommit is necessary too: the fast path
		// raises m_lastCommit later without a new read of the slots

		activeSnapshots->m_snapshots.set(slot_snapshot);
	}

	// The saved counters are the ones that we read before the slots. If a snapshot was
	// created or released meanwhile, the next call reads the slots again.

	activeSnapshots->m_lastCommit = lastCommit;
	activeSnapshots->m_slots_used = slots_used;
	activeSnapshots->m_changeCount = change_count;
}

TraNumber TipCache::generateTransactionId()
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// No barrier here, because inconsistency in transaction number order does not matter
	// for read-only databases where this function is used.
	TraNumber transaction_id = header->latest_transaction_id++ + 1;
	return transaction_id;
}

AttNumber TipCache::generateAttachmentId()
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// No barrier here, because attachment id order does not generally matter
	// especially for read-only databases where this function is used.
	AttNumber attachment_id = header->latest_attachment_id++ + 1;
	return attachment_id;
}

StmtNumber TipCache::generateStatementId()
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// No barrier here, because statement id order does not generally matter
	StmtNumber statement_id = header->latest_statement_id++ + 1;
	return statement_id;
}

//void TipCache::assignLatestTransactionId(TraNumber number) {
//	// XXX: there is no paired acquire because value assigned here is not really used for now
//	atomic_int_store_release(&m_tpcHeader->getHeader()->latest_transaction_id, number);
//}

void TipCache::assignLatestAttachmentId(AttNumber number)
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	// XXX: there is no paired acquire because value assigned here is not really used for now
	header->latest_attachment_id.store(number, std::memory_order_release);
}

AttNumber TipCache::getLatestAttachmentId() const
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	return header->latest_attachment_id;
}

StmtNumber TipCache::getLatestStatementId() const
{
	// Can only be called on initialized TipCache
	fb_assert(m_tpcHeader);
	GlobalTpcHeader* header = m_tpcHeader->getHeader();

	return header->latest_statement_id;
}

int TPC_snapshot_state(thread_db* tdbb, TraNumber number)
{
	TipCache* cache = tdbb->getDatabase()->dbb_tip_cache;

	// This function might be called early during database initialization when
	// TIP cache does not exist yet.
	if (!cache)
		return TRA_fetch_state(tdbb, number);

	return stateFromCommitNumber(cache->snapshotState(tdbb, number));
}

int TPC_locked_state(thread_db* tdbb, TraNumber number)
{
	TipCache* cache = tdbb->getDatabase()->dbb_tip_cache;

	// This function might be called early during database initialization when
	// TIP cache does not exist yet (the system transaction changes RDB$FILES
	// in SDW_init). Do the same work as TipCache::lockedState(), without the cache.
	if (!cache)
	{
		int state = TRA_fetch_state(tdbb, number);

		if (state == tra_active)
		{
			// The caller holds the transaction lock, so this transaction has no owner
			REPL_trans_cleanup(tdbb, number);
			TRA_set_state(tdbb, 0, number, tra_dead);
			state = tra_dead;
		}

		return state;
	}

	return stateFromCommitNumber(cache->lockedState(tdbb, number));
}

} // namespace Jrd
