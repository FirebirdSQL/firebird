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
#include "../jrd/optimizer/Optimizer.h"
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

dsc readValue(const SortedStream::SortMap::Item& item, UCHAR* row)
{
	auto desc = item.desc;
	desc.dsc_address = row[item.flagOffset] ? nullptr : row + (IPTR) desc.dsc_address;
	return desc;
}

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


void reserveField(dsc& desc, ULONG& length)
{
	if (desc.dsc_dtype >= dtype_aligned)
		length = FB_ALIGN(length, type_alignments[desc.dsc_dtype]);

	desc.dsc_address = (UCHAR*)(IPTR) length;
	length += desc.dsc_length;
}

} // namespace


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


GroupingDistinctBuffer::GroupingDistinctBuffer(MemoryPool& pool, const GroupingAggregatePlan& aPlan,
	unsigned levels)
	: plan(aPlan), rows(pool, plan.distinctFormat), starts(pool), results(pool)
{
	starts.resize(levels);
	results.resize(plan.distinct.getCount());
}

void GroupingDistinctBuffer::openLevel(unsigned level)
{
	starts[level] = rows.getCount();
}

void GroupingDistinctBuffer::beginRow()
{
	rows.getTempRecord()->nullify();
}

void GroupingDistinctBuffer::put(thread_db* tdbb, unsigned slot, dsc* value)
{
	if (value)
	{
		auto record = rows.getTempRecord();
		auto to = plan.distinctFormat->fmt_desc[slot];
		to.dsc_address = record->getData() + (IPTR) to.dsc_address;
		MOV_move(tdbb, value, &to, true);
		record->clearNull(slot);
	}
}

void GroupingDistinctBuffer::storeRow(thread_db* tdbb)
{
	rows.store(tdbb, rows.getTempRecord());
}


RollupStream::Plan* RollupStream::makePlan(thread_db* tdbb, CompilerScratch* csb,
	GroupingSetsDesc* grouping, MapNode* map, const RseNode* input)
{
	const unsigned keys = grouping->keys.getCount();
	const unsigned aggregates = map->sourceList.getCount();
	if (!keys)
		return nullptr;

	// In a chain, sets of equal size must coincide. Bucket by size rather
	// than comparing all pairs of masks (there may be 4096 occurrences).
	Level byLength[MAX_SORT_ITEMS + 1] = {};
	unsigned levelCount = 0;
	const unsigned width = (keys + 7) / 8;
	for (unsigned i = 0; i < grouping->setCount; ++i)
	{
		unsigned length = 0;
		for (unsigned k = 0; k < keys; ++k)
			length += grouping->contains(i, k);

		auto& level = byLength[length];
		if (!level.copies)
		{
			level.occurrence = static_cast<USHORT>(i);
			level.length = static_cast<UCHAR>(length);
			++levelCount;
		}
		else if (memcmp(&grouping->masks[i * width], &grouping->masks[level.occurrence * width], width))
			return nullptr;

		++level.copies;
	}

	// Do not omit evaluation of an unused key in hand-written BLR.
	if (!byLength[keys].copies)
		return nullptr;

	// Extend the physical key by each difference. All earlier keys must
	// still be present. Neither BLR key ids nor indicator arguments change.
	UCHAR keyIds[MAX_SORT_ITEMS];
	UCHAR positions[MAX_SORT_ITEMS];
	memset(positions, MAX_UCHAR, keys);
	unsigned next = 0;
	for (unsigned length = 1; length <= keys; ++length)
	{
		const auto& level = byLength[length];
		if (!level.copies)
			continue;

		for (unsigned k = 0; k < keys; ++k)
		{
			const bool present = grouping->contains(level.occurrence, k);
			if (positions[k] != MAX_UCHAR)
			{
				if (!present)
					return nullptr;
			}
			else if (present)
			{
				keyIds[next] = static_cast<UCHAR>(k);
				positions[k] = static_cast<UCHAR>(next++);
			}
		}
	}

	auto& pool = csb->csb_pool;
	auto plan = FB_NEW_POOL(pool) Plan(pool);

	if (!plan->build(tdbb, csb, *grouping, *map, input, levelCount > 1))
		return nullptr;

	if (plan->stateCount() > Statement::MAX_REQUEST_SIZE / sizeof(AggregateState) / levelCount)
		return nullptr;

	plan->positions.add(positions, keys);
	for (unsigned length = 0; length <= keys; ++length)
	{
		if (byLength[length].copies)
			plan->levels.add(byLength[length]);
	}

	// Layout: sort keys, original values for non-reversible keys, aggregate
	// arguments. Reversible keys refer directly to the sort key bytes.
	auto sortMap = &plan->sortMap;
	sortMap->flags = SortedStream::FLAG_UNIQUE;
	sortMap->items.getBuffer(2 * keys + aggregates);
	sortMap->keyItems.getBuffer(2 * keys);
	auto items = sortMap->items.begin();
	for (unsigned i = 0; i < keys; ++i)
	{
		auto& key = grouping->keys[keyIds[i]];
		dsc desc;
		key->getDesc(tdbb, csb, &desc);
		sortMap->makeKey(tdbb, i, key, desc, ORDER_ASC, NULLS_DEFAULT);
		auto& original = items[keys + i];
		original.reset(key, items[i].flagOffset);
		original.desc = desc;
	}

	ULONG length = sortMap->keyLength + aggregates;

	for (unsigned i = 0; i < keys; ++i)
	{
		auto& desc = items[keys + i].desc;
		if (SortedStream::hasVolatileKey(&desc))
			reserveField(desc, length);
		else
			desc = items[i].desc;
	}

	for (unsigned i = 0; i < aggregates; ++i)
	{
		auto agg = nodeAs<AggNode>(map->sourceList[i]);
		auto& item = items[2 * keys + i];
		item.reset(agg->arg, sortMap->keyLength + i);
		if (!agg->arg)
			continue;

		if (!agg->distinct && agg->aggInfo.blr == blr_agg_count2)
		{
			// COUNT(expr) only needs nullness. Its flag doubles as the
			// non-null placeholder, even for a very wide argument.
			item.desc.makeBoolean((UCHAR*)(IPTR) item.flagOffset);
			continue;
		}

		if (agg->distinct)
			item.desc = plan->distinctFormat->fmt_desc[plan->aggregates[i].slot];
		else
			agg->arg->getDesc(tdbb, csb, &item.desc);

		reserveField(item.desc, length);
	}

	// finish() may append a length for each varying sort key.
	if (ROUNDUP(length, sizeof(SLONG)) + keys * sizeof(USHORT) > MAX_SORT_RECORD)
		return nullptr;

	sortMap->finish(length);
	return plan;
}


