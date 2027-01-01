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
#include "../jrd/jrd.h"
#include "../dsql/Nodes.h"
#include "../dsql/ExprNodes.h"
#include "../dsql/AggNodes.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/exe_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/vio_proto.h"
#include "../jrd/optimizer/Optimizer.h"

#include "RecordSource.h"

using namespace Firebird;
using namespace Jrd;

namespace
{
	// Lightweight cursor over a shared BufferedStream.
	// Opening/closing this cursor resets its own read position without re-executing
	// or closing the underlying BufferedStream.
	class BufferedStreamCursor final : public RecordSource
	{
		struct Impure final : public RecordSource::Impure
		{
			SINT64 position;
		};

	public:
		BufferedStreamCursor(CompilerScratch* csb, BufferedStream* buffer)
			: RecordSource(csb),
			  m_buffer(buffer)
		{
			fb_assert(m_buffer);
			m_impure = csb->allocImpure<Impure>();
			m_cardinality = buffer->getCardinality();
		}

		void close(thread_db* tdbb) const override
		{
			Request* const request = tdbb->getRequest();
			Impure* const impure = request->getImpure<Impure>(m_impure);

			if (impure->irsb_flags & irsb_open)
				impure->irsb_flags &= ~irsb_open;
		}

		bool refetchRecord(thread_db* tdbb) const override
		{
			return m_buffer->refetchRecord(tdbb);
		}

		WriteLockResult lockRecord(thread_db* /*tdbb*/) const override
		{
			status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
		}

		void getLegacyPlan(thread_db* /*tdbb*/, string& /*plan*/, unsigned /*level*/) const override
		{
		}

		void markRecursive() override
		{
			m_buffer->markRecursive();
		}

		void invalidateRecords(Request* request) const override
		{
			m_buffer->invalidateRecords(request);
		}

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override
		{
			m_buffer->findUsedStreams(streams, expandAll);
		}

		bool isDependent(const StreamList& streams) const override
		{
			return m_buffer->isDependent(streams);
		}

		void nullRecords(thread_db* tdbb) const override
		{
			m_buffer->nullRecords(tdbb);
		}

	protected:
		void internalGetPlan(thread_db* /*tdbb*/, PlanEntry& planEntry,
			unsigned /*level*/, bool /*recurse*/) const override
		{
			planEntry.className = "BufferedStreamCursor";
			planEntry.lines.add().text = "Buffer Scan";
			printOptInfo(planEntry.lines);
		}

		void internalOpen(thread_db* tdbb) const override
		{
			Request* const request = tdbb->getRequest();
			Impure* const impure = request->getImpure<Impure>(m_impure);

			impure->irsb_flags = irsb_open;
			impure->position = 0;
		}

		bool internalGetRecord(thread_db* tdbb) const override
		{
			Request* const request = tdbb->getRequest();
			Impure* const impure = request->getImpure<Impure>(m_impure);

			if (!(impure->irsb_flags & irsb_open))
				return false;

			m_buffer->locate(tdbb, impure->position);
			if (!m_buffer->getRecord(tdbb))
				return false;

			++impure->position;
			return true;
		}

	private:
		NestConst<BufferedStream> m_buffer;
	};
} // anonymous namespace


// ---------------------------------------
// Data access: single-pass rollup stream
// ---------------------------------------

