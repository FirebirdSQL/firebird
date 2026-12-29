/*
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
 *
 *  Software distributed under the License is distributed on
 *  an "AS IS" basis, WITHOUT WARRANTY OF ANY KIND, either
 *  express or implied. See the License for the specific language
 *  governing rights and limitations under the License.
 */

#include "firebird.h"
#include "../common/classes/Hash.h"
#include "../jrd/jrd.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/intl_proto.h"
#include "../jrd/Database.h"
#include "../jrd/evl_proto.h"
#include "../jrd/req.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;


HashAggregateStream::HashAggregateStream(thread_db* tdbb, CompilerScratch* csb,
	RecordSource* next, const Format* format, const NestValueArray& keys, const MapNode& map,
	unsigned budget)
	: BufferedStream(csb, next, format),
	  m_keys(keys),
	  m_map(map),
	  m_lengths(csb->csb_pool),
	  m_budget(budget)
{
	for (unsigned i = 0; i < format->fmt_count; ++i)
	{
		const auto& desc = format->fmt_desc[i];
		USHORT length = 0;
		if (desc.isText())
		{
			length = desc.getStringLength();
			if (IS_INTL_DATA(&desc))
				length = INTL_key_length(tdbb, INTL_INDEX_TYPE(&desc), length);
			m_scratchLength = MAX(m_scratchLength, length);
		}
		m_lengths.add(length);
	}
}

bool HashAggregateStream::supportsKey(const dsc& desc)
{
	return desc.isExact() || desc.dsc_dtype == dtype_boolean ||
		(desc.isDateTime() && !desc.isDateTimeTz()) ||
		desc.dsc_dtype == dtype_text || desc.dsc_dtype == dtype_varying;
}

// All values of a key are converted to the same descriptor (including scale).
// Only hash the comparison key of a string, keeping the original for output.
unsigned HashAggregateStream::makeKey(thread_db* tdbb, Request* request, Record& row,
	UCHAR* scratch) const
{
	row.nullify();
	unsigned hash = 0;
	for (unsigned i = 0; i < m_keys.getCount(); ++i)
	{
		hash *= 16777619u;
		const auto value = EVL_expr(tdbb, request, m_keys[i]);
		if (!value)
		{
			hash ^= 0x9e3779b9u;
			continue;
		}

		auto desc = m_format->fmt_desc[i];
		desc.dsc_address = row.getData() + (IPTR) desc.dsc_address;
		MOV_move(tdbb, value, &desc, true);
		row.clearNull(i);

		if (desc.isText())
		{
			if (desc.dsc_dtype == dtype_text)
				INTL_adjust_text_descriptor(tdbb, &desc);

			const auto length = m_lengths[i];
			memset(scratch, 0, length);
			dsc key;
			key.makeText(length, desc.getTextType(), scratch);
			if (IS_INTL_DATA(&desc))
				INTL_string_to_key(tdbb, INTL_INDEX_TYPE(&desc), &desc, &key, INTL_KEY_UNIQUE);
			else
				MOV_move(tdbb, &desc, &key, true);	// pad varying strings

			hash ^= InternalHash::hash(length, scratch);
		}
		else
			hash ^= InternalHash::hash(desc.dsc_length, desc.dsc_address);
	}

	return hash;
}

bool HashAggregateStream::equalKeys(thread_db* tdbb, const Record& row, const UCHAR* other)
{
	const auto format = row.getFormat();
	for (unsigned i = 0; i < format->fmt_count; ++i)
	{
		const bool isNull = (other[i >> 3] & (1 << (i & 7))) != 0;
		if (isNull != row.isNull(i))
			return false;
		if (isNull)
			continue;

		auto left = format->fmt_desc[i];
		auto right = left;
		left.dsc_address = const_cast<UCHAR*>(row.getData()) + (IPTR) left.dsc_address;
		right.dsc_address = const_cast<UCHAR*>(other) + (IPTR) right.dsc_address;
		if (left.dsc_dtype == dtype_text)
		{
			INTL_adjust_text_descriptor(tdbb, &left);
			INTL_adjust_text_descriptor(tdbb, &right);
		}
		if (MOV_compare(tdbb, &left, &right))
			return false;
	}

	return true;
}