RollupStream* RollupStream::tryCompile(thread_db* tdbb, Optimizer* opt, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RseNode* rse)
{
	const auto csb = opt->getCompilerScratch();
	const auto plan = makePlan(tdbb, csb, grouping, map, rse);
	if (!plan)
		return nullptr;

	// Ask for optional navigation, never an extra sort or the MIN/MAX
	// first-row shortcut. The input order says nothing about output order.
	SortNode* order = nullptr;
	if (!rse->rse_sorted && !rse->rse_projection && !rse->rse_aggregate &&
		!rse->rse_first && !rse->rse_skip &&
		rse->rse_relations.getCount() == 1 && nodeIs<RelationSourceNode>(rse->rse_relations[0]))
	{
		auto& pool = csb->csb_pool;
		order = FB_NEW_POOL(pool) SortNode(pool);
		order->unique = true;
		auto ends = FB_NEW_POOL(pool) UCHAR[grouping->keys.getCount()];
		order->groupingEnds = ends;
		for (const auto& level : plan->levels)
		{
			for (unsigned i = order->expressions.getCount(); i < level.length; ++i)
			{
				order->expressions.add(plan->sortMap.items[i].node);
				order->direction.add(ORDER_ANY);
				order->nullOrder.add(NULLS_DEFAULT);
				ends[i] = level.length;
			}
		}
		rse->rse_aggregate = order;
	}

	const auto next = opt->compile(rse, nullptr);
	// The optimizer clears the optional order unless navigation satisfied it.
	const bool ordered = order && rse->rse_aggregate;
	if (order)
		rse->rse_aggregate = nullptr;

	if (plan->distinctFormat)
		opt->generateAggregateDistincts(map);

	return FB_NEW_POOL(csb->csb_pool) RollupStream(csb, stream, *grouping, *map, next, *plan, ordered);
}


RollupStream::RollupStream(CompilerScratch* csb, StreamType stream, const GroupingSetsDesc& grouping,
		const MapNode& map, RecordSource* next, const Plan& plan, bool ordered)
	: RecordStream(csb, stream),
	  m_grouping(grouping),
	  m_map(map),
	  m_next(next),
	  m_plan(plan),
	  m_ordered(ordered)
{
	m_impure = csb->allocImpure<Impure>();
	m_cardinality = 0;
	double estimate = next->getCardinality();
	unsigned keys = 0;
	for (const auto& level : plan.levels)
	{
		while (keys < level.length)
		{
			estimate *= REDUCE_SELECTIVITY_FACTOR_EQUALITY;
			++keys;
		}
		m_cardinality += level.copies * (keys ? MAX(estimate, MINIMUM_CARDINALITY) : MINIMUM_CARDINALITY);
	}
}


