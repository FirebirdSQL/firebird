/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		tra.cpp
 *	DESCRIPTION:	Transaction manager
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
 * 2001.07.06 Sean Leyne - Code Cleanup, removed "#ifdef READONLY_DATABASE"
 *                         conditionals, as the engine now fully supports
 *                         readonly databases.
 * 2002.10.29 Nickolay Samofatov: Added support for savepoints
 */

#include "firebird.h"
#include <string.h>
#include "../jrd/jrd.h"
#include "../jrd/tra.h"
#include "../jrd/ods.h"
#include "../jrd/pag.h"
#include "../jrd/lck.h"
#include "../jrd/lls.h"
#include "../jrd/btr.h"
#include "../jrd/req.h"
#include "../jrd/exe.h"
#include "../jrd/extds/ExtDS.h"
#include "../jrd/met.h"
#include "../jrd/intl_classes.h"
#include "../common/ThreadStart.h"
#include "../jrd/TimeZone.h"
#include "../jrd/UserManagement.h"
#include "../jrd/blb_proto.h"
#include "../jrd/cch_proto.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/dfw_proto.h"
#include "../jrd/dpm_proto.h"
#include "../jrd/err_proto.h"
#include "../jrd/exe_proto.h"
#include "../jrd/ext_proto.h"
#include "../jrd/idx_proto.h"
#include "../yvalve/gds_proto.h"
#include "../common/isc_proto.h"
#include "../jrd/lck.h"
#include "../jrd/met_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/pag_proto.h"
#include "../jrd/rlck_proto.h"
#include "../jrd/tpc_proto.h"
#include "../jrd/tra_proto.h"
#include "../jrd/vio_proto.h"
#include "../jrd/jrd_proto.h"
#include "../jrd/scl_proto.h"
#include "../common/classes/ClumpletWriter.h"
#include "../common/utils_proto.h"
#include "../lock/lock_proto.h"
#include "../dsql/dsql.h"
#include "../dsql/dsql_proto.h"
#include "../common/StatusArg.h"
#include "../jrd/replication/Publisher.h"
#include "../jrd/trace/TraceManager.h"
#include "../jrd/trace/TraceJrdHelpers.h"
#include "../jrd/Function.h"
#include "../jrd/Collation.h"
#include "../jrd/Mapping.h"
#include "../jrd/DbCreators.h"
#include "../jrd/BulkInsert.h"
#include "../common/os/fbsyslog.h"
#include "../jrd/Tablespace.h"
#include "../jrd/Resources.h"
#include "firebird/impl/msg_helper.h"


using namespace Jrd;
using namespace Ods;
using namespace Firebird;

typedef Firebird::GenericMap<Firebird::Pair<Firebird::NonPooled<USHORT, UCHAR> > > RelationLockTypeMap;


#ifdef SUPERSERVER_V2
static TraNumber bump_transaction_id(thread_db*, WIN*);
#else
static header_page* bump_transaction_id(thread_db*, WIN*, bool);
#endif
static void retain_context(thread_db* tdbb, jrd_tra* transaction, bool commit, int state);
static void expand_view_lock(thread_db* tdbb, jrd_tra*, jrd_rel*, UCHAR lock_type,
	const char* option_name, RelationLockTypeMap& lockmap, const int level);
static tx_inv_page* fetch_inventory_page(thread_db*, WIN* window, ULONG sequence, USHORT lock_level);
static constexpr const char* get_lockname_v3(const UCHAR lock) noexcept;
static ULONG inventory_page(thread_db*, ULONG);
static void restart_requests(thread_db*, jrd_tra*);
static void start_sweeper(thread_db*);
//static THREAD_ENTRY_DECLARE sweep_database(THREAD_ENTRY_PARAM);
static void transaction_flush(thread_db* tdbb, USHORT flush_flag, TraNumber tra_number);
static void transaction_options(thread_db*, jrd_tra*, const UCHAR*, USHORT);
static void transaction_start(thread_db* tdbb, jrd_tra* temp);

static constexpr UCHAR sweep_tpb[] =
{
	isc_tpb_version1, isc_tpb_read,
	isc_tpb_read_committed, isc_tpb_rec_version
};


Request* TRA_get_prior_request(thread_db* tdbb)
{
	// See if there is any request right above us in the call stack
	Request* org_request;
	thread_db* jrd_ctx = tdbb;
	do
	{
		// Check regular request call stack
		org_request = jrd_ctx->getRequest();
		if (org_request)
			break;

		// Check for engine context switch (EXECUTE STATEMENT, etc)
		ThreadData* ctx = jrd_ctx;
		jrd_ctx = NULL;
		while( (ctx = ctx->getPriorContext()) )
		{
			if (ctx->getType() == ThreadData::tddDBB)
			{
				jrd_ctx = static_cast<thread_db*>(ctx);
				break;
			}
		}
	} while (jrd_ctx);

	return org_request;
}

void TRA_setup_request_snapshot(Jrd::thread_db* tdbb, Jrd::Request* request)
{
	// This function is called whenever request is started in a transaction.
	// Setup context to preserve read consistency in READ COMMITTED transactions.

	const Jrd::jrd_tra* transaction = request->req_transaction;

	// We assume that request is already attached to a transaction
	fb_assert(transaction);

	// If we are not READ COMMITTED or read consistency is not needed then nothing to do here
	if (!(transaction->tra_flags & TRA_read_committed) || !(transaction->tra_flags & TRA_read_consistency))
		return;

	// See if there is any request right above us in the call stack
	Request* org_request = TRA_get_prior_request(tdbb);

	if (org_request && org_request->req_transaction == transaction)
	{
		fb_assert(org_request->req_snapshot.m_owner);
		request->req_snapshot.m_owner = org_request->req_snapshot.m_owner;
		return;
	}

	// If we are a top-level request or caller is executed in a different transaction,
	// we need to set up statement snapshot for read consistency and own it

	request->req_snapshot.m_owner = request;
	request->req_snapshot.m_number = 0;

	request->req_snapshot.m_handle =
		tdbb->getDatabase()->dbb_tip_cache->beginSnapshot(tdbb,
			tdbb->getAttachment()->att_attachment_id, request->req_snapshot.m_number);
}


void TRA_release_request_snapshot(Jrd::thread_db* tdbb, Jrd::Request* request)
{
	// This function is called whenever request has completed processing
	// in a transaction (normally or abnormally)

	if (!request->req_snapshot.m_owner)
		return;

	if (request->req_snapshot.m_number)
	{
		tdbb->getDatabase()->dbb_tip_cache->endSnapshot(tdbb, request->req_snapshot.m_handle,
			request->req_attachment->att_attachment_id);
		request->req_snapshot.m_handle = 0;
		request->req_snapshot.m_number = 0;
	}

	request->req_snapshot.m_owner = nullptr;
}


void TRA_attach_request(Jrd::jrd_tra* transaction, Jrd::Request* request)
{
	// When request finishes normally transaction reference is not cleared.
	// Then if afterwards request is restarted TRA_attach_request is called again.
	if (request->req_transaction)
	{
		if (request->req_transaction == transaction)
			return;
		TRA_detach_request(request);
	}

	fb_assert(request->isUsed());
	fb_assert(request->req_transaction == NULL);
	fb_assert(request->req_tra_next == NULL);
	fb_assert(request->req_tra_prev == NULL);

	// Assign transaction reference
	request->req_transaction = transaction;

	// Add request to the doubly linked list
	if (transaction->tra_requests)
	{
		fb_assert(transaction->tra_requests->req_tra_prev == NULL);
		transaction->tra_requests->req_tra_prev = request;
		request->req_tra_next = transaction->tra_requests;
	}
	transaction->tra_requests = request;
}

void TRA_detach_request(Jrd::Request* request)
{
	if (!request->req_transaction)
	{
		fb_assert(!request->req_savepoints);
		return;
	}

	// Release stored looper savepoints
	Savepoint::destroy(request->req_savepoints);
	fb_assert(!request->req_savepoints);

	// Release procedure savepoints used by this request
	if (request->req_proc_sav_point)
	{
		fb_assert(request->req_flags & req_proc_fetch);
		Savepoint::destroy(request->req_proc_sav_point);
		fb_assert(!request->req_proc_sav_point);
	}

	// Remove request from the doubly linked list
	if (request->req_tra_next)
	{
		fb_assert(request->req_tra_next->req_tra_prev == request);
		request->req_tra_next->req_tra_prev = request->req_tra_prev;
	}

	if (request->req_tra_prev)
	{
		fb_assert(request->req_tra_prev->req_tra_next == request);
		request->req_tra_prev->req_tra_next = request->req_tra_next;
	}
	else
	{
		fb_assert(request->req_transaction->tra_requests == request);
		request->req_transaction->tra_requests = request->req_tra_next;
	}

	// Clear references
	request->req_transaction = NULL;
	request->req_tra_next = NULL;
	request->req_tra_prev = NULL;
}

bool TRA_active_transactions(thread_db* tdbb, Database* dbb)
{
/**************************************
 *
 *	T R A _ a c t i v e _ t r a n s a c t i o n s
 *
 **************************************
 *
 * Functional description
 *	Determine if any transactions are active.
 *	Return true is active transactions; otherwise
 *	return false if no active transactions.
 *
 **************************************/
	SET_TDBB(tdbb);

	return LCK_query_data(tdbb, LCK_tra, LCK_ANY) ? true : false;
}

bool TRA_cleanup(thread_db* tdbb)
{
/**************************************
 *
 *	T R A _ c l e a n u p
 *
 **************************************
 *
 * Functional description
 *	TRA_cleanup is called at startup while an exclusive lock is
 *	held on the database.  Because we haven't started a transaction,
 *	and we have an exclusive lock on the db, any transactions marked
 *	as active on the transaction inventory pages are indeed dead.
 *	Mark them so.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// Return without cleaning up the TIP's for a ReadOnly database
	if (dbb->readOnly())
		return false;

	// First, make damn sure there are no outstanding transactions

	for (Jrd::Attachment* attachment = dbb->dbb_attachments; attachment;
		 attachment = attachment->att_next)
	{
		if (attachment->att_transactions)
			return false;
	}

	const ULONG trans_per_tip = dbb->dbb_page_manager.transPerTIP;

	// Read header page and allocate transaction number.  Since
	// the transaction inventory page was initialized to zero, it
	// transaction is automatically marked active.

	WIN window(HEADER_PAGE_NUMBER);
	const header_page* header = (header_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_header);
	const TraNumber ceiling = header->hdr_next_transaction;
	const TraNumber active = header->hdr_oldest_active;
	CCH_RELEASE(tdbb, &window);

	if (ceiling == 0)
		return false;

	// Zip thru transactions from the "oldest active" to the next looking for
	// active transactions.  When one is found, declare it dead.

	const ULONG last = ceiling / trans_per_tip;
	ULONG number = active % trans_per_tip;
	TraNumber limbo = 0;
	bool found = false;

	for (ULONG sequence = active / trans_per_tip; sequence <= last; sequence++, number = 0)
	{
		window.win_page = inventory_page(tdbb, sequence);
		tx_inv_page* tip = (tx_inv_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_transactions);
		TraNumber max = ceiling - (TraNumber) sequence * trans_per_tip;
		if (max >= trans_per_tip)
			max = trans_per_tip - 1;
		for (; number <= max; number++)
		{
			const ULONG trans_offset = TRANS_OFFSET(number);
			UCHAR* byte = tip->tip_transactions + trans_offset;
			const USHORT shift = TRANS_SHIFT(number);
			const int state = (*byte >> shift) & TRA_MASK;
			if (state == tra_limbo && limbo == 0)
				limbo = (TraNumber) sequence * trans_per_tip + number;
			else if (state == tra_active)
			{
				found = true;
				CCH_MARK(tdbb, &window);
				*byte &= ~(TRA_MASK << shift);

				// hvlad: mark system transaction as committed
				if (sequence == 0 && number == 0) {
					*byte |= tra_committed << shift;
				}
				else {
					*byte |= tra_dead << shift;
				}
			}
		}
#ifdef SUPERSERVER_V2
		if (sequence == last)
		{
			CCH_MARK(tdbb, &window);
			for (; number < trans_per_tip; number++)
			{
				const ULONG trans_offset = TRANS_OFFSET(number);
				UCHAR* byte = tip->tip_transactions + trans_offset;
				const USHORT shift = TRANS_SHIFT(number);
				*byte &= ~(TRA_MASK << shift);
				if (tip->tip_next)
					*byte |= tra_committed << shift;
				else
					*byte |= tra_active << shift;
			}
		}
#endif
		CCH_RELEASE(tdbb, &window);
	}

#ifdef SUPERSERVER_V2
	window.win_page = inventory_page(tdbb, last);
	tx_inv_page* tip = (tx_inv_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_transactions);

	while (tip->tip_next)
	{
		CCH_RELEASE(tdbb, &window);
		window.win_page = inventory_page(tdbb, ++last);
		tip = (tx_inv_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_transactions);
		CCH_MARK(tdbb, &window);
		for (number = 0; number < trans_per_tip; number++)
		{
			const ULONG trans_offset = TRANS_OFFSET(number);
			UCHAR* byte = tip->tip_transactions + trans_offset;
			const USHORT shift = TRANS_SHIFT(number);
			*byte &= ~(TRA_MASK << shift);
			if (tip->tip_next || !number)
				*byte |= tra_committed << shift;
			else
				*byte |= tra_active << shift;
		}

		if (!tip->tip_next)
			dbb->dbb_next_transaction = (TraNumber) last * trans_per_tip;
	}

	CCH_RELEASE(tdbb, &window);
#endif

	return found;
}


void TRA_commit(thread_db* tdbb, jrd_tra* transaction, const bool retaining_flag)
{
/**************************************
 *
 *	T R A _ c o m m i t
 *
 **************************************
 *
 * Functional description
 *	Commit a transaction.
 *
 **************************************/
	SET_TDBB(tdbb);

	TraceTransactionEnd trace(transaction, true, retaining_flag);

	EDS::Transaction::jrdTransactionEnd(tdbb, transaction, true, retaining_flag, false);

	const jrd_tra* const sysTran = tdbb->getAttachment()->getSysTransaction();

	// If this is a commit retaining, and no updates have been performed,
	// and no events have been posted (via stored procedures etc)
	// no-op the operation.

	if (retaining_flag && !((transaction->tra_flags & TRA_write) || transaction->tra_deferred_job))
	{
		if (sysTran->tra_flags & TRA_write)
			transaction_flush(tdbb, FLUSH_SYSTEM, 0);

		transaction->tra_flags &= ~TRA_prepared;

		// Get rid of all user savepoints
		while (transaction->tra_save_point && !transaction->tra_save_point->isRoot())
			transaction->releaseSavepoint(tdbb);

		trace.finish(ITracePlugin::RESULT_SUCCESS);
		return;
	}

	if (transaction->tra_flags & TRA_invalidated)
		ERR_post(Arg::Gds(isc_trans_invalid));

	Jrd::ContextPoolHolder context(tdbb, transaction->tra_pool);

	// Get rid of all user savepoints
	while (transaction->tra_save_point && !transaction->tra_save_point->isRoot())
		transaction->releaseSavepoint(tdbb);

	// Let replicator perform heavy and error-prone part of work

	REPL_trans_prepare(tdbb, transaction);

	// Perform any meta data work deferred

	if (!(transaction->tra_flags & TRA_prepared))
		DFW_perform_work(tdbb, transaction);

	// Finish bulk insert operation, if any

	transaction->finiBulkInsert(tdbb, true);

	// Commit associated transaction in security DB

	SecDbContext* secContext = transaction->getSecDbContext();
	if (secContext && secContext->tra)
	{
		LocalStatus ls;
		CheckStatusWrapper st(&ls);
		secContext->tra->commit(&st);

		if (st.getState() & IStatus::STATE_ERRORS)
			status_exception::raise(&st);

		secContext->tra = NULL;
		Mapping::clearCache(tdbb->getDatabase()->dbb_config->getSecurityDatabase(), Mapping::MAPPING_CACHE);

		transaction->eraseSecDbContext();
	}

	if (transaction->tra_flags & (TRA_prepare2 | TRA_reconnected))
		MET_update_transaction(tdbb, transaction, true);

	// Get rid of the rest of savepoints to allow intermediate garbage collection
	// in indices and BLOBs after in-place updates

	while (transaction->tra_save_point)
		transaction->releaseSavepoint(tdbb);

	// Flush pages if transaction logically modified data

	if (transaction->tra_flags & TRA_write)
	{
		transaction_flush(tdbb, FLUSH_TRAN, transaction->tra_number);
	}
	else if ((transaction->tra_flags & (TRA_prepare2 | TRA_reconnected)) ||
		(sysTran->tra_flags & TRA_write))
	{
		// If the transaction only read data but is a member of a
		// multi-database transaction with a transaction description
		// message then flush RDB$TRANSACTIONS.

		transaction_flush(tdbb, FLUSH_SYSTEM, 0);
	}

	if (retaining_flag)
	{
		retain_context(tdbb, transaction, true, tra_committed);
		trace.finish(ITracePlugin::RESULT_SUCCESS);
		return;
	}

	// Set the state on the inventory page to be committed

	REPL_trans_commit(tdbb, transaction);
	TRA_set_state(tdbb, transaction, transaction->tra_number, tra_committed);

	// Perform any post commit work

	DFW_perform_post_commit_work(tdbb, transaction);

	// notify any waiting locks that this transaction is committing;
	// there could be no lock if this transaction is being reconnected

	++transaction->tra_use_count;
	Lock* lock = transaction->tra_lock;
	if (lock && (lock->lck_logical < LCK_write))
		LCK_convert(tdbb, lock, LCK_write, LCK_WAIT);
	--transaction->tra_use_count;

	TRA_release_transaction(tdbb, transaction, &trace);
}


