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
#include "../dsql/ExprNodes.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;


// Aggregate fields are assigned by evaluateGroup. The first row of the next
// group may already be pending, so use the cached keys of the completed group.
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

		auto from = values[positions[output.keyId]].vlu_desc;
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


// Only replay inputs whose values are preserved by BufferedStream. In
// particular, do not evaluate arbitrary expressions once per occurrence.
bool GroupingSetsStream::supports(const RseNode& rse, const GroupingSetsDesc& grouping,
	const MapNode& map)
{
	if (rse.rse_relations.getCount() != 1 || !nodeIs<RelationSourceNode>(rse.rse_relations[0]))
		return false;

	const auto stream = rse.rse_relations[0]->getStream();
	const auto simple = [stream](const ValueExprNode* node)
	{
		const auto field = nodeAs<FieldNode>(node);
		return (field && field->fieldStream == stream) || nodeIs<LiteralNode>(node);
	};

	for (const auto& key : grouping.keys)
	{
		if (!simple(key))
			return false;
	}

	for (const auto& source : map.sourceList)
	{
		const auto agg = nodeAs<AggNode>(source);
		if (agg->distinct || agg->sort || (agg->arg && !simple(agg->arg)) ||
			(agg->aggInfo.blr != blr_agg_count2 && agg->aggInfo.blr != blr_agg_total))
		{
			return false;
		}
	}

	return true;
}

GroupingSetsStream::GroupingSetsStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
		GroupingSetsDesc* grouping, MapNode* map, RecordSource* next)
	: BaseAggWinStream(tdbb, csb, stream, &grouping->keys, map, false,
		FB_NEW_POOL(csb->csb_pool) BufferedStream(csb, next)),
	  m_grouping(*grouping),
	  m_keyDescs(csb->csb_pool)
{
	for (auto& key : grouping->keys)
	{
		dsc desc;
		key->getDesc(tdbb, csb, &desc);
		m_keyDescs.add(desc);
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
}

void GroupingSetsStream::close(thread_db* tdbb) const
{
	RecordStream::invalidateRecords(tdbb->getRequest());
	const auto impure = tdbb->getRequest()->getImpure<Impure>(m_impure);
	delete impure->sort;
	impure->sort = nullptr;
	delete impure->group;
	impure->group = nullptr;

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
			group.add(m_grouping.keys[i]);
		}
	}

	// The first pass fills the buffer as it reads. Later passes only rewind it.
	if (occurrence)
		m_next->locate(tdbb, 0);

	impure->state = STATE_GROUPING;
	if (group.isEmpty() || (occurrence && !m_next->getCount(tdbb)))
		return;

	// Sort only the active keys and a buffer position. The original values
	// (including text with a collation) stay in the shared input buffer.
	SortedStream::SortMap map(*tdbb->getDefaultPool());
	map.flags = SortedStream::FLAG_UNIQUE;
	map.items.getBuffer(group.getCount());
	map.keyItems.getBuffer(2 * group.getCount());
	for (unsigned i = 0; i < m_grouping.keys.getCount(); ++i)
	{
		if (m_grouping.contains(occurrence, i))
		{
			map.makeKey(tdbb, impure->positions[i], m_grouping.keys[i], m_keyDescs[i],
				ORDER_ASC, NULLS_DEFAULT);
		}
	}

	impure->positionOffset = map.keyLength;
	map.finish(map.keyLength + sizeof(FB_UINT64));

	auto& pool = request->req_sorts.getPool();
	impure->sort = FB_NEW_POOL(pool) Sort(tdbb->getDatabase(), &request->req_sorts,
		map.length, map.keyItems.getCount(), map.keyItems.getCount(), map.keyItems.begin(), nullptr, 0);

	FB_UINT64 position = 0;
	while (m_next->getRecord(tdbb))
	{
		ULONG* data = nullptr;
		impure->sort->put(tdbb, &data);
		auto bytes = reinterpret_cast<UCHAR*>(data);
		map.putRecord(tdbb, request, bytes);
		memcpy(bytes + impure->positionOffset, &position, sizeof(position));
		++position;
	}
	impure->sort->sort(tdbb);
}

bool GroupingSetsStream::fetchRecord(thread_db* tdbb, Request* request) const
{
	const auto impure = request->getImpure<Impure>(m_impure);
	if (impure->sort)
	{
		ULONG* data = nullptr;
		impure->sort->get(tdbb, &data);
		if (!data)
			return false;

		FB_UINT64 position;
		memcpy(&position, reinterpret_cast<UCHAR*>(data) + impure->positionOffset, sizeof(position));
		m_next->locate(tdbb, position);
	}

	return m_next->getRecord(tdbb);
}

bool GroupingSetsStream::internalGetRecord(thread_db* tdbb) const
{
	const auto request = tdbb->getRequest();
	const auto impure = request->getImpure<Impure>(m_impure);
	auto& rpb = request->req_rpb[m_stream];
	rpb.rpb_number.setValid(false);

	while (impure->irsb_flags & irsb_open)
	{
		if (impure->state == STATE_EOF)
		{
			delete impure->sort;
			impure->sort = nullptr;
			if (impure->nextSet == m_grouping.setCount)
				return false;

			JRD_reschedule(tdbb);
			startSet(tdbb, request, impure, impure->nextSet++);
		}

		rpb.rpb_record->reset();
		if (evaluateGroup(tdbb, impure->group, impure->group->isEmpty()))
		{
			GroupingOutput::emit(tdbb, rpb.rpb_record, m_grouping, impure->nextSet - 1,
				impure->groupValues, impure->positions);
			rpb.rpb_number.setValid(true);
			return true;
		}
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
	planEntry.lines.add().text.printf("Aggregate (grouping sets: %u)", unsigned(m_grouping.setCount));
	printOptInfo(planEntry.lines);

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 1, recurse);
}
