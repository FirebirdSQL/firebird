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
#include <limits>
#include "../jrd/jrd.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/btr.h"
#include "../jrd/Database.h"
#include "../jrd/intl_proto.h"
#include "../jrd/Relation.h"
#include "../jrd/Statement.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/met_proto.h"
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


namespace
{
	bool hasNavigationPlan(CompilerScratch* csb, const RseNode* input)
	{
		if (!input || input->rse_relations.getCount() != 1)
			return false;

		const auto relation = nodeAs<RelationSourceNode>(input->rse_relations[0]);
		if (!relation)
			return false;

		const auto plan = csb->csb_rpt[relation->getStream()].csb_plan;
		return plan && plan->accessType && plan->accessType->type == PlanNode::AccessType::TYPE_NAVIGATIONAL;
	}

	// Adding or subtracting an exact numeric literal preserves distinctness
	// for an exact result. Use the field only for statistics, never for order
	// or evaluation. In particular, keep the original overflow checks.
	const FieldNode* statisticsField(const ValueExprNode* key, StreamType stream, const Format* format)
	{
		const auto arithmetic = nodeAs<ArithmeticNode>(key);
		if (!arithmetic)
			return nodeAs<FieldNode>(key);

		if (arithmetic->dialect1 ||
			(arithmetic->blrOp != blr_add && arithmetic->blrOp != blr_subtract))
		{
			return nullptr;
		}

		const auto first = nodeAs<LiteralNode>(arithmetic->arg1);
		const auto second = nodeAs<LiteralNode>(arithmetic->arg2);
		const auto field = first && first->litDesc.isExact() ? nodeAs<FieldNode>(arithmetic->arg2) :
			second && second->litDesc.isExact() ? nodeAs<FieldNode>(arithmetic->arg1) : nullptr;
		return field && field->fieldStream == stream && field->fieldId < format->fmt_count &&
			format->fmt_desc[field->fieldId].isExact() ? field : nullptr;
	}
}

// A joint statistic includes correlations within its prefix. Prefer the
// longest prefixes, then combine only disjoint sets of grouping keys.
void GroupingCardinality::considerIndexes(const index_desc* indexes, unsigned count,
	StreamType stream, const jrd_rel* relation, const Format* format)
{
	statistics = {};
	prefixes.clear();

	const unsigned keys = grouping.keys.getCount();
	const FieldNode* fields[MAX_SORT_ITEMS];
	for (unsigned i = 0; i < keys; ++i)
		fields[i] = statisticsField(grouping.keys[i], stream, format);

	for (unsigned n = 0; n < count; ++n)
	{
		const auto& index = indexes[n];
		if (index.idx_flags & idx_condition)
			continue;

		// UNIQUE allows repeated NULLs. Only a primary key or a complete
		// set of NOT NULL columns proves uniqueness for grouping. For
		// expressions and nullable columns use the measured selectivity.
		bool nonNull = !(index.idx_flags & idx_expression);
		KeyMask matched;
		for (unsigned i = 0; i < index.idx_count; ++i)
		{
			const auto& segment = index.idx_rpt[i];
			const auto previous = matched;
			for (unsigned k = 0; k < keys; ++k)
			{
				if (index.idx_flags & idx_expression)
				{
					if (Retrieval::checkIndexExpression(&index, grouping.keys[k], stream))
						matched.set(k);
				}
				else if (fields[k] && fields[k]->fieldStream == stream && fields[k]->fieldId == segment.idx_field)
					matched.set(k);
			}

			// A later segment has no standalone statistic.
			if (matched == previous)
				break;

			if (nonNull && (index.idx_flags & idx_unique))
			{
				const auto field = MET_get_field(relation, segment.idx_field);
				nonNull = field && (field->fld_flags & FLD_not_null);
			}

			const bool unique = i + 1 == index.idx_count && (index.idx_flags & idx_unique) &&
				(nonNull || (index.idx_flags & idx_primary));
			const auto selectivity = segment.idx_selectivity;
			if (unique || (selectivity > 0 && selectivity <= 1))
			{
				const auto groups = unique ? std::numeric_limits<double>::max() : 1.0 / selectivity;
				prefixes.add({matched, groups, static_cast<unsigned>(matched.count()), index.idx_id});
				statistics.unique |= unique;
			}
		}
	}

	if (prefixes.isEmpty() || statistics.unique)
		return;

	std::sort(prefixes.begin(), prefixes.end(), [](const Prefix& a, const Prefix& b)
	{
		if (a.length != b.length)
			return a.length > b.length;
		if (a.groups != b.groups)
			return a.groups > b.groups;
		return a.indexId < b.indexId;
	});

	KeyMask covered;
	double groups = 1;
	double largest = 1;
	unsigned contributors = 0;
	for (const auto& prefix : prefixes)
	{
		largest = MAX(largest, prefix.groups);
		if ((covered & prefix.keys).any())
			continue;

		++contributors;
		covered |= prefix.keys;
		constexpr double limit = std::numeric_limits<double>::max();
		groups = groups < limit / prefix.groups ? groups * prefix.groups : limit;
	}

	statistics.completeStats = covered.count() == keys;
	statistics.indexedGroups = MAX(groups, largest);
	if (contributors > 1)
		statistics.combinedBase = largest;
}

