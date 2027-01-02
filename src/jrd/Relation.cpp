/*
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  The Original Code was created by Vlad Khorsun
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2005 Vlad Khorsun <hvlad@users.sourceforge.net>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "../jrd/Relation.h"

#include "../jrd/met.h"
#include "../jrd/tra.h"
#include "../jrd/btr_proto.h"
#include "../jrd/cch_proto.h"
#include "../jrd/dpm_proto.h"
#include "../jrd/idx_proto.h"
#include "../jrd/lck.h"
#include "../jrd/met_proto.h"
#include "../jrd/pag_proto.h"
#include "../jrd/vio_debug.h"
#include "../jrd/ext_proto.h"
#include "../jrd/dfw_proto.h"
#include "../jrd/Statement.h"
#include "../common/StatusArg.h"

// Pick up relation ids
#include "../jrd/ini.h"

using namespace Jrd;
using namespace Firebird;


//
// class GCLock
//

void GCLock::blockingAst()
{
	/****
	 SR - gc forbidden, awaiting moment to re-establish SW lock
	 SW - gc allowed, usual state
	 PW - gc allowed to the one connection only
	****/

	const auto dbb = m_lock->lck_dbb;

	AsyncContextHolder tdbb(dbb, FB_FUNCTION);

	unsigned oldFlags = m_flags.load(std::memory_order_acquire);
	do
	{
		fb_assert(oldFlags & GC_locked);
		if (!(oldFlags & GC_locked)) // work already done synchronously ?
			return;
	} while (!m_flags.compare_exchange_weak(oldFlags, oldFlags | GC_blocking,
										  std::memory_order_release, std::memory_order_acquire));

	if (oldFlags & GC_counterMask)
		return;

	if (oldFlags & GC_disabled)
	{
		// someone acquired EX lock

		fb_assert(m_lock->lck_id);
		fb_assert(m_lock->lck_physical == LCK_SR);

		LCK_release(tdbb, m_lock);
		m_flags.fetch_and(~(GC_disabled | GC_blocking | GC_locked));
	}
	else
	{
		// someone acquired PW lock

		fb_assert(m_lock->lck_id);
		fb_assert(m_lock->lck_physical == LCK_SW);

		m_flags.fetch_or(GC_disabled);
		downgrade(tdbb);
	}
}

void GCLock::checkGuard(unsigned flags)
{
	if (flags & GC_guardBit)
	{
		fatal_exception::raiseFmt
			("Overflow or underflow when changing GC lock atomic counter (guard bit set), flags %08x", flags);
	}
}

bool GCLock::acquire(thread_db* tdbb, int wait)
{
	unsigned oldFlags = m_flags.load(std::memory_order_acquire);
	for(;;)
	{
		if (oldFlags & (GC_blocking | GC_disabled))		// lock should not be obtained
			return false;

		const unsigned newFlags = oldFlags + 1;
		checkGuard(newFlags);

		if (!m_flags.compare_exchange_weak(oldFlags, newFlags, std::memory_order_release, std::memory_order_acquire))
			continue;

		if (oldFlags & GC_locked)			// lock was already taken when we checked flags
			return true;

		if (!(oldFlags & GC_counterMask))	// we must take lock
			break;

		// undefined state - someone else is taking/releasing a lock right now:
		oldFlags = m_flags.fetch_sub(1, std::memory_order_acquire);	// decrement our lock counter,
		checkGuard(oldFlags - 1);
		Thread::yield();											// wait a bit
		oldFlags = m_flags.load(std::memory_order_acquire);			// and retry
	}

	// No need to use LM for LTT
	if (m_relation->isLTT())
		return true;

	// We incremented counter from 0 to 1 - take care about lck
	if (!m_lock)
		m_lock = m_relation->createLock(tdbb, LCK_rel_gc, false);

	fb_assert(!m_lock->lck_id);

	ThreadStatusGuard temp_status(tdbb);

	bool ret;
	if (oldFlags & GC_disabled)
		ret = LCK_lock(tdbb, m_lock, LCK_SR, wait);
	else
	{
		ret = LCK_lock(tdbb, m_lock, LCK_SW, wait);
		if (ret)
		{
			m_flags.fetch_or(GC_locked);
			return true;
		}

		oldFlags = m_flags.fetch_or(GC_disabled, std::memory_order_seq_cst) | GC_disabled;
		ret = LCK_lock(tdbb, m_lock, LCK_SR, wait);
	}

	unsigned newFlags;
	do
	{
		newFlags = oldFlags - 1;
		checkGuard(newFlags);

		if (!ret)
			newFlags &= ~GC_disabled;

	} while (!m_flags.compare_exchange_weak(oldFlags, newFlags, std::memory_order_release, std::memory_order_acquire));

	return false;
}

