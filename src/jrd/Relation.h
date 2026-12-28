/*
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
 *
 */

#ifndef JRD_RELATION_H
#define JRD_RELATION_H

#include "../jrd/vec.h"
#include <optional>
#include "../jrd/btr.h"
#include "../jrd/lck.h"
#include "../jrd/pag.h"
#include "../jrd/tdbb.h"
#include "../jrd/val.h"
#include "../jrd/Attachment.h"
#include "../jrd/CacheVector.h"
#include "../jrd/ExtEngineManager.h"
#include "../jrd/met_proto.h"
#include "../jrd/Resources.h"
#include "../jrd/SharedReadVector.h"
#include "../jrd/Tablespace.h"
#include "../common/classes/TriState.h"
#include "../common/sha2/sha2.h"
#include "../jrd/ods.h"

namespace Jrd
{

template <typename T> class vec;
class BoolExprNode;
class RseNode;
class StmtNode;
class jrd_fld;
class ExternalFile;
class RelationPermanent;
class jrd_rel;
class Record;

// trigger types
inline constexpr int TRIGGER_PRE_STORE		= 1;
inline constexpr int TRIGGER_POST_STORE		= 2;
inline constexpr int TRIGGER_PRE_MODIFY		= 3;
inline constexpr int TRIGGER_POST_MODIFY	= 4;
inline constexpr int TRIGGER_PRE_ERASE		= 5;
inline constexpr int TRIGGER_POST_ERASE		= 6;
inline constexpr int TRIGGER_MAX			= 7;

// trigger type prefixes
inline constexpr int TRIGGER_PRE			= 0;
inline constexpr int TRIGGER_POST			= 1;

// trigger type suffixes
inline constexpr int TRIGGER_STORE			= 1;
inline constexpr int TRIGGER_MODIFY			= 2;
inline constexpr int TRIGGER_ERASE			= 3;

// that's how trigger action types are encoded
/*
	bit 0 = TRIGGER_PRE/TRIGGER_POST flag,
	bits 1-2 = TRIGGER_STORE/TRIGGER_MODIFY/TRIGGER_ERASE (slot #1),
	bits 3-4 = TRIGGER_STORE/TRIGGER_MODIFY/TRIGGER_ERASE (slot #2),
	bits 5-6 = TRIGGER_STORE/TRIGGER_MODIFY/TRIGGER_ERASE (slot #3),
	and finally the above calculated value is decremented

example #1:
	TRIGGER_POST_ERASE =
	= ((TRIGGER_ERASE << 1) | TRIGGER_POST) - 1 =
	= ((3 << 1) | 1) - 1 =
	= 0x00000110 (6)

example #2:
	TRIGGER_PRE_STORE_MODIFY =
	= ((TRIGGER_MODIFY << 3) | (TRIGGER_STORE << 1) | TRIGGER_PRE) - 1 =
	= ((2 << 3) | (1 << 1) | 0) - 1 =
	= 0x00010001 (17)

example #3:
	TRIGGER_POST_MODIFY_ERASE_STORE =
	= ((TRIGGER_STORE << 5) | (TRIGGER_ERASE << 3) | (TRIGGER_MODIFY << 1) | TRIGGER_POST) - 1 =
	= ((1 << 5) | (3 << 3) | (2 << 1) | 1) - 1 =
	= 0x00111100 (60)
*/

// that's how trigger types are decoded
#define TRIGGER_ACTION(value, shift) \
	(((((value + 1) >> shift) & 3) << 1) | ((value + 1) & 1)) - 1

#define TRIGGER_ACTION_SLOT(value, slot) \
	TRIGGER_ACTION(value, (slot * 2 - 1) )

inline constexpr int TRIGGER_COMBINED_MAX	= 128;



// Relation trigger definition

class Trigger
{
public:
	Firebird::HalfStaticArray<UCHAR, 128> blr;			// BLR code
	Firebird::HalfStaticArray<UCHAR, 128> debugInfo;	// Debug info
	Statement* statement = nullptr;						// Compiled statement
	bool releaseInProgress = false;
	Firebird::Mutex compileMutex;
	fb_sysflag sysTrigger = fb_sysflag_user;			// See fb_sysflag in constants.h
	FB_UINT64 type = 0;					// Trigger type
	USHORT flags = 0;					// Flags as they are in RDB$TRIGGERS table
	jrd_rel* relation = nullptr;		// Trigger parent relation
	QualifiedName name;					// Trigger name
	MetaName engine;					// External engine name
	MetaName owner;						// Owner for SQL SECURITY
	Firebird::string entryPoint;		// External trigger entrypoint
	Firebird::string extBody;			// External trigger body
	Firebird::TriState ssDefiner;		// SQL SECURITY
	std::unique_ptr<ExtEngineManager::Trigger> extTrigger;	// External trigger

	MemoryPool& getPool();

	bool isActive() const;

	void compile(thread_db*);				// Ensure that trigger is compiled
	void free(thread_db*);					// Free trigger request

	explicit Trigger(MemoryPool& p)
		: blr(p), debugInfo(p), entryPoint(p), extBody(p)
	{}

	const QualifiedName& getName() const noexcept
	{
		return name;
	}
};

// Set of triggers (use separate arrays for triggers of different types)
class Triggers
{
public:
	explicit Triggers(MemoryPool& p)
		: triggers(p)
	{ }

	bool hasActive() const;
	void decompile(thread_db* tdbb);

	void addTrigger(thread_db*, Trigger* trigger)
	{
		triggers.add(trigger);
	}

	Trigger* const* begin() const
	{
		return triggers.begin();
	}

	Trigger* const* end() const
	{
		return triggers.end();
	}

	bool operator!() const
	{
		return !hasData();
	}

	operator bool() const
	{
		return hasData();
	}

	bool hasData() const
	{
		return triggers.hasData();
	}

	void release(thread_db* tdbb, bool destroy);

	static void destroy(thread_db* tdbb, Triggers* trigs);

private:
	Firebird::HalfStaticArray<Trigger*, 8> triggers;
};

class DbTriggersHeader : public Firebird::PermanentStorage
{
public:
	DbTriggersHeader(thread_db*, MemoryPool& p, MetaId& t, NoData = NoData());

	MetaId getId() const noexcept
	{
		return type;
	}

	const QualifiedName& getName() const noexcept;

