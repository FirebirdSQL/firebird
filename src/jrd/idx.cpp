/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		idx.cpp
 *	DESCRIPTION:	Index manager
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
 * 2003.03.04 Dmitry Yemanov: Added support for NULLs in unique indices.
 *							  Done in two stages:
 *								1. Restored old behaviour of having only _one_
 *								   NULL key allowed (i.e. two NULLs are considered
 *								   duplicates). idx_e_nullunique error was removed.
 *								2. Changed algorithms in IDX_create_index() and
 *								   check_duplicates() to ignore NULL key duplicates.
 */

#include "firebird.h"
#include <string.h>
#include "../jrd/jrd.h"
#include "../jrd/val.h"
#include "../jrd/intl.h"
#include "../jrd/req.h"
#include "../jrd/Statement.h"
#include "../jrd/ods.h"
#include "../jrd/btr.h"
#include "../jrd/sort.h"
#include "../jrd/lls.h"
#include "../jrd/tra.h"
#include "iberror.h"
#include "../jrd/sbm.h"
#include "../jrd/exe.h"
#include "../jrd/scl.h"
#include "../jrd/lck.h"
#include "../jrd/cch.h"
#include "../common/gdsassert.h"
#include "../jrd/btr_proto.h"
#include "../jrd/cch_proto.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/dfw_proto.h"
#include "../jrd/dpm_proto.h"
#include "../jrd/err_proto.h"
#include "../jrd/evl_proto.h"
#include "../yvalve/gds_proto.h"
#include "../jrd/idx_proto.h"
#include "../jrd/intl_proto.h"
#include "../jrd/jrd_proto.h"
#include "../jrd/met_proto.h"
#include "../jrd/met.h"
#include "../jrd/mov_proto.h"
#include "../jrd/ProtectRelations.h"
#include "../jrd/vio_proto.h"
#include "../jrd/tpc_proto.h"
#include "../jrd/tra_proto.h"
#include "../jrd/Collation.h"
#include "../jrd/pag_proto.h"
#include "../common/Task.h"
#include "../jrd/WorkerAttachment.h"

using namespace Jrd;
using namespace Ods;
using namespace Firebird;

static idx_e check_duplicates(thread_db*, Record*, index_desc*, index_insertion*, jrd_rel*);
static idx_e check_foreign_key(thread_db*, Record*, jrd_rel*, jrd_tra*, index_desc*, IndexErrorContext&);
static idx_e check_partner_index(thread_db*, jrd_rel*, Record*, jrd_tra*, index_desc*, jrd_rel*, USHORT);
static bool cmpRecordKeys(thread_db*, Record*, jrd_rel*, index_desc*, Record*, jrd_rel*, index_desc*);
static bool duplicate_key(const UCHAR*, const UCHAR*, void*);
static idx_e insert_key(thread_db*, jrd_rel*, Record*, jrd_tra*, WIN *, index_insertion*, IndexErrorContext&);


bool IDX_check_master_types(thread_db* tdbb, index_desc& idx, jrd_rel* partner_relation, int& bad_segment)
{
/**********************************************
 *
 *	I D X _ c h e c k _ m a s t e r _ t y p e s
 *
 **********************************************
 *
 * Functional description
 *	Check if both indices of foreign key constraint
 *	has compatible data types in appropriate segments.
 *	Called when detail index is created after idx_itype
 *	was assigned
 *
 **********************************************/

	SET_TDBB(tdbb);

	index_desc partner_idx;

	// get the index root page for the partner relation
	const auto rootPage = partner_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		BUGCHECK(175);			// msg 175 partner index description not found

	WIN window(rootPage.value());
	const auto root = BTR_fetch_root(FB_FUNCTION, tdbb, &window);

	// get the description of the partner index
	const bool ok = BTR_description(tdbb, partner_relation->getPermanent(), root, &partner_idx, idx.idx_primary_index);
	CCH_RELEASE(tdbb, &window);

	if (!ok)
		BUGCHECK(175);			// msg 175 partner index description not found

	// make sure partner index have the same segment count as our
	fb_assert(idx.idx_count == partner_idx.idx_count);

	for (int i = 0; i < idx.idx_count; i++)
	{
		if (idx.idx_rpt[i].idx_itype != partner_idx.idx_rpt[i].idx_itype)
		{
			bad_segment = i;
			return false;
		}
	}

	return true;
}


namespace Jrd {

// class IndexKeySet serves two purposes:
// - collect a set of distinct keys
// - avoid excess memory allocation for keys data

class IndexKeySet
{
public:
	IndexKeySet(MemoryPool& pool) :
		m_buffer(pool),
		m_keys(pool)
	{
	}

	struct key
	{
		key() {}

		explicit key(const temporary_key* temp) :
			m_data(temp->key_data),
			m_length(temp->key_length),
			m_flags(temp->key_flags),
			m_nulls(temp->key_nulls)
		{
		}

		const UCHAR* m_data = nullptr;
		USHORT m_length = 0;
		USHORT m_flags = 0;
		USHORT m_nulls = 0;		// nulls bitmap, see temporary_key

		bool operator >(const key& other) const
		{
			const auto len = MIN(m_length, other.m_length);
			const auto cmp = memcmp(m_data, other.m_data, len);
			if (cmp > 0)
				return true;
			if (cmp < 0)
				return false;
			return m_length > other.m_length;
		}

		void copyTo(temporary_key* temp) const
		{
			temp->key_length = m_length;
			temp->key_flags = m_flags;
			temp->key_nulls = m_nulls;
			memcpy(temp->key_data, m_data, m_length);
		}
	};

	// Returns true if key were not present in the set and was added
	bool put(temporary_key* temp, key** pKey = nullptr)
	{
		FB_SIZE_T pos;
		key tmpKey(temp);

		const bool found = m_keys.find(tmpKey, pos);
		if (!found)
		{
			const UCHAR* const buff = m_buffer.begin();
			const UCHAR* p = m_buffer.end();

			m_buffer.append(tmpKey.m_data, tmpKey.m_length);
			tmpKey.m_data = p;
			m_keys.insert(pos, tmpKey);

			// if buffer was reallocated, recalculate pointers in keys
			if (buff != m_buffer.begin())
			{
				for (auto& k : m_keys)
				{
					const auto offset = k.m_data - buff;
					k.m_data = m_buffer.begin() + offset;
				}
			}
		}

		if (pKey)
			*pKey = &m_keys[pos];

		return !found;
	}

	// Returns true if key was present in the set and was removed
	bool remove(const temporary_key* temp)
	{
		FB_SIZE_T pos;
		key tmpKey(temp);

		if (m_keys.find(tmpKey, pos))
		{
			// m_data is not changed here to avoid recalculating pointers in remaining keys.
			// It could be implemented later if needed.

			m_keys.remove(pos);
			return true;
		}

		return false;
	}

	key* find(const key* other)
	{
		FB_SIZE_T pos;

		if (m_keys.find(*other, pos))
			return &m_keys[pos];

		return nullptr;
	}

	key* find(const temporary_key* temp)
	{
		key tmpKey(temp);
		return find(&tmpKey);
	}

	const key* begin() const
	{
		return m_keys.isEmpty() ? nullptr : m_keys.begin();
	}

	const key* end() const
	{
		return m_keys.isEmpty() ? nullptr : m_keys.end();
	}

	FB_SIZE_T count() const
	{
		return m_keys.getCount();
	}

	void clear()
	{
		m_buffer.clear();
		m_keys.clear();
	}

private:
	HalfStaticArray<UCHAR, 1024> m_buffer;
	SortedArray<key, InlineStorage<key, 8>> m_keys;
};


// class IdxCreationHelper contains code and data used to create index concurrently.

class IdxCreationHelper
{
public:
	IdxCreationHelper(thread_db* tdbb, IndexCreation& creation) :
		m_tdbb(tdbb),
		m_creation(creation),
		m_gcLock(tdbb, m_creation.relation->getPermanent()),
		m_protectRelations(tdbb, m_creation.transaction)
	{
		m_creation.helper = this;
	}

	~IdxCreationHelper()
	{
		if (m_creation.isConcurrently())
		{
			unlockWrites();

			if (m_snapNumber)
				releaseSnapshot();

			if (m_tempRoot.getPageNum() && !(m_creation.index->idx_flags & irt_complementary))
				BTR_delete_tree(m_tdbb, m_creation.relation->getId(), m_creation.index->idx_id, m_tempRoot);
		}
		m_creation.helper = nullptr;
	}

private:
	thread_db* const m_tdbb;
	IndexCreation& m_creation;
	GCLock::Exclusive m_gcLock;
	ProtectRelations m_protectRelations;
	SnapshotHandle m_snapHandle = 0;
	CommitNumber m_snapNumber = 0;
	PageNumber m_tempRoot;
	bool m_locked = false;

public:
	void beginPrepare()
	{
		const auto transaction = m_creation.transaction;

		m_protectRelations.addRelation(m_creation.relation->getPermanent());

		lockWrites(transaction->getLockWait());

		const auto dbb = m_tdbb->getDatabase();
		const auto attachment = transaction->tra_attachment;

		m_snapHandle = dbb->dbb_tip_cache->beginSnapshot(m_tdbb, attachment->att_attachment_id, m_snapNumber);
	}