void GCLock::downgrade(thread_db* tdbb)
{
	unsigned oldFlags = m_flags.load(std::memory_order_acquire);
	unsigned newFlags;
	do
	{
		newFlags = oldFlags - 1;
		checkGuard(newFlags);
	} while (!m_flags.compare_exchange_weak(oldFlags, newFlags, std::memory_order_release, std::memory_order_acquire));

	if ((!m_relation->isLTT()) && ((newFlags & GC_counterMask) == 0) && (newFlags & GC_blocking))
	{
		fb_assert(newFlags & GC_locked);
		fb_assert(m_lock->lck_id);
		fb_assert(m_lock->lck_physical == LCK_SW);

		LCK_downgrade(tdbb, m_lock);

		oldFlags = newFlags;
		do
		{
			newFlags = oldFlags;
			if (m_lock->lck_physical != LCK_SR)
			{
				newFlags &= ~GC_disabled;
				if (m_lock->lck_physical < LCK_SR)
					newFlags &= ~GC_locked;
			}
			else
				newFlags |= GC_disabled;

			newFlags &= ~GC_blocking;
		} while (!m_flags.compare_exchange_weak(oldFlags, newFlags, std::memory_order_release, std::memory_order_acquire));
	}
}

// violates rules of atomic counters - ok ONLY for ASSERT
unsigned GCLock::getSweepCount() const
{
	return m_flags.load(std::memory_order_relaxed) & GC_counterMask;
}

bool GCLock::disable(thread_db* tdbb, int wait, Lock*& tempLock)
{
	ThreadStatusGuard temp_status(tdbb);

	// if validation is already running - go out
	unsigned oldFlags = m_flags.load(std::memory_order_acquire);
	do {
		if (oldFlags & GC_disabled)
			return false;
	} while (m_flags.compare_exchange_weak(oldFlags, oldFlags | GC_disabled,
										   std::memory_order_release, std::memory_order_acquire));

	int sleeps = -wait * 10;
	while (m_flags.load(std::memory_order_relaxed) & GC_counterMask)
	{
		EngineCheckout cout(tdbb, FB_FUNCTION);
		Thread::sleep(100);

		if (wait < 0 && --sleeps == 0)
			break;
	}

	if (m_flags.load(std::memory_order_relaxed) & GC_counterMask)
	{
		m_flags.fetch_and(~GC_disabled);
		return false;
	}

	if (m_relation->isLTT())
		return true;

	ensureReleased(tdbb);

	// we need no AST here
	if (!tempLock)
		tempLock = m_relation->createLock(tdbb, LCK_rel_gc, true);

	const bool ret = LCK_lock(tdbb, tempLock, LCK_PW, wait);
	if (!ret)
		m_flags.fetch_and(~GC_disabled);

	return ret;
}

void GCLock::ensureReleased(thread_db* tdbb)
{
	if (!m_lock)
		return;

	unsigned oldFlags = m_flags.load(std::memory_order_acquire);
	for (;;)
	{
		if (oldFlags & GC_locked)
		{
			if (!m_flags.compare_exchange_strong(oldFlags, oldFlags & ~GC_locked,
											     std::memory_order_release, std::memory_order_acquire))
			{
				continue;
			}

			// exactly one who cleared GC_locked bit releases a lock
			LCK_release(tdbb, m_lock);
		}

		return;
	}
}

void GCLock::forcedRelease(thread_db* tdbb)
{
	m_flags.fetch_and(~GC_locked);

	if (m_lock)
		LCK_release(tdbb, m_lock);
}

void GCLock::enable(thread_db* tdbb, Lock* tempLock)
{
	if (!(tempLock && tempLock->lck_id))
		return;

	fb_assert(m_flags.load() & GC_disabled);

	ensureReleased(tdbb);

	LCK_convert(tdbb, tempLock, LCK_EX, LCK_WAIT);
	m_flags.fetch_and(~GC_disabled);

	LCK_release(tdbb, tempLock);
}

#ifdef DEV_BUILD
GCLock::State GCLock::isGCEnabled() const
{
	if (getSweepCount() || m_relation->isSystem() || m_relation->isTemporary())
		return State::enabled;

	if (m_flags & GC_disabled)
		return State::disabled;

	return State::unknown;
}
#endif //DEV_BUILD


//
// class RelationPermanent
//

RelationPermanent::RelationPermanent(thread_db* tdbb, MemoryPool& p, MetaId id, NoData)
	: PermanentStorage(p),
	  rel_gc_records(p),
	  rel_formats(/*p*/),
	  rel_indices(p, this),
	  rel_name(p),
	  rel_id(id),
	  rel_flags(REL_check_partners),
	  rel_scan_count(0),
	  rel_gc_lock(this),
	  rel_clear_deps(p),
	  rel_pagespaces(p, 1)
{
	rel_partners_lock = FB_NEW_RPT(getPool(), 0)
		Lock(tdbb, sizeof(SLONG), LCK_rel_partners, this, partners_ast_relation);
	rel_partners_lock->setKey(rel_id);
}

