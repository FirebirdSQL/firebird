/*
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  The Original Code was created by Adriano dos Santos Fernandes
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2009 Adriano dos Santos Fernandes <adrianosf@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "../dsql/Nodes.h"
#include "../jrd/mov_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/exe_proto.h"
#include "../jrd/par_proto.h"
#include "../jrd/vio_proto.h"
#include "../common/utils_proto.h"
#include "../jrd/optimizer/Optimizer.h"
#include "RecordSource.h"
#include <bit>
#include <exception>

using namespace Firebird;
using namespace Jrd;

// ------------------------------
// Data access: window expression
// ------------------------------

namespace
{
	// Arithmetic errors that partial results of the incremental aggregation may raise even when
	// the aggregation of the whole frame does not.
	bool isArithmeticOverflow(const status_exception& ex)
	{
		const auto status = ex.value();

		return fb_utils::containsErrorCode(status, isc_exception_integer_overflow) ||
			fb_utils::containsErrorCode(status, isc_numeric_out_of_range) ||
			fb_utils::containsErrorCode(status, isc_arith_except);
	}

	// This stream makes possible to reuse a BufferedStream, so each usage maintains a different
	// cursor position.
	class BufferedStreamWindow : public BaseBufferedStream
	{
		struct Impure : public RecordSource::Impure
		{
			FB_UINT64 irsb_position;
		};

	public:
		BufferedStreamWindow(CompilerScratch* csb, BufferedStream* next);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void locate(thread_db* tdbb, FB_UINT64 position) const override
		{
			Request* const request = tdbb->getRequest();
			Impure* const impure = request->getImpure<Impure>(m_impure);
			impure->irsb_position = position;
		}

		FB_UINT64 getCount(thread_db* tdbb) const override
		{
			return m_next->getCount(tdbb);
		}

		FB_UINT64 getPosition(Request* request) const override
		{
			Impure* const impure = request->getImpure<Impure>(m_impure);
			return impure->irsb_position;
		}

	protected:
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;

	public:
		NestConst<BufferedStream> m_next;
	};

	// BufferedStreamWindow implementation

	BufferedStreamWindow::BufferedStreamWindow(CompilerScratch* csb, BufferedStream* next)
		: BaseBufferedStream(csb),
		  m_next(next)
	{
		m_impure = csb->allocImpure<Impure>();
	}

	void BufferedStreamWindow::internalOpen(thread_db* tdbb) const
	{
		Request* const request = tdbb->getRequest();
		Impure* const impure = request->getImpure<Impure>(m_impure);

		impure->irsb_flags = irsb_open;
		impure->irsb_position = 0;
	}

	void BufferedStreamWindow::close(thread_db* tdbb) const
	{
		Request* const request = tdbb->getRequest();

		invalidateRecords(request);

		Impure* const impure = request->getImpure<Impure>(m_impure);

		if (impure->irsb_flags & irsb_open)
			impure->irsb_flags &= ~irsb_open;
	}

	bool BufferedStreamWindow::internalGetRecord(thread_db* tdbb) const
	{
		Request* const request = tdbb->getRequest();
		Impure* const impure = request->getImpure<Impure>(m_impure);

		if (!(impure->irsb_flags & irsb_open))
			return false;

		m_next->locate(tdbb, impure->irsb_position);
		if (!m_next->getRecord(tdbb))
			return false;

		++impure->irsb_position;
		return true;
	}

	bool BufferedStreamWindow::refetchRecord(thread_db* tdbb) const
	{
		return m_next->refetchRecord(tdbb);
	}

	WriteLockResult BufferedStreamWindow::lockRecord(thread_db* tdbb) const
	{
		return m_next->lockRecord(tdbb);
	}

	void BufferedStreamWindow::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
	{
		m_next->getLegacyPlan(tdbb, plan, level);
	}

	void BufferedStreamWindow::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const
	{
		planEntry.className = "BufferedStreamWindow";

		planEntry.lines.add().text = "Window Buffer";
		printOptInfo(planEntry.lines);

		if (recurse)
		{
			++level;
			m_next->getPlan(tdbb, planEntry.children.add(), level, recurse);
		}
	}

	void BufferedStreamWindow::markRecursive()
	{
		m_next->markRecursive();
	}

	void BufferedStreamWindow::findUsedStreams(StreamList& streams, bool expandAll) const
	{
		m_next->findUsedStreams(streams, expandAll);
	}

	bool BufferedStreamWindow::isDependent(const StreamList& streams) const
	{
		return m_next->isDependent(streams);
	}

	void BufferedStreamWindow::invalidateRecords(Request* request) const
	{
		m_next->invalidateRecords(request);
	}

	void BufferedStreamWindow::nullRecords(thread_db* tdbb) const
	{
		m_next->nullRecords(tdbb);
	}

	// ------------------------------

	SLONG zero = 0;

	struct InitDsc : public dsc
	{
		InitDsc()
		{
			makeLong(0, &zero);
		}
	} zeroDsc;
}	// namespace

// ------------------------------

WindowedStream::WindowedStream(thread_db* tdbb, Optimizer* opt,
			ObjectsArray<WindowSourceNode::Window>& windows, RecordSource* next)
	: RecordSource(opt->getCompilerScratch()),
	  m_joinedStream(nullptr)
{
	const auto csb = opt->getCompilerScratch();

	// The base buffer is needed only by windows without partition and order.
	for (const auto& window : windows)
	{
		if (!window.group && !window.order)
		{
			m_next = FB_NEW_POOL(csb->csb_pool) BufferedStream(csb, next);
			break;
		}
	}

	m_impure = csb->allocImpure<Impure>();
	m_cardinality = next->getCardinality();

	// Process the unpartioned and unordered map, if existent.

	for (auto& window : windows)
	{
		// While here, verify not supported functions/clauses.

		if (window.order ||
			window.frameExtent->unit == FrameExtent::Unit::ROWS ||
			window.frameExtent->unit == FrameExtent::Unit::GROUPS)
		{
			for (const auto& source : window.map->sourceList)
			{
				if (const auto aggNode = nodeAs<AggNode>(source))
				{
					const char* arg = nullptr;

					if (aggNode->distinct)
						arg = "DISTINCT";
					else if (!(aggNode->getCapabilities() & AggNode::CAP_SUPPORTS_WINDOW_FRAME))
						arg = aggNode->aggInfo.name;

					if (arg)
					{
						string msg;
						msg.printf(
							"%s is not supported in windows with ORDER BY or frame by ROWS/GROUPS clauses",
							arg);

						status_exception::raise(
							Arg::Gds(isc_wish_list) <<
							Arg::Gds(isc_random) << msg);
					}
				}
			}
		}

		if (!window.group && !window.order)
		{
			if (!m_joinedStream)
			{
				m_joinedStream = FB_NEW_POOL(csb->csb_pool) WindowStream(tdbb, csb, window.stream,
					nullptr, FB_NEW_POOL(csb->csb_pool) BufferedStreamWindow(csb, m_next),
					nullptr, window.map, window.frameExtent, window.exclusion);
			}
			else
			{
				m_joinedStream = FB_NEW_POOL(csb->csb_pool) WindowStream(tdbb, csb, window.stream,
					nullptr, FB_NEW_POOL(csb->csb_pool) BufferedStream(csb, m_joinedStream),
					nullptr, window.map, window.frameExtent, window.exclusion);
			}

			opt->generateAggregateDistincts(window.map);
		}
	}

	if (!m_joinedStream)
		m_joinedStream = next;

	// Process ordered windows.

	StreamList streams;

	for (auto& window : windows)
	{
#if 0	//// FIXME: This causes problems, for example with FIRST_VALUE.
		//// I think it can be fixed with the help of SlidingWindow.

		// Invert bounds and order if necessary for faster execution.

		// between !{<n> following || unbounded preceding} and unbounded following
		if (window->frameExtent &&
			window->frameExtent->frame2->bound == Frame::Bound::FOLLOWING &&
			!window->frameExtent->frame2->value &&
			!(window->frameExtent->frame1->bound == Frame::Bound::FOLLOWING ||
			  (window->frameExtent->frame1->bound == Frame::Bound::PRECEDING &&
			   !window->frameExtent->frame1->value)))
		{
			if (window->order)
			{
				Array<NullsPlacement>::iterator nullIt = window->order->nullOrder.begin();

				for (Array<SortDirection>::iterator descIt = window->order->direction.begin();
					 descIt != window->order->direction.end();
					 ++descIt, ++nullIt)
				{
					*descIt = !*descIt;

					if (*nullIt == NULLS_FIRST)
						*nullIt = NULLS_LAST;
					else if (*nullIt == NULLS_LAST)
						*nullIt = NULLS_FIRST;
				}
			}

			Frame* temp = window->frameExtent->frame1;
			window->frameExtent->frame1 = window->frameExtent->frame2;
			window->frameExtent->frame2 = temp;

			window->frameExtent->frame1->bound = Frame::Bound::PRECEDING;

			if (window->frameExtent->frame2->bound == Frame::Bound::PRECEDING)
				window->frameExtent->frame2->bound = Frame::Bound::FOLLOWING;
		}
#endif

		// Build the sort key. It's the order items following the window items.

		SortNode* windowOrder;

		if (window.group)
		{
			windowOrder = FB_NEW_POOL(csb->csb_pool) SortNode(csb->csb_pool);
			windowOrder->expressions.join(window.group->expressions);
			windowOrder->direction.join(window.group->direction);
			windowOrder->nullOrder.join(window.group->nullOrder);

			if (window.order)
			{
				windowOrder->expressions.join(window.order->expressions);
				windowOrder->direction.join(window.order->direction);
				windowOrder->nullOrder.join(window.order->nullOrder);
			}
		}
		else
			windowOrder = window.order;

		if (windowOrder)
		{
			// Refresh the stream list based on the last m_joinedStream.
			streams.clear();
			m_joinedStream->findUsedStreams(streams);

			const auto sortedStream =
				opt->generateSort(streams, nullptr, m_joinedStream, windowOrder, false, false);

			m_joinedStream = FB_NEW_POOL(csb->csb_pool) WindowStream(tdbb, csb, window.stream,
				(window.group ? &window.group->expressions : nullptr),
				FB_NEW_POOL(csb->csb_pool) BufferedStream(csb, sortedStream),
				window.order, window.map, window.frameExtent, window.exclusion);

			opt->generateAggregateDistincts(window.map);
		}
	}
}

void WindowedStream::internalOpen(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	Impure* const impure = request->getImpure<Impure>(m_impure);

	impure->irsb_flags = irsb_open;

	if (m_next)
		m_next->open(tdbb);

	m_joinedStream->open(tdbb);
}

void WindowedStream::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();

	invalidateRecords(request);

	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (impure->irsb_flags & irsb_open)
	{
		impure->irsb_flags &= ~irsb_open;
		m_joinedStream->close(tdbb);

		if (m_next)
			m_next->close(tdbb);
	}
}

bool WindowedStream::internalGetRecord(thread_db* tdbb) const
{
	JRD_reschedule(tdbb);

	Request* const request = tdbb->getRequest();
	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (!(impure->irsb_flags & irsb_open))
		return false;

	if (!m_joinedStream->getRecord(tdbb))
		return false;

	return true;
}

bool WindowedStream::refetchRecord(thread_db* tdbb) const
{
	return m_joinedStream->refetchRecord(tdbb);
}

WriteLockResult WindowedStream::lockRecord(thread_db* /*tdbb*/) const
{
	status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
}

void WindowedStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	m_joinedStream->getLegacyPlan(tdbb, plan, level);
}

void WindowedStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const
{
	planEntry.className = "WindowedStream";

	planEntry.lines.add().text = "Window";
	printOptInfo(planEntry.lines);

	if (recurse)
	{
		++level;
		m_joinedStream->getPlan(tdbb, planEntry.children.add(), level, recurse);
	}
}

void WindowedStream::markRecursive()
{
	m_joinedStream->markRecursive();
}

void WindowedStream::invalidateRecords(Request* request) const
{
	m_joinedStream->invalidateRecords(request);
}

void WindowedStream::findUsedStreams(StreamList& streams, bool expandAll) const
{
	m_joinedStream->findUsedStreams(streams, expandAll);
}

bool WindowedStream::isDependent(const StreamList& streams) const
{
	return m_joinedStream->isDependent(streams);
}

void WindowedStream::nullRecords(thread_db* tdbb) const
{
	m_joinedStream->nullRecords(tdbb);
}

// ------------------------------

// Note that we can have NULL order here, in case of window function with shouldCallWinPass
// returning true, with partition, and without order. Example: ROW_NUMBER() OVER (PARTITION BY N).
WindowedStream::WindowStream::WindowStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
			const NestValueArray* group, BaseBufferedStream* next,
			SortNode* order, MapNode* windowMap,
			FrameExtent* frameExtent,
			Exclusion exclusion)
	: BaseAggWinStream(tdbb, csb, stream, group, NULL, false, next),
	  m_order(order),
	  m_windowMap(windowMap),
	  m_frameExtent(frameExtent),
	  m_arithNodes(csb->csb_pool),
	  m_aggSources(csb->csb_pool),
	  m_aggTargets(csb->csb_pool),
	  m_winPassSources(csb->csb_pool),
	  m_winPassTargets(csb->csb_pool),
	  m_exclusion(exclusion),
	  m_invariantOffsets(0)
{
	// Separate nodes that requires the winPass call.
	// While here, verify if some node depends on the frame. If none, it should not be evaluated.

	const NestConst<ValueExprNode>* const sourceEnd = m_windowMap->sourceList.end();

	for (const NestConst<ValueExprNode>* source = m_windowMap->sourceList.begin(),
			*target = m_windowMap->targetList.begin();
		 source != sourceEnd;
		 ++source, ++target)
	{
		const AggNode* aggNode = nodeAs<AggNode>(*source);

		if (aggNode)
		{
			unsigned capabilities = aggNode->getCapabilities();

			if (capabilities & AggNode::CAP_WANTS_AGG_CALLS)
			{
				m_aggSources.add(*source);
				m_aggTargets.add(*target);
			}

			if (capabilities & AggNode::CAP_WANTS_WIN_PASS_CALL)
			{
				m_winPassSources.add(*source);
				m_winPassTargets.add(*target);
			}

			if ((capabilities & AggNode::CAP_WANTS_AGG_CALLS) ||
				(capabilities & AggNode::CAP_USES_WINDOW_FRAME) ||
				(capabilities & AggNode::CAP_RESPECTS_WINDOW_FRAME) == AggNode::CAP_RESPECTS_WINDOW_FRAME)
			{
				m_needsFrame = true;
			}
		}
	}

	// Records are removed from the aggregation only when the frame start moves forward, without
	// exclusion.
	m_supportsAggRemove = m_aggSources.hasData() && m_frameExtent &&
		m_exclusion == Exclusion::NO_OTHERS &&
		!(m_frameExtent->frame1->bound == Frame::Bound::PRECEDING && !m_frameExtent->frame1->value) &&
		!(!m_order && m_frameExtent->unit == FrameExtent::Unit::RANGE);

	// ROWS frames of up to two records with literal offsets never slide with fewer changes than their
	// size, so they are always aggregated again and do not need what aggRemove costs during aggPass.
	if (m_supportsAggRemove && m_frameExtent->unit == FrameExtent::Unit::ROWS)
	{
		const auto getLiteralOffset = [&](const Frame* frame, SINT64& offset)
		{
			if (frame->bound == Frame::Bound::CURRENT_ROW)
			{
				offset = 0;
				return true;
			}

			const auto literal = nodeAs<LiteralNode>(frame->value);

			if (!literal)
				return false;

			offset = MOV_get_int64(tdbb, &literal->litDesc, 0);

			if (offset < 0)
				return false;

			if (frame->bound == Frame::Bound::PRECEDING)
				offset = -offset;

			return true;
		};

		SINT64 startOffset, endOffset;

		if (getLiteralOffset(m_frameExtent->frame1, startOffset) &&
			getLiteralOffset(m_frameExtent->frame2, endOffset) &&
			endOffset - startOffset + 1 <= 2)
		{
			m_supportsAggRemove = false;
		}
	}

	// aggRemove evaluates the arguments again, so they must return the same values as when passed.
	for (const auto source : m_aggSources)
	{
		const auto aggNode = nodeAs<AggNode>(source);

		if (!aggNode->supportsAggRemove(false) || !aggNode->deterministic(tdbb))
			m_supportsAggRemove = false;
	}

	// With exclusion, records are removed from the aggregation in any order.
	m_supportsExclusionRemove = m_aggSources.hasData() && m_exclusion != Exclusion::NO_OTHERS;

	for (const auto source : m_aggSources)
	{
		const auto aggNode = nodeAs<AggNode>(source);

		if (!aggNode->supportsAggRemove(true) || !aggNode->deterministic(tdbb))
			m_supportsExclusionRemove = false;
	}

	if (m_supportsAggRemove || m_supportsExclusionRemove)
	{
		for (auto& source : m_aggSources)
			nodeAs<AggNode>(source.getObject())->prepareAggRemove(csb);
	}

	// Peer groups are needed by RANGE and GROUPS frame bounds, by the pending range of frames without
	// exclusion and by the exclusion of peers. Their ends are found during the partition evaluation,
	// which already reads all its records, avoiding a look-around (and returning back) for each record.
	if (m_order && m_needsFrame)
	{
		const bool rangeOrGroups = m_frameExtent->unit == FrameExtent::Unit::RANGE ||
			m_frameExtent->unit == FrameExtent::Unit::GROUPS;
		const bool unboundedFrame =
			m_frameExtent->frame1->bound == Frame::Bound::PRECEDING && !m_frameExtent->frame1->value &&
			m_frameExtent->frame2->bound == Frame::Bound::FOLLOWING && !m_frameExtent->frame2->value;

		m_usesPeerGroupEnd = (rangeOrGroups && !unboundedFrame) ||
			m_exclusion == Exclusion::GROUP || m_exclusion == Exclusion::TIES;
	}

	m_arithNodes.resize(2);

	if (m_order)
	{
		dsc dummyDesc;

		for (unsigned i = 0; i < 2; ++i)
		{
			Frame* frame = i == 0 ?
				m_frameExtent->frame1 : m_frameExtent->frame2;

			if (m_frameExtent->unit == FrameExtent::Unit::RANGE && frame->value)
			{
				int direction = frame->bound == Frame::Bound::FOLLOWING ? 1 : -1;

				if (m_order->direction[0] == ORDER_DESC)
					direction *= -1;

				m_arithNodes[i] = FB_NEW_POOL(csb->csb_pool) ArithmeticNode(csb->csb_pool,
					(direction == 1 ? blr_add : blr_subtract),
					(csb->blrVersion == 4),
					m_order->expressions[0],
					frame->value);

				// Set parameters as nodFlags and nodScale
				m_arithNodes[i]->getDesc(tdbb, csb, &dummyDesc);
			}

			//// TODO: Better check for invariants.

			if (frame->value &&
				(nodeIs<LiteralNode>(frame->value) ||
				 nodeIs<VariableNode>(frame->value) ||
				 nodeIs<ParameterNode>(frame->value)))
			{
				m_invariantOffsets |= i == 0 ? 0x1 : 0x2;
			}
		}
	}

	(void) m_exclusion;	// avoid warning
}

