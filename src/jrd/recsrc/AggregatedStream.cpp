/*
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
 */

#include "firebird.h"
#include <exception>
#include "../jrd/jrd.h"
#include "../dsql/Nodes.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/exe_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/vio_proto.h"
#include "../jrd/Attachment.h"
#include "../jrd/optimizer/Optimizer.h"

#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;

// ------------------------
// Data access: aggregation
// ------------------------

template <typename ThisType, typename NextType>
BaseAggWinStream<ThisType, NextType>::BaseAggWinStream(thread_db* tdbb, CompilerScratch* csb,
			StreamType stream, const NestValueArray* group, MapNode* groupMap,
			bool oneRowWhenEmpty, NextType* next)
	: RecordStream(csb, stream),
	  m_next(next),
	  m_group(group),
	  m_groupMap(groupMap),
	  m_oneRowWhenEmpty(oneRowWhenEmpty)
{
	fb_assert(m_next);

	m_impure = csb->allocImpure<typename ThisType::Impure>();

	if (group)
	{
		m_cardinality = next->getCardinality();
		for (auto count = group->getCount(); count; count--)
			m_cardinality *= REDUCE_SELECTIVITY_FACTOR_EQUALITY;
	}
	else
		m_cardinality = MINIMUM_CARDINALITY;
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::internalOpen(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	Impure* const impure = getImpure(request);

	impure->irsb_flags = irsb_open;

	impure->state = STATE_GROUPING;

	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());

	unsigned impureCount = m_group ? m_group->getCount() : 0;

	if (!impure->groupValues && impureCount > 0)
	{
		impure->groupValues = FB_NEW_POOL(*tdbb->getDefaultPool()) impure_value[impureCount];
		memset(impure->groupValues, 0, sizeof(impure_value) * impureCount);
	}

	m_next->open(tdbb);
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();

	invalidateRecords(request);

	Impure* const impure = getImpure(request);

	if (impure->irsb_flags & irsb_open)
	{
		impure->irsb_flags &= ~irsb_open;

		try
		{
			if (m_groupMap)
				aggFinish(tdbb, request, m_groupMap);
		}
		catch (const Exception&)
		{
			// A failing ON FINISH must not keep the input buffer open.
			m_next->close(tdbb);
			throw;
		}

		m_next->close(tdbb);
	}
}

template <typename ThisType, typename NextType>
bool BaseAggWinStream<ThisType, NextType>::refetchRecord(thread_db* tdbb) const
{
	return m_next->refetchRecord(tdbb);
}