double GroupingStatistics::estimate(double rows) const
{
	if (unique)
		return rows;

	// Separate indexes do not measure correlation. For each value of the
	// most selective prefix, apply the square-root fallback to the
	// remaining rows. Keep the product if it predicts fewer groups.
	double groups = indexedGroups;
	if (combinedBase)
		groups = MIN(groups, std::sqrt(combinedBase * rows));

	if (!completeStats)
		groups = MAX(groups, std::sqrt(rows));

	return MIN(rows, groups);
}

// Estimate output from the logical masks, irrespective of how they are
// scheduled. Each occurrence contributes its own rows, including every ().
double GroupingCardinality::estimate(double rows) const
{
	const unsigned keys = grouping.keys.getCount();
	if (!keys)
		return grouping.setCount;

	const auto full = statistics.estimate(MAX(rows, MINIMUM_CARDINALITY));
	if (full == MINIMUM_CARDINALITY)
		return grouping.setCount;

	const auto factor = std::pow(full, 1.0 / keys);
	double counts[MAX_SORT_ITEMS + 1];
	counts[0] = MINIMUM_CARDINALITY;
	for (unsigned i = 1; i < keys; ++i)
		counts[i] = MIN(full, counts[i - 1] * factor);
	counts[keys] = full;

	// With no matching prefix only the key count matters. Reuse the
	// lengths and multiplicities already computed for the sort chains.
	double total = 0;
	if (prefixes.isEmpty() && graph)
	{
		for (const auto& step : graph->steps)
			total += step.copies * counts[step.length];
		return total;
	}

	for (unsigned i = 0; i < grouping.setCount; ++i)
	{
		KeyMask mask;
		for (unsigned k = 0; k < keys; ++k)
		{
			if (grouping.contains(i, k))
				mask.set(k);
		}

		// A subset provides a lower bound, a superset an upper bound.
		// Both bounds are monotone under inclusion. Prefer the lower bound
		// if statistics collected at different times disagree.
		double lower = MINIMUM_CARDINALITY, upper = full;
		for (const auto& prefix : prefixes)
		{
			const auto common = mask & prefix.keys;
			if (common == prefix.keys)
				lower = MAX(lower, prefix.groups);
			if (common == mask)
				upper = MIN(upper, prefix.groups);
		}

		total += MIN(full, MAX(lower, MIN(upper, counts[mask.count()])));
	}

	return total;
}

namespace
{
	// Append each difference starting at the shortest prefix. Use the same
	// physical positions for navigation, permutation and execution.
	template <typename Add>
	void visitChainKeys(const GroupingSetsDesc& grouping, const GroupingSetsStream::Graph* graph,
		unsigned first, unsigned end, UCHAR* positions, Add add)
	{
		const unsigned keys = grouping.keys.getCount();
		memset(positions, MAX_UCHAR, keys);
		unsigned pos = 0;
		while (end > first)
		{
			--end;
			const auto occurrence = graph ? graph->steps[end].occurrence : end;
			for (unsigned k = 0; k < keys; ++k)
			{
				if (positions[k] == MAX_UCHAR && grouping.contains(occurrence, k))
				{
					positions[k] = static_cast<UCHAR>(pos);
					add(k, pos++, end);
				}
			}
		}
	}
}

