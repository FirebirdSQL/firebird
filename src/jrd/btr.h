/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		btr.h
 *	DESCRIPTION:	Index walking data structures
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
 * 2002.10.28 Sean Leyne - Code cleanup, removed obsolete "DecOSF" port
 *
 */

#ifndef JRD_BTR_H
#define JRD_BTR_H

#include <atomic>

#include "../jrd/constants.h"
#include "../common/classes/array.h"
#include "../include/fb_blk.h"

#include "../jrd/err_proto.h"    // Index error types
#include "../jrd/Resources.h"
#include "../jrd/RecordNumber.h"
#include "../jrd/sbm.h"
#include "../jrd/lck.h"
#include "../jrd/pag.h"
#include "../jrd/val.h"

struct dsc;

namespace Jrd {

class jrd_rel;
class jrd_tra;
template <typename T> class vec;
class Statement;
struct temporary_key;
class thread_db;
class BtrPageGCLock;
class Sort;
class PartitionedSort;
struct sort_key_def;
struct record_param;
struct win;

// Dependencies from/to foreign references

struct dep
{
	int dep_reference_id;
	int dep_relation;
	int dep_index;

	dep() = default;

	void clear()
	{
		dep_reference_id = -1;
	}
};

// Primary dependencies from all foreign references to relation's
// primary/unique keys

typedef Firebird::HalfStaticArray<dep, 8> PrimaryDeps;

// Foreign references to other relations' primary/unique keys

typedef Firebird::HalfStaticArray<dep, 8> ForeignRefs;


// Index descriptor block -- used to hold info from index root page

struct index_desc
{
	ULONG	idx_root;						// Index root
	float	idx_selectivity;				// selectivity of index
	MetaId	idx_id;
	USHORT	idx_flags;
	UCHAR	idx_runtime_flags;				// flags used at runtime, not stored on disk
	MetaId	idx_primary_index;				// id for primary key partner index
	MetaId	idx_primary_relation;			// id for primary key partner relation
	USHORT	idx_count;						// number of keys
	dep		idx_foreign_dep;				// foreign key partner
	ValueExprNode* idx_expression_node;		// node tree for indexed expression
	dsc		idx_expression_desc;			// descriptor for expression result
	Statement* idx_expression_statement;	// stored statement for expression evaluation
	BoolExprNode* idx_condition_node;		// node tree for index condition
	Statement* idx_condition_statement;		// stored statement for index condition
	float idx_fraction;						// fraction of keys included in the index
	UCHAR	idx_state;						// state from irt_rpt
	ULONG	idx_pg_space_id;				// page space of index pages
	// This structure should exactly match IRTD structure for current ODS
	struct idx_repeat
	{
		USHORT idx_field;					// field id
		USHORT idx_itype;					// data of field in index
		USHORT idx_length;					// data length in characters, if set (non zero)
		float idx_selectivity;				// segment selectivity
	} idx_rpt[MAX_INDEX_SEGMENTS];
};

typedef Firebird::HalfStaticArray<index_desc, 16> IndexDescList;

inline constexpr USHORT idx_invalid = USHORT(~0);		// Applies to idx_id as special value

// index types and flags

// See jrd/intl.h for notes on idx_itype and dsc_sub_type considerations
// idx_numeric .. idx_byte_array values are compatible with VMS values

inline constexpr int idx_numeric		= 0;
inline constexpr int idx_string			= 1;
// value of 2 was used in ODS < 10
inline constexpr int idx_byte_array		= 3;
inline constexpr int idx_metadata		= 4;
inline constexpr int idx_sql_date		= 5;
inline constexpr int idx_sql_time		= 6;
inline constexpr int idx_timestamp		= 7;
inline constexpr int idx_numeric2		= 8;	// Introduced for 64-bit Integer support
inline constexpr int idx_boolean		= 9;
inline constexpr int idx_decimal		= 10;
inline constexpr int idx_sql_time_tz	= 11;
inline constexpr int idx_timestamp_tz	= 12;
inline constexpr int idx_bcd			= 13;	// 128-bit Integer support

// idx_itype space for future expansion
inline constexpr int idx_first_intl_string	= 64;	// .. MAX (short) Range of computed key strings

inline constexpr int idx_offset_intl_range	= (0x7FFF + idx_first_intl_string);

// these flags match the irt_flags in ods.h

inline constexpr int idx_unique			= 0x01;
inline constexpr int idx_descending		= 0x02;
inline constexpr int idx_foreign		= 0x04;
inline constexpr int idx_primary		= 0x08;
inline constexpr int idx_expression		= 0x10;
inline constexpr int idx_condition		= 0x20;
inline constexpr int idx_complementary	= 0x40;

// these flags are for idx_runtime_flags

inline constexpr int idx_plan_dont_use	= 1;	// index is not mentioned in user-specified access plan
inline constexpr int idx_plan_navigate	= 2;	// plan specifies index to be used for ordering
inline constexpr int idx_used 			= 4;	// index was in fact selected for retrieval
inline constexpr int idx_navigate		= 8;	// index was in fact selected for navigation
inline constexpr int idx_marker			= 16;	// marker used in procedure sort_indices

// Index insertion block -- parameter block for index insertions

struct index_insertion
{
	RecordNumber iib_number;		// record number (or lower level page)
	ULONG iib_sibling;				// right sibling page
	index_desc*	iib_descriptor;		// index descriptor
	jrd_rel*	iib_relation;		// relation block
	temporary_key*	iib_key;		// varying string for insertion
	RecordBitmap* iib_duplicates;	// spare bit map of duplicates
	jrd_tra*	iib_transaction;	// insertion transaction
	BtrPageGCLock*	iib_dont_gc_lock;	// lock to prevent removal of splitted page
	UCHAR	iib_btr_level;			// target level to propagate split page to
	bool iib_removed;				// true if the key was removed from leaf level
};


// these flags are for the key_flags

inline constexpr int key_empty		= 0x01;		// Key contains empty data / empty string
inline constexpr int key_secondary	= 0x02;		// Key composed from secondary version of the record
inline constexpr int key_newver		= 0x04;		// Key composed from the new version of the record

// Temporary key block

struct temporary_mini_key
{
	USHORT key_length;
	UCHAR key_data[MAX_KEY + 1];
	UCHAR key_flags;
	USHORT key_nulls;	// bitmap of encountered null segments,
						// USHORT is enough to store MAX_INDEX_SEGMENTS bits
};

struct temporary_key : public temporary_mini_key
{
	Firebird::AutoPtr<temporary_key> key_next;	// next key (INTL_KEY_MULTI_STARTING)
};


// Index Sort Record -- fix part of sort record for index fast load

// hvlad: index_sort_record structure is stored in sort scratch file so we
// don't want to grow sort file with padding added by compiler to please
// alignment rules.
#pragma pack(1)
struct index_sort_record
{
	// RecordNumber should be at the first place, because it's used
	// for determing sort by creating index (see idx.cpp)
	SINT64 isr_record_number;
	USHORT isr_key_length;
	USHORT isr_flags;
};
#pragma pack()

inline constexpr int ISR_secondary	= 1;	// Record is secondary version
inline constexpr int ISR_null		= 2;	// Record consists of NULL values only



// Index retrieval block -- hold stuff for index retrieval

class IndexRetrieval final
{
public:
	IndexRetrieval(jrd_rel* relation, const index_desc* idx, USHORT count, temporary_key* key)
		: irb_rsc_relation(), irb_jrd_relation(relation), irb_index(idx->idx_id),
		  irb_generic(0), irb_lower_count(count), irb_upper_count(count), irb_key(key),
		  irb_name(nullptr), irb_value(nullptr), irb_list(nullptr), irb_scale(nullptr)
	{
		memcpy(&irb_desc, idx, sizeof(irb_desc));
	}