void RollupStream::internalOpen(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());
	impure->level = impure->common = -1;
	impure->pending = false;
	impure->emitted = 0;
	impure->eof = false;
	impure->irsb_flags = irsb_open | irsb_first;
	m_next->open(tdbb);
}


void RollupStream::prepareInput(thread_db* tdbb, Request* request, Impure* impure) const
{
	const unsigned keys = m_grouping.keys.getCount();
	const unsigned aggregates = m_map.sourceList.getCount();
	auto& pool = *tdbb->getDefaultPool();
	impure->keys = FB_NEW_POOL(pool) impure_value[2 * keys]();
	impure->pendingKeys = impure->keys + keys;
	if (m_plan.stateCount())
		impure->states = FB_NEW_POOL(pool) AggregateState[m_plan.stateCount() * m_plan.levels.getCount()];
	if (m_plan.distinctFormat)
		impure->distinct = FB_NEW_POOL(pool) GroupingDistinctBuffer(pool, m_plan, m_plan.levels.getCount());

	if (m_ordered)
		return;

	const auto& sortMap = m_plan.sortMap;

	impure->sort = FB_NEW_POOL(request->req_sorts.getPool()) Sort(tdbb->getDatabase(),
		&request->req_sorts, sortMap.length, sortMap.keyItems.getCount(),
		sortMap.keyItems.getCount(), sortMap.keyItems.begin(), nullptr, 0);

	// Sort only what the rollup needs. In particular, keep the original
	// collated text beside its sort key without re-evaluating the expression.
	const auto items = sortMap.items.begin();
	while (m_next->getRecord(tdbb))
	{
		JRD_reschedule(tdbb);
		ULONG* data = nullptr;
		impure->sort->put(tdbb, &data);
		auto row = reinterpret_cast<UCHAR*>(data);
		memset(row, 0, sortMap.length);

		for (const auto i : m_plan.positions)
		{
			auto value = EVL_expr(tdbb, request, items[i].node);
			sortMap.putValue(tdbb, row, items[i], value);
			const auto& original = items[keys + i];
			if (original.desc.dsc_address != items[i].desc.dsc_address)
				sortMap.putValue(tdbb, row, original, value);
		}

		for (unsigned i = 0; i < aggregates; ++i)
		{
			const auto& item = items[2 * keys + i];
			if (!item.node)
				continue;

			auto value = EVL_expr(tdbb, request, item.node);
			if ((IPTR) item.desc.dsc_address == item.flagOffset)
				row[item.flagOffset] = value ? FALSE : TRUE;
			else
				sortMap.putValue(tdbb, row, item, value);
		}
	}

	impure->sort->sort(tdbb);
}


bool RollupStream::fetch(thread_db* tdbb, Request* request, Impure* impure) const
{
	const unsigned keys = m_grouping.keys.getCount();
	const auto items = m_plan.sortMap.items.begin();
	if (m_ordered)
	{
		if (!m_next->getRecord(tdbb))
			return false;

		// Hold the input cursor on this row until the previous groups have
		// been returned. Its arguments can then be read without a sort record.
		for (unsigned i = 0; i < keys; ++i)
		{
			if (auto value = EVL_expr(tdbb, request, items[i].node))
				EVL_make_value(tdbb, value, &impure->pendingKeys[i]);
			else
				impure->pendingKeys[i].vlu_desc.dsc_address = nullptr;
		}
	}
	else
	{
		ULONG* data = nullptr;
		impure->sort->get(tdbb, &data);
		if (!data)
			return false;

		impure->row = reinterpret_cast<UCHAR*>(data);
		for (unsigned i = 0; i < keys; ++i)
			impure->pendingKeys[i].vlu_desc = readValue(items[keys + i], impure->row);
	}

	return true;
}


void RollupStream::openLevel(Impure* impure) const
{
	const unsigned offset = ++impure->level * m_plan.stateCount();
	if (impure->distinct)
		impure->distinct->openLevel(impure->level);

	for (unsigned i = 0; i < m_plan.aggregates.getCount(); ++i)
	{
		const auto& work = m_plan.aggregates[i];
		if (work.strategy == Strategy::DISTINCT)
			continue;

		const auto agg = nodeAs<AggNode>(m_map.sourceList[i]);
		const bool initialized = impure->states[offset + work.slot].init(*agg);
		fb_assert(initialized);
	}
}