	static bool destroy(thread_db* tdbb, DbTriggersHeader* trigs);
	void releaseLock(thread_db* tdbb) { }
	void reloadAst(thread_db* tdbb, TraNumber tran, bool erase) { }

private:
	MetaId type;
};

class DbTriggers final : public Triggers, public ObjectBase
{
public:
	DbTriggers(DbTriggersHeader* hdr)
		: Triggers(hdr->getPool()),
		  ObjectBase(),
		  perm(hdr)
	{ }

	static DbTriggers* create(thread_db*, MemoryPool&, DbTriggersHeader* hdr)
	{
		return FB_NEW_POOL(hdr->getPool()) DbTriggers(hdr);
	}

	static void destroy(thread_db* tdbb, DbTriggers* trigs)
	{
		Triggers::destroy(tdbb, trigs);
		delete trigs;
	}

	static const enum lck_t LOCKTYPE = LCK_dbwide_triggers;
	ScanResult scan(thread_db* tdbb, ObjectBase::Flag flags);
	static std::optional<MetaId> getIdByName(thread_db* tdbb, ExName<> name);

	ScanResult reload(thread_db* tdbb, ObjectBase::Flag flags)
	{
		return scan(tdbb, flags);
	}

	bool hash(thread_db*, Firebird::sha512&)
	{
		return true;
	}

	static const char* objectFamily(void*)
	{
		return "set of database-wide triggers on";
	}

	static ObjectType objectType() noexcept;

	void makeRequests(thread_db* tdbb) {/*!!!!!!!!!!!!!!!*/}

private:
	DbTriggersHeader* perm;

public:
	decltype(perm) getPermanent() const noexcept
	{
		return perm;
	}
};

class TrigArray
{
public:
	TrigArray(MemoryPool& p);
	Triggers& operator[](int t);
	const Triggers& operator[](int t) const;

private:
	Triggers preErase, postErase, preModify, postModify, preStore, postStore;
};


// view context block to cache view aliases

class ViewContext
{
public:
	explicit ViewContext(MemoryPool& p, const TEXT* context_name,
						 const QualifiedName& relation_name, USHORT context,
						 ViewContextType type)
	: vcx_context_name(p, context_name, fb_strlen(context_name)),
	  vcx_relation_name(relation_name),
	  vcx_context(context),
	  vcx_type(type)
	{
	}

	static USHORT generate(const ViewContext* vc) noexcept
	{
		return vc->vcx_context;
	}

	const Firebird::string vcx_context_name;
	const QualifiedName vcx_relation_name;
	const USHORT vcx_context;
	const ViewContextType vcx_type;
};

typedef Firebird::SortedArray<ViewContext*, Firebird::EmptyStorage<ViewContext*>,
		USHORT, ViewContext> ViewContexts;


class RelationPages : private Firebird::PermanentStorage
{
	friend class RelationPermanent;

	typedef SharedReadVector<ULONG, 8> PageList;

public:
	typedef FB_UINT64 InstanceId;

	// Vlad asked for this compile-time check to make sure we can contain a txn/att number here
	static_assert(sizeof(InstanceId) >= sizeof(TraNumber), "InstanceId must fit TraNumber");
	static_assert(sizeof(InstanceId) >= sizeof(AttNumber), "InstanceId must fit AttNumber");

	ULONG rel_slot_space = 0;			// lowest pointer page sequence with slot space
	ULONG rel_pri_data_space = 0;		// lowest pointer page sequence with primary data page space
	ULONG rel_sec_data_space = 0;		// lowest pointer page sequence with secondary data page space
	ULONG rel_last_free_pri_dp = 0;		// last primary data page found with space
	ULONG rel_last_free_blb_dp = 0;		// last blob data page found with space

	RelationPages() = delete;
	~RelationPages() = default;

	RelationPages(Firebird::MemoryPool& pool, ULONG pageSpaceId, InstanceId instanceId = 0)
		: Firebird::PermanentStorage(pool),
		  m_pageSpaceId(pageSpaceId),
		  m_instanceId(instanceId)
	{}

	// Identity of the current incarnation of this page set, used as the page set
	// part of the key in DataPageNumberCache. A fresh monotonic ID is assigned
	// on construction and whenever the page set is reset or reused, so entries
	// cached for a previous incarnation become unreachable in every attachment's
	// cache.

	DataPageNumberCache::PageSetId getPageSetId() const noexcept
	{
		return m_pageSetId.load(std::memory_order_relaxed);
	}

	void free(thread_db* tdbb, RelationPages*& nextFree)
	{
		Firebird::MutexLockGuard guard(m_mutex, FB_FUNCTION);

		reset(tdbb);

		m_freePages = nextFree;
		nextFree = this;
	}

	void reset(thread_db* tdbb, ULONG pageSpaceId = INVALID_PAGE_SPACE)
	{
		Firebird::MutexLockGuard guard(m_mutex, FB_FUNCTION);

		resetPageSpaceId(tdbb, pageSpaceId);

		clearPointerPages();
		m_indexRootPage = 0;

		m_dataPageCount.store(0, std::memory_order_relaxed);
		rel_slot_space = 0;
		rel_pri_data_space = 0;
		rel_sec_data_space = 0;
		rel_last_free_pri_dp = 0;
		rel_last_free_blb_dp = 0;
	}

	ULONG getPageSpaceId() const noexcept
	{
		return m_pageSpaceId;
	}

	// Ensure that at least one slot is allocated inside the page vector and
	// initialize the first pointer page slot with the given page number

	void init(ULONG pageNo)
	{
		fb_assert(pageNo);

		Firebird::MutexLockGuard guard(m_mutex, FB_FUNCTION);

		fb_assert(m_pageSpaceId != INVALID_PAGE_SPACE);

		if (!m_pointerPageCount.load(std::memory_order_relaxed))
			growPointerPages(1);

		auto accessor = m_pointerPages.writeAccessor();
		auto& value = accessor->value(0);
		fb_assert(!value || value == pageNo);
		value = pageNo;
	}

	InstanceId getInstanceId() const noexcept
	{
		return m_instanceId;
	}

	void setInstanceId(InstanceId instanceId) noexcept
	{
		m_instanceId = instanceId;
	}

	PageNumber toPageNumber(ULONG pageNo) const noexcept
	{
		fb_assert(m_pageSpaceId != INVALID_PAGE_SPACE);
		return PageNumber(m_pageSpaceId, pageNo);
	}