// A complete cube is closed under permutation. Map the entire schedule to
// the selected index, including the multiplicity of each SQL occurrence.
// Sparse families instead require the original chain's prefix boundaries.
void GroupingSetsStream::Graph::useIndex(const index_desc& index, unsigned first)
{
	fb_assert(first < steps.getCount() && steps[first].parent == MAX_USHORT);
	orderedRoot = first;
	if (!cube)
		return;

	const unsigned keys = grouping.keys.getCount();
	unsigned order[MAX_SORT_ITEMS] = {};
	unsigned count = 0;
	for (unsigned i = 0; i < index.idx_count && count < keys; ++i)
	{
		for (unsigned j = 0; j < keys; ++j)
		{
			const auto field = nodeAs<FieldNode>(grouping.keys[j]);
			if (field && field->fieldId == index.idx_rpt[i].idx_field)
			{
				order[count++] = j;
				break;
			}
		}
	}
	fb_assert(count == keys);

	UCHAR positions[MAX_SORT_ITEMS];
	unsigned mapping[MAX_SORT_ITEMS] = {};
	bool identity = true;
	fb_assert(!first);
	visitChainKeys(grouping, this, 0, chainEnd(0), positions,
		[&](unsigned key, unsigned pos, unsigned)
		{
			mapping[key] = order[pos];
			identity &= key == order[pos];
		});

	if (identity)
		return;

	const auto number = [&](const Step& step, bool permute)
	{
		unsigned result = 0;
		for (unsigned i = 0; i < keys; ++i)
		{
			if (grouping.contains(step.occurrence, i))
				result |= 1u << (permute ? mapping[i] : i);
		}
		return result;
	};

	struct Occurrence
	{
		USHORT id, copies;
	};
	Array<Occurrence> masks;
	masks.resize(steps.getCount());
	for (const auto& step : steps)
		masks[number(step, false)] = {step.occurrence, step.copies};

	for (auto& step : steps)
	{
		const auto& original = masks[number(step, true)];
		step.occurrence = original.id;
		step.copies = original.copies;
	}
}

GroupingSetsStream::Estimate GroupingSetsStream::Graph::estimate(double rows, bool firstRows) const
{
	Estimate result;
	rows = MAX(rows, MINIMUM_CARDINALITY);
	result.rows = rows;
	result.groups = statistics.estimate(rows);

	result.sortCost = Optimizer::estimateSortCost(rows);
	if (!hashCapacity || statistics.unique || rows <= THRESHOLD_CARDINALITY)
		return result;

	// Once the working set exceeds capacity, cyclic input can evict
	// every group. Account for copies of wide partials in cache lines.
	const auto hashCost = [&](double partials)
	{
		const double copies = 1.0 + format->fmt_length / 64.0;
		return rows * COST_FACTOR_HASHING + Optimizer::estimateSortCost(partials) +
			partials * COST_FACTOR_MEMCOPY * copies;
	};

	result.hashCost = hashCost(result.groups <= hashCapacity ? result.groups : rows);

	// If only the independence assumption predicts a spill, the same
	// statistics also admit fully correlated keys that fit in memory.
	// Balance the cost of the two extremes against the fixed sort cost.
	const auto combinedBase = statistics.combinedBase;
	if (combinedBase && result.groups > hashCapacity && combinedBase <= hashCapacity)
		result.hashCost = (result.hashCost + hashCost(combinedBase)) / 2;

	// Hashing evaluates all aggregates before returning the first row.
	// A buffered sort defers this work until each group is consumed.
	if (firstRows)
		result.hashCost += (rows - rows / result.groups) *
			map.sourceList.getCount() * COST_FACTOR_MEMCOPY;

	return result;
}