void WindowedStream::WindowStream::internalOpen(thread_db* tdbb) const
{
	BaseAggWinStream::internalOpen(tdbb);

	Request* const request = tdbb->getRequest();
	Impure* const impure = getImpure(request);

	impure->partitionBlock.startPosition = impure->partitionBlock.endPosition =
		impure->partitionPending = impure->rangePending = 0;
	impure->windowBlock.invalidate();
	impure->rangeScan[0] = impure->rangeScan[1] = MIN_SINT64;
	impure->rangeScanCurrent[0] = impure->rangeScanCurrent[1] = true;
	impure->peerGroupStart = impure->peerGroupEnd = MIN_SINT64;
	impure->groupIndex = -1;
	impure->groupScanIndex[0] = impure->groupScanIndex[1] = 0;
	impure->groupScanStart[0] = impure->groupScanStart[1] = MIN_SINT64;

	unsigned impureCount = m_order ? m_order->expressions.getCount() : 0;

	if (!impure->orderValues && impureCount > 0)
	{
		impure->orderValues = FB_NEW_POOL(*tdbb->getDefaultPool()) impure_value[impureCount];
		memset(impure->orderValues, 0, sizeof(impure_value) * impureCount);
	}

	if (m_invariantOffsets & 0x1)
		getFrameValue(tdbb, request, m_frameExtent->frame1, &impure->startOffset);

	if (m_invariantOffsets & 0x2)
		getFrameValue(tdbb, request, m_frameExtent->frame2, &impure->endOffset);

	// Make initial values for partitioning fields clean.
	request->req_rpb[m_stream].rpb_record->nullify();
}

void WindowedStream::WindowStream::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();
	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (impure->irsb_flags & irsb_open)
		aggFinish(tdbb, request, m_windowMap);

	// The peer group ends bitmap may be large, so do not keep it while the stream is closed.
	delete [] impure->peerBits;
	impure->peerBits = nullptr;
	impure->peerCapacity = impure->peerUsed = 0;

	BaseAggWinStream::close(tdbb);
}

// Maximum number of records of a partition for which peer group ends are kept in a bitmap.
static constexpr SINT64 MAX_PEER_BITS = SINT64(1) << 26;

// Called for each record of the partition being evaluated, with the record already fetched.
// Finds the peer group ends.
void WindowedStream::WindowStream::groupRecord(thread_db* tdbb, Request* request, bool first) const
{
	if (!m_usesPeerGroupEnd)
		return;

	Impure* const impure = getImpure(request);
	const SINT64 position = (SINT64) m_next->getPosition(request) - 1;

	if (first)
	{
		if (impure->peerBits && impure->peerUsed)
			memset(impure->peerBits, 0, impure->peerUsed * sizeof(FB_UINT64));

		impure->peerUsed = 0;
		impure->peerBase = position;
		impure->peerOverflow = false;

		cacheValues(tdbb, request, &m_order->expressions, impure->orderValues, DummyAdjustFunctor());
		return;
	}

	if (!lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues))
		return;

	// The previous record ended a peer group.

	const SINT64 bit = position - 1 - impure->peerBase;

	if (bit >= MAX_PEER_BITS)
		impure->peerOverflow = true;
	else if (!impure->peerOverflow)
	{
		const ULONG word = (ULONG) (bit / 64);

		if (word >= impure->peerCapacity)
		{
			const ULONG capacity = MAX(word + 1, impure->peerCapacity * 2);
			const auto bits = FB_NEW_POOL(*tdbb->getDefaultPool()) FB_UINT64[capacity];

			memset(bits, 0, capacity * sizeof(FB_UINT64));

			if (impure->peerBits)
			{
				memcpy(bits, impure->peerBits, impure->peerUsed * sizeof(FB_UINT64));
				delete [] impure->peerBits;
			}

			impure->peerBits = bits;
			impure->peerCapacity = capacity;
		}

		impure->peerBits[word] |= FB_UINT64(1) << (bit % 64);
		impure->peerUsed = MAX(impure->peerUsed, word + 1);
	}

	cacheValues(tdbb, request, &m_order->expressions, impure->orderValues, DummyAdjustFunctor());
}