	bool hasIndices() const
	{
		return (m_indexRootPage != 0);
	}

	std::optional<PageNumber> getIndexRootPage()
	{
		if (!m_indexRootPage)
			return std::nullopt;

		fb_assert(m_pageSpaceId != INVALID_PAGE_SPACE);

		return PageNumber(m_pageSpaceId, m_indexRootPage);
	}

	void setIndexRootPage(ULONG indexRootPage)
	{
		fb_assert(indexRootPage);
		m_indexRootPage = indexRootPage;
	}

	void setIndexRootPage(PageNumber indexRootPage)
	{
		const auto pageNo = indexRootPage.getPageNum();
		fb_assert(indexRootPage.getPageSpaceID() == m_pageSpaceId && pageNo);

		m_indexRootPage = pageNo;
	}

	bool hasData() const noexcept
	{
		return m_pointerPageCount.load(std::memory_order_acquire) != 0;
	}

	// For callers that need only the count. Callers that also read the page
	// numbers should hold one getPointerPages() accessor instead and use the
	// getPointerPage() overload below, so one hazard pointer covers both.

	ULONG getPointerPageCount() const noexcept
	{
		return m_pointerPageCount.load(std::memory_order_acquire);
	}

	bool isKnownPage(ULONG sequence) const
	{
		return sequence < m_pointerPageCount.load(std::memory_order_acquire);
	}

	PageList::ReadAccessor getPointerPages() const
	{
		return m_pointerPages.readAccessor();
	}

	// Resolve a pointer page through an accessor the caller already holds, so
	// that a single hazard pointer covers both the count and the value lookup

	std::optional<PageNumber> getPointerPage(const PageList::ReadAccessor& pages,
											 ULONG sequence) const
	{
		if (sequence >= pages->getCount())
			return std::nullopt;

		const auto pageNo = pages->value(sequence);
		fb_assert(m_pageSpaceId != INVALID_PAGE_SPACE && pageNo);

		return PageNumber(m_pageSpaceId, pageNo);
	}

	std::optional<PageNumber> getFirstPointerPage(const PageList::ReadAccessor& pages) const
	{
		return getPointerPage(pages, 0);
	}

	std::optional<PageNumber> getLastPointerPage(const PageList::ReadAccessor& pages) const
	{
		if (const auto count = pages->getCount())
			return getPointerPage(pages, count - 1);

		return std::nullopt;
	}

	std::optional<PageNumber> getPointerPage(ULONG sequence) const
	{
		return getPointerPage(m_pointerPages.readAccessor(), sequence);
	}

	std::optional<PageNumber> getFirstPointerPage() const
	{
		return getFirstPointerPage(m_pointerPages.readAccessor());
	}

	std::optional<PageNumber> getLastPointerPage() const
	{
		return getLastPointerPage(m_pointerPages.readAccessor());
	}

	void resetPointerPages(ULONG count, const ULONG* data)
	{
		updatePointerPages(0, count, data);
	}

	void updatePointerPages(ULONG sequence, ULONG count, const ULONG* data)
	{
		Firebird::MutexLockGuard guard(m_mutex, FB_FUNCTION);

		if (sequence + count > m_pointerPageCount.load(std::memory_order_relaxed))
			growPointerPages(sequence + count);

		auto accessor = m_pointerPages.writeAccessor();

#ifdef DEV_BUILD
		for (unsigned i = 0; i < count; i++)
		{
			auto& value = accessor->value(sequence + i);
			fb_assert(!value || value == data[i]);
			fb_assert(data[i]);
			value = data[i];
		}
#else
		memcpy(accessor->begin() + sequence, data, count * sizeof(ULONG));
#endif
	}

	void setPointerPage(ULONG sequence, ULONG pageNo)
	{
		fb_assert(pageNo);

		Firebird::MutexLockGuard guard(m_mutex, FB_FUNCTION);

		if (sequence >= m_pointerPageCount.load(std::memory_order_relaxed))
			growPointerPages(sequence + 1);

		auto accessor = m_pointerPages.writeAccessor();
		auto& value = accessor->value(sequence);
		fb_assert(!value || value == pageNo);
		value = pageNo;
	}

	inline int addRef() noexcept
	{
		return ++m_useCount;
	}

	RelationPages* reuse(thread_db* tdbb, ULONG pageSpaceId, InstanceId instanceId)
	{
		fb_assert(m_useCount == 0);
		fb_assert(!m_pointerPageCount.load(std::memory_order_relaxed));  // recycled objects start empty

		resetIdentity(tdbb, pageSpaceId, instanceId);

		const auto freePages = m_freePages;
		m_freePages = nullptr;
		return freePages;
	}

	static inline InstanceId generate(const RelationPages* item) noexcept
	{
		return item->m_instanceId;
	}

	ULONG getDPNumber(thread_db* tdbb, ULONG dpSequence) const
	{
		const auto attachment = tdbb->getAttachment();
		fb_assert(attachment);

		return attachment->getDPNumberCache()->getDPNumber(getPageSetId(), dpSequence);
	}

	void setDPNumber(thread_db* tdbb, ULONG dpSequence, ULONG dpNumber) const
	{
		const auto attachment = tdbb->getAttachment();
		fb_assert(attachment);

		attachment->getDPNumberCache()->setDPNumber(getPageSetId(), dpSequence, dpNumber);
	}

	void invalidateDPNumber(thread_db* tdbb, ULONG dpSequence) const
	{
		const auto attachment = tdbb->getAttachment();
		fb_assert(attachment);

		if (const auto cache = attachment->att_dp_number_cache)
			cache->invalidateDPNumber(getPageSetId(), dpSequence);
	}

	void invalidateDPNumbers(thread_db* tdbb) const
	{
		if (m_pageSpaceId != INVALID_PAGE_SPACE)
		{
			if (const auto attachment = tdbb ? tdbb->getAttachment() : nullptr)
			{
				if (const auto cache = attachment->att_dp_number_cache)
					cache->invalidateDPNumbers(getPageSetId());
			}
		}
	}