	IndexRetrieval(MemoryPool& pool, Rsc::Rel relation, const index_desc* idx,
				   const QualifiedName& name)
		: irb_rsc_relation(relation), irb_jrd_relation(nullptr), irb_index(idx->idx_id),
		  irb_generic(0), irb_lower_count(0), irb_upper_count(0), irb_key(NULL),
		  irb_name(FB_NEW_POOL(pool) QualifiedName(name)),
		  irb_value(FB_NEW_POOL(pool) ValueExprNode*[idx->idx_count * 2]),
		  irb_list(nullptr), irb_scale(nullptr)
	{
		memcpy(&irb_desc, idx, sizeof(irb_desc));
	}

	~IndexRetrieval()
	{
		delete irb_name;
		delete[] irb_value;
		delete[] irb_scale;
	}

	jrd_rel* getRelation(thread_db* tdbb) const;
	Cached::Relation* getPermRelation() const;

	index_desc irb_desc;			// Index descriptor

private:
	Rsc::Rel irb_rsc_relation;		// Relation for retrieval
	jrd_rel* irb_jrd_relation;		// when used in different contexts

public:
	USHORT irb_index;				// Index id
	USHORT irb_generic;				// Flags for generic search
	USHORT irb_lower_count;			// Number of segments for retrieval
	USHORT irb_upper_count;			// Number of segments for retrieval
	temporary_key* irb_key;			// Key for equality retrieval
	QualifiedName* irb_name;		// Index name
	ValueExprNode** irb_value;		// Matching value (for equality search)
	LookupValueList* irb_list;		// Matching values list (for IN <list>)
	SSHORT* irb_scale;				// Scale for int64/int128 key
};

// Flag values for irb_generic
inline constexpr int irb_partial	= 1;				// Partial match: not all segments or starting of key only
inline constexpr int irb_starting	= 2;				// Only compute "starting with" key for index segment
inline constexpr int irb_equality	= 4;				// Probing index for equality match
inline constexpr int irb_ignore_null_value_key  = 8;	// if lower bound is specified and upper bound unspecified,
														// ignore looking at null value keys
inline constexpr int irb_descending	= 16;				// Base index uses descending order
inline constexpr int irb_exclude_lower	= 32;			// exclude lower bound keys while scanning index
inline constexpr int irb_exclude_upper	= 64;			// exclude upper bound keys while scanning index
inline constexpr int irb_multi_starting	= 128;			// Use INTL_KEY_MULTI_STARTING
inline constexpr int irb_root_list_scan	= 256;			// Locate list items from the root
inline constexpr int irb_unique		= 512;				// Unique match (currently used only for plan output)

// Force include flags - always include appropriate key while scanning index
inline constexpr int irb_force_lower	= irb_exclude_lower;
inline constexpr int irb_force_upper	= irb_exclude_upper;

typedef Firebird::HalfStaticArray<float, 4> SelectivityList;

class BtrPageGCLock : public Lock
{
	// This class assumes that the static part of the lock key (Lock::lck_key)
	// is at least 64 bits in size

public:
	explicit BtrPageGCLock(thread_db* tdbb);
	~BtrPageGCLock();