// Choose one complete source per unique mask. A missing full set can leave
// several roots, all reading the same buffered input. Never synthesize a group.
GroupingSetsStream::Graph* GroupingSetsStream::makeGraph(thread_db* tdbb,
	CompilerScratch* csb, const GroupingSetsDesc& grouping, MapNode& map, const RseNode* input)
{
	const unsigned keys = grouping.keys.getCount();
	if (!keys || grouping.setCount < 2)
		return nullptr;

	auto& pool = csb->csb_pool;
	auto graph = FB_NEW_POOL(pool) Graph(pool, grouping, map);
	if (!graph->build(tdbb, csb, grouping, map, input, true))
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
	USHORT* nextRoot = &root;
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

			// A second child would need a materialized partial state.
			// Otherwise look for another prefix or start a new input chain.
			if (graph->sharePartials && (!parent || candidate.child != MAX_USHORT))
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
		else if (!graph->sharePartials)
		{
			// These chains are independent. Keep the most detailed sets
			// first so a fetch can fill a batch without starting more sorts.
			fb_assert(!parent);
			*nextRoot = static_cast<USHORT>(i);
			nextRoot = &set.sibling;
			++roots;
		}
		else
		{
			if (!parent)
				++roots;
			auto& head = parent ? parent->child : root;
			set.sibling = head;
			head = static_cast<USHORT>(i);
		}
	}

	// Even disjoint sets can use an explicitly requested index for one root.
	if (roots == grouping.setCount && !hasNavigationPlan(csb, input))
		return nullptr;

	graph->cube = cube.hasData();
	graph->roots = roots;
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

	if (graph->stateCount() > Statement::MAX_REQUEST_SIZE / sizeof(AggregateState) / graph->maxLevels)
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
		if (graph.distinctFormat)
			distinct = FB_NEW_POOL(pool) GroupingDistinctBuffer(pool, graph, graph.maxLevels);
		if (graph.stateCount())
			states = FB_NEW_POOL(pool) AggregateState[graph.maxLevels * graph.stateCount()];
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
		return states[(index - first) * graph.stateCount() + slot];
	}

	// Graph steps run from the longest prefix to the shortest.
	unsigned depth() const
	{
		return end - level - 1;
	}

	// Only reopen the levels that closed on the preceding key change.
	void openLevels()
	{
		while (level > first)
		{
			--level;
			if (distinct.hasData())
				distinct->openLevel(depth());

			for (unsigned i = 0; i < graph.aggregates.getCount(); ++i)
			{
				const auto& work = graph.aggregates[i];
				if (work.strategy == Graph::Strategy::DISTINCT)
					continue;

				const auto agg = nodeAs<AggNode>(graph.map.sourceList[i]);
				const bool initialized = state(level, work.slot).init(*agg);
				fb_assert(initialized);
			}
		}
	}

	void closeLevel()
	{
		for (unsigned i = 0; i < graph.stateCount(); ++i)
			state(level, i).finish();
		++level;
	}

	const Graph& graph;
	Array<RecordBuffer*> buffers;	// indexed by the number of keys, not by set
	AutoPtr<GroupingDistinctBuffer> distinct;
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
}

unsigned GroupingSetsStream::Graph::chainEnd(unsigned first) const
{
	unsigned end = first + 1;
	while (end < steps.getCount() && steps[end].chained)
		++end;
	return end;
}

// Only raw input roots can use the relation's order. Each boundary must
// stay contiguous, except in a complete cube where useIndex remaps all masks.
void GroupingSetsStream::Graph::setOrder(SortNode& order, UCHAR* ends, unsigned first) const
{
	fb_assert(steps[first].parent == MAX_USHORT && steps[first].length);
	order.unique = true;
	order.groupingEnds = ends;
	order.expressions.clear();
	order.direction.clear();
	order.nullOrder.clear();

	UCHAR positions[MAX_SORT_ITEMS];
	visitChainKeys(grouping, this, first, chainEnd(first), positions,
		[&](unsigned key, unsigned pos, unsigned step)
		{
			ends[pos] = cube ? steps[first].length : steps[step].length;
			order.expressions.add(grouping.keys[key]);
			order.direction.add(ORDER_ANY);
			order.nullOrder.add(NULLS_DEFAULT);
		});
}

