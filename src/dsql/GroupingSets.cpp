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
 * Karol Bieniaszewski (grouping sets)
 */

#include "firebird.h"
#include <algorithm>
#include <bitset>
#include <limits>
#include <numeric>
#include "../dsql/GroupingSets.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../dsql/NodePrinter.h"
#include "../dsql/Visitors.h"
#include "../dsql/errd_proto.h"
#include "../dsql/gen_proto.h"
#include "../dsql/make_proto.h"
#include "../dsql/pass1_proto.h"
#include "../jrd/RecordSourceNodes.h"
#include "../common/classes/auto.h"
#include "../common/StatusArg.h"

using namespace Firebird;

namespace Jrd {


void GroupingClause::getChildren(NodeRefsHolder& holder, bool dsql) const
{
	ValueExprNode::getChildren(holder, dsql);

	for (const auto& element : elements)
	{
		holder.add(element.items);
		holder.add(element.groupingSets);
	}
}

Firebird::string GroupingClause::internalPrint(NodePrinter& printer) const
{
	ValueExprNode::internalPrint(printer);

	NODE_PRINT(printer, distinct);

	printer.begin("elements");

	unsigned n = 0;

	for (const auto& element : elements)
	{
		Firebird::string name;
		name.printf("element%u", n++);

		printer.begin(name);
		printer.print("type", static_cast<int>(element.type));
		printer.print("items", element.items);
		printer.print("groupingSets", element.groupingSets);
		printer.end();
	}

	printer.end();

	return "GroupingClause";
}

GroupingClause* GroupingClause::dsqlPass(DsqlCompilerScratch* dsqlScratch)
{
	GroupingClause* node = FB_NEW_POOL(dsqlScratch->getPool()) GroupingClause(dsqlScratch->getPool());

	for (auto& element : elements)
	{
		node->addElement(element.type,
			Node::doDsqlPass(dsqlScratch, element.items),
			Node::doDsqlPass(dsqlScratch, element.groupingSets));
	}

	node->distinct = distinct;

	return node;
}

Firebird::string GroupingSpec::internalPrint(NodePrinter& printer) const
{
	NODE_PRINT(printer, keys);
	printer.begin("sets");
	for (unsigned i = 0; i < sets.getCount(); ++i)
	{
		Firebird::string name;
		name.printf("%u", i);
		printer.begin(name);
		printer.print("ordinal", i);
		printer.begin("dimensions");

		unsigned n = 0;
		for (unsigned key = 0; key < keys->items.getCount(); ++key)
		{
			if (sets[i].contains(key))
			{
				name.printf("%u", n++);
				printer.print(name, key);
			}
		}

		printer.end();
		printer.end();
	}
	printer.end();
	NODE_PRINT(printer, distinct);

	return "GroupingSpec";
}


namespace
{
	ValueExprNode* effectiveGroupingItem(ValueExprNode* node)
	{
		if (auto aliasNode = nodeAs<DsqlAliasNode>(node))
			return aliasNode->value;

		return node;
	}