	void disablePageGC(thread_db* tdbb, const PageNumber &page);
	void enablePageGC(thread_db* tdbb);

	// return true if lock is active
	bool isActive() const
	{
		return lck_id != 0;
	}

	static bool isPageGCAllowed(thread_db* tdbb, const PageNumber& page);

#ifdef DEBUG_LCK_LIST
	BtrPageGCLock(thread_db* tdbb, Firebird::MemoryPool* pool)
		: Lock(tdbb, PageNumber::getLockLen(), LCK_btr_dont_gc), m_pool(pool)
	{
	}

	static bool checkPool(const Lock* lock, Firebird::MemoryPool* pool)
	{
		if (!pool || !lock)
			return false;

		const Firebird::MemoryPool* pool2 = NULL;

		if (lock && (lock->lck_type == LCK_btr_dont_gc))
			pool2 = reinterpret_cast<const BtrPageGCLock*>(lock)->m_pool;

		return (pool == pool2);
	}

private:
	const Firebird::MemoryPool* m_pool;
#endif
};

// Struct used for index creation

class IdxCreationHelper;

enum class IdxCreate { AtOnce, ForRollback, Concurrently };
enum class IdxCheckDups { WhenBuild, AfterBuild };

struct IndexCreation
{
	IndexCreation(IdxCreate aMethod, jrd_rel* aRelation, index_desc* aIdx, const QualifiedName& aNname, jrd_tra* aTran) :
		createMethod(aMethod),
		relation(aRelation),
		index(aIdx),
		index_name(aNname),
		transaction(aTran)
	{}

	IdxCreate createMethod;
	IdxCheckDups checkDuplicates = IdxCheckDups::WhenBuild;
	jrd_rel* relation;
	index_desc* index;
	QualifiedName index_name;
	jrd_tra* transaction;
	PartitionedSort* sort = nullptr;
	sort_key_def* key_desc = nullptr;
	USHORT key_length = 0;
	USHORT nullIndLen = 0;

