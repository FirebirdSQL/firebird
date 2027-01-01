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
#include "../jrd/Relation.h"
#include "../jrd/Statement.h"
#include "../jrd/SysFunction.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/intl_proto.h"
#include "../jrd/mov_proto.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;

namespace {

bool hasSubquery(const ExprNode* node)
{
	if (nodeIs<SubQueryNode>(node) || nodeIs<RseNode>(node))
		return true;

	NodeRefsHolder holder;
	node->getChildren(holder, false);
	for (const auto ref : holder.refs)
	{
		if (*ref && hasSubquery(*ref))
			return true;
	}

	return false;
}

// JRD's RSEs and aggregate maps are not generic expression children. When
// moving a subquery from group replay to the input row, inspect both sides
// of the correlation, including predicates and the input to a scalar SUM.
class GroupingSubqueryCheck
{
public:
	explicit GroupingSubqueryCheck(thread_db* aTdbb)
		: tdbb(aTdbb)
	{}

	bool check(const ExprNode* node) const
	{
		return !node || (node->deterministic(tdbb) && visit(node));
	}

	bool checkSource(const RseNode* rse) const
	{
		fb_utils::checkThreadStackDepth();
		if (!rse || rse->hasWriteLock() || rse->hasSkipLocked() || rse->rse_first || rse->rse_skip ||
			!check(rse->rse_boolean) || !checkSort(rse->rse_sorted) || !checkSort(rse->rse_projection))
		{
			return false;
		}

		for (const auto& source : rse->rse_relations)
		{
			if (const auto relation = nodeAs<RelationSourceNode>(source))
			{
				const auto table = relation->relation();
				if (table->isVirtual() || table->getExtFile())
					return false;
			}
			else if (const auto aggregate = nodeAs<AggregateSourceNode>(source))
			{
				if (!aggregate->isScalarAggregate() || !checkSource(aggregate->getInputRse()))
					return false;

				for (const auto& value : aggregate->map->sourceList)
				{
					if (!check(value))
						return false;
				}
			}
			else if (const auto nested = nodeAs<RseNode>(source))
			{
				if (!checkSource(nested))
					return false;
			}
			else
				return false;	// Procedures and other unverified sources.
		}

		return true;
	}

private:
	bool checkSort(const SortNode* sort) const
	{
		if (sort)
		{
			for (const auto& value : sort->expressions)
			{
				if (!check(value))
					return false;
			}
		}

		return true;
	}

	bool visit(const ExprNode* node) const
	{
		fb_utils::checkThreadStackDepth();
		if (const auto rse = nodeAs<RseNode>(node))
			return checkSource(rse);

		// DETERMINISTIC alone does not exclude context reads, user code
		// or a statement hidden behind a value expression.
		if (nodeIs<UdfCallNode>(node) || nodeIs<StmtExprNode>(node) || nodeIs<InternalInfoNode>(node))
			return false;

		if (const auto call = nodeAs<SysFuncCallNode>(node); call && !call->function->isConstant())
			return false;

		if (const auto cast = nodeAs<CastNode>(node); cast && cast->itemInfo && cast->itemInfo->fullDomain)
			return false;

		if (const auto agg = nodeAs<AggNode>(node))
		{
			const auto code = agg->aggInfo.blr;
			if (agg->sort || (code != blr_agg_count2 && code != blr_agg_total &&
				code != blr_agg_average && code != blr_agg_min && code != blr_agg_max))
			{
				return false;
			}
		}

		NodeRefsHolder holder;
		node->getChildren(holder, false);
		for (const auto ref : holder.refs)
		{
			if (*ref && !visit(*ref))
				return false;
		}

		return true;
	}