bool WindowedStream::WindowStream::internalGetRecord(thread_db* tdbb) const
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

	const SINT64 position = (SINT64) m_next->getPosition(request);

	if (impure->partitionPending == 0)
	{
		if (m_group)
		{
			if (!evaluateGroup(tdbb))
			{
				rpb->rpb_number.setValid(false);
				return false;
			}
		}
		else
		{
			FB_UINT64 count = m_next->getCount(tdbb);

			if (position != 0 || count == 0)
			{
				rpb->rpb_number.setValid(false);
				return false;
			}

			if (m_usesPeerGroupEnd)
			{
				m_next->locate(tdbb, 0);

				for (FB_UINT64 i = 0; i < count; ++i)
				{
					if (!m_next->getRecord(tdbb))
						fb_assert(false);

					groupRecord(tdbb, request, i == 0);
				}
			}
			else
				m_next->locate(tdbb, count);

			impure->state = STATE_EOF;
		}

		impure->partitionBlock.startPosition = position;
		impure->partitionBlock.endPosition = m_next->getPosition(request) - 1 -
			(impure->state == STATE_FETCHED ? 1 : 0);
		impure->partitionPending =
			impure->partitionBlock.endPosition - impure->partitionBlock.startPosition + 1;

		fb_assert(impure->partitionPending > 0);

		impure->rangeScan[0] = impure->rangeScan[1] = MIN_SINT64;
		impure->rangeScanCurrent[0] = impure->rangeScanCurrent[1] = true;

		m_next->locate(tdbb, position);
		impure->state = STATE_GROUPING;
	}

	if (!m_next->getRecord(tdbb))
		fb_assert(false);

	Block exclusion1, exclusion2;
	exclusion1.invalidate();
	exclusion2.invalidate();

	// Reposition the stream in the current record if it was moved.
	// Use force when the stream was located without fetching, as then its position does not
	// reflect the record buffer contents.
	const auto syncCurrentRecord = [&](bool force = false)
	{
		if (force || (SINT64) m_next->getPosition(request) != position + 1)
		{
			m_next->locate(tdbb, position);

			if (!m_next->getRecord(tdbb))
				fb_assert(false);
		}
	};

	// Evaluates the variant frame offsets for the current record. RANGE frames are located for each
	// record when there is exclusion or a variant offset, instead of once for the peer group, so keep
	// track of the peer group of the current record: their bounds are searched from its limits, and
	// their start is the start of the peer group in cases where it would be the current record.
	// Returns whether the frame of the previous record is the frame of the current one, as both are
	// in the same peer group and have the same offsets.
	const auto prepareFrame = [&]()
	{
		const bool rangePerRecord = m_order && m_frameExtent->unit == FrameExtent::Unit::RANGE &&
			!reusesPeerFrame();

		if (rangePerRecord &&
			(m_frameExtent->frame1->bound == Frame::Bound::CURRENT_ROW ||
				m_frameExtent->frame1->value || m_frameExtent->frame2->value) &&
			position > impure->peerGroupEnd)
		{
			impure->peerGroupStart = position;
			impure->peerGroupEnd = locatePeerGroupEnd(tdbb, request, impure, position);
			syncCurrentRecord();
		}

		const bool samePeerGroup = rangePerRecord && m_exclusion == Exclusion::NO_OTHERS &&
			position > impure->peerGroupStart;
		bool changed1 = false, changed2 = false;

		if (m_frameExtent->frame1->value && !(m_invariantOffsets & 0x1))
		{
			getFrameValue(tdbb, request, m_frameExtent->frame1, &impure->startOffset,
				(samePeerGroup ? &changed1 : nullptr));
		}

		if (m_frameExtent->frame2->value && !(m_invariantOffsets & 0x2))
		{
			getFrameValue(tdbb, request, m_frameExtent->frame2, &impure->endOffset,
				(samePeerGroup ? &changed2 : nullptr));
		}

		return samePeerGroup && !changed1 && !changed2;
	};

	// Add or remove the records from start to end in the aggregation.
	const auto aggregateRecords = [&](SINT64 start, SINT64 end, bool remove)
	{
		m_next->locate(tdbb, start);

		for (SINT64 aggPos = start; aggPos <= end; ++aggPos)
		{
			if (!m_next->getRecord(tdbb))
				fb_assert(false);

			if (remove)
				aggRemove(tdbb, request);
			else
				aggPass(tdbb, request, m_aggSources, m_aggTargets);
		}
	};

	// Aggregate functions may give up aggRemove while aggregating, for example to limit memory usage.
	bool aggRemoveAvailable = m_supportsAggRemove || m_supportsExclusionRemove;

	if (aggRemoveAvailable)
	{
		for (const auto source : m_aggSources)
		{
			if (!nodeAs<AggNode>(source)->isAggRemoveAvailable(request))
			{
				aggRemoveAvailable = false;
				break;
			}
		}
	}

	const bool supportsAggRemove = m_supportsAggRemove && aggRemoveAvailable;
	const bool supportsExclusionRemove = m_supportsExclusionRemove && aggRemoveAvailable;

	if (!m_needsFrame)
	{
		// No function depends on the frame, so there is no need to evaluate it.
		if (position == impure->partitionBlock.startPosition)
			aggInit(tdbb, request, m_windowMap);
	}
	else if (impure->rangePending > 0 && m_exclusion == Exclusion::NO_OTHERS)
		--impure->rangePending;
	else if (!prepareFrame())	// otherwise the window and its aggregation are the previous record ones
	{
		Block lastWindow = impure->windowBlock;

		// Find the window start.

		// {range | rows | groups} between unbounded preceding and ...
		// (no order by) range
		if ((m_frameExtent->frame1->bound == Frame::Bound::PRECEDING && !m_frameExtent->frame1->value) ||
			(!m_order && m_frameExtent->unit == FrameExtent::Unit::RANGE))
		{
			impure->windowBlock.startPosition = impure->partitionBlock.startPosition;
		}
		// rows between current row and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::ROWS &&
			m_frameExtent->frame1->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.startPosition = position;
		}
		// groups between current row and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::GROUPS &&
			m_frameExtent->frame1->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.startPosition = locateFrameGroups(tdbb, request, impure,
				m_frameExtent->frame1, nullptr, position, true);
		}
		// rows between <n> {preceding | following} and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::ROWS &&
			m_frameExtent->frame1->value)
		{
			impure->windowBlock.startPosition = position + impure->startOffset.vlux_count;
		}
		// groups between <n> {preceding | following} and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::GROUPS &&
			m_frameExtent->frame1->value)
		{
			impure->windowBlock.startPosition = locateFrameGroups(tdbb, request, impure,
				m_frameExtent->frame1, &impure->startOffset, position, true);
		}
		// range between current row and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::RANGE &&
			m_frameExtent->frame1->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.startPosition = reusesPeerFrame() ?
				position : impure->peerGroupStart;
		}
		// range between <n> {preceding | following} and ...
		else if (m_frameExtent->unit == FrameExtent::Unit::RANGE &&
			m_frameExtent->frame1->value)
		{
			impure->windowBlock.startPosition = locateFrameRange(tdbb, request, impure,
				m_frameExtent->frame1, &impure->startOffset.vlu_desc, position);
		}
		else
		{
			fb_assert(false);
			return false;
		}

		// Find the window end.

		// {range | rows | groups} between ... and unbounded following
		// (no order by) range
		if ((m_frameExtent->frame2->bound == Frame::Bound::FOLLOWING && !m_frameExtent->frame2->value) ||
			(!m_order && m_frameExtent->unit == FrameExtent::Unit::RANGE))
		{
			impure->windowBlock.endPosition = impure->partitionBlock.endPosition;
		}
		// rows between ... and current row
		else if (m_frameExtent->unit == FrameExtent::Unit::ROWS &&
			m_frameExtent->frame2->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.endPosition = position;
		}
		// groups between ... and current row
		else if (m_frameExtent->unit == FrameExtent::Unit::GROUPS &&
			m_frameExtent->frame2->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.endPosition = locateFrameGroups(tdbb, request, impure,
				m_frameExtent->frame2, nullptr, position, false);
		}
		// rows between ... and <n> {preceding | following}
		else if (m_frameExtent->unit == FrameExtent::Unit::ROWS &&
			m_frameExtent->frame2->value)
		{
			impure->windowBlock.endPosition = position + impure->endOffset.vlux_count;
		}
		// groups between ... and <n> {preceding | following}
		else if (m_frameExtent->unit == FrameExtent::Unit::GROUPS &&
			m_frameExtent->frame2->value)
		{
			impure->windowBlock.endPosition = locateFrameGroups(tdbb, request, impure,
				m_frameExtent->frame2, &impure->endOffset, position, false);
		}
		// range between ... and current row
		else if (m_frameExtent->unit == FrameExtent::Unit::RANGE &&
			m_frameExtent->frame2->bound == Frame::Bound::CURRENT_ROW)
		{
			impure->windowBlock.endPosition = locatePeerGroupEnd(tdbb, request, impure, position);
		}
		// range between ... and <n> {preceding | following}
		else if (m_frameExtent->unit == FrameExtent::Unit::RANGE &&
			m_frameExtent->frame2->value)
		{
			impure->windowBlock.endPosition = locateFrameRange(tdbb, request, impure,
				m_frameExtent->frame2, &impure->endOffset.vlu_desc, position);
		}
		else
		{
			fb_assert(false);
			return false;
		}

		if (m_exclusion == Exclusion::NO_OTHERS &&
			((m_frameExtent->frame1->bound == Frame::Bound::PRECEDING && !m_frameExtent->frame1->value &&
				m_frameExtent->frame2->bound == Frame::Bound::FOLLOWING && !m_frameExtent->frame2->value) ||
		     ((m_frameExtent->unit == FrameExtent::Unit::RANGE ||
				m_frameExtent->unit == FrameExtent::Unit::GROUPS) && !m_order)))
		{
			impure->rangePending = MAX(0, impure->windowBlock.endPosition - position);
		}
		else if (reusesPeerFrame() &&
			(m_frameExtent->unit == FrameExtent::Unit::RANGE ||
			 m_frameExtent->unit == FrameExtent::Unit::GROUPS))
		{
			// {range | groups} between ... and current row: the window end is the peer group end.
			const SINT64 peerGroupEnd = m_frameExtent->frame2->bound == Frame::Bound::CURRENT_ROW ?
				impure->windowBlock.endPosition :
				locatePeerGroupEnd(tdbb, request, impure, position);

			impure->rangePending = peerGroupEnd - position;
		}

		syncCurrentRecord();

		const bool invalidFrame = !impure->windowBlock.isValid() ||
			impure->windowBlock.endPosition < impure->windowBlock.startPosition ||
			impure->windowBlock.startPosition > impure->partitionBlock.endPosition ||
			impure->windowBlock.endPosition < impure->partitionBlock.startPosition;

		if (invalidFrame)
		{
			if (position == 0 || impure->windowBlock.isValid())
			{
				impure->windowBlock.invalidate();
				aggInit(tdbb, request, m_windowMap);
				aggExecute(tdbb, request, m_aggSources, m_aggTargets);
			}
		}
		else
		{
			impure->windowBlock.startPosition =
				MAX(impure->windowBlock.startPosition, impure->partitionBlock.startPosition);
			impure->windowBlock.endPosition =
				MIN(impure->windowBlock.endPosition, impure->partitionBlock.endPosition);

			if (m_exclusion != Exclusion::NO_OTHERS)
				getExclusionBlocks(tdbb, request, impure, position, &exclusion1, &exclusion2);

			if (m_aggSources.isEmpty())
			{
				// Only functions using the frame bounds (FIRST_VALUE, etc.), no aggregation needed,
				// but their impure areas still need to be initialized.
				if (!lastWindow.isValid() || position == impure->partitionBlock.startPosition)
					aggInit(tdbb, request, m_windowMap);

				syncCurrentRecord();
			}
			else if (m_exclusion != Exclusion::NO_OTHERS)
			{
				bool aggregated = false;

				if (supportsExclusionRemove && lastWindow.isValid() &&
					lastWindow.startPosition >= impure->partitionBlock.startPosition)
				{
					// Remove the records that are not in the window anymore or became excluded, and add the
					// ones that entered the window or are not excluded anymore.

					Block lastIncluded[3], included[3];
					const unsigned lastIncludedCount = getIncludedBlocks(lastWindow,
						impure->lastExclusion1, impure->lastExclusion2, lastIncluded);
					const unsigned includedCount = getIncludedBlocks(impure->windowBlock,
						exclusion1, exclusion2, included);

					// Calls func for the parts of the blocks of the first set not in the second one.
					const auto forEachDifference = [](const Block* blocks, unsigned count,
						const Block* others, unsigned otherCount, auto func)
					{
						for (unsigned i = 0; i < count; ++i)
						{
							SINT64 start = blocks[i].startPosition;
							const SINT64 end = blocks[i].endPosition;

							for (unsigned j = 0; j < otherCount && start <= end; ++j)
							{
								if (others[j].endPosition < start || others[j].startPosition > end)
									continue;

								if (others[j].startPosition > start)
									func(start, others[j].startPosition - 1);

								start = others[j].endPosition + 1;
							}

							if (start <= end)
								func(start, end);
						}
					};

					SINT64 changes = 0;
					SINT64 size = 0;

					const auto countChanges = [&](SINT64 start, SINT64 end)
					{
						changes += end - start + 1;
					};

					forEachDifference(lastIncluded, lastIncludedCount, included, includedCount, countChanges);
					forEachDifference(included, includedCount, lastIncluded, lastIncludedCount, countChanges);

					for (unsigned i = 0; i < includedCount; ++i)
						size += included[i].endPosition - included[i].startPosition + 1;

					if (changes < size)
					{
						// Partial results may overflow even when the result of the window does not.
						// In this case, aggregate the whole window again.

						try
						{
							forEachDifference(lastIncluded, lastIncludedCount, included, includedCount,
								[&](SINT64 start, SINT64 end)
								{
									aggregateRecords(start, end, true);
								});

							forEachDifference(included, includedCount, lastIncluded, lastIncludedCount,
								[&](SINT64 start, SINT64 end)
								{
									aggregateRecords(start, end, false);
								});

							aggregated = true;
						}
						catch (const status_exception& ex)
						{
							if (!isArithmeticOverflow(ex))
								throw;

							tdbb->tdbb_status_vector->clearException();
						}
					}
				}

				if (!aggregated)
				{
					aggInit(tdbb, request, m_windowMap);
					m_next->locate(tdbb, impure->windowBlock.startPosition);

					SINT64 aggPos = impure->windowBlock.startPosition;

					while (aggPos <= impure->windowBlock.endPosition)
					{
						if (!m_next->getRecord(tdbb))
							fb_assert(false);

						if (!isExcluded(aggPos, exclusion1, exclusion2))
							aggPass(tdbb, request, m_aggSources, m_aggTargets);

						++aggPos;
					}
				}

				impure->lastExclusion1 = exclusion1;
				impure->lastExclusion2 = exclusion2;

				aggExecute(tdbb, request, m_aggSources, m_aggTargets);

				syncCurrentRecord();
			}
			else if (lastWindow.isValid() &&
				impure->windowBlock.startPosition == lastWindow.startPosition &&
				impure->windowBlock.endPosition == position &&
				lastWindow.endPosition == position - 1)
			{
				// The window grows only by the current record, which is already fetched.
				aggPass(tdbb, request, m_aggSources, m_aggTargets);
				aggExecute(tdbb, request, m_aggSources, m_aggTargets);
			}
			else if (supportsAggRemove && lastWindow.isValid() &&
				lastWindow.startPosition >= impure->partitionBlock.startPosition &&
				impure->windowBlock.startPosition > lastWindow.startPosition &&
				impure->windowBlock.endPosition >= lastWindow.endPosition &&
				(impure->windowBlock.startPosition - lastWindow.startPosition) +
					(impure->windowBlock.endPosition - lastWindow.endPosition) <
					impure->windowBlock.endPosition - impure->windowBlock.startPosition + 1)
			{
				// The window slides: remove the records that left it and add the ones that entered it.
				// Partial results may overflow even when the result of the window does not.
				// In this case, aggregate the whole window again.

				try
				{
					aggregateRecords(lastWindow.startPosition, impure->windowBlock.startPosition - 1, true);

					if (impure->windowBlock.endPosition > lastWindow.endPosition)
						aggregateRecords(lastWindow.endPosition + 1, impure->windowBlock.endPosition, false);
				}
				catch (const status_exception& ex)
				{
					if (!isArithmeticOverflow(ex))
						throw;

					tdbb->tdbb_status_vector->clearException();

					aggInit(tdbb, request, m_windowMap);
					aggregateRecords(impure->windowBlock.startPosition, impure->windowBlock.endPosition, false);
				}

				aggExecute(tdbb, request, m_aggSources, m_aggTargets);

				syncCurrentRecord();
			}
			else
			{
				// If possible, reuse the last window aggregation.
				//
				// This may be incompatible with some function like LIST, but currently LIST cannot
				// be used in ordered windows anyway.

				bool recordMoved = false;
				SINT64 passStart;

				// Records removed from the aggregation must be the first passed, so with aggRemove, do not
				// pass records before the last window.
				if (!lastWindow.isValid() ||
					impure->windowBlock.startPosition > lastWindow.startPosition ||
					impure->windowBlock.endPosition < lastWindow.endPosition ||
					(supportsAggRemove && impure->windowBlock.startPosition < lastWindow.startPosition))
				{
					aggInit(tdbb, request, m_windowMap);
					passStart = impure->windowBlock.startPosition;
				}
				else
				{
					if (impure->windowBlock.startPosition < lastWindow.startPosition)
					{
						recordMoved = true;
						aggregateRecords(impure->windowBlock.startPosition, lastWindow.startPosition - 1, false);
					}

					passStart = lastWindow.endPosition + 1;
				}

				aggregateRecords(passStart, impure->windowBlock.endPosition, false);

				aggExecute(tdbb, request, m_aggSources, m_aggTargets);

				syncCurrentRecord(recordMoved);
			}
		}
	}

	--impure->partitionPending;

	if (m_winPassSources.hasData())
	{
		SlidingWindow window(tdbb, m_next, request,
			impure->partitionBlock.startPosition, impure->partitionBlock.endPosition,
			impure->windowBlock.startPosition, impure->windowBlock.endPosition,
			exclusion1.startPosition, exclusion1.endPosition,
			exclusion2.startPosition, exclusion2.endPosition);
		dsc* desc;

		const NestConst<ValueExprNode>* const sourceEnd = m_winPassSources.end();

		for (const NestConst<ValueExprNode>* source = m_winPassSources.begin(),
				*target = m_winPassTargets.begin();
			 source != sourceEnd;
			 ++source, ++target)
		{
			const AggNode* aggNode = nodeAs<AggNode>(*source);

			const FieldNode* field = nodeAs<FieldNode>(*target);
			const USHORT id = field->fieldId;
			Record* record = request->req_rpb[field->fieldStream].rpb_record;

			desc = aggNode->winPass(tdbb, request, &window);

			if (!desc)
				record->setNull(id);
			else
			{
				MOV_move(tdbb, desc, EVL_assign_to(tdbb, *target), true);
				record->clearNull(id);
			}

			window.restore();
		}
	}

	// If there is no partition, we should reassign the map items.
	if (!m_group)
	{
		const NestConst<ValueExprNode>* const sourceEnd = m_windowMap->sourceList.end();

		for (const NestConst<ValueExprNode>* source = m_windowMap->sourceList.begin(),
				*target = m_windowMap->targetList.begin();
			 source != sourceEnd;
			 ++source, ++target)
		{
			const AggNode* aggNode = nodeAs<AggNode>(*source);

			if (!aggNode)
				EXE_assignment(tdbb, *source, *target);
		}
	}

	rpb->rpb_number.setValid(true);
	return true;
}