void RollupStream::consume(thread_db* tdbb, Impure* impure) const
{
	const unsigned keys = m_grouping.keys.getCount();
	const unsigned aggregates = m_map.sourceList.getCount();

	// Retain the representative value of every still-open prefix.
	for (unsigned i = MAX(impure->common, 0); i < keys; ++i)
	{
		const auto& value = impure->pendingKeys[i].vlu_desc;
		if (value.dsc_address)
			EVL_make_value(tdbb, &value, &impure->keys[i]);
		else
			impure->keys[i].vlu_desc.dsc_address = nullptr;
	}

	const auto levels = m_plan.levels.getCount();
	const unsigned states = m_plan.stateCount();
	while (impure->level + 1 < int(levels))
		openLevel(impure);

	if (impure->distinct)
		impure->distinct->beginRow();

	for (unsigned i = 0; i < aggregates; ++i)
	{
		const auto& item = m_plan.sortMap.items[2 * keys + i];
		dsc* value = nullptr;
		dsc temp;
		if (item.node)
		{
			if (m_ordered)
				value = EVL_expr(tdbb, tdbb->getRequest(), item.node);
			else
			{
				temp = readValue(item, impure->row);
				if (temp.dsc_address)
					value = &temp;
			}
		}

		const auto& work = m_plan.aggregates[i];
		if (work.strategy == Strategy::DISTINCT)
		{
			impure->distinct->put(tdbb, work.slot, value);
			continue;
		}

		const unsigned first = work.strategy == Strategy::MERGE ? levels - 1 : 0;
		for (unsigned j = first; j < levels; ++j)
			impure->states[j * states + work.slot].accumulate(tdbb, value);
	}

	if (impure->distinct)
		impure->distinct->storeRow(tdbb);
}


void GroupingDistinctBuffer::evaluate(thread_db* tdbb, const MapNode& map, unsigned level)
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


void RollupStream::emit(thread_db* tdbb, Impure* impure, Record* record) const
{
	const unsigned aggregates = m_map.sourceList.getCount();
	const unsigned offset = impure->level * m_plan.stateCount();

	// Transfer the unfinalized group to its nearest requested parent before
	// HAVING can discard it. Duplicate output rows contribute only once.
	if (!impure->emitted)
	{
		if (m_plan.mergeCount && impure->level > 0)
		{
			auto parent = impure->states + offset - m_plan.stateCount();
			for (const auto& work : m_plan.aggregates)
			{
				if (work.strategy == Strategy::MERGE &&
					!parent[work.slot].merge(tdbb, impure->states[offset + work.slot]))
				{
					fatal_exception::raise("Incompatible aggregate states in ROLLUP");
				}
			}
		}

		if (impure->distinct)
			impure->distinct->evaluate(tdbb, m_map, impure->level);
	}

	record->reset();
	const auto& level = m_plan.levels[impure->level];
	const bool last = ++impure->emitted == level.copies;
	GroupingOutput::emit(tdbb, record, m_grouping, level.occurrence, impure->keys, m_plan.positions.begin());

	impure_value temp = {};
	for (unsigned i = 0; i < aggregates; ++i)
	{
		const auto& work = m_plan.aggregates[i];
		const auto id = nodeAs<FieldNode>(m_map.targetList[i])->fieldId;
		auto value = work.strategy == Strategy::DISTINCT ? impure->distinct->result(work.slot) :
			impure->states[offset + work.slot].result(temp);
		if (value)
		{
			auto to = m_format->fmt_desc[id];
			to.dsc_address = record->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, value, &to, true);
			record->clearNull(id);
		}
		else
			record->setNull(id);

		if (last && work.strategy != Strategy::DISTINCT)
			impure->states[offset + work.slot].finish();
	}

	if (last)
	{
		impure->emitted = 0;
		--impure->level;
	}
}


