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
#include <algorithm>
#include "../jrd/jrd.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/intl_proto.h"
#include "../jrd/Statement.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;


// The first row of the next group may already be pending. Use the completed
// group's keys, in logical order unless a physical permutation is supplied.
void GroupingOutput::emit(thread_db* tdbb, Record* record, const GroupingSetsDesc& grouping,
	unsigned occurrence, const impure_value* values, const UCHAR* positions)
{
	const auto format = record->getFormat();
	for (const auto& output : grouping.keyOutputs)
	{
		if (!grouping.contains(occurrence, output.keyId))
		{
			record->setNull(output.fieldId);
			continue;
		}

		auto from = values[positions ? positions[output.keyId] : output.keyId].vlu_desc;
		if (!from.dsc_address)
			record->setNull(output.fieldId);
		else
		{
			auto to = format->fmt_desc[output.fieldId];
			to.dsc_address = record->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, &from, &to, true);
			record->clearNull(output.fieldId);
		}
	}

	for (unsigned i = 0; i < grouping.indicators.getCount(); ++i)
	{
		const auto id = grouping.indicators[i].fieldId;
		const auto& desc = format->fmt_desc[id];
		const auto address = record->getData() + (IPTR) desc.dsc_address;
		const auto value = grouping.indicator(occurrence, i);
		if (desc.dsc_dtype == dtype_long)
			*reinterpret_cast<SLONG*>(address) = static_cast<SLONG>(value);
		else
		{
			fb_assert(desc.dsc_dtype == dtype_int64);
			*reinterpret_cast<SINT64*>(address) = value;
		}
		record->clearNull(id);
	}
}


