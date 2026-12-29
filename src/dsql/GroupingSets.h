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

#ifndef DSQL_GROUPING_SETS_H
#define DSQL_GROUPING_SETS_H

#include "../common/classes/GenericMap.h"
#include "../common/classes/objects_array.h"
#include "../dsql/Nodes.h"

namespace Jrd {

class FieldNode;
class dsql_map;


// Parsed GROUP BY elements, including nested grouping sets.
class GroupingClause final : public DsqlNode<GroupingClause, ExprNode::TYPE_GROUPING_CLAUSE>
{
public:
	struct Element
	{
		enum class Type : UCHAR
		{
			SIMPLE,
			EMPTY,
			ROLLUP,
			CUBE,
			GROUPING_SETS
		};

		explicit Element(Type aType = Type::SIMPLE, ValueListNode* aItems = nullptr,
				GroupingClause* aGroupingSets = nullptr)
			: type(aType),
			  items(aItems),
			  groupingSets(aGroupingSets)
		{
		}

		Type type = Type::SIMPLE;
		NestConst<ValueListNode> items;
		NestConst<GroupingClause> groupingSets;
	};

	explicit GroupingClause(MemoryPool& pool)
		: DsqlNode<GroupingClause, ExprNode::TYPE_GROUPING_CLAUSE>(pool),
		  elements(pool)
	{
	}

	GroupingClause* addElement(Element::Type type, ValueListNode* items = nullptr,
		GroupingClause* groupingSets = nullptr)
	{
		elements.add(Element(type, items, groupingSets));
		return this;
	}

	GroupingClause* append(GroupingClause* clause)
	{
		for (const auto& element : clause->elements)
			elements.add(element);

		return this;
	}

	void getChildren(NodeRefsHolder& holder, bool dsql) const override;
	Firebird::string internalPrint(NodePrinter& printer) const override;
	GroupingClause* dsqlPass(DsqlCompilerScratch* dsqlScratch) override;

	GroupingClause* dsqlFieldRemapper(FieldRemapper& visitor) override
	{
		ExprNode::dsqlFieldRemapper(visitor);
		return this;
	}

	GroupingClause* pass1(thread_db* tdbb, CompilerScratch* csb) override
	{
		ExprNode::pass1(tdbb, csb);
		return this;
	}

	GroupingClause* pass2(thread_db* tdbb, CompilerScratch* csb) override
	{
		ExprNode::pass2(tdbb, csb);
		return this;
	}

public:
	Firebird::Array<Element> elements;
	bool distinct = false;
};


// Expanded sets refer to a shared list of grouping keys.
class GroupingSpec final : public Firebird::PermanentStorage, public Printable
{
public:
	struct Set final : public Printable
	{
		explicit Set(MemoryPool& pool)
			: dimensions(pool)
		{
		}

		Set(MemoryPool& pool, const Set& other)
			: ordinal(other.ordinal),
			  dimensions(pool)
		{
			dimensions = other.dimensions;
		}

		Firebird::string internalPrint(NodePrinter& printer) const override;

		unsigned ordinal = 0;
		Firebird::SortedArray<unsigned> dimensions;
	};

	explicit GroupingSpec(MemoryPool& pool)
		: PermanentStorage(pool),
		  keys(FB_NEW_POOL(pool) ValueListNode(pool)),
		  sets(pool),
		  boundSelectItems(pool),
		  windowColumnOffsets(pool)
	{
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;

	// Native grouping binds these keys in a single FROM context. The UNION
	// expansion instead resolves the raw keys separately in each branch.
	NestConst<ValueListNode> keys;
	Firebird::ObjectsArray<Set> sets;
	// References to the same select item must share the key's input contexts.
	Firebird::NonPooledMap<const ValueExprNode*, ValueExprNode*> boundSelectItems;
	// Boundaries of the expanded select items shared by the grouping branches
	// when a window query contains an asterisk.
	Firebird::Array<FB_SIZE_T> windowColumnOffsets;
	bool distinct = false;

	int findKey(DsqlCompilerScratch* dsqlScratch, const ExprNode* node) const;
	bool canOmit(unsigned keyId) const;
	void genBlr(DsqlCompilerScratch* dsqlScratch, dsql_map* map);
};


namespace GroupingSets
{
	// A null result means that the clause needs the extended grouping path.
	ValueListNode* getSimpleGroup(MemoryPool& pool, GroupingClause* clause);
	GroupingSpec* bind(DsqlCompilerScratch* dsqlScratch, GroupingClause* clause,
		ValueListNode* selectList);
	RseNode* lower(DsqlCompilerScratch* dsqlScratch, RseNode* inputRse, ValueListNode* order,
		RowsClause* rows, bool updateLock, bool skipLocked, USHORT flags);

	// Resolve the keys of one branch against its expanded projection.
	ValueListNode* expandSelectList(DsqlCompilerScratch* dsqlScratch, RseNode* inputRse,
		RecSourceListNode* streams, FB_SIZE_T& visibleSelectItems);
	bool rawFieldMatchesResolvedField(DsqlCompilerScratch* dsqlScratch,
		const FieldNode* rawField, const FieldNode* resolvedField);

	// The final UNION can have hidden sort columns and equivalent grouping sets.
	RecSourceListNode* deduplicateBranches(DsqlCompilerScratch* dsqlScratch,
		MemoryPool& pool, RecSourceListNode* clauses);
	bool findOrderPosition(DsqlCompilerScratch* dsqlScratch, ValueExprNode* orderValue,
		ValueListNode* selectList, FB_SIZE_T selectItems, SLONG& position);
	ValueListNode* trimSelectList(MemoryPool& pool, ValueListNode* selectList, FB_SIZE_T count);
}

} // namespace Jrd

#endif // DSQL_GROUPING_SETS_H