RelationPermanent::~RelationPermanent()
{
	fb_assert(!rel_partners_lock);

	for (const auto pages : rel_pagespaces)
		delete pages;

	// Formats are created while scanning the relation and are owned by it.
	// Versions of the relation that refer to them are destroyed before the permanent part.
	if (rel_formats.hasData())
	{
		const auto formats = rel_formats.readAccessor();
		for (FB_SIZE_T i = 0; i < formats->getCount(); ++i)
			delete formats->value(i);
	}

	delete rel_primary_dpnds;
	delete rel_foreign_refs;

	// Page sets are either active (rel_pages_inst) or recycled (rel_pages_free)
	if (rel_pages_inst)
	{
		while (rel_pages_inst->hasData())
			delete rel_pages_inst->pop();

		delete rel_pages_inst;
	}

	while (rel_pages_free)
	{
		const auto pages = rel_pages_free;
		rel_pages_free = pages->m_freePages;
		delete pages;
	}
}

bool RelationPermanent::destroy(thread_db* tdbb, RelationPermanent* rel)
{
	if (rel->rel_partners_lock)
	{
		LCK_release(tdbb, rel->rel_partners_lock);
		delete rel->rel_partners_lock;
		rel->rel_partners_lock = nullptr;
	}

	if (rel->rel_file)
	{
		rel->rel_file->release();
		delete rel->rel_file;
	}

	rel->rel_indices.cleanup(tdbb);
/*
	// delete by pool is broken, needs enhancements in CacheVector
	auto& pool = rel->getPool();
	tdbb->getDatabase()->deletePool(&pool);

	return true;*/
	return false;
}

void RelationPermanent::removeDependsFrom(const QualifiedName& globField)
{
	// rel_clear_deps is protected by new relation version,
	// already created by MET_change_fields() at this moment

	rel_clear_deps.push(globField);
}

void RelationPermanent::removeDepends(thread_db* tdbb)
{
	while (rel_clear_deps.hasData())
		MET_delete_dependencies(tdbb, rel_clear_deps.pop(), obj_computed);
}

int RelationPermanent::partners_ast_relation(void* ast_object)
{
	auto* const relation = static_cast<RelationPermanent*>(ast_object);

	try
	{
		Lock* lock = relation->rel_partners_lock;
		Database* const dbb = lock->lck_dbb;

		AsyncContextHolder tdbb(dbb, FB_FUNCTION);

		const auto oldFlags = relation->rel_flags.fetch_or(REL_check_partners);
		if (!(oldFlags & REL_check_partners))
			LCK_release(tdbb, lock);
	}
	catch (const Exception&)
	{} // no-op

	return 0;
}

Record* RelationPermanent::getGCRecord(thread_db* tdbb, const Format* const format)
{
	// Allocate from a relation's vector of garbage collect record blocks.
 	// Their scope is strictly limited to temporary usage and should never be
 	// copied to permanent record parameter blocks.

	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// Set the active flag on an inactive garbage collect record block and return it

	MutexLockGuard g(rel_gc_records_mutex, FB_FUNCTION);

	for (Record* const record : rel_gc_records)
	{
		fb_assert(record);

		if (!record->isTempActive())
		{
			// initialize record for reuse
			record->reset(format);
			record->setTempActive();
			return record;
		}
	}

	// Allocate a garbage collect record block if all are active

	Record* const record = FB_NEW_POOL(getPool()) Record(getPool(), format, true);
	rel_gc_records.add(record);
	return record;
}

void RelationPermanent::checkPartners(thread_db* tdbb)
{
	const auto oldFlags = rel_flags.fetch_or(REL_check_partners);
	if (!(oldFlags & REL_check_partners))
		LCK_release(tdbb, rel_partners_lock);

	Lock tempLock(tdbb, sizeof(SLONG), LCK_rel_partners);
	tempLock.setKey(rel_id);

	if (LCK_lock(tdbb, &tempLock, LCK_EX, LCK_WAIT))
		LCK_release(tdbb, &tempLock);
}

bool RelationPermanent::isReplicating(thread_db* tdbb)
{
	Database* const dbb = tdbb->getDatabase();
	if (!dbb->isReplicating(tdbb))
		return false;

	dbb->checkReplSetLock(tdbb);

	auto oldState = rel_repl_state.load();
	while (oldState == Bool3State::Unknown)
	{
		Bool3State state = MET_get_repl_state(tdbb, getName()) ? Bool3State::True : Bool3State::False;
		if (rel_repl_state.compare_exchange_strong(oldState, state))
		{
			oldState = state;
			break;
		}
	}

	return oldState == Bool3State::True;
}