	void endPrepare()
	{
		fb_assert(m_tempRoot.getPageNum() == 0);
		fb_assert(m_creation.index->idx_root != 0);

		// A this point slot on IRT is marked with irt_complementary and irt_root points to the temp index.
		// Save the root page of the complementary b-tree.

		const auto relPages = m_creation.relation->getPages(m_tdbb);
		m_tempRoot = relPages->toPageNumber(m_creation.index->idx_root);

		// Set index id at RDB$INDICES.RDB$INDEX_ID

		SelectivityList dummy(*m_tdbb->getDefaultPool());
		dummy.grow(m_creation.index->idx_count);
		DFW_update_index(m_creation.index_name, m_creation.index->idx_id, dummy, m_creation.transaction);

		unlockWrites();
	}

	void releaseSnapshot()
	{
		fb_assert(m_snapNumber);

		Database* dbb = m_tdbb->getDatabase();

		dbb->dbb_tip_cache->endSnapshot(m_tdbb, m_snapHandle,
			m_creation.transaction->tra_attachment->att_attachment_id);
		m_snapNumber = 0;
	}

	void mergeAndCleanup()
	{
		// A this point slot on IRT is marked with irt_complementary and irt_root points to the new index.
		// Temp index root page was saved at m_tempRoot by endPrepare() earlier.
		// Now merge temp index into new index.

		BTR_merge_index(m_tdbb, m_creation, m_tempRoot);

		unlockWrites();		// see lockWrites in fast_load()

		// mark new index as ready for use
		const auto relPages = m_creation.relation->getPages(m_tdbb);
		const auto rootPage = relPages->getIndexRootPage();
		fb_assert(rootPage);

		WIN window(rootPage.value());
		index_root_page* const root = BTR_fetch_root_for_update(FB_FUNCTION, m_tdbb, &window);
		index_root_page::irt_repeat* const irt_desc = root->irt_rpt + m_creation.index->idx_id;

		CCH_MARK(m_tdbb, &window);

		irt_desc->setConcurrentlyComplete(m_creation.transaction->tra_number);

		CCH_RELEASE(m_tdbb, &window);

		// release temp index
		BTR_delete_tree(m_tdbb, m_creation.relation->getId(), m_creation.index->idx_id, m_tempRoot);
		m_tempRoot.clear();
	}

	void lockWrites(SSHORT wait)
	{
		fb_assert(!m_locked);

		ThreadStatusGuard guard(m_tdbb);

		m_protectRelations.lock(wait);	// throws on failure

		m_locked = m_gcLock.acquire(wait);
		if (!m_locked)
		{
			m_protectRelations.unlock();
			status_exception::raise(Arg::Gds(isc_lock_timeout) << Arg::Str(m_creation.index_name.toQuotedString()));	// error message
		}
	}

	void unlockWrites()
	{
		if (!m_locked)
			return;

		m_gcLock.release();
		m_protectRelations.unlock();
		m_locked = false;
	}

	CommitNumber getSnapNumber() const
	{
		return m_snapNumber;
	}
};


void IndexCreation::lockWrites(SSHORT wait)
{
	helper->lockWrites(wait);
}


class IndexCreateTask : public Task
{
public:
	const ULONG IS_GBAK			= 0x01;		// main attachment is gbak attachment
	const ULONG IS_LARGE_SCAN	= 0x02;		// relation not fits into page cache

	IndexCreateTask(thread_db* tdbb, MemoryPool* pool, IndexCreation* creation) : Task(),
		m_pool(pool),
		m_dbb(tdbb->getDatabase()),
		m_tdbb_flags(tdbb->tdbb_flags),
		m_flags(0),
		m_creation(creation),
		m_items(*m_pool),
		m_stop(false),
		m_countPP(0),
		m_nextPP(0),
		m_timeZone(tdbb->getAttachment()->att_current_timezone),
		m_decStatus(tdbb->getAttachment()->att_dec_status)
	{
		Attachment* att = tdbb->getAttachment();

		if (att->isGbak())
			m_flags |= IS_GBAK;

		m_exprBlob.clear();
		m_condBlob.clear();

		int workers = 1;
		if ((att->att_parallel_workers > 0) && !creation->relation->isTemporary())
			workers = att->att_parallel_workers;

		// Classic in single-user shutdown mode can't create additional worker attachments
		if (m_dbb->isShutdown(shut_mode_single) && !(m_dbb->dbb_flags & DBB_shared))
			workers = 1;

		for (int i = 0; i < workers; i++)
			m_items.add(FB_NEW_POOL(*m_pool) Item(this));

		m_items[0]->m_ownAttach = false;
		m_items[0]->m_attStable = att->getStable();
		m_items[0]->m_tra = m_creation->transaction;

		if (m_creation)
		{
			// Unless this is the only attachment or a database restore, worry about
			// preserving the page working sets of other attachments.
			if (att && (att != m_dbb->dbb_attachments || att->att_next))
			{
				if (att->isGbak() || DPM_data_pages(tdbb, m_creation->relation) > m_dbb->dbb_bcb->bcb_count)
					m_flags |= IS_LARGE_SCAN;
			}

			m_countPP = DPM_pointer_pages(tdbb, m_creation->relation);

			if ((m_creation->index->idx_flags & (idx_expression | idx_condition)) && (workers > 1))
				MET_lookup_index_expr_cond_blr(tdbb, m_creation->index_name, m_exprBlob, m_condBlob);
		}
	}

	virtual ~IndexCreateTask()
	{
		for (Item** p = m_items.begin(); p < m_items.end(); p++)
			delete *p;
	}

	bool handler(WorkItem& _item);
	bool getWorkItem(WorkItem** pItem);
	bool getResult(IStatus* status);
	int getMaxWorkers();

	bool isGbak() const
	{
		return (m_flags & IS_GBAK);
	}

	class Item : public Task::WorkItem
	{
	public:
		Item(IndexCreateTask* task) : Task::WorkItem(task),
			m_inuse(false),
			m_ownAttach(true),
			m_tra(NULL),
			m_sort(NULL),
			m_ppSequence(0)
		{}

		virtual ~Item()
		{
			if (m_sort)
			{
				delete m_sort;
				m_sort = NULL;
			}

			if (!m_ownAttach || !m_attStable)
				return;

			Attachment* att = NULL;
			{
				AttSyncLockGuard guard(*m_attStable->getSync(), FB_FUNCTION);

				att = m_attStable->getHandle();
				if (!att)
					return;
				fb_assert(att->att_use_count > 0);
			}

			FbLocalStatus status;
			if (m_tra || m_idx.idx_expression_statement || m_idx.idx_condition_statement)
			{
				BackgroundContextHolder tdbb(att->att_database, att, &status, FB_FUNCTION);

				if (m_tra)
					TRA_commit(tdbb, m_tra, false);

				if (m_idx.idx_expression_statement)
				{
					m_idx.idx_expression_statement->release(tdbb);
					m_idx.idx_expression_statement = NULL;
				}

				if (m_idx.idx_condition_statement)
				{
					m_idx.idx_condition_statement->release(tdbb);
					m_idx.idx_condition_statement = NULL;
				}
			}

			WorkerAttachment::releaseAttachment(&status, m_attStable);
		}

		bool init(thread_db* tdbb)
		{
			FbStatusVector* status = tdbb->tdbb_status_vector;
			Attachment* att = NULL;

			if (m_ownAttach && !m_attStable.hasData())
				m_attStable = WorkerAttachment::getAttachment(status, getTask()->m_dbb);

			if (m_attStable)
				att = m_attStable->getHandle();

			if (!att)
			{
				if (!status->hasData())
					Arg::Gds(isc_bad_db_handle).copyTo(status);

				return false;
			}

			if (getTask()->isGbak())
				att->att_utility = Attachment::UTIL_GBAK;

			IndexCreation* creation = getTask()->m_creation;
			tdbb->setDatabase(att->att_database);
			tdbb->setAttachment(att);

			if (m_ownAttach && !m_tra)
			{
				try
				{
					WorkerContextHolder holder(tdbb, FB_FUNCTION);
					m_tra = TRA_start(tdbb, creation->transaction->tra_flags,
											creation->transaction->tra_lock_timeout);
				}
				catch (const Exception& ex)
				{
					ex.stuffException(tdbb->tdbb_status_vector);
					return false;
				}
			}

			tdbb->setTransaction(m_tra);

			if (!m_sort)
			{
				m_idx = *creation->index;	// copy
				if (m_ownAttach)
				{
					m_idx.idx_expression_node = NULL;
					m_idx.idx_expression_statement = NULL;
					m_idx.idx_foreign_dep.clear();
					m_idx.idx_condition_node = NULL;
					m_idx.idx_condition_statement = NULL;
				}

				FPTR_REJECT_DUP_CALLBACK callback = NULL;
				void* callback_arg = NULL;

				if ((m_idx.idx_flags & idx_unique) && (creation->checkDuplicates == IdxCheckDups::WhenBuild))
				{
					callback = duplicate_key;
					callback_arg = creation;
				}

				MutexLockGuard guard(getTask()->m_mutex, FB_FUNCTION);

				m_sort = FB_NEW_POOL(m_tra->tra_sorts.getPool())
							Sort(att->att_database, &m_tra->tra_sorts,
								 creation->key_length + sizeof(index_sort_record),
								 2, 1, creation->key_desc, callback, callback_arg);

				creation->sort->addPartition(m_sort);
			}

			return true;
		}

		IndexCreateTask* getTask() const
		{
			return reinterpret_cast<IndexCreateTask*> (m_task);
		}