// Choose one complete source per unique mask. A missing full set can leave
// several roots, all reading the same buffered input. Never synthesize a group.
const GroupingSetsStream::Graph* GroupingSetsStream::makeGraph(thread_db* tdbb,
	CompilerScratch* csb, const GroupingSetsDesc& grouping, const MapNode& map, const RseNode* input)
{
	const unsigned keys = grouping.keys.getCount();
	if (!keys || grouping.setCount < 2)
		return nullptr;

	for (const auto& source : map.sourceList)
	{
		const auto agg = nodeAs<AggNode>(source);
		const auto independent = agg ? agg->getIndependentAgg() : nullptr;
		if (!independent || !independent->supportsPartial())
			return nullptr;
	}

	bool subqueries;
	if (!canShareGroupInputs(tdbb, csb, grouping, map, input, subqueries))
		return nullptr;

	struct Candidate
	{
		USHORT occurrence;
		USHORT copies;
		USHORT chain;
		USHORT child;
		USHORT sibling;
		unsigned size;
	};

	auto& pool = csb->csb_pool;
	Array<Candidate> sets(pool);
	const unsigned width = (keys + 7) / 8;
	const auto mask = [&](const Candidate& set)
	{
		return grouping.masks.begin() + set.occurrence * width;
	};

	for (unsigned i = 0; i < grouping.setCount; ++i)
	{
		unsigned size = 0;
		for (unsigned k = 0; k < keys; ++k)
			size += grouping.contains(i, k);

		sets.add({static_cast<USHORT>(i), 1, MAX_USHORT, MAX_USHORT, MAX_USHORT, size});
	}

	std::sort(sets.begin(), sets.end(), [&](const Candidate& a, const Candidate& b)
	{
		if (a.size != b.size)
			return a.size > b.size;
		const int order = memcmp(mask(a), mask(b), width);
		return order ? order < 0 : a.occurrence < b.occurrence;
	});

	unsigned count = 0;
	for (const auto& set : sets)
	{
		if (count && !memcmp(mask(sets[count - 1]), mask(set), width))
			++sets[count - 1].copies;
		else
			sets[count++] = set;
	}

	// In a complete cube each immediate superset exists. Index them once
	// instead of scanning a whole level for every mask during prepare.
	// Pack the last (possibly short) byte low to preserve memcmp order.
	Array<USHORT> cube(pool);
	const auto maskNumber = [&](const Candidate& set)
	{
		const auto bits = mask(set);
		return width == 1 ? unsigned(bits[0]) : (unsigned(bits[0]) << (keys - 8)) | bits[1];
	};
	if (width <= 2 && count == (1u << keys))
	{
		cube.resize(count);
		for (unsigned i = 0; i < count; ++i)
			cube[maskNumber(sets[i])] = static_cast<USHORT>(i);
	}

	// Process each cardinality in the same mask order. Prefer extending an
	// unused chain at the nearest larger cardinality. A second child of the
	// same parent starts a new sort, so prefer a buffer already being saved.
	unsigned budget = MAX_GROUPING_SETS * 512;
	USHORT root = MAX_USHORT;
	unsigned roots = 0;
	unsigned larger = 0;
	unsigned starts[MAX_SORT_ITEMS + 1] = {};
	for (unsigned i = 0; i < count; ++i)
	{
		auto& set = sets[i];
		if (i && set.size != sets[i - 1].size)
			larger = i;
		starts[set.size] = larger;

		Candidate* parent = nullptr;
		const auto consider = [&](Candidate& candidate)
		{
			if (candidate.chain == MAX_USHORT)
			{
				parent = &candidate;
				return true;
			}

			if (!parent || candidate.child != MAX_USHORT)
				parent = &candidate;
			return false;
		};

		if (cube.hasData())
		{
			const auto number = maskNumber(set);
			for (unsigned bit = 1; bit < count; bit <<= 1)
			{
				if (!(number & bit) && consider(sets[cube[number | bit]]))
					break;
			}
		}
		else
		{
			for (unsigned end = larger; end && !parent; )
			{
				const auto begin = starts[sets[end - 1].size];
				for (unsigned j = begin; j < end; ++j)
				{
					if (!budget--)
						return nullptr;

					auto& candidate = sets[j];
					const auto a = mask(set);
					const auto b = mask(candidate);
					unsigned k = 0;
					while (k < width && !(a[k] & ~b[k]))
						++k;
					if (k != width)
						continue;

					if (consider(candidate))
						break;
				}
				end = begin;
			}
		}

		if (parent && parent->chain == MAX_USHORT)
			parent->chain = static_cast<USHORT>(i);
		else
		{
			if (!parent)
				++roots;
			auto& head = parent ? parent->child : root;
			set.sibling = head;
			head = static_cast<USHORT>(i);
		}
	}

	if (roots == grouping.setCount)
		return nullptr;

	auto graph = FB_NEW_POOL(pool) Graph(pool, map);
	graph->roots = roots;
	graph->subqueries = subqueries;
	graph->steps.ensureCapacity(count);

	// Emit the entire chain first, then its side branches from the shortest
	// prefix back to the longest. No two live buffers have the same key count.
	const auto schedule = [&](const auto& self, USHORT first, USHORT parent, unsigned depth) -> void
	{
		fb_utils::checkThreadStackDepth();
		for (auto i = first; i != MAX_USHORT; i = sets[i].sibling)
		{
			const auto& set = sets[i];
			const USHORT index = static_cast<USHORT>(graph->steps.getCount());
			graph->steps.add({set.occurrence, set.copies, parent, static_cast<UCHAR>(set.size),
				depth > 1, set.child != MAX_USHORT, set.sibling == MAX_USHORT});
			if (depth == 1)
				++graph->chains;
			graph->maxLevels = MAX(graph->maxLevels, depth);

			if (set.chain != MAX_USHORT)
				self(self, set.chain, index, depth + 1);
			if (set.child != MAX_USHORT)
			{
				++graph->buffers;
				self(self, set.child, index, 1);
			}
		}
	};
	schedule(schedule, root, MAX_USHORT, 1);

	if (map.sourceList.getCount() > Statement::MAX_REQUEST_SIZE / sizeof(AggregateState) / graph->maxLevels)
		return nullptr;

	return graph;
}


struct GroupingSetsStream::Partials
{
	Partials(MemoryPool& pool, const Graph& plan, unsigned keys)
		: graph(plan), buffers(pool)
	{
		if (graph.buffers)
			buffers.resize(keys + 1, nullptr);
		if (graph.map.sourceList.hasData())
			states = FB_NEW_POOL(pool) AggregateState[graph.maxLevels * graph.map.sourceList.getCount()];
	}

	~Partials()
	{
		while (level < end)
			closeLevel();
		for (auto buffer : buffers)
			delete buffer;
		delete[] states;
	}