bool RollupStream::internalGetRecord(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	auto& rpb = request->req_rpb[m_stream];
	rpb.rpb_number.setValid(false);

	// Start reading on the first fetch so a cursor can be cancelled while
	// building the sort, or closed without having read any input.
	if (impure->irsb_flags & irsb_first)
	{
		impure->irsb_flags &= ~irsb_first;
		prepareInput(tdbb, request, impure);
	}

	while (impure->irsb_flags & irsb_open)
	{
		JRD_reschedule(tdbb);
		// Drain all closing levels and their copies, one per fetch, before
		// consuming the pending input row exactly once.
		if (impure->level >= 0 && m_plan.levels[impure->level].length > impure->common)
		{
			emit(tdbb, impure, rpb.rpb_record);
			rpb.rpb_number.setValid(true);
			return true;
		}

		if (impure->eof)
			return false;

		if (impure->pending)
			consume(tdbb, impure);

		impure->pending = fetch(tdbb, request, impure);
		if (!impure->pending)
		{
			impure->eof = true;
			impure->common = -1;
			if (impure->level < 0 && !m_plan.levels[0].length)
				openLevel(impure);	// Only requested empty sets produce rows on empty input.
		}
		else if (impure->level >= 0)
		{
			impure->common = firstChangedKey(tdbb, m_grouping.keys.getCount(),
				impure->keys, impure->pendingKeys);
		}
	}

	return false;
}


void RollupStream::close(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	invalidateRecords(request);
	const auto impure = request->getImpure<Impure>(m_impure);
	if (!(impure->irsb_flags & irsb_open))
		return;

	impure->irsb_flags = 0;
	delete impure->sort;
	impure->sort = nullptr;
	// A cursor can close in the middle of emitting a chain of subtotals.
	const unsigned active = (impure->level + 1) * m_plan.stateCount();
	for (unsigned i = 0; i < active; ++i)
		impure->states[i].finish();
	delete[] impure->states;
	impure->states = nullptr;
	delete impure->distinct;
	impure->distinct = nullptr;
	if (impure->keys)
	{
		for (unsigned i = 0; i < 2 * m_grouping.keys.getCount(); ++i)
			delete impure->keys[i].vlu_string;
		delete[] impure->keys;
		impure->keys = impure->pendingKeys = nullptr;
	}

	m_next->close(tdbb);
}


bool RollupStream::refetchRecord(thread_db* tdbb) const
{
	return m_next->refetchRecord(tdbb);
}

WriteLockResult RollupStream::lockRecord(thread_db* /*tdbb*/) const
{
	status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
}

void RollupStream::markRecursive()
{
	m_next->markRecursive();
}

void RollupStream::invalidateRecords(Request* request) const
{
	RecordStream::invalidateRecords(request);
	m_next->invalidateRecords(request);
}

void RollupStream::findUsedStreams(StreamList& streams, bool expandAll) const
{
	RecordStream::findUsedStreams(streams);
	if (expandAll)
		m_next->findUsedStreams(streams, true);
}

bool RollupStream::isDependent(const StreamList& streams) const
{
	return m_next->isDependent(streams);
}

void RollupStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	if (!m_ordered)
		plan += "SORT (";
	m_next->getLegacyPlan(tdbb, plan, level + (m_ordered ? 0 : 1));
	if (!m_ordered)
		plan += ")";
}

void RollupStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "RollupStream";
	auto& line = planEntry.lines.add().text;
	line.printf("Aggregate (grouping sets: %u, single-pass rollup", unsigned(m_grouping.setCount));
	if (m_plan.distinctFormat)
	{
		string details;
		details.printf(", merged: %u, per level: %u, buffered distinct: %u", m_plan.mergeCount,
			m_plan.stateCount() - m_plan.mergeCount, unsigned(m_plan.distinct.getCount()));
		line += details;
	}
	else if (m_plan.mergeCount == m_plan.stateCount() && m_plan.mergeCount)
		line += ", state merge";
	else if (m_plan.levels.getCount() > 1 && m_plan.stateCount())
	{
		string details;
		details.printf(", merged: %u, per level: %u", m_plan.mergeCount,
			m_plan.stateCount() - m_plan.mergeCount);
		line += details;
	}
	if (m_plan.subqueryArguments)
		line += ", subquery arguments";
	string order;
	order.printf(", levels: %u, order: %s)", unsigned(m_plan.levels.getCount()),
		m_ordered ? "index" : "sort");
	line += order;
	printOptInfo(planEntry.lines);
	if (!m_ordered)
	{
		auto& sort = planEntry.lines.add();
		sort.level = 1;
		sort.text.printf("Sort (record length: %" ULONGFORMAT", key length: %" ULONGFORMAT")",
			m_plan.sortMap.length, m_plan.sortMap.keyLength);
		planEntry.recordLength = m_plan.sortMap.length;
		planEntry.keyLength = m_plan.sortMap.keyLength;
	}

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + (m_ordered ? 1 : 2), recurse);
}