void TRA_extend_tip(thread_db* tdbb, ULONG sequence) //, WIN* precedence_window)
{
/**************************************
 *
 *	T R A _ e x t e n d _ t i p
 *
 **************************************
 *
 * Functional description
 *	Allocate and link in new TIP (transaction inventory page).
 *	This is called from TRA_start and from validate/repair.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// Start by fetching prior transaction page, if any
	tx_inv_page* prior_tip = NULL;
	WIN prior_window(DB_PAGE_SPACE);
	if (sequence)
		prior_tip = fetch_inventory_page(tdbb, &prior_window, (sequence - 1), LCK_write);

	// Allocate and format new page
	WIN window(DB_PAGE_SPACE);
	tx_inv_page* tip = (tx_inv_page*) DPM_allocate(tdbb, &window);
	tip->tip_header.pag_type = pag_transactions;

	CCH_must_write(tdbb, &window);
	CCH_RELEASE(tdbb, &window);

	const ULONG pageNumber = window.win_page.getPageNum();

	// Release prior page

	if (sequence)
	{
		CCH_MARK_MUST_WRITE(tdbb, &prior_window);
		prior_tip->tip_next = pageNumber;
		CCH_RELEASE(tdbb, &prior_window);
	}

	// Link into internal data structures

	dbb->setKnownPage(pag_transactions, sequence, pageNumber);

	// Write into pages relation

	DPM_pages(tdbb, 0, pag_transactions, sequence, window.win_page);
}


int TRA_fetch_state(thread_db* tdbb, TraNumber number)
{
/**************************************
 *
 *	T R A _ f e t c h _ s t a t e
 *
 **************************************
 *
 * Functional description
 *	Physically fetch the state of a given
 *	transaction on the transaction inventory
 *	page.
 *
 **************************************/
	SET_TDBB(tdbb);
	const Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// locate and fetch the proper TIP page

	const ULONG trans_per_tip = dbb->dbb_page_manager.transPerTIP;
	const ULONG tip_seq = number / trans_per_tip;
	WIN window(DB_PAGE_SPACE);
	const tx_inv_page* tip = fetch_inventory_page(tdbb, &window, tip_seq, LCK_read);

	// calculate the state of the desired transaction

	const ULONG byte = TRANS_OFFSET(number % trans_per_tip);
	const USHORT shift = TRANS_SHIFT(number);
	const int state = (tip->tip_transactions[byte] >> shift) & TRA_MASK;

	CCH_RELEASE(tdbb, &window);

	return state;
}


void TRA_get_inventory(thread_db* tdbb, UCHAR* bit_vector, TraNumber base, TraNumber top)
{
/**************************************
 *
 *	T R A _ g e t _ i n v e n t o r y
 *
 **************************************
 *
 * Functional description
 *	Get an inventory of the state of all transactions
 *	between the base and top (included) transactions passed.
 *	To get a consistent view of the transaction
 *	inventory (in case we ever implement sub-transactions),
 *	do handoffs to read the pages in order.
 *
 **************************************/
	SET_TDBB(tdbb);
	const Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// It does not make sence to call this function without bit_vector now
	fb_assert(bit_vector);

	const ULONG trans_per_tip = dbb->dbb_page_manager.transPerTIP;
	ULONG sequence = base / trans_per_tip;
	const ULONG last = top / trans_per_tip;

	// fetch the first inventory page

	WIN window(DB_PAGE_SPACE);
	const tx_inv_page* tip = fetch_inventory_page(tdbb, &window, sequence++, LCK_read);

	// move the first page into the bit vector

	UCHAR* p = bit_vector;
	ULONG l = base % trans_per_tip;
	const UCHAR* q = tip->tip_transactions + TRANS_OFFSET(l);
	l = TRANS_OFFSET(MIN((top + TRA_MASK + 1 - base), trans_per_tip - l));
	memcpy(p, q, l);
	p += l;

	// move successive pages into the bit vector

	while (sequence <= last)
	{
		base = (TraNumber) sequence * trans_per_tip;

		// release the read lock as we go, so that some one else can
		// commit without having to signal all other transactions.

		tip = (tx_inv_page*) CCH_HANDOFF(tdbb, &window, inventory_page(tdbb, sequence++),
							  LCK_read, pag_transactions);

		l = TRANS_OFFSET(MIN((top + TRA_MASK + 1 - base), trans_per_tip));
		memcpy(p, tip->tip_transactions, l);
		p += l;
	}

	CCH_RELEASE(tdbb, &window);
}


int TRA_get_state(thread_db* tdbb, TraNumber number)
{
/**************************************
 *
 *	T R A _ g e t _ s t a t e
 *
 **************************************
 *
 * Functional description
 *	Get the state of a given transaction on the
 *	transaction inventory page.
 *
 **************************************/

	return TPC_snapshot_state(tdbb, number);
}


#ifdef SUPERSERVER_V2
void TRA_header_write(thread_db* tdbb, Database* dbb, TraNumber number)
{
/**************************************
 *
 *	T R A _ h e a d e r _ w r i t e
 *
 **************************************
 *
 * Functional description
 *	Force transaction ID on header to disk.
 *	Do post fetch check of the transaction
 *	ID header write as a concurrent thread
 *	might have written the header page
 *	while blocked on the latch.
 *
 *	The idea is to amortize the cost of
 *	header page I/O across multiple transactions.
 *
 **************************************/
	SET_TDBB(tdbb);

	// If transaction number is already on disk just return.

	if (!number || dbb->dbb_last_header_write < number)
	{
		WIN window(HEADER_PAGE_NUMBER);
		const auto header = (header_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_header);

		const TraNumber next_transaction = header->hdr_next_transaction;
		const TraNumber oldest_transaction = header->hdr_oldest_transaction;
		const TraNumber oldest_active = header->hdr_oldest_active;
		const TraNumber oldest_snapshot = header->hdr_oldest_snapshot;

		if (next_transaction)
		{
			if (oldest_active > next_transaction)
				BUGCHECK(266);	//next transaction older than oldest active

			if (oldest_transaction > next_transaction)
				BUGCHECK(267);	// next transaction older than oldest transaction
		}

		// The header page might have been written while waiting
		// for the latch; perform a post fetch check and optimize
		// this case by not writing the page again.

		if (!number || dbb->dbb_last_header_write < number)
		{
			CCH_MARK_MUST_WRITE(tdbb, &window);

			if (dbb->dbb_next_transaction > next_transaction)
				header->hdr_next_transaction = dbb->dbb_next_transaction;

			if (dbb->dbb_oldest_transaction > oldest_transaction)
				header->hdr_oldest_transaction = dbb->dbb_oldest_transaction;

			if (dbb->dbb_oldest_active > oldest_active)
				header->hdr_oldest_active = dbb->dbb_oldest_active;

			if (dbb->dbb_oldest_snapshot > oldest_snapshot)
				header->hdr_oldest_snapshot = dbb->dbb_oldest_snapshot;
		}

		CCH_RELEASE(tdbb, &window);
	}
}
#endif


void TRA_init(Jrd::Attachment* attachment)
{
/**************************************
 *
 *	T R A _ i n i t
 *
 **************************************
 *
 * Functional description
 *	"Start" the system transaction.
 *
 **************************************/
	Database* dbb = attachment->att_database;
	CHECK_DBB(dbb);

	MemoryPool* const pool = dbb->dbb_permanent;
	jrd_tra* const trans = FB_NEW_POOL(*pool) jrd_tra(pool, &dbb->dbb_memory_stats, attachment, NULL);
	attachment->setSysTransaction(trans);
	trans->tra_flags |= TRA_system | TRA_ignore_limbo;
}


void TRA_invalidate(thread_db* tdbb, ULONG mask)
{
/**************************************
 *
 *	T R A _ i n v a l i d a t e
 *
 **************************************
 *
 * Functional description
 *	Invalidate any active transactions that may have
 *	modified a page that couldn't be written.
 *
 **************************************/

	Database* const database = tdbb->getDatabase();

	EngineCheckout cout(tdbb, FB_FUNCTION, EngineCheckout::UNNECESSARY);

	SyncLockGuard dbbSync(&database->dbb_sync, SYNC_SHARED, "TRA_invalidate");

	Jrd::Attachment* attachment = database->dbb_attachments;
	while (attachment)
	{
		Jrd::Attachment::SyncGuard attGuard(attachment, FB_FUNCTION);

		for (jrd_tra* transaction = attachment->att_transactions; transaction;
			 transaction = transaction->tra_next)
		{
			const ULONG transaction_mask = 1L << (transaction->tra_number & (BITS_PER_LONG - 1));
			if ((transaction_mask & mask) && (transaction->tra_flags & TRA_write))
				transaction->tra_flags |= TRA_invalidated;
		}

		attachment = attachment->att_next;
	}
}


void TRA_link_cursor(jrd_tra* transaction, DsqlCursor* cursor)
{
/**************************************
 *
 *	T R A _ l i n k _ c u r s o r
 *
 **************************************
 *
 * Functional description
 *	Add cursor to the list of open cursors belonging to this transaction.
 *
 **************************************/

	fb_assert(!transaction->tra_open_cursors.exist(cursor));
	transaction->tra_open_cursors.add(cursor);
}


void TRA_unlink_cursor(jrd_tra* transaction, DsqlCursor* cursor)
{
/**************************************
 *
 *	T R A _ u n l i n k _ c u r s o r
 *
 **************************************
 *
 * Functional description
 *	Remove cursor from the list of open cursors.
 *
 **************************************/

	FB_SIZE_T pos;
	if (transaction->tra_open_cursors.find(cursor, pos))
		transaction->tra_open_cursors.remove(pos);
}


void TRA_update_counters(thread_db* tdbb, Database* dbb)
{
/**************************************
*
*	T R A _ u p d a t e _ c o u n t e r s
*
**************************************
*
* Functional description
*  Update header page using cached values of transactions counters
*
**************************************/
	SET_TDBB(tdbb);

	if (!dbb || dbb->dbb_flags & DBB_read_only || dbb->dbb_flags & DBB_new ||
		dbb->dbb_oldest_transaction == 0)
	{
		return;
	}

	WIN window(HEADER_PAGE_NUMBER);
	const auto header = (header_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_header);

	const TraNumber next_transaction = header->hdr_next_transaction;
	const TraNumber oldest_transaction = header->hdr_oldest_transaction;
	const TraNumber oldest_active = header->hdr_oldest_active;
	const TraNumber oldest_snapshot = header->hdr_oldest_snapshot;

	fb_assert(dbb->dbb_next_transaction <= next_transaction);

	if (dbb->dbb_oldest_active > oldest_active ||
		dbb->dbb_oldest_transaction > oldest_transaction ||
		dbb->dbb_oldest_snapshot > oldest_snapshot ||
		dbb->dbb_next_transaction > next_transaction)
	{
		CCH_MARK_MUST_WRITE(tdbb, &window);

		if (dbb->dbb_next_transaction > next_transaction)
			header->hdr_next_transaction = dbb->dbb_next_transaction;

		if (dbb->dbb_oldest_transaction > oldest_transaction)
			header->hdr_oldest_transaction = dbb->dbb_oldest_transaction;

		if (dbb->dbb_oldest_active > oldest_active)
			header->hdr_oldest_active = dbb->dbb_oldest_active;

		if (dbb->dbb_oldest_snapshot > oldest_snapshot)
			header->hdr_oldest_snapshot = dbb->dbb_oldest_snapshot;
	}

	// Update dbb counters used to correctly finalize TIP cache.

	if (dbb->dbb_next_transaction < next_transaction)
		dbb->dbb_next_transaction = next_transaction;

	if (dbb->dbb_oldest_transaction < oldest_transaction)
		dbb->dbb_oldest_transaction = oldest_transaction;

	CCH_RELEASE(tdbb, &window);
}


void jrd_tra::postResources(thread_db* tdbb, const Resources* resources)
{
/**************************************
 *
 *	T R A _ p o s t _ r e s o u r c e s
 *
 **************************************
 *
 * Functional description
 *	Post interest in external relation existence to transaction.
 *
 **************************************/
	SET_TDBB(tdbb);

	for (auto& relation : resources->relations)
	{
		if (auto* ext = relation()->getExtFile())
		{
			FB_SIZE_T pos;
			if (!traExtRel.find(ext, pos))
			{
				ext->traAttach(tdbb);
				traExtRel.insert(pos, ext);
			}
		}

		if (relation()->rel_flags & REL_temp_ltt)
		{
			FB_SIZE_T pos;
			if (!traLttRel.find(relation(), pos))
				traLttRel.insert(pos, relation());
		}
	}
}


bool TRA_is_active(thread_db* tdbb, TraNumber number)
{
/**************************************
 *
 *	T R A _ i s _ a c t i v e
 *
 **************************************
 *
 * Functional description
 *	Returns whether a given transaction
 *  owned by some other guy active or not.
 *
 * If function return false - you can trust this value and be sure that transaction
 * is not active. However if function returns true - it might be inactive already,
 * but two engine threads are checking for its status at once. Callers need to
 * behave correctly when facing this behavior.
 *
 **************************************/
	SET_TDBB(tdbb);
	const Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	Lock temp_lock(tdbb, sizeof(TraNumber), LCK_tra);
	temp_lock.setKey(number);

	// If we can't get a lock on the transaction, it must be active

	if (!LCK_lock(tdbb, &temp_lock, LCK_read, LCK_NO_WAIT))
	{
		fb_utils::init_status(tdbb->tdbb_status_vector);
		return true;
	}

	LCK_release(tdbb, &temp_lock);
	return false;
}


void TRA_prepare(thread_db* tdbb, jrd_tra* transaction, USHORT length, const UCHAR* msg)
{
/**************************************
 *
 *	T R A _ p r e p a r e
 *
 **************************************
 *
 * Functional description
 *	Put a transaction into limbo.
 *
 **************************************/

	SET_TDBB(tdbb);

	if (transaction->tra_flags & TRA_prepared)
		return;

	if (transaction->tra_flags & TRA_invalidated)
		ERR_post(Arg::Gds(isc_trans_invalid));

	/* If there's a transaction description message, log it to RDB$TRANSACTION
	We should only log a message to RDB$TRANSACTION if there is a message
	to log (if the length = 0, we won't log the transaction in RDB$TRANSACTION)
	These messages are used to recover transactions in limbo.  The message indicates
	the action that is to be performed (hence, if nothing is getting logged, don't
	bother).
	*/

	/* Make sure that if msg is NULL there is no length.  The two
	should go hand in hand
	          msg == NULL || *msg == NULL
	*/
	fb_assert(!(!msg && length) || (msg && (!*msg && length)));

	if (msg && length)
	{
		MET_prepare(tdbb, transaction, length, msg);
		transaction->tra_flags |= TRA_prepare2;
	}

	// Prepare associated transaction in security DB

	SecDbContext* secContext = transaction->getSecDbContext();
	if (secContext && secContext->tra)
	{
		LocalStatus ls;
		CheckStatusWrapper st(&ls);
		secContext->tra->prepare(&st, length, msg);
		if (st.getState() & IStatus::STATE_ERRORS)
			status_exception::raise(&st);
	}

	// Perform any meta data work deferred

	DFW_perform_work(tdbb, transaction);

	// Finish bulk insert operation, if any

	transaction->finiBulkInsert(tdbb, true);

	// Flush pages if transaction logically modified data
	const jrd_tra* sysTran = tdbb->getAttachment()->getSysTransaction();

	if (transaction->tra_flags & TRA_write)
		transaction_flush(tdbb, FLUSH_TRAN, transaction->tra_number);
	else if ((transaction->tra_flags & TRA_prepare2) || (sysTran->tra_flags & TRA_write))
	{
		// If the transaction only read data but is a member of a
		// multi-database transaction with a transaction description
		// message then flush RDB$TRANSACTIONS.

		transaction_flush(tdbb, FLUSH_SYSTEM, 0);
	}

	// Set the state on the inventory page to be limbo

	transaction->tra_flags |= TRA_prepared;

	if (!(tdbb->tdbb_flags & TDBB_replicator))
		TRA_set_state(tdbb, transaction, transaction->tra_number, tra_limbo);
}