	void tooManyGroupingSets()
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_command_err) <<
				  Arg::Gds(isc_random) << Arg::Str("Too many grouping sets"));
	}

	// Resolve each grouping unit once before expanding products of sets.
	class GroupingSpecBuilder
	{
		using Set = GroupingSpec::Set;

	public:
		GroupingSpecBuilder(DsqlCompilerScratch* aDsqlScratch, ValueListNode* aSelectList)
			: dsqlScratch(aDsqlScratch),
			  pool(aDsqlScratch->getPool()),
			  selectList(aSelectList)
		{
		}

		GroupingSpec* build(GroupingClause* clause)
		{
			fb_assert(clause);

			spec = FB_NEW_POOL(pool) GroupingSpec(pool);
			spec->distinct = clause->distinct;

			expandClause(clause);
			if (spec->distinct && spec->sets.getCount() > 1)
				removeDuplicates();

			return spec;
		}

	private:
		unsigned addDimension(ValueExprNode* expr)
		{
			auto& keys = spec->keys->items;
			for (unsigned i = 0; i < keys.getCount(); ++i)
			{
				if (PASS1_node_match(dsqlScratch, keys[i], expr, false))
					return i;
			}

			if (keys.getCount() >= MAX_SORT_ITEMS)
			{
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
						  Arg::Gds(isc_dsql_command_err) <<
						  Arg::Gds(isc_dsql_max_group_items));
			}

			spec->keys->add(expr);
			return keys.getCount() - 1;
		}

		void addItems(Set& set, ValueListNode* items)
		{
			if (!items)
				return;

			AutoSetRestore<GroupingSpec*> binding(&dsqlScratch->groupingScope.spec, spec);
			const auto resolved = PASS1_group_by_list(dsqlScratch, items, selectList);
			for (auto& item : resolved->items)
				set.add(addDimension(effectiveGroupingItem(item)));
		}

		// Sort positions, not the output. The first occurrence of each mask
		// must survive in its original position relative to the other sets.
		void removeDuplicates()
		{
			auto& sets = spec->sets;
			const auto width = (spec->keys->items.getCount() + 7) / 8;
			HalfStaticArray<USHORT, 16> order(pool);
			order.resize(sets.getCount());
			std::iota(order.begin(), order.end(), 0);

			std::sort(order.begin(), order.end(), [&](USHORT a, USHORT b)
			{
				const int cmp = memcmp(sets[a].mask, sets[b].mask, width);
				return cmp ? cmp < 0 : a < b;
			});

			std::bitset<MAX_GROUPING_SETS> duplicates;
			for (unsigned i = 1; i < order.getCount(); ++i)
			{
				if (!memcmp(sets[order[i - 1]].mask, sets[order[i]].mask, width))
					duplicates.set(order[i]);
			}

			unsigned count = 0;
			for (unsigned i = 0; i < sets.getCount(); ++i)
			{
				if (!duplicates[i])
					sets[count++] = sets[i];
			}

			sets.shrink(count);
		}

		// Enforce the limit on occurrences before GROUP BY DISTINCT. Check
		// the entire expansion before allocating space or constructing masks.
		static Set* appendSets(Array<Set>& sets, unsigned count)
		{
			const auto start = sets.getCount();
			if (count > MAX_GROUPING_SETS - start)
				tooManyGroupingSets();

			return sets.getBuffer(start + count) + start;
		}

		void expandClause(GroupingClause* clause)
		{
			auto& sets = spec->sets;
			Array<Set> alternatives(pool);

			for (auto& element : clause->elements)
			{
				if (sets.isEmpty())
				{
					expandElement(element, sets);
					continue;
				}

				alternatives.clear();
				expandElement(element, alternatives);
				const auto count = sets.getCount();
				const auto factor = alternatives.getCount();
				fb_assert(factor);
				if (count > MAX_GROUPING_SETS / factor)
					tooManyGroupingSets();

				// Expand backwards so unread prefixes are never overwritten.
				sets.getBuffer(count * factor);
				for (unsigned i = count; i-- > 0;)
				{
					const auto prefix = sets[i];
					for (unsigned j = 0; j < factor; ++j)
						sets[i * factor + j] = prefix | alternatives[j];
				}
			}
		}

		void expandElement(GroupingClause::Element& element, Array<Set>& output)
		{
			using Type = GroupingClause::Element::Type;
			switch (element.type)
			{
				case Type::SIMPLE:
				case Type::EMPTY:
				{
					Set set;
					addItems(set, element.items);
					*appendSets(output, 1) = set;
					break;
				}

				case Type::ROLLUP:
				case Type::CUBE:
				{
					Array<Set> units(pool);
					expandList(element.groupingSets, units);
					if (element.type == Type::ROLLUP)
						expandRollup(units, output);
					else
						expandCube(units, output);
					break;
				}

				case Type::GROUPING_SETS:
					expandList(element.groupingSets, output);
					break;
			}
		}

		void expandList(GroupingClause* clause, Array<Set>& output)
		{
			fb_assert(clause);

			for (auto& element : clause->elements)
				expandElement(element, output);
		}

		static void expandRollup(const Array<Set>& units, Array<Set>& output)
		{
			// Build each prefix once, starting with the empty set at the end.
			const auto count = units.getCount();
			auto sets = appendSets(output, count + 1);
			sets[count] = Set{};
			for (unsigned i = 0; i < count; ++i)
				sets[count - i - 1] = sets[count - i] | units[i];
		}

		static void expandCube(const Array<Set>& units, Array<Set>& output)
		{
			if (units.getCount() >= std::numeric_limits<unsigned>::digits)
				tooManyGroupingSets();

			auto sets = appendSets(output, 1u << units.getCount());
			sets[0] = Set{};

			// For each prefix, emit the variant with the next unit first.
			unsigned count = 1;
			for (const auto& unit : units)
			{
				for (unsigned i = count; i-- > 0;)
				{
					sets[2 * i + 1] = sets[i];
					sets[2 * i] = sets[i] | unit;
				}
				count *= 2;
			}
		}

	private:
		DsqlCompilerScratch* dsqlScratch;
		MemoryPool& pool;
		ValueListNode* selectList;
		GroupingSpec* spec = nullptr;
	};

	void postGroupingValidationError(const string& message)
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_command_err) <<
				  Arg::Gds(isc_random) << Arg::Str(message));
	}

} // namespace


