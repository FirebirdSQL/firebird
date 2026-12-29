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

		sets.add({static_cast<USHORT>(i), 1, MAX_USHORT, MAX_USHORT, size});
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

	// Search successively larger supersets. Skip peers of equal size and
	// bound the work for sparse families with many incomparable masks.
	unsigned budget = MAX_GROUPING_SETS * 512;
	USHORT root = MAX_USHORT;
	unsigned roots = 0;
	unsigned larger = 0;
	for (unsigned i = 0; i < count; ++i)
	{
		auto& set = sets[i];
		if (i && set.size != sets[i - 1].size)
			larger = i;

		auto link = &root;
		for (unsigned j = larger; j; )
		{
			if (!budget--)
				return nullptr;

			auto& parent = sets[--j];
			const auto a = mask(set);
			const auto b = mask(parent);
			unsigned k = 0;
			while (k < width && !(a[k] & ~b[k]))
				++k;
			if (k == width)
			{
				link = &parent.child;
				break;
			}
		}

		if (link == &root)
			++roots;
		set.sibling = *link;
		*link = static_cast<USHORT>(i);
	}

	if (roots == grouping.setCount)
		return nullptr;

	auto graph = FB_NEW_POOL(pool) Graph(pool, map);
	graph->roots = roots;
	graph->subqueries = subqueries;

	// Depth-first order retains only ancestors of the current set. The
	// last child releases its source as soon as it finishes reading it.
	const auto schedule = [&](const auto& self, USHORT first, USHORT parent) -> void
	{
		fb_utils::checkThreadStackDepth();
		for (auto i = first; i != MAX_USHORT; i = sets[i].sibling)
		{
			const auto& set = sets[i];
			const USHORT index = static_cast<USHORT>(graph->steps.getCount());
			graph->steps.add({set.occurrence, set.copies, parent,
				set.child != MAX_USHORT, set.sibling == MAX_USHORT});
			if (set.child != MAX_USHORT)
				self(self, set.child, index);
		}
	};
	schedule(schedule, root, MAX_USHORT);
	return graph;
}


struct GroupingSetsStream::Partials
{
	Partials(MemoryPool& pool, const Graph& graph)
		: buffers(pool)
	{
		buffers.resize(graph.steps.getCount(), nullptr);
		if (graph.map.sourceList.hasData())
			states = FB_NEW_POOL(pool) AggregateState[graph.map.sourceList.getCount()];
	}

	~Partials()
	{
		for (auto buffer : buffers)
			delete buffer;
		delete[] states;
	}

	Array<RecordBuffer*> buffers;
	RecordBuffer* source = nullptr;
	RecordBuffer* target = nullptr;
	AggregateState* states = nullptr;
	FB_UINT64 position = 0;
	USHORT emitted = 0;
};