jrd_tra* TRA_reconnect(thread_db* tdbb, const UCHAR* id, USHORT length)
{
/**************************************
 *
 *	T R A _ r e c o n n e c t
 *
 **************************************
 *
 * Functional description
 *	Reconnect to a transaction in limbo.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);
	Jrd::Attachment* const attachment = tdbb->getAttachment();

	// Cannot work on limbo transactions for ReadOnly database
	if (dbb->readOnly())
		ERR_post(Arg::Gds(isc_read_only_database));

	const TraNumber number = isc_portable_integer(id, length);
	if (number > dbb->dbb_next_transaction)
		PAG_header(tdbb, true);

	MemoryPool* const pool = dbb->createPool();
	jrd_tra* trans;
	Lock* lock;

	{	// scope
		Jrd::ContextPoolHolder context(tdbb, pool);
		trans = jrd_tra::create(pool, attachment, NULL);
		trans->tra_number = number;

		// Lock data is not zero to show other attachments that the transaction
		// is in use: they must not mark it dead or take it as finished.
		lock = FB_NEW_RPT(*pool, 0) Lock(tdbb, sizeof(TraNumber), LCK_tra, trans);
		lock->setKey(number);
		lock->lck_data = number;
		trans->tra_lock = lock;
	}

	// Release the lock and the transaction if the reconnect fails
	bool reconnected = false;

	Cleanup cleanup([&]
	{
		if (!reconnected)
		{
			if (lock->lck_id)
				LCK_release(tdbb, lock);

			jrd_tra::destroy(attachment, trans);
		}
	});

	int state = 255;
	bool locked = false;

	if (number <= dbb->dbb_next_transaction)
	{
		// Take the transaction lock. It prevents concurrent reconnect to the
		// same transaction and makes other attachments see the transaction as
		// active until it is committed or rolled back.
		// Other attachments take this lock for a short time when they check the
		// state of the transaction, so make a few attempts with timeouts of
		// 1, 2, 4 and 8 seconds. After every attempt read the actual state from
		// TIP: if the transaction is not in limbo anymore, there is nothing to
		// wait for.

		for (SSHORT timeout = 1; timeout < 10; timeout *= 2)
		{
			{	// scope
				ThreadStatusGuard temp_status(tdbb);
				locked = LCK_lock(tdbb, lock, LCK_write, -timeout);
			}

			state = TRA_fetch_state(tdbb, number);

			if (locked || state != tra_limbo)
				break;
		}
	}

	if (state == tra_limbo && !locked)
	{
		// The transaction is in limbo, but somebody else uses it: its owner is
		// still attached or another attachment has reconnected to it

		// Cannot use Arg::Num here because transaction number is 64-bit unsigned integer
		ERR_post(Arg::Gds(isc_random) << Arg::Str("cannot reconnect, transaction is in use") <<
				 Arg::Gds(isc_tra_state) << Arg::Int64(number) << Arg::Str("in limbo"));
	}

	if (state != tra_limbo)
	{
		USHORT message;

		switch (state)
		{
		case tra_active:
			message = 262;		// ACTIVE
			break;
		case tra_dead:
			message = 264;		// ROLLED BACK
			break;
		case tra_committed:
			message = 263;		// COMMITTED
			break;
		default:
			message = 265;		// ILL DEFINED
			break;
		}

		TEXT text[128];
		USHORT flags = 0;
		gds__msg_lookup(NULL, FB_IMPL_MSG_FACILITY_JRD_BUGCHK, message, sizeof(text), text, &flags);

		// Cannot use Arg::Num here because transaction number is 64-bit unsigned integer
		ERR_post(Arg::Gds(isc_no_recon) <<
				 Arg::Gds(isc_tra_state) << Arg::Int64(number) << Arg::Str(text));
	}

	trans->tra_flags |= TRA_prepared | TRA_reconnected | TRA_write;

	trans->linkToAttachment(attachment);
	reconnected = true;

	return trans;
}


void TRA_release_transaction(thread_db* tdbb, jrd_tra* transaction, Jrd::TraceTransactionEnd* trace)
{
/**************************************
 *
 *	T R A _ r e l e a s e _ t r a n s a c t i o n
 *
 **************************************
 *
 * Functional description
 *	Cleanup a transaction.  This is called by both COMMIT and
 *	ROLLBACK as well as code in JRD to get rid of remote
 *	transactions.
 *
 **************************************/
	SET_TDBB(tdbb);
	Jrd::Attachment* const attachment = tdbb->getAttachment();
	Database* const dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	if (!transaction->tra_outer)
	{
		for (auto& item : transaction->tra_blob_util_map)
		{
			auto blb = item.second;

			// Let temporary blobs be cancelled in the block below.
			if (!(blb->blb_flags & BLB_temporary))
				blb->BLB_close(tdbb);
		}

		transaction->tra_blob_util_map.clear();

		if (transaction->tra_blobs->getFirst())
		{
			while (true)
			{
				BlobIndex *current = &transaction->tra_blobs->current();
				if (current->bli_materialized)
				{
					if (!transaction->tra_blobs->getNext())
						break;
				}
				else
				{
					const ULONG temp_id = current->bli_temp_id;
					current->bli_blob_object->BLB_cancel(tdbb);
					if (!transaction->tra_blobs->locate(Firebird::locGreat, temp_id))
						break;
				}
			}
		}

		while (transaction->tra_arrays)
			blb::release_array(transaction->tra_arrays);
	}

	fb_assert(transaction->tra_temp_blobs_count == 0);

	if (transaction->tra_pool)
	{
		// Iterate the doubly linked list of requests for transaction and null out the transaction references
		while (transaction->tra_requests)
			TRA_detach_request(transaction->tra_requests);
	}

	// Care about used external files
	while (transaction->traExtRel.hasData())
		transaction->traExtRel.pop()->traDetach();

	MetadataCache::release_temp_tables(tdbb, transaction);

	// Release tablespaces used by this transaction
	transaction->releaseTablespaces(tdbb);

	// Release the locks associated with the transaction

	if (transaction->tra_alter_db_lock)
		LCK_release(tdbb, transaction->tra_alter_db_lock);

	vec<Lock*>* vector = transaction->tra_relation_locks;
	if (vector)
	{
		vec<Lock*>::iterator lock = vector->begin();
		for (ULONG i = 0; i < vector->count(); ++i, ++lock)
		{
			if (*lock)
				LCK_release(tdbb, *lock);
		}
	}

	// Release the snapshot before the transaction lock. The lock data protects
	// the snapshot, see shared snapshot handling in transaction_start().

	if (!(transaction->tra_flags & TRA_read_committed) &&
		!(transaction->tra_flags & TRA_reconnected))
	{
		dbb->dbb_tip_cache->endSnapshot(tdbb, transaction->tra_snapshot_handle,
			transaction->tra_attachment->att_attachment_id);
	}

	++transaction->tra_use_count;

	if (transaction->tra_lock)
		LCK_release(tdbb, transaction->tra_lock);

	--transaction->tra_use_count;

	// release the sparse bit map used for commit retain transaction

	delete transaction->tra_commit_sub_trans;

	if (trace)
		trace->finish(ITracePlugin::RESULT_SUCCESS);

	// Unlink the transaction from the attachment block

	transaction->unlinkFromAttachment();

	// Destroy the replicated transaction reference

	if (transaction->tra_replicator)
	{
		transaction->tra_replicator->dispose();
		transaction->tra_replicator = nullptr;
	}

	// Release transaction's under-modification-rpb list

	delete transaction->tra_rpblist;

	// Release the database snapshot, if any

	delete transaction->tra_mon_snapshot;

	// Close all open DSQL cursors

	while (transaction->tra_open_cursors.hasData())
		DsqlCursor::close(tdbb, transaction->tra_open_cursors.pop());

	// Release the transaction and its pool

	tdbb->setTransaction(NULL);
	JTransaction* jTra = transaction->getInterface(true);	// ASF: maybe it's better to pass false?
	if (jTra)
	{
		jTra->setHandle(NULL);
	}
	jrd_tra::destroy(attachment, transaction);
}


void TRA_rollback(thread_db* tdbb, jrd_tra* transaction, const bool retaining_flag,
				  const bool force_flag)
{
/**************************************
 *
 *	T R A _ r o l l b a c k
 *
 **************************************
 *
 * Functional description
 *	Rollback a transaction.
 *
 **************************************/
	SET_TDBB(tdbb);
	const auto dbb = tdbb->getDatabase();

	TraceTransactionEnd trace(transaction, false, retaining_flag);

	EDS::Transaction::jrdTransactionEnd(tdbb, transaction, false, retaining_flag, false /*force_flag ?*/);

	Jrd::ContextPoolHolder context(tdbb, transaction->tra_pool);

	if (transaction->tra_flags & (TRA_prepare2 | TRA_reconnected))
		MET_update_transaction(tdbb, transaction, false);

	// Finish bulk insert operation, if any

	transaction->finiBulkInsert(tdbb, false);

	// If force flag is true, get rid of all savepoints to mark the transaction as dead
	if (force_flag || (transaction->tra_flags & TRA_invalidated))
	{
		// Free all savepoint data
		// Undo data space and BLOBs will be released in destructor
		Savepoint::destroy(transaction->tra_save_point);
		fb_assert(!transaction->tra_save_point);
	}
	else if (!retaining_flag)
	{
		// Remove undo data for GTT ON COMMIT DELETE ROWS as their data will be released
		// at transaction end anyway and we don't need to waste time backing it out

		for (Savepoint::Iterator iter(transaction->tra_save_point); *iter; ++iter)
			(*iter)->cleanupTempData();
	}

	int state = tra_dead;

	if (transaction->tra_save_point)
	{
		// Make sure that any error during savepoint undo is handled by marking
		// the transaction as dead.

		try
		{
			// Release all user savepoints except transaction one
			// It will clean up blob ids and temporary space anyway but faster than rollback
			// because record data won't be updated with intermediate versions
			while (transaction->tra_save_point && !transaction->tra_save_point->isRoot())
			{
				REPL_save_cleanup(tdbb, transaction, transaction->tra_save_point, true);
				transaction->tra_save_point = transaction->tra_save_point->rollforward(tdbb);
			}

			if (transaction->tra_save_point)
			{
				// We still can use the undo log for rollback, it wasn't reset because of
				// no_auto_undo flag or being oversized

				fb_assert(transaction->tra_save_point->isRoot());

				// In an attempt to avoid deadlocks, clear the precedence by writing
				// all dirty buffers for this transaction.

				if (transaction->tra_flags & TRA_write)
				{
					transaction_flush(tdbb, FLUSH_TRAN, transaction->tra_number);
					transaction->rollbackSavepoint(tdbb);
					transaction_flush(tdbb, FLUSH_TRAN, transaction->tra_number);
				}
				else
					transaction->rollbackSavepoint(tdbb);

				// All changes are undone, so we may mark the transaction
				// as committed
				state = tra_committed;
			}
		}
		catch (const Firebird::Exception&)
		{
			// Prevent a bugcheck in TRA_set_state to cause a loop
			// Clear the error because the rollback will succeed.
			fb_utils::init_status(tdbb->tdbb_status_vector);

			// If undo failed, free all savepoints
			Savepoint::destroy(transaction->tra_save_point);
		}

		fb_assert(!transaction->tra_save_point);
	}
	else if (!(transaction->tra_flags & TRA_write))
	{
		// There were no changes within the transaction, so we may mark it
		// as committed
		state = tra_committed;
	}

	if (!(dbb->dbb_flags & DBB_dropping))
	{
		const auto sysTran = tdbb->getAttachment()->getSysTransaction();
		if (sysTran->tra_flags & TRA_write)
			transaction_flush(tdbb, FLUSH_SYSTEM, 0);
	}

	// If this is a rollback retain abort this transaction and start a new one.

	if (retaining_flag)
	{
		retain_context(tdbb, transaction, false, state);
		trace.finish(ITracePlugin::RESULT_SUCCESS);
		return;
	}

	REPL_trans_rollback(tdbb, transaction);
	TRA_set_state(tdbb, transaction, transaction->tra_number, state);

	// Undo any uncommitted changes in the tablespace cache
	dbb->dbb_tablespaces.rollback(tdbb, transaction);

	TRA_release_transaction(tdbb, transaction, &trace);
}


void TRA_set_state(thread_db* tdbb, jrd_tra* transaction, TraNumber number, int state)
{
/**************************************
 *
 *	T R A _ s e t _ s t a t e
 *
 **************************************
 *
 * Functional description
 *	Set the state of a transaction in the inventory page.
 *
 **************************************/
	SET_TDBB(tdbb);
	const Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// If it is a ReadOnly DB, set the new state in the TIP cache and return
	if (dbb->readOnly() && dbb->dbb_tip_cache)
	{
		TPC_set_state(tdbb, number, state);
		return;
	}

	// If we're terminating ourselves and we've been precommitted then just return.

	if (transaction && transaction->tra_number == number &&
		(transaction->tra_flags & TRA_precommitted))
	{
		return;
	}

	const ULONG trans_per_tip = dbb->dbb_page_manager.transPerTIP;
	const ULONG sequence = number / trans_per_tip;
	const ULONG byte = TRANS_OFFSET(number % trans_per_tip);
	const USHORT shift = TRANS_SHIFT(number);

	WIN window(DB_PAGE_SPACE);
	tx_inv_page* tip = fetch_inventory_page(tdbb, &window, sequence, LCK_write);

	UCHAR* address = tip->tip_transactions + byte;
	const int old_state = ((*address) >> shift) & TRA_MASK;

#ifdef SUPERSERVER_V2
	CCH_MARK(tdbb, &window);
	const ULONG generation = tip->tip_header.pag_generation;
#else
	if (!(dbb->dbb_flags & DBB_shared) || !transaction  ||
		(transaction->tra_flags & TRA_write) ||
		old_state != tra_active || state != tra_committed)
	{
		CCH_MARK_MUST_WRITE(tdbb, &window);
	}
	else
		CCH_MARK(tdbb, &window);
#endif

	// set the state on the TIP page

	*address &= ~(TRA_MASK << shift);
	*address |= state << shift;

	// set the new state in the TIP cache as well

	if (dbb->dbb_tip_cache)
		TPC_set_state(tdbb, number, state);

	CCH_RELEASE(tdbb, &window);

#ifdef SUPERSERVER_V2
	// Let the TIP be lazily updated for read-only queries.
	// To amortize write of TIP page for update transactions,
	// exit engine to allow other transactions to update the TIP
	// and use page generation to determine if page was written.

	if (transaction && !(transaction->tra_flags & TRA_write))
		return;

	{ //scope
		Database::Checkout dcoHolder(dbb, FB_FUNCTION);
		Thread::yield();
	}
	tip = reinterpret_cast<tx_inv_page*>(CCH_FETCH(tdbb, &window, LCK_write, pag_transactions));
	if (generation == tip->tip_header.pag_generation)
		CCH_MARK_MUST_WRITE(tdbb, &window);
	CCH_RELEASE(tdbb, &window);
#endif

}


int TRA_snapshot_state(thread_db* tdbb, const jrd_tra* trans, TraNumber number, CommitNumber* snapshot)
{
/**************************************
 *
 *	T R A _ s n a p s h o t _ s t a t e
 *
 **************************************
 *
 * Functional description
 *	Get the state of a numbered transaction when a
 *	transaction started.
 *
 **************************************/

	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	Attachment* att = tdbb->getAttachment();

	// Inhibit intermediate GC by default

	if (snapshot)
		*snapshot = CN_ACTIVE;

	if (number == trans->tra_number)
		return tra_us;

	// If the transaction is older than the oldest
	// interesting transaction, it must be committed.

	if (number < trans->tra_oldest)
	{
		if (snapshot)
			*snapshot = att->att_active_snapshots.getSnapshotForVersion(CN_PREHISTORIC);
		return tra_committed;
	}

	// If the transaction is the system transaction, it is considered committed.

	if (number == TRA_system_transaction)
	{
		if (snapshot)
			*snapshot = att->att_active_snapshots.getSnapshotForVersion(CN_PREHISTORIC);
		return tra_committed;
	}

	// Determine transaction state and commit number if any

	int state;
	CommitNumber stateCn = CN_PREHISTORIC;

	if (TipCache* tip_cache = dbb->dbb_tip_cache)
	{
		stateCn = tip_cache->snapshotState(tdbb, number);
		switch (stateCn)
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
			default:
				state = tra_committed;
				if (snapshot)
					*snapshot = att->att_active_snapshots.getSnapshotForVersion(stateCn);
				break;
		}
	}
	else
		state = TRA_fetch_state(tdbb, number);

	// If the transaction is a committed sub-transction - do the easy lookup.

	if (trans->tra_commit_sub_trans && trans->tra_commit_sub_trans->test(number))
		return tra_committed;

	if (trans->tra_flags & TRA_read_committed)
	{
		if ((trans->tra_flags & TRA_read_consistency) && state == tra_committed)
		{
			// GC thread accesses data directly without any request
			if (const Request* current_request = tdbb->getRequest())
			{
				// Notes:
				// 1) There is no request snapshot when we build expression index
				// 2) Disable read committed snapshot after we encountered update conflict
				const Request* snapshot_request = current_request->req_snapshot.m_owner;
				if (snapshot_request && !(snapshot_request->req_flags & req_update_conflict))
				{
					if (stateCn > snapshot_request->req_snapshot.m_number)
						return tra_active;
				}
			}
		}
		return state;
	}

	// The system transaction can read data from active transactions.

	if (trans->tra_flags & TRA_system)
	{
		if (state == tra_active)
			return tra_committed;

		return state;
	}

	if (state == tra_committed && stateCn > trans->tra_snapshot_number)
		return tra_active;

	return state;
}