RollupStream::RollupStream(thread_db* /*tdbb*/, CompilerScratch* csb, StreamType stream,
		MapNode* map, const Array<USHORT>& mapDimIndices, ULONG groupingMaskImpure,
		const AggregateSourceNode::RollupChain& chain, RecordSource* next)
	: RecordStream(csb, stream),
	  m_next(next),
	  m_keyExpressions(chain.sort ? &chain.sort->expressions : nullptr),
	  m_groupingMaskImpure(groupingMaskImpure),
	  m_levels(csb->csb_pool),
	  m_dimEntries(csb->csb_pool),
	  m_groupingEntries(csb->csb_pool),
	  m_constEntries(csb->csb_pool)
{
	fb_assert(m_next);
	fb_assert(map);
	fb_assert(chain.levels.hasData());

	m_impure = csb->allocImpure<Impure>();

	double totalCard = 0.0;
	for (const auto& srcLevel : chain.levels)
	{
		Level& dstLevel = m_levels.add();
		dstLevel.prefixLen = srcLevel.prefixLen;
		dstLevel.repeatCount = srcLevel.repeatCount;
		dstLevel.aggMap = srcLevel.aggMap;
		dstLevel.activeMask.clear();

		for (const USHORT dimIdx : srcLevel.activeDims)
			dstLevel.activeMask.set(dimIdx);

		double levelCard = next->getCardinality();
		if (srcLevel.prefixLen == 0)
			levelCard = MINIMUM_CARDINALITY;
		else
		{
			for (USHORT k = 0; k < srcLevel.prefixLen; ++k)
				levelCard *= REDUCE_SELECTIVITY_FACTOR_EQUALITY;
		}
		totalCard += levelCard * srcLevel.repeatCount;
	}

	m_cardinality = MAX(totalCard, MINIMUM_CARDINALITY);

	for (FB_SIZE_T i = 0; i < map->sourceList.getCount(); ++i)
	{
		ValueExprNode* const source = map->sourceList[i];
		ValueExprNode* const target = map->targetList[i];
		const USHORT dimIdx = (i < mapDimIndices.getCount()) ? mapDimIndices[i] : MAX_USHORT;

		if (dimIdx != MAX_USHORT)
		{
			DimMapEntry entry;
			entry.target = target;
			entry.chainKeyPos = -1;

			for (FB_SIZE_T k = 0; k < chain.keyDims.getCount(); ++k)
			{
				if (chain.keyDims[k] == dimIdx)
				{
					entry.chainKeyPos = static_cast<SSHORT>(k);
					break;
				}
			}

			m_dimEntries.add(entry);
		}
		else if (nodeIs<GroupingNode>(source))
		{
			ExprMapEntry entry;
			entry.source = source;
			entry.target = target;
			m_groupingEntries.add(entry);
		}
		else if (!nodeIs<AggNode>(source))
		{
			ExprMapEntry entry;
			entry.source = source;
			entry.target = target;
			m_constEntries.add(entry);
		}
	}
}

void RollupStream::internalOpen(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	Impure* const impure = getImpure(request);

	impure->irsb_flags = irsb_open;
	impure->state = STATE_INIT;
	impure->emitLevel = -1;
	impure->emitStopLevel = 0;
	impure->remainingRepeats = 0;
	impure->levelsInitialized = false;

	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());

	const unsigned keyCount = m_keyExpressions ? m_keyExpressions->getCount() : 0;
	if (!impure->groupValues && keyCount > 0)
	{
		impure->groupValues = FB_NEW_POOL(*tdbb->getDefaultPool()) impure_value[keyCount];
		memset(impure->groupValues, 0, sizeof(impure_value) * keyCount);
	}

	m_next->open(tdbb);
}

void RollupStream::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	invalidateRecords(request);

	Impure* const impure = getImpure(request);

	if (impure->irsb_flags & irsb_open)
	{
		finishAllLevels(tdbb, request, impure);
		impure->irsb_flags &= ~irsb_open;
		m_next->close(tdbb);
	}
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
	m_next->getLegacyPlan(tdbb, plan, level);
}

void RollupStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "RollupStream";

	string line;
	line.printf("Rollup (%u %s)",
		static_cast<unsigned>(m_levels.getCount()),
		m_levels.getCount() == 1 ? "level" : "levels");
	planEntry.lines.add().text = line;
	printOptInfo(planEntry.lines);

	if (recurse)
	{
		++level;
		m_next->getPlan(tdbb, planEntry.children.add(), level, recurse);
	}
}

void RollupStream::cacheGroupValues(thread_db* tdbb, Request* request, impure_value* values) const
{
	if (!m_keyExpressions)
		return;

	for (FB_SIZE_T i = 0; i < m_keyExpressions->getCount(); ++i)
	{
		const ValueExprNode* const from = (*m_keyExpressions)[i];
		impure_value* const target = &values[i];

		dsc* const desc = EVL_expr(tdbb, request, from);
		if (!desc)
			target->vlu_desc.dsc_address = nullptr;
		else
			EVL_make_value(tdbb, desc, target);
	}
}

int RollupStream::findFirstChangedKey(thread_db* tdbb, Request* request, impure_value* values) const
{
	if (!m_keyExpressions)
		return -1;

	for (FB_SIZE_T i = 0; i < m_keyExpressions->getCount(); ++i)
	{
		const ValueExprNode* const from = (*m_keyExpressions)[i];
		impure_value* const vtemp = &values[i];

		dsc* const desc = EVL_expr(tdbb, request, from);
		if (!desc)
		{
			if (vtemp->vlu_desc.dsc_address)
				return static_cast<int>(i);
		}
		else if (!vtemp->vlu_desc.dsc_address)
			return static_cast<int>(i);
		else if (MOV_compare(tdbb, desc, &vtemp->vlu_desc) != 0)
			return static_cast<int>(i);
	}

	return -1;
}