GroupingSetsStream* GroupingSetsStream::compile(thread_db* tdbb, Optimizer* opt, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RseNode* rse)
{
	const auto csb = opt->getCompilerScratch();
	auto& pool = csb->csb_pool;
	auto graph = makeGraph(tdbb, csb, *grouping, *map, rse);
	auto& keys = grouping->keys;
	Graph* inputGraph = nullptr;
	const bool canOptimize = graph && !csb->csb_resources->functions.hasData() &&
		!csb->csb_resources->procedures.hasData();

	// Hash reduction is safe only when every other chain reads partials.
	if (canOptimize && graph->sharePartials && graph->roots == 1 &&
		graph->steps.front().length == keys.getCount())
	{
		bool hashable = true;
		graph->format = makePartialFormat(pool, keys.getCount(), *map,
			[&](unsigned i, dsc& desc)
			{
				keys[i]->getDesc(tdbb, csb, &desc);
				if (!HashAggregateStream::supportsKey(desc) || !keys[i]->deterministic(tdbb))
					hashable = false;
			});

		if (hashable)
		{
			const unsigned aggregates = map->sourceList.getCount();
			const unsigned keyLength = graph->format->fmt_length - aggregates * sizeof(AggregateState::Partial);
			graph->hashBudget = HashAggregateStream::getBudget(
				tdbb->getDatabase()->dbb_config->getTempCacheLimit());
			graph->hashCapacity = HashAggregateStream::getCapacity(graph->hashBudget, keyLength, aggregates);
		}
	}

	// For buffered input, avoiding one sort does not necessarily pay for
	// a full index walk. Offer it for explicit navigation or early output.
	if (canOptimize && (graph->format || opt->favorFirstRows() || hasNavigationPlan(csb, rse)) &&
		!rse->rse_sorted && !rse->rse_projection && !rse->rse_aggregate &&
		!rse->rse_first && !rse->rse_skip && rse->rse_relations.getCount() == 1 &&
		nodeIs<RelationSourceNode>(rse->rse_relations[0]))
	{
		inputGraph = graph;
		if (graph->steps.front().length && std::all_of(keys.begin(), keys.end(),
			[](const auto& key) { return nodeIs<FieldNode>(key); }))
		{
			auto order = FB_NEW_POOL(pool) SortNode(pool);
			graph->setOrder(*order, FB_NEW_POOL(pool) UCHAR[keys.getCount()], 0);
			rse->rse_aggregate = order;
		}
	}

	GroupingCardinality cardinality(*grouping, inputGraph);
	const auto next = opt->compile(rse, nullptr, &cardinality);
	if (inputGraph)
	{
		if (!rse->rse_aggregate)
			graph->orderedRoot = MAX_USHORT;
		rse->rse_aggregate = nullptr;
	}
	opt->generateAggregateDistincts(map);

	BufferedStream* buffer = nullptr;
	if (graph && graph->format)
	{
		// When navigation was ineligible the optimizer did not see this graph.
		if (!inputGraph)
			graph->statistics = cardinality.statistics;
		graph->costs = graph->estimate(next->getCardinality(), opt->favorFirstRows());
		if (graph->orderedRoot == MAX_USHORT && graph->costs.useHash())
		{
			buffer = FB_NEW_POOL(pool) HashAggregateStream(tdbb, csb, next, graph->format,
				keys, *map, graph->hashBudget);
		}
	}

	// Later roots rewind the original rows even if one chain avoids sorting.
	const bool direct = graph && graph->roots == 1 && graph->orderedRoot == 0;
	if (!buffer && !direct)
		buffer = FB_NEW_POOL(pool) BufferedStream(tdbb, csb, next, &keys);

	return FB_NEW_POOL(pool) GroupingSetsStream(tdbb, csb, stream, grouping, map, next, buffer, graph,
		cardinality.estimate(next->getCardinality()));
}