jrd_tra* TRA_start(thread_db* tdbb, ULONG flags, SSHORT lock_timeout, Jrd::jrd_tra* outer)
{
/**************************************
 *
 *	T R A _ s t a r t
 *
 **************************************
 *
 * Functional description
 *	Start a user transaction.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	Jrd::Attachment* const attachment = tdbb->getAttachment();

	// Starting new transactions should be allowed for threads which
	// are running purge_attachment() because it's needed for
	// ON DISCONNECT triggers
	if (dbb->dbb_ast_flags & DBB_shut_tran &&
		attachment->att_purge_tid != Thread::getCurrentThreadId())
	{
		ERR_post(Arg::Gds(isc_shutinprog) << Arg::Str(attachment->att_filename));
	}

	// To handle the problems of relation locks, allocate a temporary
	// transaction block first, seize relation locks, then go ahead and
	// make up the real transaction block.
	MemoryPool* const pool = outer ? outer->getAutonomousPool() : dbb->createPool();
	Jrd::ContextPoolHolder context(tdbb, pool);
	jrd_tra* const transaction = jrd_tra::create(pool, attachment, outer);

	transaction->tra_flags = flags & (TRA_OPTIONS_MASK | TRA_meta);
	transaction->tra_lock_timeout = lock_timeout;

	try
	{
		transaction_start(tdbb, transaction);
	}
	catch (const Exception&)
	{
		jrd_tra::destroy(attachment, transaction);
		throw;
	}

	if (!(flags & TRA_meta) &&
		attachment->att_trace_manager->needs(ITraceFactory::TRACE_EVENT_TRANSACTION_START))
	{
		TraceConnectionImpl conn(attachment);
		TraceTransactionImpl tran(transaction);
		attachment->att_trace_manager->event_transaction_start(&conn,
			&tran, 0, NULL, ITracePlugin::RESULT_SUCCESS);
	}

	return transaction;
}


jrd_tra* TRA_start(thread_db* tdbb, int tpb_length, const UCHAR* tpb, Jrd::jrd_tra* outer)
{
/**************************************
 *
 *	T R A _ s t a r t
 *
 **************************************
 *
 * Functional description
 *	Start a user transaction.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	Jrd::Attachment* attachment = tdbb->getAttachment();

	// Starting new transactions should be allowed for threads which
	// are running purge_attachment() because it's needed for
	// ON DISCONNECT triggers
	if (dbb->dbb_ast_flags & DBB_shut_tran &&
		attachment->att_purge_tid != Thread::getCurrentThreadId())
	{
		ERR_post(Arg::Gds(isc_shutinprog) << Arg::Str(attachment->att_filename));
	}

	// To handle the problems of relation locks, allocate a temporary
	// transaction block first, seize relation locks, then go ahead and
	// make up the real transaction block.
	MemoryPool* const pool = outer ? outer->getAutonomousPool() : dbb->createPool();
	Jrd::ContextPoolHolder context(tdbb, pool);
	jrd_tra* const transaction = jrd_tra::create(pool, attachment, outer);

	try
	{
		transaction_options(tdbb, transaction, tpb, tpb_length);
		transaction_start(tdbb, transaction);
	}
	catch (const Exception&)
	{
		jrd_tra::destroy(attachment, transaction);
		throw;
	}

	if (attachment->att_trace_manager->needs(ITraceFactory::TRACE_EVENT_TRANSACTION_START))
	{
		TraceConnectionImpl conn(attachment);
		TraceTransactionImpl tran(transaction);
		attachment->att_trace_manager->event_transaction_start(&conn,
			&tran, tpb_length, tpb, ITracePlugin::RESULT_SUCCESS);
	}

	return transaction;
}


int TRA_state(const UCHAR* bit_vector, TraNumber oldest, TraNumber number) noexcept
{
/**************************************
 *
 *	T R A _ s t a t e
 *
 **************************************
 *
 * Functional description
 *	Get the state of a transaction from a cached
 *	bit vector.
 *	NOTE: This code is reproduced elsewhere in
 *	this module for speed.  If changes are made
 *	to this code make them in the replicated code also.
 *
 **************************************/
	const TraNumber base = oldest & ~TRA_MASK;
	const ULONG byte = TRANS_OFFSET(number - base);
	const USHORT shift = TRANS_SHIFT(number);

	return (bit_vector[byte] >> shift) & TRA_MASK;
}


void TRA_sweep(thread_db* tdbb)
{
/**************************************
 *
 *	T R A _ s w e e p
 *
 **************************************
 *
 * Functional description
 *	Make a garbage collection pass thru database.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	dbb->initiateSweepRun(tdbb);

	fb_assert(dbb->dbb_flags & DBB_sweep_in_progress);

	Jrd::Attachment* const attachment = tdbb->getAttachment();

	jrd_tra* const tdbb_old_trans = tdbb->getTransaction();

	jrd_tra* transaction = NULL;

	// Clean up the temporary locks we've gotten in case anything goes wrong

	try {

		// Identify ourselves as a sweeper thread. This accomplishes two goals:
		// 1) Sweep transaction is started "precommitted" and
		// 2) Execution is throttled in JRD_reschedule() by
		// yielding the processor when our quantum expires.

		ThreadSweepGuard sweepGuard(tdbb);

		TraceSweepEvent traceSweep(tdbb);

		// Start a transaction, if necessary, to perform the sweep.
		// Save the transaction's oldest snapshot as it is refreshed
		// during the course of the database sweep. Since it is used
		// below to advance the OIT we must save it before it changes.

		transaction = TRA_start(tdbb, sizeof(sweep_tpb), sweep_tpb);

		TraNumber transaction_oldest_active = transaction->tra_oldest_active;
		tdbb->setTransaction(transaction);

		// The garbage collector runs asynchronously with respect to
		// our database sweep. This isn't good enough since we must
		// be absolutely certain that all dead transactions have been
		// swept from the database before advancing the OIT. Turn off
		// the "notify garbage collector" flag for the attachment and
		// synchronously perform the garbage collection ourselves.

		attachment->att_flags &= ~ATT_notify_gc;

		if (VIO_sweep(tdbb, transaction, &traceSweep))
		{
			// At this point, we know that no record versions belonging to dead
			// transactions remain anymore. However, there may still be limbo
			// transactions, so we need to find the oldest one between tra_oldest and tra_top.
			// As our transaction is read-committed (see sweep_tpb), we have to scan
			// the global TIP cache.

			int oldest_state = 0;
			const TraNumber oldest_limbo =
				TPC_find_states(tdbb, transaction->tra_oldest, transaction->tra_top - 1,
								1 << tra_limbo, oldest_state);

			const TraNumber active = oldest_limbo ? oldest_limbo : transaction->tra_top;

			// Flush page buffers to insure that no dangling records from
			// dead transactions are left on-disk. This must be done before
			// the OIT is advanced and the header page is written to disk.
			// If the header page was written before flushing the page buffers
			// and there was a server crash, the dead records would appear
			// committed since their TID would now be less than the OIT recorded
			// in the database.

			CCH_flush(tdbb, FLUSH_SWEEP, 0);

			WIN window(HEADER_PAGE_NUMBER);
			header_page* const header = (header_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_header);

			if (header->hdr_oldest_transaction < --transaction_oldest_active)
			{
				CCH_MARK_MUST_WRITE(tdbb, &window);
				header->hdr_oldest_transaction = MIN(active, transaction_oldest_active);
			}

			traceSweep.update(header);

			CCH_RELEASE(tdbb, &window);

			traceSweep.finish();
		}

		TRA_commit(tdbb, transaction, false);

		tdbb->setTransaction(tdbb_old_trans);
		dbb->clearSweepFlags(tdbb);
	}
	catch (const Firebird::Exception& ex)
	{
		PathName message = "Error during sweep of ";
		message += dbb->dbb_database_name;
		message += ':';
		iscLogException(message.c_str(), ex);

		ex.stuffException(tdbb->tdbb_status_vector);

		if (transaction)
		{
			try
			{
				TRA_commit(tdbb, transaction, false);
			}
			catch (const Firebird::Exception& ex2)
			{
				ex2.stuffException(tdbb->tdbb_status_vector);
			}
		}

		tdbb->setTransaction(tdbb_old_trans);
		dbb->clearSweepFlags(tdbb);

		throw;
	}
}


int TRA_wait(thread_db* tdbb, jrd_tra* trans, TraNumber number, tra_wait_t wait)
{
/**************************************
 *
 *	T R A _ w a i t
 *
 **************************************
 *
 * Functional description
 *	Wait for a given transaction to drop into a stable state (i.e. non-active)
 *	state.  To do this, we first wait on the transaction number.  When we
 *	are able to get the lock, the transaction is not longer bona fide
 *	active.  Next, we determine the state of the transaction from the
 *	transaction inventory page.  If either committed, dead, or limbo,
 *	we return the state.  If the transaction is still marked active,
 *	however, declare the transaction dead, and mark the transaction
 *	inventory page accordingly.
 *
 **************************************/
	SET_TDBB(tdbb);
	const Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// Create, wait on, and release lock on target transaction.  If
	// we can't get the lock due to deadlock

	if (wait == tra_no_wait)
		return TRA_get_state(tdbb, number);

	Lock temp_lock(tdbb, sizeof(TraNumber), LCK_tra);
	temp_lock.setKey(number);

	const SSHORT timeout = (wait == tra_wait) ? trans->getLockWait() : 0;

	if (!LCK_lock(tdbb, &temp_lock, LCK_read, timeout))
	{
		fb_utils::init_status(tdbb->tdbb_status_vector);
		return tra_active;
	}

	Cleanup releaseLock([&]
	{
		LCK_release(tdbb, &temp_lock);
	});

	// We hold the lock: the transaction has no owner now and nobody can reconnect
	// to it (transaction in limbo could be reconnected by gfix, for example).
	// Get the state while the lock is held. If the transaction is still marked
	// active on disk, it is marked dead there. The TIP cache is updated as well.

	return TPC_locked_state(tdbb, number);
}


#ifdef SUPERSERVER_V2
static TraNumber bump_transaction_id(thread_db* tdbb, WIN* window)
{
/**************************************
 *
 *	b u m p _ t r a n s a c t i o n _ i d
 *
 **************************************
 *
 * Functional description
 *	Fetch header and bump next transaction id.  If necessary,
 *	extend TIP.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	if (dbb->dbb_next_transaction >= MAX_TRA_NUMBER - 1)
	{
		CCH_RELEASE(tdbb, window);
		ERR_post(Arg::Gds(isc_imp_exc) <<
				 Arg::Gds(isc_tra_num_exc));
	}
	const TraNumber number = ++dbb->dbb_next_transaction;
	dbb->assignLastestTransactionId(number);

	// No need to write TID onto the TIP page, for a RO DB
	if (dbb->readOnly())
		return number;

	// If this is the first transaction on a TIP, allocate the TIP now.
	// Note, first TIP page is created with the database itself,
	// see JProvider::createDatabase.

	const bool new_tip = ((number % dbb->dbb_page_manager.transPerTIP) == 0);

	if (new_tip)
		TRA_extend_tip(tdbb, (number / dbb->dbb_page_manager.transPerTIP)); //, window);

	return number;
}
#else


static header_page* bump_transaction_id(thread_db* tdbb, WIN* window, bool dontWrite)
{
/**************************************
 *
 *	b u m p _ t r a n s a c t i o n _ i d
 *
 **************************************
 *
 * Functional description
 *	Fetch header and bump next transaction id.  If necessary,
 *	extend TIP.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	window->win_page = HEADER_PAGE_NUMBER;
	header_page* header = (header_page*) CCH_FETCH(tdbb, window, LCK_write, pag_header);

	const TraNumber next_transaction = header->hdr_next_transaction;
	const TraNumber oldest_transaction = header->hdr_oldest_transaction;
	const TraNumber oldest_active = header->hdr_oldest_active;
	const TraNumber oldest_snapshot = header->hdr_oldest_snapshot;

	// Before incrementing the next transaction Id, make sure the current one is valid
	if (next_transaction)
	{
		if (oldest_active > next_transaction)
			BUGCHECK(266);		//next transaction older than oldest active

		if (oldest_transaction > next_transaction)
			BUGCHECK(267);		// next transaction older than oldest transaction
	}

	if (next_transaction >= MAX_TRA_NUMBER - 1)
	{
		CCH_RELEASE(tdbb, window);
		ERR_post(Arg::Gds(isc_imp_exc) <<
				 Arg::Gds(isc_tra_num_exc));
	}

	const TraNumber number = next_transaction + 1;

	// If this is the first transaction on a TIP, allocate the TIP now.
	// Note, first TIP page is created with the database itself,
	// see JProvider::createDatabase.

	const bool new_tip = ((number % dbb->dbb_page_manager.transPerTIP) == 0);

	if (new_tip)
	{
		try
		{
			TRA_extend_tip(tdbb, (number / dbb->dbb_page_manager.transPerTIP)); //, window);
		}
		catch (Exception&)
		{
			CCH_RELEASE(tdbb, window);
			throw;
		}
	}

	// Extend, if necessary, has apparently succeeded.  Next, update header page

	if (dontWrite && !new_tip)
		CCH_MARK(tdbb, window);
	else
		CCH_MARK_MUST_WRITE(tdbb, window);

	//dbb->assignLatestTransactionId(number);
	dbb->dbb_next_transaction = number;
	header->hdr_next_transaction = number;

	if (dbb->dbb_oldest_transaction > oldest_transaction)
		header->hdr_oldest_transaction = dbb->dbb_oldest_transaction;

	if (dbb->dbb_oldest_active > oldest_active)
		header->hdr_oldest_active = dbb->dbb_oldest_active;

	if (dbb->dbb_oldest_snapshot > oldest_snapshot)
		header->hdr_oldest_snapshot = dbb->dbb_oldest_snapshot;

	return header;
}
#endif


static void expand_view_lock(thread_db* tdbb, jrd_tra* transaction, jrd_rel* relation,
	UCHAR lock_type, const char* option_name, RelationLockTypeMap& lockmap, const int level)
{
/**************************************
 *
 *	e x p a n d _ v i e w _ l o c k
 *
 **************************************
 *
 * Functional description
 *	A view in a RESERVING will lead to all tables in the
 *	view being locked.
 *  Some checks only apply when the user reserved directly the table or view.
 *
 **************************************/
	SET_TDBB(tdbb);

	if (level == 30)
	{
		ERR_post(Arg::Gds(isc_bad_tpb_content) <<
				 Arg::Gds(isc_tpb_reserv_max_recursion) << Arg::Num(30));
	}

	// LCK_none < LCK_SR < LCK_PR < LCK_SW < LCK_EX
	UCHAR oldlock;
	const bool found = lockmap.get(relation->getId(), oldlock);

	if (found && oldlock > lock_type)
	{
		const char* newname = get_lockname_v3(lock_type);
		const char* oldname = get_lockname_v3(oldlock);

		if (level)
		{
			lock_type = oldlock; // Preserve the old, more powerful lock.
			ERR_post_warning(Arg::Warning(isc_tpb_reserv_stronger_wng) << relation->getName().toQuotedString() <<
																		  Arg::Str(oldname) <<
																		  Arg::Str(newname));
		}
		else
		{
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_stronger) << relation->getName().toQuotedString() <<
														  Arg::Str(oldname) <<
														  Arg::Str(newname));
		}
	}

	if (level == 0)
	{
		fb_assert(!relation->rel_view_rse && !relation->rel_view_contexts.getCount());
		// Reject explicit attempts to take locks on virtual tables.
		if (relation->isVirtual())
		{
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_virtualtbl) << relation->getName().toQuotedString());
		}

		// Reject explicit attempts to take locks on system tables.
		if (relation->isSystem())
		{
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
		    		 Arg::Gds(isc_tpb_reserv_systbl) << relation->getName().toQuotedString());
		}

		if (relation->isTemporary() && (lock_type == LCK_PR || lock_type == LCK_EX))
		{
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_temptbl) << Arg::Str(get_lockname_v3(LCK_PR)) <<
					 									 Arg::Str(get_lockname_v3(LCK_EX)) <<
														 relation->getName().toQuotedString());
		}
	}
	else
	{
		fb_assert(relation->rel_view_rse && relation->rel_view_contexts.getCount());
		// Ignore implicit attempts to take locks on special tables through views.
		if (relation->isVirtual() || relation->isSystem())
			return;

		// We can't propagate a view's LCK_PR or LCK_EX to a temporary table.
		if (relation->isTemporary())
		{
			switch (lock_type)
			{
			case LCK_PR:
				lock_type = LCK_SR;
				break;
			case LCK_EX:
				lock_type = LCK_SW;
				break;
			}
		}
	}

	// set up the lock on the relation/view
	Lock* lock = RLCK_transaction_relation_lock(tdbb, transaction, relation->getPermanent());
	lock->lck_logical = lock_type;

	if (!found)
		*lockmap.put(relation->getId()) = lock_type;

	const ViewContexts& ctx = relation->rel_view_contexts;

	for (FB_SIZE_T i = 0; i < ctx.getCount(); ++i)
	{
		if (ctx[i]->vcx_type == VCT_PROCEDURE)
			continue;

		jrd_rel* base_rel = MetadataCache::getVersioned<Cached::Relation>(tdbb, ctx[i]->vcx_relation_name, CacheFlag::AUTOCREATE);
		if (!base_rel)
		{
			// should be a BUGCHECK
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_baserelnotfound) << ctx[i]->vcx_relation_name.toQuotedString() <<
																 relation->getName().toQuotedString() <<
																 Arg::Str(option_name));
		}

		expand_view_lock(tdbb, transaction, base_rel, lock_type, option_name, lockmap, level + 1);
	}
}


