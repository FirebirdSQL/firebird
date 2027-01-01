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
#include <bit>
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

// All partitions draw entries from the same pool. A full table can release
// one partition without moving live states or rereading the input. The sort
// and merge combine partials for keys that recur after a flush.
class HashAggregateStream::Table
{
	static constexpr unsigned PARTITIONS = 16;
	static constexpr unsigned BLOCK_SIZE = sizeof(USHORT) * 8;	// One bit per slot.

	struct Entry
	{
		unsigned hash;
		unsigned next;	// One-based index in a bucket chain or the free list.
	};

	struct Block
	{
		Entry entries[BLOCK_SIZE];
		USHORT used[PARTITIONS] = {};
		UCHAR* keys = nullptr;
		AggregateState* states = nullptr;

		~Block()
		{
			delete[] states;
			delete[] keys;
		}
	};

public:
	// Use the same layout for costing and reservations. Include room for
	// the block directory to double, and keep the bucket heads small when
	// only a few groups fit. Blocks themselves are allocated on demand.
	struct Layout
	{
		Layout(unsigned budget, unsigned keyLength, unsigned aggregates)
		{
			blockSize = sizeof(Block) + 2 * sizeof(Block*) + BLOCK_SIZE *
				(FB_ALIGN(keyLength, FB_ALIGNMENT) + sizeof(AggregateState) * aggregates);

			// Aim for one bucket per group up to the directory limit.
			const auto n = budget / (blockSize + PARTITIONS * sizeof(unsigned));
			buckets = static_cast<unsigned>(MAX(1u, MIN(n, 1021u)));
			const auto fixed = headSize();
			if (budget > fixed)
				capacity = static_cast<unsigned>((budget - fixed) / blockSize) * BLOCK_SIZE;
		}

		unsigned headSize() const
		{
			return PARTITIONS * buckets * sizeof(unsigned);
		}

		FB_UINT64 blockSize;
		unsigned buckets;
		unsigned capacity = 0;
	};

	Table(thread_db* tdbb, RecordBuffer* buffer, const MapNode& map, unsigned budget)
		: pool(*tdbb->getDefaultPool()), dbb(tdbb->getDatabase()),
		  output(buffer), sources(map.sourceList), aggregates(sources.getCount()),
		  keyLength(output->getTempRecord()->getLength() - aggregates * sizeof(AggregateState::Partial)),
		  stride(FB_ALIGN(keyLength, FB_ALIGNMENT)), layout(budget, keyLength, aggregates), blocks(pool)
	{}

	~Table()
	{
		for (auto block : blocks)
			delete block;
		delete[] heads;
		if (reserved)
			dbb->decTempCacheUsage(reserved);
	}

	void add(thread_db* tdbb, Request* request, Record& row, unsigned hash)
	{
		if (!heads && !grow())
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

		const auto [block, pos] = findOrCreate(tdbb, row, hash);
		for (unsigned i = 0; i < aggregates; ++i)
			block->states[pos * aggregates + i].pass(tdbb, request);
	}

	void finish(thread_db* tdbb)
	{
		// No more insertions. Read the remaining groups in physical order.
		unsigned base = 0;
		for (auto block : blocks)
		{
			if ((base & 1023) == 0)
				JRD_reschedule(tdbb);
			base += BLOCK_SIZE;

			unsigned used = 0;
			for (const auto mask : block->used)
				used |= mask;
			while (used)
			{
				store(tdbb, block, std::countr_zero(used));
				used &= used - 1;
			}
		}
	}

private:
	struct Location
	{
		Block* block;
		unsigned pos;
	};

	Location locate(unsigned slot) const
	{
		fb_assert(slot && slot <= blocks.getCount() * BLOCK_SIZE);
		--slot;
		return {blocks[slot / BLOCK_SIZE], slot % BLOCK_SIZE};
	}