	AggregateState& state(unsigned index, unsigned slot) const
	{
		return states[(index - first) * graph.map.sourceList.getCount() + slot];
	}

	// Only reopen the levels that closed on the preceding key change.
	void openLevels()
	{
		while (level > first)
		{
			--level;
			for (unsigned i = 0; i < graph.map.sourceList.getCount(); ++i)
			{
				const auto agg = nodeAs<AggNode>(graph.map.sourceList[i]);
				const bool initialized = state(level, i).init(*agg);
				fb_assert(initialized);
			}
		}
	}

	void closeLevel()
	{
		for (unsigned i = 0; i < graph.map.sourceList.getCount(); ++i)
			state(level, i).finish();
		++level;
	}

	const Graph& graph;
	Array<RecordBuffer*> buffers;	// indexed by the number of keys, not by set
	RecordBuffer* source = nullptr;
	AggregateState* states = nullptr;
	FB_UINT64 position = 0;
	unsigned first = 0;
	unsigned end = 0;
	unsigned level = 0;		// first active step in [first, end)
	unsigned common = 0;
	USHORT emitted = 0;
	bool pending = false;
};


namespace
{
	// The null bitmap and keys form the hash entry. Only the spillable row
	// also has a trailing array of pointer-free aggregate states.
	template <typename GetDesc>
	const Format* makePartialFormat(MemoryPool& pool, unsigned keys, const MapNode& map,
		GetDesc getDesc)
	{
		auto format = Format::newFormat(pool, keys);
		format->fmt_length = FLAG_BYTES(keys);
		for (unsigned i = 0; i < keys; ++i)
		{
			auto& desc = format->fmt_desc[i];
			getDesc(i, desc);
			if (desc.dsc_dtype >= dtype_aligned)
				format->fmt_length = FB_ALIGN(format->fmt_length, type_alignments[desc.dsc_dtype]);
			desc.dsc_address = (UCHAR*)(IPTR) format->fmt_length;
			format->fmt_length += desc.dsc_length;
		}
		format->fmt_length += map.sourceList.getCount() * sizeof(AggregateState::Partial);
		return format;
	}

	BufferedStream* makeInput(thread_db* tdbb, CompilerScratch* csb, RecordSource* next,
		NestValueArray& keys, const GroupingSetsStream::Graph* graph)
	{
		auto& pool = csb->csb_pool;

		// One full-key root isolates the hash table from all other masks.
		// The graph has already checked that every state can be merged.
		if (graph && graph->roots == 1 && graph->steps[0].length == keys.getCount() &&
			!csb->csb_resources->functions.hasData() && !csb->csb_resources->procedures.hasData())
		{
			bool supported = true;
			const auto format = makePartialFormat(pool, keys.getCount(), graph->map,
				[&](unsigned i, dsc& desc)
				{
					keys[i]->getDesc(tdbb, csb, &desc);
					if (!HashAggregateStream::supportsKey(desc) || !keys[i]->deterministic(tdbb))
						supported = false;
				});

			if (supported)
				return FB_NEW_POOL(pool) HashAggregateStream(tdbb, csb, next, format, keys, graph->map);
		}

		return FB_NEW_POOL(pool) BufferedStream(tdbb, csb, next, &keys);
	}
}


GroupingSetsStream::GroupingSetsStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RecordSource* next, const Graph* graph)
	: BaseAggWinStream(tdbb, csb, stream, &grouping->keys, graph ? nullptr : map, false,
		makeInput(tdbb, csb, next, grouping->keys, graph)),
	  m_grouping(*grouping),
	  m_graph(graph),
	  m_partialFormat(m_next->getPartialFormat())
{
	if (graph && graph->buffers && !m_partialFormat)
	{
		m_partialFormat = makePartialFormat(csb->csb_pool, grouping->keys.getCount(), *map,
			[&](unsigned i, dsc& desc) { desc = m_next->getProjectedDesc(i); });
	}

	m_cardinality = 0;
	for (unsigned i = 0; i < grouping->setCount; ++i)
	{
		double estimate = next->getCardinality();
		bool empty = true;
		for (unsigned k = 0; k < grouping->keys.getCount(); ++k)
		{
			if (grouping->contains(i, k))
			{
				estimate *= REDUCE_SELECTIVITY_FACTOR_EQUALITY;
				empty = false;
			}
		}

		m_cardinality += empty ? MINIMUM_CARDINALITY : MAX(estimate, MINIMUM_CARDINALITY);
	}
}