int GroupingSpec::findKey(DsqlCompilerScratch* dsqlScratch, const ExprNode* node) const
{
	for (unsigned i = 0; i < keys->items.getCount(); ++i)
	{
		if (keys->items[i].getObject() == node ||
			PASS1_node_match(dsqlScratch, node, keys->items[i], false))
		{
			return i;
		}
	}

	return -1;
}

bool GroupingSpec::canOmit(unsigned keyId) const
{
	for (const auto& set : sets)
	{
		if (!set.contains(keyId))
			return true;
	}

	return false;
}

void GroupingSpec::genBlr(DsqlCompilerScratch* dsqlScratch, dsql_map* map)
{
	dsqlScratch->appendUChar(blr_grouping_sets);
	dsqlScratch->appendUChar(blr_grouping_sets_version1);
	dsqlScratch->appendUChar(keys->items.getCount());
	for (auto& key : keys->items)
		GEN_expr(dsqlScratch, key);

	dsqlScratch->appendUShort(sets.getCount());
	const unsigned width = (keys->items.getCount() + 7) / 8;
	for (const auto& set : sets)
		dsqlScratch->appendBytes(set.mask, width);

	// All three sections use the original map positions. A key need not be
	// projected, and indicators may refer to it in any order.
	Array<dsql_map*> outputs(getPool()), indicators(getPool()), aggregates(getPool());
	for (auto item = map; item; item = item->map_next)
	{
		if (nodeIs<AggNode>(item->map_node))
			aggregates.add(item);
		else if (nodeIs<GroupingNode>(item->map_node))
			indicators.add(item);
		else
			outputs.add(item);
	}

	if (outputs.getCount() + indicators.getCount() + aggregates.getCount() > MAX_USHORT)
		postGroupingValidationError("Too many grouping output fields");

	// Remapping and argument binding both retain the canonical key pointer.
	const auto emitKey = [&](ValueExprNode* node)
	{
		FB_SIZE_T id;
		if (!keys->items.find(node, id))
			postGroupingValidationError("Unbound grouping key");
		dsqlScratch->appendUChar(id);
	};

	dsqlScratch->appendUShort(outputs.getCount());
	for (const auto item : outputs)
	{
		dsqlScratch->appendUShort(item->map_position);
		emitKey(item->map_node);
	}

	dsqlScratch->appendUShort(indicators.getCount());
	for (const auto item : indicators)
	{
		auto& args = nodeAs<GroupingNode>(item->map_node)->args->items;
		dsqlScratch->appendUShort(item->map_position);
		dsqlScratch->appendUChar(args.getCount());
		for (auto& arg : args)
			emitKey(arg);
	}

	dsqlScratch->appendUChar(blr_map);
	dsqlScratch->appendUShort(aggregates.getCount());
	for (const auto item : aggregates)
	{
		dsqlScratch->appendUShort(item->map_position);
		GEN_expr(dsqlScratch, item->map_node);
	}
}


ExprNode* FieldRemapper::visit(ExprNode* node)
{
	if (!node)
		return nullptr;

	// Match the resolved expression before remapping its children. In a
	// subquery only expressions referencing this outer scope are candidates.
	const auto spec = dsqlScratch->groupingScope.spec;
	if (spec && !window && node->getKind() == DmlNode::KIND_VALUE &&
		!nodeIs<DsqlMapNode>(node) && !nodeIs<AggNode>(node) && !nodeIs<DsqlAliasNode>(node) &&
		(currentLevel == context->ctx_scope_level ||
			(currentLevel > context->ctx_scope_level &&
				FieldFinder::find(getPool(), context->ctx_scope_level, FIELD_MATCH_TYPE_EQUAL, node))))
	{
		if (auto grouping = nodeAs<GroupingNode>(node))
		{
			// GROUPING and GROUPING_ID can share a map entry but have different names.
			auto mapped = PASS1_post_map(dsqlScratch, grouping, context, nullptr);
			mapped->nameSource = grouping;
			return mapped;
		}

		// Map the entire expression. Its inputs still belong to the child
		// RSE, even if a different grouping set omits one of them.
		const int keyId = spec->findKey(dsqlScratch, node);
		if (keyId < 0)
			return remapChildren(node);

		auto mapped = PASS1_post_map(dsqlScratch, spec->keys->items[keyId], context, nullptr);
		mapped->nameSource = static_cast<ValueExprNode*>(node);
		mapped->setNullable = spec->canOmit(keyId);
		if (mapped->setNullable)
			++nullableGroupingKeys;

		return mapped;
	}

	return remapChildren(node);
}