		bool m_inuse;
		bool m_ownAttach;
		RefPtr<StableAttachmentPart> m_attStable;
		jrd_tra* m_tra;
		index_desc m_idx;
		Sort* m_sort;
		ULONG m_ppSequence;
	};

private:
	void setError(IStatus* status, bool stopTask)
	{
		const bool copyStatus = (m_status.isSuccess() && status && status->getState() == IStatus::STATE_ERRORS);
		if (!copyStatus && (!stopTask || m_stop))
			return;

		MutexLockGuard guard(m_mutex, FB_FUNCTION);
		if (m_status.isSuccess() && copyStatus)
			m_status.save(status);
		if (stopTask)
			m_stop = true;
	}

	MemoryPool* m_pool;
	Database* m_dbb;
	const ULONG m_tdbb_flags;
	ULONG m_flags;
	IndexCreation* m_creation;
	bid m_exprBlob;
	bid m_condBlob;

	Mutex m_mutex;
	HalfStaticArray<Item*, 8> m_items;
	StatusHolder m_status;

	volatile bool m_stop;
	ULONG m_countPP;
	ULONG m_nextPP;
	// The creator's session settings, which the workers build their keys with
	const USHORT m_timeZone;
	const DecimalStatus m_decStatus;
};


struct IndexKeyScanContext
{
	thread_db* const tdbb;
	jrd_rel* const relation;
	index_desc* const idx;
	jrd_tra* const transaction;
	const volatile bool& stop;
};


// Scan one pointer page, visiting qualifying versions of each record oldest first.
// The sink may filter versions before key composition. The record and key passed
// to handleKey are borrowed until it returns. finishRecord returns false to stop.
struct IndexKeyScanner
{
	const IndexKeyScanContext& context;
	IndexErrorContext& errorContext;

	template <typename Sink>
	void scan(ULONG ppSequence, bool largeScan, Sink& sink) const;
};


class IndexBuildSink
{
public:
	IndexBuildSink(const IndexKeyScanContext& context, IndexCreation* creation, Sort* sort)
		: m_context(context),
		  m_creation(creation),
		  m_sort(sort),
		  m_keys(*context.transaction->tra_pool),
		  m_pad((context.idx->idx_flags & idx_descending) ? -1 : 0)
	{
		if (context.idx->idx_flags & idx_foreign)
		{
			m_partnerRelation = MetadataCache::getVersioned<Cached::Relation>(context.tdbb,
				context.idx->idx_primary_relation, CacheFlag::AUTOCREATE);
		}
	}

	bool skipVersion(TraNumber recTran) const;
	idx_e handleKey(Record* record, IndexKey& key, bool secondary);
	bool finishRecord(const RecordNumber& recordNumber);

private:
	const IndexKeyScanContext& m_context;
	IndexCreation* const m_creation;
	Sort* const m_sort;
	IndexKeySet m_keys;
	const UCHAR m_pad;
	jrd_rel* m_partnerRelation = nullptr;
};


bool IndexCreateTask::handler(WorkItem& _item)
{
	Item* item = reinterpret_cast<Item*>(&_item);

	ThreadContextHolder tdbb(NULL);
	tdbb->tdbb_flags = m_tdbb_flags;

	if (!item->init(tdbb))
	{
		setError(tdbb->tdbb_status_vector, true);
		return false;
	}

	try {

	WorkerContextHolder holder(tdbb, FB_FUNCTION);

	Database* dbb = tdbb->getDatabase();
	Attachment* attachment = tdbb->getAttachment();

	// A worker attachment comes from the pool with its own session settings.
	// Build the keys in the creator's time zone and DECFLOAT rounding.
	AutoSetRestore timeZone(&attachment->att_current_timezone, m_timeZone);
	AutoSetRestore decStatus(&attachment->att_dec_status, m_decStatus);

	jrd_rel* relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, m_creation->relation->getId(), CacheFlag::AUTOCREATE);

	index_desc* idx = &item->m_idx;
	jrd_tra* transaction = item->m_tra ? item->m_tra : m_creation->transaction;
	Sort* scb = item->m_sort;

	IndexErrorContext errorContext(relation, idx, m_creation->index_name);

	// If scan is finished, do final sort pass over own sort
	if (item->m_ppSequence == m_countPP)
	{
		//fb_assert((scb->scb_flags & scb_sorted) == 0);

		if (!m_stop && m_creation->duplicates.value() == 0)
			scb->sort(tdbb);

		if (!m_stop && m_creation->duplicates.value() > 0)
		{
			AutoPtr<Record> error_record;
			record_param primary;
			primary.rpb_relation = relation;
			primary.rpb_record = NULL;
			fb_assert(m_creation->dup_recno >= 0);
			primary.rpb_number.setValue(m_creation->dup_recno);

			if (DPM_get(tdbb, &primary, LCK_read))
			{
				if (primary.rpb_flags & rpb_deleted)
					CCH_RELEASE(tdbb, &primary.getWindow(tdbb));
				else
				{
					VIO_data(tdbb, &primary, dbb->dbb_permanent);
					error_record = primary.rpb_record;
				}
			}

			errorContext.raise(tdbb, idx_e_duplicate, error_record);
		}

		return true;
	}

	const IndexKeyScanContext scanContext{tdbb, relation, idx, transaction, m_stop};
	IndexBuildSink sink(scanContext, m_creation, scb);

	if ((idx->idx_flags & idx_expression) && (idx->idx_expression_node == NULL))
	{
		fb_assert(!m_exprBlob.isEmpty());

		CompilerScratch* csb = NULL;
		Jrd::ContextPoolHolder context(tdbb, dbb->createPool());

		idx->idx_expression_node = static_cast<ValueExprNode*> (MET_parse_blob(tdbb, &relation->getName().schema,
			getPermanent(relation), &m_exprBlob, &csb, &idx->idx_expression_statement, false, false));

		delete csb;
	}

	if ((idx->idx_flags & idx_condition) && (idx->idx_condition_node == NULL))
	{
		fb_assert(!m_condBlob.isEmpty());

		CompilerScratch* csb = NULL;
		Jrd::ContextPoolHolder context(tdbb, dbb->createPool());

		idx->idx_condition_node = static_cast<BoolExprNode*> (MET_parse_blob(tdbb, &relation->getName().schema,
			getPermanent(relation), &m_condBlob, &csb, &idx->idx_condition_statement, false, false));

		delete csb;
	}

	// Let GC identify the complementary index during a concurrent build.
	AutoSetRestore tdbbCreation(&tdbb->tdbb_indexCreation, m_creation->isConcurrently() ? m_creation : nullptr);
	const IndexKeyScanner scanner{scanContext, errorContext};
	scanner.scan(item->m_ppSequence, (m_flags & IS_LARGE_SCAN) != 0, sink);
	}
	catch (const Exception& ex)
	{
		ex.stuffException(tdbb->tdbb_status_vector);
		setError(tdbb->tdbb_status_vector, true);
		return false;
	}

	return true;
}


template <typename Sink>
void IndexKeyScanner::scan(ULONG ppSequence, bool largeScan, Sink& sink) const
{
	const auto tdbb = context.tdbb;
	const auto relation = context.relation;
	const auto transaction = context.transaction;
	const auto dbb = tdbb->getDatabase();
	const auto attachment = tdbb->getAttachment();

	record_param primary, secondary;
	primary.rpb_relation = secondary.rpb_relation = relation;

	RecordStack stack(*transaction->tra_pool), free(*transaction->tra_pool);

	if (largeScan)
	{
		primary.getWindow(tdbb).win_flags = secondary.getWindow(tdbb).win_flags = WIN_large_scan;
		primary.rpb_org_scans = secondary.rpb_org_scans = relation->getPermanent()->rel_scan_count++;
	}

	Cleanup cleanAfterScan([&]
	{
		while (stack.hasData())
			delete stack.pop();

		while (free.hasData())
			delete free.pop();

		if (largeScan)
			--relation->getPermanent()->rel_scan_count;
	});

	primary.rpb_number.compose(dbb->dbb_max_records, dbb->dbb_dp_per_pp, 0, 0, ppSequence);
	primary.rpb_number.decrement();

	RecordNumber lastRecNo;
	lastRecNo.compose(dbb->dbb_max_records, dbb->dbb_dp_per_pp, 0, 0, ppSequence + 1);
	lastRecNo.decrement();

	IndexKey key(tdbb, relation, context.idx);
	IndexCondition condition(tdbb, context.idx);

	const auto readVersion = [&](record_param& rpb)
	{
		// Even a skipped version may be needed to reconstruct a back version from a delta.
		rpb.rpb_record = free.hasData() ? free.pop() : nullptr;
		VIO_data(tdbb, &rpb, relation->rel_pool);

		if (sink.skipVersion(rpb.rpb_transaction_nr))
			free.push(rpb.rpb_record);
		else
			stack.push(rpb.rpb_record);
	};

	while (DPM_next(tdbb, &primary, LCK_read, DPM_next_pointer_page))
	{
		if (primary.rpb_number >= lastRecNo)
		{
			CCH_RELEASE(tdbb, &primary.getWindow(tdbb));
			break;
		}

		if (!VIO_garbage_collect(tdbb, &primary, transaction))
			continue;

		// If there are any back-versions left make an attempt at intermediate GC.
		if (primary.rpb_b_page)
		{
			GCLock::Shared gcGuard(tdbb, relation->getPermanent());
			if (!(attachment->att_flags & ATT_no_cleanup) && gcGuard.gcEnabled())
			{
				VIO_intermediate_gc(tdbb, &primary, transaction);

				if (!DPM_get(tdbb, &primary, LCK_read))
					continue;
			}
		}

		const bool deleted = primary.rpb_flags & rpb_deleted;
		if (deleted)
			CCH_RELEASE(tdbb, &primary.getWindow(tdbb));
		else
			readVersion(primary);

		secondary.rpb_page = primary.rpb_b_page;
		secondary.rpb_line = primary.rpb_b_line;
		secondary.rpb_prior = primary.rpb_prior;

		while (!context.stop && secondary.rpb_page)
		{
			if (!DPM_fetch(tdbb, &secondary, LCK_read))
				break;			// must be garbage collected

			readVersion(secondary);
			secondary.rpb_page = secondary.rpb_b_page;
			secondary.rpb_line = secondary.rpb_b_line;
		}

		while (!context.stop && stack.hasData())
		{
			Record* record = stack.pop();
			free.push(record);

			idx_e result = idx_e_ok;

			const auto checkResult = condition.check(record, &result);

			if (result == idx_e_ok)
			{
				fb_assert(checkResult.isAssigned());
				if (!checkResult.asBool())
					continue;

				result = key.compose(record);

				if (result == idx_e_ok)
					result = sink.handleKey(record, key, stack.hasData() || deleted);
			}

			if (result != idx_e_ok)
				errorContext.raise(tdbb, result, record);
		}

		if (context.stop || !sink.finishRecord(primary.rpb_number))
			break;

		JRD_reschedule(tdbb);
	}
}