void RollupStream::aggInit(thread_db* tdbb, Request* request, const MapNode* map) const
{
	for (const auto& source : map->sourceList)
	{
		const AggNode* const aggNode = nodeAs<AggNode>(source);
		fb_assert(aggNode);
		aggNode->aggInit(tdbb, request);
	}
}

void RollupStream::aggPass(thread_db* tdbb, Request* request, const MapNode* map) const
{
	for (const auto& source : map->sourceList)
	{
		const AggNode* const aggNode = nodeAs<AggNode>(source);
		fb_assert(aggNode);
		aggNode->aggPass(tdbb, request);
	}
}

void RollupStream::aggFinish(thread_db* tdbb, Request* request, const MapNode* map) const
{
	for (const auto& source : map->sourceList)
	{
		const AggNode* const aggNode = nodeAs<AggNode>(source);
		fb_assert(aggNode);
		aggNode->aggFinish(tdbb, request);
	}
}

void RollupStream::finishAllLevels(thread_db* tdbb, Request* request, Impure* impure) const
{
	if (!impure->levelsInitialized)
		return;

	for (const auto& lvl : m_levels)
		aggFinish(tdbb, request, lvl.aggMap);

	impure->levelsInitialized = false;
}

void RollupStream::emitLevel(thread_db* tdbb, Request* request, Impure* impure,
	FB_SIZE_T lvlIdx, bool emptyInput) const
{
	const Level& lvl = m_levels[lvlIdx];
	Record* const record = request->req_rpb[m_stream].rpb_record;

	*request->getImpure<ImpureGrouping>(m_groupingMaskImpure) = lvl.activeMask;

	for (const auto& entry : m_dimEntries)
	{
		const FieldNode* const field = nodeAs<FieldNode>(entry.target);
		const USHORT id = field->fieldId;

		if (!emptyInput && entry.chainKeyPos >= 0 &&
			static_cast<USHORT>(entry.chainKeyPos) < lvl.prefixLen)
		{
			impure_value* const cached = &impure->groupValues[entry.chainKeyPos];
			if (!cached->vlu_desc.dsc_address)
				record->setNull(id);
			else
			{
				MOV_move(tdbb, &cached->vlu_desc, EVL_assign_to(tdbb, entry.target));
				record->clearNull(id);
			}
		}
		else
			record->setNull(id);
	}

	for (const auto& entry : m_groupingEntries)
		EXE_assignment(tdbb, entry.source, entry.target);

	for (const auto& entry : m_constEntries)
		EXE_assignment(tdbb, entry.source, entry.target);

	const NestValueArray& sources = lvl.aggMap->sourceList;
	const NestValueArray& targets = lvl.aggMap->targetList;

	for (FB_SIZE_T i = 0; i < sources.getCount(); ++i)
	{
		const AggNode* const aggNode = nodeAs<AggNode>(sources[i]);
		const FieldNode* const field = nodeAs<FieldNode>(targets[i]);
		const USHORT id = field->fieldId;

		dsc* const desc = aggNode->execute(tdbb, request);
		if (!desc || !desc->dsc_dtype)
			record->setNull(id);
		else
		{
			MOV_move(tdbb, desc, EVL_assign_to(tdbb, targets[i]));
			record->clearNull(id);
		}
	}
}