	thread_db* const tdbb;
};

bool canShareGroupInputs(thread_db* tdbb, CompilerScratch* csb,
	const GroupingSetsDesc& grouping, const MapNode& map, const RseNode* input, bool& subqueries)
{
	subqueries = false;
	for (const auto& source : map.sourceList)
	{
		const auto agg = nodeAs<AggNode>(source);
		if (!agg || (agg->arg && !agg->arg->deterministic(tdbb)))
			return false;

		if (agg->arg && hasSubquery(agg->arg))
			subqueries = true;
	}

	if (subqueries)
	{
		// A routine in the surrounding statement may change data visible
		// to a later group. The input and keys must also be safe to interleave.
		const GroupingSubqueryCheck check(tdbb);
		if (csb->csb_resources->functions.hasData() || csb->csb_resources->procedures.hasData() ||
			!check.checkSource(input))
		{
			return false;
		}

		for (const auto& key : grouping.keys)
		{
			if (!check.check(key))
				return false;
		}

		for (const auto& source : map.sourceList)
		{
			if (!check.check(nodeAs<AggNode>(source)->arg))
				return false;
		}
	}

	return true;
}

void putField(thread_db* tdbb, Record* record, USHORT id, dsc* value)
{
	if (!value)
	{
		record->setNull(id);
		return;
	}

	auto to = record->getFormat()->fmt_desc[id];
	to.dsc_address = record->getData() + (IPTR) to.dsc_address;
	MOV_move(tdbb, value, &to, true);
	record->clearNull(id);
}

} // namespace


void GroupingAggregatePlan::reserveField(dsc& desc, ULONG& length)
{
	if (desc.dsc_dtype >= dtype_aligned)
		length = FB_ALIGN(length, type_alignments[desc.dsc_dtype]);

	desc.dsc_address = (UCHAR*)(IPTR) length;
	length += desc.dsc_length;
}

bool GroupingAggregatePlan::fits(unsigned levels) const
{
	fb_assert(levels);
	return stateCount() <= Statement::MAX_REQUEST_SIZE / sizeof(AggregateState) / levels;
}

bool GroupingAggregatePlan::build(thread_db* tdbb, CompilerScratch* csb,
	const GroupingSetsDesc& grouping, MapNode& map, const RseNode* input, bool mergeLevels)
{
	if (!canShareGroupInputs(tdbb, csb, grouping, map, input, subqueryArguments))
		return false;

	aggregates.ensureCapacity(map.sourceList.getCount());
	for (unsigned i = 0; i < map.sourceList.getCount(); ++i)
	{
		const auto agg = nodeAs<AggNode>(map.sourceList[i]);
		if (agg->distinct)
		{
			// These aggregates own a scalar result after the DISTINCT sort
			// finishes. It remains valid for repeated output occurrences.
			const auto code = agg->aggInfo.blr;
			if (!agg->arg || agg->sort || agg->dialect1 ||
				(code != blr_agg_count2 && code != blr_agg_total && code != blr_agg_average))
			{
				return false;
			}

			sharePartials = false;
			aggregates.add({Strategy::DISTINCT, unsigned(distinct.getCount())});
			distinct.add(i);
		}
		else
		{
			const auto independent = agg->getIndependentAgg();
			if (!independent || !independent->supportsRollup())
				return false;

			const bool merge = mergeLevels && independent->supportsMerge();
			aggregates.add({merge ? Strategy::MERGE : Strategy::ACCUMULATE, stateCount()});
			if (merge)
				++mergeCount;
			if (!independent->supportsPartial())
				sharePartials = false;
		}
	}

	if (distinct.hasData())
	{
		auto format = Format::newFormat(csb->csb_pool, distinct.getCount());
		format->fmt_length = FLAG_BYTES(format->fmt_count);
		for (unsigned i = 0; i < distinct.getCount(); ++i)
		{
			const auto agg = nodeAs<AggNode>(map.sourceList[distinct[i]]);
			auto& desc = format->fmt_desc[i];
			agg->arg->getDesc(tdbb, csb, &desc);
			if (!desc.isExact() && !(agg->aggInfo.blr == blr_agg_count2 &&
				(desc.isText() || desc.isDateTime() || desc.dsc_dtype == dtype_boolean)))
			{
				return false;
			}

			reserveField(desc, format->fmt_length);
			if (format->fmt_length > MAX_SORT_RECORD)
				return false;
		}
		distinctFormat = format;
	}

	return true;
}


// One spillable argument buffer per execution. Level zero denotes
// the shortest prefix of the current chain, even if () is absent.
class GroupingLevels::DistinctBuffer
{
public:
	DistinctBuffer(MemoryPool& pool, const GroupingAggregatePlan& plan, unsigned levels);
	void openLevel(unsigned level);
	void beginRow();
	void put(thread_db* tdbb, unsigned slot, dsc* value);
	void storeRow(thread_db* tdbb);
	void evaluate(thread_db* tdbb, const MapNode& map, unsigned level);