	// Cached count of relation data pages, used by DPM_cardinality() for the
	// optimizer's row estimate. It is a heuristic, not an exact invariant.
	//
	// Invariant: equals the number of slots that are allocated (ppg_page[slot] != 0)
	// and are not flagged ppg_dp_secondary, ppg_dp_empty or ppg_dp_reserved,
	// i.e. exactly what DPM_data_pages() counts when it scans the pointer pages.
	//
	// 0 means "not computed yet": incDataPages()/decDataPages() do nothing while
	// the counter is 0, because the next scan computes the full count from the
	// pointer pages and a partial delta on an unknown base would be wrong.
	//
	// Concurrency: writers adjust the counter while holding the pointer page for
	// write, so a concurrent scan (pointer page held for read) never observes a
	// slot whose bits changed before its delta was applied. The scan publishes
	// with compare_exchange_strong(0 -> pages) and never overwrites a value
	// already published and maintained by writers.
	//
	// The published value is accurate only as of the moment each pointer page
	// was read: updates made while the scan is in flight (counter still 0) are
	// dropped, so a slot flipped after the scan passed its pointer page stays
	// missing until a reset or an underflow forces a rescan. This bounded
	// staleness is deliberate: a generation counter that retries the scan was
	// rejected to avoid livelock on continuously written relations.

	ULONG getDataPages() const noexcept
	{
		return m_dataPageCount.load(std::memory_order_relaxed);
	}

	ULONG initDataPages(ULONG pages) noexcept
	{
		if (!pages)
			return 0;

		ULONG expected = 0;
		if (m_dataPageCount.compare_exchange_strong(expected, pages, std::memory_order_relaxed))
			return pages;

		return expected;
	}

	void incDataPages(ULONG count = 1) noexcept
	{
		if (!count)
			return;

		// Zero means the counter is not calculated yet (see DPM_data_pages()),
		// so leave it untouched rather than accumulating a partial delta.
		ULONG current = m_dataPageCount.load(std::memory_order_relaxed);
		while (current)
		{
			const ULONG next = (current <= MAX_ULONG - count) ? (current + count) : 0;
			if (m_dataPageCount.compare_exchange_weak(current, next, std::memory_order_relaxed))
				break;
		}
	}

	void decDataPages(ULONG count = 1) noexcept
	{
		if (!count)
			return;

		// The cached counter may be less than the number of released pages;
		// reset it to 0 in that case so it is recalculated on demand.
		ULONG current = m_dataPageCount.load(std::memory_order_relaxed);
		while (current)
		{
			const ULONG next = (current > count) ? (current - count) : 0;
			if (m_dataPageCount.compare_exchange_weak(current, next, std::memory_order_relaxed))
				break;
		}
	}

private:
	ULONG m_pageSpaceId;
	InstanceId m_instanceId; // 0 or att_attachment_id or tra_number

	// Process-wide monotonic identifier of the current incarnation of this page set,
	// refreshed whenever the page set is reset or reused. Atomic so that lock-free
	// readers in getDPNumber()/setDPNumber() cannot race with reset().

	static inline std::atomic<DataPageNumberCache::PageSetId> g_nextPageSetId = 0;
	std::atomic<DataPageNumberCache::PageSetId> m_pageSetId{generatePageSetId()};

	static DataPageNumberCache::PageSetId generatePageSetId() noexcept
	{
		return g_nextPageSetId.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	PageList m_pointerPages;
	std::atomic<ULONG> m_pointerPageCount = 0;
	std::atomic<ULONG> m_dataPageCount = 0;	// cached count of non-empty primary data pages (0 = not computed)
	ULONG m_indexRootPage = 0;
	RelationPages* m_freePages = nullptr;
	std::atomic<int> m_useCount = 0;
	Firebird::Mutex m_mutex;

	// These helpers update the page-set identity when the page set is reset or recycled,
	// assigning a fresh m_pageSetId so that entries cached for its previous incarnation
	// become unreachable.
	//
	// setInstanceId() is intentionally excluded: retainPages() preserves the existing
	// physical pages across a retaining commit.

	void resetIdentity(thread_db* tdbb, ULONG pageSpaceId, InstanceId instanceId) noexcept
	{
		invalidateDPNumbers(tdbb);

		m_pageSpaceId = pageSpaceId;
		m_instanceId = instanceId;
		m_pageSetId.store(generatePageSetId(), std::memory_order_relaxed);
	}

	void resetPageSpaceId(thread_db* tdbb, ULONG pageSpaceId) noexcept
	{
		invalidateDPNumbers(tdbb);

		m_pageSpaceId = pageSpaceId;
		m_pageSetId.store(generatePageSetId(), std::memory_order_relaxed);
	}

	// Acquiring a SharedReadVector hazard pointer just to check for non-empty or get a count
	// is too expensive, so maintain a cheap mirror count refreshed by the pointer-page writers,
	// all of which hold m_mutex. Lock-free readers use an acquire load.
	//
	// The counter is stored only after the vector itself is updated, so a non-zero read also
	// makes the new generation visible to the reader. The actual page numbers are still read
	// through a hazard pointer.
	//
	// Callers that already hold m_mutex read the counter with a plain relaxed load: the lock
	// itself provides the acquire/release ordering, so no atomic ordering is needed there.

	void clearPointerPages()
	{
		m_pointerPageCount.store(0, std::memory_order_release);
		m_pointerPages.clear();

		fb_assert(!m_pointerPageCount.load(std::memory_order_relaxed));
		fb_assert(!m_pointerPages.readAccessor()->getCount());
	}

	void growPointerPages(FB_SIZE_T count)
	{
		// grow() never shrinks, so the new count must not be below the mirror
		fb_assert(count >= m_pointerPageCount.load(std::memory_order_relaxed));

		m_pointerPages.grow(count, true);
		m_pointerPageCount.store(count, std::memory_order_release);

		fb_assert(m_pointerPages.readAccessor()->getCount() == count);
		fb_assert(m_pointerPageCount.load(std::memory_order_relaxed) == count);
	}
};


// Index status

enum IndexStatus
{
	MET_index_active = 0,
	MET_index_inactive = 1,
	MET_index_deferred_active = 3,
	MET_index_deferred_drop = 4,
	MET_index_state_unknown = 999
};


// Index block

struct IndexCode
{
public:
	IndexCode()
	{
		expression_bid.clear();
		condition_bid.clear();
		addRef();				// first reference always comes from IndexPermanent
	}

	bid					expression_bid;
	ValueExprNode*		expression = nullptr;			// node tree for index expression
	Statement*			expression_statement = nullptr;	// statement for index expression evaluation
	dsc					expression_desc;				// descriptor for expression result