void GroupingSetsStream::internalOpen(thread_db* tdbb) const
{
	BaseAggWinStream::internalOpen(tdbb);
	const auto impure = tdbb->getRequest()->getImpure<Impure>(m_impure);
	impure->nextSet = 0;
	impure->state = STATE_EOF;
	MemoryPool& pool = *tdbb->getDefaultPool();
	impure->group = FB_NEW_POOL(pool) NestValueArray(pool);
	if (m_graph)
		impure->partials = FB_NEW_POOL(pool) Partials(pool, *m_graph, m_grouping.keys.getCount());
}

void GroupingSetsStream::close(thread_db* tdbb) const
{
	RecordStream::invalidateRecords(tdbb->getRequest());
	const auto impure = tdbb->getRequest()->getImpure<Impure>(m_impure);
	delete impure->sort;
	impure->sort = nullptr;
	delete impure->group;
	impure->group = nullptr;
	delete impure->partials;
	impure->partials = nullptr;

	BaseAggWinStream::close(tdbb);
}

void GroupingSetsStream::startChain(thread_db* tdbb, Request* request, Impure* impure) const
{
	auto& group = *impure->group;
	group.clear();
	const auto first = impure->nextSet++;
	const auto partials = impure->partials;
	if (partials)
	{
		const auto& steps = m_graph->steps;
		const auto& head = steps[first];
		fb_assert(!head.chained);
		while (impure->nextSet < steps.getCount() && steps[impure->nextSet].chained)
			++impure->nextSet;

		partials->first = first;
		partials->level = partials->end = impure->nextSet;
		partials->position = 0;
		partials->common = 0;
		partials->source = head.parent == MAX_USHORT ? nullptr :
			partials->buffers[steps[head.parent].length];
		fb_assert(head.parent == MAX_USHORT || partials->source);

		for (unsigned i = first; i < partials->end; ++i)
		{
			if (steps[i].save)
			{
				auto& buffer = partials->buffers[steps[i].length];
				fb_assert(!buffer);
				auto& pool = *tdbb->getDefaultPool();
				buffer = FB_NEW_POOL(pool) RecordBuffer(pool, m_partialFormat);
			}
		}
	}

	// Extend the shortest prefix by each difference. Build the permutation
	// only for the current sort, keeping the compiled plan linear in set count.
	const unsigned keys = m_grouping.keys.getCount();
	memset(impure->positions, MAX_UCHAR, keys);
	for (unsigned i = impure->nextSet; i > first; )
	{
		--i;
		const auto occurrence = m_graph ? m_graph->steps[i].occurrence : i;
		for (unsigned k = 0; k < keys; ++k)
		{
			if (impure->positions[k] == MAX_UCHAR && m_grouping.contains(occurrence, k))
			{
				impure->positions[k] = static_cast<UCHAR>(group.getCount());
				impure->keyIds[group.getCount()] = static_cast<UCHAR>(k);
				group.add(m_grouping.keys[k]);
			}
		}
	}

	// Only roots rewind the original input. Descendants read partial states.
	const bool rewind = first && (!partials || !partials->source);
	if (rewind)
		m_next->locate(tdbb, 0);

	impure->state = STATE_GROUPING;
	if (group.isEmpty() || (rewind && !m_next->getCount(tdbb)) ||
		(partials && partials->source && !partials->source->getCount()))
		return;

	// Sort only the active keys and a buffer position. The original values
	// (including text with a collation) stay in the shared input buffer.
	SortedStream::SortMap map(*tdbb->getDefaultPool());
	map.flags = SortedStream::FLAG_UNIQUE;
	map.items.getBuffer(group.getCount());
	map.keyItems.getBuffer(2 * group.getCount());
	for (unsigned i = 0; i < group.getCount(); ++i)
	{
		const auto keyId = impure->keyIds[i];
		map.makeKey(tdbb, i, group[i], m_next->getProjectedDesc(keyId), ORDER_ASC, NULLS_DEFAULT);
	}

	impure->positionOffset = map.keyLength;
	map.finish(map.keyLength + sizeof(FB_UINT64));

	auto& pool = request->req_sorts.getPool();
	impure->sort = FB_NEW_POOL(pool) Sort(tdbb->getDatabase(), &request->req_sorts,
		map.length, map.keyItems.getCount(), map.keyItems.getCount(), map.keyItems.begin(), nullptr, 0);

	FB_UINT64 position = 0;
	while (readInput(tdbb, impure, position))
	{
		ULONG* data = nullptr;
		impure->sort->put(tdbb, &data);
		auto bytes = reinterpret_cast<UCHAR*>(data);
		memset(bytes, 0, map.length);
		for (unsigned i = 0; i < group.getCount(); ++i)
		{
			dsc temp;
			const auto value = getGroupValue(tdbb, request, group[i], i, temp);
			map.putValue(tdbb, bytes, map.items[i], value);
		}
		memcpy(bytes + impure->positionOffset, &position, sizeof(position));
		++position;
	}
	impure->sort->sort(tdbb);
}