RelationPages* RelationPermanent::getTempPages(thread_db* tdbb, RelationPages::InstanceId instanceId, bool allocPages)
{
	const auto dbb = tdbb->getDatabase();
	const auto attachment = tdbb->getAttachment();

	if (rel_flags & REL_temp_frame)
	{
		if (tdbb->tdbb_temp_frame_id)
			instanceId = tdbb->tdbb_temp_frame_id;
		else // called without a local table execution frame, maybe from OPT or CMP
			return nullptr;
	}
	else if (rel_flags & REL_temp_tran)
	{
		if (instanceId == 0 || instanceId == MAX_TRA_NUMBER)
		{
			if (tdbb->tdbb_temp_traid)
				instanceId = tdbb->tdbb_temp_traid;
			else if (tdbb->getTransaction())
				instanceId = tdbb->getTransaction()->tra_number;
			else // called without transaction, maybe from OPT or CMP ?
				return nullptr;
		}
	}
	else if (rel_flags & REL_temp_conn)
		instanceId = PAG_attachment_id(tdbb);
	else
		fb_assert(false);

	MutexLockGuard pagesGuard(rel_pages_mutex, FB_FUNCTION);

	if (!rel_pages_inst)
		rel_pages_inst = FB_NEW_POOL(getPool()) RelationPagesInstances(getPool());

	FB_SIZE_T pos;
	if (!rel_pages_inst->find(instanceId, pos))
	{
		if (!allocPages)
			return nullptr;

		const auto pageSpaceId = dbb->dbb_page_manager.getTempPageSpaceID(tdbb);

		RelationPages* newPages = rel_pages_free;
		if (!newPages)
			newPages = FB_NEW_POOL(getPool()) RelationPages(getPool(), pageSpaceId, instanceId);
		else
			rel_pages_free = newPages->reuse(tdbb, pageSpaceId, instanceId);

		newPages->addRef();

		rel_pages_inst->add(newPages);

		// create primary pointer page and index root page
		DPM_create_relation_pages(tdbb, this, newPages);

#ifdef VIO_DEBUG
		const auto firstPointerPage = pages->getPointerPage(0);
		const auto ppNumber = firstPointerPage ? firstPointerPage.value().getPageNum() : 0;
		const auto rootPage = pages->getIndexRootPage();
		const auto irpNumber = rootPage ? rootPage.value().getPageNum() : 0;

		VIO_trace(DEBUG_WRITES,
			"jrd_rel::getPages rel_id %u, inst %" UQUADFORMAT", ppp %" ULONGFORMAT", irp %" ULONGFORMAT", addr 0x%x\n",
			getId(), instanceId, ppNumber, irpNumber, newPages);
#endif

		if (rel_flags & REL_temp_frame)
			return newPages;

		// create indexes
		MemoryPool* pool = tdbb->getDefaultPool();
		const bool poolCreated = !pool;

		if (poolCreated)
			pool = dbb->createPool(false);
		Jrd::ContextPoolHolder context(tdbb, pool);

		jrd_tra* idxTran = tdbb->getTransaction();
		if (!idxTran)
			idxTran = attachment->getSysTransaction();

		const auto relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, getId(), CacheFlag::AUTOCREATE);
		fb_assert(relation);

		const auto basePages = relation->getBasePages(tdbb);

		WIN window(basePages->getPageSpaceId());
		index_desc idx;
		idx.idx_id = idx_invalid;

		Cleanup releaseIndexRoot([&] {
			if (window.win_bdb)
				CCH_RELEASE(tdbb, &window);
		});

		while (BTR_next_index(tdbb, relation, idxTran, &idx, &window, basePages))
		{
			QualifiedName idx_name;
			if (const auto idp = lookupIndex(tdbb, idx.idx_id, CacheFlag::AUTOCREATE))
				idx_name = idp->getName();

			switch (idx.idx_state)
			{
			case Ods::irt_drop:
			case Ods::irt_unused:
				continue;
			default:
				break;
			}

			idx.idx_root = 0;

			IndexCreation creation(IdxCreate::AtOnce, relation, &idx, idx_name, idxTran);
			SelectivityList selectivity(*pool);

			IDX_create_index(tdbb, creation, nullptr, selectivity);

#ifdef VIO_DEBUG
			VIO_trace(DEBUG_WRITES,
				"jrd_rel::getPages rel_id %u, inst %" UQUADFORMAT", irp %" ULONGFORMAT", idx %u, idx_root %" ULONGFORMAT", addr 0x%x\n",
				getId(),
				newPages->getInstanceId(),
				newPages->getIndexRootPage().value().getPageNum(),
				idx.idx_id,
				idx.idx_root,
				newPages);
#endif
		}

		if (poolCreated)
			dbb->deletePool(pool);

		return newPages;
	}

	const auto pages = (*rel_pages_inst)[pos];
	fb_assert(pages->getInstanceId() == instanceId);
	return pages;
}