	dsc* result(unsigned slot) const
	{
		return results[slot];
	}

private:
	const GroupingAggregatePlan& plan;
	RecordBuffer rows;
	Firebird::Array<offset_t> starts;
	Firebird::Array<dsc*> results;
};

GroupingLevels::DistinctBuffer::DistinctBuffer(MemoryPool& pool, const GroupingAggregatePlan& aPlan,
	unsigned levels)
	: plan(aPlan), rows(pool, plan.distinctFormat), starts(pool), results(pool)
{
	starts.resize(levels);
	results.resize(plan.distinct.getCount());
}

void GroupingLevels::DistinctBuffer::openLevel(unsigned level)
{
	starts[level] = rows.getCount();
}

void GroupingLevels::DistinctBuffer::beginRow()
{
	rows.getTempRecord()->nullify();
}

void GroupingLevels::DistinctBuffer::put(thread_db* tdbb, unsigned slot, dsc* value)
{
	// beginRow() has already marked every slot as NULL.
	if (value)
		putField(tdbb, rows.getTempRecord(), static_cast<USHORT>(slot), value);
}

void GroupingLevels::DistinctBuffer::storeRow(thread_db* tdbb)
{
	rows.store(tdbb, rows.getTempRecord());
}


void GroupingLevels::DistinctBuffer::evaluate(thread_db* tdbb, const MapNode& map, unsigned level)
{
	const auto request = tdbb->getRequest();
	auto record = rows.getTempRecord();
	const auto aggregate = [&](unsigned slot)
	{
		return nodeAs<AggNode>(map.sourceList[plan.distinct[slot]]);
	};

	// Siblings may contain the same value. Deduplicate the entire range
	// at each level, never the children's counts, sums or averages.
	unsigned opened = 0;
	try
	{
		for (; opened < plan.distinct.getCount(); ++opened)
			aggregate(opened)->aggInit(tdbb, request);

		// Eliminate repeated short values before handing them to the sort.
		// This cache is local to one group. Collisions, wider values and
		// different representations still go through SQL duplicate removal.
		constexpr unsigned CACHE_SIZE = 256;
		FB_UINT64 cached[CACHE_SIZE];
		USHORT fields[CACHE_SIZE] = {};

		for (auto pos = starts[level]; rows.fetch(pos, record); ++pos)
		{
			JRD_reschedule(tdbb);
			for (unsigned slot = 0; slot < opened; ++slot)
			{
				if (record->isNull(slot))
					continue;

				auto value = plan.distinctFormat->fmt_desc[slot];
				value.dsc_address = record->getData() + (IPTR) value.dsc_address;
				if (value.dsc_length <= sizeof(FB_UINT64))
				{
					const auto index = (InternalHash::hash(value.dsc_length, value.dsc_address) + slot) % CACHE_SIZE;
					FB_UINT64 bits = 0;
					memcpy(&bits, value.dsc_address, value.dsc_length);
					if (fields[index] == slot + 1 && cached[index] == bits)
						continue;

					fields[index] = static_cast<USHORT>(slot + 1);
					cached[index] = bits;
				}

				// CHAR occupies its maximum byte width in a record. The
				// collation key must be built from the actual character count.
				if (value.dsc_dtype == dtype_text)
					INTL_adjust_text_descriptor(tdbb, &value);

				aggregate(slot)->putDistinct(tdbb, request, &value);
			}
		}

		for (unsigned slot = 0; slot < opened; ++slot)
			results[slot] = aggregate(slot)->execute(tdbb, request);
	}
	catch (...)
	{
		while (opened)
			aggregate(--opened)->aggFinish(tdbb, request);
		throw;
	}

	while (opened)
		aggregate(--opened)->aggFinish(tdbb, request);

	if (!level)
		rows.reset();
}


GroupingLevels::GroupingLevels(MemoryPool& pool, const GroupingAggregatePlan& aPlan,
	const MapNode& aMap, unsigned aCapacity)
	: plan(aPlan), map(aMap), capacity(aCapacity)
{
	fb_assert(plan.fits(capacity));
	if (plan.stateCount())
		states = FB_NEW_POOL(pool) AggregateState[capacity * plan.stateCount()];
	if (plan.distinctFormat)
		distinct = FB_NEW_POOL(pool) DistinctBuffer(pool, plan, capacity);
}

