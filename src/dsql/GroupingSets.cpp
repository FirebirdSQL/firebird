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
#include "../jrd/jrd_proto.h"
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

Firebird::string GroupingSpec::Set::internalPrint(NodePrinter& printer) const
{
	NODE_PRINT(printer, ordinal);

	printer.begin("dimensions");

	unsigned n = 0;

	for (auto dimension = dimensions.begin(); dimension != dimensions.end(); ++dimension)
	{
		Firebird::string name;
		name.printf("%u", n++);
		printer.print(name, *dimension);
	}

	printer.end();

	return "GroupingSpec::Set";
}

Firebird::string GroupingSpec::internalPrint(NodePrinter& printer) const
{
	NODE_PRINT(printer, keys);
	NODE_PRINT(printer, sets);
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

	bool selectListHasAsterisk(ValueListNode* selectList)
	{
		if (!selectList)
			return true;

		for (auto item = selectList->items.begin(); item != selectList->items.end(); ++item)
		{
			if (auto fieldNode = nodeAs<FieldNode>(*item))
			{
				if (!fieldNode->dsqlName.hasData())
					return true;
			}
		}

		return false;
	}

	void postAmbiguousSelectListName(const MetaName& name)
	{
		TEXT buffer1[] = "an item";
		TEXT buffer2[] = "an item in the select list with name";

		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-204) <<
				  Arg::Gds(isc_dsql_ambiguous_field_name) << Arg::Str(buffer1) <<
															 Arg::Str(buffer2) <<
				  Arg::Gds(isc_random) << name);
	}

	bool rawQualifierMatchesContext(const QualifiedName& qualifier, const dsql_ctx* context)
	{
		if (qualifier.object.isEmpty())
			return true;

		if (!context)
			return false;

		if (context->ctx_internal_alias.object.hasData())
			return PASS1_compare_alias(context->ctx_internal_alias, qualifier);

		if (context->ctx_relation)
			return PASS1_compare_alias(context->ctx_relation->rel_name, qualifier);

		if (context->ctx_procedure)
			return PASS1_compare_alias(context->ctx_procedure->prc_name, qualifier);

		if (context->ctx_table_value_fun)
		{
			QualifiedName functionName;
			functionName.object = context->ctx_table_value_fun->funName;
			return PASS1_compare_alias(functionName, qualifier);
		}

		return context->ctx_alias.hasData() && PASS1_compare_alias(context->ctx_alias[0], qualifier);
	}

	ValueExprNode* resolveRawGroupingItem(ValueExprNode* node, ValueListNode* selectList,
		bool resolvePositions = true)
	{
		if (!node || !selectList)
			return node;

		if (auto fieldNode = nodeAs<FieldNode>(node))
		{
			if (fieldNode->dsqlName.hasData())
			{
				ValueExprNode* found = nullptr;

				for (auto item = selectList->items.begin(); item != selectList->items.end(); ++item)
				{
					ValueExprNode* selectItem = *item;
					bool matched = false;

					if (fieldNode->dsqlQualifier.object.isEmpty())
					{
						if (auto aliasNode = nodeAs<DsqlAliasNode>(selectItem))
						{
							if (aliasNode->name == fieldNode->dsqlName)
							{
								selectItem = aliasNode->value;
								matched = true;
							}
						}
						else if (auto selectField = nodeAs<FieldNode>(selectItem))
						{
							matched = selectField->dsqlQualifier.object.isEmpty() &&
								selectField->dsqlName == fieldNode->dsqlName;
						}
					}

					if (!matched)
					{
						if (auto derivedField = nodeAs<DerivedFieldNode>(selectItem))
						{
							matched = derivedField->name == fieldNode->dsqlName &&
								rawQualifierMatchesContext(fieldNode->dsqlQualifier,
									derivedField->context);
						}
					}

					if (matched)
					{
						if (found)
							postAmbiguousSelectListName(fieldNode->dsqlName);

						found = selectItem;
					}
				}

				if (found)
					return found;
			}
		}
		else if (resolvePositions)
		{
			if (auto literal = nodeAs<LiteralNode>(node))
			{
				if (literal->litDesc.dsc_dtype == dtype_long)
				{
					const ULONG position = literal->getSlong();

					if (position < 1 || position > (ULONG) selectList->items.getCount())
					{
						ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
								  Arg::Gds(isc_dsql_column_pos_err) << Arg::Str("GROUP BY"));
					}

					return effectiveGroupingItem(selectList->items[position - 1]);
				}
			}
		}

		return node;
	}

	void tooManyGroupingSets()
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_command_err) <<
				  Arg::Gds(isc_random) << Arg::Str("Too many grouping sets"));
	}

	bool groupingSetMatches(const GroupingSpec::Set& left, const GroupingSpec::Set& right)
	{
		if (left.dimensions.getCount() != right.dimensions.getCount())
			return false;

		auto l = left.dimensions.begin();

		for (auto r = right.dimensions.begin(); r != right.dimensions.end(); ++r, ++l)
		{
			if (*l != *r)
				return false;
		}

		return true;
	}

	void mergeGroupingSet(GroupingSpec::Set& target, const GroupingSpec::Set& source)
	{
		for (auto dimension = source.dimensions.begin(); dimension != source.dimensions.end(); ++dimension)
			target.dimensions.addUniq(*dimension);
	}

	GroupingSpec::Set& addScratchGroupingSet(ObjectsArray<GroupingSpec::Set>& sets,
		const GroupingSpec::Set& set)
	{
		if (sets.getCount() >= MAX_GROUPING_SETS)
			tooManyGroupingSets();

		const auto pos = sets.add(set);
		return sets[pos];
	}

	// The native path binds each grouping unit before expanding products. The
	// UNION path must defer name resolution until each branch has a context.
	class GroupingSpecBuilder
	{
	public:
		enum class Mode { RAW, BOUND };

		GroupingSpecBuilder(DsqlCompilerScratch* aDsqlScratch, MemoryPool& aPool,
				ValueListNode* aSelectList, Mode aMode = Mode::RAW)
			: dsqlScratch(aDsqlScratch),
			  pool(aPool),
			  selectList(aSelectList),
			  mode(aMode),
			  resolvePositions(!selectListHasAsterisk(aSelectList))
		{
		}

		GroupingSpec* build(GroupingClause* clause)
		{
			fb_assert(clause);

			spec = FB_NEW_POOL(pool) GroupingSpec(pool);
			spec->distinct = clause->distinct;

			ObjectsArray<GroupingSpec::Set> sets(pool);
			expandClause(clause, sets);

			for (const auto& set : sets)
				addResultSet(set);

			return spec;
		}

	private:
		unsigned addDimension(ValueExprNode* expr)
		{
			auto& keys = spec->keys->items;
			for (unsigned i = 0; i < keys.getCount(); ++i)
			{
				if (PASS1_node_match(dsqlScratch, keys[i], expr, mode == Mode::RAW))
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

		void addItems(GroupingSpec::Set& set, ValueListNode* items)
		{
			if (!items)
				return;

			if (mode == Mode::BOUND)
			{
				AutoSetRestore<GroupingSpec*> binding(&dsqlScratch->activeGroupingSpec, spec);
				const auto resolved = PASS1_group_by_list(dsqlScratch, items, selectList);
				for (auto& item : resolved->items)
					set.dimensions.addUniq(addDimension(effectiveGroupingItem(item)));
				return;
			}

			for (auto item = items->items.begin(); item != items->items.end(); ++item)
				set.dimensions.addUniq(addDimension(
					resolveRawGroupingItem(*item, selectList, resolvePositions)));
		}

		void addResultSet(const GroupingSpec::Set& set)
		{
			if (spec->distinct)
			{
				for (const auto& existingSet : spec->sets)
				{
					if (groupingSetMatches(existingSet, set))
						return;
				}
			}

			if (spec->sets.getCount() >= MAX_GROUPING_SETS)
				tooManyGroupingSets();

			const auto pos = spec->sets.add(set);
			spec->sets[pos].ordinal = pos;
		}

		void expandClause(GroupingClause* clause, ObjectsArray<GroupingSpec::Set>& output)
		{
			GroupingSpec::Set empty(pool);
			addScratchGroupingSet(output, empty);

			for (auto& element : clause->elements)
			{
				ObjectsArray<GroupingSpec::Set> elementSets(pool);
				expandElement(element, elementSets);

				ObjectsArray<GroupingSpec::Set> combined(pool);

				for (const auto& currentSet : output)
				{
					for (const auto& elementSet : elementSets)
					{
						GroupingSpec::Set merged(pool, currentSet);
						mergeGroupingSet(merged, elementSet);
						addScratchGroupingSet(combined, merged);
					}
				}

				output.clear();

				for (const auto& set : combined)
					addScratchGroupingSet(output, set);
			}
		}

		void expandElement(GroupingClause::Element& element,
			ObjectsArray<GroupingSpec::Set>& output)
		{
			switch (element.type)
			{
				case GroupingClause::Element::Type::SIMPLE:
				{
					GroupingSpec::Set set(pool);
					addItems(set, element.items);
					addScratchGroupingSet(output, set);
					break;
				}

				case GroupingClause::Element::Type::EMPTY:
				{
					GroupingSpec::Set set(pool);
					addScratchGroupingSet(output, set);
					break;
				}

				case GroupingClause::Element::Type::ROLLUP:
					expandRollup(element.groupingSets, output);
					break;

				case GroupingClause::Element::Type::CUBE:
					expandCube(element.groupingSets, output);
					break;

				case GroupingClause::Element::Type::GROUPING_SETS:
					expandGroupingSets(element.groupingSets, output);
					break;
			}
		}

		void expandGroupingSets(GroupingClause* clause, ObjectsArray<GroupingSpec::Set>& output)
		{
			fb_assert(clause);

			for (auto& element : clause->elements)
			{
				ObjectsArray<GroupingSpec::Set> elementSets(pool);
				expandElement(element, elementSets);

				for (const auto& set : elementSets)
					addScratchGroupingSet(output, set);
			}
		}

		void expandUnitList(GroupingClause* clause, ObjectsArray<GroupingSpec::Set>& units)
		{
			fb_assert(clause);

			for (auto& element : clause->elements)
			{
				ObjectsArray<GroupingSpec::Set> elementSets(pool);
				expandElement(element, elementSets);

				for (const auto& set : elementSets)
					addScratchGroupingSet(units, set);
			}
		}

		void expandRollup(GroupingClause* clause, ObjectsArray<GroupingSpec::Set>& output)
		{
			ObjectsArray<GroupingSpec::Set> units(pool);
			expandUnitList(clause, units);

			for (FB_SIZE_T count = units.getCount();; --count)
			{
				GroupingSpec::Set set(pool);

				for (FB_SIZE_T i = 0; i < count; ++i)
					mergeGroupingSet(set, units[i]);

				addScratchGroupingSet(output, set);

				if (count == 0)
					break;
			}
		}

		void expandCube(GroupingClause* clause, ObjectsArray<GroupingSpec::Set>& output)
		{
			ObjectsArray<GroupingSpec::Set> units(pool);
			expandUnitList(clause, units);

			GroupingSpec::Set empty(pool);
			expandCube(units, 0, empty, output);
		}

		void expandCube(const ObjectsArray<GroupingSpec::Set>& units, FB_SIZE_T index,
			const GroupingSpec::Set& current, ObjectsArray<GroupingSpec::Set>& output)
		{
			if (index == units.getCount())
			{
				addScratchGroupingSet(output, current);
				return;
			}

			GroupingSpec::Set withUnit(pool, current);
			mergeGroupingSet(withUnit, units[index]);
			expandCube(units, index + 1, withUnit, output);
			expandCube(units, index + 1, current, output);
		}

	private:
		DsqlCompilerScratch* dsqlScratch;
		MemoryPool& pool;
		ValueListNode* selectList;
		Mode mode;
		bool resolvePositions;
		GroupingSpec* spec = nullptr;
	};

	void postGroupingValidationError(const string& message)
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_command_err) <<
				  Arg::Gds(isc_random) << Arg::Str(message));
	}

	void copyDescToField(dsql_fld* field, const dsc& desc)
	{
		field->dtype = desc.dsc_dtype;
		field->scale = desc.dsc_scale;
		field->subType = desc.dsc_sub_type;
		field->length = desc.dsc_length;
		field->flags = FLD_nullable;

		if (desc.isText() || desc.isBlob())
		{
			field->textType = desc.getTextType();
			field->charSetId = desc.getCharSet();
			field->collationId = desc.getCollation();
		}
	}

	ValueExprNode* makeTypedNull(const dsc& desc)
	{
		thread_db* tdbb = JRD_get_thread_data();
		MemoryPool& pool = *tdbb->getDefaultPool();

		CastNode* castNode = FB_NEW_POOL(pool) CastNode(pool);
		castNode->source = NullNode::instance();
		castNode->dsqlField = FB_NEW_POOL(pool) dsql_fld(pool);
		copyDescToField(castNode->dsqlField, desc);

		dsc nullDesc = desc;
		nullDesc.setNull();
		castNode->castDesc = nullDesc;
		castNode->setDsqlDesc(nullDesc);

		return castNode;
	}

	// Different spellings (e.g. a position and a qualified field) may resolve
	// to the same key. Any occurrence in the current set takes precedence.
	enum class GroupingKeyMatch { NONE, PRESENT, OMITTED };

	GroupingKeyMatch matchGroupingKey(DsqlCompilerScratch* dsqlScratch, const ExprNode* node)
	{
		const auto& keys = dsqlScratch->activeGroupingKeys->items;
		GroupingKeyMatch match = GroupingKeyMatch::NONE;

		for (unsigned i = 0; i < keys.getCount(); ++i)
		{
			if (PASS1_node_match(dsqlScratch, node, keys[i], true))
			{
				if (dsqlScratch->activeGroupingSet->exist(i))
					return GroupingKeyMatch::PRESENT;

				match = GroupingKeyMatch::OMITTED;
			}
		}

		return match;
	}

	ValueListNode* copyGroupingSelectList(MemoryPool& pool, ValueListNode* selectList)
	{
		if (!selectList)
			return nullptr;

		ValueListNode* copy = FB_NEW_POOL(pool) ValueListNode(pool, 0u);

		for (auto item = selectList->items.begin(); item != selectList->items.end(); ++item)
			copy->add(*item);

		return copy;
	}

	AggregateSourceNode* findGroupingAggregate(RseNode* rse)
	{
		if (!rse || !rse->dsqlStreams)
			return nullptr;

		for (auto stream = rse->dsqlStreams->items.begin(); stream != rse->dsqlStreams->items.end();
			 ++stream)
		{
			if (auto aggregate = nodeAs<AggregateSourceNode>(*stream))
			{
				if (!aggregate->dsqlWindow)
					return aggregate;

				if (auto nested = findGroupingAggregate(aggregate->dsqlRse.getObject()))
					return nested;
			}
			else if (auto nestedRse = nodeAs<RseNode>(*stream))
			{
				if (auto nested = findGroupingAggregate(nestedRse))
					return nested;
			}
		}

		return nullptr;
	}

	bool groupingContextsMatch(const dsql_ctx* left, const dsql_ctx* right)
	{
		if (left == right)
			return true;

		if (!left || !right || left->ctx_scope_level != right->ctx_scope_level)
			return false;

		if (left->ctx_relation != right->ctx_relation ||
			left->ctx_procedure != right->ctx_procedure ||
			left->ctx_table_value_fun != right->ctx_table_value_fun)
		{
			return false;
		}

		if (left->ctx_alias.hasData() || right->ctx_alias.hasData())
			return PASS1_compare_alias(left->ctx_alias, right->ctx_alias);

		return left->ctx_internal_alias == right->ctx_internal_alias;
	}

	bool resolvedGroupFieldsMatch(DsqlCompilerScratch* dsqlScratch,
		const FieldNode* left, const FieldNode* right)
	{
		if (!left || !right || !left->dsqlField || !right->dsqlField ||
			left->dsqlField != right->dsqlField ||
			!groupingContextsMatch(left->dsqlContext, right->dsqlContext))
		{
			return false;
		}

		if (left->dsqlIndices || right->dsqlIndices)
		{
			return left->dsqlIndices && right->dsqlIndices &&
				(PASS1_node_match(dsqlScratch, left->dsqlIndices, right->dsqlIndices, true) ||
				 PASS1_node_match(dsqlScratch, right->dsqlIndices, left->dsqlIndices, true));
		}

		return true;
	}

	void collectGroupingMatchNodes(ExprNode* node,
		HalfStaticArray<FieldNode*, 8>& fields, HalfStaticArray<DsqlMapNode*, 4>& maps)
	{
		if (!node)
			return;

		if (auto fieldNode = nodeAs<FieldNode>(node))
			fields.add(fieldNode);
		else if (auto mapNode = nodeAs<DsqlMapNode>(node))
		{
			maps.add(mapNode);
			collectGroupingMatchNodes(mapNode->map->map_node, fields, maps);
		}

		NodeRefsHolder holder;
		node->getChildren(holder, true);

		for (auto child : holder.refs)
			collectGroupingMatchNodes(*child, fields, maps);
	}

	bool findGroupingFieldMatchContext(const dsql_ctx* context,
		const HalfStaticArray<FieldNode*, 8>& fields, dsql_ctx*& target)
	{
		target = nullptr;

		if (!context)
			return false;

		for (auto field = fields.begin(); field != fields.end(); ++field)
		{
			if (!(*field)->dsqlContext)
				continue;

			if (!groupingContextsMatch((*field)->dsqlContext, context))
				continue;

			if (!target)
				target = (*field)->dsqlContext;
			else if (target != (*field)->dsqlContext)
				return false;
		}

		return target != nullptr;
	}

	bool findGroupingMapMatchContext(const dsql_ctx* context,
		const HalfStaticArray<DsqlMapNode*, 4>& maps, dsql_ctx*& target)
	{
		target = nullptr;

		if (!context)
			return false;

		for (auto map = maps.begin(); map != maps.end(); ++map)
		{
			if (!(*map)->context)
				continue;

			if (!groupingContextsMatch((*map)->context, context))
				continue;

			if (!target)
				target = (*map)->context;
			else if (target != (*map)->context)
				return false;
		}

		return target != nullptr;
	}

	struct GroupingFieldReferenceRestore
	{
		ExprNode** ref = nullptr;
		ExprNode* node = nullptr;
	};

	struct GroupingMapContextRestore
	{
		DsqlMapNode* node = nullptr;
		dsql_ctx* context = nullptr;
	};

	// Compare DISTINCT grouping sets in the same context, then restore the original references.
	class GroupingContextMatcher
	{
	public:
		GroupingContextMatcher(MemoryPool& aPool, ValueExprNode* left, ValueExprNode* right)
			: pool(aPool),
			  rightRoot(right)
		{
			collectGroupingMatchNodes(left, leftFields, leftMaps);

			HalfStaticArray<FieldNode*, 8> rightFields;
			collectGroupingMatchNodes(rightRoot, rightFields, rightMaps);

			ExprNode** rightRootRef = reinterpret_cast<ExprNode**>(rightRoot.getAddress());
			remapFieldReferences(rightRootRef);
			remapMapContexts();
		}

		~GroupingContextMatcher()
		{
			for (auto restore = fieldRestores.begin(); restore != fieldRestores.end(); ++restore)
				*restore->ref = restore->node;

			for (auto restore = mapRestores.begin(); restore != mapRestores.end(); ++restore)
				restore->node->context = restore->context;
		}

		ValueExprNode* getRightNode()
		{
			return rightRoot;
		}

	private:
		FieldNode* makeFieldNode(const FieldNode* source, dsql_ctx* context)
		{
			FieldNode* node = FB_NEW_POOL(pool) FieldNode(pool, context, source->dsqlField,
				const_cast<ValueListNode*>(source->dsqlIndices.getObject()));

			node->dsqlQualifier = source->dsqlQualifier;
			node->dsqlName = source->dsqlName;
			node->setDsqlDesc(source->getDsqlDesc());
			node->format = source->format;
			node->cursorNumber = source->cursorNumber;
			node->dsqlCursorField = source->dsqlCursorField;

			return node;
		}

		void remapFieldReference(ExprNode** ref, FieldNode* field)
		{
			dsql_ctx* target = nullptr;

			if (!findGroupingFieldMatchContext(field->dsqlContext, leftFields, target) ||
				field->dsqlContext == target)
			{
				return;
			}

			GroupingFieldReferenceRestore restore;
			restore.ref = ref;
			restore.node = *ref;
			fieldRestores.add(restore);

			*ref = makeFieldNode(field, target);
		}

		void remapFieldReferences(ExprNode** ref)
		{
			if (!ref || !*ref)
				return;

			if (auto field = nodeAs<FieldNode>(*ref))
			{
				remapFieldReference(ref, field);
				return;
			}

			if (auto map = nodeAs<DsqlMapNode>(*ref))
			{
				ExprNode** mapRef = reinterpret_cast<ExprNode**>(map->map->map_node.getAddress());
				remapFieldReferences(mapRef);
			}

			NodeRefsHolder holder;
			(*ref)->getChildren(holder, true);

			for (auto child : holder.refs)
			{
				remapFieldReferences(child);
			}
		}

		void remapMapContexts()
		{
			for (auto map = rightMaps.begin(); map != rightMaps.end(); ++map)
			{
				dsql_ctx* target = nullptr;

				if (!findGroupingMapMatchContext((*map)->context, leftMaps, target) ||
					(*map)->context == target)
				{
					continue;
				}

				GroupingMapContextRestore restore;
				restore.node = *map;
				restore.context = (*map)->context;
				mapRestores.add(restore);

				(*map)->context = target;
			}
		}

	private:
		MemoryPool& pool;
		NestConst<ValueExprNode> rightRoot;
		HalfStaticArray<FieldNode*, 8> leftFields;
		HalfStaticArray<DsqlMapNode*, 4> leftMaps;
		HalfStaticArray<DsqlMapNode*, 4> rightMaps;
		HalfStaticArray<GroupingFieldReferenceRestore, 8> fieldRestores;
		HalfStaticArray<GroupingMapContextRestore, 4> mapRestores;
	};

	bool groupItemsMatch(DsqlCompilerScratch* dsqlScratch, const ValueExprNode* left,
		const ValueExprNode* right)
	{
		ValueExprNode* leftNode = const_cast<ValueExprNode*>(left);
		ValueExprNode* rightNode = const_cast<ValueExprNode*>(right);

		if (PASS1_node_match(dsqlScratch, left, right, true) ||
			PASS1_node_match(dsqlScratch, right, left, true) ||
			resolvedGroupFieldsMatch(dsqlScratch, nodeAs<FieldNode>(left),
				nodeAs<FieldNode>(right)))
		{
			return true;
		}

		GroupingContextMatcher matcher(dsqlScratch->getPool(), leftNode, rightNode);
		ValueExprNode* remappedRightNode = matcher.getRightNode();

		return PASS1_node_match(dsqlScratch, left, remappedRightNode, true) ||
			PASS1_node_match(dsqlScratch, remappedRightNode, left, true);
	}

	bool groupListContains(DsqlCompilerScratch* dsqlScratch, const ValueListNode* group,
		const ValueExprNode* expr)
	{
		if (!group)
			return false;

		for (auto item = group->items.begin(); item != group->items.end(); ++item)
		{
			if (groupItemsMatch(dsqlScratch, *item, expr))
				return true;
		}

		return false;
	}

	FB_SIZE_T groupListUniqueCount(DsqlCompilerScratch* dsqlScratch,
		const ValueListNode* group)
	{
		if (!group)
			return 0;

		FB_SIZE_T count = 0;

		for (auto item = group->items.begin(); item != group->items.end(); ++item)
		{
			bool duplicate = false;

			for (auto previous = group->items.begin(); previous != item; ++previous)
			{
				if (groupItemsMatch(dsqlScratch, *previous, *item))
				{
					duplicate = true;
					break;
				}
			}

			if (!duplicate)
				++count;
		}

		return count;
	}

	bool groupListsMatch(DsqlCompilerScratch* dsqlScratch, const ValueListNode* left,
		const ValueListNode* right)
	{
		if (groupListUniqueCount(dsqlScratch, left) !=
			groupListUniqueCount(dsqlScratch, right))
		{
			return false;
		}

		if (!left)
			return true;

		for (auto item = left->items.begin(); item != left->items.end(); ++item)
		{
			bool duplicate = false;

			for (auto previous = left->items.begin(); previous != item; ++previous)
			{
				if (groupItemsMatch(dsqlScratch, *previous, *item))
				{
					duplicate = true;
					break;
				}
			}

			if (!duplicate && !groupListContains(dsqlScratch, right, *item))
				return false;
		}

		return true;
	}

	bool groupingBranchesMatch(DsqlCompilerScratch* dsqlScratch, RseNode* left,
		RseNode* right)
	{
		AggregateSourceNode* leftAggregate = findGroupingAggregate(left);
		AggregateSourceNode* rightAggregate = findGroupingAggregate(right);

		return leftAggregate && rightAggregate &&
			groupListsMatch(dsqlScratch, leftAggregate->dsqlGroup,
				rightAggregate->dsqlGroup);
	}

	ValueExprNode* unmapGroupingOrderItem(ValueExprNode* node)
	{
		while (auto mapNode = nodeAs<DsqlMapNode>(node))
			node = mapNode->map->map_node;

		return node;
	}

	bool rawSelectItemMatches(DsqlCompilerScratch* dsqlScratch, ValueExprNode* orderValue,
		ValueExprNode* selectItem)
	{
		selectItem = unmapGroupingOrderItem(selectItem);

		if (PASS1_node_match(dsqlScratch, orderValue, selectItem, true) ||
			PASS1_node_match(dsqlScratch, selectItem, orderValue, true))
		{
			return true;
		}

		if (auto aliasNode = nodeAs<DsqlAliasNode>(selectItem))
		{
			if (aliasNode->dsqlGroupingExpression &&
				(PASS1_node_match(dsqlScratch, orderValue, aliasNode->dsqlGroupingExpression, true) ||
				 PASS1_node_match(dsqlScratch, aliasNode->dsqlGroupingExpression, orderValue, true)))
			{
				return true;
			}

			return PASS1_node_match(dsqlScratch, orderValue, aliasNode->value, true) ||
				PASS1_node_match(dsqlScratch, aliasNode->value, orderValue, true);
		}

		return false;
	}

	bool nodeContainsGrouping(ExprNode* node)
	{
		if (!node)
			return false;

		if (nodeIs<GroupingNode>(node))
			return true;

		if (nodeIs<SubQueryNode>(node))
			return false;

		NodeRefsHolder holder;
		node->getChildren(holder, true);

		for (auto child : holder.refs)
		{
			if (nodeContainsGrouping(*child))
				return true;
		}

		return false;
	}

	ValueExprNode* makeHiddenOrderSelectItem(MemoryPool& pool, ValueExprNode* orderValue)
	{
		if (!nodeContainsGrouping(orderValue))
			return orderValue;

		DsqlAliasNode* aliasNode = FB_NEW_POOL(pool) DsqlAliasNode(pool, MetaName(), orderValue);
		aliasNode->dsqlGroupingExpression = orderValue;
		return aliasNode;
	}

	bool groupingExpressionMatches(DsqlCompilerScratch* dsqlScratch, ValueExprNode* left,
		ValueExprNode* right)
	{
		return PASS1_node_match(dsqlScratch, left, right, true) ||
			PASS1_node_match(dsqlScratch, right, left, true);
	}

	bool findGroupingDependencyPosition(DsqlCompilerScratch* dsqlScratch,
		ValueExprNode* value, ValueListNode* selectList, SLONG& position)
	{
		if (!nodeContainsGrouping(value) || !selectList)
			return false;

		for (FB_SIZE_T i = selectList->items.getCount(); i > 0; --i)
		{
			ValueExprNode* selectItem = unmapGroupingOrderItem(selectList->items[i - 1]);

			if (auto aliasNode = nodeAs<DsqlAliasNode>(selectItem))
			{
				if (aliasNode->dsqlGroupingExpression &&
					groupingExpressionMatches(dsqlScratch, value,
						aliasNode->dsqlGroupingExpression))
				{
					position = static_cast<SLONG>(i);
					return true;
				}
			}
		}

		return false;
	}

	void appendGroupingOrderSelectItems(DsqlCompilerScratch* dsqlScratch, MemoryPool& pool,
		ValueListNode* selectList, ValueListNode* order)
	{
		if (!order)
			return;

		for (FB_SIZE_T i = 0; i < order->items.getCount(); ++i)
		{
			const auto orderNode = nodeAs<OrderNode>(order->items[i]);
			fb_assert(orderNode);

			ValueExprNode* orderValue = orderNode->value;
			const auto collateNode = nodeAs<CollateNode>(orderValue);

			if (collateNode)
				orderValue = collateNode->arg;

			if (auto literal = nodeAs<LiteralNode>(orderValue))
			{
				if (literal->litDesc.dsc_dtype == dtype_long)
					continue;
			}

			SLONG position = 0;

			if (!GroupingSets::findOrderPosition(dsqlScratch, orderValue, selectList,
					selectList->items.getCount(), position))
			{
				selectList->add(makeHiddenOrderSelectItem(pool, orderValue));
			}
		}
	}

	ValueListNode* makeGroupingUnionOrder(DsqlCompilerScratch* dsqlScratch, MemoryPool& pool,
		ValueListNode* order, ValueListNode* selectList, FB_SIZE_T visibleSelectItems,
		bool selectListExpands)
	{
		if (!order)
			return nullptr;

		if (selectListExpands)
			return order;

		fb_assert(selectList);

		ValueListNode* unionOrder = FB_NEW_POOL(pool) ValueListNode(pool, order->items.getCount());

		for (FB_SIZE_T i = 0; i < order->items.getCount(); ++i)
		{
			const auto orderNode = nodeAs<OrderNode>(order->items[i]);
			fb_assert(orderNode);

			ValueExprNode* orderValue = orderNode->value;
			const auto collateNode = nodeAs<CollateNode>(orderValue);

			if (collateNode)
				orderValue = collateNode->arg;

			SLONG position = 0;

			if (auto literal = nodeAs<LiteralNode>(orderValue))
			{
				if (literal->litDesc.dsc_dtype == dtype_long)
					position = literal->getSlong();
			}

			if (position != 0)
			{
				if (position < 1 || position > (SLONG) visibleSelectItems)
				{
					ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
							  Arg::Gds(isc_dsql_command_err) <<
							  Arg::Gds(isc_order_by_err));
				}
			}
			else if (!GroupingSets::findOrderPosition(dsqlScratch, orderValue, selectList,
				visibleSelectItems, position))
			{
				position = static_cast<SLONG>(selectList->items.getCount() + 1);
				selectList->add(orderValue);
			}

			ValueExprNode* unionOrderValue = MAKE_const_slong(position);

			if (collateNode)
				unionOrderValue = FB_NEW_POOL(pool) CollateNode(pool, unionOrderValue, collateNode->collation);

			OrderNode* unionOrderNode = FB_NEW_POOL(pool) OrderNode(pool, unionOrderValue);
			unionOrderNode->descending = orderNode->descending;
			unionOrderNode->nullsPlacement = orderNode->nullsPlacement;

			unionOrder->items[i] = unionOrderNode;
		}

		return unionOrder;
	}

	bool containsWindowFunction(DsqlCompilerScratch* dsqlScratch, ExprNode* node)
	{
		if (!node)
			return false;

		if (nodeIs<OverNode>(node))
			return true;

		if (nodeIs<SubQueryNode>(node))
			return false;

		NodeRefsHolder holder(dsqlScratch->getPool());
		node->getChildren(holder, true);

		for (auto child : holder.refs)
		{
			if (containsWindowFunction(dsqlScratch, *child))
				return true;
		}

		return false;
	}

	bool containsWindowFunction(DsqlCompilerScratch* dsqlScratch, ValueListNode* list)
	{
		if (!list)
			return false;

		for (auto item = list->items.begin(); item != list->items.end(); ++item)
		{
			if (containsWindowFunction(dsqlScratch, *item))
				return true;
		}

		return false;
	}

	ValueExprNode* asValueExpr(ExprNode* node)
	{
		return node && node->getKind() == DmlNode::KIND_VALUE ?
			static_cast<ValueExprNode*>(node) : nullptr;
	}

	ValueExprNode* makeGroupingWindowPlaceholder(MemoryPool& pool, ValueExprNode* node)
	{
		ValueExprNode* value = NullNode::instance();

		if (auto aliasNode = nodeAs<DsqlAliasNode>(node))
			return FB_NEW_POOL(pool) DsqlAliasNode(pool, aliasNode->name, value);

		return value;
	}

	ValueListNode* makeGroupingWindowSelectList(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList)
	{
		ValueListNode* copy = FB_NEW_POOL(pool) ValueListNode(pool, 0u);

		if (!selectList)
			return copy;

		for (auto item = selectList->items.begin(); item != selectList->items.end(); ++item)
		{
			if (containsWindowFunction(dsqlScratch, *item))
				copy->add(makeGroupingWindowPlaceholder(pool, *item));
			else
				copy->add(*item);
		}

		return copy;
	}

	void appendGroupingWindowDependency(DsqlCompilerScratch* dsqlScratch, MemoryPool& pool,
		ValueListNode* selectList, ValueExprNode* node)
	{
		if (!selectList || !node || nodeIs<OverNode>(node))
			return;

		SLONG position = 0;

		if (nodeContainsGrouping(node))
		{
			if (!findGroupingDependencyPosition(dsqlScratch, node, selectList, position))
				selectList->add(makeHiddenOrderSelectItem(pool, node));

			return;
		}

		if (!GroupingSets::findOrderPosition(dsqlScratch, node, selectList,
				selectList->items.getCount(), position))
		{
			selectList->add(makeHiddenOrderSelectItem(pool, node));
		}
	}

	void appendGroupingWindowDependencies(DsqlCompilerScratch*, MemoryPool&,
		ValueListNode*, ExprNode*);

	void appendGroupingWindowOrderDependencies(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList, ValueListNode* order)
	{
		if (!order)
			return;

		for (auto item = order->items.begin(); item != order->items.end(); ++item)
		{
			ValueExprNode* value = *item;

			if (const auto orderNode = nodeAs<OrderNode>(value))
				value = orderNode->value;

			if (nodeIs<LiteralNode>(value))
				continue;

			if (containsWindowFunction(dsqlScratch, value))
				appendGroupingWindowDependencies(dsqlScratch, pool, selectList, value);
			else
				appendGroupingWindowDependency(dsqlScratch, pool, selectList, value);
		}
	}

	void appendGroupingWindowClauseDependencies(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList, WindowClause* window)
	{
		if (!window)
			return;

		if (window->partition)
		{
			for (auto item = window->partition->items.begin(); item != window->partition->items.end(); ++item)
				appendGroupingWindowDependency(dsqlScratch, pool, selectList, *item);
		}

		appendGroupingWindowOrderDependencies(dsqlScratch, pool, selectList, window->order);

		if (window->extent)
		{
			NodeRefsHolder holder(dsqlScratch->getPool());
			window->extent->getChildren(holder, true);

			for (auto child : holder.refs)
			{
				if (auto value = asValueExpr(*child))
					appendGroupingWindowDependency(dsqlScratch, pool, selectList, value);
			}
		}
	}

	void appendGroupingWindowDependencies(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList, ExprNode* node)
	{
		if (!node || nodeIs<SubQueryNode>(node))
			return;

		if (auto overNode = nodeAs<OverNode>(node))
		{
			if (overNode->aggExpr)
			{
				NodeRefsHolder holder(dsqlScratch->getPool());
				overNode->aggExpr->getChildren(holder, true);

				for (auto child : holder.refs)
				{
					if (auto value = asValueExpr(*child))
						appendGroupingWindowDependency(dsqlScratch, pool, selectList, value);
				}
			}

			appendGroupingWindowClauseDependencies(dsqlScratch, pool, selectList,
				overNode->window);
			return;
		}

		NodeRefsHolder holder(dsqlScratch->getPool());
		node->getChildren(holder, true);

		for (auto child : holder.refs)
		{
			if (auto value = asValueExpr(*child))
			{
				if (!containsWindowFunction(dsqlScratch, value))
				{
					appendGroupingWindowDependency(dsqlScratch, pool, selectList, value);
					continue;
				}
			}

			appendGroupingWindowDependencies(dsqlScratch, pool, selectList, *child);
		}
	}

	void appendGroupingWindowDependencies(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList, ValueListNode* list)
	{
		if (!list)
			return;

		for (auto item = list->items.begin(); item != list->items.end(); ++item)
		{
			// Non-window items are already projected in full by each grouping branch.
			if (containsWindowFunction(dsqlScratch, *item))
				appendGroupingWindowDependencies(dsqlScratch, pool, selectList, *item);
		}
	}

	void appendGroupingWindowDependencies(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, ValueListNode* selectList, NamedWindowsClause* namedWindows)
	{
		if (!namedWindows)
			return;

		for (NamedWindowsClause::iterator i = namedWindows->begin(); i != namedWindows->end(); ++i)
			appendGroupingWindowClauseDependencies(dsqlScratch, pool, selectList, i->second);
	}

	bool isGroupingWindowAlias(DsqlCompilerScratch* dsqlScratch, ValueExprNode* node,
		ValueListNode* selectList)
	{
		const auto fieldNode = nodeAs<FieldNode>(node);

		if (!fieldNode || !fieldNode->dsqlName.hasData() ||
			fieldNode->dsqlQualifier.object.hasData() || !selectList)
		{
			return false;
		}

		for (auto item = selectList->items.begin(); item != selectList->items.end(); ++item)
		{
			if (auto aliasNode = nodeAs<DsqlAliasNode>(*item))
			{
				if (aliasNode->name == fieldNode->dsqlName &&
					containsWindowFunction(dsqlScratch, aliasNode->value))
				{
					return true;
				}
			}
		}

		return false;
	}

	struct GroupingWindowExpressionRestore
	{
		ExprNode** ref = nullptr;
		ExprNode* node = nullptr;
	};

	// Window expressions run above the UNION and refer to the columns projected by its branches.
	class GroupingWindowExpressionRemapper
	{
	public:
		GroupingWindowExpressionRemapper(DsqlCompilerScratch* aDsqlScratch, ValueListNode* aSourceList,
				ValueListNode* aTargetList, ValueListNode* aOuterSelectList,
				const Array<FB_SIZE_T>& aOffsets)
			: dsqlScratch(aDsqlScratch),
			  sourceList(aSourceList),
			  targetList(aTargetList),
			  outerSelectList(aOuterSelectList),
			  offsets(aOffsets)
		{
		}

		~GroupingWindowExpressionRemapper()
		{
			for (auto restore = restores.begin(); restore != restores.end(); ++restore)
				*restore->ref = restore->node;
		}

		ValueListNode* remapSelectList(MemoryPool& pool)
		{
			if (!outerSelectList)
				return GroupingSets::trimSelectList(pool, targetList, offsets[0]);

			// An asterisk can span multiple UNION columns. Keep their order even
			// when there are other expressions between two asterisks.
			auto expanded = offsets.isEmpty() ? nullptr : FB_NEW_POOL(pool) ValueListNode(pool, 0u);

			for (FB_SIZE_T i = 0; i < outerSelectList->items.getCount(); ++i)
			{
				auto& item = outerSelectList->items[i];
				const auto field = nodeAs<FieldNode>(item);

				if (field && field->dsqlName.isEmpty())
				{
					for (FB_SIZE_T j = offsets[i]; j < offsets[i + 1]; ++j)
						expanded->add(targetList->items[j]);
				}
				else
				{
					remapRef(reinterpret_cast<ExprNode**>(item.getAddress()));
					if (expanded)
						expanded->add(item);
				}
			}

			return expanded ? expanded : outerSelectList;
		}

		void remapOrderList(ValueListNode* list)
		{
			if (!list)
				return;

			for (auto& item : list->items)
			{
				auto order = nodeAs<OrderNode>(item);
				fb_assert(order);

				// Leave ordinal positions for PASS1_sort to resolve after expansion.
				if (!nodeIs<LiteralNode>(order->value))
					remapRef(reinterpret_cast<ExprNode**>(order->value.getAddress()));
			}
		}

		void remapNamedWindows(NamedWindowsClause* namedWindows)
		{
			if (!namedWindows)
				return;

			for (NamedWindowsClause::iterator i = namedWindows->begin(); i != namedWindows->end(); ++i)
				remapChildren(i->second);
		}

	private:
		void remapChildren(ExprNode* node)
		{
			if (!node)
				return;

			NodeRefsHolder holder(dsqlScratch->getPool());
			node->getChildren(holder, true);

			for (auto child : holder.refs)
				remapRef(child);
		}

		void remapRef(ExprNode** ref)
		{
			if (!ref || !*ref)
				return;

			if (auto aliasNode = nodeAs<DsqlAliasNode>(*ref))
			{
				remapRef(reinterpret_cast<ExprNode**>(aliasNode->value.getAddress()));
				return;
			}

			if (auto over = nodeAs<OverNode>(*ref))
			{
				// The aggregate itself belongs to OVER even if an identical
				// aggregate appears in the grouping branch (e.g. COUNT(*)).
				remapChildren(over->aggExpr);
				remapChildren(over->window);
				return;
			}

			if (auto value = asValueExpr(*ref))
			{
				SLONG position = 0;
				if (!isGroupingWindowAlias(dsqlScratch, value, outerSelectList) &&
					(findGroupingDependencyPosition(dsqlScratch, value, sourceList, position) ||
					 GroupingSets::findOrderPosition(dsqlScratch, value, sourceList,
						 sourceList->items.getCount(), position)))
				{
					const auto index = offsets.isEmpty() ? position - 1 : offsets[position - 1];
					fb_assert(index < targetList->items.getCount());
					restores.add({ref, *ref});
					*ref = targetList->items[index];
					return;
				}
			}

			// Subqueries are evaluated in the grouping branch, as a single value.
			if (!nodeIs<SubQueryNode>(*ref))
				remapChildren(*ref);
		}

	private:
		DsqlCompilerScratch* dsqlScratch;
		ValueListNode* sourceList;
		ValueListNode* targetList;
		ValueListNode* outerSelectList;
		const Array<FB_SIZE_T>& offsets;
		HalfStaticArray<GroupingWindowExpressionRestore, 16> restores;
	};

	void processGroupingWindowNamedWindows(DsqlCompilerScratch* dsqlScratch,
		NamedWindowsClause* namedWindows)
	{
		if (!namedWindows)
			return;

		for (NamedWindowsClause::iterator i = namedWindows->begin(); i != namedWindows->end(); ++i)
		{
			if (dsqlScratch->context->object()->ctx_named_windows.exist(i->first))
			{
				ERRD_post(
					Arg::Gds(isc_sqlerr) << Arg::Num(-204) <<
					Arg::Gds(isc_dsql_window_duplicate) << i->first);
			}

			i->second->dsqlPass(dsqlScratch);
			dsqlScratch->context->object()->ctx_named_windows.put(i->first, i->second);
		}
	}

	RseNode* applyGroupingWindow(DsqlCompilerScratch* dsqlScratch, RseNode* unionRse,
		ValueListNode* selectList, ValueListNode* order, RowsClause* rows, bool updateLock,
		bool skipLocked, USHORT flags)
	{
		thread_db* tdbb = JRD_get_thread_data();
		MemoryPool& pool = *tdbb->getDefaultPool();

		RseNode* rse = FB_NEW_POOL(pool) RseNode(pool);
		rse->dsqlStreams = FB_NEW_POOL(pool) RecSourceListNode(pool, 1);
		rse->dsqlStreams->items[0] = unionRse;

		++dsqlScratch->inSelectList;
		rse->dsqlSelectList = PASS1_sel_list(dsqlScratch, selectList);
		--dsqlScratch->inSelectList;

		if (order)
		{
			++dsqlScratch->inOrderByClause;
			rse->dsqlOrder = PASS1_sort(dsqlScratch, order, selectList);
			--dsqlScratch->inOrderByClause;
		}

		if (rows)
			PASS1_limit(dsqlScratch, rows->length, rows->skip, rse);

		if (updateLock)
			rse->flags |= RseNode::FLAG_WRITELOCK;

		if (skipLocked)
			rse->flags |= RseNode::FLAG_SKIP_LOCKED;

		dsql_ctx* parent_context = FB_NEW_POOL(*tdbb->getDefaultPool()) dsql_ctx(*tdbb->getDefaultPool());
		parent_context->ctx_scope_level = dsqlScratch->scopeLevel;

		if (dsqlScratch->inOuterJoin)
			parent_context->ctx_flags |= CTX_outer_join;
		parent_context->ctx_in_outer_join = dsqlScratch->inOuterJoin;

		AggregateSourceNode* window = FB_NEW_POOL(pool) AggregateSourceNode(pool);
		window->dsqlContext = parent_context;
		window->dsqlRse = rse;
		window->dsqlWindow = true;

		RseNode* parentRse = FB_NEW_POOL(pool) RseNode(pool);
		parentRse->dsqlStreams = FB_NEW_POOL(pool) RecSourceListNode(pool, 1);
		parentRse->dsqlStreams->items[0] = window;

		if (rse->hasWriteLock())
		{
			parentRse->flags |= RseNode::FLAG_WRITELOCK;
			rse->flags &= ~RseNode::FLAG_WRITELOCK;
		}

		if (rse->hasSkipLocked())
		{
			parentRse->flags |= RseNode::FLAG_SKIP_LOCKED;
			rse->flags &= ~RseNode::FLAG_SKIP_LOCKED;
		}

		if (rse->dsqlFirst)
		{
			parentRse->dsqlFirst = rse->dsqlFirst;
			rse->dsqlFirst = nullptr;
		}

		if (rse->dsqlSkip)
		{
			parentRse->dsqlSkip = rse->dsqlSkip;
			rse->dsqlSkip = nullptr;
		}

		AutoSetRestore<bool> autoProcessingWindow(&dsqlScratch->processingWindow, true);

		dsqlScratch->context->push(parent_context);
		PASS1_remap_streams_to_parent_context(rse->dsqlStreams, parent_context);

		FieldRemapper remapper(dsqlScratch->getPool(), dsqlScratch, parent_context, true);

		ExprNode::doDsqlFieldRemapper(remapper, parentRse->dsqlSelectList, rse->dsqlSelectList);
		rse->dsqlSelectList = nullptr;

		if (order)
		{
			ExprNode::doDsqlFieldRemapper(remapper, parentRse->dsqlOrder, rse->dsqlOrder);
			rse->dsqlOrder = nullptr;
		}

		for (FB_SIZE_T i = 0, mapCount = parent_context->ctx_win_maps.getCount(); i < mapCount; ++i)
		{
			WindowMap* windowMap = parent_context->ctx_win_maps[i];

			if (windowMap->window && windowMap->window->partition)
			{
				windowMap->partitionRemapped = Node::doDsqlPass(dsqlScratch,
					windowMap->window->partition);

				FieldRemapper remapper2(dsqlScratch->getPool(), dsqlScratch, parent_context, true,
					windowMap->window);
				ExprNode::doDsqlFieldRemapper(remapper2, windowMap->partitionRemapped);
			}
		}

		parentRse->dsqlFlags = flags;

		return parentRse;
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
		if (!set.dimensions.exist(keyId))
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
	{
		UCHAR mask[(MAX_SORT_ITEMS + 7) / 8] = {};
		for (const auto key : set.dimensions)
			mask[key / 8] |= 1u << (key % 8);

		dsqlScratch->appendBytes(mask, width);
	}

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
	const auto keys = dsqlScratch->activeGroupingKeys;
	const auto spec = dsqlScratch->activeGroupingSpec;
	if (keys && !window && (spec || dsqlScratch->activeGroupingSet->getCount() < keys->items.getCount()) &&
		node->getKind() == DmlNode::KIND_VALUE && (spec || !nodeIs<SubQueryNode>(node)) &&
		!nodeIs<DsqlMapNode>(node) && !nodeIs<AggNode>(node) && !nodeIs<DsqlAliasNode>(node) &&
		(currentLevel == context->ctx_scope_level ||
			(currentLevel > context->ctx_scope_level &&
				FieldFinder::find(getPool(), context->ctx_scope_level, FIELD_MATCH_TYPE_EQUAL, node))))
	{
		if (spec)
		{
			if (auto grouping = nodeAs<GroupingNode>(node))
				return PASS1_post_map(dsqlScratch, grouping, context, nullptr);

			// Map the entire expression. Its inputs still belong to the child
			// RSE, even if a different grouping set omits one of them.
			const int keyId = spec->findKey(dsqlScratch, node);
			if (keyId < 0)
				return remapChildren(node);

			auto mapped = PASS1_post_map(dsqlScratch, keys->items[keyId], context, nullptr);
			mapped->setNullable = spec->canOmit(keyId);
			if (mapped->setNullable)
				++nullableGroupingKeys;

			return mapped;
		}

		const auto match = matchGroupingKey(dsqlScratch, node);
		if (match == GroupingKeyMatch::PRESENT)
		{
			// A present key such as UPPER(region) needs its whole argument
			// even when the bare region is omitted from this set.
			AutoSetRestore<ValueListNode*> disableGrouping(&dsqlScratch->activeGroupingKeys, nullptr);
			return node->dsqlFieldRemapper(*this);
		}

		if (match == GroupingKeyMatch::OMITTED)
		{
			++nullableGroupingKeys;
			dsc desc;
			DsqlDescMaker::fromNode(dsqlScratch, &desc, static_cast<ValueExprNode*>(node), true);
			auto nullValue = makeTypedNull(desc);

			// Keep the column name when the first UNION branch omits this key.
			if (const auto field = nodeAs<FieldNode>(node))
				return FB_NEW_POOL(getPool()) DsqlAliasNode(getPool(), field->dsqlField->fld_name, nullValue);

			if (const auto field = nodeAs<DerivedFieldNode>(node))
				return FB_NEW_POOL(getPool()) DsqlAliasNode(getPool(), field->name, nullValue);

			return nullValue;
		}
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


ValueExprNode* DsqlCompilerScratch::makeGroupingValue(GroupingNode* node)
{
	// Leave disallowed calls to GroupingNode::dsqlPass for clause-specific diagnostics.
	if (!activeGroupingKeys || scopeLevel != activeGroupingScopeLevel ||
		inWhereClause || inGroupByClause || inAggregateFunction)
	{
		return nullptr;
	}

	const char* functionName = node->getDsqlFunctionName();

	if (!node->args || node->args->items.isEmpty())
		postGroupingValidationError(string(functionName) + " requires at least one argument");

	const FB_SIZE_T count = node->args->items.getCount();
	if (count > MAX_GROUPING_ARGS)
		postGroupingValidationError(string(functionName) + " supports at most 63 arguments");

	// Resolve arguments once, with the same alias and position rules as GROUP BY.
	AutoSetRestore<USHORT> inGroupBy(&inGroupByClause, inGroupByClause + 1);
	const auto args = PASS1_group_by_list(this, node->args, activeGroupingSelectList);
	SINT64 value = 0;
	for (FB_SIZE_T i = 0; i < count; ++i)
	{
		if (activeGroupingSpec)
		{
			const int keyId = activeGroupingSpec->findKey(this, args->items[i]);
			if (keyId >= 0)
			{
				args->items[i] = activeGroupingKeys->items[keyId];
				continue;
			}
		}
		else
		{
			const auto match = matchGroupingKey(this, args->items[i]);
			if (match == GroupingKeyMatch::OMITTED)
				value |= SINT64(1) << (count - i - 1);
			if (match != GroupingKeyMatch::NONE)
				continue;
		}

		postGroupingValidationError(string(functionName) + " argument must match a grouping expression");
	}

	if (activeGroupingSpec)
		return FB_NEW_POOL(getPool()) GroupingNode(getPool(), args, node->dsqlGroupingIdFunction);

	return count == 1 ? MAKE_const_slong(static_cast<SLONG>(value)) : MAKE_const_sint64(value, 0);
}


namespace GroupingSets {

GroupingSpec* bind(DsqlCompilerScratch* dsqlScratch, GroupingClause* clause,
	ValueListNode* selectList)
{
	AutoSetRestore<USHORT> inGroupBy(&dsqlScratch->inGroupByClause,
		dsqlScratch->inGroupByClause + 1);
	GroupingSpecBuilder builder(dsqlScratch, dsqlScratch->getPool(), selectList,
		GroupingSpecBuilder::Mode::BOUND);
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

bool rawFieldMatchesResolvedField(DsqlCompilerScratch* dsqlScratch,
	const FieldNode* rawField, const FieldNode* resolvedField)
{
	if (!rawField || rawField->dsqlField || rawField->dsqlContext ||
		!resolvedField || !resolvedField->dsqlField ||
		!rawField->dsqlName.hasData() || rawField->dsqlName != resolvedField->dsqlField->fld_name)
	{
		return false;
	}

	if (!rawQualifierMatchesContext(rawField->dsqlQualifier, resolvedField->dsqlContext))
		return false;

	if (rawField->dsqlIndices || resolvedField->dsqlIndices)
	{
		return rawField->dsqlIndices && resolvedField->dsqlIndices &&
			PASS1_node_match(dsqlScratch, rawField->dsqlIndices,
				resolvedField->dsqlIndices, true);
	}

	return true;
}

ValueListNode* trimSelectList(MemoryPool& pool, ValueListNode* selectList,
	FB_SIZE_T count)
{
	if (selectList->items.getCount() == count)
		return selectList;

	ValueListNode* trimmed = FB_NEW_POOL(pool) ValueListNode(pool, count);

	for (FB_SIZE_T i = 0; i < count; ++i)
		trimmed->items[i] = selectList->items[i];

	return trimmed;
}

RecSourceListNode* deduplicateBranches(
	DsqlCompilerScratch* dsqlScratch, MemoryPool& pool, RecSourceListNode* clauses)
{
	RecSourceListNode* deduplicated = FB_NEW_POOL(pool) RecSourceListNode(pool, 0u);

	for (auto clause = clauses->items.begin(); clause != clauses->items.end(); ++clause)
	{
		RseNode* candidate = nodeAs<RseNode>(*clause);
		fb_assert(candidate);

		bool duplicate = false;

		for (auto existing = deduplicated->items.begin(); existing != deduplicated->items.end();
			 ++existing)
		{
			if (groupingBranchesMatch(dsqlScratch, nodeAs<RseNode>(*existing),
					candidate))
			{
				duplicate = true;
				break;
			}
		}

		if (!duplicate)
			deduplicated->add(candidate);
	}

	return deduplicated;
}

bool findOrderPosition(DsqlCompilerScratch* dsqlScratch, ValueExprNode* orderValue,
	ValueListNode* selectList, FB_SIZE_T selectItems, SLONG& position)
{
	if (auto fieldNode = nodeAs<FieldNode>(orderValue))
	{
		if (fieldNode->dsqlName.hasData())
		{
			bool found = false;

			for (FB_SIZE_T i = 0; i < selectItems; ++i)
			{
				ValueExprNode* selectItem = selectList->items[i];
				ValueExprNode* orderSelectItem = unmapGroupingOrderItem(selectItem);
				bool matched = false;

				if (fieldNode->dsqlQualifier.object.isEmpty())
				{
					if (auto aliasNode = nodeAs<DsqlAliasNode>(orderSelectItem))
						matched = aliasNode->name == fieldNode->dsqlName;
					else if (auto selectField = nodeAs<FieldNode>(orderSelectItem))
					{
						matched = selectField->dsqlQualifier.object.isEmpty() &&
							selectField->dsqlName == fieldNode->dsqlName;
					}
				}

				if (!matched)
				{
					matched = rawFieldMatchesResolvedField(dsqlScratch, fieldNode,
						nodeAs<FieldNode>(effectiveGroupingItem(orderSelectItem)));
				}

				if (!matched)
				{
					if (auto derivedField = nodeAs<DerivedFieldNode>(orderSelectItem))
					{
						matched = derivedField->name == fieldNode->dsqlName &&
							rawQualifierMatchesContext(fieldNode->dsqlQualifier,
								derivedField->context);
					}
				}

				if (matched)
				{
					if (found)
						postAmbiguousSelectListName(fieldNode->dsqlName);

					position = static_cast<SLONG>(i + 1);
					found = true;
				}
			}

			if (found)
				return true;
		}
	}

	for (FB_SIZE_T i = 0; i < selectItems; ++i)
	{
		if (rawSelectItemMatches(dsqlScratch, orderValue, selectList->items[i]))
		{
			position = static_cast<SLONG>(i + 1);
			return true;
		}
	}

	return false;
}

ValueListNode* expandSelectList(DsqlCompilerScratch* dsqlScratch, RseNode* inputRse,
	RecSourceListNode* streams, FB_SIZE_T& visibleSelectItems)
{
	MemoryPool& pool = *JRD_get_thread_data()->getDefaultPool();
	ValueListNode* selectList = inputRse->dsqlSelectList;
	ValueListNode* groupingSelectList;

	if (inputRse->dsqlGroupingSpec->windowColumnOffsets.hasData())
	{
		auto& offsets = inputRse->dsqlGroupingSpec->windowColumnOffsets;
		const auto original = inputRse->dsqlGroupingSelectList.getObject();

		// SELECT * has no explicit items, but a window in ORDER BY may still
		// need extra inputs after the columns of the streams.
		auto expanded = original ? FB_NEW_POOL(pool) ValueListNode(pool, 0u) :
			PASS1_expand_select_list(dsqlScratch, nullptr, streams);

		offsets[0] = expanded->items.getCount();
		for (FB_SIZE_T i = 0; i < selectList->items.getCount(); ++i)
		{
			PASS1_expand_select_node(dsqlScratch, selectList->items[i], expanded, true);
			offsets[i + 1] = expanded->items.getCount();
		}
		selectList = expanded;

		// Hidden window inputs must not compete with columns expanded from '*'
		// when resolving a grouping key by name or by position.
		groupingSelectList = trimSelectList(pool, selectList,
			offsets[original ? original->items.getCount() : 0]);
	}
	else
		groupingSelectList = selectList = PASS1_expand_select_list(dsqlScratch, selectList, streams);

	if (inputRse->dsqlGroupingOrder)
	{
		visibleSelectItems = selectList->items.getCount();
		groupingSelectList = copyGroupingSelectList(pool, selectList);
		appendGroupingOrderSelectItems(dsqlScratch, pool, selectList,
			inputRse->dsqlGroupingOrder);
	}
	else if (inputRse->dsqlVisibleSelectItems)
	{
		// The trailing ORDER BY items were added before expanding any asterisks.
		const FB_SIZE_T hiddenItems =
			inputRse->dsqlSelectList->items.getCount() - inputRse->dsqlVisibleSelectItems;
		visibleSelectItems = selectList->items.getCount() - hiddenItems;
	}

	// SELECT * has been expanded. Resolve all dimensions once so that
	// GROUPING, field remapping and the actual GROUP BY use the same keys.
	dsqlScratch->activeGroupingSelectList = groupingSelectList;
	AutoSetRestore<USHORT> inGroupBy(&dsqlScratch->inGroupByClause,
		dsqlScratch->inGroupByClause + 1);
	dsqlScratch->activeGroupingKeys = PASS1_group_by_list(dsqlScratch,
		inputRse->dsqlGroupingSpec->keys, groupingSelectList);

	return selectList;
}

RseNode* lower(DsqlCompilerScratch* dsqlScratch, RseNode* inputRse,
	ValueListNode* order, RowsClause* rows, bool updateLock, bool skipLocked, USHORT flags)
{
	thread_db* tdbb = JRD_get_thread_data();
	MemoryPool& pool = *tdbb->getDefaultPool();

	fb_assert(inputRse->dsqlGroup);

	RowsClause* unionRows = rows;

	if ((inputRse->dsqlFirst || inputRse->dsqlSkip) && rows)
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_firstskip_rows));
	}
	else if (inputRse->dsqlFirst || inputRse->dsqlSkip)
	{
		unionRows = FB_NEW_POOL(pool) RowsClause(pool);
		unionRows->length = inputRse->dsqlFirst;
		unionRows->skip = inputRse->dsqlSkip;
	}

	GroupingSpecBuilder builder(dsqlScratch, pool, inputRse->dsqlSelectList);
	GroupingSpec* spec = builder.build(inputRse->dsqlGroup);

	const bool hasWindow = containsWindowFunction(dsqlScratch, inputRse->dsqlSelectList) ||
		containsWindowFunction(dsqlScratch, order);

	ValueListNode* branchSelectList = hasWindow ?
		makeGroupingWindowSelectList(dsqlScratch, pool, inputRse->dsqlSelectList) :
		copyGroupingSelectList(pool, inputRse->dsqlSelectList);
	const bool selectListExpands = selectListHasAsterisk(inputRse->dsqlSelectList);

	if (hasWindow)
	{
		appendGroupingWindowDependencies(dsqlScratch, pool, branchSelectList,
			inputRse->dsqlSelectList);
		appendGroupingWindowDependencies(dsqlScratch, pool, branchSelectList,
			inputRse->dsqlNamedWindows);
	}

	// Window dependencies belong to the projection. Only items appended for the
	// final ORDER BY should be diagnosed as part of that clause.
	const FB_SIZE_T visibleSelectItems = branchSelectList ? branchSelectList->items.getCount() : 0;
	ValueListNode* unionOrder = nullptr;

	if (hasWindow)
		appendGroupingWindowOrderDependencies(dsqlScratch, pool, branchSelectList, order);
	else
	{
		unionOrder = makeGroupingUnionOrder(dsqlScratch, pool, order, branchSelectList,
			visibleSelectItems, selectListExpands);
	}

	const bool hasHiddenOrderItems =
		branchSelectList && branchSelectList->items.getCount() > visibleSelectItems;

	UnionSourceNode* unionNode = FB_NEW_POOL(pool) UnionSourceNode(pool);
	unionNode->dsqlAll = true;
	unionNode->dsqlOrderBySelectList = selectListExpands;
	unionNode->dsqlDistinctGroupingSets = spec->distinct;
	unionNode->dsqlClauses = FB_NEW_POOL(pool) RecSourceListNode(pool, spec->sets.getCount());

	for (FB_SIZE_T i = 0; i < spec->sets.getCount(); ++i)
	{
		const auto& set = spec->sets[i];

		RseNode* branch = FB_NEW_POOL(pool) RseNode(pool);
		branch->line = inputRse->line;
		branch->column = inputRse->column;
		branch->dsqlSelectList = copyGroupingSelectList(pool, branchSelectList);
		branch->dsqlFrom = inputRse->dsqlFrom;
		branch->dsqlWhere = inputRse->dsqlWhere;
		branch->dsqlJoinUsing = inputRse->dsqlJoinUsing;
		branch->dsqlGroupingSpec = spec;
		branch->dsqlGroupingSet = &set.dimensions;
		branch->dsqlGroupingSelectList = inputRse->dsqlSelectList;
		branch->dsqlGroupingOrder = (!hasWindow && selectListExpands) ? order : nullptr;
		branch->dsqlVisibleSelectItems = hasHiddenOrderItems ? visibleSelectItems : 0;
		branch->dsqlHaving = inputRse->dsqlHaving;
		branch->dsqlNamedWindows = hasWindow ? nullptr : inputRse->dsqlNamedWindows;
		branch->rse_plan = inputRse->rse_plan;
		branch->dsqlFlags = inputRse->dsqlFlags;

		unionNode->dsqlClauses->items[i] = branch;
	}

	if (hasWindow && selectListExpands)
		spec->windowColumnOffsets.resize(branchSelectList->items.getCount() + 1);

	RseNode* unionRse = PASS1_union(dsqlScratch, unionNode, unionOrder, hasWindow ? nullptr : unionRows,
		updateLock, skipLocked, flags);

	if (hasWindow)
	{
		ValueListNode* outerSelectList = copyGroupingSelectList(pool,
			inputRse->dsqlSelectList);
		ValueListNode* outerOrder = copyGroupingSelectList(pool, order);

		GroupingWindowExpressionRemapper remapper(dsqlScratch, branchSelectList,
			unionRse->dsqlSelectList, outerSelectList, spec->windowColumnOffsets);

		outerSelectList = remapper.remapSelectList(pool);
		remapper.remapOrderList(outerOrder);
		remapper.remapNamedWindows(inputRse->dsqlNamedWindows);

		processGroupingWindowNamedWindows(dsqlScratch, inputRse->dsqlNamedWindows);

		RowsClause* outerRows = rows;

		if (!outerRows && (inputRse->dsqlFirst || inputRse->dsqlSkip))
		{
			outerRows = FB_NEW_POOL(pool) RowsClause(pool);
			outerRows->length = inputRse->dsqlFirst;
			outerRows->skip = inputRse->dsqlSkip;
		}

		RseNode* windowRse = applyGroupingWindow(dsqlScratch, unionRse, outerSelectList,
			outerOrder, outerRows, updateLock, skipLocked, flags);

		if (inputRse->dsqlDistinct)
		{
			if (updateLock)
			{
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
						  Arg::Gds(isc_dsql_wlock_conflict) << Arg::Str("DISTINCT"));
			}

			if (windowRse->dsqlSelectList->items.getCount() > MAX_SORT_ITEMS)
			{
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
						  Arg::Gds(isc_dsql_command_err) <<
						  Arg::Gds(isc_dsql_max_distinct_items));
			}

			windowRse->dsqlDistinct = windowRse->dsqlSelectList;
		}

		return windowRse;
	}

	if (inputRse->dsqlDistinct)
	{
		if (updateLock)
		{
			ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
					  Arg::Gds(isc_dsql_wlock_conflict) << Arg::Str("DISTINCT"));
		}

		if (unionRse->dsqlSelectList->items.getCount() > MAX_SORT_ITEMS)
		{
			ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
					  Arg::Gds(isc_dsql_command_err) <<
					  Arg::Gds(isc_dsql_max_distinct_items));
		}

		unionRse->dsqlDistinct = unionRse->dsqlSelectList;
	}

	return unionRse;
}

} // namespace GroupingSets

} // namespace Jrd