	bid					condition_bid;
	BoolExprNode*		condition = nullptr;			// node tree for index condition
	Statement*			condition_statement = nullptr;	// statement for index condition evaluation

	void addRef()
	{
		++cnt;
	}

	static void release(thread_db* tdbb, IndexCode*& code)
	{
		if (code && --code->cnt == 0)
		{
			code->releaseStatements(tdbb);
			delete code;
			code = nullptr;
		}
	}

private:
	void releaseStatements(thread_db* tdbb);
	std::atomic<int> cnt = 0;
};


class IndexPermanent : public Firebird::PermanentStorage
{
public:
	IndexPermanent(thread_db* tdbb, MemoryPool& p, MetaId id, RelationPermanent* rel)
		: PermanentStorage(p),
		  idp_relation(rel),
		  idp_id(id)
	{
	}

	~IndexPermanent()
	{ }

	static bool destroy(thread_db* tdbb, IndexPermanent* idp)
	{
		if (idp->idp_latest_code)
			IndexCode::release(tdbb, idp->idp_latest_code);
		return false;
	}

	MetaId getId() const noexcept
	{
		return idp_id;
	}

	void releaseLock(thread_db* tdbb) { }
	void reloadAst(thread_db* tdbb, TraNumber tran, bool erase);

	RelationPermanent* getRelation() noexcept
	{
		return idp_relation;
	}

	IndexCode* getCode() noexcept
	{
		return idp_latest_code;
	}

	static FB_UINT64 makeLockId(MetaId relId, MetaId indexId);
	const QualifiedName& getName();

public:
	Firebird::Mutex		idp_code_mutex;			// Delays concurrent threads till the end of code refresh

private:
	RelationPermanent*	idp_relation;
	IndexCode*			idp_latest_code = nullptr;
	MetaId				idp_id;
	TraNumber			idp_tranum = 0;
	UCHAR				idp_state = 0;		// Makes limited sense for segmented indices

	[[noreturn]] void errIndexGone();

public:
	void setState(UCHAR state) noexcept
	{
		idp_state = state;
	}

	UCHAR getState() const noexcept
	{
		return idp_state;
	}

	TraNumber getTraNum() const noexcept
	{
		return idp_tranum;
	}

	IndexCode* refreshIndexCode(thread_db* tdbb, RelationPermanent* relation,
		const Ods::index_root_page::irt_repeat* irt_desc);
	bool createIndexCode(thread_db* tdbb, RelationPermanent* relation, bid& expression, bid& condition);
	bool loadIndexCode(thread_db* tdbb, RelationPermanent* relation, IndexCode* code);
};


class IndexVersion final : public ObjectBase
{
public:
	IndexVersion(MemoryPool& p, Cached::Index* idp)
		: perm(idp)
	{}

	static IndexVersion* create(thread_db* tdbb, MemoryPool& p, Cached::Index* idp)
	{
		return FB_NEW_POOL(p) IndexVersion(p, idp);
	}

	static void destroy(thread_db* tdbb, IndexVersion* idv);

	static ObjectType objectType() noexcept
	{
		return obj_index;
	}

	ScanResult scan(thread_db* tdbb, ObjectBase::Flag flags);
	ScanResult reload(thread_db* tdbb, ObjectBase::Flag flags);
	static std::optional<MetaId> getIdByName(thread_db* tdbb, ExName<RelationPermanent*> name);
	void makeRequests(thread_db* tdbb);

	const QualifiedName& getName() const noexcept
	{
		return idv_name;
	}

	static const char* objectFamily(void*)
	{
		return "index";
	}

	QualifiedName getForeignKey() const
	{
		return idv_foreignKey;
	}

	MetaId getId() const noexcept
	{
		return perm->getId();
	}

	Cached::Index* getPermanent() const
	{
		return perm;
	}

	IndexStatus getActive()
	{
		return idv_active;
	}

	bool hash(thread_db*, Firebird::sha512& digest)
	{
		digest.process(sizeof(QualifiedName), &idv_foreignKey);
		digest.process(sizeof(idv_active), &idv_active);
		// to be done - take segments, expression & condition into an account
		return true;
	}

	void setLtt(thread_db* tdbb, const QualifiedName& name, bool unique, bool descending,
		USHORT segmentCount, bool inactive = false);
	IndexCode* lookupIndexCode(thread_db* tdbb, RelationPermanent* relation,
		const Ods::index_root_page::irt_repeat* irt_desc);
	void replaceCodeConditional(thread_db* tdbb, IndexCode* newCode);

	static const enum lck_t LOCKTYPE = LCK_idx_rescan;

private:
	Cached::Index* perm;
	IndexCode* idv_code = nullptr;
	QualifiedName idv_name;
	SSHORT idv_uniqFlag = 0;
	SSHORT idv_segmentCount = 0;
	SSHORT idv_type = 0;
	QualifiedName idv_foreignKey;					// FOREIGN RELATION NAME
	IndexStatus idv_active = MET_index_state_unknown;
};


class GCLock
{
public:
	explicit GCLock(RelationPermanent* relation)
		: m_relation(relation)
	{}

	// This guard is used by regular code to prevent online validation while
	// dead- or back- versions is removed from disk.
	class Shared
	{
	public:
		Shared(thread_db* tdbb, RelationPermanent* relation);
		~Shared();

		bool gcEnabled() const
		{
			return m_gcEnabled;
		}

	private:
		thread_db* const m_tdbb;
		RelationPermanent* const m_relation;
		bool m_gcEnabled;
	};

	// This guard is used by online validation to prevent any modifications of
	// table data while it is checked.
	class Exclusive
	{
	public:
		Exclusive(thread_db* tdbb, RelationPermanent* relation)
			: m_tdbb(tdbb), m_relation(relation)
		{}

		~Exclusive()
		{
			release();
			delete m_lock;
		}

		bool acquire(int wait);
		void release();

	private:
		thread_db* const m_tdbb;
		RelationPermanent* const m_relation;
		Lock* m_lock = nullptr;
	};

	friend Shared;
	friend Exclusive;

private:
	bool acquire(thread_db* tdbb, int wait);
	void downgrade(thread_db* tdbb);
	void enable(thread_db* tdbb, Lock* tempLock);
	bool disable(thread_db* tdbb, int wait, Lock*& tempLock);

public:
	bool checkDisabled() const
	{
		return m_flags.load(std::memory_order_acquire) & GC_disabled;
	}