GroupingSetsStream::GroupingSetsStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RecordSource* next, const Graph* graph)
	: BaseAggWinStream(tdbb, csb, stream, &grouping->keys, graph ? nullptr : map, false,
		FB_NEW_POOL(csb->csb_pool) BufferedStream(tdbb, csb, next, &grouping->keys)),
	  m_grouping(*grouping),
	  m_graph(graph)
{
	if (graph)
	{
		// Null bitmap, fixed-size partial states, then the original key values.
		auto format = Format::newFormat(csb->csb_pool, grouping->keys.getCount());
		format->fmt_length = FLAG_BYTES(format->fmt_count) +
			map->sourceList.getCount() * sizeof(AggregateState::Partial);
		for (unsigned i = 0; i < format->fmt_count; ++i)
		{
			auto& desc = format->fmt_desc[i] = m_next->getProjectedDesc(i);
			if (desc.dsc_dtype >= dtype_aligned)
				format->fmt_length = FB_ALIGN(format->fmt_length, type_alignments[desc.dsc_dtype]);
			desc.dsc_address = (UCHAR*)(IPTR) format->fmt_length;
			format->fmt_length += desc.dsc_length;
		}
		m_partialFormat = format;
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
		impure->partials = FB_NEW_POOL(pool) Partials(pool, *m_graph);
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

void GroupingSetsStream::startSet(thread_db* tdbb, Request* request, Impure* impure,
	unsigned occurrence) const
{
	auto& group = *impure->group;
	group.clear();
	for (unsigned i = 0; i < m_grouping.keys.getCount(); ++i)
	{
		if (m_grouping.contains(occurrence, i))
		{
			impure->positions[i] = static_cast<UCHAR>(group.getCount());
			impure->keyIds[group.getCount()] = static_cast<UCHAR>(i);
			group.add(m_grouping.keys[i]);
		}
	}

	const auto partials = impure->partials;
	if (partials)
	{
		const auto index = impure->nextSet - 1;
		const auto& step = m_graph->steps[index];
		partials->position = 0;
		partials->source = step.parent == MAX_USHORT ? nullptr : partials->buffers[step.parent];
		partials->target = nullptr;
		if (step.save)
		{
			auto& pool = *tdbb->getDefaultPool();
			partials->target = partials->buffers[index] = FB_NEW_POOL(pool) RecordBuffer(pool, m_partialFormat);
		}
	}

	// Only roots rewind the original input. Descendants read partial states.
	const bool rewind = impure->nextSet > 1 && (!partials || !partials->source);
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
	const auto row = partials->source ? partials->source->getTempRecord() : nullptr;
	const auto data = row ? row->getData() + FLAG_BYTES(m_partialFormat->fmt_count) : nullptr;
	for (unsigned i = 0; i < m_graph->map.sourceList.getCount(); ++i)
	{
		if (data)
			partials->states[i].mergePartial(tdbb, data + i * sizeof(AggregateState::Partial));
		else
			partials->states[i].pass(tdbb, request);
	}
}

void GroupingSetsStream::saveGroup(thread_db* tdbb, Impure* impure) const
{
	const auto partials = impure->partials;
	auto row = partials->target->getTempRecord();
	row->nullify();
	for (unsigned i = 0; i < impure->group->getCount(); ++i)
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

	const auto data = row->getData() + FLAG_BYTES(m_partialFormat->fmt_count);
	for (unsigned i = 0; i < m_graph->map.sourceList.getCount(); ++i)
		partials->states[i].storePartial(data + i * sizeof(AggregateState::Partial));

	partials->target->store(tdbb, row);
}

void GroupingSetsStream::emitGroup(thread_db* tdbb, Impure* impure, Record* record) const
{
	const auto partials = impure->partials;
	const auto& step = m_graph->steps[impure->nextSet - 1];
	if (!partials->emitted && partials->target)
		saveGroup(tdbb, impure);

	const bool last = ++partials->emitted == step.copies;
	impure_value temp = {};
	for (unsigned i = 0; i < m_graph->map.sourceList.getCount(); ++i)
	{
		const auto id = nodeAs<FieldNode>(m_graph->map.targetList[i])->fieldId;
		if (auto value = partials->states[i].result(temp))
		{
			auto to = m_format->fmt_desc[id];
			to.dsc_address = record->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, value, &to, true);
			record->clearNull(id);
		}
		else
			record->setNull(id);

		if (last)
			partials->states[i].finish();
	}

	if (last)
		partials->emitted = 0;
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
		const bool repeat = partials && partials->emitted;
		if (!repeat && impure->state == STATE_EOF)
		{
			delete impure->sort;
			impure->sort = nullptr;
			if (partials && partials->source)
			{
				const auto& previous = m_graph->steps[impure->nextSet - 1];
				if (previous.lastChild)
				{
					delete partials->source;
					partials->buffers[previous.parent] = nullptr;
				}
				partials->source = nullptr;
			}

			if (impure->nextSet == count)
				return false;

			JRD_reschedule(tdbb);
			const auto index = impure->nextSet++;
			startSet(tdbb, request, impure, m_graph ? m_graph->steps[index].occurrence : index);
		}

		rpb.rpb_record->reset();
		if (partials && !repeat)
		{
			for (unsigned i = 0; i < m_graph->map.sourceList.getCount(); ++i)
			{
				const bool initialized = partials->states[i].init(*nodeAs<AggNode>(m_graph->map.sourceList[i]));
				fb_assert(initialized);
			}
		}

		const bool found = repeat || evaluateGroup(tdbb, impure->group, impure->group->isEmpty());
		if (!found)
		{
			if (partials)
			{
				for (unsigned i = 0; i < m_graph->map.sourceList.getCount(); ++i)
					partials->states[i].finish();
			}
			continue;
		}

		unsigned occurrence = impure->nextSet - 1;
		if (partials)
		{
			emitGroup(tdbb, impure, rpb.rpb_record);
			occurrence = m_graph->steps[occurrence].occurrence;
		}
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
		line.printf("Aggregate (grouping sets: %u, shared states, unique sets: %u, input sets: %u%s)",
			unsigned(m_grouping.setCount), unsigned(m_graph->steps.getCount()), m_graph->roots,
			m_graph->subqueries ? ", subquery arguments" : "");
	}
	else
		line.printf("Aggregate (grouping sets: %u)", unsigned(m_grouping.setCount));
	printOptInfo(planEntry.lines);

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 1, recurse);
}