template <typename ThisType, typename NextType>
WriteLockResult BaseAggWinStream<ThisType, NextType>::lockRecord(thread_db* /*tdbb*/) const
{
	status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::markRecursive()
{
	m_next->markRecursive();
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::invalidateRecords(Request* request) const
{
	m_next->invalidateRecords(request);
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::findUsedStreams(StreamList& streams,
	bool expandAll) const
{
	RecordStream::findUsedStreams(streams);

	if (expandAll)
		m_next->findUsedStreams(streams, true);
}

template <typename ThisType, typename NextType>
bool BaseAggWinStream<ThisType, NextType>::isDependent(const StreamList& streams) const
{
	return m_next->isDependent(streams);
}

// Compute the next aggregated record of a value group.
template <typename ThisType, typename NextType>
bool BaseAggWinStream<ThisType, NextType>::evaluateGroup(thread_db* tdbb,
	const NestValueArray* group, bool oneRowWhenEmpty, unsigned* commonPrefix) const
{
	Request* const request = tdbb->getRequest();

	JRD_reschedule(tdbb);

	Impure* const impure = getImpure(request);

	// if we found the last record last time, we're all done
	if (impure->state == STATE_EOF)
		return false;

	try
	{
		if (m_groupMap)
			aggInit(tdbb, request, m_groupMap);

		// If there isn't a record pending, open the stream and get one

		if (!getNextRecord(tdbb, request))
		{
			impure->state = STATE_EOF;

			if (!oneRowWhenEmpty)
			{
				if (m_groupMap)
					aggFinish(tdbb, request, m_groupMap);
				return false;
			}
		}
		else
		{
			// A chain keeps the representative value of each still-open prefix.
			cacheValues(tdbb, request, group, impure->groupValues, DummyAdjustFunctor(),
				commonPrefix ? *commonPrefix : 0);
			static_cast<const ThisType*>(this)->groupRecord(tdbb, request, true);
		}

		// Loop thru records until either a value change or EOF

		while (impure->state == STATE_GROUPING)
		{
			if (m_groupMap && !aggPass(tdbb, request, m_groupMap->sourceList, m_groupMap->targetList))
				impure->state = STATE_EOF;
			else if (getNextRecord(tdbb, request))
			{
				// In the case of a group by, look for a change in value of any of
				// the columns; if we find one, stop aggregating and return what we have.

				if (lookForChange(tdbb, request, group, NULL, impure->groupValues, commonPrefix))
					impure->state = STATE_FETCHED;
				else
					static_cast<const ThisType*>(this)->groupRecord(tdbb, request, false);
			}
			else
				impure->state = STATE_EOF;
		}

		if (m_groupMap)
			aggExecute(tdbb, request, m_groupMap->sourceList, m_groupMap->targetList);
	}
	catch (const Exception&)
	{
		if (m_groupMap)
			aggFinish(tdbb, request, m_groupMap);
		throw;
	}

	return true;
}

// Initialize the aggregate record
template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::aggInit(thread_db* tdbb, Request* request,
	const MapNode* map) const
{
	const NestConst<ValueExprNode>* const sourceEnd = map->sourceList.end();

	for (const NestConst<ValueExprNode>* source = map->sourceList.begin(),
			*target = map->targetList.begin();
		 source != sourceEnd;
		 ++source, ++target)
	{
		const AggNode* aggNode = nodeAs<AggNode>(*source);

		if (aggNode)
			aggNode->aggInit(tdbb, request);
		else if (nodeIs<LiteralNode>(*source))
			EXE_assignment(tdbb, *source, *target);
	}
}

// Go through and compute all the aggregates on this record
template <typename ThisType, typename NextType>
bool BaseAggWinStream<ThisType, NextType>::aggPass(thread_db* tdbb, Request* request,
	const NestValueArray& sourceList, const NestValueArray& targetList) const
{
	bool ret = true;
	const NestConst<ValueExprNode>* const sourceEnd = sourceList.end();

	for (const NestConst<ValueExprNode>* source = sourceList.begin(),
			*target = targetList.begin();
		 source != sourceEnd;
		 ++source, ++target)
	{
		const AggNode* aggNode = nodeAs<AggNode>(*source);

		if (aggNode)
		{
			if (aggNode->aggPass(tdbb, request))
			{
				// If a max or min has been mapped to an index, then the first record is the EOF.
				if (aggNode->indexed)
					ret = false;
			}
		}
		else
			EXE_assignment(tdbb, *source, *target);
	}

	return ret;
}

template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::aggExecute(thread_db* tdbb, Request* request,
	const NestValueArray& sourceList, const NestValueArray& targetList) const
{
	const NestConst<ValueExprNode>* const sourceEnd = sourceList.end();

	for (const NestConst<ValueExprNode>* source = sourceList.begin(),
			*target = targetList.begin();
		 source != sourceEnd;
		 ++source, ++target)
	{
		const AggNode* aggNode = nodeAs<AggNode>(*source);

		if (aggNode)
		{
			const FieldNode* field = nodeAs<FieldNode>(*target);
			const USHORT id = field->fieldId;
			Record* record = request->req_rpb[field->fieldStream].rpb_record;

			dsc* desc = aggNode->execute(tdbb, request);
			if (!desc || !desc->dsc_dtype)
				record->setNull(id);
			else
			{
				MOV_move(tdbb, desc, EVL_assign_to(tdbb, *target));
				record->clearNull(id);
			}
		}
	}
}

// Release every aggregate even if a user-defined finalizer fails.
template <typename ThisType, typename NextType>
void BaseAggWinStream<ThisType, NextType>::aggFinish(thread_db* tdbb, Request* request,
	const MapNode* map) const
{
	std::exception_ptr failure;

	for (const auto& source : map->sourceList)
	{
		if (const auto aggNode = nodeAs<AggNode>(source))
		{
			try
			{
				aggNode->aggFinish(tdbb, request);
			}
			catch (const Exception&)
			{
				if (!failure)
					failure = std::current_exception();
			}
		}
	}

	if (failure)
		std::rethrow_exception(failure);
}

// Look for change in the values of a group/order.
// A cached SQL NULL has no address. A freshly evaluated SQL NULL has no descriptor.
static int compareKey(thread_db* tdbb, const dsc* value, const dsc& previous,
	const SortNode* sort, unsigned index)
{
	if (!value || !previous.dsc_address)
	{
		if (!value && !previous.dsc_address)
			return 0;

		const int nullOrder = sort && sort->getEffectiveNullOrder(index) == NULLS_LAST ? -1 : 1;
		return value ? nullOrder : -nullOrder;
	}

	const int order = MOV_compare(tdbb, value, &previous);
	return sort && sort->direction[index] == ORDER_DESC ? -order : order;
}

unsigned Jrd::firstChangedKey(thread_db* tdbb, unsigned count,
	const impure_value* previous, const impure_value* current)
{
	for (unsigned i = 0; i < count; ++i)
	{
		const auto& value = current[i].vlu_desc;
		if (compareKey(tdbb, value.dsc_address ? &value : nullptr, previous[i].vlu_desc, nullptr, i))
			return i;
	}

	return count;
}

template <typename ThisType, typename NextType>
int BaseAggWinStream<ThisType, NextType>::lookForChange(thread_db* tdbb, Request* request,
	const NestValueArray* group, const SortNode* sort, impure_value* values, unsigned* commonPrefix) const
{
	if (!group)
		return 0;

	for (unsigned i = 0; i < group->getCount(); ++i)
	{
		dsc temp;
		const auto value = static_cast<const ThisType*>(this)->getGroupValue(
			tdbb, request, (*group)[i], i, temp);
		if (const int order = compareKey(tdbb, value, values[i].vlu_desc, sort, i))
		{
			if (commonPrefix)
				*commonPrefix = i;
			return order;
		}
	}

	return 0;
}

template <typename ThisType, typename NextType>
bool BaseAggWinStream<ThisType, NextType>::getNextRecord(thread_db* tdbb, Request* request) const
{
	Impure* const impure = getImpure(request);

	if (impure->state == STATE_FETCHED)
	{
		impure->state = STATE_GROUPING;
		return true;
	}
	else
		return static_cast<const ThisType*>(this)->fetchRecord(tdbb, request);
}

// Export the template for record sources defined in other translation units.
template class Jrd::BaseAggWinStream<GroupingSetsStream, BufferedStream>;
template class Jrd::BaseAggWinStream<WindowedStream::WindowStream, BaseBufferedStream>;

// ------------------------------

AggregatedStream::AggregatedStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
			const NestValueArray* group, MapNode* map, RecordSource* next)
	: BaseAggWinStream(tdbb, csb, stream, group, map, !group, next)
{
	fb_assert(map);
}

void AggregatedStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	m_next->getLegacyPlan(tdbb, plan, level);
}

void AggregatedStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const
{
	planEntry.className = "AggregatedStream";

	planEntry.lines.add().text = "Aggregate";
	printOptInfo(planEntry.lines);

	if (recurse)
	{
		++level;
		m_next->getPlan(tdbb, planEntry.children.add(), level, recurse);
	}
}

bool AggregatedStream::internalGetRecord(thread_db* tdbb) const
{
	JRD_reschedule(tdbb);

	Request* const request = tdbb->getRequest();
	record_param* const rpb = &request->req_rpb[m_stream];
	Impure* const impure = getImpure(request);

	if (!(impure->irsb_flags & irsb_open))
	{
		rpb->rpb_number.setValid(false);
		return false;
	}

	if (!evaluateGroup(tdbb))
	{
		rpb->rpb_number.setValid(false);
		return false;
	}

	rpb->rpb_number.setValid(true);
	return true;
}