	unsigned getSweepCount() const;		// violates rules of atomic counters
										// but OK for zerocheck when count can not grow
#ifdef DEV_BUILD
	enum class State {unknown, enabled, disabled};
	State isGCEnabled() const;			// violates rules of atomic counters
										// but OK for assertions
#endif //DEV_BUILD

	static int ast(void* self)
	{
		try
		{
			reinterpret_cast<GCLock*>(self)->blockingAst();
		}
		catch(const Firebird::Exception&)
		{} // no-op

		return 0;
	}

	void forcedRelease(thread_db* tdbb);

private:
	void blockingAst();
	void ensureReleased(thread_db* tdbb);

	void checkGuard(unsigned flags);

private:
	Firebird::AutoPtr<Lock> m_lock;
	RelationPermanent* const m_relation;
	std::atomic<unsigned> m_flags = 0;

	static constexpr unsigned GC_counterMask =	0x0FFFFFFF;
	static constexpr unsigned GC_guardBit =		0x10000000;
	static constexpr unsigned GC_disabled =		0x20000000;
	static constexpr unsigned GC_locked =		0x40000000;
	static constexpr unsigned GC_blocking =		0x80000000;
};


// Relation flags

inline constexpr ULONG REL_system				= 0x0001;
inline constexpr ULONG REL_get_dependencies		= 0x0002;	// New relation needs dependencies during scan
inline constexpr ULONG REL_sql_relation			= 0x0004;	// Relation defined as sql table
inline constexpr ULONG REL_check_partners		= 0x0008;	// Rescan primary dependencies and foreign references
inline constexpr ULONG REL_temp_tran			= 0x0010;	// relation is a GTT delete rows
inline constexpr ULONG REL_temp_conn			= 0x0020;	// relation is a GTT preserve rows
inline constexpr ULONG REL_virtual				= 0x0040;	// relation is virtual
inline constexpr ULONG REL_jrd_view				= 0x0080;	// relation is VIEW
inline constexpr ULONG REL_temp_gtt				= 0x0100;	// relation is a GTT
inline constexpr ULONG REL_temp_ltt				= 0x0200;	// relation is a LTT
inline constexpr ULONG REL_private				= 0x0400;	// relation is private to its package
inline constexpr ULONG REL_temp_frame			= 0x0800;	// relation data is scoped to an execution frame

// Non-versioned part of relation in cache

class RelationPermanent : public Firebird::PermanentStorage
{
	typedef CacheVector<Cached::Index, 4, RelationPermanent*> Indices;
	typedef Firebird::HalfStaticArray<Record*, 4> GCRecordList;

public:
	RelationPermanent(thread_db* tdbb, MemoryPool& p, MetaId id, NoData);
	~RelationPermanent();
	static bool destroy(thread_db* tdbb, RelationPermanent* rel);

	void reloadAst(thread_db* tdbb, TraNumber tran, bool erase)
	{
		if (erase)
			dropTempPages(tdbb);
	}

	bool useTempPages(thread_db* tdbb) const
	{
		return (isTemporary() && !(tdbb->tdbb_flags & TDBB_use_db_page_space));
	}

	RelationPages::InstanceId getInstanceId(thread_db* tdbb)
	{
		if (useTempPages(tdbb))
		{
			const auto relPages = getTempPages(tdbb, MAX_TRA_NUMBER, true);
			return relPages->getInstanceId();
		}

		return 0;
	}

	static constexpr USHORT getRelLockKeyLength() noexcept
	{
		return sizeof(ULONG) + sizeof(RelationPages::InstanceId);
	}

	void getRelLockKey(thread_db* tdbb, UCHAR* key);
	Lock* createLock(thread_db* tdbb, lck_t, bool);
	Lock* createLock(thread_db* tdbb, MemoryPool& pool, lck_t, bool);

	IndexVersion* lookup_index(thread_db* tdbb, MetaId id, ObjectBase::Flag flags);
	IndexVersion* lookup_index(thread_db* tdbb, const QualifiedName& name, ObjectBase::Flag flags);
	Cached::Index* lookupIndex(thread_db* tdbb, MetaId id, ObjectBase::Flag flags);
	Cached::Index* lookupIndex(thread_db* tdbb, const QualifiedName& name, ObjectBase::Flag flags);
	Cached::Index* ensureIndex(thread_db* tdbb, MetaId id);

	Cached::Index* newIndexVersion(thread_db* tdbb, MetaId id)
	{
		auto index = rel_indices.newVersion(tdbb, id);
		fb_assert(index);
		return index;
	}

	IndexVersion* oldIndexVersion(thread_db* tdbb, MetaId id, ObjectBase::Flag scanType)
	{
		return rel_indices.getVersioned(tdbb, id, CacheFlag::AUTOCREATE | scanType);
	}

	Cached::Index* eraseIndex(thread_db* tdbb, MetaId id)
	{
		return rel_indices.erase(tdbb, id);
	}

	Firebird::Mutex rel_scan_partners_mutex;
	Lock* rel_partners_lock = nullptr;		// partners lock

	void releaseLock(thread_db* tdbb);

private:
	GCRecordList rel_gc_records;			// records for garbage collection
	Firebird::Mutex rel_gc_records_mutex;

public:
	class PagesSnapshot : public Firebird::Array<RelationPages*>
	{
		friend class RelationPermanent;

	public:
		typedef Firebird::Array<RelationPages*> inherited;

		PagesSnapshot(thread_db* tdbb, RelationPermanent* relation)
		{
			spt_tdbb = tdbb;
			spt_relation = relation;
		}

		~PagesSnapshot()
		{
			clear();
		}

		void clear();

	private:
		thread_db* spt_tdbb;
		RelationPermanent* spt_relation;
	};

	void scanPartners(thread_db* tdbb);		// Foreign keys scan - impl. in met.epp

	bool hasData() const
	{
		return rel_name.hasData();
	}

	const QualifiedName& getName() const noexcept
	{
		return rel_name;
	}

	MetaId getId() const noexcept
	{
		return rel_id;
	}

	const QualifiedName& getSecurityName() const noexcept
	{
		return rel_security_name;
	}

	MetaName getOwnerName() const noexcept
	{
		return rel_owner_name;
	}

	ExternalFile* getExtFile() const noexcept
	{
		return rel_file;
	}