ExprNode* FieldRemapper::remapChildren(ExprNode* node)
{
	const auto previous = nullableGroupingKeys;
	auto result = node->dsqlFieldRemapper(*this);

	// Descriptors cached before grouping still describe the input row.
	// Refresh only ancestors of omitted keys, using each expression's own
	// NULL rules (e.g. COALESCE may still have a non-NULL result).
	if (previous != nullableGroupingKeys && result == node && node->getKind() == DmlNode::KIND_VALUE)
	{
		const auto value = static_cast<ValueExprNode*>(node);
		if (const auto cast = nodeAs<CastNode>(value))
		{
			dsc source;
			DsqlDescMaker::fromNode(dsqlScratch, &source, cast->source);
			cast->castDesc.setNullable(source.isNullable());
		}

		if (const auto desc = value->dsqlSetableDesc(); desc && !desc->isUnknown())
		{
			desc->clear();
			value->makeDsqlDesc(dsqlScratch);
		}
	}

	return result;
}


ValueExprNode* GroupingNode::dsqlPass(DsqlCompilerScratch* dsqlScratch)
{
	const auto& scope = dsqlScratch->groupingScope;
	const char* functionName = getDsqlFunctionName();

	if (dsqlScratch->inWhereClause > scope.whereDepth)
		postGroupingValidationError(string(functionName) + " is not allowed in the WHERE clause");
	if (dsqlScratch->inGroupByClause > scope.groupByDepth)
		postGroupingValidationError(string(functionName) + " is not allowed in the GROUP BY clause");
	if (dsqlScratch->inAggregateFunction > scope.aggregateDepth)
		postGroupingValidationError(string(functionName) + " is not allowed in aggregate function arguments");
	if (!scope.spec || dsqlScratch->scopeLevel != scope.level)
		postGroupingValidationError(string(functionName) + " is only allowed with ROLLUP, CUBE or GROUPING SETS");

	if (!args || args->items.isEmpty())
		postGroupingValidationError(string(functionName) + " requires at least one argument");

	if (args->items.getCount() > MAX_GROUPING_ARGS)
		postGroupingValidationError(string(functionName) + " supports at most 63 arguments");

	// Resolve arguments once, with the same alias and position rules as GROUP BY.
	AutoSetRestore<USHORT> inGroupBy(&dsqlScratch->inGroupByClause, dsqlScratch->inGroupByClause + 1);
	const auto resolved = PASS1_group_by_list(dsqlScratch, args, scope.selectList);
	for (auto& arg : resolved->items)
	{
		const int keyId = scope.spec->findKey(dsqlScratch, arg);
		if (keyId < 0)
			postGroupingValidationError(string(functionName) + " argument must match a grouping expression");

		arg = scope.spec->keys->items[keyId];
	}

	auto& pool = dsqlScratch->getPool();
	return FB_NEW_POOL(pool) GroupingNode(pool, resolved, dsqlGroupingIdFunction);
}


namespace GroupingSets {

GroupingSpec* bind(DsqlCompilerScratch* dsqlScratch, GroupingClause* clause,
	ValueListNode* selectList)
{
	AutoSetRestore<USHORT> inGroupBy(&dsqlScratch->inGroupByClause,
		dsqlScratch->inGroupByClause + 1);
	GroupingSpecBuilder builder(dsqlScratch, selectList);
	return builder.build(clause);
}

// Keep the full GROUP BY clause on the parsed RSE for checks performed
// before pass1_rse (e.g. recursive CTEs). Only flatten ordinary groups here.
ValueListNode* getSimpleGroup(MemoryPool& pool, GroupingClause* clause)
{
	using Type = GroupingClause::Element::Type;

	// A standalone GROUP BY () forces aggregation without grouping keys.
	// An empty set mixed with other elements needs grouping set expansion.
	if (clause->elements.getCount() == 1 && clause->elements[0].type == Type::EMPTY)
		return FB_NEW_POOL(pool) ValueListNode(pool);

	for (const auto& element : clause->elements)
	{
		if (element.type != Type::SIMPLE)
			return nullptr;
	}

	if (clause->elements.getCount() == 1)
		return clause->elements[0].items;

	auto group = FB_NEW_POOL(pool) ValueListNode(pool);
	for (auto& element : clause->elements)
	{
		for (auto& item : element.items->items)
			group->add(item);
	}

	return group;
}

} // namespace GroupingSets

} // namespace Jrd