bool IndexBuildSink::skipVersion(TraNumber recTran) const
{
	// Concurrent index creation ignores versions inserted after the prepare phase.
	if (!m_creation->isConcurrently() || recTran == m_context.transaction->tra_number)
		return false;

	const auto cnRec = m_context.tdbb->getDatabase()->dbb_tip_cache->cacheState(recTran);
	return !(cnRec > 0 && cnRec <= m_creation->helper->getSnapNumber());
}


idx_e IndexBuildSink::handleKey(Record* record, IndexKey& key, bool secondary)
{
	const auto idx = m_context.idx;
	if ((idx->idx_flags & idx_primary) && key->key_nulls != 0)
	{
		const auto key_null_segment = key.getNullSegment();
		fb_assert(key_null_segment < idx->idx_count);
		const auto bad_id = idx->idx_rpt[key_null_segment].idx_field;
		const jrd_fld* bad_fld = MET_get_field(m_context.relation, bad_id);

		ERR_post(Arg::Gds(isc_not_valid) << Arg::Str(bad_fld->fld_name) <<
			Arg::Str(NULL_STRING_MARK));
	}

	if ((idx->idx_flags & idx_foreign) && key->key_nulls == 0)
	{
		const auto result = check_partner_index(m_context.tdbb, m_context.relation, record,
			m_context.transaction, idx, m_partnerRelation, idx->idx_primary_index);

		if (result != idx_e_ok)
			return result;
	}

	if (key->key_length > m_creation->key_length)
		return idx_e_keytoobig;

	// Keep one entry per distinct key. The current version takes precedence.
	IndexKeySet::key* k = nullptr;
	if (m_keys.put(key, &k))
		k->m_flags |= secondary ? key_secondary : 0;
	else if (!secondary)
		k->m_flags &= ~key_secondary;

	return idx_e_ok;
}


bool IndexBuildSink::finishRecord(const RecordNumber& recordNumber)
{
	for (const auto& k : m_keys)
	{
		if (m_context.stop)
			return false;

		UCHAR* p;
		m_sort->put(m_context.tdbb, reinterpret_cast<ULONG**>(&p));

		// The sort callback may have found a duplicate.
		if (m_creation->duplicates.value() > 0)
			return false;

		if (m_creation->nullIndLen)
			*p++ = (k.m_length == 0) ? 0 : 1;

		if (k.m_length > 0)
		{
			memcpy(p, k.m_data, k.m_length);
			p += k.m_length;
		}

		const int padding = int(m_creation->key_length) - m_creation->nullIndLen - k.m_length;

		if (padding > 0)
		{
			memset(p, m_pad, padding);
			p += padding;
		}

		auto* isr = reinterpret_cast<index_sort_record*>(p);
		isr->isr_record_number = recordNumber.getValue();
		isr->isr_key_length = k.m_length;
		isr->isr_flags = (k.m_flags & key_secondary) ? ISR_secondary : 0;

		if (k.m_nulls == (1 << m_context.idx->idx_count) - 1)
			isr->isr_flags |= ISR_null;
	}

	m_keys.clear();
	return !m_context.stop && m_creation->duplicates.value() == 0;
}


bool IndexCreateTask::getWorkItem(WorkItem** pItem)
{
	Item* item = reinterpret_cast<Item*> (*pItem);

	MutexLockGuard guard(m_mutex, FB_FUNCTION);

	if (m_stop)
		return false;

	if (item == NULL)
	{
		for (Item** p = m_items.begin(); p < m_items.end(); p++)
			if (!(*p)->m_inuse)
			{
				(*p)->m_inuse = true;
				*pItem = item = *p;
				break;
			}
	}

	if (!item)
		return false;

	item->m_inuse = (m_nextPP < m_countPP) ||
		(item->m_sort && item->m_sort->isSorted()) == 0;

	if (item->m_inuse)
	{
		item->m_ppSequence = m_nextPP;
		if (m_nextPP < m_countPP)
			m_nextPP += 1;
	}

	return item->m_inuse;
}

bool IndexCreateTask::getResult(IStatus* status)
{
	if (status)
	{
		status->init();
		status->setErrors(m_status.getErrors());
	}

	return m_status.isSuccess();
}

int IndexCreateTask::getMaxWorkers()
{
	const FB_SIZE_T parWorkers = m_items.getCount();
	if (parWorkers == 1 || m_countPP == 0)
		return 1;

	fb_assert(m_creation != NULL);

	if (!m_creation || m_creation->relation->isTemporary())
		return 1;

	return MIN(parWorkers, m_countPP);
}

}; // namespace Jrd


void IDX_create_index(thread_db* tdbb,
					  IndexCreation& creation,
					  USHORT* index_id,
					  SelectivityList& selectivity)
{
/**************************************
 *
 *	I D X _ c r e a t e _ i n d e x
 *
 **************************************
 *
 * Functional description
 *	Create and populate index.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();

	auto relation = creation.relation;

	if (relation->getExtFile())
	{
		ERR_post(Arg::Gds(isc_no_meta_update) <<
				 Arg::Gds(isc_extfile_uns_op) << relation->getName().toQuotedString());
	}
	else if (relation->isVirtual())
	{
		ERR_post(Arg::Gds(isc_no_meta_update) <<
				 Arg::Gds(isc_wish_list));
	}

	auto transaction = creation.transaction;
	fb_assert(transaction);

	auto idx = creation.index;
	const bool isDescending = (idx->idx_flags & idx_descending);
	const bool isForeign = (idx->idx_flags & idx_foreign);

	// hvlad: in ODS11 empty string and NULL values can have the same binary
	// representation in index keys. BTR can distinguish it by the key_length
	// but SORT module currently don't take it into account. Therefore add to
	// the index key one byte prefix with 0 for NULL value and 1 for not-NULL
	// value to produce right sorting.
	// BTR\fast_load will remove this one byte prefix from the index key.
	// Note that this is necessary only for single-segment ascending indexes
	// and only for ODS11 and higher.

	const int nullIndLen = !isDescending && (idx->idx_count == 1) ? 1 : 0;
	const USHORT key_length = ROUNDUP(BTR_key_length(tdbb, relation, idx) + nullIndLen, sizeof(SINT64));

	if (key_length >= dbb->getMaxIndexKeyLength())
	{
		ERR_post(Arg::Gds(isc_no_meta_update) <<
				 Arg::Gds(isc_keytoobig) << creation.index_name.toQuotedString());
	}

	if (isForeign)
	{
		if (!MET_lookup_partner(tdbb, getPermanent(relation), idx, creation.index_name)) {
			BUGCHECK(173);		// msg 173 referenced index description not found
		}
	}

	creation.sort = nullptr;
	creation.key_length = key_length;
	creation.nullIndLen = nullIndLen;
	creation.dup_recno = -1;
	creation.duplicates.setValue(0);

	IdxCreationHelper helper(tdbb, creation);

	if (creation.isConcurrently())
		helper.beginPrepare();

	BTR_reserve_slot(tdbb, creation);

	bool success = false;
	Cleanup cleanupIndex([&]
	{
		if (success)
			return;

		const auto rootPage = relation->getIndexRootPage(tdbb);
		WIN window(rootPage.value());
		index_root_page* root = BTR_fetch_root_for_update(FB_FUNCTION, tdbb, &window);
		BTR_delete_index(tdbb, &window, idx->idx_id, false);
	});

	if (index_id)
		*index_id = idx->idx_id;

	if (creation.isConcurrently())
		helper.endPrepare();

	sort_key_def key_desc[2];
	// Key sort description
	key_desc[0].setSkdLength(SKD_bytes, key_length);
	key_desc[0].skd_flags = SKD_ascending;
	key_desc[0].setSkdOffset();
	key_desc[0].skd_vary_offset = 0;
	// RecordNumber sort description
	key_desc[1].setSkdLength(SKD_int64, sizeof(RecordNumber));
	key_desc[1].skd_flags = SKD_ascending;
	key_desc[1].setSkdOffset(key_desc);
	key_desc[1].skd_vary_offset = 0;

	creation.key_desc = key_desc;

	PartitionedSort sort(dbb, &transaction->tra_sorts);
	creation.sort = &sort;

	Coordinator coord(dbb->dbb_permanent);
	IndexCreateTask task(tdbb, dbb->dbb_permanent, &creation);

	{
		EngineCheckout cout(tdbb, FB_FUNCTION);

		FbLocalStatus local_status;
		fb_utils::init_status(&local_status);

		coord.runSync(&task);

		if (!task.getResult(&local_status))
			local_status.raise();
	}

	if (creation.isConcurrently())
		helper.releaseSnapshot();

	sort.buildMergeTree();

	if (creation.duplicates.value() == 0)
		BTR_create(tdbb, creation, selectivity);

	if (creation.duplicates.value() > 0)
	{
		AutoPtr<Record> error_record;
		record_param primary;
		primary.rpb_relation = relation;
		primary.rpb_record = NULL;
		fb_assert(creation.dup_recno >= 0);
		primary.rpb_number.setValue(creation.dup_recno);

		if (DPM_get(tdbb, &primary, LCK_read))
		{
			if (primary.rpb_flags & rpb_deleted)
				CCH_RELEASE(tdbb, &primary.getWindow(tdbb));
			else
			{
				VIO_data(tdbb, &primary, relation->rel_pool);
				error_record = primary.rpb_record;
			}
		}

		IndexErrorContext context(relation, idx, creation.index_name);
		context.raise(tdbb, idx_e_duplicate, error_record);
	}

	if (creation.isConcurrently())
		helper.mergeAndCleanup();

	success = true;
}


bool IDX_mark_index(thread_db* tdbb, jrd_rel* relation, MetaId id)
{
/**************************************
 *
 *	I D X _ d e l e t e _ i n d e x
 *
 **************************************
 *
 * Functional description
 *	Delete a single index.
 *
 **************************************/
	SET_TDBB(tdbb);

	const auto rootPage = relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return false;

	WIN window(rootPage.value());
		index_root_page* root = BTR_fetch_root_for_update(FB_FUNCTION, tdbb, &window);

	BTR_mark_index_for_delete(tdbb, relation->getPermanent(), id, &window, root, 0);
	return true;
}