// A partition can be emptied independently. Its next run may contain the
// same keys again. The existing sort and merge combine all such runs before
// any group is returned. Only serialized states reach RecordBuffer/TempSpace.
class HashAggregateStream::Table
{
	static constexpr unsigned PARTITIONS = 16;
	static constexpr unsigned BUCKETS = 1021;

	struct Partition
	{
		USHORT heads[BUCKETS];		// one-based indexes within the partition
		unsigned count;
	};

	struct Entry
	{
		unsigned hash;
		USHORT next;
	};

	struct Slot
	{
		Entry entries[PARTITIONS];
		UCHAR* keys = nullptr;
		AggregateState* states = nullptr;

		~Slot()
		{
			delete[] states;
			delete[] keys;
		}
	};

public:
	// Include the slot directory (up to twice its used length while growing).
	static FB_UINT64 slotSize(unsigned keyLength, unsigned aggregates)
	{
		return sizeof(Slot) + 2 * sizeof(Slot*) + PARTITIONS *
			(FB_ALIGN(keyLength, FB_ALIGNMENT) + sizeof(AggregateState) * aggregates);
	}

	static unsigned capacityFor(unsigned budget, unsigned keyLength, unsigned aggregates)
	{
		const auto fixed = PARTITIONS * sizeof(Partition);
		if (budget <= fixed)
			return 0;

		const auto count = (budget - fixed) / slotSize(keyLength, aggregates);
		return PARTITIONS * static_cast<unsigned>(MIN(count, MAX_USHORT));
	}

	Table(thread_db* tdbb, RecordBuffer* buffer, const MapNode& map, unsigned budget)
		: pool(*tdbb->getDefaultPool()), dbb(tdbb->getDatabase()),
		  limit(budget), output(buffer), sources(map.sourceList),
		  aggregates(sources.getCount()),
		  keyLength(output->getTempRecord()->getLength() - aggregates * sizeof(AggregateState::Partial)),
		  stride(FB_ALIGN(keyLength, FB_ALIGNMENT)), slots(pool)
	{}

	~Table()
	{
		for (unsigned i = 0; i < capacity; ++i)
			delete slots[i];
		delete[] partitions;
		if (reserved)
			dbb->decTempCacheUsage(reserved);
	}

	void add(thread_db* tdbb, Request* request, Record& row, unsigned hash)
	{
		if (!capacity && !grow())
		{
			// No cache available, even for the smallest table. Pass one
			// partial per row without reopening the input or reevaluating it.
			AggregateState state;
			for (unsigned i = 0; i < aggregates; ++i)
			{
				init(state, i);
				state.pass(tdbb, request);
				state.storePartial(row.getData() + keyLength + i * sizeof(AggregateState::Partial));
				state.finish();
			}
			output->store(tdbb, &row);
			return;
		}

		const unsigned id = hash % PARTITIONS;
		auto& part = partitions[id];
		auto& head = part.heads[(hash / PARTITIONS) % BUCKETS];
		unsigned slot = head;
		while (slot)
		{
			const auto current = slots[slot - 1];
			const auto& entry = current->entries[id];
			if (entry.hash == hash && equalKeys(tdbb, row, current->keys + id * stride))
				break;
			slot = entry.next;
		}

		if (!slot)
		{
			if (part.count == capacity && !grow())
				flush(tdbb, id);

			slot = ++part.count;
			const auto current = slots[slot - 1];
			current->entries[id] = {hash, head};
			head = static_cast<USHORT>(slot);
			memcpy(current->keys + id * stride, row.getData(), keyLength);
			for (unsigned i = 0; i < aggregates; ++i)
				init(current->states[id * aggregates + i], i);
		}

		const auto states = slots[slot - 1]->states;
		for (unsigned i = 0; i < aggregates; ++i)
			states[id * aggregates + i].pass(tdbb, request);
	}