void WindowedStream::WindowStream::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	m_next->getLegacyPlan(tdbb, plan, level);
}


void WindowedStream::WindowStream::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const
{
	planEntry.className = "WindowStream";

	planEntry.lines.add().text = "Window Partition";
	printOptInfo(planEntry.lines);

	if (recurse)
	{
		++level;
		m_next->getPlan(tdbb, planEntry.children.add(), level, recurse);
	}
}

void WindowedStream::WindowStream::findUsedStreams(StreamList& streams, bool expandAll) const
{
	BaseAggWinStream::findUsedStreams(streams);

	m_next->findUsedStreams(streams, expandAll);
}

bool WindowedStream::WindowStream::isDependent(const StreamList& streams) const
{
	return m_next->isDependent(streams);
}

void WindowedStream::WindowStream::nullRecords(thread_db* tdbb) const
{
	BaseAggWinStream::nullRecords(tdbb);

	m_next->nullRecords(tdbb);
}

// Evaluates a frame offset. When changed is passed, it reports whether the offset differs from the
// one evaluated before.
void WindowedStream::WindowStream::getFrameValue(thread_db* tdbb, Request* request,
	const Frame* frame, impure_value_ex* impureValue, bool* changed) const
{
	dsc* desc = EVL_expr(tdbb, request, frame->value);
	bool error = false;

	if (!desc)
		error = true;
	else
	{
		if (m_frameExtent->unit == FrameExtent::Unit::ROWS ||
			m_frameExtent->unit == FrameExtent::Unit::GROUPS)
		{
			// Purposedly used 32-bit here. So long distance will complicate things for no gain.
			impureValue->vlux_count = MOV_get_long(tdbb, desc, 0);

			if (impureValue->vlux_count < 0)
				error = true;

			if (frame->bound == Frame::Bound::PRECEDING)
				impureValue->vlux_count = -impureValue->vlux_count;
		}
		else if (MOV_compare(tdbb, desc, &zeroDsc) < 0)
			error = true;

		if (!error)
		{
			if (changed)
				*changed = MOV_compare(tdbb, desc, &impureValue->vlu_desc) != 0;

			EVL_make_value(tdbb, desc, impureValue);
		}
	}

	if (error)
	{
		status_exception::raise(
			Arg::Gds(isc_window_frame_value_invalid));
	}
}