static tx_inv_page* fetch_inventory_page(thread_db* tdbb,
										 WIN* window,
										 ULONG sequence,
										 USHORT lock_level)
{
/**************************************
 *
 *	f e t c h _ i n v e n t o r y _ p a g e
 *
 **************************************
 *
 * Functional description
 *	Fetch a transaction inventory page.
 *	Use the opportunity to cache the info
 *	in the TIP cache.
 *
 **************************************/
	SET_TDBB(tdbb);

	window->win_page = inventory_page(tdbb, sequence);
	tx_inv_page* tip = (tx_inv_page*) CCH_FETCH(tdbb, window, lock_level, pag_transactions);

	return tip;
}


static constexpr const char* get_lockname_v3(const UCHAR lock) noexcept
{
/**************************************
 *
 * g e t _ l o c k n a m e _ v 3
 *
 **************************************
 *
 * Functional description
 *	Get the lock mnemonic, given its binary value.
 *	This is for TPB versions 1 & 3.
 *
 **************************************/
	switch (lock)
	{
	case LCK_none:
	case LCK_SR:
		return "isc_tpb_lock_read, isc_tpb_shared";
	case LCK_PR:
		return "isc_tpb_lock_read, isc_tpb_protected/isc_tpb_exclusive";
	case LCK_SW:
		return "isc_tpb_lock_write, isc_tpb_shared";
	case LCK_EX:
		return "isc_tpb_lock_write, isc_tpb_protected/isc_tpb_exclusive";
	default:
		return "unknown";
	}
}


static ULONG inventory_page(thread_db* tdbb, ULONG sequence)
{
/**************************************
 *
 *	i n v e n t o r y _ p a g e
 *
 **************************************
 *
 * Functional description
 *	Get the physical page number of the n-th transaction inventory
 *	page. If not found, try to reconstruct using sibling pointer
 *	from last known TIP page.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	if (const ULONG pageno = dbb->getKnownPage(pag_transactions, sequence))
		return pageno;

	while (sequence >= dbb->getKnownPagesCount(pag_transactions))
	{
		DPM_scan_pages(tdbb, pag_transactions);

		const ULONG tipCount = dbb->getKnownPagesCount(pag_transactions);
		if (sequence < tipCount)
			break;

		if (!tipCount)
			BUGCHECK(165);		// msg 165 cannot find tip page

		WIN window(DB_PAGE_SPACE, dbb->getKnownPage(pag_transactions, tipCount - 1));
		tx_inv_page* tip = (tx_inv_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_transactions);
		const ULONG next = tip->tip_next;
		CCH_RELEASE(tdbb, &window);
		if (!(window.win_page = next))
			BUGCHECK(165);		// msg 165 cannot find tip page

		// Type check it
		tip = (tx_inv_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_transactions);
		CCH_RELEASE(tdbb, &window);
		DPM_pages(tdbb, 0, pag_transactions, tipCount, window.win_page);
	}

	return dbb->getKnownPage(pag_transactions, sequence);
}


void jrd_tra::unlinkFromAttachment()
{
	if (tra_flags & TRA_meta)
		return;						// Unlinked on creation

	for (jrd_tra** ptr = &tra_attachment->att_transactions; *ptr; ptr = &(*ptr)->tra_next)
	{
		if (*ptr == this)
		{
			*ptr = tra_next;
			return;
		}
	}

	tra_abort("transaction to unlink is missing in the attachment");
}


void jrd_tra::linkToAttachment(Attachment* attachment) noexcept
{
/**************************************
 *
 *	l i n k _ t r a n s a c t i o n
 *
 **************************************
 *
 * Functional description
 *	Link transaction block into database attachment.
 *
 **************************************/
	tra_next = attachment->att_transactions;
	attachment->att_transactions = this;
}


void jrd_tra::tra_abort(const char* reason)
{
	string buff;
	buff.printf("Failure working with transactions list: %s", reason);
	Syslog::Record(Syslog::Error, buff.c_str());
	gds__log(buff.c_str());
#ifdef DEV_BUILD
	abort();
#endif
}


void MetadataCache::release_temp_tables(thread_db* tdbb, jrd_tra* transaction)
{
/**************************************
 *
 *	r e l e a s e _ t e m p _ t a b l e s
 *
 **************************************
 *
 * Functional description
 *	Release (delete pages) temporary tables with transaction lifetime (ON COMMIT DELETE ROWS).
 *	This is called on full commit/rollback, not on commit retaining.
 *
 **************************************/
	// Release GTTs (Global Temporary Tables) with transaction lifetime
	for (const auto relation : MetadataCache::get(tdbb)->mdc_relations)
	{
		if (relation->rel_flags & REL_temp_tran)
			relation->deletePages(tdbb, transaction->tra_number);
	}

	// Release LTTs (Local Temporary Tables) with transaction lifetime
	const auto att = tdbb->getAttachment();

	for (const auto& lttEntry : att->att_local_temporary_tables)
	{
		if (const auto ltt = lttEntry.second)
		{
			if (const auto relation = ltt->relation)
			{
				if (relation->checkFlags(REL_temp_tran))
					relation->getPermanent()->deletePages(tdbb, transaction->tra_number);
			}
		}
	}
}


void MetadataCache::retain_temp_tables(thread_db* tdbb, jrd_tra* transaction, TraNumber new_number)
{
/**************************************
 *
 *	r e t a i n _ t e m p _ t a b l e s
 *
 **************************************
 *
 * Functional description
 *	Reassign instance of temporary tables with transaction lifetime to the new
 *  transaction number (see retain_context). This is called on commit retaining
 *  to preserve the data in ON COMMIT DELETE ROWS tables.
 *
 **************************************/

	// Retain GTTs (Global Temporary Tables) with transaction lifetime
	for (const auto relation : MetadataCache::get(tdbb)->mdc_relations)
	{
		if (relation->rel_flags & REL_temp_tran)
			relation->retainPages(tdbb, transaction->tra_number, new_number);
	}

	// Retain LTTs (Local Temporary Tables) with transaction lifetime
	const auto att = tdbb->getAttachment();

	for (const auto& lttEntry : att->att_local_temporary_tables)
	{
		if (const auto ltt = lttEntry.second)
		{
			if (const auto relation = ltt->relation)
			{
				const auto relPerm = ltt->relation->getPermanent();
				fb_assert(relPerm);

				if (relPerm->rel_flags & REL_temp_tran)
					relPerm->retainPages(tdbb, transaction->tra_number, new_number);
			}
		}
	}
}


static void restart_requests(thread_db* tdbb, jrd_tra* trans)
{
/**************************************
 *
 *	r e s t a r t _ r e q u e s t s
 *
 **************************************
 *
 * Functional description
 *	Restart all requests in the current
 *	attachment to utilize the passed
 *	transaction.
 *
 **************************************/
	SET_TDBB(tdbb);

	for (Request** i = trans->tra_attachment->att_requests.begin();
		 i != trans->tra_attachment->att_requests.end();
		 ++i)
	{
		auto* statement = (*i)->getStatement();
		statement->restartRequests(tdbb, trans);
	}
}


static void retain_context(thread_db* tdbb, jrd_tra* transaction, bool commit, int state)
{
/**************************************
 *
 *	r e t a i n _ c o n t e x t
 *
 **************************************
 *
 * Functional description
 *	If 'commit' flag is true, commit the transaction,
 *	else rollback the transaction.
 *
 *	Commit/rollback a transaction while preserving the
 *	context, in particular, its snapshot. The
 *	trick is to insure that the transaction's
 *	oldest active is seen by other transactions
 *	simultaneously starting up.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// All savepoints must already be released in TRA_commit/TRA_rollback
	fb_assert(!transaction->tra_save_point);

	// The new transaction needs to remember the 'commit-retained' transaction
	// because it must see the operations of the 'commit-retained' transaction and
	// its snapshot doesn't contain these operations.

	if (commit)
		TBM_SET(tdbb->getDefaultPool(), &transaction->tra_commit_sub_trans, transaction->tra_number);

	// Create a new transaction lock, inheriting oldest active from transaction being committed.

	WIN window(DB_PAGE_SPACE);
	TraNumber new_number;
#ifdef SUPERSERVER_V2
	new_number = bump_transaction_id(tdbb, &window);
#else
	if (dbb->readOnly())
		new_number = dbb->generateTransactionId();
	else
	{
		const bool dontWrite = (dbb->dbb_flags & DBB_shared) &&
			(transaction->tra_flags & TRA_readonly);

		const auto* header = bump_transaction_id(tdbb, &window, dontWrite);
		new_number = header->hdr_next_transaction;
	}
#endif

	Lock* new_lock = NULL;
	Lock* old_lock = transaction->tra_lock;
	if (old_lock)
	{
		new_lock = FB_NEW_RPT(*tdbb->getDefaultPool(), 0) Lock(tdbb, sizeof(TraNumber), LCK_tra);
		new_lock->setKey(new_number);
		new_lock->lck_data = transaction->tra_lock->lck_data;

		if (!LCK_lock(tdbb, new_lock, LCK_write, LCK_WAIT))
		{
#ifndef SUPERSERVER_V2
			if (!dbb->readOnly())
				CCH_RELEASE(tdbb, &window);
#endif
			ERR_post(Arg::Gds(isc_lock_conflict));
		}
	}

#ifndef SUPERSERVER_V2
	if (!dbb->readOnly())
		CCH_RELEASE(tdbb, &window);
#endif

	// Update database notion of the youngest commit retaining
	// transaction before committing the first transaction. This
	// secures the original snapshot by insuring the oldest active
	// is seen by other transactions.

	const TraNumber old_number = transaction->tra_number;

	if (!dbb->readOnly())
	{
		if (commit)
			REPL_trans_commit(tdbb, transaction);
		else
			REPL_trans_rollback(tdbb, transaction);

		// Set the state on the inventory page
		TRA_set_state(tdbb, transaction, old_number, state);

		if (!commit)
		{
			// Undo any uncommitted changes in the tablespace cache
			dbb->dbb_tablespaces.rollback(tdbb, transaction);
		}
	}

	MetadataCache::retain_temp_tables(tdbb, transaction, new_number);

	transaction->tra_number = new_number;

	// Release transaction lock since it isn't needed
	// anymore and the new one is already in place.

	if (old_lock)
	{
		++transaction->tra_use_count;
		LCK_release(tdbb, old_lock);
		transaction->tra_lock = new_lock;
		--transaction->tra_use_count;
		delete old_lock;
	}

	// Perform any post commit work OR delete entries from deferred list

	if (commit)
		DFW_perform_post_commit_work(tdbb, transaction);
	else
		DFW_delete_deferred(transaction, -1);

	transaction->tra_flags &= ~(TRA_write | TRA_prepared);

	// Restart a transaction-level savepoint, unless NO AUTO UNDO is specified
	if (!(transaction->tra_flags & TRA_no_auto_undo))
		transaction->startSavepoint(true);

	if (transaction->tra_flags & TRA_precommitted)
	{
		if (!dbb->readOnly())
		{
			transaction->tra_flags &= ~TRA_precommitted;
			TRA_set_state(tdbb, transaction, new_number, tra_committed);
			transaction->tra_flags |= TRA_precommitted;
		}
	}
}


namespace {
	class SweepParameter final : public GlobalStorage
	{
	public:
		SweepParameter(Database* d) noexcept
			: dbb(d)
		{ }

		static void runSweep(SweepParameter* par)
		{
			FbLocalStatus status;
			PathName dbName(par->dbb->dbb_database_name);

			// temporarily disable automatic sweep for encrypted DBs with remote key
			ICryptKeyCallback* cryptCallback(nullptr);
#ifdef NEVERDEF
			ICryptKeyCallback* cryptCallback(par->dbb->dbb_callback);
			// small (~ 1/2 sec in 2020) delay to debug unload at problematic moment
			long long x = 0x10000000;
			while (--x > 0);
#endif

			// reference is needed to guarantee that provider exists
			// between semaphore release and attach database
			AutoPlugin<JProvider> prov(JProvider::getInstance());
			if (cryptCallback)
			{
				prov->setDbCryptCallback(&status, cryptCallback);
				status.check();
			}

			AutoDispose<IXpbBuilder> dpb(UtilInterfacePtr()->getXpbBuilder(&status, IXpbBuilder::DPB, nullptr, 0));
			status.check();
			dpb->insertString(&status, isc_dpb_user_name, "sweeper");
			status.check();
			constexpr UCHAR byte = isc_dpb_records;
			dpb->insertBytes(&status, isc_dpb_sweep, &byte, 1);
			status.check();
			const UCHAR* dpbBytes = dpb->getBuffer(&status);
			status.check();
			const unsigned dpbLen = dpb->getBufferLength(&status);
			status.check();

			AutoRelease<IAttachment> att(prov->attachDatabase(&status, dbName.c_str(), dpbLen, dpbBytes));
			if (fb_utils::containsErrorCode(status->getErrors(), isc_sweep_unable_to_run))
				return;

			status.check();
		}

		void exceptionHandler(const Exception& ex, ThreadFinishSync<SweepParameter*>::ThreadRoutine*)
		{
			FbLocalStatus st;
			ex.stuffException(&st);
			if (st->getErrors()[1] != isc_att_shutdown)
				iscLogException("Automatic sweep error", ex);

			if (dbb)
			{
				dbb->clearSweepStarting();
				SPTHR_DEBUG(fprintf(stderr, "called clearSweepStarting() dbb=%p par=%p\n", dbb, this));
				dbb = nullptr;
			}
		}

		static void cleanup(SweepParameter* par) noexcept
		{
			SPTHR_DEBUG(fprintf(stderr, "Cleanup dbb=%p par=%p\n", par->dbb, par));
			delete par;
		}

	private:
		Database* dbb;
	};

	typedef ThreadFinishSync<SweepParameter*, SweepParameter::cleanup> SweepSync;
	InitInstance<HalfStaticArray<SweepSync*, 16> > sweepThreads;
	GlobalPtr<Mutex> swThrMutex;
	bool sweepDown = false;
}


void TRA_shutdown_sweep()
{
/**************************************
 *
 *	T R A _ s h u t d o w n _ s w e e p
 *
 **************************************
 *
 * Functional description
 *	Wait for sweep threads exit.
 *
 **************************************/
	MutexLockGuard g(swThrMutex, FB_FUNCTION);
	if (sweepDown)
		return;
	sweepDown = true;

	auto& swThr(sweepThreads());
	for (unsigned n = 0; n < swThr.getCount(); ++n)
		swThr[n]->waitForCompletion();
	swThr.clear();
}


static void start_sweeper(thread_db* tdbb)
{
/**************************************
 *
 *	s t a r t _ s w e e p e r
 *
 **************************************
 *
 * Functional description
 *	Start a thread to sweep the database.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	bool started = false;

	if (!dbb->allowSweepThread(tdbb))
		return;

	TRA_update_counters(tdbb, dbb);

	try
	{
		MutexLockGuard g(swThrMutex, FB_FUNCTION);
		if (sweepDown)
			return;

		// perform housekeeping
		auto& swThr(sweepThreads());
		for (unsigned n = 0; n < swThr.getCount(); )
		{
			if (swThr[n]->tryWait())
			{
				delete swThr[n];
				swThr.remove(n);
			}
			else
				++n;
		}

		AutoPtr<SweepSync> sweepSync(FB_NEW SweepSync(*getDefaultMemoryPool(), SweepParameter::runSweep));
		SweepParameter* swPar = FB_NEW SweepParameter(dbb);
		sweepSync->run(swPar);
		started = true;
		sweepThreads().add(sweepSync.release());
	}
	catch (const Exception&)
	{
		if (!started)
			dbb->clearSweepStarting();
		throw;
	}
}


static void transaction_flush(thread_db* tdbb, USHORT flush_flag, TraNumber tra_number)
{
/**************************************
 *
 *	t r a n s a c t i o n _ f l u s h
 *
 **************************************
 *
 * Functional description
 *	Flush pages modified by user and/or system transaction.
 *  Note, flush of user transaction also flushed pages,
 *  changed by system transaction.
 *
 **************************************/
	fb_assert(flush_flag == FLUSH_TRAN || flush_flag == FLUSH_SYSTEM);

	CCH_flush(tdbb, flush_flag, tra_number);

	jrd_tra* const sysTran = tdbb->getAttachment()->getSysTransaction();
	sysTran->tra_flags &= ~TRA_write;
}