dsc* GroupingSetsStream::getGroupValue(thread_db* tdbb, Request* request,
	const ValueExprNode* /*node*/, unsigned index, dsc& temp) const
{
	const auto impure = request->getImpure<Impure>(m_impure);
	const auto key = impure->keyIds[index];
	if (impure->partials && impure->partials->source)
	{
		if (!EVL_field(nullptr, impure->partials->source->getTempRecord(), key, &temp))
			return nullptr;
		if (temp.dsc_dtype == dtype_text)
			INTL_adjust_text_descriptor(tdbb, &temp);
		return &temp;
	}
	return m_next->getProjectedValue(tdbb, request, key, temp);
}

// The root reads raw rows. Every other step reads the keys and unfinalized
// states of exactly one parent, using the same sort and group boundaries.
bool GroupingSetsStream::readInput(thread_db* tdbb, Impure* impure, FB_UINT64 position) const
{
	if (impure->partials && impure->partials->source)
	{
		JRD_reschedule(tdbb);
		auto source = impure->partials->source;
		return source->fetch(position, source->getTempRecord());
	}

	return m_next->getRecord(tdbb);
}

bool GroupingSetsStream::fetchRecord(thread_db* tdbb, Request* request) const
{
	const auto impure = request->getImpure<Impure>(m_impure);
	FB_UINT64 position = 0;
	if (impure->sort)
	{
		ULONG* data = nullptr;
		impure->sort->get(tdbb, &data);
		if (!data)
			return false;

		memcpy(&position, reinterpret_cast<UCHAR*>(data) + impure->positionOffset, sizeof(position));
		if (!impure->partials || !impure->partials->source)
			m_next->locate(tdbb, position);
	}
	else if (impure->partials)
		position = impure->partials->position++;

	return readInput(tdbb, impure, position);
}

void GroupingSetsStream::groupRecord(thread_db* tdbb, Request* request, bool /*first*/) const
{
	if (!m_graph)
		return;

	const auto partials = request->getImpure<Impure>(m_impure)->partials;
	const auto row = partials->source ? partials->source->getTempRecord() : m_next->getPartialRecord(request);
	const unsigned count = m_graph->map.sourceList.getCount();
	const auto data = row ? row->getData() + row->getLength() - count * sizeof(AggregateState::Partial) : nullptr;
	for (unsigned i = 0; i < count; ++i)
	{
		if (data)
			partials->states[i].mergePartial(tdbb, data + i * sizeof(AggregateState::Partial));
		else
			partials->states[i].pass(tdbb, request);
	}
}

void GroupingSetsStream::saveGroup(thread_db* tdbb, Impure* impure, RecordBuffer* target) const
{
	const auto partials = impure->partials;
	auto row = target->getTempRecord();
	row->nullify();
	for (unsigned i = 0; i < m_graph->steps[partials->level].length; ++i)
	{
		auto& from = impure->groupValues[i].vlu_desc;
		if (from.dsc_address)
		{
			const auto id = impure->keyIds[i];
			auto to = m_partialFormat->fmt_desc[id];
			to.dsc_address = row->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, &from, &to, true);
			row->clearNull(id);
		}
	}

	const unsigned count = m_graph->map.sourceList.getCount();
	const auto data = row->getData() + row->getLength() - count * sizeof(AggregateState::Partial);
	for (unsigned i = 0; i < count; ++i)
		partials->state(partials->level, i).storePartial(data + i * sizeof(AggregateState::Partial));

	target->store(tdbb, row);
}