WindowedStream::WindowStream::Block WindowedStream::WindowStream::getPeerBlock(
	thread_db* tdbb, Request* request, Impure* impure, SINT64 position) const
{
	Block peerBlock;
	peerBlock.startPosition = peerBlock.endPosition = position;

	if (!m_order)
	{
		peerBlock.startPosition = impure->partitionBlock.startPosition;
		peerBlock.endPosition = impure->partitionBlock.endPosition;
		return peerBlock;
	}

	if (hasPeerBits(impure))
	{
		peerBlock.startPosition = getPeerBitsStart(impure, position);
		peerBlock.endPosition = getPeerBitsEnd(impure, position);
		return peerBlock;
	}

	if ((SINT64) m_next->getPosition(request) != position + 1)
	{
		m_next->locate(tdbb, position);

		if (!m_next->getRecord(tdbb))
			fb_assert(false);
	}

	cacheValues(tdbb, request, &m_order->expressions, impure->orderValues, DummyAdjustFunctor());

	while (peerBlock.startPosition > impure->partitionBlock.startPosition)
	{
		m_next->locate(tdbb, peerBlock.startPosition - 1);

		if (!m_next->getRecord(tdbb))
			fb_assert(false);

		if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues))
			break;

		--peerBlock.startPosition;
	}

	m_next->locate(tdbb, position);

	if (!m_next->getRecord(tdbb))
		fb_assert(false);

	while (peerBlock.endPosition < impure->partitionBlock.endPosition)
	{
		m_next->locate(tdbb, peerBlock.endPosition + 1);

		if (!m_next->getRecord(tdbb))
			fb_assert(false);

		if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues))
			break;

		++peerBlock.endPosition;
	}

	m_next->locate(tdbb, position);

	if (!m_next->getRecord(tdbb))
		fb_assert(false);

	return peerBlock;
}

void WindowedStream::WindowStream::getExclusionBlocks(thread_db* tdbb, Request* request,
	Impure* impure, SINT64 position, Block* exclusion1, Block* exclusion2) const
{
	exclusion1->invalidate();
	exclusion2->invalidate();

	if (m_exclusion == Exclusion::NO_OTHERS ||
		!impure->windowBlock.isValid() ||
		impure->windowBlock.startPosition > impure->windowBlock.endPosition)
	{
		return;
	}

	auto setBlock = [&] (Block* block, SINT64 startPosition, SINT64 endPosition)
	{
		startPosition = MAX(startPosition, impure->windowBlock.startPosition);
		endPosition = MIN(endPosition, impure->windowBlock.endPosition);

		if (startPosition <= endPosition)
		{
			block->startPosition = startPosition;
			block->endPosition = endPosition;
		}
	};

	switch (m_exclusion)
	{
		case Exclusion::CURRENT_ROW:
			setBlock(exclusion1, position, position);
			break;

		case Exclusion::GROUP:
		{
			const Block peerBlock = getPeerBlock(tdbb, request, impure, position);
			setBlock(exclusion1, peerBlock.startPosition, peerBlock.endPosition);
			break;
		}

		case Exclusion::TIES:
		{
			const Block peerBlock = getPeerBlock(tdbb, request, impure, position);
			setBlock(exclusion1, peerBlock.startPosition, position - 1);
			setBlock(exclusion2, position + 1, peerBlock.endPosition);
			break;
		}

		case Exclusion::NO_OTHERS:
			break;
	}
}

bool WindowedStream::WindowStream::isExcluded(SINT64 position, const Block& exclusion1,
	const Block& exclusion2) const
{
	return (exclusion1.isValid() &&
			position >= exclusion1.startPosition && position <= exclusion1.endPosition) ||
		(exclusion2.isValid() &&
			position >= exclusion2.startPosition && position <= exclusion2.endPosition);
}

// Returns the blocks of the window that are not excluded, in order.
unsigned WindowedStream::WindowStream::getIncludedBlocks(const Block& window, const Block& exclusion1,
	const Block& exclusion2, Block* included) const
{
	unsigned count = 0;
	SINT64 next = window.startPosition;

	for (const Block* exclusion : {&exclusion1, &exclusion2})
	{
		if (!exclusion->isValid())
			continue;

		if (exclusion->startPosition > next)
		{
			included[count].startPosition = next;
			included[count].endPosition = exclusion->startPosition - 1;
			++count;
		}

		next = MAX(next, exclusion->endPosition + 1);
	}

	if (next <= window.endPosition)
	{
		included[count].startPosition = next;
		included[count].endPosition = window.endPosition;
		++count;
	}

	return count;
}