GroupingLevels::~GroupingLevels()
{
	// A cursor can close in the middle of a chain or its duplicate rows.
	while (active)
		closeLevel();
}

AggregateState* GroupingLevels::current()
{
	fb_assert(active);
	return states.hasData() ? states.get() + (active - 1) * plan.stateCount() : nullptr;
}

void GroupingLevels::openLevel()
{
	fb_assert(active < capacity && !emitted);
	if (distinct.hasData())
		distinct->openLevel(active);

	++active;
	const auto level = current();
	for (unsigned i = 0; i < plan.aggregates.getCount(); ++i)
	{
		const auto& work = plan.aggregates[i];
		if (work.strategy != Strategy::DISTINCT)
		{
			const auto agg = nodeAs<AggNode>(map.sourceList[i]);
			const bool initialized = level[work.slot].init(*agg);
			fb_assert(initialized);
		}
	}
}

void GroupingLevels::closeLevel()
{
	const auto level = current();
	for (unsigned i = 0; i < plan.stateCount(); ++i)
		level[i].finish();
	--active;
	emitted = 0;
}

// Evaluate each input argument once per chain. A sorted ROLLUP already
// evaluated it while building the sort record, including any FILTER.
void GroupingLevels::accumulate(thread_db* tdbb, Request* request,
	const SortedStream::SortMap::Item* items, UCHAR* row)
{
	fb_assert(active && !emitted);
	const unsigned stride = plan.stateCount();
	if (distinct.hasData())
		distinct->beginRow();

	for (unsigned i = 0; i < plan.aggregates.getCount(); ++i)
	{
		dsc temp;
		dsc* value = nullptr;
		if (items)
		{
			if (items[i].node)
			{
				temp = items[i].readValue(row);
				if (temp.dsc_address)
					value = &temp;
			}
		}
		else if (const auto arg = nodeAs<AggNode>(map.sourceList[i])->arg)
			value = EVL_expr(tdbb, request, arg);

		const auto& work = plan.aggregates[i];
		if (work.strategy == Strategy::DISTINCT)
		{
			distinct->put(tdbb, work.slot, value);
			continue;
		}

		const unsigned first = work.strategy == Strategy::MERGE ? active - 1 : 0;
		for (unsigned j = first; j < active; ++j)
			states.get()[j * stride + work.slot].accumulate(tdbb, value);
	}

	if (distinct.hasData())
		distinct->storeRow(tdbb);
}

void GroupingLevels::merge(thread_db* tdbb)
{
	// Transfer an unfinalized group to the nearest requested parent once,
	// before HAVING can discard it or duplicate occurrences are emitted.
	fb_assert(firstCopy());
	if (!plan.mergeCount || active < 2)
		return;

	const auto source = current();
	const auto parent = source - plan.stateCount();
	for (const auto& work : plan.aggregates)
	{
		if (work.strategy == Strategy::MERGE && !parent[work.slot].merge(tdbb, source[work.slot]))
			fatal_exception::raise("Incompatible aggregate states in GROUPING SETS");
	}
}

void GroupingLevels::evaluateDistinct(thread_db* tdbb)
{
	fb_assert(firstCopy() && active);
	if (distinct.hasData())
		distinct->evaluate(tdbb, map, active - 1);
}

// Keep the result alive through the last copy, including DISTINCT values.
bool GroupingLevels::emit(thread_db* tdbb, Record* record, unsigned copies)
{
	fb_assert(emitted < copies);
	const auto level = current();
	impure_value temp = {};
	for (unsigned i = 0; i < plan.aggregates.getCount(); ++i)
	{
		const auto& work = plan.aggregates[i];
		const auto id = nodeAs<FieldNode>(map.targetList[i])->fieldId;
		const auto value = work.strategy == Strategy::DISTINCT ? distinct->result(work.slot) :
			level[work.slot].result(temp);
		putField(tdbb, record, id, value);
	}

	if (++emitted < copies)
		return false;

	closeLevel();
	return true;
}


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
		putField(tdbb, record, output.fieldId, from.dsc_address ? &from : nullptr);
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