void IDX_mark_temp(thread_db* tdbb, RelationPermanent* relation, MetaId id, Attachment* current, TraNumber tran)
{
/**************************************
 *
 *	I D X _ m a r k _ t e m p
 *
 **************************************
 *
 * Functional description
 *	Mark GTT (preserve rows) index
 *	in all pagespaces
 *
 **************************************/
	Database* dbb = tdbb->getDatabase();
	AttachmentsRefHolder attachments;

	{
		Sync guard(&dbb->dbb_sync, "JRD_shutdown_attachments");
		if (!dbb->dbb_sync.ourExclusiveLock())
			guard.lock(SYNC_SHARED);

		for (Attachment* attachment = dbb->dbb_attachments;
			 attachment;
			 attachment = attachment->att_next)
		{
			if (attachment != current)
			{
				fb_assert(attachment->getStable());
				attachments.add(attachment->getStable());
			}
		}
	}

	for (AttachmentsRefHolder::Iterator iter(attachments); *iter; ++iter)
	{
		StableAttachmentPart* const sAtt = *iter;

		AttSyncLockGuard guard(*(sAtt->getSync(true)), FB_FUNCTION);
		Attachment* attachment = sAtt->getHandle();

		if (attachment)
		{
			if (const auto pages = relation->getAttPages(tdbb, attachment->att_attachment_id))
			{
				if (const auto rootPage = pages->getIndexRootPage())
				{
					WIN window(rootPage.value());
					const auto root = BTR_fetch_root_for_update(FB_FUNCTION, tdbb, &window);
					BTR_mark_index_for_delete(tdbb, relation, id, &window, root, tran);
				}
			}
		}
	}
}


void IDX_delete_indices(thread_db* tdbb, const PageNumber& rootPage, bool withCleanup)
{
/**************************************
 *
 *	I D X _ d e l e t e _ i n d i c e s
 *
 **************************************
 *
 * Functional description
 *	Delete all indices when create table failed.
 *
 **************************************/
	SET_TDBB(tdbb);

	WIN window(rootPage);

	index_root_page* root = BTR_fetch_root_for_update(FB_FUNCTION, tdbb, &window);

	for (USHORT i = 0; i < root->irt_count; i++)
	{
		BTR_delete_index(tdbb, &window, i, withCleanup);
		root = BTR_fetch_root_for_update(FB_FUNCTION, tdbb, &window);
	}

	CCH_RELEASE(tdbb, &window);
}


void IDX_erase(thread_db* tdbb, record_param* rpb, jrd_tra* transaction)
{
/**************************************
 *
 *	I D X _ e r a s e
 *
 **************************************
 *
 * Functional description
 *	Check the various indices prior to an ERASE operation.
 *	If one is a primary key, check its partner for
 *	a duplicate record.
 *
 **************************************/
	SET_TDBB(tdbb);

	index_desc idx;
	idx.idx_id = idx_invalid;

	const auto rootPage = rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value().getPageSpaceID(), -1);
	while (BTR_next_index(tdbb, rpb->rpb_relation, transaction, &idx, &window))
	{
		if (idx.idx_flags & (idx_primary | idx_unique))
		{
			IndexErrorContext context(rpb->rpb_relation, &idx);

			if (const auto error_code = check_foreign_key(tdbb, rpb->rpb_record, rpb->rpb_relation,
													   	  transaction, &idx, context))
			{
				CCH_RELEASE(tdbb, &window);
				context.raise(tdbb, error_code, rpb->rpb_record);
			}
		}
	}
}


void IDX_garbage_collect(thread_db* tdbb, record_param* rpb, RecordStack& going, RecordStack& staying)
{
/**************************************
 *
 *	I D X _ g a r b a g e _ c o l l e c t
 *
 **************************************
 *
 * Functional description
 *	Perform garbage collection for a bunch of records.  Scan
 *	through the indices defined for a relation.  Garbage collect
 *	each.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();

	index_desc idx;

	index_insertion insertion;
	insertion.iib_descriptor = &idx;
	insertion.iib_number = rpb->rpb_number;
	insertion.iib_relation = rpb->rpb_relation;
	insertion.iib_btr_level = 0;
	insertion.iib_transaction = tdbb->getTransaction();

	const auto rootPage = rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value());
	auto root = BTR_fetch_root(FB_FUNCTION, tdbb, &window);

	for (USHORT id = 0; id < root->irt_count; id++)
	{
		if (BTR_description(tdbb, getPermanent(rpb->rpb_relation), root, &idx, id))
		{
			const bool isComplementary = (idx.idx_flags & irt_complementary) == irt_complementary;
			const IndexCreation* creation = tdbb->tdbb_indexCreation;

			// The current thread is creating an index
			const bool creatingIndex = isComplementary && creation &&
				(creation->relation->getId() == rpb->rpb_relation->getId()) &&
				(creation->index->idx_id == id);

			IndexErrorContext context(rpb->rpb_relation, &idx);
			IndexCondition condition(tdbb, &idx);

			AutoIndexExpression expression;
			IndexKey key(tdbb, rpb->rpb_relation, &idx, expression);

			IndexKeySet keySet(*tdbb->getDefaultPool());

			// Construct set of distinct keys from going records.
			for (RecordStack::iterator gIter(going); gIter.hasData(); ++gIter)
			{
				Record* const rec = gIter.object();

				if (!condition.check(rec).asBool())
					continue;

				if (const auto result = key.compose(rec))
				{
					if (result == idx_e_conversion)
						continue;

					CCH_RELEASE(tdbb, &window);
					context.raise(tdbb, result, rec);
				}

				IndexKeySet::key* pkey = nullptr;
				keySet.put(key, &pkey);

				if (creatingIndex && !(pkey->m_flags & key_newver))
				{
					// Check if record version was created after the index scan started.

					const TraNumber recTran = rec->getTransactionNumber();
					const auto cnRec = dbb->dbb_tip_cache->cacheState(recTran);
					if (cnRec > creation->helper->getSnapNumber())
						pkey->m_flags |= key_newver;	// key is present in new record version
				}
			}

			if (!keySet.count())
				continue;

			// Make sure the going keys doesn't exists in any record remaining
			for (RecordStack::iterator sIter(staying); sIter.hasData(); ++sIter)
			{
				Record* const rec = sIter.object();

				if (!condition.check(rec).asBool())
					continue;

				if (const auto result = key.compose(rec))
				{
					if (result == idx_e_conversion)
						continue;

					CCH_RELEASE(tdbb, &window);
					context.raise(tdbb, result, rec);
				}

				keySet.remove(key);
			}

			for (auto goingKey = keySet.begin(); goingKey != keySet.end(); ++goingKey)
			{
				// Don't remove key if it is present in old versions only, because
				// it is not inserted into the index by the scan.
				if (creatingIndex && !(goingKey->m_flags & key_newver))
					continue;

				// Get rid of index node

				goingKey->copyTo(key);
				insertion.iib_key = key;

				const auto recno = rpb->rpb_number.getValue();

				// Complementary index uses lower bit of record number to mark deleted nodes
				if (isComplementary)
					insertion.iib_number.setValue(recno << 1);

				BTR_remove(tdbb, &window, &insertion);

				if (creatingIndex)
					fb_assert(insertion.iib_removed);

				if (isComplementary && !creatingIndex && !insertion.iib_removed)
				{
					root = BTR_fetch_root(FB_FUNCTION, tdbb, &window);
					BTR_description(tdbb, getPermanent(rpb->rpb_relation), root, &idx, id);

					// set 'deleted' node marker in lower bit and insert key into b-tree
					insertion.iib_number.increment();
					insertion.iib_btr_level = 0;
					BTR_insert(tdbb, &window, &insertion);
				}

				insertion.iib_number.setValue(recno);

				root = BTR_fetch_root(FB_FUNCTION, tdbb, &window);
				BTR_description(tdbb, getPermanent(rpb->rpb_relation), root, &idx, id);
			}
		}
	}

	CCH_RELEASE(tdbb, &window);
}


void IDX_modify(thread_db* tdbb,
				record_param* org_rpb,
				record_param* new_rpb,
				jrd_tra* transaction)
{
/**************************************
 *
 *	I D X _ m o d i f y
 *
 **************************************
 *
 * Functional description
 *	Update the various indices after a MODIFY operation.  If a duplicate
 *	index is violated, return the index number.  If successful, return
 *	-1.
 *
 **************************************/
	SET_TDBB(tdbb);

	index_desc idx;
	idx.idx_id = idx_invalid;

	index_insertion insertion;
	insertion.iib_relation = org_rpb->rpb_relation;
	insertion.iib_number = org_rpb->rpb_number;
	insertion.iib_descriptor = &idx;
	insertion.iib_transaction = transaction;
	insertion.iib_btr_level = 0;

	new_rpb->rpb_runtime_flags &= ~RPB_uk_updated;

	const auto rootPage = org_rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value().getPageSpaceID(), -1);
	while (BTR_next_index(tdbb, org_rpb->rpb_relation, transaction, &idx, &window))
	{
		IndexErrorContext context(new_rpb->rpb_relation, &idx);
		idx_e error_code = idx_e_ok;

		{
			IndexCondition condition(tdbb, &idx);
			const auto checkResult = condition.check(new_rpb->rpb_record, &error_code);

			if (error_code)
			{
				CCH_RELEASE(tdbb, &window);
				context.raise(tdbb, error_code, new_rpb->rpb_record);
			}

			fb_assert(checkResult.isAssigned());
			if (!checkResult.asBool())
				continue;
		}

		AutoIndexExpression expression;
		IndexKey newKey(tdbb, new_rpb->rpb_relation, &idx, expression), orgKey(newKey);

		if ( (error_code = newKey.compose(new_rpb->rpb_record, true)) )
		{
			if (error_code == idx_e_skip)
				continue;

			CCH_RELEASE(tdbb, &window);
			context.raise(tdbb, error_code, new_rpb->rpb_record);
		}

		if ( (error_code = orgKey.compose(org_rpb->rpb_record)) )
		{
			CCH_RELEASE(tdbb, &window);
			context.raise(tdbb, error_code, org_rpb->rpb_record);
		}

		expression.reset();

		if (newKey == orgKey)
		{
			// The new record satisfies index condition, check old record too:
			// if it does not satisfies condition, key should be inserted into index.
			// Note, condition.check() is always true for non-conditional indeces.

			IndexCondition condition(tdbb, &idx);
			const auto checkResult = condition.check(org_rpb->rpb_record, &error_code);

			if (error_code)
			{
				CCH_RELEASE(tdbb, &window);
				context.raise(tdbb, error_code, org_rpb->rpb_record);
			}

			fb_assert(checkResult.isAssigned());
			if (checkResult.asBool())
				continue;
		}

		insertion.iib_key = newKey;
		if ( (error_code = insert_key(tdbb, new_rpb->rpb_relation, new_rpb->rpb_record,
										transaction, &window, &insertion, context)) )
		{
			context.raise(tdbb, error_code, new_rpb->rpb_record);
		}

		if (idx.idx_flags & (idx_primary | idx_unique))
			new_rpb->rpb_runtime_flags |= RPB_uk_updated;
	}
}


