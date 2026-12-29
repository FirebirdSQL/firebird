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
#include "../jrd/Statement.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;

namespace {

// A subquery can read data affected by evaluation of the input. Keep it on
// the replay path even if its own select list appears deterministic.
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

dsc readValue(const SortedStream::SortMap::Item& item, UCHAR* row)
{
	auto desc = item.desc;
	desc.dsc_address = row[item.flagOffset] ? nullptr : row + (IPTR) desc.dsc_address;
	return desc;
}

} // namespace


bool RollupStream::isSupported(thread_db* tdbb, const GroupingSetsDesc& grouping, const MapNode& map)
{
	// BLR describes the sets, independent of the SQL spelling. For a full
	// rollup each prefix occurs exactly once, from all keys down to ().
	const unsigned count = grouping.keys.getCount();
	if (!count || grouping.setCount != count + 1)
		return false;

	// A wide aggregate map can require more memory than the whole request
	// when multiplied by the number of levels. Replay one set at a time then.
	if (map.sourceList.getCount() > Statement::MAX_REQUEST_SIZE / sizeof(AggregateState) / grouping.setCount)
		return false;

	for (unsigned i = 0; i <= count; ++i)
	{
		for (unsigned k = 0; k < count; ++k)
		{
			if (grouping.contains(i, k) != (k < count - i))
				return false;
		}
	}

	// The sort stores the argument once per input row for all levels.
	for (const auto& source : map.sourceList)
	{
		const auto agg = nodeAs<AggNode>(source);
		if (!agg || !agg->getIndependentAgg() ||
			(agg->arg && (hasSubquery(agg->arg) || !agg->arg->deterministic(tdbb))))
		{
			return false;
		}
	}

	return true;
}


RollupStream* RollupStream::tryCreate(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RecordSource* next)
{
	if (!isSupported(tdbb, *grouping, *map))
		return nullptr;

	const unsigned keys = grouping->keys.getCount();
	const unsigned aggregates = map->sourceList.getCount();

	// Layout: sort keys, original values for non-reversible keys, aggregate
	// arguments. Reversible keys refer directly to the sort key bytes.
	auto& pool = csb->csb_pool;
	auto sortMap = FB_NEW_POOL(pool) SortedStream::SortMap(pool);
	sortMap->flags = SortedStream::FLAG_UNIQUE;
	sortMap->items.getBuffer(2 * keys + aggregates);
	sortMap->keyItems.getBuffer(2 * keys);
	auto items = sortMap->items.begin();
	for (unsigned i = 0; i < keys; ++i)
	{
		auto& key = grouping->keys[i];
		dsc desc;
		key->getDesc(tdbb, csb, &desc);
		sortMap->makeKey(tdbb, i, key, desc, ORDER_ASC, NULLS_DEFAULT);
		auto& original = items[keys + i];
		original.reset(key, items[i].flagOffset);
		original.desc = desc;
	}

	ULONG length = sortMap->keyLength + aggregates;
	const auto reserve = [&](dsc& desc)
	{
		if (desc.dsc_dtype >= dtype_aligned)
			length = FB_ALIGN(length, type_alignments[desc.dsc_dtype]);

		desc.dsc_address = (UCHAR*)(IPTR) length;
		length += desc.dsc_length;
	};

	for (unsigned i = 0; i < keys; ++i)
	{
		auto& desc = items[keys + i].desc;
		if (SortedStream::hasVolatileKey(&desc))
			reserve(desc);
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

		if (agg->aggInfo.blr == blr_agg_count2)
		{
			// COUNT(expr) only needs nullness. Its flag doubles as the
			// non-null placeholder, even for a very wide argument.
			item.desc.makeBoolean((UCHAR*)(IPTR) item.flagOffset);
			continue;
		}

		agg->arg->getDesc(tdbb, csb, &item.desc);
		// SUM(INT128) has no wider accumulator. A different input order
		// for a subtotal can introduce or hide an intermediate overflow.
		if (agg->aggInfo.blr == blr_agg_total && item.desc.dsc_dtype == dtype_int128)
			return nullptr;

		reserve(item.desc);
	}

	// finish() may append a length for each varying sort key.
	if (ROUNDUP(length, sizeof(SLONG)) + keys * sizeof(USHORT) > MAX_SORT_RECORD)
		return nullptr;

	sortMap->finish(length);
	return FB_NEW_POOL(pool) RollupStream(csb, stream, *grouping, *map, next, *sortMap);
}