RelationPages* RelationPermanent::getAttPages(thread_db* tdbb, RelationPages::InstanceId inst_id)
{
	fb_assert(!(rel_flags & REL_temp_tran));

	MutexLockGuard pagesGuard(rel_pages_mutex, FB_FUNCTION);

	if (!rel_pages_inst)
		return nullptr;

	FB_SIZE_T pos;
	if (!rel_pages_inst->find(inst_id, pos))
		return nullptr;

	const auto pages = (*rel_pages_inst)[pos];
	fb_assert(pages->getInstanceId() == inst_id);
	return pages;
}

bool RelationPermanent::deletePages(thread_db* tdbb, RelationPages* pages = nullptr)
{
	if (!pages || !pages->getInstanceId())
		return false;

	fb_assert(pages->m_useCount > 0);

	if (--pages->m_useCount)
		return false;

#ifdef VIO_DEBUG
	const auto firstPointerPage = pages->getFirstPointerPage();
	const auto ppNumber = firstPointerPage ? firstPointerPage.value().getPageNum() : 0;
	const auto rootPage = pages->getIndexRootPage();
	const auto irpNumber = rootPage ? rootPage.value().getPageNum() : 0;

	VIO_trace(DEBUG_WRITES,
		"jrd_rel::delPages rel_id %u, inst %" UQUADFORMAT", ppp %" ULONGFORMAT", irp %" ULONGFORMAT", addr 0x%x\n",
		getId(), pages->getInstanceId(), ppNumber, irpNumber, pages);
#endif

	{ // mutex scope
		MutexLockGuard g(rel_pages_mutex, FB_FUNCTION);

		FB_SIZE_T pos;
#ifdef DEV_BUILD
		const bool found =
#endif
			rel_pages_inst->find(pages->getInstanceId(), pos);
		fb_assert(found && ((*rel_pages_inst)[pos] == pages) );

		rel_pages_inst->remove(pos);
	}

	if (const auto rootPage = pages->getIndexRootPage())
		IDX_delete_indices(tdbb, rootPage.value(), false);

	if (pages->hasData())
		DPM_delete_relation_pages(tdbb, this, pages);

	MutexLockGuard g(rel_pages_mutex, FB_FUNCTION);

	pages->free(tdbb, rel_pages_free);
	return true;
}

void RelationPermanent::freePages(thread_db* tdbb)
{
	if (!rel_pages_inst)
		return;

	// no need in rel_pages_mutex - it's cleanup after DROP TABLE
	while (rel_pages_inst->hasData())
	{
		const auto pages = rel_pages_inst->pop();

		if (const auto rootPage = pages->getIndexRootPage())
			IDX_delete_indices(tdbb, rootPage.value(), false);

		if (pages->hasData())
			DPM_delete_relation_pages(tdbb, this, pages);

		pages->free(tdbb, rel_pages_free);
	}
}

void RelationPermanent::retainPages(thread_db* tdbb, TraNumber oldNumber, TraNumber newNumber)
{
	fb_assert(rel_flags & REL_temp_tran);
	fb_assert(oldNumber != 0);
	fb_assert(newNumber != 0);

	MutexLockGuard g(rel_pages_mutex, FB_FUNCTION);

	if (!rel_pages_inst)
		return;

	FB_SIZE_T pos;
	if (!rel_pages_inst->find(oldNumber, pos))
		return;

	RelationPages* pages = (*rel_pages_inst)[pos];
	fb_assert(pages->getInstanceId() == oldNumber);

	rel_pages_inst->remove(pos);

	pages->setInstanceId(newNumber);
	rel_pages_inst->add(pages);
}

void RelationPermanent::dropTempPages(thread_db* tdbb)
{
	if (rel_flags & REL_temp_gtt)
	{
		Database* dbb = tdbb->getDatabase();
		dbb->markForDelete(this);
	}
}

void RelationPermanent::clearDropMarker(thread_db* tdbb)
{
	if (rel_flags & REL_temp_gtt)
	{
		Database* dbb = tdbb->getDatabase();
		dbb->clearDeleteMark(this);
	}
}