void GroupingSetsStream::emitGroup(thread_db* tdbb, Impure* impure, Record* record) const
{
	auto& partials = *impure->partials;
	const auto& step = m_graph->steps[partials.level];
	const unsigned aggregates = m_graph->map.sourceList.getCount();

	// Transfer each complete group once, before finalization, HAVING or
	// emission of duplicate occurrences. Side chains read the same state.
	if (!partials.emitted)
	{
		if (partials.level + 1 < partials.end)
		{
			for (unsigned i = 0; i < aggregates; ++i)
			{
				auto& target = partials.state(partials.level + 1, i);
				if (!target.merge(tdbb, partials.state(partials.level, i)))
					fatal_exception::raise("Incompatible aggregate states in GROUPING SETS");
			}
		}

		if (step.save)
			saveGroup(tdbb, impure, partials.buffers[step.length]);
	}

	impure_value temp = {};
	for (unsigned i = 0; i < aggregates; ++i)
	{
		const auto id = nodeAs<FieldNode>(m_graph->map.targetList[i])->fieldId;
		if (auto value = partials.state(partials.level, i).result(temp))
		{
			auto to = m_format->fmt_desc[id];
			to.dsc_address = record->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, value, &to, true);
			record->clearNull(id);
		}
		else
			record->setNull(id);
	}

	if (++partials.emitted == step.copies)
	{
		partials.emitted = 0;
		partials.closeLevel();
		partials.pending = partials.level < partials.end &&
			(impure->state == STATE_EOF || m_graph->steps[partials.level].length > partials.common);
	}
}

bool GroupingSetsStream::internalGetRecord(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	auto& rpb = request->req_rpb[m_stream];
	rpb.rpb_number.setValid(false);

	const auto partials = impure->partials;
	const unsigned count = m_graph ? m_graph->steps.getCount() : m_grouping.setCount;
	while (impure->irsb_flags & irsb_open)
	{
		if (impure->state == STATE_EOF && !(partials && partials->pending))
		{
			delete impure->sort;
			impure->sort = nullptr;
			if (partials && partials->source)
			{
				const auto& head = m_graph->steps[partials->first];
				if (head.lastChild)
				{
					delete partials->source;
					partials->buffers[m_graph->steps[head.parent].length] = nullptr;
				}
				partials->source = nullptr;
			}

			if (impure->nextSet == count)
				return false;

			JRD_reschedule(tdbb);
			startChain(tdbb, request, impure);
		}

		rpb.rpb_record->reset();
		unsigned occurrence = impure->nextSet - 1;
		if (partials)
		{
			if (!partials->pending)
			{
				partials->openLevels();
				if (!evaluateGroup(tdbb, impure->group, false, &partials->common))
				{
					// Only () produces a result on an empty input.
					while (partials->level < partials->end && m_graph->steps[partials->level].length)
						partials->closeLevel();
					if (partials->level == partials->end)
						continue;
				}
				partials->pending = true;
			}

			occurrence = m_graph->steps[partials->level].occurrence;
			emitGroup(tdbb, impure, rpb.rpb_record);
		}
		else if (!evaluateGroup(tdbb, impure->group, impure->group->isEmpty()))
			continue;

		GroupingOutput::emit(tdbb, rpb.rpb_record, m_grouping, occurrence,
			impure->groupValues, impure->positions);
		rpb.rpb_number.setValid(true);
		return true;
	}

	return false;
}

void GroupingSetsStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	m_next->getLegacyPlan(tdbb, plan, level);
}

void GroupingSetsStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "GroupingSetsStream";
	auto& line = planEntry.lines.add().text;
	if (m_graph)
	{
		line.printf("Aggregate (grouping sets: %u, shared states, unique sets: %u, chains: %u, "
			"buffers: %u, input sets: %u%s)", unsigned(m_grouping.setCount),
			unsigned(m_graph->steps.getCount()), m_graph->chains, m_graph->buffers, m_graph->roots,
			m_graph->subqueries ? ", subquery arguments" : "");
	}
	else
		line.printf("Aggregate (grouping sets: %u)", unsigned(m_grouping.setCount));
	printOptInfo(planEntry.lines);

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 1, recurse);
}