SINT64 WindowedStream::WindowStream::locateFrameGroups(thread_db* tdbb, Request* request,
	Impure* impure, const Frame* frame, const impure_value_ex* offsetValue, SINT64 position,
	bool startFrame) const
{
	SINT64 offset = 0;

	if (offsetValue)
	{
		offset = MOV_get_long(tdbb, &offsetValue->vlu_desc, 0);

		if (frame->bound == Frame::Bound::PRECEDING)
			offset = -offset;
	}

	if (hasPeerBits(impure))
	{
		const SINT64 partitionStart = impure->partitionBlock.startPosition;
		const SINT64 partitionEnd = impure->partitionBlock.endPosition;

		// Track the peer group of the current record.
		if (position > impure->peerGroupEnd)
		{
			if (impure->peerGroupEnd < partitionStart)
			{
				impure->groupIndex = -1;
				impure->peerGroupEnd = partitionStart - 1;
			}

			while (position > impure->peerGroupEnd)
			{
				impure->peerGroupStart = impure->peerGroupEnd + 1;
				impure->peerGroupEnd = getPeerBitsEnd(impure, impure->peerGroupStart);
				++impure->groupIndex;
			}
		}

		const SINT64 target = impure->groupIndex + offset;

		if (target < 0)
			return startFrame ? partitionStart : partitionStart - 1;

		// Search from where the previous search stopped, or from the current peer group when it is
		// closer. With invariant offsets, the search only goes forward.
		const unsigned frameIndex = startFrame ? 0 : 1;
		SINT64& scanIndex = impure->groupScanIndex[frameIndex];
		SINT64& scanStart = impure->groupScanStart[frameIndex];

		if (scanStart < partitionStart ||
			(target > scanIndex ? target - scanIndex : scanIndex - target) >
				(offset < 0 ? -offset : offset))
		{
			scanIndex = impure->groupIndex;
			scanStart = impure->peerGroupStart;
		}

		while (scanIndex > target)
		{
			scanStart = getPeerBitsStart(impure, scanStart - 1);
			--scanIndex;
		}

		while (scanIndex < target)
		{
			const SINT64 groupEnd = getPeerBitsEnd(impure, scanStart);

			if (groupEnd >= partitionEnd)
				return startFrame ? partitionEnd + 1 : partitionEnd;

			scanStart = groupEnd + 1;
			++scanIndex;
		}

		return startFrame ? scanStart : getPeerBitsEnd(impure, scanStart);
	}

	Block groupBlock = getPeerBlock(tdbb, request, impure, position);

	auto restoreAndReturn = [&] (SINT64 result)
	{
		m_next->locate(tdbb, position);

		if (!m_next->getRecord(tdbb))
			fb_assert(false);

		return result;
	};

	if (offset < 0)
	{
		for (SINT64 pending = -offset; pending > 0; --pending)
		{
			if (groupBlock.startPosition <= impure->partitionBlock.startPosition)
			{
				return restoreAndReturn(startFrame ?
					impure->partitionBlock.startPosition : impure->partitionBlock.startPosition - 1);
			}

			groupBlock = getPeerBlock(tdbb, request, impure, groupBlock.startPosition - 1);
		}
	}
	else if (offset > 0)
	{
		for (SINT64 pending = offset; pending > 0; --pending)
		{
			if (groupBlock.endPosition >= impure->partitionBlock.endPosition)
			{
				return restoreAndReturn(startFrame ?
					impure->partitionBlock.endPosition + 1 : impure->partitionBlock.endPosition);
			}

			groupBlock = getPeerBlock(tdbb, request, impure, groupBlock.endPosition + 1);
		}
	}

	return restoreAndReturn(startFrame ? groupBlock.startPosition : groupBlock.endPosition);
}

// Removes the current record from the aggregate functions.
void WindowedStream::WindowStream::aggRemove(thread_db* tdbb, Request* request) const
{
	for (const auto source : m_aggSources)
		nodeAs<AggNode>(source)->aggRemove(tdbb, request);
}

// Returns the last position of the peer group of the current record. The stream is not repositioned
// when the peer group ends were found during the partition evaluation.
SINT64 WindowedStream::WindowStream::locatePeerGroupEnd(thread_db* tdbb, Request* request,
	Impure* impure, SINT64 position) const
{
	if (hasPeerBits(impure))
		return getPeerBitsEnd(impure, position);

	SINT64 rangePos = position;
	cacheValues(tdbb, request, &m_order->expressions, impure->orderValues, DummyAdjustFunctor());

	while (++rangePos <= impure->partitionBlock.endPosition)
	{
		if (!m_next->getRecord(tdbb))
			fb_assert(false);

		if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues))
			break;
	}

	return rangePos - 1;
}

// Tells whether the peer group ends of the partition are in the bitmap.
bool WindowedStream::WindowStream::hasPeerBits(const Impure* impure) const
{
	return m_usesPeerGroupEnd && !impure->peerOverflow;
}

// Returns the first position of the peer group of a record, using the bitmap.
SINT64 WindowedStream::WindowStream::getPeerBitsStart(const Impure* impure, SINT64 position) const
{
	// Look for the end of the previous peer group.
	const SINT64 last = position - 1 - impure->peerBase;

	if (last < 0)
		return impure->partitionBlock.startPosition;

	for (SINT64 word = MIN(last / 64, (SINT64) impure->peerUsed - 1); word >= 0; --word)
	{
		FB_UINT64 bits = impure->peerBits[word];

		if (word == last / 64)
			bits &= ~FB_UINT64(0) >> (63 - last % 64);

		if (bits)
			return impure->peerBase + word * 64 + 63 - (SINT64) std::countl_zero(bits) + 1;
	}

	// The first peer group of the partition.
	return impure->partitionBlock.startPosition;
}

// Returns the last position of the peer group of a record, using the bitmap.
SINT64 WindowedStream::WindowStream::getPeerBitsEnd(const Impure* impure, SINT64 position) const
{
	const SINT64 first = position - impure->peerBase;
	const SINT64 words = impure->peerUsed;

	for (SINT64 word = first / 64; word < words; ++word)
	{
		FB_UINT64 bits = impure->peerBits[word];

		if (word == first / 64)
			bits &= ~FB_UINT64(0) << (first % 64);

		if (bits)
			return impure->peerBase + word * 64 + (SINT64) std::countr_zero(bits);
	}

	// The last peer group of the partition.
	return impure->partitionBlock.endPosition;
}

// Returns whether the frame located for the first record of a peer group (and its aggregation)
// is valid for all records of the group. It is not when there is exclusion or the offsets vary
// per record.
bool WindowedStream::WindowStream::reusesPeerFrame() const
{
	return m_exclusion == Exclusion::NO_OTHERS &&
		(!m_frameExtent->frame1->value || (m_invariantOffsets & 0x1)) &&
		(!m_frameExtent->frame2->value || (m_invariantOffsets & 0x2));
}