	// The first duplicate record number is also the flag checked by other workers.
	void reportDuplicate(SINT64 recordNumber) noexcept
	{
		fb_assert(recordNumber >= 0);
		SINT64 expected = BOF_NUMBER;
		m_duplicateRecord.compare_exchange_strong(expected, recordNumber, std::memory_order_relaxed);
	}

	SINT64 getDuplicateRecord() const noexcept
	{
		return m_duplicateRecord.load(std::memory_order_relaxed);
	}

	bool hasDuplicate() const noexcept
	{
		return getDuplicateRecord() != BOF_NUMBER;
	}

	bool isConcurrently() const
	{
		return createMethod == IdxCreate::Concurrently;
	}

	// concurrently helper
	IdxCreationHelper* helper = nullptr;

	void lockWrites(SSHORT wait);

private:
	std::atomic<SINT64> m_duplicateRecord{BOF_NUMBER};
};

// Class used to report any index related errors

class IndexErrorContext
{
	struct Location
	{
		jrd_rel* relation;
		USHORT indexId;
	};

public:
	IndexErrorContext(jrd_rel* relation, index_desc* index, const QualifiedName& indexName = {})
		: m_relation(relation), m_index(index), m_indexName(indexName)
	{}

	void setErrorLocation(jrd_rel* relation, USHORT indexId)
	{
		isLocationDefined = true;
		m_location.relation = relation;
		m_location.indexId = indexId;
	}

	void raise(thread_db*, idx_e, Record* = nullptr);

private:
	jrd_rel* const m_relation;
	index_desc* const m_index;
	const QualifiedName m_indexName;
	Location m_location;
	bool isLocationDefined = false;
};


// Helper classes to allow efficient evaluation of index conditions/expressions

class IndexCondition
{
public:
	IndexCondition(thread_db* tdbb, index_desc* idx);

	IndexCondition(const IndexCondition& other)
		: m_tdbb(other.m_tdbb), m_condition(other.m_condition), m_request(other.m_request)
	{}

	~IndexCondition();

	Firebird::TriState check(Record* record, idx_e* errCode = nullptr);

private:
	thread_db* const m_tdbb;
	BoolExprNode* m_condition = nullptr;
	Request* m_request = nullptr;

	Firebird::TriState evaluate(Record* record) const;
};

class IndexExpression
{
public:
	IndexExpression(thread_db* tdbb, index_desc* idx);

	IndexExpression(const IndexExpression& other)
		: m_tdbb(other.m_tdbb), m_expression(other.m_expression), m_request(other.m_request)
	{}

	~IndexExpression();

	dsc* evaluate(Record* record) const;

private:
	thread_db* const m_tdbb;
	ValueExprNode* m_expression = nullptr;
	Request* m_request = nullptr;
};

typedef Firebird::AutoPtr<IndexExpression> AutoIndexExpression;

// Index key wrapper

class IndexKey
{
public:
	IndexKey(thread_db* tdbb, jrd_rel* relation, index_desc* idx)
		: m_tdbb(tdbb), m_relation(relation), m_index(idx),
		  m_keyType((idx->idx_flags & idx_unique) ? INTL_KEY_UNIQUE : INTL_KEY_SORT),
		  m_segments(idx->idx_count), m_expression(m_localExpression)
	{
		fb_assert(m_index->idx_count);
	}

	IndexKey(thread_db* tdbb, jrd_rel* relation, index_desc* idx, AutoIndexExpression& expr)
		: m_tdbb(tdbb), m_relation(relation), m_index(idx),
		  m_keyType((idx->idx_flags & idx_unique) ? INTL_KEY_UNIQUE : INTL_KEY_SORT),
		  m_segments(idx->idx_count), m_expression(expr)
	{
		fb_assert(m_index->idx_count);
	}

	IndexKey(thread_db* tdbb, jrd_rel* relation, index_desc* idx,
			 USHORT keyType, USHORT segments)
		: m_tdbb(tdbb), m_relation(relation), m_index(idx),
		  m_keyType(keyType), m_segments(segments), m_expression(m_localExpression)
	{
		fb_assert(m_index->idx_count && m_segments && m_segments <= m_index->idx_count);
	}

	IndexKey(thread_db* tdbb, jrd_rel* relation, index_desc* idx,
			 USHORT keyType, USHORT segments, AutoIndexExpression& expr)
		: m_tdbb(tdbb), m_relation(relation), m_index(idx),
		  m_keyType(keyType), m_segments(segments), m_expression(expr)
	{
		fb_assert(m_index->idx_count && m_segments && m_segments <= m_index->idx_count);
	}