GroupingSetsStream::GroupingSetsStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
	GroupingSetsDesc* grouping, MapNode* map, RecordSource* next, BufferedStream* buffer, const Graph* graph,
	double cardinality)
	: BaseAggWinStream(tdbb, csb, stream, &grouping->keys, graph ? nullptr : map, false,
		buffer ? buffer : next),
	  m_grouping(*grouping),
	  m_graph(graph),
	  m_buffer(buffer),
	  m_partialFormat(buffer ? buffer->getPartialFormat() : graph->format)
{
	if (graph && graph->buffers && !m_partialFormat)
	{
		m_partialFormat = makePartialFormat(csb->csb_pool, grouping->keys.getCount(), *map,
			[&](unsigned i, dsc& desc) { desc = buffer->getProjectedDesc(i); });
	}

	m_cardinality = cardinality;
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
		impure->nextSet = m_graph->chainEnd(first);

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

	visitChainKeys(m_grouping, m_graph, first, impure->nextSet, impure->positions,
		[&](unsigned key, unsigned pos, unsigned)
		{
			impure->keyIds[pos] = static_cast<UCHAR>(key);
			group.add(m_grouping.keys[key]);
		});

	// Only roots rewind the original input. Descendants read partial states.
	const bool rewind = first && (!partials || !partials->source);
	if (rewind)
		m_buffer->locate(tdbb, 0);

	impure->state = STATE_GROUPING;
	if ((m_graph && first == m_graph->orderedRoot) || group.isEmpty() ||
		(rewind && !m_buffer->getCount(tdbb)) ||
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
		const auto& desc = m_partialFormat ? m_partialFormat->fmt_desc[keyId] : m_buffer->getProjectedDesc(keyId);
		map.makeKey(tdbb, i, group[i], desc, ORDER_ASC, NULLS_DEFAULT);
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
	const ValueExprNode* node, unsigned index, dsc& temp) const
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
	return m_buffer ? m_buffer->getProjectedValue(tdbb, request, key, temp) : EVL_expr(tdbb, request, node);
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
			m_buffer->locate(tdbb, position);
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
	const unsigned count = m_graph->map.sourceList.getCount();
	if (!m_graph->sharePartials)
	{
		// Evaluate each argument (including FILTER) once per row in this chain.
		const auto distinct = partials->distinct.get();
		if (distinct)
			distinct->beginRow();

		for (unsigned i = 0; i < count; ++i)
		{
			const auto& work = m_graph->aggregates[i];
			const auto arg = nodeAs<AggNode>(m_graph->map.sourceList[i])->arg;
			const auto value = arg ? EVL_expr(tdbb, request, arg) : nullptr;
			if (work.strategy == Graph::Strategy::DISTINCT)
			{
				distinct->put(tdbb, work.slot, value);
				continue;
			}

			const auto end = work.strategy == Graph::Strategy::MERGE ? partials->first + 1 : partials->end;
			for (unsigned j = partials->first; j < end; ++j)
				partials->state(j, work.slot).accumulate(tdbb, value);
		}

		if (distinct)
			distinct->storeRow(tdbb);
		return;
	}

	const auto row = partials->source ? partials->source->getTempRecord() :
		m_buffer ? m_buffer->getPartialRecord(request) : nullptr;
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
		if (partials.distinct.hasData())
			partials.distinct->evaluate(tdbb, m_graph->map, partials.depth());

		if (m_graph->mergeCount && partials.level + 1 < partials.end)
		{
			for (const auto& work : m_graph->aggregates)
			{
				if (work.strategy != Graph::Strategy::MERGE)
					continue;

				auto& target = partials.state(partials.level + 1, work.slot);
				if (!target.merge(tdbb, partials.state(partials.level, work.slot)))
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
		const auto& work = m_graph->aggregates[i];
		const auto value = work.strategy == Graph::Strategy::DISTINCT ? partials.distinct->result(work.slot) :
			partials.state(partials.level, work.slot).result(temp);
		if (value)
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
		line.printf("Aggregate (grouping sets: %u, %s, unique sets: %u, chains: %u, "
			"buffers: %u, input sets: %u%s)", unsigned(m_grouping.setCount),
			m_graph->sharePartials ? "shared states" : "shared sorts",
			unsigned(m_graph->steps.getCount()), m_graph->chains, m_graph->buffers, m_graph->roots,
			m_graph->subqueryArguments ? ", subquery arguments" : "");

		string details;
		const bool ordered = m_graph->orderedRoot != MAX_USHORT;
		const auto& costs = m_graph->costs;
		if (costs.rows)
		{
			const char* strategy = ordered ? "index" :
				costs.useHash() ? "hash and sort" : "sort";
			const auto& statistics = m_graph->statistics;
			const char* source = statistics.unique ? "unique" :
				statistics.combinedBase ? (statistics.completeStats ? "combined" : "combined prefix") :
				statistics.completeStats ? "index" : statistics.indexedGroups ? "prefix" : "estimated";
			details.printf("Grouping input (order: %s, estimated rows: %.0f, groups: %.0f (%s), sorts: %u",
				strategy, costs.rows, costs.groups, source, m_graph->chains - unsigned(ordered));
			if (costs.hashCost > 0)
			{
				string text;
				text.printf(", sort cost: %.1f, hash cost: %.1f, hash capacity: %u",
					costs.sortCost, costs.hashCost, m_graph->hashCapacity);
				details += text;
			}
			details += ")";
		}
		else if (ordered)
			details.printf("Buffered input (order: index, sort chains: %u)", m_graph->chains - 1);
		else
			details.printf("Buffered input (sort chains: %u)", m_graph->chains);

		if (m_graph->distinctFormat)
		{
			string text;
			text.printf(" (buffered distinct: %u)", unsigned(m_graph->distinct.getCount()));
			details += text;
		}

		auto& detail = planEntry.lines.add();
		detail.level = 1;
		detail.text = details;
	}
	else
		line.printf("Aggregate (grouping sets: %u)", unsigned(m_grouping.setCount));
	printOptInfo(planEntry.lines);

	if (recurse)
		m_next->getPlan(tdbb, planEntry.children.add(), level + 1, recurse);
}