RollupStream::RollupStream(CompilerScratch* csb, StreamType stream, const GroupingSetsDesc& grouping,
		const MapNode& map, RecordSource* next, const SortedStream::SortMap& sortMap)
	: RecordStream(csb, stream),
	  m_grouping(grouping),
	  m_map(map),
	  m_next(next),
	  m_sortMap(sortMap)
{
	m_impure = csb->allocImpure<Impure>();
	m_cardinality = MINIMUM_CARDINALITY;	// the grand total
	double estimate = next->getCardinality();
	for (unsigned i = 0; i < grouping.keys.getCount(); ++i)
	{
		estimate *= REDUCE_SELECTIVITY_FACTOR_EQUALITY;
		m_cardinality += MAX(estimate, MINIMUM_CARDINALITY);
	}
}


void RollupStream::internalOpen(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());
	impure->level = impure->common = -1;
	impure->pending = nullptr;
	impure->eof = false;
	impure->irsb_flags = irsb_open | irsb_first;
	m_next->open(tdbb);
}


void RollupStream::sortInput(thread_db* tdbb, Request* request, Impure* impure) const
{
	const unsigned keys = m_grouping.keys.getCount();
	const unsigned aggregates = m_map.sourceList.getCount();
	auto& pool = *tdbb->getDefaultPool();
	impure->keys = FB_NEW_POOL(pool) impure_value[2 * keys]();
	impure->pendingKeys = impure->keys + keys;
	if (aggregates)
		impure->states = FB_NEW_POOL(pool) AggregateState[aggregates * m_grouping.setCount];

	impure->sort = FB_NEW_POOL(request->req_sorts.getPool()) Sort(tdbb->getDatabase(),
		&request->req_sorts, m_sortMap.length, m_sortMap.keyItems.getCount(),
		m_sortMap.keyItems.getCount(), m_sortMap.keyItems.begin(), nullptr, 0);

	// Sort only what the rollup needs. In particular, keep the original
	// collated text beside its sort key without re-evaluating the expression.
	const auto items = m_sortMap.items.begin();
	while (m_next->getRecord(tdbb))
	{
		JRD_reschedule(tdbb);
		ULONG* data = nullptr;
		impure->sort->put(tdbb, &data);
		auto row = reinterpret_cast<UCHAR*>(data);
		memset(row, 0, m_sortMap.length);

		for (unsigned i = 0; i < keys; ++i)
		{
			auto value = EVL_expr(tdbb, request, items[i].node);
			m_sortMap.putValue(tdbb, row, items[i], value);
			const auto& original = items[keys + i];
			if (original.desc.dsc_address != items[i].desc.dsc_address)
				m_sortMap.putValue(tdbb, row, original, value);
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
				m_sortMap.putValue(tdbb, row, item, value);
		}
	}

	impure->sort->sort(tdbb);
}