	IndexKey(const IndexKey& other)
		: m_tdbb(other.m_tdbb), m_relation(other.m_relation), m_index(other.m_index),
		  m_keyType(other.m_keyType), m_segments(other.m_segments), m_expression(other.m_expression)
	{
	}

	idx_e compose(Record* record, bool skipNewFormat = false);

	operator temporary_key*()
	{
		return &m_key;
	}

	temporary_key* operator->()
	{
		return &m_key;
	}

	bool operator==(const IndexKey& other) const
	{
		if (m_key.key_length != other.m_key.key_length)
			return false;

		return !memcmp(m_key.key_data, other.m_key.key_data, m_key.key_length);
	}

	bool operator!=(const IndexKey& other) const
	{
		if (m_key.key_length != other.m_key.key_length)
			return true;

		return memcmp(m_key.key_data, other.m_key.key_data, m_key.key_length);
	}

	// Return ordinal number of the first NULL segment
	USHORT getNullSegment() const
	{
		USHORT nulls = m_key.key_nulls;

		for (USHORT i = 0; nulls; i++)
		{
			if (nulls & 1)
				return i;

			nulls >>= 1;
		}

		return MAX_USHORT;
	}

private:
	thread_db* const m_tdbb;
	jrd_rel* const m_relation;
	index_desc* const m_index;
	const USHORT m_keyType;
	const USHORT m_segments;
	temporary_key m_key;
	AutoIndexExpression& m_expression;
	AutoIndexExpression m_localExpression;
};

// List scan iterator

class IndexScanListIterator
{
public:
	IndexScanListIterator(thread_db* tdbb, const IndexRetrieval* retrieval);

	bool isEmpty() const
	{
		return m_listValues.isEmpty();
	}

	bool getNext(thread_db* tdbb, temporary_key* lower, temporary_key* upper)
	{
		if (++m_iterator < m_listValues.end())
		{
			makeKeys(tdbb, lower, upper);
			return true;
		}

		m_iterator = nullptr;
		return false;
	}

	const ValueExprNode* const* getLowerValues() const
	{
		return m_lowerValues.begin();
	}

	const ValueExprNode* const* getUpperValues() const
	{
		return m_upperValues.begin();
	}

	SSHORT* getScale()
	{
		return m_retrieval->irb_scale;
	}

private:
	void makeKeys(thread_db* tdbb, temporary_key* lower, temporary_key* upper);

	const IndexRetrieval* const m_retrieval;
	Firebird::HalfStaticArray<const ValueExprNode*, 16> m_listValues;
	Firebird::HalfStaticArray<const ValueExprNode*, 4> m_lowerValues;
	Firebird::HalfStaticArray<const ValueExprNode*, 4> m_upperValues;
	const ValueExprNode* const* m_iterator;
	USHORT m_segno = MAX_USHORT;
};


class IndexDuplicateScanner
{
public:
	IndexDuplicateScanner(jrd_rel* relation, MetaId idxId) :
		m_relation(relation),
		m_indexId(idxId)
	{}

	~IndexDuplicateScanner();

	bool find(thread_db* tdbb, RecordBitmap& recs);

	bool checkRecord(thread_db* tdbb, record_param* rpb);

	index_desc* getIndexDesc() { return &m_index; }

private:
	jrd_rel* m_relation;
	MetaId m_indexId;

	index_desc m_index;
	bool m_initialized = false;

	Firebird::UCharBuffer m_key;					// current key value
	USHORT m_keyLength = 0;							// length of the current key value
	Firebird::AutoPtr<temporary_key> m_nullKey;		// all NULLs key

	// saved position
	ULONG m_savePage = 0;						// index leaf page number
	ULONG m_saveOffset = 0;						//   and offset of next node
	SLONG m_saveIncarnation = 0;				//   and incarnation counter
	Firebird::AutoPtr<BtrPageGCLock> m_gcLock;

	UCHAR* init(thread_db* tdbb, win* window);
	UCHAR* restorePosition(thread_db* tdbb, win* window);
	void savePosition(thread_db* tdbb, win* window, ULONG offset);
};


} //namespace Jrd

#endif // JRD_BTR_H