bool RelationPermanent::fillPagesSnapshot(PagesSnapshot& snapshot, const bool attachmentOnly)
{
	MutexLockGuard g(rel_pages_mutex, FB_FUNCTION);

	if (!rel_pages_inst)
		return false;

	for (const auto relPages : *rel_pages_inst)
	{
			if (!attachmentOnly)
			{
				snapshot.add(relPages);
				relPages->addRef();
			}
			else if ((rel_flags & REL_temp_conn) &&
			PAG_attachment_id(snapshot.spt_tdbb) == relPages->getInstanceId())
			{
				snapshot.add(relPages);
				relPages->addRef();
			}
			else if (rel_flags & REL_temp_tran)
			{
				const jrd_tra* tran = snapshot.spt_tdbb->getAttachment()->att_transactions;
				for (; tran; tran = tran->tra_next)
				{
					if (tran->tra_number == relPages->getInstanceId())
					{
						snapshot.add(relPages);
						relPages->addRef();
					}
				}
			}
		}

	return true;
}

void RelationPermanent::PagesSnapshot::clear()
{
#ifdef DEV_BUILD
	thread_db* tdbb = NULL;
	SET_TDBB(tdbb);
	fb_assert(tdbb == spt_tdbb);
#endif

	for (FB_SIZE_T i = 0; i < getCount(); i++)
	{
		auto const relPages = (*this)[i];
		(*this)[i] = NULL;

		spt_relation->deletePages(spt_tdbb, relPages);
	}

	inherited::clear();
}

void RelationPermanent::getRelLockKey(thread_db* tdbb, UCHAR* key)
{
	const ULONG val = getId();
	memcpy(key, &val, sizeof(ULONG));
	key += sizeof(ULONG);

	const RelationPages::InstanceId inst_id = getInstanceId(tdbb);
	memcpy(key, &inst_id, sizeof(inst_id));
}

Lock* RelationPermanent::createLock(thread_db* tdbb, lck_t lckType, bool noAst)
{
	return createLock(tdbb, getPool(), lckType, noAst);
}

Lock* RelationPermanent::createLock(thread_db* tdbb, MemoryPool& pool, lck_t lckType, bool noAst)
{
	const USHORT relLockLen = getRelLockKeyLength();

	Lock* lock = FB_NEW_RPT(pool, relLockLen)
		Lock(tdbb, relLockLen, lckType, lckType == LCK_relation ? (void*)this : (void*)&rel_gc_lock);
	getRelLockKey(tdbb, lock->getKeyPtr());

	lock->lck_type = lckType;
	switch (lckType)
	{
	case LCK_relation:
		break;

	case LCK_rel_gc:
		lock->lck_ast = noAst ? nullptr : GCLock::ast;
		break;

	default:
		fb_assert(false);
	}

	return lock;
}

IndexVersion* RelationPermanent::lookup_index(thread_db* tdbb, MetaId id, ObjectBase::Flag flags)
{
	return rel_indices.getVersioned(tdbb, id, flags);
}

void IndexVersion::replaceCodeConditional(thread_db* tdbb, IndexCode* newCode)
{
	if (newCode && (newCode != idv_code))
	{
		auto* oldCode = idv_code;
		newCode->addRef();
		idv_code = newCode;
		if (oldCode)
			IndexCode::release(tdbb, oldCode);
	}
}

void IndexVersion::destroy(thread_db* tdbb, IndexVersion* idv)
{
	if (idv->idv_code)
		IndexCode::release(tdbb, idv->idv_code);
 	delete idv;
}

void IndexVersion::makeRequests(thread_db* tdbb)
{
	if (idv_code)
	{
		if (idv_code->expression_statement)
		{
			auto* req = idv_code->expression_statement->findRequest(tdbb);
			if (req)
				req->setUnused();
		}
		if (idv_code->condition_statement)
		{
			auto* req = idv_code->condition_statement->findRequest(tdbb);
			if (req)
				req->setUnused();
		}
	}
}

Cached::Index* RelationPermanent::lookupIndex(thread_db* tdbb, MetaId id, ObjectBase::Flag flags)
{
	return rel_indices.getData(tdbb, id, flags);
}

Cached::Index* RelationPermanent::ensureIndex(thread_db* tdbb, MetaId id)
{
	auto* idp = rel_indices.ensurePermanent(tdbb, id);
	fb_assert(idp);
	return idp;
}

Cached::Relation* RelationPermanent::newVersion(thread_db* tdbb, const QualifiedName& name)
{
	auto* relation = MetadataCache::getPerm<Cached::Relation>(tdbb, name, CacheFlag::MINISCAN);

	if (!relation)
	{
		auto id = jrd_rel::getIdByName(tdbb, name);
		if (id.has_value())
		{
			relation = MetadataCache::getPerm<Cached::Relation>(tdbb, id.value(), CacheFlag::MINISCAN | CacheFlag::AUTOCREATE);
			fb_assert(relation);
		}
	}

	if (relation)
	{
		relation->newVersion(tdbb);
		DFW_post_work(tdbb->getTransaction(), dfw_commit_relation, nullptr, nullptr, relation->getId());
	}

	return relation;
}