void IDX_modify_check_constraints(thread_db* tdbb,
								  record_param* org_rpb,
								  record_param* new_rpb,
								  jrd_tra* transaction)
{
/**************************************
 *
 *	I D X _ m o d i f y _ c h e c k _ c o n s t r a i n t
 *
 **************************************
 *
 * Functional description
 *	Check for foreign key constraint after a modify statement
 *
 **************************************/
	SET_TDBB(tdbb);

	// If relation's primary/unique keys have no dependencies by other
	// relations' foreign keys then don't bother cycling thru all index descriptions.

	auto* perm = org_rpb->rpb_relation->getPermanent();
	if (!(perm->rel_flags & REL_check_partners) &&
		!(perm->rel_primary_dpnds))
	{
		return;
	}

	index_desc idx;
	idx.idx_id = idx_invalid;

	// Now check all the foreign key constraints. Referential integrity relation
	// could be established by primary key/foreign key or unique key/foreign key

	const auto rootPage = org_rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value().getPageSpaceID(), -1);
	while (BTR_next_index(tdbb, org_rpb->rpb_relation, transaction, &idx, &window))
	{
		if (!(idx.idx_flags & (idx_primary | idx_unique)) ||
			!MET_lookup_partner(tdbb, getPermanent(org_rpb->rpb_relation), &idx, {}))
		{
			continue;
		}

		fb_assert(!(idx.idx_flags & idx_condition));

		IndexErrorContext context(new_rpb->rpb_relation, &idx);
		idx_e error_code;

		AutoIndexExpression expression;
		IndexKey newKey(tdbb, new_rpb->rpb_relation, &idx, expression), orgKey(newKey);

		if ( (error_code = newKey.compose(new_rpb->rpb_record, true)) )
		{
			if (error_code == idx_e_skip)
				continue;

			CCH_RELEASE(tdbb, &window);
			context.raise(tdbb, error_code, new_rpb->rpb_record);
		}

		if ( (error_code = orgKey.compose(org_rpb->rpb_record)) )
		{
			CCH_RELEASE(tdbb, &window);
			context.raise(tdbb, error_code, org_rpb->rpb_record);
		}

		expression.reset();

		if (newKey != orgKey)
		{
			if ( (error_code = check_foreign_key(tdbb, org_rpb->rpb_record, org_rpb->rpb_relation,
										   	     transaction, &idx, context)) )
			{
				CCH_RELEASE(tdbb, &window);
				context.raise(tdbb, error_code, org_rpb->rpb_record);
			}
		}
	}
}


void IDX_modify_flag_uk_modified(thread_db* tdbb,
								 record_param* org_rpb,
								 record_param* new_rpb,
								 jrd_tra* transaction)
{
/**************************************
 *
 *	I D X _ m o d i f y _ f l a g _ u k _ m o d i f i e d
 *
 **************************************
 *
 * Functional description
 *	Set record flag if key field value was changed by this update or
 *  if this is second update of this record in the same transaction and
 *  flag is already set by one of the previous update.
 *
 **************************************/

	SET_TDBB(tdbb);

	if ((org_rpb->rpb_flags & rpb_uk_modified) &&
		(org_rpb->rpb_transaction_nr == new_rpb->rpb_transaction_nr))
	{
		new_rpb->rpb_flags |= rpb_uk_modified;
		return;
	}

	jrd_rel* const relation = org_rpb->rpb_relation;
	fb_assert(new_rpb->rpb_relation == relation);

	DSC desc1, desc2;
	index_desc idx;
	idx.idx_id = idx_invalid;

	const auto rootPage = org_rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value().getPageSpaceID(), -1);
	while (BTR_next_index(tdbb, relation, transaction, &idx, &window))
	{
		if (!(idx.idx_flags & (idx_primary | idx_unique)) ||
			!MET_lookup_partner(tdbb, getPermanent(relation), &idx, {}))
		{
			continue;
		}

		for (USHORT i = 0; i < idx.idx_count; i++)
		{
			const USHORT field_id = idx.idx_rpt[i].idx_field;

			const bool flag_org = EVL_field(relation, org_rpb->rpb_record, field_id, &desc1);
			const bool flag_new = EVL_field(relation, new_rpb->rpb_record, field_id, &desc2);

			if (flag_org != flag_new || (flag_new && MOV_compare(tdbb, &desc1, &desc2)))
			{
				new_rpb->rpb_flags |= rpb_uk_modified;
				CCH_RELEASE(tdbb, &window);
				return;
			}
		}
	}
}


void IDX_store(thread_db* tdbb, record_param* rpb, jrd_tra* transaction)
{
/**************************************
 *
 *	I D X _ s t o r e
 *
 **************************************
 *
 * Functional description
 *	Update the various indices after a STORE operation.  If a duplicate
 *	index is violated, return the index number.  If successful, return
 *	-1.
 *
 **************************************/
	SET_TDBB(tdbb);

	index_desc idx;
	idx.idx_id = idx_invalid;

	index_insertion insertion;
	insertion.iib_relation = rpb->rpb_relation;
	insertion.iib_number = rpb->rpb_number;
	insertion.iib_descriptor = &idx;
	insertion.iib_transaction = transaction;
	insertion.iib_btr_level = 0;

	const auto rootPage = rpb->rpb_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		return;

	WIN window(rootPage.value().getPageSpaceID(), -1);
	while (BTR_next_index(tdbb, rpb->rpb_relation, transaction, &idx, &window))
	{
		IndexErrorContext context(rpb->rpb_relation, &idx);
		idx_e error_code = idx_e_ok;

		{
			IndexCondition condition(tdbb, &idx);
			const auto checkResult = condition.check(rpb->rpb_record, &error_code);

			if (error_code)
			{
				CCH_RELEASE(tdbb, &window);
				context.raise(tdbb, error_code, rpb->rpb_record);
			}

			fb_assert(checkResult.isAssigned());
			if (!checkResult.asBool())
				continue;
		}

		AutoIndexExpression expression;
		IndexKey key(tdbb, rpb->rpb_relation, &idx, expression);

		if ( (error_code = key.compose(rpb->rpb_record, true)) )
		{
			if (error_code == idx_e_skip)
				continue;

			CCH_RELEASE(tdbb, &window);
			context.raise(tdbb, error_code, rpb->rpb_record);
		}

		expression.reset();

		insertion.iib_key = key;

		if ( (error_code = insert_key(tdbb, rpb->rpb_relation, rpb->rpb_record, transaction,
									  &window, &insertion, context)) )
		{
			context.raise(tdbb, error_code, rpb->rpb_record);
		}
	}
}