	void finish(thread_db* tdbb)
	{
		if (capacity)
		{
			for (unsigned i = 0; i < PARTITIONS; ++i)
				flush(tdbb, i);
		}
	}

private:
	// Grow all partitions by one slot at a time. Small inputs and repeated
	// correlated opens should not pay for thousands of unused states.
	bool grow()
	{
		if (capacity == MAX_USHORT || full)
			return false;

		const auto size = slotSize(keyLength, aggregates) + (capacity ? 0 : PARTITIONS * sizeof(Partition));
		if (reserved + size > limit || !dbb->incTempCacheUsage(static_cast<FB_SIZE_T>(size)))
		{
			full = true;
			return false;
		}

		reserved += static_cast<FB_SIZE_T>(size);
		if (!capacity)
			partitions = FB_NEW_POOL(pool) Partition[PARTITIONS]();

		slots.add(nullptr);
		auto slot = FB_NEW_POOL(pool) Slot();
		slots[capacity++] = slot;
		slot->keys = FB_NEW_POOL(pool) UCHAR[PARTITIONS * stride];
		if (aggregates)
			slot->states = FB_NEW_POOL(pool) AggregateState[PARTITIONS * aggregates];
		return true;
	}

	void init(AggregateState& state, unsigned i) const
	{
		const bool initialized = state.init(*nodeAs<AggNode>(sources[i]));
		fb_assert(initialized);
	}

	void flush(thread_db* tdbb, unsigned id)
	{
		JRD_reschedule(tdbb);
		auto& part = partitions[id];
		auto row = output->getTempRecord();
		for (unsigned j = 0; j < part.count; ++j)
		{
			const auto current = slots[j];
			memcpy(row->getData(), current->keys + id * stride, keyLength);
			for (unsigned i = 0; i < aggregates; ++i)
			{
				auto& state = current->states[id * aggregates + i];
				state.storePartial(row->getData() + keyLength + i * sizeof(AggregateState::Partial));
				state.finish();
			}
			output->store(tdbb, row);
		}

		part = {};
	}

	MemoryPool& pool;
	Database* const dbb;
	const FB_SIZE_T limit;
	RecordBuffer* const output;
	const NestValueArray& sources;
	const unsigned aggregates;
	const unsigned keyLength;
	const unsigned stride;
	FB_SIZE_T reserved = 0;
	unsigned capacity = 0;
	Partition* partitions = nullptr;
	Array<Slot*> slots;
	bool full = false;
};

unsigned HashAggregateStream::getBudget(FB_UINT64 cache)
{
	// Leave room for concurrent requests, partial buffers and their sorts.
	// This is an upper bound, not a reservation at prepare time.
	return static_cast<unsigned>(MIN(cache / 4, 32u * 1024 * 1024));
}

unsigned HashAggregateStream::getCapacity(unsigned budget, unsigned keyLength, unsigned aggregates)
{
	return Table::capacityFor(budget, keyLength, aggregates);
}

void HashAggregateStream::build(thread_db* tdbb, Request* request, RecordBuffer* buffer) const
{
	if (!m_next->getRecord(tdbb))
		return;

	auto& pool = *tdbb->getDefaultPool();
	Table table(tdbb, buffer, m_map, m_budget);
	Record row(pool, m_format);
	HalfStaticArray<UCHAR, 256> scratch(pool);
	scratch.resize(m_scratchLength);

	do
	{
		const auto hash = makeKey(tdbb, request, row, scratch.begin());
		table.add(tdbb, request, row, hash);
	} while (m_next->getRecord(tdbb));

	table.finish(tdbb);
}

bool HashAggregateStream::internalGetRecord(thread_db* tdbb) const
{
	JRD_reschedule(tdbb);
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	if (!(impure->irsb_flags & irsb_open))
		return false;

	const auto buffer = impure->irsb_buffer;
	if (impure->irsb_flags & irsb_mustread)
	{
		build(tdbb, request, buffer);
		impure->irsb_flags &= ~irsb_mustread;
	}

	if (!buffer->fetch(impure->irsb_position, buffer->getTempRecord()))
		return false;

	++impure->irsb_position;
	return true;
}

void HashAggregateStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "HashAggregateStream";
	planEntry.lines.add().text.printf("Hash Aggregate (partial, budget: %u bytes)", m_budget);
	planEntry.recordLength = m_format->fmt_length;
	printOptInfo(planEntry.lines);

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 1, recurse);
}