static void transaction_options(thread_db* tdbb,
								jrd_tra* transaction,
								const UCHAR* tpb, USHORT tpb_length)
{
/**************************************
 *
 *	t r a n s a c t i o n _ o p t i o n s
 *
 **************************************
 *
 * Functional description
 *	Process transaction options.
 *
 **************************************/
	SET_TDBB(tdbb);

	if (!tpb_length)
		return;

	const UCHAR* const end = tpb + tpb_length;

	if (*tpb != isc_tpb_version3 && *tpb != isc_tpb_version1)
		ERR_post(Arg::Gds(isc_bad_tpb_form) <<
				 Arg::Gds(isc_wrotpbver));

	Attachment* const attachment = tdbb->getAttachment();

	RelationLockTypeMap	lockmap;

	TriState wait, lock_timeout;
	TriState isolation, read_only, rec_version, read_consistency;
	bool anylock_write = false;
	bool shared_snapshot = false;

	++tpb;

	while (tpb < end)
	{
		const USHORT op = *tpb++;
		switch (op)
		{
		case isc_tpb_consistency:
			if (!isolation.assignOnce(true))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_multiple_txn_isolation));
			}

			if (read_consistency.isAssigned())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
					Arg::Str("isc_tpb_consistency") << Arg::Str("isc_tpb_read_consistency"));
			}

			if (shared_snapshot)
			{
				ERR_post(
					Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
						Arg::Str("isc_tpb_consistency") << Arg::Str("isc_tpb_at_snapshot_number"));
			}

			transaction->tra_flags |= TRA_degree3;
			transaction->tra_flags &= ~(TRA_read_committed | TRA_read_consistency | TRA_rec_version);
			break;

		case isc_tpb_concurrency:
			if (!isolation.assignOnce(true))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_multiple_txn_isolation));
			}

			if (read_consistency.isAssigned())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
					Arg::Str("isc_tpb_concurrency") << Arg::Str("isc_tpb_read_consistency"));
			}

			transaction->tra_flags &= ~TRA_degree3;
			transaction->tra_flags &= ~(TRA_read_committed | TRA_read_consistency | TRA_rec_version);
			break;

		case isc_tpb_read_committed:
			if (!isolation.assignOnce(true))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_multiple_txn_isolation));
			}

			if (shared_snapshot)
			{
				ERR_post(
					Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
						Arg::Str("isc_tpb_read_committed") << Arg::Str("isc_tpb_at_snapshot_number"));
			}

			transaction->tra_flags &= ~TRA_degree3;
			transaction->tra_flags |= TRA_read_committed;
			break;

		case isc_tpb_shared:
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_before_table) << Arg::Str("isc_tpb_shared"));
			break;

		case isc_tpb_protected:
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_before_table) << Arg::Str("isc_tpb_protected"));
			break;

		case isc_tpb_exclusive:
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_before_table) << Arg::Str("isc_tpb_exclusive"));
			break;

		case isc_tpb_wait:
			if (!wait.assignOnce(true))
			{
				if (!wait.asBool())
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_wait") <<
																	  Arg::Str("isc_tpb_nowait"));
				}
				else
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_wait"));
				}
			}
			break;

		case isc_tpb_rec_version:
			if (isolation.isAssigned() && !(transaction->tra_flags & TRA_read_committed))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_option_without_rc) << Arg::Str("isc_tpb_rec_version"));
			}

			if (!rec_version.assignOnce(true))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_rec_version"));
			}

			if (read_consistency.isAssigned())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
					Arg::Str("isc_tpb_rec_version") << Arg::Str("isc_tpb_read_consistency"));
			}

			transaction->tra_flags &= ~TRA_read_consistency;
			transaction->tra_flags |= TRA_rec_version;
			break;

		case isc_tpb_no_rec_version:
			if (isolation.isAssigned() && !(transaction->tra_flags & TRA_read_committed))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_option_without_rc) << Arg::Str("isc_tpb_no_rec_version"));
			}

			if (!rec_version.assignOnce(false))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_no_rec_version"));
			}

			if (read_consistency.isAssigned())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
					Arg::Str("isc_tpb_no_rec_version") << Arg::Str("isc_tpb_read_consistency"));
			}

			transaction->tra_flags &= ~(TRA_rec_version | TRA_read_consistency);
			break;

		case isc_tpb_read_consistency:
			if (isolation.isAssigned() && !(transaction->tra_flags & TRA_read_committed))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					Arg::Gds(isc_tpb_option_without_rc) << Arg::Str("isc_tpb_read_consistency"));
			}

			if (!read_consistency.assignOnce(true))
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_read_consistency"));
			}

			if (rec_version.isAssigned())
			{
				const auto tpbStr = rec_version.asBool() ?
					"isc_tpb_rec_version" : "isc_tpb_no_rec_version";

				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					// 'Option @1 is not valid if @2 was used previously in TPB'
					Arg::Gds(isc_tpb_conflicting_options) <<
					Arg::Str("isc_tpb_read_consistency") << Arg::Str(tpbStr) );
			}

			transaction->tra_flags |= TRA_read_committed | TRA_read_consistency | TRA_rec_version;
			break;

		case isc_tpb_nowait:
			if (lock_timeout.asBool())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_nowait") <<
																  Arg::Str("isc_tpb_lock_timeout"));
			}

			if (!wait.assignOnce(false))
			{
				if (wait.asBool())
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_nowait") <<
																	  Arg::Str("isc_tpb_wait"));
				}
				else
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_nowait"));
				}
			}

			transaction->tra_lock_timeout = 0;
			break;

		case isc_tpb_read:
			if (!read_only.assignOnce(true))
			{
				if (!read_only.asBool())
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_read") <<
																	  Arg::Str("isc_tpb_write"));
				}
				else
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_read"));
				}
			}

			// Cannot set the whole txn to R/O if we already saw a R/W table reservation.
			if (anylock_write)
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_readtxn_after_writelock));
			}

			transaction->tra_flags |= TRA_readonly;
			break;

		case isc_tpb_write:
			if (!read_only.assignOnce(false))
			{
				if (read_only.asBool())
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_write") <<
																	  Arg::Str("isc_tpb_read"));
				}
				else
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_write"));
				}
			}

			transaction->tra_flags &= ~TRA_readonly;
			break;

		case isc_tpb_ignore_limbo:
			transaction->tra_flags |= TRA_ignore_limbo;
			break;

		case isc_tpb_no_auto_undo:
			transaction->tra_flags |= TRA_no_auto_undo;
			break;

		case isc_tpb_auto_release_temp_blobid:
			transaction->tra_flags |= TRA_auto_release_temp_blobid;
			break;

		case isc_tpb_lock_table_schema:
			ERR_post(Arg::Gds(isc_bad_tpb_content) <<
					 Arg::Gds(isc_tpb_reserv_before_table) << Arg::Str("isc_tpb_lock_table_schema"));
			break;

		case isc_tpb_lock_write:
			// Cannot set a R/W table reservation if the whole txn is R/O.
			if (read_only.asBool())
			{
				ERR_post(Arg::Gds(isc_bad_tpb_content) <<
						 Arg::Gds(isc_tpb_writelock_after_readtxn));
			}
			anylock_write = true;
			[[fallthrough]];
		case isc_tpb_lock_read:
			{
				QualifiedName relationName;
				const char* option_name = (op == isc_tpb_lock_read) ?
					"isc_tpb_lock_read" : "isc_tpb_lock_write";

				// Do we have space for the identifier length?
				if (tpb >= end)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_reserv_missing_tlen) << Arg::Str(option_name));
				}

				USHORT len = *tpb++;
				if (len > MAX_SQL_IDENTIFIER_LEN)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_reserv_long_tlen) << Arg::Num(len) <<
																   Arg::Str(option_name));
				}

				if (!len)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_reserv_null_tlen) << Arg::Str(option_name));
				}

				// Does the identifier length surpasses the remaining of the TPB?
				if (tpb >= end)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_reserv_missing_tname) << Arg::Num(len) <<
							 										   Arg::Str(option_name));
				}

				if (end - tpb < len)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_reserv_corrup_tlen) << Arg::Num(len) <<
							 										 Arg::Str(option_name));
				}

				relationName.object = attachment->nameToMetaCharSet(tdbb,
					string(reinterpret_cast<const char*>(tpb), len));

				tpb += len;
				if (tpb < end && *tpb == isc_tpb_lock_table_schema)
				{
					// Do we have space for the identifier length?
					if (++tpb >= end)
					{
						ERR_post(
							Arg::Gds(isc_bad_tpb_content) <<
							Arg::Gds(isc_tpb_reserv_missing_tlen) << Arg::Str("isc_tpb_lock_table_schema"));
					}

					len = *tpb++;
					if (len > MAX_SQL_IDENTIFIER_LEN)
					{
						ERR_post(
							Arg::Gds(isc_bad_tpb_content) <<
							Arg::Gds(isc_tpb_reserv_long_tlen) <<
							Arg::Num(len) << Arg::Str("isc_tpb_lock_table_schema"));
					}

					if (!len)
					{
						ERR_post(
							Arg::Gds(isc_bad_tpb_content) <<
							Arg::Gds(isc_tpb_reserv_null_tlen) <<
							Arg::Str("isc_tpb_lock_table_schema"));
					}

					// Does the identifier length surpasses the remaining of the TPB?
					if (tpb >= end)
					{
						ERR_post(
							Arg::Gds(isc_bad_tpb_content) <<
							Arg::Gds(isc_tpb_reserv_missing_tname) <<
							Arg::Num(len) << Arg::Str("isc_tpb_lock_table_schema"));
					}

					if (end - tpb < len)
					{
						ERR_post(
							Arg::Gds(isc_bad_tpb_content) <<
							Arg::Gds(isc_tpb_reserv_corrup_tlen) <<
							Arg::Num(len) << Arg::Str("isc_tpb_lock_table_schema"));
					}

					relationName.schema = attachment->nameToMetaCharSet(tdbb,
						string(reinterpret_cast<const char*>(tpb), len));

					tpb += len;
				}

				attachment->qualifyExistingName(tdbb, relationName, {obj_relation});

				jrd_rel* relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, relationName, CacheFlag::AUTOCREATE);
				if (!relation)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_reserv_relnotfound) <<
						relationName.toQuotedString() << Arg::Str(option_name));
				}

				UCHAR lock_type = (op == isc_tpb_lock_read) ? LCK_none : LCK_SW;
				if (tpb < end)
				{
					switch (*tpb)
					{
					case isc_tpb_shared:
						++tpb;
						break;
					case isc_tpb_protected:
					case isc_tpb_exclusive:
						++tpb;
						lock_type = (lock_type == LCK_SW) ? LCK_EX : LCK_PR;
						break;
					// We'll assume table reservation doesn't make the concurrency type mandatory.
					//default:
					//    ERR_post(isc-arg-end);
					}
				}

				expand_view_lock(tdbb, transaction, relation, lock_type, option_name, lockmap, 0);
			}
			break;

		case isc_tpb_verb_time:
		case isc_tpb_commit_time:
			{
				const char* option_name = (op == isc_tpb_verb_time) ?
					"isc_tpb_verb_time" : "isc_tpb_commit_time";
				// Harmless for now even if formally invalid.
				if (tpb >= end)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_missing_len) << Arg::Str(option_name));
				}

				const USHORT len = *tpb++;

				if (tpb >= end && len > 0)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_missing_value) << Arg::Num(len) << Arg::Str(option_name));
				}

				if (end - tpb < len)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_corrupt_len) << Arg::Num(len) << Arg::Str(option_name));
				}

				tpb += len;
			}
			break;

		case isc_tpb_autocommit:
			transaction->tra_flags |= TRA_autocommit;
			break;

		case isc_tpb_restart_requests:
			transaction->tra_flags |= TRA_restart_requests;
			break;

		case isc_tpb_lock_timeout:
			{
				if (wait.isAssigned() && !wait.asBool())
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_conflicting_options) << Arg::Str("isc_tpb_lock_timeout") <<
																	  Arg::Str("isc_tpb_nowait"));
				}

				if (!lock_timeout.assignOnce(true))
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_multiple_spec) << Arg::Str("isc_tpb_lock_timeout"));
				}

				// Do we have space for the identifier length?
				if (tpb >= end)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_missing_len) << Arg::Str("isc_tpb_lock_timeout"));
				}

				const USHORT len = *tpb++;

				// Does the encoded number's length surpasses the remaining of the TPB?
				if (tpb >= end)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_missing_value) << Arg::Num(len) <<
																Arg::Str("isc_tpb_lock_timeout"));
				}

				if (end - tpb < len)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_corrupt_len) << Arg::Num(len) <<
															  Arg::Str("isc_tpb_lock_timeout"));
				}

				if (!len)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_null_len) << Arg::Str("isc_tpb_lock_timeout"));
				}

				if (len > sizeof(ULONG))
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_overflow_len) << Arg::Num(len) << Arg::Str("isc_tpb_lock_timeout"));
				}

				const SLONG value = gds__vax_integer(tpb, len);

				if (value <= 0 || value > MAX_SSHORT)
				{
					ERR_post(Arg::Gds(isc_bad_tpb_content) <<
							 Arg::Gds(isc_tpb_invalid_value) << Arg::Num(value) << Arg::Str("isc_tpb_lock_timeout"));
				}

				transaction->tra_lock_timeout = (SSHORT) value;

				tpb += len;
			}
			break;

		case isc_tpb_at_snapshot_number:
			{
				const char* option_name = "isc_tpb_at_snapshot_number";

				if (shared_snapshot)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_multiple_spec) << Arg::Str(option_name));
				}

				if (transaction->tra_flags & TRA_read_committed)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_conflicting_options) <<
							Arg::Str(option_name) << Arg::Str("isc_tpb_read_committed"));
				}

				if (transaction->tra_flags & TRA_degree3)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_conflicting_options) <<
							Arg::Str(option_name) << Arg::Str("isc_tpb_consistency"));
				}

				if (tpb >= end)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_missing_len) << Arg::Str(option_name));
				}

				const USHORT len = *tpb++;

				if (tpb >= end && len > 0)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_missing_value) << Arg::Num(len) << Arg::Str(option_name));
				}

				if (end - tpb < len || len == 0)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Gds(isc_tpb_corrupt_len) << Arg::Num(len) << Arg::Str(option_name));
				}

				shared_snapshot = true;
				transaction->tra_snapshot_number = isc_portable_integer(tpb, len);

				if (transaction->tra_snapshot_number == 0)
				{
					ERR_post(
						Arg::Gds(isc_bad_tpb_content) <<
						Arg::Str(option_name));
				}

				tpb += len;
			}
			break;

		default:
			ERR_post(Arg::Gds(isc_bad_tpb_form));
		}
	}

	if (rec_version.isAssigned() && !(transaction->tra_flags & TRA_read_committed))
	{
		const auto tpbStr = rec_version.asBool() ?
			"isc_tpb_rec_version" : "isc_tpb_no_rec_version";

		ERR_post(Arg::Gds(isc_bad_tpb_content) <<
				 Arg::Gds(isc_tpb_option_without_rc) << Arg::Str(tpbStr));
	}

	if ((transaction->tra_flags & TRA_read_committed) &&
		!(transaction->tra_flags & TRA_read_consistency) &&
		!(tdbb->tdbb_flags & TDBB_sweeper) &&
		tdbb->getDatabase()->dbb_config->getReadConsistency())
	{
		transaction->tra_flags |= TRA_read_consistency | TRA_rec_version;
	}

	if (transaction->tra_attachment->isGbak())
		transaction->tra_flags |= TRA_no_blob_check;

	// If there aren't any relation locks to seize, we're done.

	vec<Lock*>* vector = transaction->tra_relation_locks;
	if (!vector)
		return;

	// Try to seize all relation locks. If any can't be seized, release all and try again.

	for (ULONG id = 0; id < vector->count(); id++)
	{
		Lock* lock = (*vector)[id];
		if (!lock)
			continue;

		USHORT level = lock->lck_logical;

		if (level == LCK_none || LCK_lock(tdbb, lock, level, transaction->getLockWait()))
			continue;

		for (ULONG l = 0; l < id; l++)
		{
			if ( (lock = (*vector)[l]) )
			{
				level = lock->lck_logical;
				LCK_release(tdbb, lock);
				lock->lck_logical = level;
			}
		}

		id = 0;
		ERR_punt();
	}
}