SINT64 WindowedStream::WindowStream::locateFrameRange(thread_db* tdbb, Request* request, Impure* impure,
	const Frame* frame, const dsc* offsetDesc, SINT64 position) const
{
	if (m_order->expressions.getCount() != 1)
	{
		fb_assert(false);
		return false;
	}

	SINT64 rangePos = position;
	bool restoreRecord = true;	// the stream was moved from the current record

	if (offsetDesc)
	{
		cacheValues(tdbb, request, &m_order->expressions, impure->orderValues,
			AdjustFunctor(m_arithNodes[frame == m_frameExtent->frame1 ? 0 : 1], offsetDesc));
	}
	else
	{
		cacheValues(tdbb, request, &m_order->expressions, impure->orderValues,
			DummyAdjustFunctor());
	}

	// We found a NULL...
	if (!impure->orderValues[0].vlu_desc.dsc_address)
	{
		if (frame == m_frameExtent->frame2)
		{
			while (++rangePos <= impure->partitionBlock.endPosition)
			{
				if (!m_next->getRecord(tdbb))
					fb_assert(false);

				if (lookForChange(tdbb, request, &m_order->expressions, m_order,
						impure->orderValues))
				{
					break;
				}
			}

			--rangePos;
		}
	}
	else if (m_invariantOffsets & (frame == m_frameExtent->frame1 ? 0x1 : 0x2))
	{
		// With an invariant offset, the bound value never decreases (in the sort order) for the next
		// records of the partition. So the search for the first record not before the bound value
		// (frame start) or after it (frame end) does not need to go before the position where it ended
		// for the previous record. For FOLLOWING, the frame start is never before the current record.

		const unsigned frameIndex = frame == m_frameExtent->frame1 ? 0 : 1;
		const int bound = (int) frameIndex;

		restoreRecord = false;

		const auto compareAt = [&](SINT64 pos)
		{
			if ((SINT64) m_next->getPosition(request) != pos)
				m_next->locate(tdbb, pos);

			if (!m_next->getRecord(tdbb))
				fb_assert(false);

			return lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues);
		};

		// The current record is already fetched, and the stream is positioned after it.
		if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues) < bound)
		{
			// The bound is after the current record.

			rangePos = MAX(impure->rangeScan[frameIndex], position + 1);

			if (rangePos <= impure->partitionBlock.endPosition)
			{
				if (rangePos != position + 1)
					m_next->locate(tdbb, rangePos);

				restoreRecord = true;

				for (; rangePos <= impure->partitionBlock.endPosition; ++rangePos)
				{
					if (!m_next->getRecord(tdbb))
						fb_assert(false);

					if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues) >=
							bound)
					{
						break;
					}
				}
			}
		}
		else if (frame->bound == Frame::Bound::FOLLOWING)
			rangePos = position;
		else
		{
			// The bound is at or before the current record. Scan forward from where the search ended for
			// the previous record. But when that search found the bound at its current record, as usual
			// for small frames, check first if it is again at the current record.

			const SINT64 first = MAX(impure->rangeScan[frameIndex], impure->partitionBlock.startPosition);
			rangePos = position;

			if (first < position)
			{
				restoreRecord = true;

				if (!impure->rangeScanCurrent[frameIndex] || compareAt(position - 1) >= bound)
				{
					for (rangePos = first; rangePos < position; ++rangePos)
					{
						if (compareAt(rangePos) >= bound)
							break;
					}
				}
			}

			impure->rangeScanCurrent[frameIndex] = rangePos == position;
		}

		impure->rangeScan[frameIndex] = rangePos;

		if (frameIndex == 1)
			--rangePos;
	}
	else if (frame->bound == Frame::Bound::FOLLOWING)
	{
		const int bound = frame == m_frameExtent->frame1 ? 0 : 1;

		fb_assert(position >= impure->peerGroupStart && position <= impure->peerGroupEnd);

		do
		{
			if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues) >=
					bound)
			{
				break;
			}

			// The next peers of the current record compare the same way, so skip them.
			const bool skipPeers = rangePos == position && impure->peerGroupEnd > position;

			if (skipPeers)
				rangePos = impure->peerGroupEnd;

			if (++rangePos > impure->partitionBlock.endPosition)
				break;

			if (skipPeers)
				m_next->locate(tdbb, rangePos);

			if (!m_next->getRecord(tdbb))
				fb_assert(false);
		} while (true);

		if (frame == m_frameExtent->frame2)
			--rangePos;
	}
	else
	{
		const int bound = frame == m_frameExtent->frame1 ? -1 : 0;

		fb_assert(position >= impure->peerGroupStart && position <= impure->peerGroupEnd);

		do
		{
			if (lookForChange(tdbb, request, &m_order->expressions, m_order, impure->orderValues) <=
					bound)
			{
				break;
			}

			// The previous peers of the current record compare the same way, so skip them.
			if (rangePos == position)
				rangePos = impure->peerGroupStart;

			if (--rangePos < impure->partitionBlock.startPosition)
				break;

			//// FIXME: Going backward may be slow...

			m_next->locate(tdbb, rangePos);

			if (!m_next->getRecord(tdbb))
				fb_assert(false);
		} while (true);

		if (frame == m_frameExtent->frame1)
			++rangePos;
		else if (rangePos == position)
		{
			// The bound is the current value (offset 0), so the frame ends with the peer group.
			rangePos = impure->peerGroupEnd;
		}
		else if (rangePos >= impure->partitionBlock.startPosition)
		{
			// This should be necessary for the case where offsetDesc is 0.

			while (++rangePos <= impure->partitionBlock.endPosition)
			{
				if (!m_next->getRecord(tdbb))
					fb_assert(false);

				if (lookForChange(tdbb, request, &m_order->expressions, m_order,
						impure->orderValues))
				{
					break;
				}
			}

			--rangePos;
		}
	}

	// The frame start found as the current record (offset 0 or NULL value) is the start of its peer
	// group. When the frame is reused by the peer group, it is located for its first record.
	if (frame == m_frameExtent->frame1 && rangePos == position && !reusesPeerFrame())
		rangePos = impure->peerGroupStart;

	if (restoreRecord)
	{
		m_next->locate(tdbb, position);

		if (!m_next->getRecord(tdbb))
			fb_assert(false);
	}

	return rangePos;
}

// ------------------------------

SlidingWindow::SlidingWindow(thread_db* aTdbb, const BaseBufferedStream* aStream,
			Request* request,
			SINT64 aPartitionStart, SINT64 aPartitionEnd,
			SINT64 aFrameStart, SINT64 aFrameEnd,
			SINT64 aExclusionStart1, SINT64 aExclusionEnd1,
			SINT64 aExclusionStart2, SINT64 aExclusionEnd2)
	: tdbb(aTdbb),	// Note: instantiate the class only as local variable
	  stream(aStream),
	  partitionStart(aPartitionStart),
	  partitionEnd(aPartitionEnd),
	  frameStart(aFrameStart),
	  frameEnd(aFrameEnd),
	  exclusionStart1(aExclusionStart1),
	  exclusionEnd1(aExclusionEnd1),
	  exclusionStart2(aExclusionStart2),
	  exclusionEnd2(aExclusionEnd2)
{
	savedPosition = (SINT64) stream->getPosition(request) - 1;
}

SlidingWindow::~SlidingWindow()
{
#ifdef DEV_BUILD
#if __cpp_lib_uncaught_exceptions >= 201411L
	fb_assert(!moved || std::uncaught_exceptions());
#else
	fb_assert(!moved || std::uncaught_exception());
#endif
#endif
}

// Move in the window without pass partition boundaries.
bool SlidingWindow::moveWithinPartition(SINT64 delta)
{
	const auto newPosition = savedPosition + delta;

	if (newPosition < partitionStart || newPosition > partitionEnd)
		return false;

	moved = delta != 0;

	stream->locate(tdbb, newPosition);

	if (!stream->getRecord(tdbb))
	{
		fb_assert(false);
		return false;
	}

	return true;
}

bool SlidingWindow::moveToFramePosition(SINT64 position)
{
	if (!hasFrame() || position < frameStart || position > frameEnd || isExcluded(position))
		return false;

	return moveWithinPartition(position - savedPosition);
}

// Move in the window without pass frame boundaries.
bool SlidingWindow::moveWithinFrame(SINT64 delta)
{
	const auto newPosition = savedPosition + delta;

	if (!hasFrame() || newPosition < frameStart || newPosition > frameEnd || isExcluded(newPosition))
		return false;

	return moveWithinPartition(delta);
}

bool SlidingWindow::moveToFrameStart()
{
	if (!hasFrame())
		return false;

	for (SINT64 position = frameStart; position <= frameEnd; ++position)
	{
		if (!isExcluded(position))
			return moveToFramePosition(position);
	}

	return false;
}

bool SlidingWindow::moveToFrameEnd()
{
	if (!hasFrame())
		return false;

	for (SINT64 position = frameEnd; position >= frameStart; --position)
	{
		if (!isExcluded(position))
			return moveToFramePosition(position);
	}

	return false;
}

bool SlidingWindow::moveToFrameOffset(SINT64 offset)
{
	if (!hasFrame() || offset < 0)
		return false;

	for (SINT64 position = frameStart; position <= frameEnd; ++position)
	{
		if (isExcluded(position))
			continue;

		if (offset-- == 0)
			return moveToFramePosition(position);
	}

	return false;
}

SINT64 SlidingWindow::getEffectiveFrameSize() const
{
	if (!hasFrame())
		return 0;

	SINT64 size = frameEnd - frameStart + 1;

	const auto subtractBlock = [&] (SINT64 start, SINT64 end)
	{
		start = MAX(start, frameStart);
		end = MIN(end, frameEnd);

		if (start <= end)
			size -= end - start + 1;
	};

	subtractBlock(exclusionStart1, exclusionEnd1);
	subtractBlock(exclusionStart2, exclusionEnd2);

	return size;
}