bool IDX_validate_unique(thread_db* tdbb, jrd_tra* transaction, jrd_rel* relation, MetaId id)
{
	// We don't need to check active versions because they are already checked by
	// corresponding INSERT or UPDATE.
	// Thus RC RV transaction is ideal here - it skips active records and returns
	// recently commited version if it exists.

	AutoSaveRestore traFlags(&transaction->tra_flags);
	transaction->tra_flags |= TRA_read_committed | TRA_rec_version | TRA_ignore_limbo;
	transaction->tra_flags &= ~(TRA_read_consistency | TRA_degree3);

	IndexDuplicateScanner scanner(relation, id);

	RecordBitmap duplicates(*tdbb->getDefaultPool());
	while (scanner.find(tdbb, duplicates))
	{
		if (duplicates.getFirst())
		{
			RecordStack stack;
			record_param rpb;
			rpb.rpb_relation = relation;

			Cleanup cleanRecords([&]()
			{
				delete rpb.rpb_record;
				while (stack.hasData())
					delete stack.pop();
			});

			do {
				rpb.rpb_number.setValue(duplicates.current());

				if (!VIO_get(tdbb, &rpb, transaction, tdbb->getDefaultPool()))
					continue;

				if (!scanner.checkRecord(tdbb, &rpb))
					continue;

				index_desc* index = scanner.getIndexDesc();

				for (RecordStack::iterator rec(stack); rec.hasData(); ++rec)
				{
					if (cmpRecordKeys(tdbb, rec.object(), relation, index,
									  rpb.rpb_record, relation, index))
					{
						IndexErrorContext context(relation, index);
						context.raise(tdbb, idx_e_duplicate, rpb.rpb_record);
					}
				}

				stack.push(rpb.rpb_record);
				rpb.rpb_record = nullptr;
			} while (duplicates.getNext());
		}
	}

	return true;
}


static bool cmpRecordKeys(thread_db* tdbb,
						  Record* rec1, jrd_rel* rel1, index_desc* idx1,
						  Record* rec2, jrd_rel* rel2, index_desc* idx2)
{
/**************************************
 *
 *	c m p R e c o r d K e y s
 *
 **************************************
 *
 * Functional description
 *	Compare indexed fields in two records. Records could belong to different
 *  relations but set of indexed fields to compare should be equal.
 *
 **************************************/
	if (idx2->idx_flags & idx_expression)
	{
		// Remove assertion below if\when expression index will participate in FK,
		// currently it is impossible.
		fb_assert(idx1->idx_flags & idx_expression);

		if (auto idxDesc = BTR_eval_expression(tdbb, idx2, rec2))
		{
			HalfStaticArray<UCHAR, 256> tmp;
			dsc tempDesc;

			if (idx1 == idx2)
			{
				// hvlad: BTR_eval_expression call EVL_expr which returns impure->vlu_desc.
				// If idx2 and idx1 are the same indexes then the second call to
				// BTR_eval_expression will overwrite value from the first call.
				// So we must save the first result into another dsc.

				tempDesc = *idxDesc;
				const auto idxDscLength = idx2->idx_expression_desc.dsc_length;
				tempDesc.dsc_address = tmp.getBuffer(idxDscLength + FB_DOUBLE_ALIGN);
				tempDesc.dsc_address = FB_ALIGN(tempDesc.dsc_address, FB_DOUBLE_ALIGN);
				fb_assert(idxDesc->dsc_length <= idxDscLength);
				memmove(tempDesc.dsc_address, idxDesc->dsc_address, idxDesc->dsc_length);
				idxDesc = &tempDesc;
			}

			if (const auto recDesc = BTR_eval_expression(tdbb, idx1, rec1))
			{
				if (!MOV_compare(tdbb, recDesc, idxDesc))
					return true;
			}
		}
	}
	else
	{
		fb_assert(idx1->idx_count == idx2->idx_count);

		dsc desc1, desc2;
		bool all_nulls = true;
		USHORT i;

		for (i = 0; i < idx1->idx_count; i++)
		{
			USHORT field_id = idx1->idx_rpt[i].idx_field;
			// In order to "map a null to a default" value (in EVL_field()),
			// the relation block is referenced.
			// Reference: Bug 10116, 10424
			const bool flag_rec = EVL_field(rel1, rec1, field_id, &desc1);

			field_id = idx2->idx_rpt[i].idx_field;
			const bool flag_idx = EVL_field(rel2, rec2, field_id, &desc2);

			if (flag_rec != flag_idx || (flag_rec && MOV_compare(tdbb, &desc1, &desc2)))
				break;

			all_nulls = all_nulls && !flag_rec && !flag_idx;
		}

		if (i >= idx1->idx_count && !all_nulls)
			return true;
	}

	return false;
}

static idx_e check_duplicates(thread_db* tdbb,
							  Record* record,
							  index_desc* record_idx,
							  index_insertion* insertion, jrd_rel* relation_2)
{
/**************************************
 *
 *	c h e c k _ d u p l i c a t e s
 *
 **************************************
 *
 * Functional description
 *	Make sure there aren't any active duplicates for
 *	a unique index or a foreign key.
 *
 **************************************/
	SET_TDBB(tdbb);

	idx_e result = idx_e_ok;
	jrd_tra* const transaction = insertion->iib_transaction;
	index_desc* insertion_idx = insertion->iib_descriptor;
	record_param rpb;
	rpb.rpb_relation = insertion->iib_relation;

	AutoTempRecord gc_record(rpb.rpb_relation->getGCRecord(tdbb));
	rpb.rpb_record = gc_record;

	jrd_rel* const relation_1 = insertion->iib_relation;
	RecordBitmap::Accessor accessor(insertion->iib_duplicates);

	fb_assert(!(tdbb->tdbb_status_vector->getState() & IStatus::STATE_ERRORS));

	if (accessor.getFirst())
	do {
		bool rec_tx_active;
		const bool is_fk = (record_idx->idx_flags & idx_foreign) != 0;

		rpb.rpb_number.setValue(accessor.current());

		if (rpb.rpb_number != insertion->iib_number &&
			VIO_get_current(tdbb, &rpb, transaction, tdbb->getDefaultPool(),
							is_fk, rec_tx_active) )
		{
			// hvlad: if record's transaction is still active, we should consider
			// it as present and prevent duplicates

			if ((rpb.rpb_flags & rpb_deleted) || rec_tx_active)
			{
				result = idx_e_duplicate;
				break;
			}

			// check the values of the fields in the record being inserted with the
			// record retrieved -- for unique indexes the insertion index and the
			// record index are the same, but for foreign keys they are different

			if (cmpRecordKeys(tdbb, rpb.rpb_record, relation_1, insertion_idx,
							  record, relation_2, record_idx))
			{
				IndexCondition condition(tdbb, record_idx);
				auto checkResult = condition.check(rpb.rpb_record, &result);

				if (result)
					break;

				fb_assert(checkResult.isAssigned());
				if (!checkResult.asBool())
					continue;

				// When check foreign keys in snapshot or read consistency transaction,
				// ensure that master record is visible in transaction context and still
				// satisfy foreign key constraint.

				if (is_fk &&
					(!(transaction->tra_flags & TRA_read_committed) ||
					(transaction->tra_flags & TRA_read_consistency)))
				{
					const int state = TRA_snapshot_state(tdbb, transaction, rpb.rpb_transaction_nr);

					if (state != tra_committed && state != tra_us)
					{
						if (!VIO_get(tdbb, &rpb, transaction, tdbb->getDefaultPool()))
							continue;

						if (!cmpRecordKeys(tdbb, rpb.rpb_record, relation_1, insertion_idx,
										   record, relation_2, record_idx))
						{
							continue;
						}
					}
				}

				result = idx_e_duplicate;
				break;
			}
		}
	} while (accessor.getNext());

	if (rpb.rpb_record != gc_record)
		delete rpb.rpb_record;

	return result;
}