void RelationPermanent::releaseLock(thread_db* tdbb)
{
	if (rel_partners_lock)
		LCK_release(tdbb, rel_partners_lock);

	rel_gc_lock.forcedRelease(tdbb);

	for (auto* index : rel_indices)
	{
		if (index)
			index->releaseLocks(tdbb);
	}
}

void RelationPermanent::addFormat(Format* fmt)
{
	MutexLockGuard guard(rel_formats_grow, FB_FUNCTION);

	rel_formats.grow(fmt->fmt_version + 1, true);
	rel_formats.writeAccessor()->value(fmt->fmt_version) = fmt;
}

RelationPages* RelationPermanent::getPages(ULONG pageSpaceId)
{
	MutexLockGuard guard(rel_pages_mutex, FB_FUNCTION);

	for (const auto pages : rel_pagespaces)
	{
		if (pages->getPageSpaceId() == pageSpaceId)
			return pages;
	}

	rel_pagespaces.add(FB_NEW_POOL(getPool()) RelationPages(getPool(), pageSpaceId));
	return rel_pagespaces.back();
}


//
// class jrd_rel
//

jrd_rel::jrd_rel(MemoryPool& p, Cached::Relation* r)
	: rel_pool(&p),
	  rel_perm(r),
	  rel_view_contexts(p),
	  rel_triggers(p),
	  rel_ss_definer(false)
{}

jrd_rel::~jrd_rel()
{
	if (rel_fields)
	{
		for (const auto field : *rel_fields)
		{
			if (field)
			{
				delete field->fld_array;
				delete field;
			}
		}

		delete rel_fields;
	}
}

jrd_rel* jrd_rel::create(thread_db* tdbb, MemoryPool& pool, Cached::Relation* rlp)
{
	return FB_NEW_POOL(pool) jrd_rel(pool, rlp);
}

void jrd_rel::destroy(thread_db* tdbb, jrd_rel* rel)
{
    rel->releaseTriggers(tdbb, true);
	delete rel;
}

FB_UINT64 jrd_rel::getTempInstanceId(thread_db* tdbb) const
{
	return (getPermanent()->rel_flags & REL_temp_frame) ? tdbb->tdbb_temp_frame_id : 0;
}

void jrd_rel::releaseTriggers(thread_db* tdbb, bool destroy)
{
	for (int n = 1; n < TRIGGER_MAX; ++n)
		rel_triggers[n].release(tdbb, destroy);
}

RelationPages* jrd_rel::getBasePages(thread_db* tdbb)
{
	const auto relPages = getBasePages();

	if (!relPages->hasData() || !relPages->hasIndices())
		DPM_scan_pages(tdbb, rel_perm, relPages);

	Tablespace::lock(tdbb, relPages->getPageSpaceId());

	return relPages;
}

void jrd_rel::deletePages(thread_db* tdbb)
{
	DPM_delete_relation(tdbb, rel_perm, getBasePages(tdbb));
}

const char* jrd_rel::objectFamily(RelationPermanent* perm)
{
	return perm->isView() ? "view" : "table";
}

ObjectType jrd_rel::objectType() noexcept
{
	return obj_relation;
}

const Format* jrd_rel::currentFormat(thread_db* tdbb)
{
	// Get the current format for a relation. The current format is the format
 	// in which new records are to be stored.

	// dimitr:	rel_current_format may sometimes get out of sync,
	//			e.g. after DFW error raised during ALTER TABLE command.
	//			Thus it makes sense to validate it before usage and
	//			fetch the proper one if something is suspicious.

	if (rel_current_format && rel_current_format->fmt_version == rel_current_fmt)
		return rel_current_format;

	// Usually, format numbers start with one and they are present in RDB$FORMATS.
	// However, system tables have zero as their initial format and they don't have
	// any related records in RDB$FORMATS, instead their rel_formats[0] is initialized
	// directly (see ini.epp). Every other case of zero format number found for an already
	// scanned table must be catched here and investigated.
	fb_assert(rel_current_fmt || isSystem());

	if (!tdbb)
		tdbb = JRD_get_thread_data();

	rel_current_format = getPermanent()->getFormat(tdbb, rel_current_fmt);

	return rel_current_format;
}

bool jrd_rel::hash(thread_db* tdbb, sha512& digest)
{
	if (!(rel_current_fmt || isSystem()))
		return false;

	currentFormat(tdbb)->hash(digest);
	return true;
}

const Trigger* jrd_rel::findTrigger(const QualifiedName& trig_name) const
{
	for (int n = TRIGGER_PRE_STORE; n <= TRIGGER_POST_ERASE; ++n)
	{
		for (auto t : rel_triggers[n])
		{
			if (t->name == trig_name)
				return t;
		}
	}

	return nullptr;
}


//
// class IndexPermanent
//

