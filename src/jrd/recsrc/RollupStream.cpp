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
#include "../jrd/jrd.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;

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

	if (!plan->fits(levelCount))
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
			GroupingAggregatePlan::reserveField(desc, length);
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

		GroupingAggregatePlan::reserveField(item.desc, length);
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

	GroupingCardinality cardinality(*grouping);
	const auto next = opt->compile(rse, nullptr, &cardinality);
	// The optimizer clears the optional order unless navigation satisfied it.
	const bool ordered = order && rse->rse_aggregate;
	if (order)
		rse->rse_aggregate = nullptr;

	if (plan->distinctFormat)
		opt->generateAggregateDistincts(map);

	return FB_NEW_POOL(csb->csb_pool) RollupStream(csb, stream, *grouping, *map, next, *plan, ordered,
		cardinality.estimate(next->getCardinality()));
}


RollupStream::RollupStream(CompilerScratch* csb, StreamType stream, const GroupingSetsDesc& grouping,
		const MapNode& map, RecordSource* next, const Plan& plan, bool ordered, double cardinality)
	: RecordStream(csb, stream),
	  m_grouping(grouping),
	  m_map(map),
	  m_next(next),
	  m_plan(plan),
	  m_ordered(ordered)
{
	m_impure = csb->allocImpure<Impure>();
	m_cardinality = cardinality;
}


void RollupStream::internalOpen(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());
	impure->common = -1;
	impure->pending = false;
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
	impure->levels = FB_NEW_POOL(pool) GroupingLevels(pool, m_plan, m_map, m_plan.levels.getCount());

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
			impure->pendingKeys[i].vlu_desc = items[keys + i].readValue(impure->row);
	}

	return true;
}


void RollupStream::consume(thread_db* tdbb, Impure* impure) const
{
	const unsigned keys = m_grouping.keys.getCount();

	// Retain the representative value of every still-open prefix.
	for (unsigned i = MAX(impure->common, 0); i < keys; ++i)
	{
		const auto& value = impure->pendingKeys[i].vlu_desc;
		if (value.dsc_address)
			EVL_make_value(tdbb, &value, &impure->keys[i]);
		else
			impure->keys[i].vlu_desc.dsc_address = nullptr;
	}

	auto& levels = *impure->levels;
	while (levels.count() < m_plan.levels.getCount())
		levels.openLevel();

	if (m_ordered)
		levels.accumulate(tdbb, tdbb->getRequest());
	else
		levels.accumulate(tdbb, tdbb->getRequest(), m_plan.sortMap.items.begin() + 2 * keys, impure->row);
}


void RollupStream::emit(thread_db* tdbb, Impure* impure, Record* record) const
{
	auto& levels = *impure->levels;
	if (levels.firstCopy())
	{
		levels.merge(tdbb);
		levels.evaluateDistinct(tdbb);
	}

	record->reset();
	const auto& level = m_plan.levels[levels.count() - 1];
	GroupingOutput::emit(tdbb, record, m_grouping, level.occurrence, impure->keys, m_plan.positions.begin());
	levels.emit(tdbb, record, level.copies);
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
		auto& levels = *impure->levels;

		// Drain all closing levels and their copies, one per fetch, before
		// consuming the pending input row exactly once.
		if (levels.count() && m_plan.levels[levels.count() - 1].length > impure->common)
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
			if (!levels.count() && !m_plan.levels[0].length)
				levels.openLevel();	// Only requested empty sets produce rows on empty input.
		}
		else if (levels.count())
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
	delete impure->levels;
	impure->levels = nullptr;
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