static void transaction_start(thread_db* tdbb, jrd_tra* trans)
{
/**************************************
 *
 *	t r a n s a c t i o n _ s t a r t
 *
 **************************************
 *
 * Functional description
 *	Start a transaction.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	Jrd::Attachment* const attachment = tdbb->getAttachment();
	WIN window(DB_PAGE_SPACE);

	const bool sharedSnapshot =
		!(trans->tra_flags & TRA_read_committed) && trans->tra_snapshot_number;

	Lock* lock = FB_NEW_RPT(*tdbb->getDefaultPool(), 0) Lock(tdbb, sizeof(TraNumber), LCK_tra);

	// Read header page and allocate transaction number.  Since
	// the transaction inventory page was initialized to zero, it
	// transaction is automatically marked active.

	TraNumber oldest, number, active, oldest_active;

#ifdef SUPERSERVER_V2
	number = bump_transaction_id(tdbb, &window);
	oldest = dbb->dbb_oldest_transaction;
	active = MAX(dbb->dbb_oldest_active, dbb->dbb_oldest_transaction);
	oldest_active = dbb->dbb_oldest_active;

#else // SUPERSERVER_V2
	if (dbb->readOnly())
	{
		number = dbb->generateTransactionId();
		oldest = dbb->dbb_oldest_transaction;
		oldest_active = dbb->dbb_oldest_active;
	}
	else
	{
		const bool dontWrite = (dbb->dbb_flags & DBB_shared) &&
			(trans->tra_flags & TRA_readonly);

		const auto* header = bump_transaction_id(tdbb, &window, dontWrite);
		number = header->hdr_next_transaction;
		oldest = header->hdr_oldest_transaction;
		oldest_active = header->hdr_oldest_active;
	}

	// oldest (OIT) > oldest_active (OAT) if OIT was advanced by sweep
	// and no transactions was started after the sweep starts
	active = MAX(oldest_active, oldest);

#endif // SUPERSERVER_V2

	// Allocate pool and transactions block.  Since, by policy,
	// all transactions older than the oldest are either committed
	// or cleaned up, they can be all considered as committed.  To
	// make everything simpler, round down the oldest to a multiple
	// of four, which puts the transaction on a byte boundary.

	trans->tra_number = number;
	trans->tra_initial_number = number;
	trans->tra_top = number;
	trans->tra_oldest = oldest;
	trans->tra_oldest_active = active;

	trans->tra_lock = lock;
	lock->setKey(number);

	// Put the TID of the oldest active transaction (from the header page)
	// in the new transaction's lock.
	// hvlad: it is important to put transaction number for read-committed
	// transaction instead of oldest active to correctly calculate new oldest
	// active value (look at call to LCK_query_data below which will take into
	// account this new lock too)

	lock->lck_data = ((trans->tra_flags & TRA_read_committed) &&
		!(trans->tra_flags & TRA_read_consistency)) ? number : active;
	lock->lck_object = trans;

	if (!LCK_lock(tdbb, lock, LCK_write, LCK_WAIT))
	{
#ifndef SUPERSERVER_V2
		if (!dbb->readOnly())
			CCH_RELEASE(tdbb, &window);
#endif
		ERR_post(Arg::Gds(isc_lock_conflict));
	}

	// Link the transaction to the attachment block before releasing
	// header page for handling signals.

	if (!(trans->tra_flags & TRA_meta))
		trans->linkToAttachment(attachment);

	try
	{
#ifndef SUPERSERVER_V2
		if (!dbb->readOnly())
			CCH_RELEASE(tdbb, &window);
#endif

		if (dbb->readOnly())
		{
			// Set transaction flags to TRA_precommitted, TRA_readonly
			trans->tra_flags |= (TRA_readonly | TRA_precommitted);
		}

		// Next task is to find the oldest active transaction on the system.  This
		// is needed for garbage collection.  Things are made ever so slightly
		// more complicated by the fact that existing transaction may have oldest
		// actives older than they are.
		// Take into account in-limbo transactions too.

		Lock temp_lock(tdbb, sizeof(TraNumber), LCK_tra, trans);

		trans->tra_oldest_active = number;
		oldest_active = number;
		bool cleanup = !(number % TRA_ACTIVE_CLEANUP);
		int oldest_state = tra_active;

		for (; active < number; active++)
		{
			//oldest_state = TPC_cache_state(tdbb, active);
			constexpr ULONG mask = (1 << tra_active) | (1 << tra_limbo);
			active = TPC_find_states(tdbb, active, number, mask, oldest_state);
			if (!active)
			{
				active = number;
				break;
			}
			fb_assert(oldest_state == tra_active || oldest_state == tra_limbo);

			if (oldest_state == tra_active || oldest_state == tra_limbo)
			{
				temp_lock.setKey(active);
				const TraNumber data = LCK_read_data(tdbb, &temp_lock);
				if (!data)
				{
					if (cleanup)
					{
						if (TRA_wait(tdbb, trans, active, tra_no_wait) == tra_committed)
						{
							cleanup = false;
							continue;
						}
					}
				}

				oldest_active = active;
				break;
			}
		}

		// Put the TID of the oldest active transaction (just calculated)
		// in the new transaction's lock.
		// hvlad: for read-committed transaction put tra_number to prevent
		// unnecessary blocking of garbage collection by read-committed
		// transactions

		const TraNumber lck_data = ((trans->tra_flags & TRA_read_committed) &&
			!(trans->tra_flags & TRA_read_consistency)) ? number : oldest_active;

		static_assert(sizeof(lock->lck_data) == sizeof(lck_data), "Check lock data type !");
		if (lock->lck_data != (SINT64) lck_data)
			LCK_write_data(tdbb, lock, lck_data);

		// Query the minimum lock data for all active transaction locks.
		// This will be the oldest active snapshot used for regulating garbage collection.

		TraNumber data = LCK_query_data(tdbb, LCK_tra, LCK_MIN);

		if (oldest_state == tra_limbo)
		{
			// Preserve versions created by in-limbo transaction
			if (!data || data > oldest_active)
				data = oldest_active;
		}

		if (data && data < trans->tra_oldest_active)
			trans->tra_oldest_active = data;

		// A transaction started AT SNAPSHOT NUMBER shares a snapshot taken earlier by
		// another transaction. The OIT and OAT read from the header page can already be
		// past transactions that were active when that snapshot was taken and committed
		// after it, so they must not be used to consider such transactions as committed.
		//
		// The lock data of every transaction that uses the snapshot is not greater than
		// the oldest transaction that was active when the snapshot was taken. While such
		// a lock exists, the OST can't move past that transaction. Thus the TIP cache keeps
		// the commit numbers (see TipCache::updateOldestTransaction) and the garbage
		// collection keeps the record versions that the snapshot needs, even when the OIT
		// has moved further.
		//
		// The snapshot is attached at the end of this routine. If it still exists then,
		// a transaction that uses it holds its lock now (the lock is released after the
		// snapshot, see TRA_release_transaction), and the minimum lock data just queried
		// accounts for it. Put this value into our own lock, to keep protecting
		// the snapshot after its owner ends.

		fb_assert(sharedSnapshot || !trans->tra_snapshot_number);

		if (sharedSnapshot && lock->lck_data != (SINT64) trans->tra_oldest_active)
			LCK_write_data(tdbb, lock, trans->tra_oldest_active);

		// Calculate attachment-local oldest active and oldest snapshot numbers
		// looking at current attachment's transactions only. Calculated values
		// are used to determine garbage collection threshold for attachment-local
		// data such as temporary tables (GTT's).
		// A shared snapshot needs the same boundary here as in the transaction lock,
		// else the record versions of GTT that it must see can be garbage collected.

		const TraNumber att_boundary = sharedSnapshot ? trans->tra_oldest_active : number;

		trans->tra_att_oldest_active = att_boundary;
		TraNumber att_oldest_active = number;
		TraNumber att_oldest_snapshot = number;

		for (jrd_tra* tx_att = attachment->att_transactions; tx_att; tx_att = tx_att->tra_next)
		{
			att_oldest_active = MIN(att_oldest_active, tx_att->tra_number);
			att_oldest_snapshot = MIN(att_oldest_snapshot, tx_att->tra_att_oldest_active);
		}

		trans->tra_att_oldest_active = ((trans->tra_flags & TRA_read_committed) &&
			!(trans->tra_flags & TRA_read_consistency)) ? number : MIN(att_oldest_active, att_boundary);

		// A shared snapshot can need record versions below the current threshold of
		// the attachment, so the threshold is lowered for it. Record versions that
		// were garbage collected before this moment are lost for the snapshot anyway.

		if (sharedSnapshot || attachment->att_oldest_snapshot < att_oldest_snapshot)
			attachment->att_oldest_snapshot = att_oldest_snapshot;

		// Finally, scan transactions looking for the oldest interesting transaction -- the oldest
		// non-commited transaction.  This will not be updated immediately, but saved until the
		// next update access to the header page

		oldest_state = tra_committed;

		for (oldest = trans->tra_oldest; oldest < number; oldest++)
		{
			//oldest_state = TPC_cache_state(tdbb, oldest);
			constexpr ULONG mask = ~((1 << tra_committed) | (1 << tra_precommitted));
			oldest = TPC_find_states(tdbb, trans->tra_oldest, number, mask, oldest_state);
			if (!oldest)
			{
				oldest = number;
				break;
			}
			fb_assert(oldest_state != tra_committed && oldest_state != tra_precommitted);

			if (oldest_state != tra_committed && oldest_state != tra_precommitted)
				break;
		}

		if (oldest > number && dbb->dbb_flags & DBB_read_only)
			oldest = number;

		if (--oldest > dbb->dbb_oldest_transaction)
			dbb->dbb_oldest_transaction = oldest;

		// Transactions below the shared snapshot boundary are committed in that snapshot.
		// Transactions above it must be checked against the snapshot commit number.

		if (sharedSnapshot && trans->tra_oldest_active < trans->tra_oldest)
			trans->tra_oldest = trans->tra_oldest_active;

		if (oldest_active > dbb->dbb_oldest_active)
			dbb->dbb_oldest_active = oldest_active;

		if (trans->tra_oldest_active > dbb->dbb_oldest_snapshot)
		{
			dbb->dbb_oldest_snapshot = trans->tra_oldest_active;

			if (!(dbb->dbb_flags & DBB_gc_active) && (dbb->dbb_flags & DBB_gc_background))
			{
				dbb->dbb_flags |= DBB_gc_pending;
				dbb->dbb_gc_sem.release();
			}
		}

		// Release TPC shared memory if counters moved sufficently forward
		dbb->dbb_tip_cache->updateOldestTransaction(tdbb,
			dbb->dbb_oldest_transaction, dbb->dbb_oldest_snapshot);

		// Plumb remove really old objects from metadata cache
		dbb->dbb_mdc->checkCleanup(tdbb, oldest);

		// Also remove really old temporary pages of dropped relations
		dbb->deleteTempPages(tdbb, trans->tra_oldest_active);

		// If the transaction block is getting out of hand, force a sweep

		if (dbb->dbb_sweep_interval &&
			(trans->tra_oldest_active > oldest) &&
			(trans->tra_oldest_active - oldest > dbb->dbb_sweep_interval) &&
			oldest_state != tra_limbo)
		{
			start_sweeper(tdbb);
		}

		// Start a 'transaction-level' savepoint, unless this is the
		// system transaction, or unless the transactions doesn't want
		// a savepoint to be started.  This savepoint will be used to
		// undo the transaction if it rolls back.

		if (!(trans->tra_flags & TRA_system) && !(trans->tra_flags & TRA_no_auto_undo))
			trans->startSavepoint(true);

		// If the transaction is read-only and read committed, it can be
		// precommitted because it can't modify any records.
		// 2014-08-26 NS XXX: with latest changes in TIP cache semantics and read
		// consistency changes precommitted transactions offer almost no benefit, but
		// complicate implementation considerably. It might make sense to remove
		// precommitted transactions logic completely.

		if ((trans->tra_flags & TRA_readonly) && (trans->tra_flags & TRA_read_committed))
		{
			TRA_set_state(tdbb, trans, trans->tra_number, tra_committed);
			if (!(trans->tra_flags & TRA_read_consistency))
				LCK_write_data(tdbb, lock, 0); // Fully disinhibit GC for this transaction
			trans->tra_flags |= TRA_precommitted;
		}

		// Next, take a snapshot of all transactions between the oldest interesting
		// transaction and the current.  Don't bother to get a snapshot for
		// read-committed transactions; they use the snapshot off the dbb block
		// since they need to know what is currently committed.

		if (!(trans->tra_flags & TRA_read_committed))
		{
			trans->tra_snapshot_handle = dbb->dbb_tip_cache->beginSnapshot(
				tdbb, attachment->att_attachment_id, trans->tra_snapshot_number);
		}

		if (dbb->isReplicating(tdbb))
			trans->tra_flags |= TRA_replicating;

		// if the user asked us to restart all requests in this attachment,
		// do so now using the new transaction

		if (trans->tra_flags & TRA_restart_requests)
			restart_requests(tdbb, trans);
	}
	catch (const Firebird::Exception&)
	{
		LCK_release(tdbb, lock);
		trans->tra_lock = nullptr;
		trans->unlinkFromAttachment();
		throw;
 	}
}


jrd_tra::~jrd_tra()
{
	while (tra_undo_records.hasData())
		delete tra_undo_records.pop();

	delete tra_undo_space;
	delete tra_user_management;
	delete tra_timezone_snapshot;
	delete tra_mapping_list;
	delete tra_dbcreators_list;
	delete tra_gen_ids;

	if (!tra_outer)
		delete tra_blob_space;
	else
		fb_assert(!tra_arrays);

	DFW_delete_deferred(this, -1);

	if (tra_flags & TRA_own_interface)
	{
		tra_interface->setHandle(NULL);
		tra_interface->release();
	}

	if (tra_autonomous_pool)
		MemoryPool::deletePool(tra_autonomous_pool);

	delete tra_sec_db_context;
}


JTransaction* jrd_tra::getInterface(bool create)
{
	if (!tra_interface && create)
	{
		tra_flags |= TRA_own_interface;
		tra_interface = FB_NEW JTransaction(this, tra_attachment->getStable());
		tra_interface->addRef();
	}

	return tra_interface;
}


void jrd_tra::setInterface(JTransaction* jt) noexcept
{
	fb_assert(tra_interface == NULL || tra_interface == jt);
	tra_interface = jt;
}


TimeZoneSnapshot* jrd_tra::getTimeZoneSnapshot(thread_db* tdbb)
{
	if (!tra_timezone_snapshot)
		tra_timezone_snapshot = FB_NEW_POOL(*tra_pool) TimeZoneSnapshot(tdbb, *tra_pool);

	return tra_timezone_snapshot;
}


UserManagement* jrd_tra::getUserManagement()
{
	if (!tra_user_management)
		tra_user_management = FB_NEW_POOL(*tra_pool) UserManagement(this);

	return tra_user_management;
}


MappingList* jrd_tra::getMappingList()
{
	if (!tra_mapping_list)
		tra_mapping_list = FB_NEW_POOL(*tra_pool) MappingList(this);

	return tra_mapping_list;
}

DbCreatorsList* jrd_tra::getDbCreatorsList()
{
	if (!tra_dbcreators_list)
		tra_dbcreators_list = FB_NEW_POOL(*tra_pool) DbCreatorsList(this);

	return tra_dbcreators_list;
}


jrd_tra* jrd_tra::getOuter() noexcept
{
	jrd_tra* tra = this;

	while (tra->tra_outer)
		tra = tra->tra_outer;

	return tra;
}


MemoryPool* jrd_tra::getAutonomousPool()
{
	if (!tra_autonomous_pool)
	{
		MemoryPool* pool = tra_pool;
		jrd_tra* outer = tra_outer;
		while (outer)
		{
			pool = outer->tra_pool;
			outer = outer->tra_outer;
		}
		tra_autonomous_pool = MemoryPool::createPool(pool, tra_memory_stats);
		tra_autonomous_cnt = 0;
	}

	return tra_autonomous_pool;
}

Record* jrd_tra::findNextUndo(VerbAction* stopAction, jrd_rel* relation, SINT64 number)
/**************************************
 *
 *	f i n d N e x t U n d o
 *
 **************************************
 *
 * Functional description
 *	For given record find next undo data in stack of savepoint (if any).
 *
 **************************************/
{
	UndoItem* result = NULL;
	const auto tempInstanceId = (relation->getPermanent()->rel_flags & REL_temp_frame) ?
		stopAction->vct_temp_instance_id : 0;

	for (Savepoint::Iterator iter(tra_save_point); *iter; ++iter)
	{
		VerbAction* const action = (*iter)->getAction(relation, tempInstanceId);

		if (action == stopAction)
			return result ? result->setupRecord(this) : NULL;

		if (action && action->vct_undo && action->vct_undo->locate(number))
			result = &(action->vct_undo->current());
	}

	fb_assert(false);	// verb_action disappeared from savepoint stack
	return NULL;
}

void jrd_tra::listStayingUndo(thread_db* tdbb, jrd_rel* relation, SINT64 number, RecordStack &staying)
/**************************************
 *
 *	l i s t S t a y i n g U n d o
 *
 **************************************
 *
 * Functional description
 *	For given record find undo data in stack of savepoint (if any) and push it into list.
 *  Except one from given verb action.
 *
 **************************************/
{
	const auto tempInstanceId = relation->getTempInstanceId(tdbb);

	for (Savepoint::Iterator iter(tra_save_point); *iter; ++iter)
	{
		VerbAction* const action = (*iter)->getAction(relation, tempInstanceId);

		if (action && action->vct_undo && action->vct_undo->locate(number))
			staying.push(action->vct_undo->current().setupRecord(this));
	}
}

void jrd_tra::releaseAutonomousPool(MemoryPool* toRelease)
{
	fb_assert(tra_autonomous_pool == toRelease);
	if (++tra_autonomous_cnt > TRA_AUTONOMOUS_PER_POOL)
	{
		MemoryPool::deletePool(tra_autonomous_pool);
		tra_autonomous_pool = NULL;
	}
}

Savepoint* jrd_tra::startSavepoint(bool root)
/**************************************
 *
 *	 s t a r t S a v e p o i n t
 *
 **************************************
 *
 * Functional description
 *	Start a new savepoint. Reuse some priorly allocated one, if exists.
 *
 **************************************/
{
	Savepoint* savepoint = tra_save_free;

	if (savepoint)
		tra_save_free = savepoint->getNext();
	else
		savepoint = FB_NEW_POOL(*tra_pool) Savepoint(this);

	const SavNumber number = ++tra_save_point_number;
	savepoint->init(number, root, tra_save_point);
	tra_save_point = savepoint;

	return savepoint;
}

void jrd_tra::rollbackSavepoint(thread_db* tdbb, bool preserveLocks)
/**************************************
 *
 *	 r o l l b a c k S a v e p o i n t
 *
 **************************************
 *
 * Functional description
 *	Rollback last savepoint and free it.
 *
 **************************************/
{
	if (tra_save_point && !(tra_flags & TRA_system))
	{
		REPL_save_cleanup(tdbb, this, tra_save_point, true);

		if (tra_flags & TRA_ex_restart)
			preserveLocks = true;

		Jrd::ContextPoolHolder context(tdbb, tra_pool);
		tra_save_point = tra_save_point->rollback(tdbb, NULL, preserveLocks);
	}
}

void jrd_tra::rollbackToSavepoint(thread_db* tdbb, SavNumber number)
/**************************************
 *
 *	 r o l l b a c k T o S a v e p o i n t
 *
 **************************************
 *
 * Functional description
 *	Rollback savepoints up to one with given number.
 *  There may be cases when savepoint with given number does not exist.
 *  Rollback all savepoints with bigger numbers then, but not more.
 *  These cases most likely is a bug in logic somewhere, so assert is here.
 *
 **************************************/
{
	Jrd::ContextPoolHolder context(tdbb, tra_pool);

	// Merge all savepoints (except the given one) into a single one
	while (tra_save_point && tra_save_point->getNumber() > number &&
		tra_save_point->getNext() && tra_save_point->getNext()->getNumber() >= number)
	{
		REPL_save_cleanup(tdbb, this, tra_save_point, true);
		tra_save_point = tra_save_point->rollforward(tdbb);
	}

	// Check that savepoint with the given number really exists
	fb_assert(tra_save_point && tra_save_point->getNumber() == number);

	if (tra_save_point && tra_save_point->getNumber() >= number) // second line of defence
	// under no circumstances a savepoint with smaller number should be rolled back
	{
		// Undo the savepoint
		rollbackSavepoint(tdbb);
	}
}


void jrd_tra::discardTempFrameActions(const jrd_rel* relation, FB_UINT64 tempInstanceId)
{
	fb_assert(relation);
	fb_assert(relation->getPermanent()->rel_flags & REL_temp_frame);
	fb_assert(tempInstanceId);

	for (auto transaction = this; transaction; transaction = transaction->tra_outer)
	{
		for (Savepoint::Iterator iter(transaction->tra_save_point); *iter; ++iter)
			(*iter)->discardTempFrameActions(relation, tempInstanceId);
	}
}


void jrd_tra::releaseSavepoint(thread_db* tdbb)
/**************************************
 *
 *	 r e l e a s e S a v e p o i n t
 *
 **************************************
 *
 * Functional description
 *	Apply last savepoint and free it.
 *
 **************************************/
{
	if (tra_save_point && !(tra_flags & TRA_system))
	{
		REPL_save_cleanup(tdbb, this, tra_save_point, false);

		Jrd::ContextPoolHolder context(tdbb, tra_pool);
		tra_save_point = tra_save_point->rollforward(tdbb);
	}
}

void jrd_tra::checkBlob(thread_db* tdbb, const bid* blob_id, jrd_fld* fld, bool punt)
{
	const USHORT rel_id = blob_id->bid_internal.bid_relation_id;

	if (rel_id == 0 ||
		(tra_flags & TRA_no_blob_check) ||
		tra_attachment->locksmith(tdbb, SELECT_ANY_OBJECT_IN_DATABASE))
	{
		return;
	}

	if (!tra_blobs->locate(blob_id->bid_temp_id()) &&
		!tra_fetched_blobs.locate(*blob_id))
	{
		auto* blobRelation = MetadataCache::getPerm<Cached::Relation>(tdbb, rel_id, CacheFlag::AUTOCREATE);
		if (blobRelation)
		{
			auto security_name = (fld && fld->fld_security_name.hasData()) ?
				fld->fld_security_name : blobRelation->getSecurityName().object;
			fb_assert(security_name.hasData());

			SecurityClass* s_class = SCL_get_class(tdbb, security_name);
			if (!s_class)
				return;

			switch (s_class->scl_blb_access)
			{
			case SecurityClass::BA_UNKNOWN:
				// Relation (or field) has not been checked for access rights
				try
				{
					ThreadStatusGuard status_vector(tdbb);

					SCL_check_schema(tdbb, blobRelation->getName().schema, SCL_usage);

					if (fld)
					{
						SCL_check_access(tdbb, s_class, 0, {}, SCL_select, obj_column,
							false, blobRelation->getName(), fld->fld_name);
					}
					else
					{
						SCL_check_access(tdbb, s_class, 0, {}, SCL_select, obj_relations,
							false, blobRelation->getName());
					}

					s_class->scl_blb_access = SecurityClass::BA_SUCCESS;
				}
				catch (const Exception& ex)
				{
					StaticStatusVector status;
					ex.stuffException(status);
					if (status[1] != isc_no_priv)
						throw;

					// We don't have access to this relation
					s_class->scl_blb_access = SecurityClass::BA_FAILURE;

					if (punt)
						throw;

					// but someone else has (SP, view)
					// store Blob ID as allowed in this transaction
					tra_fetched_blobs.add(*blob_id);
				}
				break;

			case SecurityClass::BA_FAILURE:
				// Relation has been checked earlier and check was failed
				if (punt)
				{
					ERR_post(Arg::Gds(isc_no_priv) << Arg::Str("SELECT") <<
						(fld ? Arg::Str("COLUMN") : Arg::Str("TABLE")) <<
						(Arg::Str(fld ?
							fld->fld_name.toQuotedString().c_str() :
							blobRelation->getName().toQuotedString().c_str())));
				}
				else
					tra_fetched_blobs.add(*blob_id);
				break;

			case SecurityClass::BA_SUCCESS:
				// do nothing
				break;

			default:
				fb_assert(false);
			}
		}
		else if (punt)
		{
			fatal_exception::raiseFmt("Invalid blob ID %x:%x",
				blob_id->bid_quad.bid_quad_high, blob_id->bid_quad.bid_quad_low);
		}
	}
}

BulkInsert* jrd_tra::getBulkInsert(thread_db* tdbb, jrd_rel* relation, bool create)
{
	if (tra_bulkInsert)
	{
		if (tra_bulkInsert->getRelation() == relation)
			return tra_bulkInsert;

		// only one bulk insert at a time supported	currently
		return nullptr;
	}
	else if (create)
	{
		tra_bulkInsert = FB_NEW_POOL(*tra_pool) BulkInsert(*tra_pool, tdbb, relation);
	}

	return tra_bulkInsert;
}

void jrd_tra::finiBulkInsert(thread_db* tdbb, bool /*commit*/)
{
	if (tra_bulkInsert)
	{
		// Currently, there is no way to explicitly undo bulk insert actions, while it
		// might be implemented later if needed. Thus "commit" arg is not used for now.

		tra_bulkInsert->flush(tdbb);

		delete tra_bulkInsert;
		tra_bulkInsert = nullptr;
	}
}

void jrd_tra::finiBulkInsert(thread_db* tdbb, Request* request)
{
	if (tra_bulkInsert && tra_bulkInsert->getRequest() == request)
		finiBulkInsert(tdbb, true);
}


/// class TraceSweepEvent

TraceSweepEvent::TraceSweepEvent(thread_db* tdbb)
{
	m_tdbb = tdbb;

	WIN window(HEADER_PAGE_NUMBER);
	const Ods::header_page* header = (Ods::header_page*) CCH_FETCH(m_tdbb, &window, LCK_read, pag_header);

	m_sweep_info.update(header);
	CCH_RELEASE(m_tdbb, &window);

	Attachment* att = m_tdbb->getAttachment();

	gds__log("Sweep is started by %s\n"
		"\tDatabase \"%s\" \n"
		"\tOIT %" SQUADFORMAT", OAT %" SQUADFORMAT", OST %" SQUADFORMAT", Next %" SQUADFORMAT,
		att->getUserName("<Unknown user>").c_str(),
		att->att_filename.c_str(),
		m_sweep_info.getOIT(),
		m_sweep_info.getOAT(),
		m_sweep_info.getOST(),
		m_sweep_info.getNext());

	TraceManager* trace_mgr = att->att_trace_manager;

	m_start_clock = fb_utils::query_performance_counter();
	m_need_trace = trace_mgr->needs(ITraceFactory::TRACE_EVENT_SWEEP);

	if (!m_need_trace)
		return;

	TraceConnectionImpl conn(att);
	trace_mgr->event_sweep(&conn, &m_sweep_info, ITracePlugin::SWEEP_STATE_STARTED);
}


TraceSweepEvent::~TraceSweepEvent()
{
	m_tdbb->setRequest(NULL);
	report(ITracePlugin::SWEEP_STATE_FAILED);
}


void TraceSweepEvent::beginSweepRelation(const RelationPermanent* relation)
{
	if (!m_need_trace)
		return;

	if (relation && relation->getName().isEmpty())
	{
		// don't accumulate per-relation stats for metadata query below
		MetadataCache::getVersioned<Cached::Relation>(m_tdbb, relation->getId(), CacheFlag::AUTOCREATE);
	}

	m_relation_clock = fb_utils::query_performance_counter();
	m_base_stats.assign(m_tdbb->getTransaction()->tra_stats);
}


void TraceSweepEvent::endSweepRelation()
{
	if (!m_need_trace)
		return;

	Attachment* att = m_tdbb->getAttachment();
	jrd_tra* tran = m_tdbb->getTransaction();

	// don't report empty relation
	if (m_base_stats[RecordStatType::SEQ_READS] == tran->tra_stats[RecordStatType::SEQ_READS] &&
		m_base_stats[RecordStatType::BACKOUTS] == tran->tra_stats[RecordStatType::BACKOUTS] &&
		m_base_stats[RecordStatType::PURGES] == tran->tra_stats[RecordStatType::PURGES] &&
		m_base_stats[RecordStatType::EXPUNGES] == tran->tra_stats[RecordStatType::EXPUNGES] )
	{
		return;
	}

	TraceRuntimeStats stats(att, &m_base_stats, &tran->tra_stats,
		fb_utils::query_performance_counter() - m_relation_clock,
		0);

	m_sweep_info.setStats(&stats);

	TraceConnectionImpl conn(att);
	TraceManager* trace_mgr = att->att_trace_manager;
	trace_mgr->event_sweep(&conn, &m_sweep_info, ITracePlugin::SWEEP_STATE_PROGRESS);
}


void TraceSweepEvent::report(ntrace_process_state_t state)
{
	Attachment* att = m_tdbb->getAttachment();

	const SINT64 finiTime = fb_utils::query_performance_counter() - m_start_clock;

	if (state == ITracePlugin::SWEEP_STATE_FINISHED)
	{
		const SINT64 timeMs = finiTime * 1000 / fb_utils::query_performance_frequency();

		gds__log("Sweep is finished\n"
			"\tDatabase \"%s\" \n"
			"\t%i workers, time %" SLONGFORMAT ".%03d sec \n"
			"\tOIT %" SQUADFORMAT", OAT %" SQUADFORMAT", OST %" SQUADFORMAT", Next %" SQUADFORMAT,
			att->att_filename.c_str(),
			att->att_parallel_workers,
			(int) timeMs / 1000, (unsigned int) timeMs % 1000,
			m_sweep_info.getOIT(),
			m_sweep_info.getOAT(),
			m_sweep_info.getOST(),
			m_sweep_info.getNext());
	}

	if (!m_need_trace)
		return;

	TraceManager* trace_mgr = att->att_trace_manager;

	TraceConnectionImpl conn(att);

	// we need to compare stats against zero base
	if (state != ITracePlugin::SWEEP_STATE_PROGRESS)
		m_base_stats.reset();

	TraceRuntimeStats stats(att, &m_base_stats, &att->att_stats, finiTime, 0);

	m_sweep_info.setStats(&stats);
	trace_mgr->event_sweep(&conn, &m_sweep_info, state);

	if (state == ITracePlugin::SWEEP_STATE_FAILED || state == ITracePlugin::SWEEP_STATE_FINISHED)
		m_need_trace = false;
}

SecDbContext::SecDbContext(MemoryPool& p, IAttachment* a, ITransaction* t) noexcept
	: att(a), tra(t), savePoint(p)
{ }

SecDbContext::~SecDbContext()
{
	LocalStatus ls;
	CheckStatusWrapper st(&ls);
	if (tra)
	{
		tra->rollback(&st);
		tra = NULL;
	}
	if (att)
	{
		att->detach(&st);
		att = NULL;
	}
}

SecDbContext* jrd_tra::getSecDbContext() noexcept
{
	return tra_sec_db_context;
}

SecDbContext* jrd_tra::setSecDbContext(IAttachment* att, ITransaction* tra)
{
	fb_assert(!tra_sec_db_context);

	tra_sec_db_context = FB_NEW_POOL(*getDefaultMemoryPool()) SecDbContext(getPool(), att, tra);
	return tra_sec_db_context;
}

void jrd_tra::eraseSecDbContext() noexcept
{
	delete tra_sec_db_context;
	tra_sec_db_context = NULL;
}

void jrd_tra::storeUpdate(ElementBase* obj, bool forceRecompile)
{
	if (!accumulatedDeps)
	{
		accumulatedDeps = FB_NEW_POOL(getPool()) Deps(getPool());
		DFW_post_work(this, dfw_update_dependencies, nullptr, nullptr, 0u);
	}

	bool* recompile = accumulatedDeps->get(obj);
	if (recompile)
		*recompile = forceRecompile || *recompile;
	else
	{
		recompile = accumulatedDeps->put(obj);
		*recompile = forceRecompile;
	}
}

void jrd_tra::storeCommit(ElementBase* obj)
{
	if (!updateCommits)
		updateCommits = FB_NEW_POOL(getPool()) UpdateCommits(getPool());

	updateCommits->push(obj);
}

bool jrd_tra::processUpdates(thread_db* tdbb)
{
	if (!(accumulatedDeps || processingDeps))
		return false;

	MdcVersion startingVersion;
	{
		VersionIncr incr(tdbb);
		startingVersion = incr.getVersion();
	}

	while (accumulatedDeps || processingDeps)
	{
		// switch deps
		if (!processingDeps)
			processingDeps = accumulatedDeps.release();

		// process updates
		for(auto iter : *processingDeps)
		{
			auto* elem = iter.first;
			bool use = iter.second;

			// may be this element was already processed in this update?
			if (elem->getVersion(tdbb) >= startingVersion)
				continue;

			if (!use)
			{
				// now ask cache element to create all possible requests
				try
				{
					elem->makeRequests(tdbb);
				}

				// handle specific for outdated element error
				catch (const status_exception& ex)
				{
					if (ex.value()[1] != isc_old_format)
						throw;
					tdbb->tdbb_status_vector->init();
					use = true;
				}
			}

			if (use)
			{
				// get all existing currently dependencies
				elem->fillDeps(tdbb, false);

				// make new version and compile it
				elem->makeVersion(tdbb);

				storeCommit(elem);
			}
		}

		// This portion of update is ready
		delete processingDeps.release();
	}

	return true;
}

void jrd_tra::processCommits(thread_db* tdbb)
{
	if (!updateCommits)
		return;

	unsigned pos = 0;
	try
	{
		for (pos = 0; pos < updateCommits->getCount(); pos++)
			updateCommits->getElement(pos)->commit(tdbb);
	}
	catch(const Exception&)
	{
		// We do not expect exceptions in metacache commits - but
		// already committed elements should better go away
		if (pos > 0)
			updateCommits->removeRange(0, pos);

		throw;
	}
}

void SecDbContext::setSavePoint()
{
	fb_assert(savePoint.isEmpty());
	FbLocalStatus status;

	savePoint.printf("ExecInSecurityDb%d", savePointNumber++);
	att->execute(&status, tra, 0, ("SAVEPOINT " + savePoint).c_str(), SQL_DIALECT_V6, NULL, NULL, NULL, NULL);
	check(&status);
}

void SecDbContext::releaseSavePoint()
{
	if (savePoint.hasData())
	{
		FbLocalStatus status;
		att->execute(&status, tra, 0, ("RELEASE SAVEPOINT " + savePoint).c_str(),
			SQL_DIALECT_V6, NULL, NULL, NULL, NULL);
		check(&status);
		rollbackSavePoint();
	}
}

void SecDbContext::rollbackSavePoint() noexcept
{
	if (savePoint.hasData())
	{
		FbLocalStatus status;
		att->execute(&status, tra, 0, ("ROLLBACK TO SAVEPOINT " + savePoint).c_str(),
			SQL_DIALECT_V6, NULL, NULL, NULL, NULL);
		savePoint.erase();
	}
}