void RollupStream::openLevel(Impure* impure) const
{
	const unsigned offset = ++impure->level * m_map.sourceList.getCount();
	for (unsigned i = 0; i < m_map.sourceList.getCount(); ++i)
	{
		const auto agg = nodeAs<AggNode>(m_map.sourceList[i]);
		const bool initialized = impure->states[offset + i].init(*agg);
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

	while (impure->level < int(keys))
		openLevel(impure);

	for (unsigned i = 0; i < aggregates; ++i)
	{
		const auto& item = m_sortMap.items[2 * keys + i];
		const auto value = item.node ? readValue(item, impure->pending) : dsc{};
		for (unsigned j = 0; j < m_grouping.setCount; ++j)
			impure->states[j * aggregates + i].accumulate(tdbb, value.dsc_address ? &value : nullptr);
	}
}


void RollupStream::emit(thread_db* tdbb, Impure* impure, Record* record) const
{
	record->reset();
	const unsigned occurrence = m_grouping.keys.getCount() - impure->level;
	GroupingOutput::emit(tdbb, record, m_grouping, occurrence, impure->keys, nullptr);

	const unsigned offset = impure->level * m_map.sourceList.getCount();
	for (unsigned i = 0; i < m_map.sourceList.getCount(); ++i)
	{
		auto& state = impure->states[offset + i];
		const auto id = nodeAs<FieldNode>(m_map.targetList[i])->fieldId;
		if (auto value = state.result())
		{
			auto to = m_format->fmt_desc[id];
			to.dsc_address = record->getData() + (IPTR) to.dsc_address;
			MOV_move(tdbb, value, &to, true);
			record->clearNull(id);
		}
		else
			record->setNull(id);

		state.finish();
	}

	--impure->level;
}


bool RollupStream::internalGetRecord(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	auto& rpb = request->req_rpb[m_stream];
	rpb.rpb_number.setValid(false);
	const unsigned keys = m_grouping.keys.getCount();

	// Start reading on the first fetch so a cursor can be cancelled while
	// building the sort, or closed without having read any input.
	if (impure->irsb_flags & irsb_first)
	{
		impure->irsb_flags &= ~irsb_first;
		sortInput(tdbb, request, impure);
	}

	while (impure->irsb_flags & irsb_open)
	{
		JRD_reschedule(tdbb);
		// The sort row stays valid until the next get(). Drain all closing
		// levels one per fetch, then account for the pending row exactly once.
		if (impure->level > impure->common)
		{
			emit(tdbb, impure, rpb.rpb_record);
			rpb.rpb_number.setValid(true);
			return true;
		}

		if (impure->eof)
			return false;

		if (impure->pending)
			consume(tdbb, impure);

		ULONG* data = nullptr;
		impure->sort->get(tdbb, &data);
		impure->pending = reinterpret_cast<UCHAR*>(data);
		if (!data)
		{
			impure->eof = true;
			impure->common = -1;
			if (impure->level < 0)
				openLevel(impure);	// Empty input still produces the grand total.
			continue;
		}

		for (unsigned i = 0; i < keys; ++i)
			impure->pendingKeys[i].vlu_desc = readValue(m_sortMap.items[keys + i], impure->pending);

		if (impure->level >= 0)
			impure->common = firstChangedKey(tdbb, keys, impure->keys, impure->pendingKeys);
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
	const unsigned active = (impure->level + 1) * m_map.sourceList.getCount();
	for (unsigned i = 0; i < active; ++i)
		impure->states[i].finish();
	delete[] impure->states;
	impure->states = nullptr;
	if (impure->keys)
	{
		for (unsigned i = 0; i < m_grouping.keys.getCount(); ++i)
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
	plan += "SORT (";
	m_next->getLegacyPlan(tdbb, plan, level + 1);
	plan += ")";
}

void RollupStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "RollupStream";
	planEntry.lines.add().text.printf("Aggregate (grouping sets: %u, single-pass rollup)",
		unsigned(m_grouping.setCount));
	printOptInfo(planEntry.lines);
	auto& sort = planEntry.lines.add();
	sort.level = 1;
	sort.text.printf("Sort (record length: %" ULONGFORMAT", key length: %" ULONGFORMAT")",
		m_sortMap.length, m_sortMap.keyLength);
	planEntry.recordLength = m_sortMap.length;
	planEntry.keyLength = m_sortMap.keyLength;

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 2, recurse);
}