	void setExtFile(ExternalFile* f) noexcept
	{
		fb_assert(!rel_file);
		rel_file = f;
	}

	Record* getGCRecord(thread_db* tdbb, const Format* const format);

	bool isSystem() const noexcept
	{
		return rel_flags & REL_system;
	}

	bool isTemporary() const noexcept
	{
		return (rel_flags & (REL_temp_tran | REL_temp_conn | REL_temp_frame));
	}

	bool isVirtual() const noexcept
	{
		return (rel_flags & REL_virtual);
	}

	bool isView() const noexcept
	{
		return (rel_flags & REL_jrd_view);
	}

	bool isPrivate() const noexcept
	{
		return (rel_flags & REL_private);
	}

	bool isLTT() const noexcept
	{
		return (rel_flags & REL_temp_ltt);
	}

	bool isReplicating(thread_db* tdbb);

	static int partners_ast_relation(void* ast_object);

	// Relation must be updated on next use or commit
	static Cached::Relation* newVersion(thread_db* tdbb, const QualifiedName& name);

	// Page management
	RelationPages* getPages(ULONG pageSpaceId);
	RelationPages* getAttPages(thread_db* tdbb, RelationPages::InstanceId instanceId);
	RelationPages* getTempPages(thread_db* tdbb, RelationPages::InstanceId instanceId, bool allocPages);
	bool deletePages(thread_db* tdbb, RelationPages* pages);

	bool deletePages(thread_db* tdbb, RelationPages::InstanceId inst_id = MAX_TRA_NUMBER)
	{
		return deletePages(tdbb, getTempPages(tdbb, inst_id, false));
	}

	void freePages(thread_db* tdbb);
	void retainPages(thread_db* tdbb, TraNumber oldNumber, TraNumber newNumber);

	bool fillPagesSnapshot(PagesSnapshot&, const bool attachmentOnly = false);

	// Relation is in process of remove - mark it with current transaction
	void dropTempPages(thread_db* tdbb);
	void clearDropMarker(thread_db* tdbb);

	// Lists of FK partners should be updated on next update
	void checkPartners(thread_db* tdbb);

	// On commit of relation dependencies of global field to be cleaned ...
	void removeDependsFrom(const QualifiedName& globField);
	//			... will be removed
	void removeDepends(thread_db* tdbb);

	typedef SharedReadVector<Format*, 16> Formats;

private:
	Formats rel_formats;				// Known record formats
	Firebird::Mutex rel_formats_grow;	// Mutex to grow rel_formats

public:
	HazardPtr<Formats::Generation> getFormats()
	{
		return rel_formats.readAccessor();
	}

	void addFormat(Format* fmt);
	const Format* getFormat(thread_db* tdbb, USHORT );

	Indices rel_indices;				// Active indices
	QualifiedName rel_name;				// ascii relation name
	MetaId rel_id;

	MetaName rel_owner_name;			// ascii owner
	QualifiedName rel_security_name;	// security class name for relation
	std::atomic<ULONG> rel_flags;		// flags

	std::atomic<SSHORT> rel_scan_count;	// concurrent sequential scan count
	GCLock rel_gc_lock;					// garbage collection lock

	enum class Bool3State {Unknown, False, True};
	std::atomic<Bool3State>	rel_repl_state;		// replication state

	PrimaryDeps* rel_primary_dpnds = nullptr;	// foreign dependencies on this relation's primary key
	ForeignRefs* rel_foreign_refs = nullptr;	// foreign references to other relations' primary keys

private:
	ExternalFile* rel_file = nullptr;
	Firebird::Array<QualifiedName> rel_clear_deps;

	Firebird::Mutex rel_pages_mutex;

	typedef Firebird::SortedArray<
				RelationPages*,
				Firebird::EmptyStorage<RelationPages*>,
				RelationPages::InstanceId,
				RelationPages>
			RelationPagesInstances;

	RelationPagesInstances* rel_pages_inst = nullptr;
	RelationPages* rel_pages_free = nullptr;

	Firebird::Array<RelationPages*> rel_pagespaces;
};


// specialization for LTT
template <> template <>
inline FB_UINT64 CacheElement<IndexVersion, IndexPermanent>::makeId<RelationPermanent*>(MetaId id,
	RelationPermanent* rel)
{
	return IndexPermanent::makeLockId(rel->getId(), id);
}


// specialization for system relations
template <> template <>
inline FB_UINT64 CacheElement<jrd_rel, RelationPermanent>::makeId<NoData>(MetaId id, NoData)
{
	return id < USER_DEF_REL_INIT_ID ? NO_METALOCK : id;
}


// Relation block; one is created for each relation referenced
// in the database, though it is not really filled out until
// the relation is scanned

class jrd_rel final : public ObjectBase
{
	jrd_rel(const jrd_rel&) = delete;
	jrd_rel(const jrd_rel&&) = delete;

public:
	jrd_rel(MemoryPool& p, Cached::Relation* r);
	~jrd_rel();

	MemoryPool* rel_pool;

private:
	Cached::Relation* rel_perm;

public:
	USHORT rel_current_fmt = 0;					// Current format number
	const Format* rel_current_format = nullptr;	// Current record format
	USHORT rel_dbkey_length = 0;				// RDB$DBKEY length

	vec<jrd_fld*>* rel_fields = nullptr;	// vector of field blocks
	RseNode* rel_view_rse = nullptr;		// view record select expression
	ViewContexts rel_view_contexts;			// sorted array of view contexts

	TrigArray rel_triggers;

	Firebird::TriState	rel_ss_definer;

	bool hasData() const
	{
		return rel_perm->rel_name.hasData();
	}

	MetaId getId() const noexcept
	{
		return rel_perm->getId();
	}

	const QualifiedName& getName() const noexcept
	{
		return rel_perm->getName();
	}

	MemoryPool& getPool() const noexcept
	{
		return rel_perm->getPool();
	}

	ExternalFile* getExtFile() const noexcept
	{
		return rel_perm->getExtFile();
	}

	const QualifiedName& getSecurityName() const noexcept
	{
		return rel_perm->getSecurityName();
	}

	MetaName getOwnerName() const noexcept
	{
		return rel_perm->getOwnerName();
	}

	bool isTemporary() const noexcept
	{
		return rel_perm->isTemporary();
	}

	bool isLTT() const noexcept
	{
		return rel_perm->isLTT();
	}