[[noreturn]] void IndexPermanent::errIndexGone()
{
	fatal_exception::raise("Index is gone unexpectedly");
}

const QualifiedName& IndexPermanent::getName()
{
	static QualifiedName empty("");
	Cached::Index* element = static_cast<Cached::Index*>(this);
	auto* v = element->getVersioned(JRD_get_thread_data(), CacheFlag::AUTOCREATE | CacheFlag::MINISCAN);
	return v ? v->getName() : empty;
}

FB_UINT64 IndexPermanent::makeLockId(MetaId relId, MetaId indexId)
{
	if (MetadataCache::isLTT(relId))
		return ElementBase::NO_METALOCK;

	const int REL_ID_KEY_OFFSET = 16;
	return (FB_UINT64(relId) << REL_ID_KEY_OFFSET) + indexId;
}

void IndexCode::releaseStatements(thread_db* tdbb)
{
	if (expression_statement)
		expression_statement->release(tdbb);

	if (condition_statement)
		condition_statement->release(tdbb);
}

void IndexPermanent::reloadAst(thread_db* tdbb, TraNumber tran, bool erase)
{
	// we need to special handle temp tables with ON PRESERVE ROWS only
	if (erase && (idp_relation->rel_flags & REL_temp_conn))
		IDX_mark_temp(tdbb, idp_relation, idp_id, nullptr, tran);
}


//
// class Trigger
//

void Trigger::free(thread_db* tdbb)
{
	MutexLockGuard guard(compileMutex, FB_FUNCTION);

	if (releaseInProgress)
		return;

	extTrigger.reset();

	if (!statement)
		return;

	AutoSetRestore<bool> autoProgressFlag(&releaseInProgress, true);

	statement->release(tdbb);
	statement = nullptr;
}


//
// class Triggers
//

void Triggers::release(thread_db* tdbb, bool destroy)
{
	// Release a possibly null vector of triggers.
 	// If triggers are still active let someone else do the work.

	if (destroy)
	{
		Triggers::destroy(tdbb, this);
		return;
	}
}

void Triggers::destroy(thread_db* tdbb, Triggers* trigs)
{
	for (auto t : trigs->triggers)
	{
		t->free(tdbb);
		delete t;
	}

	trigs->triggers.clear();
}


//
// class TrigArray
//

TrigArray::TrigArray(MemoryPool& p)
	: preErase(p), postErase(p), preModify(p),
	  postModify(p), preStore(p), postStore(p)
{ }

Triggers& TrigArray::operator[](int t)
{
	switch(t)
	{
	case TRIGGER_PRE_STORE:
		return preStore;

	case TRIGGER_POST_STORE:
		return postStore;

	case TRIGGER_PRE_MODIFY:
		return preModify;

	case TRIGGER_POST_MODIFY:
		return postModify;

	case TRIGGER_PRE_ERASE:
		return preErase;

	case TRIGGER_POST_ERASE:
		return postErase;
		}

	fb_assert(false);
	fatal_exception::raise("Invalid trigger type");
}

const Triggers& TrigArray::operator[](int t) const
{
	switch(t)
	{
	case TRIGGER_PRE_STORE:
		return preStore;

	case TRIGGER_POST_STORE:
		return postStore;

	case TRIGGER_PRE_MODIFY:
		return preModify;

	case TRIGGER_POST_MODIFY:
		return postModify;

	case TRIGGER_PRE_ERASE:
		return preErase;

	case TRIGGER_POST_ERASE:
		return postErase;
	}

	fb_assert(false);
	fatal_exception::raise("Invalid trigger type");
}


//
// class DbTriggers
//

DbTriggersHeader::DbTriggersHeader(thread_db* tdbb, MemoryPool& p, MetaId& t, NoData)
	: Firebird::PermanentStorage(p),
	  type(t)
{ }

bool DbTriggersHeader::destroy(thread_db* tdbb, DbTriggersHeader* trigs)
{
	return false;
}

const QualifiedName& DbTriggersHeader::getName() const noexcept
{
	static const QualifiedName tnames[] = {
		QualifiedName("CONNECT"),
		QualifiedName("DISCONNECT"),
		QualifiedName("TRANSACTION START"),
		QualifiedName("TRANSACTION COMMIT"),
		QualifiedName("TRANSACTION ROLLBACK"),
		QualifiedName("DDL")
	};

	fb_assert(type < FB_NELEM(tnames));
	return tnames[type];
}

ObjectType DbTriggers::objectType() noexcept
{
	return obj_trigger;
}

void DbTriggers::makeRequests(thread_db* tdbb)
{
	for (auto* trigger : *this)
	{
		if (trigger->statement)
		{
			auto* req = trigger->statement->findRequest(tdbb);
			if (req)
				req->setUnused();
		}
	}
}