bool RollupStream::internalGetRecord(thread_db* tdbb) const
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

	if (impure->remainingRepeats > 0)
	{
		--impure->remainingRepeats;
		rpb->rpb_number.setValid(true);
		return true;
	}

	try
	{
		while (true)
		{
			switch (impure->state)
			{
				case STATE_DONE:
					rpb->rpb_number.setValid(false);
					return false;

				case STATE_EMIT_EMPTY:
				{
					while (impure->emitLevel >= 0)
					{
						const FB_SIZE_T lvlIdx = static_cast<FB_SIZE_T>(impure->emitLevel--);
						const Level& lvl = m_levels[lvlIdx];

						if (lvl.prefixLen == 0)
						{
							aggInit(tdbb, request, lvl.aggMap);
							emitLevel(tdbb, request, impure, lvlIdx, true);
							aggFinish(tdbb, request, lvl.aggMap);
							impure->remainingRepeats = lvl.repeatCount - 1;
							rpb->rpb_number.setValid(true);
							return true;
						}
					}

					impure->state = STATE_DONE;
					rpb->rpb_number.setValid(false);
					return false;
				}

				case STATE_EMIT_EOF:
				{
					if (impure->emitLevel >= 0)
					{
						const FB_SIZE_T lvlIdx = static_cast<FB_SIZE_T>(impure->emitLevel--);
						const Level& lvl = m_levels[lvlIdx];

						emitLevel(tdbb, request, impure, lvlIdx, false);
						aggFinish(tdbb, request, lvl.aggMap);
						impure->remainingRepeats = lvl.repeatCount - 1;
						rpb->rpb_number.setValid(true);
						return true;
					}

					impure->levelsInitialized = false;
					impure->state = STATE_DONE;
					rpb->rpb_number.setValid(false);
					return false;
				}

				case STATE_EMIT_CHANGE:
				{
					if (impure->emitLevel >= impure->emitStopLevel)
					{
						const FB_SIZE_T lvlIdx = static_cast<FB_SIZE_T>(impure->emitLevel--);
						const Level& lvl = m_levels[lvlIdx];

						emitLevel(tdbb, request, impure, lvlIdx, false);
						aggFinish(tdbb, request, lvl.aggMap);
						impure->remainingRepeats = lvl.repeatCount - 1;
						rpb->rpb_number.setValid(true);
						return true;
					}

					// All finished levels [emitStopLevel .. L-1] have been emitted.
					// Re-initialize only those levels and feed the pending row to all levels.
					for (FB_SIZE_T i = static_cast<FB_SIZE_T>(impure->emitStopLevel);
						 i < m_levels.getCount(); ++i)
					{
						aggInit(tdbb, request, m_levels[i].aggMap);
					}

					cacheGroupValues(tdbb, request, impure->groupValues);

					for (const auto& lvl : m_levels)
						aggPass(tdbb, request, lvl.aggMap);

					break;
				}

				case STATE_INIT:
				{
					if (!m_next->getRecord(tdbb))
					{
						impure->state = STATE_EMIT_EMPTY;
						impure->emitLevel = static_cast<FB_SSIZE_T>(m_levels.getCount()) - 1;
						continue;
					}

					for (const auto& lvl : m_levels)
						aggInit(tdbb, request, lvl.aggMap);
					impure->levelsInitialized = true;

					cacheGroupValues(tdbb, request, impure->groupValues);

					for (const auto& lvl : m_levels)
						aggPass(tdbb, request, lvl.aggMap);

					break;
				}
			}

			// Scan input rows until a key change or EOF.
			while (true)
			{
				if (!m_next->getRecord(tdbb))
				{
					impure->state = STATE_EMIT_EOF;
					impure->emitLevel = static_cast<FB_SSIZE_T>(m_levels.getCount()) - 1;
					break;
				}

				const int changeIdx = findFirstChangedKey(tdbb, request, impure->groupValues);
				if (changeIdx >= 0)
				{
					FB_SSIZE_T stopLevel = static_cast<FB_SSIZE_T>(m_levels.getCount());
					for (FB_SIZE_T i = 0; i < m_levels.getCount(); ++i)
					{
						if (m_levels[i].prefixLen > static_cast<USHORT>(changeIdx))
						{
							stopLevel = static_cast<FB_SSIZE_T>(i);
							break;
						}
					}

					if (stopLevel < static_cast<FB_SSIZE_T>(m_levels.getCount()))
					{
						impure->state = STATE_EMIT_CHANGE;
						impure->emitLevel = static_cast<FB_SSIZE_T>(m_levels.getCount()) - 1;
						impure->emitStopLevel = stopLevel;
						break;
					}

					cacheGroupValues(tdbb, request, impure->groupValues);
				}

				for (const auto& lvl : m_levels)
					aggPass(tdbb, request, lvl.aggMap);
			}
		}
	}
	catch (const Exception&)
	{
		finishAllLevels(tdbb, request, impure);
		throw;
	}
}


// --------------------------------------------------------
// Data access: multi-chain grouping sets over BufferedStream
// --------------------------------------------------------