	Location findOrCreate(thread_db* tdbb, const Record& row, unsigned hash)
	{
		const unsigned id = hash % PARTITIONS;
		auto& head = heads[id * layout.buckets + (hash / PARTITIONS) % layout.buckets];
		for (unsigned slot = head; slot;)
		{
			const auto [block, pos] = locate(slot);
			const auto& entry = block->entries[pos];
			if (entry.hash == hash)
			{
				// Identical key bytes (including the null bitmap) imply equality.
				// Different bytes may still compare equal under SQL padding or collation rules.
				const auto key = block->keys + pos * stride;
				if (!memcmp(row.getData(), key, keyLength) || equalKeys(tdbb, row, key))
					return {block, pos};
			}
			slot = entry.next;
		}

		if (!freeSlot && !grow())
		{
			// Reclaim at least one partition's average share, even if
			// the incoming key belongs to a nearly empty partition.
			unsigned victim = id;
			for (unsigned i = 0; i < PARTITIONS; ++i)
			{
				if (counts[i] > counts[victim])
					victim = i;
			}
			flush(tdbb, victim);
		}

		fb_assert(freeSlot);
		const unsigned slot = freeSlot;
		const auto [block, pos] = locate(slot);
		auto& entry = block->entries[pos];
		freeSlot = entry.next;
		entry = {hash, head};
		head = slot;
		++counts[id];
		block->used[id] |= static_cast<USHORT>(1u << pos);
		memcpy(block->keys + pos * stride, row.getData(), keyLength);
		for (unsigned i = 0; i < aggregates; ++i)
			init(block->states[pos * aggregates + i], i);

		return {block, pos};
	}

	bool grow()
	{
		fb_assert(!freeSlot);
		const unsigned base = static_cast<unsigned>(blocks.getCount()) * BLOCK_SIZE;
		if (base >= layout.capacity)
			return false;

		const auto size = static_cast<FB_SIZE_T>(layout.blockSize) + (heads ? 0 : layout.headSize());
		if (!dbb->incTempCacheUsage(size))
		{
			layout.capacity = base;
			return false;
		}

		reserved += size;
		if (!heads)
			heads = FB_NEW_POOL(pool) unsigned[PARTITIONS * layout.buckets]();

		blocks.add(nullptr);
		auto block = FB_NEW_POOL(pool) Block();
		blocks.back() = block;
		block->keys = FB_NEW_POOL(pool) UCHAR[BLOCK_SIZE * stride];
		if (aggregates)
			block->states = FB_NEW_POOL(pool) AggregateState[BLOCK_SIZE * aggregates];

		// Hand out consecutive slots in key and state storage order.
		for (unsigned i = 0; i < BLOCK_SIZE - 1; ++i)
			block->entries[i].next = base + i + 2;
		block->entries[BLOCK_SIZE - 1].next = 0;
		freeSlot = base + 1;
		return true;
	}

	void init(AggregateState& state, unsigned i) const
	{
		const bool initialized = state.init(*nodeAs<AggNode>(sources[i]));
		fb_assert(initialized);
	}

	void store(thread_db* tdbb, Block* block, unsigned pos)
	{
		auto row = output->getTempRecord();
		memcpy(row->getData(), block->keys + pos * stride, keyLength);
		for (unsigned i = 0; i < aggregates; ++i)
		{
			auto& state = block->states[pos * aggregates + i];
			state.storePartial(row->getData() + keyLength + i * sizeof(AggregateState::Partial));
			state.finish();
		}
		output->store(tdbb, row);
	}

	void flush(thread_db* tdbb, unsigned id)
	{
		// The largest partition owns at least an average share of the
		// slots. Scan one mask per block, independent of the bucket order.
		unsigned base = 0;
		for (auto block : blocks)
		{
			if ((base & 1023) == 0)
				JRD_reschedule(tdbb);

			unsigned used = block->used[id];
			while (used)
			{
				const unsigned pos = std::countr_zero(used);
				store(tdbb, block, pos);
				block->entries[pos].next = freeSlot;
				freeSlot = base + pos + 1;
				used &= used - 1;
				--counts[id];
			}
			block->used[id] = 0;
			base += BLOCK_SIZE;
		}
		fb_assert(!counts[id]);
		memset(heads + id * layout.buckets, 0, layout.buckets * sizeof(unsigned));
	}

	MemoryPool& pool;
	Database* const dbb;
	RecordBuffer* const output;
	const NestValueArray& sources;
	const unsigned aggregates;
	const unsigned keyLength;
	const unsigned stride;
	Layout layout;
	FB_SIZE_T reserved = 0;
	unsigned counts[PARTITIONS] = {};
	unsigned freeSlot = 0;
	unsigned* heads = nullptr;
	Array<Block*> blocks;
};

unsigned HashAggregateStream::getBudget(FB_UINT64 cache)
{
	// Leave room for concurrent requests, partial buffers and their sorts.
	// This is an upper bound, not a reservation at prepare time.
	return static_cast<unsigned>(MIN(cache / 4, 32u * 1024 * 1024));
}

unsigned HashAggregateStream::getCapacity(unsigned budget, unsigned keyLength, unsigned aggregates)
{
	return Table::Layout(budget, keyLength, aggregates).capacity;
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