static idx_e check_foreign_key(thread_db* tdbb,
							   Record* record,
							   jrd_rel* relation,
							   jrd_tra* transaction,
							   index_desc* idx,
							   IndexErrorContext& context)
{
/**************************************
 *
 *	c h e c k _ f o r e i g n _ k e y
 *
 **************************************
 *
 * Functional description
 *	The passed index participates in a foreign key.
 *	Check the passed record to see if a corresponding
 *	record appears in the partner index.
 *
 **************************************/
	SET_TDBB(tdbb);

	idx_e result = idx_e_ok;

	fb_assert(relation);
	if (!MET_lookup_partner(tdbb, relation->getPermanent(), idx, {}))
		return result;

	jrd_rel* partnerRelation = nullptr;
	USHORT index_id = 0;

	if (idx->idx_flags & idx_foreign)
	{
		partnerRelation = MetadataCache::getVersioned<Cached::Relation>(tdbb, idx->idx_primary_relation, CacheFlag::AUTOCREATE);
		fb_assert(partnerRelation);
		index_id = idx->idx_primary_index;
		result = check_partner_index(tdbb, relation, record, transaction, idx,
									 partnerRelation, index_id);
	}
	else if (idx->idx_flags & (idx_primary | idx_unique))
	{
		const auto dependencies = relation->getPermanent()->rel_primary_dpnds;
		if (!dependencies)
			return result;

		// Check every foreign key referencing this primary or unique key

		for (const auto& frgn : *dependencies)
		{
			if (frgn.dep_reference_id != idx->idx_id)
				continue;

			partnerRelation = MetadataCache::getVersioned<Cached::Relation>(tdbb, frgn.dep_relation, CacheFlag::AUTOCREATE);
			fb_assert(partnerRelation);
			index_id = frgn.dep_index;

			if ((relation->getPermanent()->rel_flags & REL_temp_conn) &&
				(partnerRelation->getPermanent()->rel_flags & REL_temp_tran))
			{
				RelationPermanent::PagesSnapshot pagesSnapshot(tdbb, partnerRelation->getPermanent());

				if (!partnerRelation->getPermanent()->fillPagesSnapshot(pagesSnapshot, true))
					pagesSnapshot.add(partnerRelation->getBasePages());

				for (const auto partnerPages : pagesSnapshot)
				{
					tdbb->tdbb_temp_traid = partnerPages->getInstanceId();

					if ( (result = check_partner_index(tdbb, relation, record,
								transaction, idx, partnerRelation, index_id)) )
					{
						break;
					}
				}

				tdbb->tdbb_temp_traid = 0;
			}
			else
			{
				result = check_partner_index(tdbb, relation, record, transaction, idx, partnerRelation, index_id);
			}

			if (result)
				break;
		}
	}

	if (result)
	{
		if (idx->idx_flags & idx_foreign)
			context.setErrorLocation(relation, idx->idx_id);
		else
			context.setErrorLocation(partnerRelation, index_id);
	}

	return result;
}


static idx_e check_partner_index(thread_db* tdbb,
								 jrd_rel* relation,
								 Record* record,
								 jrd_tra* transaction,
								 index_desc* idx,
								 jrd_rel* partner_relation,
								 USHORT index_id)
{
/**************************************
 *
 *	c h e c k _ p a r t n e r _ i n d e x
 *
 **************************************
 *
 * Functional description
 *	The passed index participates in a foreign key.
 *	Check the passed record to see if a corresponding
 *	record appears in the partner index.
 *
 **************************************/
	SET_TDBB(tdbb);

	// get the index root page for the partner relation

	const auto rootPage = partner_relation->getIndexRootPage(tdbb);
	if (!rootPage)
		BUGCHECK(175);			// msg 175 partner index description not found

	WIN window(rootPage.value());
	const auto root = BTR_fetch_root(FB_FUNCTION, tdbb, &window);

	// get the description of the partner index

	index_desc partner_idx;
	if (!BTR_description(tdbb, getPermanent(partner_relation), root, &partner_idx, index_id))
	{
		CCH_RELEASE(tdbb, &window);
		BUGCHECK(175);			// msg 175 partner index description not found
	}

	fb_assert(!(idx->idx_flags & idx_condition));
	fb_assert(!(partner_idx.idx_flags & idx_condition));

	bool starting = false;
	USHORT segment;

	if (!(partner_idx.idx_flags & idx_unique))
	{
		const index_desc::idx_repeat* idx_desc = partner_idx.idx_rpt;
		for (segment = 0; segment < partner_idx.idx_count; ++segment, ++idx_desc)
		{
			if (idx_desc->idx_itype >= idx_first_intl_string)
			{
				TextType* textType = INTL_texttype_lookup(tdbb, INTL_INDEX_TO_TEXT(idx_desc->idx_itype));

				if (textType->getFlags() & TEXTTYPE_SEPARATE_UNIQUE)
				{
					starting = true;
					++segment;
					break;
				}
			}
		}
	}
	else
		segment = idx->idx_count;

	// get the key in the original index
	// AB: Fake the index to be an unique index, because the INTL makes
	// different keys depending on unique index or not.
	// The key build should be exactly the same as stored in the
	// unique index, because a comparison is done on both keys.
	index_desc tmpIndex = *idx;
	// ASF: Was incorrect to verify broken foreign keys.
	// Should not use an unique key to search a non-unique index.
	// tmpIndex.idx_flags |= idx_unique;
	tmpIndex.idx_flags = (tmpIndex.idx_flags & ~idx_unique) | (partner_idx.idx_flags & idx_unique);

	// hvlad: The same about descending flag, it should be the same as in the partner index.
	tmpIndex.idx_flags = (tmpIndex.idx_flags & ~idx_descending) | (partner_idx.idx_flags & idx_descending);

	const auto keyType = starting ? INTL_KEY_PARTIAL :
		(tmpIndex.idx_flags & idx_unique) ? INTL_KEY_UNIQUE : INTL_KEY_SORT;

	IndexKey key(tdbb, relation, &tmpIndex, keyType, segment);
	auto result = key.compose(record);

	CCH_RELEASE(tdbb, &window);

	// now check for current duplicates

	if (result == idx_e_ok)
	{
		// fill out a retrieval block for the purpose of
		// generating a bitmap of duplicate records

		IndexRetrieval retrieval(partner_relation, &partner_idx, segment, key);
		retrieval.irb_generic = irb_equality | (starting ? irb_starting : 0);

		if (starting && segment < partner_idx.idx_count)
			retrieval.irb_generic |= irb_partial;

		if (partner_idx.idx_flags & idx_descending)
			retrieval.irb_generic |= irb_descending;

		RecordBitmap bm(*tdbb->getDefaultPool());
		RecordBitmap* bitmap = &bm;
		BTR_evaluate(tdbb, &retrieval, &bitmap, NULL);

		// if there is a bitmap, it means duplicates were found

		if (bitmap->getFirst())
		{
			index_insertion insertion;
			insertion.iib_descriptor = &partner_idx;
			insertion.iib_relation = partner_relation;
			insertion.iib_number.setValue(BOF_NUMBER);
			insertion.iib_duplicates = bitmap;
			insertion.iib_transaction = transaction;
			insertion.iib_btr_level = 0;

			result = check_duplicates(tdbb, record, idx, &insertion, relation);
			if (idx->idx_flags & (idx_primary | idx_unique))
				result = result ? idx_e_foreign_references_present : idx_e_ok;
			if (idx->idx_flags & idx_foreign)
				result = result ? idx_e_ok : idx_e_foreign_target_doesnt_exist;
		}
		else if (idx->idx_flags & idx_foreign)
			result = idx_e_foreign_target_doesnt_exist;
	}

	return result;
}


static bool duplicate_key(const UCHAR* record1, const UCHAR* record2, void* ifl_void)
{
/**************************************
 *
 *	d u p l i c a t e _ k e y
 *
 **************************************
 *
 * Functional description
 *	Callback routine for duplicate keys during index creation.  Just
 *	bump a counter.
 *
 **************************************/
	IndexCreation* ifl_data = static_cast<IndexCreation*>(ifl_void);
	const index_sort_record* rec1 = (index_sort_record*) (record1 + ifl_data->key_length);
	const index_sort_record* rec2 = (index_sort_record*) (record2 + ifl_data->key_length);

	if (!(rec1->isr_flags & (ISR_secondary | ISR_null)) &&
		!(rec2->isr_flags & (ISR_secondary | ISR_null)))
	{
		if (ifl_data->duplicates.exchangeAdd(1) == 0)
			ifl_data->dup_recno = rec2->isr_record_number;
	}

	return false;
}


static idx_e insert_key(thread_db* tdbb,
						jrd_rel* relation,
						Record* record,
						jrd_tra* transaction,
						WIN * window_ptr,
						index_insertion* insertion,
						IndexErrorContext& context)
{
/**************************************
 *
 *	i n s e r t _ k e y
 *
 **************************************
 *
 * Functional description
 *	Insert a key in the index.
 *	If this is a unique index, check for active duplicates.
 *	If this is a foreign key, check for duplicates in the
 *	primary key index.
 *
 **************************************/
	SET_TDBB(tdbb);

	idx_e result = idx_e_ok;
	index_desc* idx = insertion->iib_descriptor;

	// Insert the key into the index.  If the index is unique, btr will keep track of duplicates.

	const bool isComplementary = (idx->idx_flags & irt_complementary);
	const FB_UINT64 recno = insertion->iib_number.getValue();

	// Complementary index uses lower bit of record number to mark deleted nodes
	if (isComplementary)
		insertion->iib_number.setValue(recno << 1);

	insertion->iib_duplicates = NULL;
	BTR_insert(tdbb, window_ptr, insertion);

	if (isComplementary)
		insertion->iib_number.setValue(recno);

	if (insertion->iib_duplicates)
	{
		result = check_duplicates(tdbb, record, idx, insertion, NULL);
		delete insertion->iib_duplicates;
		insertion->iib_duplicates = 0;
	}

	if (result != idx_e_ok)
		return result;

	// if we are dealing with a foreign key index,
	// check for an insert into the corresponding primary key index
	if (idx->idx_flags & idx_foreign)
	{
		// Find out if there is a null segment. If there is one,
		// don't bother to check the primary key.
		if (result == idx_e_ok && insertion->iib_key->key_nulls == 0)
		{
			result = check_foreign_key(tdbb, record, insertion->iib_relation,
									   transaction, idx, context);
		}
	}

	return result;
}