GroupingSetsStream::GroupingSetsStream(thread_db* tdbb, Optimizer* opt, StreamType stream,
		MapNode* map, const Array<USHORT>& mapDimIndices, ULONG groupingMaskImpure,
		ObjectsArray<AggregateSourceNode::RollupChain>& chains, RecordSource* next)
	: RecordStream(opt->getCompilerScratch(), stream),
	  m_buffer(FB_NEW_POOL(opt->getCompilerScratch()->csb_pool)
		  BufferedStream(opt->getCompilerScratch(), next)),
	  m_chains(opt->getCompilerScratch()->csb_pool)
{
	CompilerScratch* const csb = opt->getCompilerScratch();
	m_impure = csb->allocImpure<Impure>();

	StreamList streams;
	m_buffer->findUsedStreams(streams);

	double totalCard = 0.0;

	for (auto& chain : chains)
	{
		RecordSource* chainInput = FB_NEW_POOL(csb->csb_pool) BufferedStreamCursor(csb, m_buffer);

		if (chain.sort)
		{
			chainInput = opt->generateSort(streams, nullptr, chainInput, chain.sort, false, false);
		}

		RollupStream* const rollup = FB_NEW_POOL(csb->csb_pool) RollupStream(
			tdbb, csb, stream, map, mapDimIndices, groupingMaskImpure, chain, chainInput);

		m_chains.add(rollup);
		totalCard += rollup->getCardinality();
	}

	m_cardinality = MAX(totalCard, MINIMUM_CARDINALITY);
}

void GroupingSetsStream::internalOpen(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	Impure* const impure = request->getImpure<Impure>(m_impure);

	impure->irsb_flags = irsb_open;
	impure->currentChain = 0;
	impure->chainOpen = false;

	VIO_record(tdbb, &request->req_rpb[m_stream], m_format, tdbb->getDefaultPool());
	m_buffer->open(tdbb);
}

void GroupingSetsStream::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	invalidateRecords(request);

	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (impure->irsb_flags & irsb_open)
	{
		if (impure->chainOpen && impure->currentChain < m_chains.getCount())
		{
			m_chains[impure->currentChain]->close(tdbb);
			impure->chainOpen = false;
		}

		m_buffer->close(tdbb);
		impure->irsb_flags &= ~irsb_open;
	}
}

bool GroupingSetsStream::refetchRecord(thread_db* tdbb) const
{
	return m_buffer->refetchRecord(tdbb);
}

WriteLockResult GroupingSetsStream::lockRecord(thread_db* /*tdbb*/) const
{
	status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
}

void GroupingSetsStream::markRecursive()
{
	m_buffer->markRecursive();
	for (auto chain : m_chains)
		chain->markRecursive();
}

void GroupingSetsStream::invalidateRecords(Request* request) const
{
	m_buffer->invalidateRecords(request);
}

void GroupingSetsStream::findUsedStreams(StreamList& streams, bool expandAll) const
{
	RecordStream::findUsedStreams(streams);

	if (expandAll)
		m_buffer->findUsedStreams(streams, true);
}

bool GroupingSetsStream::isDependent(const StreamList& streams) const
{
	return m_buffer->isDependent(streams);
}

void GroupingSetsStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	m_buffer->getLegacyPlan(tdbb, plan, level);
}

void GroupingSetsStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
	unsigned level, bool recurse) const
{
	planEntry.className = "GroupingSetsStream";

	string line;
	line.printf("Grouping Sets (%u chains)", static_cast<unsigned>(m_chains.getCount()));
	planEntry.lines.add().text = line;
	printOptInfo(planEntry.lines);

	if (recurse)
	{
		++level;
		m_buffer->getPlan(tdbb, planEntry.children.add(), level, recurse);

		for (const auto chain : m_chains)
			chain->getPlan(tdbb, planEntry.children.add(), level, recurse);
	}
}

bool GroupingSetsStream::internalGetRecord(thread_db* tdbb) const
{
	JRD_reschedule(tdbb);

	Request* const request = tdbb->getRequest();
	record_param* const rpb = &request->req_rpb[m_stream];
	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (!(impure->irsb_flags & irsb_open))
	{
		rpb->rpb_number.setValid(false);
		return false;
	}

	while (impure->currentChain < m_chains.getCount())
	{
		const RollupStream* const chain = m_chains[impure->currentChain];

		if (!impure->chainOpen)
		{
			chain->open(tdbb);
			impure->chainOpen = true;
		}

		if (chain->getRecord(tdbb))
			return true;

		chain->close(tdbb);
		impure->chainOpen = false;
		++impure->currentChain;
	}

	rpb->rpb_number.setValid(false);
	return false;
}