	bool isVirtual() const noexcept
	{
		return rel_perm->isVirtual();
	}

	bool isView() const noexcept
	{
		return rel_perm->isView();
	}

	bool isPrivate() const noexcept
	{
		return rel_perm->isPrivate();
	}

	bool isSystem() const noexcept
	{
		return rel_perm->isSystem();
	}

	bool isReplicating(thread_db* tdbb)
	{
		return rel_perm->isReplicating(tdbb);
	}

	bool checkFlags(ULONG mask)
	{
		return (rel_perm->rel_flags & mask);
	}

	Record* getGCRecord(thread_db* tdbb)
	{
		return rel_perm->getGCRecord(tdbb, currentFormat(tdbb));
	}

	FB_UINT64 getTempInstanceId(thread_db* tdbb) const;

	ObjectType getObjectType() const noexcept
	{
		return isView() ? obj_view : obj_relation;
	}

	void makeRequests(thread_db* tdbb) {/*!!!!!!!!!!!!!!!*/}

	static void destroy(thread_db* tdbb, jrd_rel *rel);
	static jrd_rel* create(thread_db* tdbb, MemoryPool& p, Cached::Relation* perm);

	static const enum lck_t LOCKTYPE = LCK_rel_rescan;

	ScanResult scan(thread_db* tdbb, ObjectBase::Flag& flags);		// Scan the newly loaded relation for meta data
	static std::optional<MetaId> getIdByName(thread_db* tdbb, ExName<> name);
	ScanResult reload(thread_db* tdbb, ObjectBase::Flag& flags)
	{
		return scan(tdbb, flags);
	}

	RelationPages* getBasePages() noexcept
	{
		if (!m_basePages || m_basePages->getPageSpaceId() != m_pageSpaceId)
			m_basePages = rel_perm->getPages(m_pageSpaceId);

		fb_assert(m_basePages);
		return m_basePages;
	}

	RelationPages* getBasePages(thread_db* tdbb);

	RelationPages* getPages(thread_db* tdbb, RelationPages::InstanceId instanceId = MAX_TRA_NUMBER,
							bool allocPages = true)
	{
		if (rel_perm->useTempPages(tdbb))
		{
			const auto tempPages = rel_perm->getTempPages(tdbb, instanceId, allocPages);
			return tempPages ? tempPages : (allocPages ? getBasePages(tdbb) : nullptr);
		}

		return getBasePages(tdbb);
	}

	void deletePages(thread_db* tdbb);

	ULONG getPageSpaceId() const noexcept
	{
		return m_pageSpaceId;
	}

	void setPageSpaceId(ULONG pageSpaceId)
	{
		if (m_pageSpaceId != pageSpaceId)
		{
			m_pageSpaceId = pageSpaceId;
			m_basePages = rel_perm->getPages(pageSpaceId);
		}
	}

	std::optional<PageNumber> getIndexRootPage(thread_db* tdbb)
	{
		const auto relPages = getPages(tdbb);
		return relPages->getIndexRootPage();
	}

	bool hash(thread_db* tdbb, Firebird::sha512& digest);

	static const char* objectFamily(RelationPermanent* perm);
	static ObjectType objectType() noexcept;

	void releaseTriggers(thread_db* tdbb, bool destroy);
	const Trigger* findTrigger(const QualifiedName& trig_name) const;
	const Format* currentFormat(thread_db* tdbb);

	decltype(rel_perm) getPermanent() const
	{
		return rel_perm;
	}

private:
	ULONG m_pageSpaceId = DB_PAGE_SPACE; // Current page space
	RelationPages* m_basePages = nullptr;
};


/// class GCLock::Shared

inline GCLock::Shared::Shared(thread_db* tdbb, RelationPermanent* relation)
	: m_tdbb(tdbb),
	  m_relation(relation),
	  m_gcEnabled(m_relation->rel_gc_lock.acquire(m_tdbb, LCK_NO_WAIT))
{ }

inline GCLock::Shared::~Shared()
{
	if (m_gcEnabled)
		m_relation->rel_gc_lock.downgrade(m_tdbb);
}


/// class GCLock::Exclusive

inline bool GCLock::Exclusive::acquire(int wait)
{
	return m_relation->rel_gc_lock.disable(m_tdbb, wait, m_lock);
}

inline void GCLock::Exclusive::release()
{
	return m_relation->rel_gc_lock.enable(m_tdbb, m_lock);
}


/// class IndexVersion

inline IndexCode* IndexVersion::lookupIndexCode(thread_db* tdbb, RelationPermanent* relation,
		const Ods::index_root_page::irt_repeat* irt_desc)
{
	if ((irt_desc->getState() != perm->getState()) || (irt_desc->getTransaction() != perm->getTraNum()))
		return perm->refreshIndexCode(tdbb, relation, irt_desc);
	else
		return idv_code;
}


// Field block, one for each field in a scanned relation

inline constexpr USHORT FLD_parse_computed = 0x0001;	// computed expression is being parsed
inline constexpr USHORT FLD_not_null =		 0x0002;	// field cannot be NULL (dups fld_not_null for virtual rel)

class jrd_fld : public pool_alloc<type_fld>
{
public:
	BoolExprNode*	fld_validation;		// validation clause, if any
	BoolExprNode*	fld_not_null;		// if field cannot be NULL
	ValueExprNode*	fld_missing_value;	// missing value, if any
	ValueExprNode*	fld_computation;	// computation for virtual field
	ValueExprNode*	fld_source;			// source for view fields
	ValueExprNode*	fld_default_value;	// default value, if any
	ArrayField*	fld_array;				// array description, if array
	MetaName	fld_name;				// Field name
	MetaName	fld_security_name;		// security class name for field
	QualifiedName	fld_generator_name;	// identity generator name
	QualifiedName	fld_source_name;	// RDB%FIELD name
	QualifiedNameMetaNamePair	fld_source_rel_field;	// Relation/field source name
	std::optional<IdentityType> fld_identity_type;
	USHORT fld_length;
	USHORT fld_segment_length;
	USHORT fld_character_length;
	USHORT fld_pos;
	USHORT fld_flags;

public:
	explicit jrd_fld(MemoryPool& p)
		: fld_name(p),
		  fld_security_name(p),
		  fld_generator_name(p),
		  fld_source_rel_field(p)
	{
	}
};

}

#endif	// JRD_RELATION_H
