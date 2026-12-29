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
 * Adriano dos Santos Fernandes - refactored from pass1.cpp, gen.cpp, cmp.cpp, par.cpp and evl.cpp
 */

#include "firebird.h"
#include "../common/utils_proto.h"
#include "../dsql/AggNodes.h"
#include "../dsql/ExprNodes.h"
#include "../dsql/StmtNodes.h"
#include "../jrd/jrd.h"
#include "firebird/impl/blr.h"
#include "../jrd/btr.h"
#include "../jrd/exe.h"
#include "../jrd/ExtEngineManager.h"
#include "../jrd/Function.h"
#include "../jrd/Statement.h"
#include "../jrd/met.h"
#include "../jrd/tra.h"
#include "../jrd/recsrc/RecordSource.h"
#include "../jrd/blb_proto.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/intl_proto.h"
#include "../jrd/met_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/par_proto.h"
#include "../dsql/ddl_proto.h"
#include "../dsql/errd_proto.h"
#include "../dsql/gen_proto.h"
#include "../dsql/make_proto.h"
#include "../dsql/pass1_proto.h"
#include "../dsql/utld_proto.h"
#include "../jrd/DataTypeUtil.h"
#include <math.h>

using namespace Firebird;
using namespace Jrd;

namespace Jrd {


static RegisterNode<AggNode> regAggNode({blr_agg_function});

AggNode::Factory* AggNode::factories = NULL;

AggNode::AggNode(MemoryPool& pool, const AggInfo& aAggInfo, bool aDistinct, bool aDialect1,
			ValueExprNode* aArg)
	: TypedNode<ValueExprNode, ExprNode::TYPE_AGGREGATE>(pool),
	  aggInfo(aAggInfo),
	  arg(aArg),
	  asb(NULL),
	  distinct(aDistinct),
	  dialect1(aDialect1),
	  indexed(false)
{
}

DmlNode* AggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR /*blrOp*/)
{
	MetaName name;
	csb->csb_blr_reader.getMetaName(name);

	AggNode* node = NULL;

	for (const Factory* factory = factories; factory; factory = factory->next)
	{
		if (name == factory->name)
		{
			node = factory->newInstance(pool);
			break;
		}
	}

	if (!node)
		PAR_error(csb, Arg::Gds(isc_funnotdef) << name);

	const UCHAR count = csb->csb_blr_reader.getByte();

	if (!node->isVariadicArgs())
	{
		NodeRefsHolder holder(pool);
		node->getChildren(holder, false);

		if (count != holder.refs.getCount())
			PAR_error(csb, Arg::Gds(isc_funmismat) << name);
	}

	node->parseArgs(tdbb, csb, count);

	return node;
}

AggNode* AggNode::dsqlPass(DsqlCompilerScratch* dsqlScratch)
{
	if (dsqlScratch->isPsql())
	{
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_command_err));
	}

	if (!(dsqlScratch->inSelectList || dsqlScratch->inWhereClause || dsqlScratch->inGroupByClause ||
		  dsqlScratch->inHavingClause || dsqlScratch->inOrderByClause))
	{
		// not part of a select list, where clause, group by clause,
		// having clause, or order by clause
		ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				  Arg::Gds(isc_dsql_agg_ref_err));
	}

	if (dsqlScratch->windowAggregate)
	{
		// A nested ordinary aggregate still sees the ungrouped input.
		AutoSetRestore<bool> windowAggregate(&dsqlScratch->windowAggregate, false);
		return dsqlCopy(dsqlScratch);
	}

	AutoSetRestore<USHORT> autoInAggregateFunction(&dsqlScratch->inAggregateFunction,
		static_cast<USHORT>(dsqlScratch->inAggregateFunction + 1));

	return dsqlCopy(dsqlScratch);
}

string AggNode::internalPrint(NodePrinter& printer) const
{
	ValueExprNode::internalPrint(printer);

	NODE_PRINT(printer, distinct);
	NODE_PRINT(printer, dialect1);
	NODE_PRINT(printer, arg);
	NODE_PRINT(printer, asb);
	NODE_PRINT(printer, sort);
	NODE_PRINT(printer, indexed);

	return aggInfo.name;
}

bool AggNode::dsqlAggregateFinder(AggregateFinder& visitor)
{
	if (visitor.window || visitor.ignoreSubSelects)
		return false;

	bool aggregate = false;
	USHORT localDeepestLevel = 0;

	// If we are already in an aggregate function don't search inside
	// sub-selects and other aggregate-functions for the deepest field
	// used else we would have a wrong deepest_level value.

	{	// scope
		// We disable visiting of subqueries to handle this kind of query:
		//   select (select sum((select outer.column from inner1)) from inner2)
		//     from outer;
		AutoSetRestore<USHORT> autoDeepestLevel(&visitor.deepestLevel, 0);
		AutoSetRestore<bool> autoIgnoreSubSelects(&visitor.ignoreSubSelects, true);

		NodeRefsHolder holder(visitor.getPool());
		getChildren(holder, true);

		for (auto i : holder.refs)
			visitor.visit(*i);

		localDeepestLevel = visitor.deepestLevel;
	}

	if (localDeepestLevel == 0)
	{
		// ASF: There were no usage of a field of this scope [COUNT(*) or SUM(1)] or
		// they are inside a subquery [COUNT((select outer.field from inner))].

		// So the level found (deepestLevel) is the one of the current query in
		// processing.
		visitor.deepestLevel = visitor.currentLevel;
	}
	else
		visitor.deepestLevel = localDeepestLevel;

	// If the deepestLevel is the same as the current scopeLevel this is an
	// aggregate that belongs to the current context.
	if (visitor.deepestLevel == visitor.dsqlScratch->scopeLevel)
		aggregate = true;
	else
	{
		// Check also for a nested aggregate that could belong to this context. Example:
		//   select (select count(count(outer.n)) from inner) from outer

		AutoSetRestore<USHORT> autoDeepestLevel(&visitor.deepestLevel, localDeepestLevel);

		NodeRefsHolder holder(visitor.getPool());
		getChildren(holder, true);

		for (auto i : holder.refs)
			aggregate |= visitor.visit(*i);
	}

	return aggregate;
}

bool AggNode::dsqlAggregate2Finder(Aggregate2Finder& visitor)
{
	if (visitor.windowOnly)
		return false;

	bool found = false;
	FieldFinder fieldFinder(visitor.getPool(), visitor.checkScopeLevel, visitor.matchType);

	// Fields used inside sub-selects of our arguments say nothing about the scope
	// level this aggregate itself belongs to - they are checked when the sub-select
	// is processed. Note that AggNode::dsqlAggregateFinder() treats an aggregate
	// like this as belonging to the context where it's written (see the
	// localDeepestLevel == 0 case there). Ignoring them here allows an aggregate
	// like LIST(DISTINCT (SELECT ...)) to escape the checks that use this visitor,
	// which makes it run without a sort block allocated. See #8012 in the tracker.
	fieldFinder.ignoreSubSelects = true;

	NodeRefsHolder holder(visitor.getPool());
	getChildren(holder, true);

	for (auto i : holder.refs)
		found |= fieldFinder.visit(*i);

	if (!fieldFinder.getField())
	{
		// For example COUNT(*) is always same scope_level (node->nod_count = 0)
		// Normally COUNT(*) is the only way to come here but something stupid
		// as SUM(5) is also possible.
		// If currentScopeLevelEqual is false scopeLevel is always higher
		switch (visitor.matchType)
		{
			case FIELD_MATCH_TYPE_LOWER_EQUAL:
			case FIELD_MATCH_TYPE_EQUAL:
				return visitor.currentScopeLevelEqual;

			///case FIELD_MATCH_TYPE_HIGHER_EQUAL:
			///	return true;

			case FIELD_MATCH_TYPE_LOWER:	// Not used here
			///case FIELD_MATCH_TYPE_HIGHER:
				fb_assert(false);
				return false;

			default:
				fb_assert(false);
		}
	}

	return found;
}

bool AggNode::dsqlInvalidReferenceFinder(InvalidReferenceFinder& visitor)
{
	bool invalid = false;

	if (!visitor.insideOwnMap)
	{
		// We are not in an aggregate from the same scope_level so
		// check for valid fields inside this aggregate
		invalid |= ExprNode::dsqlInvalidReferenceFinder(visitor);
	}

	if (!visitor.insideHigherMap)
	{
		NodeRefsHolder holder(visitor.dsqlScratch->getPool());
		getChildren(holder, true);

		for (auto i : holder.refs)
		{
			// If there's another aggregate with the same scope_level or
			// an higher one then it's a invalid aggregate, because
			// aggregate-functions from the same context can't
			// be part of each other.
			if (Aggregate2Finder::find(visitor.dsqlScratch->getPool(), visitor.context->ctx_scope_level,
					FIELD_MATCH_TYPE_EQUAL, false, *i))
			{
				// Nested aggregate functions are not allowed
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
						  Arg::Gds(isc_dsql_agg_nested_err));
			}
		}
	}

	return invalid;
}

bool AggNode::dsqlSubSelectFinder(SubSelectFinder& /*visitor*/)
{
	return false;
}

ValueExprNode* AggNode::dsqlFieldRemapper(FieldRemapper& visitor)
{
	AggregateFinder aggFinder(visitor.getPool(), visitor.dsqlScratch, false);
	aggFinder.deepestLevel = visitor.dsqlScratch->scopeLevel;
	aggFinder.currentLevel = visitor.currentLevel;

	if (dsqlAggregateFinder(aggFinder))
	{
		if (!visitor.window && visitor.dsqlScratch->scopeLevel == aggFinder.deepestLevel)
			return PASS1_post_map(visitor.dsqlScratch, this, visitor.context, visitor.windowNode);
	}

	return ValueExprNode::dsqlFieldRemapper(visitor);
}

bool AggNode::dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const
{
	if (!ExprNode::dsqlMatch(dsqlScratch, other, ignoreMapCast))
		return false;

	const AggNode* o = nodeAs<AggNode>(other);
	fb_assert(o);

	// ASF: We compare name address. That should be ok, as we have only one AggInfo instance
	// per function.
	return aggInfo.blr == o->aggInfo.blr && aggInfo.name == o->aggInfo.name &&
		distinct == o->distinct && dialect1 == o->dialect1;
}

void AggNode::setParameterName(dsql_par* parameter) const
{
	parameter->par_name = parameter->par_alias = aggInfo.name;
}

void AggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	NodeRefsHolder holder(dsqlScratch->getPool());
	getChildren(holder, true);

	if (aggInfo.blr)	// Is this a standard aggregate function?
		dsqlScratch->appendUChar((distinct ? aggInfo.distinctBlr : aggInfo.blr));
	else	// This is a new window function.
	{
		dsqlScratch->appendUChar(blr_agg_function);
		dsqlScratch->appendNullString(aggInfo.name);

		unsigned count = 0;

		for (auto i : holder.refs)
		{
			if (*i)
				++count;
		}

		dsqlScratch->appendUChar(UCHAR(count));
	}

	for (auto i : holder.refs)
	{
		if (*i)
			GEN_expr(dsqlScratch, *i);
	}
}

AggNode* AggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	ValueExprNode::pass2(tdbb, csb);

	dsc desc;
	getDesc(tdbb, csb, &desc);
	impureOffset = csb->allocImpure<impure_value_ex>();
	if (sort)
		doPass2(tdbb, csb, sort.getAddress());

	return this;
}

void AggNode::makeSortDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
}

void AggNode::aggInit(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	impure->vlux_count = 0;

	if (distinct || sort)
	{
		// Initialize a sort to reject duplicate values.

		fb_assert(asb);

		impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);

		// Get rid of the old sort areas if this request has been used already.
		delete asbImpure->iasb_sort;
		asbImpure->iasb_sort = NULL;

		asbImpure->iasb_sort = FB_NEW_POOL(request->req_sorts.getPool()) Sort(
			tdbb->getDatabase(), &request->req_sorts, asb->length,
			asb->keyItems.getCount(), (distinct ? 1 : asb->keyItems.getCount()),
			asb->keyItems.begin(), (distinct ? RecordSource::rejectDuplicate : nullptr), 0);
	}
}

// The value has already been evaluated and checked for NULL. ROLLUP can
// replay the same argument for several groups without running its expression again.
void AggNode::putDistinct(thread_db* tdbb, Request* request, dsc* desc) const
{
	fb_assert(distinct && asb && desc);

	impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
	UCHAR* data;
	asbImpure->iasb_sort->put(tdbb, reinterpret_cast<ULONG**>(&data));

	MOVE_CLEAR(data, asb->length);

	if (asb->intl)
	{
		// Convert to an international byte array.
		dsc to;
		to.dsc_dtype = dtype_text;
		to.dsc_flags = 0;
		to.dsc_sub_type = 0;
		to.dsc_scale = 0;
		to.setTextType(ttype_sort_key);
		to.dsc_length = asb->keyItems[0].getSkdLength();
		to.dsc_address = data;
		INTL_string_to_key(tdbb, INTL_TEXT_TO_INDEX(desc->getTextType()),
			desc, &to, INTL_KEY_UNIQUE);
	}

	dsc toDesc = asb->desc;
	toDesc.dsc_address = data +
		(asb->intl ? asb->keyItems[1].getSkdOffset() : 0);
	MOV_move(tdbb, desc, &toDesc);

	// dimitr:	Here we add a monotonically increasing value to the sort record.
	// 			It allows the record to look more random than it was originally.
	//			This helps the quick sort algorithm to avoid the worst-case of
	//			all equal values (see CORE-214).

	ULONG* const pDummy = reinterpret_cast<ULONG*>(data + asb->length - sizeof(ULONG));
	*pDummy = asbImpure->iasb_dummy++;
}

bool AggNode::aggPass(thread_db* tdbb, Request* request) const
{
	dsc* desc = NULL;

	if (arg)
	{
		desc = EVL_expr(tdbb, request, arg);
		if (!desc)
			return false;

		if (distinct)
		{
			putDistinct(tdbb, request, desc);
			return true;
		}
		else if (sort)
		{
			fb_assert(asb);
			// "Put" the value to sort.
			impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
			UCHAR* data;
			asbImpure->iasb_sort->put(tdbb, reinterpret_cast<ULONG**>(&data));

			MOVE_CLEAR(data, asb->length);

			auto descOrder = asb->descOrder.begin();
			auto keyItem = asb->keyItems.begin();

			for (auto& nodeOrder : sort->expressions)
			{
				dsc toDesc = *(descOrder++);
				toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
				if (const auto fromDsc = EVL_expr(tdbb, request, nodeOrder))
				{
					if (IS_INTL_DATA(fromDsc))
					{
						INTL_string_to_key(tdbb, INTL_TEXT_TO_INDEX(fromDsc->getTextType()),
							fromDsc, &toDesc, INTL_KEY_UNIQUE);
					}
					else
						MOV_move(tdbb, fromDsc, &toDesc);
				}
				else
					*(data + keyItem->getSkdOffset()) = TRUE;

				// The first key for NULLS FIRST/LAST, the second key for the sorter
				keyItem += 2;
			}

			dsc toDesc = asb->desc;
			toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
			MOV_move(tdbb, desc, &toDesc);

			return true;
		}
	}

	aggPass(tdbb, request, desc);
	return true;
}

void AggNode::aggRemove(thread_db* tdbb, Request* request) const
{
	fb_assert(supportsAggRemove(false) && !distinct && !sort);

	dsc* desc = nullptr;

	if (arg)
	{
		desc = EVL_expr(tdbb, request, arg);
		if (!desc)
			return;
	}

	aggRemove(tdbb, request, desc);
}

void AggNode::aggFinish(thread_db* /*tdbb*/, Request* request) const
{
	if (asb)
	{
		impure_agg_sort* const asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		delete asbImpure->iasb_sort;
		asbImpure->iasb_sort = NULL;
	}
}

dsc* AggNode::execute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (impure->vlu_blob)
	{
		impure->vlu_blob->BLB_close(tdbb);
		impure->vlu_blob = NULL;
	}

	if (distinct || sort)
	{
		fb_assert(asb);

		impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		dsc desc = asb->desc;

		// Sort the values already "put" to sort.
		asbImpure->iasb_sort->sort(tdbb);

		// Now get the sorted/projected values and compute the aggregate.

		while (true)
		{
			UCHAR* data;
			asbImpure->iasb_sort->get(tdbb, reinterpret_cast<ULONG**>(&data));

			if (!data)
			{
				// We are done, close the sort.
				delete asbImpure->iasb_sort;
				asbImpure->iasb_sort = NULL;
				break;
			}

			if (distinct)
				desc.dsc_address = data + (asb->intl ? asb->keyItems[1].getSkdOffset() : 0);
			else
				desc.dsc_address = data + (IPTR) asb->desc.dsc_address;

			aggPass(tdbb, request, &desc);
		}
	}

	return aggExecute(tdbb, request);
}


//--------------------


static AggNode::Register<CustomAggNode> customAggInfo("CUSTOM_AGGREGATE", blr_invoke_agg_function);

CustomAggNode::CustomAggNode(MemoryPool& pool, const QualifiedName& aName, ValueListNode* aArgs)
	: AggNode(pool, customAggInfo, false, false, nullptr),
	  name(pool, aName),
	  args(aArgs)
{
}

DmlNode* CustomAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR /*blrOp*/)
{
	const auto predateCheck = [&](bool condition, const char* preVerb, const char* postVerb)
	{
		if (!condition)
		{
			string str;
			str.printf("%s should predate %s", preVerb, postVerb);
			PAR_error(csb, Arg::Gds(isc_random) << str);
		}
	};

	auto& blrReader = csb->csb_blr_reader;
	QualifiedName name;
	const auto node = FB_NEW_POOL(pool) CustomAggNode(pool);
	ObjectsArray<MetaName>* argNames = nullptr;
	const UCHAR* argNamesPos = nullptr;
	USHORT argCount = 0;
	bool hasArgs = false;
	bool hasFilter = false;

	UCHAR subCode;

	while ((subCode = blrReader.getByte()) != blr_end)
	{
		switch (subCode)
		{
			case blr_invoke_agg_function_id:
			{
				predateCheck(!node->function, "blr_invoke_agg_function_id", "blr_invoke_agg_function_id");

				bool isSub = false;
				UCHAR functionIdCode;

				while ((functionIdCode = blrReader.getByte()) != blr_end)
				{
					switch (functionIdCode)
					{
						case blr_invoke_agg_function_id_schema:
							blrReader.getMetaName(name.schema);
							break;

						case blr_invoke_agg_function_id_package:
							blrReader.getMetaName(name.package);
							break;

						case blr_invoke_agg_function_id_name:
							blrReader.getMetaName(name.object);
							break;

						case blr_invoke_agg_function_id_sub:
							isSub = true;
							break;

						default:
							PAR_error(csb, Arg::Gds(isc_random) << "Invalid blr_invoke_agg_function_id");
					}
				}

				node->name = name;

				if (isSub)
				{
					for (auto curCsb = csb; curCsb && !node->function; curCsb = curCsb->mainCsb)
					{
						if (DeclareSubFuncNode* declareNode; curCsb->subFunctions.get(name.object, declareNode))
							node->function = declareNode->routine;
					}
				}
				else
				{
					auto* func = MetadataCache::getPerm<Cached::Function>(tdbb, name, CacheFlag::AUTOCREATE);
					if (func)
						node->function = csb->csb_resources->functions.registerResource(func);
				}

				if (!node->function)
					PAR_error(csb, Arg::Gds(isc_funnotdef) << name.toQuotedString());

				if (!node->function(tdbb)->fun_aggregate)
					PAR_error(csb, Arg::Gds(isc_funnotdef) << name.toQuotedString());

				break;
			}

			case blr_invoke_agg_function_arg_names:
			{
				predateCheck(node->function, "blr_invoke_agg_function_id", "blr_invoke_agg_function_arg_names");
				predateCheck(!node->args, "blr_invoke_agg_function_arg_names", "blr_invoke_agg_function_args");

				argNamesPos = blrReader.getPos();
				USHORT argNamesCount = blrReader.getWord();
				MetaName argName;

				argNames = FB_NEW_POOL(pool) ObjectsArray<MetaName>(pool);

				while (argNamesCount--)
				{
					blrReader.getMetaName(argName);
					argNames->add(argName);
				}

				break;
			}

			case blr_invoke_agg_function_args:
				predateCheck(node->function, "blr_invoke_agg_function_id", "blr_invoke_agg_function_args");
				predateCheck(!node->args, "blr_invoke_agg_function_args", "blr_invoke_agg_function_args");

				argCount = blrReader.getWord();
				node->args = PAR_args(tdbb, csb, argCount, MAX(argCount, node->function(tdbb)->fun_inputs));
				hasArgs = true;
				break;

			case blr_invoke_agg_function_filter:
				predateCheck(node->args, "blr_invoke_agg_function_args", "blr_invoke_agg_function_filter");
				predateCheck(!hasFilter, "blr_invoke_agg_function_filter", "blr_invoke_agg_function_filter");

				node->dsqlFilter = PAR_parse_boolean(tdbb, csb);
				hasFilter = true;
				break;

			default:
				PAR_error(csb, Arg::Gds(isc_random) << "Invalid blr_invoke_agg_function sub code");
		}
	}

	if (!node->function)
		PAR_error(csb, Arg::Gds(isc_funnotdef) << name.toQuotedString());

	if (!hasArgs)
		PAR_error(csb, Arg::Gds(isc_random) << "blr_invoke_agg_function_args missing");

	if (argNames && argNames->getCount() > argCount)
	{
		blrReader.setPos(argNamesPos);
		PAR_error(csb,
			Arg::Gds(isc_random) <<
			"blr_invoke_agg_function_arg_names count cannot be greater than blr_invoke_agg_function_args");
	}

	const auto function = node->function(tdbb);
	Arg::StatusVector mismatchStatus;

	if (!argNames && argCount > function->fun_inputs)
		mismatchStatus << Arg::Gds(isc_wronumarg);
	else if (argNames)
	{
		const auto positionalArgCount = argCount - argNames->getCount();
		auto argIt = node->args->items.begin();
		LeftPooledMap<MetaName, NestConst<ValueExprNode>> argsByName;

		if (positionalArgCount)
		{
			if (positionalArgCount > function->fun_inputs)
				mismatchStatus << Arg::Gds(isc_wronumarg);

			for (auto pos = 0u; pos < positionalArgCount; ++pos)
			{
				if (pos < function->fun_inputs)
				{
					const auto parameter = function->getInputFields()[pos];

					if (parameter->prm_name.hasData() && argsByName.put(parameter->prm_name, *argIt))
						mismatchStatus << Arg::Gds(isc_param_multiple_assignments) << parameter->prm_name;
				}

				++argIt;
			}
		}

		for (const auto& argName : *argNames)
		{
			if (argsByName.put(argName, *argIt++))
				mismatchStatus << Arg::Gds(isc_param_multiple_assignments) << argName;
		}

		node->args->items.resize(function->getInputFields().getCount());
		argIt = node->args->items.begin();

		for (auto& parameter : function->getInputFields())
		{
			NestConst<Jrd::ValueExprNode>* argValue;
			bool argExists = false;

			if (parameter->prm_name.hasData())
			{
				argExists = argsByName.exist(parameter->prm_name);
				argValue = argsByName.get(parameter->prm_name);

				if (argValue)
				{
					*argIt = *argValue;
					argsByName.remove(parameter->prm_name);
				}
			}
			else
				argValue = argIt;

			if (!argValue || !*argValue)
			{
				if (parameter->prm_default_value)
					*argIt = CMP_clone_node(tdbb, csb, parameter->prm_default_value);
				else if (argExists)	// explicit DEFAULT in caller
				{
					FieldInfo fieldInfo;

					if (parameter->prm_mechanism != prm_mech_type_of &&
						!fb_utils::implicit_domain(parameter->prm_field_source.object.c_str()))
					{
						const QualifiedNameMetaNamePair entry(parameter->prm_field_source, {});

						if (!csb->csb_map_field_info.get(entry, fieldInfo))
						{
							dsc dummyDesc;
							MET_get_domain(tdbb, csb->csb_pool, parameter->prm_field_source, &dummyDesc, &fieldInfo);
							csb->csb_map_field_info.put(entry, fieldInfo);
						}
					}

					if (fieldInfo.defaultValue)
						*argIt = CMP_clone_node(tdbb, csb, fieldInfo.defaultValue);
					else
						*argIt = NullNode::instance();
				}
				else
					mismatchStatus << Arg::Gds(isc_param_no_default_not_specified) << parameter->prm_name;
			}

			++argIt;
		}

		if (argsByName.hasData())
		{
			for (const auto& argPair : argsByName)
				mismatchStatus << Arg::Gds(isc_param_not_exist) << argPair.first;
		}
	}
	else
	{
		auto argIt = node->args->items.begin();

		for (unsigned i = 0; i < function->getInputFields().getCount(); ++i, ++argIt)
		{
			auto parameter = function->getInputFields()[i];

			if (i < argCount && *argIt)
				continue;

			if (parameter->prm_default_value)
				*argIt = CMP_clone_node(tdbb, csb, parameter->prm_default_value);
			else if (i < argCount)	// explicit DEFAULT in caller
			{
				FieldInfo fieldInfo;

				if (parameter->prm_mechanism != prm_mech_type_of &&
					!fb_utils::implicit_domain(parameter->prm_field_source.object.c_str()))
				{
					const QualifiedNameMetaNamePair entry(parameter->prm_field_source, {});

					if (!csb->csb_map_field_info.get(entry, fieldInfo))
					{
						dsc dummyDesc;
						MET_get_domain(tdbb, csb->csb_pool, parameter->prm_field_source, &dummyDesc, &fieldInfo);
						csb->csb_map_field_info.put(entry, fieldInfo);
					}
				}

				if (fieldInfo.defaultValue)
					*argIt = CMP_clone_node(tdbb, csb, fieldInfo.defaultValue);
				else
					*argIt = NullNode::instance();
			}
			else
				mismatchStatus << Arg::Gds(isc_param_no_default_not_specified) << parameter->prm_name;
		}
	}

	if (mismatchStatus.hasData())
		status_exception::raise(Arg::Gds(isc_fun_param_mismatch) << name.toQuotedString() << mismatchStatus);

	if (!node->function.isSubRoutine() && csb->collectingDependencies())
	{
		{	// scope
			Dependency dependency(obj_udf);
			dependency.function = node->function();
			csb->addDependency(dependency);
		}

		if (argNames)
		{
			for (const auto& argName : *argNames)
			{
				Dependency dependency(obj_udf);
				dependency.function = node->function();
				dependency.subName = argName;
				csb->addDependency(dependency);
			}
		}
	}

	return node;
}

string CustomAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, name);
	NODE_PRINT(printer, args);
	NODE_PRINT(printer, dsqlFilter);
	NODE_PRINT(printer, dsqlArgNames);

	return "CustomAggNode";
}

bool CustomAggNode::dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const
{
	if (!AggNode::dsqlMatch(dsqlScratch, other, ignoreMapCast))
		return false;

	const auto o = nodeAs<CustomAggNode>(other);
	fb_assert(o);

	if ((dsqlArgNames && !o->dsqlArgNames) || (!dsqlArgNames && o->dsqlArgNames))
		return false;

	if (dsqlArgNames && o->dsqlArgNames)
	{
		if (dsqlArgNames->getCount() != o->dsqlArgNames->getCount())
			return false;

		for (auto i = 0u; i < dsqlArgNames->getCount(); ++i)
		{
			if ((*dsqlArgNames)[i] != (*o->dsqlArgNames)[i])
				return false;
		}
	}

	return name == o->name &&
		((!dsqlFilter && !o->dsqlFilter) ||
			(dsqlFilter && o->dsqlFilter && dsqlFilter->dsqlMatch(dsqlScratch, o->dsqlFilter, ignoreMapCast))) &&
		((!args && !o->args) || (args && o->args && args->dsqlMatch(dsqlScratch, o->args, ignoreMapCast)));
}

void CustomAggNode::setParameterName(dsql_par* parameter) const
{
	parameter->par_name = parameter->par_alias = dsqlFunction->udf_name.object;
}

void CustomAggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	dsqlScratch->appendUChar(blr_invoke_agg_function);

	dsqlScratch->appendUChar(blr_invoke_agg_function_id);

	if (dsqlFunction->udf_name.schema.hasData())
	{
		dsqlScratch->appendUChar(blr_invoke_agg_function_id_schema);
		dsqlScratch->appendMetaString(dsqlFunction->udf_name.schema.c_str());
	}

	if (dsqlFunction->udf_name.package.hasData())
	{
		dsqlScratch->appendUChar(blr_invoke_agg_function_id_package);
		dsqlScratch->appendMetaString(dsqlFunction->udf_name.package.c_str());
	}

	dsqlScratch->appendUChar(blr_invoke_agg_function_id_name);
	dsqlScratch->appendMetaString(dsqlFunction->udf_name.object.c_str());

	if (dsqlFunction->udf_flags == UDF_subfunc)
		dsqlScratch->appendUChar(blr_invoke_agg_function_id_sub);

	dsqlScratch->appendUChar(blr_end);

	if (dsqlArgNames && dsqlArgNames->hasData())
	{
		dsqlScratch->appendUChar(blr_invoke_agg_function_arg_names);
		dsqlScratch->appendUShort(dsqlArgNames->getCount());

		for (auto& argName : *dsqlArgNames)
			dsqlScratch->appendMetaString(argName.c_str());
	}

	dsqlScratch->appendUChar(blr_invoke_agg_function_args);
	dsqlScratch->appendUShort(USHORT(args ? args->items.getCount() : 0));

	if (args)
	{
		for (auto& argNode : args->items)
			GEN_arg(dsqlScratch, argNode);
	}

	if (dsqlFilter)
	{
		dsqlScratch->appendUChar(blr_invoke_agg_function_filter);
		GEN_expr(dsqlScratch, dsqlFilter);
	}

	dsqlScratch->appendUChar(blr_end);
}

void CustomAggNode::make(DsqlCompilerScratch* /*dsqlScratch*/, dsc* desc)
{
	desc->dsc_dtype = static_cast<UCHAR>(dsqlFunction->udf_dtype);
	desc->dsc_length = dsqlFunction->udf_length;
	desc->dsc_scale = static_cast<SCHAR>(dsqlFunction->udf_scale);
	desc->setNullable(true);

	if (!desc->isText())
		desc->dsc_sub_type = dsqlFunction->udf_sub_type;

	if (desc->isText() || (desc->isBlob() && desc->getBlobSubType() == isc_blob_text))
		desc->setTextType(dsqlFunction->udf_character_set_id);
}

void CustomAggNode::getDesc(thread_db* tdbb, CompilerScratch* /*csb*/, dsc* desc)
{
	if (function)
		*desc = function(tdbb)->getOutputFields()[0]->prm_desc;
	else
		desc->clear();
}

ValueExprNode* CustomAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	auto* node = FB_NEW_POOL(*tdbb->getDefaultPool()) CustomAggNode(*tdbb->getDefaultPool(), name);
	node->args = copier.copy(tdbb, args);
	node->dsqlFilter = copier.copy(tdbb, dsqlFilter);

	if (function.isSubRoutine())
		node->function = function;
	else
	{
		auto* func = MetadataCache::getPerm<Cached::Function>(tdbb, name, 0);
		node->function = copier.csb->csb_resources->functions.registerResource(func);
	}

	return node;
}

AggNode* CustomAggNode::pass1(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass1(tdbb, csb);

	if (!function.isSubRoutine() && !(csb->csb_g_flags & (csb_internal | csb_ignore_perm)))
	{
		SLONG ssRelationId = csb->csb_view() ? csb->csb_view()->rel_id : 0;

		CMP_post_access(tdbb, csb, function()->getSecurityName().schema, ssRelationId,
			SCL_usage, obj_schemas, QualifiedName(function()->getName().schema));

		if (function()->getName().package.isEmpty())
		{
			if (!ssRelationId && csb->csb_parent_relation)
			{
				fb_assert(csb->csb_parent_relation(tdbb)->rel_ss_definer.asBool());
				ssRelationId = csb->csb_parent_relation()->rel_id;
			}

			CMP_post_access(tdbb, csb, function()->getSecurityName().object, ssRelationId,
				SCL_execute, obj_functions, function()->getName());
		}
		else
		{
			CMP_post_access(tdbb, csb, function()->getSecurityName().object, ssRelationId,
				SCL_execute, obj_packages, function()->getName().getSchemaAndPackage());
		}

		ExternalAccess temp(ExternalAccess::exa_function, function()->getId());
		FB_SIZE_T idx;
		if (!csb->csb_external.find(temp, idx))
			csb->csb_external.insert(idx, temp);
	}

	return this;
}

AggNode* CustomAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	const auto func = function(tdbb);
	func->checkReload(tdbb);

	const ULONG inMsgLength = func->getInputFormat() ? func->getInputFormat()->fmt_length : 0;
	const ULONG outMsgLength = func->getOutputFormat() ? func->getOutputFormat()->fmt_length : 0;

	if (inMsgLength)
		inputImpure = csb->allocImpure(FB_ALIGNMENT, inMsgLength);

	if (outMsgLength)
		outputImpure = csb->allocImpure(FB_ALIGNMENT, outMsgLength);

	customImpure = csb->allocImpure<Impure>();

	return this;
}

void CustomAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	auto* const impure = request->getImpure<Impure>(customImpure);

	if (impure->active)
		aggFinish(tdbb, request);

	AggNode::aggInit(tdbb, request);

	const auto func = function(request->getResources());

	if (func->fun_external_aggregate)
	{
		try
		{
			impure->externalAggregate = func->fun_external_aggregate->newInstance(tdbb);
			func->fun_external_aggregate->start(tdbb, impure->externalAggregate);
			impure->active = true;
		}
		catch (const Exception&)
		{
			if (impure->externalAggregate)
			{
				func->fun_external_aggregate->disposeInstance(tdbb, impure->externalAggregate);
				impure->externalAggregate = nullptr;
			}

			throw;
		}

		return;
	}

	invoke(tdbb, request, AggregateFunctionPhase::START);
}

void CustomAggNode::aggFinish(thread_db* tdbb, Request* request) const
{
	AggNode::aggFinish(tdbb, request);

	auto* const impure = request->getImpure<Impure>(customImpure);

	if (!impure->active)
		return;

	const auto func = function(request->getResources());

	if (func->fun_external_aggregate)
	{
		try
		{
			func->fun_external_aggregate->finish(tdbb, impure->externalAggregate);
		}
		catch (const Exception&)
		{
			func->fun_external_aggregate->disposeInstance(tdbb, impure->externalAggregate);
			impure->externalAggregate = nullptr;
			impure->active = false;
			throw;
		}

		func->fun_external_aggregate->disposeInstance(tdbb, impure->externalAggregate);
		impure->externalAggregate = nullptr;
		impure->active = false;
		return;
	}

	try
	{
		invoke(tdbb, request, AggregateFunctionPhase::FINISH);
	}
	catch (const Exception&)
	{
		cleanupRequest(tdbb, impure);
		throw;
	}

	cleanupRequest(tdbb, impure);
}

void CustomAggNode::aggPass(thread_db* tdbb, Request* request, dsc* /*desc*/) const
{
	if (dsqlFilter && dsqlFilter->execute(tdbb, request) != TriState(true))
		return;

	const auto func = function(request->getResources());

	if (func->fun_external_aggregate)
	{
		const ULONG inMsgLength = func->getInputFormat() ? func->getInputFormat()->fmt_length : 0;
		UCHAR* const inMsg = inMsgLength ? request->getImpure<UCHAR>(inputImpure) : nullptr;

		if (inMsgLength)
			memset(inMsg, 0, inMsgLength);

		const dsc* fmtDesc = func->getInputFormat() ? func->getInputFormat()->fmt_desc.begin() : nullptr;

		if (func->fun_inputs != 0)
		{
			for (auto& source : args->items)
			{
				const ULONG argOffset = (IPTR) fmtDesc[0].dsc_address;
				const ULONG nullOffset = (IPTR) fmtDesc[1].dsc_address;

				dsc argDesc = fmtDesc[0];
				argDesc.dsc_address = inMsg + argOffset;

				SSHORT* const nullPtr = reinterpret_cast<SSHORT*>(inMsg + nullOffset);

				dsc* const srcDesc = EVL_expr(tdbb, request, source);
				if (srcDesc)
				{
					*nullPtr = 0;
					MOV_move(tdbb, srcDesc, &argDesc);
				}
				else
					*nullPtr = -1;

				fmtDesc += 2;
			}
		}

		auto* const impure = request->getImpure<Impure>(customImpure);

		try
		{
			func->fun_external_aggregate->accumulate(tdbb, request, impure->externalAggregate, inMsg);
		}
		catch (const Exception&)
		{
			cleanupRequest(tdbb, impure);
			throw;
		}

		return;
	}

	invoke(tdbb, request, AggregateFunctionPhase::ACCUMULATE);
}

dsc* CustomAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	const auto func = function(request->getResources());

	if (func->fun_external_aggregate)
	{
		UCHAR* const outMsg = request->getImpure<UCHAR>(outputImpure);
		auto* const aggregateImpure = request->getImpure<Impure>(customImpure);

		try
		{
			if (!func->fun_external_aggregate->group(tdbb, request,
					aggregateImpure->externalAggregate, outMsg))
			{
				return nullptr;
			}
		}
		catch (const Exception&)
		{
			cleanupRequest(tdbb, aggregateImpure);
			throw;
		}

		const dsc* fmtDesc = func->getOutputFormat()->fmt_desc.begin();
		const ULONG argOffset = (IPTR) fmtDesc[0].dsc_address;
		dsc desc = *fmtDesc;
		desc.dsc_address = outMsg + argOffset;
		INTL_adjust_text_descriptor(tdbb, &desc);
		auto* const impure = request->getImpure<impure_value_ex>(impureOffset);
		EVL_make_value(tdbb, &desc, impure);

		return &impure->vlu_desc;
	}

	if (!invoke(tdbb, request, AggregateFunctionPhase::GROUP))
		return nullptr;

	return &request->getImpure<impure_value_ex>(impureOffset)->vlu_desc;
}

bool CustomAggNode::invoke(thread_db* tdbb, Request* request, AggregateFunctionPhase phase) const
{
	const auto attachment = tdbb->getAttachment();
	const auto func = function(request->getResources());
	auto* const aggImpure = request->getImpure<Impure>(customImpure);

	if (!func->isImplemented())
	{
		status_exception::raise(
			Arg::Gds(isc_func_pack_not_implemented) <<
				func->getName().object.toQuotedString() <<
				func->getName().getSchemaAndPackage().toQuotedString());
	}
	else if (!func->isDefined())
	{
		status_exception::raise(
			Arg::Gds(isc_funnotdef) << func->getName().toQuotedString() <<
			Arg::Gds(isc_modnotfound));
	}

	if (func->fun_entrypoint || func->fun_external)
	{
		status_exception::raise(
			Arg::Gds(isc_funnotdef) << func->getName().toQuotedString());
	}

	func->checkReload(tdbb);

	// Replace the effective user according to the function's SQL SECURITY clause,
	// so that dynamic SQL (EXECUTE STATEMENT) is checked against the proper user
	const auto invoker = func->invoker ? func->invoker : attachment->att_ss_user;
	AutoSetRestore<UserId*> userIdHolder(&attachment->att_ss_user, invoker);

	const ULONG inMsgLength = func->getInputFormat() ? func->getInputFormat()->fmt_length : 0;
	const ULONG outMsgLength = func->getOutputFormat()->fmt_length;
	UCHAR* const inMsg = inMsgLength ? request->getImpure<UCHAR>(inputImpure) : nullptr;
	UCHAR* const outMsg = request->getImpure<UCHAR>(outputImpure);

	if (inMsgLength)
		memset(inMsg, 0, inMsgLength);

	memset(outMsg, 0, outMsgLength);

	const dsc* inputFmtDesc = func->getInputFormat() ? func->getInputFormat()->fmt_desc.begin() : nullptr;

	if (phase == AggregateFunctionPhase::ACCUMULATE && func->fun_inputs != 0)
	{
		const dsc* fmtDesc = inputFmtDesc;

		for (auto& source : args->items)
		{
			const ULONG argOffset = (IPTR) fmtDesc[0].dsc_address;
			const ULONG nullOffset = (IPTR) fmtDesc[1].dsc_address;

			dsc argDesc = fmtDesc[0];
			argDesc.dsc_address = inMsg + argOffset;

			SSHORT* const nullPtr = reinterpret_cast<SSHORT*>(inMsg + nullOffset);

			dsc* const srcDesc = EVL_expr(tdbb, request, source);
			if (srcDesc)
			{
				*nullPtr = 0;
				MOV_move(tdbb, srcDesc, &argDesc);
			}
			else
				*nullPtr = -1;

			fmtDesc += 2;
		}
	}

	jrd_tra* transaction = request->req_transaction;
	Request* funcRequest = aggImpure->funcRequest;

	try
	{
		if (!funcRequest)
		{
			funcRequest = func->getStatement()->findRequest(tdbb);
			aggImpure->funcRequest = funcRequest;
		}

		Jrd::ContextPoolHolder context(tdbb, funcRequest->req_pool);
		funcRequest->setGmtTimeStamp(request->getGmtTimeStamp());

		if (!aggImpure->active)
		{
			EXE_start(tdbb, funcRequest, transaction);
			funcRequest->req_flags |= req_proc_select | req_proc_fetch;
			aggImpure->active = true;
		}

		USHORT msgNumber = 0;

		switch (phase)
		{
			case AggregateFunctionPhase::START:
				msgNumber = MESSAGE_START;
				break;

			case AggregateFunctionPhase::ACCUMULATE:
				msgNumber = MESSAGE_ACCUMULATE;
				break;

			case AggregateFunctionPhase::GROUP:
				msgNumber = MESSAGE_GROUP;
				break;

			case AggregateFunctionPhase::FINISH:
				msgNumber = MESSAGE_FINISH;
				break;
		}

		const ULONG sendMsgLength = (phase == AggregateFunctionPhase::ACCUMULATE) ? inMsgLength : 0;
		EXE_send(tdbb, funcRequest, msgNumber, sendMsgLength, inMsg);
		EXE_receive(tdbb, funcRequest, MESSAGE_OUTPUT, outMsgLength, outMsg);

		while ((funcRequest->req_flags & req_active) &&
			phase != AggregateFunctionPhase::FINISH &&
			funcRequest->req_operation != Request::req_receive)
		{
			if (funcRequest->req_operation == Request::req_send)
			{
				status_exception::raise(
					Arg::Gds(isc_req_sync) <<
					Arg::Gds(isc_random) << Arg::Str("Aggregate function request expected to receive"));
			}

			funcRequest->req_flags &= ~req_stall;
			funcRequest->req_operation = Request::req_sync;
			EXE_looper(tdbb, funcRequest, funcRequest->req_next);
		}
	}
	catch (const Exception&)
	{
		cleanupRequest(tdbb, aggImpure);
		throw;
	}

	const dsc* fmtDesc = func->getOutputFormat()->fmt_desc.begin();
	const ULONG nullOffset = (IPTR) fmtDesc[1].dsc_address;
	SSHORT* const nullPtr = reinterpret_cast<SSHORT*>(outMsg + nullOffset);

	bool hasValue = false;

	if (!*nullPtr)
	{
		const ULONG argOffset = (IPTR) fmtDesc[0].dsc_address;
		dsc desc = *fmtDesc;
		desc.dsc_address = outMsg + argOffset;
		INTL_adjust_text_descriptor(tdbb, &desc);
		auto* const impure = request->getImpure<impure_value_ex>(impureOffset);
		EVL_make_value(tdbb, &desc, impure);
		hasValue = true;
	}

	return hasValue;
}

void CustomAggNode::cleanupRequest(thread_db* tdbb, Impure* impure) const
{
	if (impure->externalAggregate)
	{
		const auto func = function(tdbb);
		func->fun_external_aggregate->disposeInstance(tdbb, impure->externalAggregate);
		impure->externalAggregate = nullptr;
		impure->active = false;
		return;
	}

	Request* const funcRequest = impure->funcRequest;

	if (!funcRequest)
	{
		impure->active = false;
		return;
	}

	EXE_unwind(tdbb, funcRequest);
	funcRequest->req_attachment = NULL;
	funcRequest->req_flags &= ~(req_proc_fetch | req_proc_select);
	funcRequest->invalidateTimeStamp();
	funcRequest->setUnused();

	impure->funcRequest = nullptr;
	impure->active = false;
}

AggNode* CustomAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch)
{
	const auto node = FB_NEW_POOL(dsqlScratch->getPool()) CustomAggNode(dsqlScratch->getPool(), name,
		args ? doDsqlPass(dsqlScratch, args) : nullptr);
	node->dsqlFilter = doDsqlPass(dsqlScratch, dsqlFilter);
	node->dsqlArgNames = dsqlArgNames ?
		FB_NEW_POOL(dsqlScratch->getPool()) ObjectsArray<MetaName>(dsqlScratch->getPool(), *dsqlArgNames) :
		nullptr;
	node->dsqlFunction = dsqlFunction;
	return node;
}


//--------------------


static AggNode::RegisterFactory0<AnyValueAggNode> anyValueAggInfo("ANY_VALUE");

AnyValueAggNode::AnyValueAggNode(MemoryPool& pool, ValueExprNode* aArg)
	: AggNode(pool, anyValueAggInfo, false, false, aArg)
{
}

DmlNode* AnyValueAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR /*blrOp*/)
{
	const auto node = FB_NEW_POOL(pool) AnyValueAggNode(pool);
	node->arg = PAR_parse_value(tdbb, csb);
	return node;
}

void AnyValueAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
}

void AnyValueAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);
}

void AnyValueAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
}

ValueExprNode* AnyValueAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	const auto node = FB_NEW_POOL(*tdbb->getDefaultPool()) AnyValueAggNode(*tdbb->getDefaultPool());
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

string AnyValueAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	return "AnyValueAggNode";
}

void AnyValueAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	const auto impure = request->getImpure<impure_value_ex>(impureOffset);
	impure->vlu_desc.dsc_dtype = 0;
}

void AnyValueAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	const auto impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlu_desc.dsc_dtype)
	{
		const auto argValue = EVL_expr(tdbb, request, arg);

		if (argValue)
			EVL_make_value(tdbb, argValue, impure);
	}

}

dsc* AnyValueAggNode::aggExecute(thread_db* /*tdbb*/, Request* request) const
{
	const auto impure = request->getImpure<impure_value_ex>(impureOffset);

	if (impure->vlu_desc.dsc_dtype)
		return &impure->vlu_desc;

	return nullptr;
}

AggNode* AnyValueAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) AnyValueAggNode(dsqlScratch->getPool(),
		doDsqlPass(dsqlScratch, arg));
}


//--------------------


static AggNode::Register<AvgAggNode> avgAggInfo("AVG", blr_agg_average, blr_agg_average_distinct);

AvgAggNode::AvgAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg)
	: StatefulAggNode(pool, avgAggInfo, aDistinct, aDialect1, aArg),
	  tempImpure(0)
{
}

DmlNode* AvgAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp)
{
	AvgAggNode* node = FB_NEW_POOL(pool) AvgAggNode(pool,
		(blrOp == blr_agg_average_distinct),
		(csb->blrVersion == 4));
	node->arg = PAR_parse_value(tdbb, csb);
	return node;
}

void AvgAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	if (DTYPE_IS_DECFLOAT(desc->dsc_dtype))
		return;

	if (dialect1)
	{
		if (!DTYPE_IS_NUMERIC(desc->dsc_dtype) && !DTYPE_IS_TEXT(desc->dsc_dtype))
		{
			ERRD_post(Arg::Gds(isc_expression_eval_err) <<
					  Arg::Gds(isc_dsql_agg_wrongarg) << Arg::Str("AVG"));
		}
		else if (DTYPE_IS_TEXT(desc->dsc_dtype))
		{
			desc->dsc_dtype = dtype_double;
			desc->dsc_length = sizeof(double);
		}
	}
	else
	{
		if (!DTYPE_IS_NUMERIC(desc->dsc_dtype))
		{
			ERRD_post(Arg::Gds(isc_expression_eval_err) <<
					  Arg::Gds(isc_dsql_agg2_wrongarg) << Arg::Str("AVG"));
		}
		else if (desc->dsc_dtype == dtype_int128)
		{
			desc->dsc_dtype = dtype_int128;
			desc->dsc_length = sizeof(Int128);
		}
		else if (DTYPE_IS_EXACT(desc->dsc_dtype))
		{
			desc->dsc_dtype = dtype_int64;
			desc->dsc_length = sizeof(SINT64);
		}
		else
		{
			desc->dsc_dtype = dtype_double;
			desc->dsc_length = sizeof(double);
		}
	}
}

void AvgAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
	m_inputType = desc->dsc_dtype;
	outputDesc(desc);

	switch (desc->dsc_dtype)
	{
		case dtype_dec64:
		case dtype_dec128:
			nodFlags |= FLAG_DECFLOAT;
			break;

		case dtype_int64:
		case dtype_int128:
			nodFlags |= FLAG_INT128;
			// fall down...
		case dtype_short:
		case dtype_long:
			nodScale = desc->dsc_scale;
			break;

		case dtype_unknown:
			break;

		default:
			nodFlags |= FLAG_DOUBLE;
			break;
	}
}

void AvgAggNode::outputDesc(dsc* desc) const
{
	if (DTYPE_IS_DECFLOAT(desc->dsc_dtype))
	{
		desc->dsc_scale = 0;
		desc->dsc_sub_type = 0;
		desc->dsc_flags = 0;
		return;
	}

	if (dialect1)
	{
		if (!(DTYPE_IS_NUMERIC(desc->dsc_dtype) || DTYPE_IS_TEXT(desc->dsc_dtype)))
		{
			if (desc->dsc_dtype != dtype_unknown)
				ERR_post(Arg::Gds(isc_datype_notsup));	// data type not supported for arithmetic
		}

		desc->dsc_dtype = DEFAULT_DOUBLE;
		desc->dsc_length = sizeof(double);
		desc->dsc_scale = 0;
		desc->dsc_sub_type = 0;
		desc->dsc_flags = 0;
		return;
	}

	switch (desc->dsc_dtype)
	{
		case dtype_short:
		case dtype_long:
		case dtype_int64:
			desc->dsc_dtype = dtype_int64;
			desc->dsc_length = sizeof(SINT64);
			desc->dsc_flags = 0;
			break;

		case dtype_int128:
			desc->dsc_dtype = dtype_int128;
			desc->dsc_length = sizeof(Int128);
			desc->dsc_flags = 0;
			break;

		case dtype_unknown:
			desc->dsc_dtype = dtype_unknown;
			desc->dsc_length = 0;
			desc->dsc_scale = 0;
			desc->dsc_sub_type = 0;
			desc->dsc_flags = 0;
			break;

		default:
			if (!DTYPE_IS_NUMERIC(desc->dsc_dtype))
			{
				if (desc->dsc_dtype == dtype_quad)
					IBERROR(224);	// msg 224 quad word arithmetic not supported

				ERR_post(Arg::Gds(isc_datype_notsup));	// data type not supported for arithmetic
			}

			desc->dsc_dtype = DEFAULT_DOUBLE;
			desc->dsc_length = sizeof(double);
			desc->dsc_scale = 0;
			desc->dsc_sub_type = 0;
			desc->dsc_flags = 0;
			break;
	}
}

ValueExprNode* AvgAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	AvgAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) AvgAggNode(*tdbb->getDefaultPool(),
		distinct, dialect1);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

AggNode* AvgAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	if (dialect1 && !(nodFlags & FLAG_DECFLOAT))
		nodFlags |= FLAG_DOUBLE;

	// We need a second descriptor in the impure area for AVG.
	tempImpure = csb->allocImpure<impure_value_ex>();

	return this;
}

string AvgAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, tempImpure);

	return "AvgAggNode";
}

const StatefulAggNode* AvgAggNode::getIndependentAgg() const
{
	const bool supported = (DTYPE_IS_EXACT(m_inputType) && m_inputType != dtype_int128) ||
		DTYPE_IS_APPROX(m_inputType);
	return supported && !distinct && !sort && !dialect1 ? this : nullptr;
}

bool AvgAggNode::supportsMerge() const
{
	return DTYPE_IS_EXACT(m_inputType) && getIndependentAgg();
}

void AvgAggNode::initState(impure_value_ex& state) const
{
	if (dialect1)
		state.make_double(0);
	else
		state.make_int64(0, nodScale);
}

void AvgAggNode::addValue(thread_db* tdbb, State& state, const dsc* value) const
{
	addToTotal(tdbb, state, value);
}

void AvgAggNode::mergeStates(thread_db* tdbb, State& target, const State& source) const
{
	// An average is a sum and its non-NULL count. Divide only at output.
	if (source.vlux_count)
		addToTotal(tdbb, target, &source.vlu_desc, source.vlux_count);
}

static Int128 averageInt128(const impure_value_ex& state)
{
	fb_assert(state.vlu_desc.dsc_dtype == dtype_int128 && state.vlux_count);
	Int128 divisor;
	divisor.set(state.vlux_count, 0);
	return state.vlu_misc.vlu_int128.div(divisor, 0);
}

dsc* AvgAggNode::getResult(impure_value_ex& state, impure_value& temp) const
{
	if (!state.vlux_count)
		return nullptr;

	if (DTYPE_IS_APPROX(m_inputType))
	{
		fb_assert(state.vlu_desc.dsc_dtype == dtype_double);
		temp.make_double(state.vlu_misc.vlu_double / state.vlux_count);
		return &temp.vlu_desc;
	}

	// Exact inputs through BIGINT use an INT128 total and return a scaled BIGINT.
	temp.make_int64(averageInt128(state).toInt64(0), nodScale);
	return &temp.vlu_desc;
}

void AvgAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);
	initState(*request->getImpure<impure_value_ex>(impureOffset));
}

void AvgAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	if (!impure->vlux_count)	// first call to aggPass()
	{
		impure_value_ex* impureTemp = request->getImpure<impure_value_ex>(tempImpure);
		impureTemp->vlu_desc = *desc;
		outputDesc(&impureTemp->vlu_desc);
	}

	addToTotal(tdbb, *impure, desc);
}

bool AvgAggNode::supportsAggRemove(bool /*ignoreOrder*/) const
{
	// Approximate numerics are not exactly reversible.
	return !distinct && !dialect1 && !(nodFlags & (FLAG_DOUBLE | FLAG_DECFLOAT));
}

void AvgAggNode::aggRemove(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	--impure->vlux_count;

	ArithmeticNode::add(tdbb, desc, &impure->vlu_desc, impure, blr_subtract, dialect1, nodScale, nodFlags);
}

dsc* AvgAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlux_count)
		return NULL;

	dsc temp;
	SINT64 i;
	double d;
	Decimal128 dec;
	Decimal64 d64;
	Int128 i128;

	impure_value_ex* impureTemp = request->getImpure<impure_value_ex>(tempImpure);
	UCHAR dtype = impureTemp->vlu_desc.dsc_dtype;

	if (!dialect1 && impure->vlu_desc.dsc_dtype == dtype_int64)
	{
		i = *((SINT64*) impure->vlu_desc.dsc_address) / impure->vlux_count;
		temp.makeInt64(impure->vlu_desc.dsc_scale, &i);
	}
	else if (!dialect1 && impure->vlu_desc.dsc_dtype == dtype_int128)
	{
		i128 = averageInt128(*impure);
		if (dtype == dtype_int128)
			temp.makeInt128(impure->vlu_desc.dsc_scale, &i128);
		else
		{
			fb_assert(dtype == dtype_int64);
			i = i128.toInt64(0);
			temp.makeInt64(impure->vlu_desc.dsc_scale, &i);
		}
	}
	else if (dtype == dtype_dec128)
	{
		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		dec.set(impure->vlux_count, decSt, 0);
		dec = MOV_get_dec128(tdbb, &impure->vlu_desc).div(decSt, dec);
		temp.makeDecimal128(&dec);
	}
	else if (dtype == dtype_dec64)
	{
		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		// use higher precision for division
		dec.set(impure->vlux_count, decSt, 0);
		d64 = MOV_get_dec128(tdbb, &impure->vlu_desc).div(decSt, dec).toDecimal64(decSt);
		temp.makeDecimal64(&d64);
	}
	else
	{
		d = MOV_get_double(tdbb, &impure->vlu_desc) / impure->vlux_count;
		temp.makeDouble(&d);
	}

	EVL_make_value(tdbb, &temp, impureTemp);

	return &impureTemp->vlu_desc;
}

AggNode* AvgAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) AvgAggNode(dsqlScratch->getPool(), distinct, dialect1,
		doDsqlPass(dsqlScratch, arg));
}


//--------------------


static AggNode::Register<ListAggNode> listAggInfo("LIST", blr_agg_list, blr_agg_list_distinct);

ListAggNode::ListAggNode(MemoryPool& pool, bool aDistinct, ValueExprNode* aArg,
			ValueExprNode* aDelimiter, ValueListNode* aOrderClause)
	: AggNode(pool, listAggInfo, aDistinct, false, aArg),
	  delimiter(aDelimiter),
	  dsqlOrderClause(aOrderClause)
{
}

DmlNode* ListAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp)
{
	ListAggNode* node = FB_NEW_POOL(pool) ListAggNode(pool,	(blrOp == blr_agg_list_distinct));
	node->arg = PAR_parse_value(tdbb, csb);
	node->delimiter = PAR_parse_value(tdbb, csb);
	if (csb->csb_blr_reader.peekByte() == blr_within_group_order)
	{
		csb->csb_blr_reader.getByte(); // skip blr_within_group_order
		if (const auto count = csb->csb_blr_reader.getByte())
			node->sort = PAR_sort_internal(tdbb, csb, true, count);
	}

	return node;
}

bool ListAggNode::dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const
{
	if (!AggNode::dsqlMatch(dsqlScratch, other, ignoreMapCast))
		return false;

	const ListAggNode* o = nodeAs<ListAggNode>(other);
	fb_assert(o);

	if (dsqlOrderClause || o->dsqlOrderClause)
		return PASS1_node_match(dsqlScratch, dsqlOrderClause, o->dsqlOrderClause, ignoreMapCast);

	return true;
}

void ListAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg);
	desc->makeBlob(desc->getBlobSubType(), desc->getTextType());
	desc->setNullable(true);
}

void ListAggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	AggNode::genBlr(dsqlScratch);
	if (dsqlOrderClause)
		GEN_sort(dsqlScratch, blr_within_group_order, dsqlOrderClause);
}

bool ListAggNode::setParameterType(DsqlCompilerScratch* dsqlScratch,
	std::function<void (dsc*)> makeDesc, bool forceVarChar)
{
	const bool argType = PASS1_set_parameter_type(dsqlScratch, arg, makeDesc, forceVarChar);
	const bool delimiterType = PASS1_set_parameter_type(dsqlScratch, delimiter, makeDesc, forceVarChar);
	return argType || delimiterType;
}

void ListAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
	desc->makeBlob(desc->getBlobSubType(), desc->getTextType());
}

ValueExprNode* ListAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	ListAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) ListAggNode(*tdbb->getDefaultPool(), distinct);

	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	node->delimiter = copier.copy(tdbb, delimiter);

	if (sort)
		node->sort = sort->copy(tdbb, copier);

	return node;
}

string ListAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, delimiter);

	return "ListAggNode";
}

void ListAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	// We don't know here what should be the sub-type and text-type.
	// Defer blob creation for when first record is found.
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	impure->vlu_blob = NULL;
	impure->vlu_desc.dsc_dtype = 0;
}

void ListAggNode::aggFinish(thread_db* tdbb, Request* request) const
{
	AggNode::aggFinish(tdbb, request);

	// If accumulation failed, the partial blob never reached execute().
	const auto impure = request->getImpure<impure_value_ex>(impureOffset);
	if (auto blob = impure->vlu_blob)
	{
		impure->vlu_blob = nullptr;
		blob->BLB_cancel(tdbb);
	}
}

void ListAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlu_blob)
	{
		impure->vlu_blob = blb::create(tdbb, request->req_transaction,
			&impure->vlu_misc.vlu_bid);
		impure->vlu_desc.makeBlob(desc->getBlobSubType(), desc->getTextType(),
			(ISC_QUAD*) &impure->vlu_misc.vlu_bid);
	}

	MoveBuffer buffer;
	UCHAR* temp;
	int len;

	if (impure->vlux_count)
	{
		const dsc* const delimiterDesc = EVL_expr(tdbb, request, delimiter);

		if (!delimiterDesc)
		{
			// Mark the result as NULL.
			impure->vlu_desc.dsc_dtype = 0;
			return;
		}

		len = MOV_make_string2(tdbb, delimiterDesc, impure->vlu_desc.getTextType(),
			&temp, buffer, false);
		impure->vlu_blob->BLB_put_data(tdbb, temp, len);
	}

	++impure->vlux_count;
	len = MOV_make_string2(tdbb, desc, impure->vlu_desc.getTextType(),
		&temp, buffer, false);
	impure->vlu_blob->BLB_put_data(tdbb, temp, len);
}

dsc* ListAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (distinct || sort)
	{
		if (impure->vlu_blob)
		{
			impure->vlu_blob->BLB_close(tdbb);
			impure->vlu_blob = NULL;
		}
	}

	if (!impure->vlux_count || !impure->vlu_desc.dsc_dtype)
		return NULL;

	return &impure->vlu_desc;
}

AggNode* ListAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	thread_db* tdbb = JRD_get_thread_data();

	AggNode* node = FB_NEW_POOL(dsqlScratch->getPool()) ListAggNode(dsqlScratch->getPool(), distinct,
		doDsqlPass(dsqlScratch, arg), doDsqlPass(dsqlScratch, delimiter),
		doDsqlPass(dsqlScratch, dsqlOrderClause));

	dsc argDesc;
	node->arg->make(dsqlScratch, &argDesc);

	CharSet* charSet = INTL_charset_lookup(tdbb, argDesc.getCharSet());

	node->setParameterType(dsqlScratch,
		[&] (dsc* desc) { desc->makeText(charSet->maxBytesPerChar(), argDesc.getCharSet()); },
		false);

	return node;
}


//--------------------


static AggNode::RegisterFactory1<PercentileAggNode, PercentileAggNode::PercentileType> percentileContAggInfo(
	"PERCENTILE_CONT", PercentileAggNode::TYPE_PERCENTILE_CONT);
static AggNode::RegisterFactory1<PercentileAggNode, PercentileAggNode::PercentileType> percentileDiscAggInfo(
	"PERCENTILE_DISC", PercentileAggNode::TYPE_PERCENTILE_DISC);

PercentileAggNode::PercentileAggNode(MemoryPool& pool, PercentileType aType, ValueExprNode* aArg,
	ValueListNode* aOrderClause)
	: AggNode(pool,
		(aType == PercentileAggNode::TYPE_PERCENTILE_CONT ? percentileContAggInfo : percentileDiscAggInfo),
		false, false, aArg),
	type(aType),
	valueArg(nullptr),
	dsqlOrderClause(aOrderClause)
{
	if (dsqlOrderClause)
		valueArg = nodeAs<OrderNode>(dsqlOrderClause->items[0])->value;
}

void PercentileAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
	valueArg = PAR_parse_value(tdbb, csb);
	if (csb->csb_blr_reader.peekByte() == blr_within_group_order)
	{
		csb->csb_blr_reader.getByte(); // skip blr_within_group_order
		if (const auto count = csb->csb_blr_reader.getByte())
			sort = PAR_sort_internal(tdbb, csb, true, count);
	}
}

bool PercentileAggNode::dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const
{
	if (!AggNode::dsqlMatch(dsqlScratch, other, ignoreMapCast))
		return false;

	const PercentileAggNode* o = nodeAs<PercentileAggNode>(other);
	fb_assert(o);
	return PASS1_node_match(dsqlScratch, dsqlOrderClause, o->dsqlOrderClause, ignoreMapCast);
}

void PercentileAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	fb_assert(dsqlOrderClause);
	if (dsqlOrderClause->items.getCount() != 1)
	{
		ERR_post(Arg::Gds(isc_percetile_only_one_sort_item));
	}

	if (type == TYPE_PERCENTILE_DISC)
	{
		// same type as order by argument
		DsqlDescMaker::fromNode(dsqlScratch, desc, valueArg, true);
	}
	else
	{
		DsqlDescMaker::fromNode(dsqlScratch, desc, valueArg, true);

		if (desc->isDecOrInt128())
			desc->makeDecimal128();
		else
			desc->makeDouble();

		desc->setNullable(true);
	}
}

void PercentileAggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	AggNode::genBlr(dsqlScratch);
	if (dsqlOrderClause)
		GEN_sort(dsqlScratch, blr_within_group_order, dsqlOrderClause);
}

void PercentileAggNode::makeSortDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	valueArg->getDesc(tdbb, csb, desc);
}

void PercentileAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	if (type == TYPE_PERCENTILE_DISC)
	{
		// same type as order by argument
		valueArg->getDesc(tdbb, csb, desc);
	}
	else
	{
		valueArg->getDesc(tdbb, csb, desc);
		if (desc->isDecOrInt128())
			desc->makeDecimal128();
		else
			desc->makeDouble();

		desc->setNullable(true);
	}
}

ValueExprNode* PercentileAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	PercentileAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) PercentileAggNode(*tdbb->getDefaultPool(), type);

	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	node->valueArg = copier.copy(tdbb, valueArg);
	node->sort = sort->copy(tdbb, copier);

	return node;
}

AggNode* PercentileAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	// impure area for calculate border
	percentileImpureOffset = csb->allocImpure<PercentileImpure>();

	return this;
}

bool PercentileAggNode::dsqlInvalidReferenceFinder(InvalidReferenceFinder& visitor)
{
	bool invalid = false;

	if (!visitor.insideOwnMap)
	{
		// We are not in an aggregate from the same scope_level so
		// check for valid fields inside this aggregate
		invalid |= ExprNode::dsqlInvalidReferenceFinder(visitor);
	}

	if (!visitor.insideHigherMap)
	{
		NodeRefsHolder holder(visitor.dsqlScratch->getPool());
		getChildren(holder, true);

		for (auto i : holder.refs)
		{
			// If there's another aggregate with the same scope_level or
			// an higher one then it's a invalid aggregate, because
			// aggregate-functions from the same context can't
			// be part of each other.
			if (Aggregate2Finder::find(visitor.dsqlScratch->getPool(), visitor.context->ctx_scope_level,
				FIELD_MATCH_TYPE_EQUAL, false, *i))
			{
				// Nested aggregate functions are not allowed
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
					Arg::Gds(isc_dsql_agg_nested_err));
			}
		}

		if (visitor.visit(**holder.refs.begin()))
		{
			// The percent argument must be constant within group
			ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				Arg::Gds(isc_argmustbe_const_within_group) <<
				((type == TYPE_PERCENTILE_CONT) ? Arg::Str("PERCENTILE_CONT") : Arg::Str("PERCENTILE_DISC")));
		}
	}

	return invalid;
}

string PercentileAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);

	return "PercentileAggNode";
}

void PercentileAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	impure->vlu_desc.dsc_dtype = 0;
	impure->vlux_count = 0;

	PercentileImpure* percentileImpure = request->getImpure<PercentileImpure>(percentileImpureOffset);
	percentileImpure->vlux_count = 0;
	percentileImpure->rn = 0;
	percentileImpure->crn = 0;
	percentileImpure->frn = 0;
}

bool PercentileAggNode::aggPass(thread_db* tdbb, Request* request) const
{
	dsc* percenteDesc = nullptr;
	percenteDesc = EVL_expr(tdbb, request, arg);
	if (!percenteDesc)
		return false;

	dsc* desc = nullptr;
	desc = EVL_expr(tdbb, request, valueArg);
	if (!desc)
		return false;

	PercentileImpure* percentileImpure = request->getImpure<PercentileImpure>(percentileImpureOffset);
	if (percentileImpure->vlux_count++ == 0)		// first call to aggPass()
	{
		if ((type == TYPE_PERCENTILE_CONT) && !desc->isNumeric())
			ERRD_post(Arg::Gds(isc_argmustbe_numeric_function) << Arg::Str("PERCENTILE_CONT"));

		if (desc->isBlob())
			ERRD_post(Arg::Gds(isc_blobnotsup) << Arg::Str("ORDER BY"));

		const auto percentileValue = MOV_get_double(tdbb, percenteDesc);
		if ((percentileValue < 0) || (percentileValue > 1))
		{
			if (type == TYPE_PERCENTILE_DISC)
				ERRD_post(Arg::Gds(isc_sysf_argmustbe_range_inc0_1) << Arg::Str("PERCENTILE_DISC"));
			else
				ERRD_post(Arg::Gds(isc_sysf_argmustbe_range_inc0_1) << Arg::Str("PERCENTILE_CONT"));
		}

		percentileImpure->percentile = percentileValue;
	}

	if (sort)
	{
		fb_assert(asb);
		// "Put" the value to sort.
		impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		UCHAR* data;
		asbImpure->iasb_sort->put(tdbb, reinterpret_cast<ULONG**>(&data));

		MOVE_CLEAR(data, asb->length);

		auto descOrder = asb->descOrder.begin();
		auto keyItem = asb->keyItems.begin();

		for (auto& nodeOrder : sort->expressions)
		{
			dsc toDesc = *(descOrder++);
			toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
			if (const auto fromDsc = EVL_expr(tdbb, request, nodeOrder))
			{
				if (IS_INTL_DATA(fromDsc))
				{
					INTL_string_to_key(tdbb, INTL_TEXT_TO_INDEX(fromDsc->getTextType()),
						fromDsc, &toDesc, INTL_KEY_UNIQUE);
				}
				else
					MOV_move(tdbb, fromDsc, &toDesc);
			}
			else
				*(data + keyItem->getSkdOffset()) = TRUE;

			// The first key for NULLS FIRST/LAST, the second key for the sorter
			keyItem += 2;
		}

		dsc toDesc = asb->desc;
		toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
		MOV_move(tdbb, desc, &toDesc);

		return true;
	}

	return true;
}

void PercentileAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	PercentileImpure* percentileImpure = request->getImpure<PercentileImpure>(percentileImpureOffset);

	if (type == TYPE_PERCENTILE_DISC)
	{
		if (impure->vlux_count++ == 0)
		{
			// calculate only ones
			percentileImpure->rn = percentileImpure->percentile * percentileImpure->vlux_count;
			percentileImpure->crn = MAX(static_cast<SINT64>(ceil(percentileImpure->rn)), 1);
		}

		if (impure->vlux_count == percentileImpure->crn)
			EVL_make_value(tdbb, desc, impure);

	}
	else
	{
		if (impure->vlux_count++ == 0)
		{
			// calculate only ones
			percentileImpure->rn = 1 + percentileImpure->percentile * (percentileImpure->vlux_count - 1);
			percentileImpure->crn = static_cast<SINT64>(ceil(percentileImpure->rn));
			percentileImpure->frn = static_cast<SINT64>(floor(percentileImpure->rn));

			if (desc->isDecOrInt128())
			{
				DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
				Firebird::Decimal128 d128;
				d128.set(0, decSt, 0);
				impure->make_decimal128(d128);
			}
			else
				impure->make_double(0);
		}

		if (percentileImpure->crn == percentileImpure->frn)
		{
			if (impure->vlux_count == percentileImpure->frn)
			{
				if (desc->isDecOrInt128())
				{
					const auto value = MOV_get_dec128(tdbb, desc);
					impure->make_decimal128(value);
				}
				else
				{
					const auto value = MOV_get_double(tdbb, desc);
					impure->make_double(value);
				}
			}
		}
		else
		{
			if (impure->vlux_count == percentileImpure->frn)
			{
				if (desc->isDecOrInt128())
				{
					DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
					const auto value = MOV_get_dec128(tdbb, desc);
					Firebird::Decimal128 d128;
					d128.set(percentileImpure->crn - percentileImpure->rn, decSt);
					const auto part = impure->vlu_misc.vlu_dec128.add(decSt, value.mul(decSt, d128));
					impure->make_decimal128(part);
				}
				else
				{
					const auto value = MOV_get_double(tdbb, desc);
					impure->vlu_misc.vlu_double += value * (percentileImpure->crn - percentileImpure->rn);
				}
			}

			if (impure->vlux_count == percentileImpure->crn)
			{
				if (desc->isDecOrInt128())
				{
					DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
					const auto value = MOV_get_dec128(tdbb, desc);
					Firebird::Decimal128 d128;
					d128.set(percentileImpure->rn - percentileImpure->frn, decSt);
					const auto part = impure->vlu_misc.vlu_dec128.add(decSt, value.mul(decSt, d128));
					impure->make_decimal128(part);
				}
				else
				{
					const auto value = MOV_get_double(tdbb, desc);
					impure->vlu_misc.vlu_double += value * (percentileImpure->rn - percentileImpure->frn);
				}
			}
		}
	}
}

dsc* PercentileAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlux_count || !impure->vlu_desc.dsc_dtype)
		return nullptr;

	return &impure->vlu_desc;
}

AggNode* PercentileAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	PercentileAggNode* node = FB_NEW_POOL(dsqlScratch->getPool()) PercentileAggNode(
		dsqlScratch->getPool(), type, doDsqlPass(dsqlScratch, arg),
		doDsqlPass(dsqlScratch, dsqlOrderClause));

	PASS1_set_parameter_type(dsqlScratch, node->arg,
		[&](dsc* desc) { desc->makeDouble(); },
		false);

	// The value argument is the same node as the WITHIN GROUP sort expression
	// (aliased in the constructor). Passing it along with the order clause would
	// leave it as the very node emitted by GEN_sort, so genBlr() would write the
	// same sub-select context twice into the BLR and it would fail to parse with
	// isc_ctxinuse. Pass it separately to get a distinct node with its own context.
	node->valueArg = doDsqlPass(dsqlScratch, valueArg);

	return node;
}

//--------------------


static AggNode::RegisterFactory1<RankAggNode, RankAggNode::RankType> rankAggInfo(
	"RANK_AGG", RankAggNode::TYPE_RANK);
static AggNode::RegisterFactory1<RankAggNode, RankAggNode::RankType> denseRankAggInfo(
	"DENSE_RANK_AGG", RankAggNode::TYPE_DENSE_RANK);
static AggNode::RegisterFactory1<RankAggNode, RankAggNode::RankType> percentRankAggInfo(
	"PERCENT_RANK_AGG", RankAggNode::TYPE_PERCENT_RANK);
static AggNode::RegisterFactory1<RankAggNode, RankAggNode::RankType> cumeDistAggInfo(
	"CUME_DIST_AGG", RankAggNode::TYPE_CUME_DIST);

AggNode::RegisterFactory1<RankAggNode, RankAggNode::RankType>& getRankAggInfo(RankAggNode::RankType type)
{
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
			return rankAggInfo;

		case RankAggNode::TYPE_DENSE_RANK:
			return denseRankAggInfo;

		case RankAggNode::TYPE_PERCENT_RANK:
			return percentRankAggInfo;

		case RankAggNode::TYPE_CUME_DIST:
		default:
			return cumeDistAggInfo;
	}
}

const char* getRankAggName(RankAggNode::RankType type)
{
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
			return "RANK";

		case RankAggNode::TYPE_DENSE_RANK:
			return "DENSE_RANK";

		case RankAggNode::TYPE_PERCENT_RANK:
			return "PERCENT_RANK";

		case RankAggNode::TYPE_CUME_DIST:
		default:
			return "CUME_DIST";
	}
}

RankAggNode::RankAggNode(MemoryPool& pool, RankType aType,
	ValueListNode* aArgList, ValueListNode* aOrderClause)
	: AggNode(pool,
		getRankAggInfo(aType),
		false, false, nullptr),
	type(aType),
	valueListArg(aArgList),
	dsqlOrderClause(aOrderClause)
{

}

void RankAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count)
{
	valueListArg = PAR_args(tdbb, csb, count, count);

	if (csb->csb_blr_reader.peekByte() == blr_within_group_order)
	{
		csb->csb_blr_reader.getByte(); // skip blr_within_group_order
		if (const auto count = csb->csb_blr_reader.getByte())
			sort = PAR_sort_internal(tdbb, csb, true, count);
	}
}

bool RankAggNode::dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const
{
	if (!AggNode::dsqlMatch(dsqlScratch, other, ignoreMapCast))
		return false;

	const RankAggNode* o = nodeAs<RankAggNode>(other);
	fb_assert(o);
	return PASS1_node_match(dsqlScratch, dsqlOrderClause, o->dsqlOrderClause, ignoreMapCast);
}

void RankAggNode::make(DsqlCompilerScratch* /*dsqlScratch*/, dsc* desc)
{
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
		case RankAggNode::TYPE_DENSE_RANK:
			desc->makeInt64(0);
			break;

		default:
			desc->makeDouble();
			break;
	}
}

void RankAggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	AggNode::genBlr(dsqlScratch);

	if (dsqlOrderClause)
		GEN_sort(dsqlScratch, blr_within_group_order, dsqlOrderClause);
}

void RankAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
		case RankAggNode::TYPE_DENSE_RANK:
			desc->makeInt64(0);
			break;

		default:
			desc->makeDouble();
			break;
	}
}

void RankAggNode::makeSortDesc(thread_db*, CompilerScratch*, dsc* desc)
{
	desc->makeInt64(0);
}

ValueExprNode* RankAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	RankAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) RankAggNode(*tdbb->getDefaultPool(), type);

	node->nodScale = nodScale;
	node->valueListArg = copier.copy(tdbb, valueListArg);
	node->sort = sort->copy(tdbb, copier);

	return node;
}

AggNode* RankAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	// impure area for calculate
	impureArgsOffset = csb->allocImpure<impure_value_ex>();
	m_impureOrder = csb->allocImpure<Impure>();

	return this;
}

string RankAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);
	NODE_PRINT(printer, valueListArg);

	return "RankAggNode";
}

bool RankAggNode::dsqlInvalidReferenceFinder(InvalidReferenceFinder& visitor)
{
	bool invalid = false;

	if (!visitor.insideOwnMap)
	{
		// We are not in an aggregate from the same scope_level so
		// check for valid fields inside this aggregate
		invalid |= ExprNode::dsqlInvalidReferenceFinder(visitor);
	}

	if (!visitor.insideHigherMap)
	{
		NodeRefsHolder holder(visitor.dsqlScratch->getPool());
		getChildren(holder, true);

		for (auto i : holder.refs)
		{
			// If there's another aggregate with the same scope_level or
			// an higher one then it's a invalid aggregate, because
			// aggregate-functions from the same context can't
			// be part of each other.
			if (Aggregate2Finder::find(visitor.dsqlScratch->getPool(), visitor.context->ctx_scope_level,
				FIELD_MATCH_TYPE_EQUAL, false, *i))
			{
				// Nested aggregate functions are not allowed
				ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
					Arg::Gds(isc_dsql_agg_nested_err));
			}
		}

		if (visitor.visit(**holder.refs.begin()))
		{
			// The percent argument must be constant within group
			ERRD_post(Arg::Gds(isc_sqlerr) << Arg::Num(-104) <<
				Arg::Gds(isc_argmustbe_const_within_group) <<
				Arg::Str(getRankAggName(type)));
		}
	}

	return invalid;
}

int RankAggNode::lookForChange(thread_db* tdbb, Request* request, UCHAR* data, impure_value* values) const
{
	unsigned cnt = 0;
	for (auto desc : asb->descOrder)
	{
		int sortDirection = 1;
		int nullsPlacement = 1;

		const unsigned index = cnt++;

		if (sort->direction[index] == ORDER_DESC)
			sortDirection = -1;

		if (sort->getEffectiveNullOrder(index) == NULLS_LAST)
			nullsPlacement = -1;

		desc.dsc_address = data + (IPTR) desc.dsc_address;

		impure_value* const vtemp = &values[index];

		int n = 0;

		if (!vtemp->vlu_desc.dsc_address)
			return 1 * nullsPlacement;
		else if ((n = MOV_compare(tdbb, &desc, &vtemp->vlu_desc)) != 0)
			return n * sortDirection;
	}

	return 0;
}

void RankAggNode::cacheValues(thread_db* tdbb, Request* request, UCHAR* data, impure_value* values) const
{
	unsigned cnt = 0;
	for (auto desc : asb->descOrder)
	{
		const unsigned index = cnt++;

		desc.dsc_address = data + (IPTR) desc.dsc_address;

		EVL_make_value(tdbb, &desc, &values[index]);
	}
}

void RankAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	Impure* const impureOrder = request->getImpure<Impure>(m_impureOrder);
	impureOrder->vlux_count = 0;
	impureOrder->vlux_rank = 0;
	impureOrder->vlux_dense_rank = 0;

	const unsigned impureCount = sort ? sort->expressions.getCount() : 0;
	if (!impureOrder->orderValues && impureCount)
	{
		impureOrder->orderValues = FB_NEW_POOL(*tdbb->getDefaultPool()) impure_value[impureCount];
		memset(impureOrder->orderValues, 0, sizeof(impure_value) * impureCount);
	}

	impure_value_ex* const impure = request->getImpure<impure_value_ex>(impureOffset);
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
		case RankAggNode::TYPE_DENSE_RANK:
			impure->make_int64(1);
			break;

		default:
			impure->make_double(1);
			break;
	}
	impure->vlux_count = 1;

	impure_value_ex* const impureArgs = request->getImpure<impure_value_ex>(impureArgsOffset);
	impureArgs->vlu_desc.dsc_dtype = dtype_unknown;
	impureArgs->vlux_count = 0;
}

void RankAggNode::aggFinish(thread_db* tdbb, Request* request) const
{
	AggNode::aggFinish(tdbb, request);
	Impure* const impureOrder = request->getImpure<Impure>(m_impureOrder);
	if (impureOrder->orderValues)
	{
		delete[] impureOrder->orderValues;
		impureOrder->orderValues = nullptr;
	}
}

bool RankAggNode::aggPass(thread_db* tdbb, Request* request) const
{
	// Put function argument to sort
	impure_value_ex* const impure = request->getImpure<impure_value_ex>(impureOffset);
	if (impure->vlux_count == 1 && sort)		// first call to aggPass()
	{
		if (valueListArg->items.getCount() != sort->expressions.getCount())
			ERRD_post(Arg::Gds(isc_hypfun_args_non_equal_sort_item) << Arg::Str(getRankAggName(type)));

		NestConst<ValueExprNode> findArg = MAKE_const_sint64(1, 0);
		dsc* const findValueDesc = EVL_expr(tdbb, request, findArg);
		if (!findValueDesc)
			return false;

		fb_assert(asb);
		// "Put" the value to sort.
		impure_agg_sort* const asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		UCHAR* data = nullptr;
		asbImpure->iasb_sort->put(tdbb, reinterpret_cast<ULONG**>(&data));

		MOVE_CLEAR(data, asb->length);

		auto descOrder = asb->descOrder.begin();
		auto keyItem = asb->keyItems.begin();

		for (auto& nodeArg : valueListArg->items)
		{
			dsc toDesc = *(descOrder++);
			toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
			if (const auto fromDsc = EVL_expr(tdbb, request, nodeArg))
			{
				if (IS_INTL_DATA(fromDsc))
				{
					INTL_string_to_key(tdbb, INTL_TEXT_TO_INDEX(fromDsc->getTextType()),
						fromDsc, &toDesc, INTL_KEY_UNIQUE);
				}
				else
					MOV_move(tdbb, fromDsc, &toDesc);
			}
			else
				*(data + keyItem->getSkdOffset()) = TRUE;

			// The first key for NULLS FIRST/LAST, the second key for the sorter
			keyItem += 2;
		}

		dsc toDesc = asb->desc;
		toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
		MOV_move(tdbb, findValueDesc, &toDesc);
	}

	// Put WITHIN GROUP arguments to sort
	NestConst<ValueExprNode> otherArg = MAKE_const_sint64(0, 0);
	dsc* const desc = EVL_expr(tdbb, request, otherArg);
	if (!desc)
		return false;

	if (sort)
	{
		impure->vlux_count++;

		fb_assert(asb);
		// "Put" the value to sort.
		impure_agg_sort* asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		UCHAR* data = nullptr;
		asbImpure->iasb_sort->put(tdbb, reinterpret_cast<ULONG**>(&data));

		MOVE_CLEAR(data, asb->length);

		auto descOrder = asb->descOrder.begin();
		auto keyItem = asb->keyItems.begin();

		for (auto& nodeOrder : sort->expressions)
		{
			dsc toDesc = *(descOrder++);
			toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
			if (const auto fromDsc = EVL_expr(tdbb, request, nodeOrder))
			{
				if (IS_INTL_DATA(fromDsc))
				{
					INTL_string_to_key(tdbb, INTL_TEXT_TO_INDEX(fromDsc->getTextType()),
						fromDsc, &toDesc, INTL_KEY_UNIQUE);
				}
				else
					MOV_move(tdbb, fromDsc, &toDesc);
			}
			else
				*(data + keyItem->getSkdOffset()) = TRUE;

			// The first key for NULLS FIRST/LAST, the second key for the sorter
			keyItem += 2;
		}

		dsc toDesc = asb->desc;
		toDesc.dsc_address = data + (IPTR) toDesc.dsc_address;
		MOV_move(tdbb, desc, &toDesc);

		return true;
	}

	return true;
}

dsc* RankAggNode::execute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* const impure = request->getImpure<impure_value_ex>(impureOffset);

	impure_value_ex* const argsImpure = request->getImpure<impure_value_ex>(impureArgsOffset);

	if (sort)
	{
		Impure* const impureOrder = request->getImpure<Impure>(m_impureOrder);

		impure_agg_sort* const asbImpure = request->getImpure<impure_agg_sort>(asb->impure);
		dsc desc = asb->desc;

		// Sort the values already "put" to sort.
		asbImpure->iasb_sort->sort(tdbb);

		// Now get the sorted/projected values and compute the aggregate.
		bool found = false;
		while (true)
		{
			UCHAR* data = nullptr;
			asbImpure->iasb_sort->get(tdbb, reinterpret_cast<ULONG**>(&data));

			if (!data)
			{
				// We are done, close the sort.
				delete asbImpure->iasb_sort;
				asbImpure->iasb_sort = nullptr;
				break;
			}

			if (impureOrder->vlux_count++ == 0)
			{
				impureOrder->vlux_dense_rank = 1;
				impureOrder->vlux_rank = 1;
				cacheValues(tdbb, request, data, impureOrder->orderValues);
			}
			else if (lookForChange(tdbb, request, data, impureOrder->orderValues))
			{
				impureOrder->vlux_dense_rank++;
				impureOrder->vlux_rank = impureOrder->vlux_count;
				cacheValues(tdbb, request, data, impureOrder->orderValues);
				found = false;
			}

			desc.dsc_address = data + (IPTR) asb->desc.dsc_address;
			EVL_make_value(tdbb, &desc, argsImpure);
			found = found || (argsImpure->vlu_misc.vlu_int64 == 1);

			if (found)
				aggPass(tdbb, request, &desc);
		}
	}

	return aggExecute(tdbb, request);
}

void RankAggNode::aggPass(thread_db* tdbb, Request* request, dsc* /* desc */) const
{
	impure_value_ex* const impure = request->getImpure<impure_value_ex>(impureOffset);
	Impure* const impureOrder = request->getImpure<Impure>(m_impureOrder);
	switch (type)
	{
		case RankAggNode::TYPE_RANK:
			impure->make_int64(impureOrder->vlux_rank);
			break;

		case RankAggNode::TYPE_DENSE_RANK:
			impure->make_int64(impureOrder->vlux_dense_rank);
			break;

		case RankAggNode::TYPE_PERCENT_RANK:
			impure->make_double(impureOrder->vlux_rank - 1);
			break;

		case RankAggNode::TYPE_CUME_DIST:
			impure->make_double(impureOrder->vlux_count);
			break;

		default:
			fb_assert(false);
			break;
	}
}

dsc* RankAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* const impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlux_count || impure->vlu_desc.isUnknown())
		return nullptr;

	if (type == RankAggNode::TYPE_PERCENT_RANK)
	{
		const double percent_rank = (impure->vlux_count > 1) ? impure->vlu_misc.vlu_double / (impure->vlux_count - 1) : 0;
		impure->make_double(percent_rank);
	}

	if (type == RankAggNode::TYPE_CUME_DIST)
	{
		const double percent_rank = impure->vlu_misc.vlu_double / impure->vlux_count;
		impure->make_double(percent_rank);
	}

	return &impure->vlu_desc;
}

AggNode* RankAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	AggNode* node = FB_NEW_POOL(dsqlScratch->getPool()) RankAggNode(dsqlScratch->getPool(), type,
		doDsqlPass(dsqlScratch, valueListArg),
		doDsqlPass(dsqlScratch, dsqlOrderClause));

	return node;
}

//--------------------


bool AggregateState::init(const AggNode& node)
{
	fb_assert(!m_node);
	m_node = node.getIndependentAgg();
	if (!m_node)
		return false;

	m_value.vlux_count = 0;
	m_value.minPrefix = m_value.maxPrefix = 0;
	m_node->initState(m_value);
	return true;
}

void AggregateState::pass(thread_db* tdbb, Request* request)
{
	fb_assert(m_node);
	// FILTER is part of the argument expression, including for COUNT(*).
	accumulate(tdbb, m_node->arg ? EVL_expr(tdbb, request, m_node->arg) : nullptr);
}

void AggregateState::accumulate(thread_db* tdbb, const dsc* value)
{
	fb_assert(m_node);
	if (value || !m_node->arg)
		m_node->addValue(tdbb, m_value, value);
}

bool AggregateState::merge(thread_db* tdbb, const AggregateState& source)
{
	// Node identity covers the argument, FILTER, dialect, type and scale.
	if (!m_node || m_node != source.m_node || this == &source || !m_node->supportsMerge())
		return false;

	m_node->mergeStates(tdbb, m_value, source.m_value);
	return true;
}

void AggregateState::storePartial(UCHAR* dest) const
{
	fb_assert(m_node && m_node->supportsPartial());
	Partial partial = {};
	partial.count = m_value.vlux_count;
	partial.minPrefix = m_value.minPrefix;
	partial.maxPrefix = m_value.maxPrefix;

	// COUNT stores its counter in the value even when vlux_count is zero.
	const auto& desc = m_value.vlu_desc;
	if (desc.dsc_dtype)
	{
		if (desc.dsc_length > sizeof(partial.value))
			fatal_exception::raise("Aggregate value exceeds partial state capacity");

		partial.dtype = desc.dsc_dtype;
		partial.scale = desc.dsc_scale;
		partial.length = desc.dsc_length;
		partial.subType = desc.dsc_sub_type;
		memcpy(partial.value, desc.dsc_address, partial.length);
	}

	memcpy(dest, &partial, sizeof(partial));
}

void AggregateState::mergePartial(thread_db* tdbb, const UCHAR* src)
{
	fb_assert(m_node && m_node->supportsPartial());
	Partial partial;
	memcpy(&partial, src, sizeof(partial));

	// Restore the descriptor in aligned local storage, never in the record buffer.
	Value state = {};
	state.vlux_count = partial.count;
	state.minPrefix = partial.minPrefix;
	state.maxPrefix = partial.maxPrefix;
	if (partial.dtype)
	{
		auto& desc = state.vlu_desc;
		desc.dsc_dtype = partial.dtype;
		desc.dsc_scale = partial.scale;
		desc.dsc_length = partial.length;
		desc.dsc_sub_type = partial.subType;
		desc.dsc_address = reinterpret_cast<UCHAR*>(&state.vlu_misc);
		memcpy(desc.dsc_address, partial.value, partial.length);
	}

	m_node->mergeStates(tdbb, m_value, state);
}

dsc* AggregateState::result(impure_value& temp)
{
	fb_assert(m_node);
	return m_node->getResult(m_value, temp);
}

void AggregateState::finish()
{
	// Fixed-size states own no external resources, even on an aborted group.
	m_node = nullptr;
	m_value.vlu_desc.clear();
}


static SINT64 addCounts(SINT64 left, SINT64 right)
{
	fb_assert(left >= 0 && right >= 0);
	if (left > MAX_SINT64 - right)
		ERR_post(Arg::Gds(isc_exception_integer_overflow));

	return left + right;
}

void StatefulAggNode::addToTotal(thread_db* tdbb, impure_value_ex& state, const dsc* value,
	SINT64 count) const
{
	const auto total = addCounts(state.vlux_count, count);
	ArithmeticNode::add(tdbb, value, &state.vlu_desc, &state, blr_add, dialect1, nodScale, nodFlags);
	state.vlux_count = total;
}

dsc* StatefulAggNode::getResult(impure_value_ex& state, impure_value& /*temp*/) const
{
	return state.vlux_count ? &state.vlu_desc : nullptr;
}


//--------------------


static RegisterNode<CountAggNode> regCountAggNodeLegacy({blr_agg_count});

static AggNode::Register<CountAggNode> countAggInfo("COUNT", blr_agg_count2, blr_agg_count_distinct);

CountAggNode::CountAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg)
	: StatefulAggNode(pool, countAggInfo, aDistinct, aDialect1, aArg)
{
}

DmlNode* CountAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp)
{
	CountAggNode* node = FB_NEW_POOL(pool) CountAggNode(pool,
		(blrOp == blr_agg_count_distinct),
		(csb->blrVersion == 4));

	if (blrOp != blr_agg_count)
		node->arg = PAR_parse_value(tdbb, csb);

	return node;
}

void CountAggNode::make(DsqlCompilerScratch* /*dsqlScratch*/, dsc* desc)
{
	if (dialect1)
		desc->makeLong(0);
	else
		desc->makeInt64(0);
}

void CountAggNode::genBlr(DsqlCompilerScratch* dsqlScratch)
{
	if (arg)
		AggNode::genBlr(dsqlScratch);
	else
		dsqlScratch->appendUChar(blr_agg_count);
}

void CountAggNode::getDesc(thread_db* /*tdbb*/, CompilerScratch* /*csb*/, dsc* desc)
{
	if (dialect1)
		desc->makeLong(0);
	else
		desc->makeInt64(0);
}

ValueExprNode* CountAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	CountAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) CountAggNode(*tdbb->getDefaultPool(),
		distinct, dialect1);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

string CountAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);
	return "CountAggNode";
}

//// TODO: Improve count(*) in local tables.
const StatefulAggNode* CountAggNode::getIndependentAgg() const
{
	return !distinct && !sort && !dialect1 ? this : nullptr;
}

bool CountAggNode::supportsMerge() const
{
	return getIndependentAgg() != nullptr;
}

void CountAggNode::initState(impure_value_ex& state) const
{
	state.make_int64(0);
}

void CountAggNode::addValue(thread_db* /*tdbb*/, State& state, const dsc* /*value*/) const
{
	state.vlu_misc.vlu_int64 = addCounts(state.vlu_misc.vlu_int64, 1);
}

void CountAggNode::mergeStates(thread_db* /*tdbb*/, State& target, const State& source) const
{
	target.vlu_misc.vlu_int64 = addCounts(target.vlu_misc.vlu_int64, source.vlu_misc.vlu_int64);
}

dsc* CountAggNode::getResult(impure_value_ex& state, impure_value& /*temp*/) const
{
	return &state.vlu_desc;
}

void CountAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);
	initState(*request->getImpure<impure_value_ex>(impureOffset));
}

void CountAggNode::aggPass(thread_db* /*tdbb*/, Request* request, dsc* /*desc*/) const
{
	auto& value = request->getImpure<impure_value_ex>(impureOffset)->vlu_misc;
	if (dialect1)
		++value.vlu_long;
	else
		value.vlu_int64 = addCounts(value.vlu_int64, 1);
}

bool CountAggNode::supportsAggRemove(bool /*ignoreOrder*/) const
{
	return !distinct;
}

void CountAggNode::aggRemove(thread_db* /*tdbb*/, Request* request, dsc* /*desc*/) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (dialect1)
		--impure->vlu_misc.vlu_long;
	else
		--impure->vlu_misc.vlu_int64;
}

dsc* CountAggNode::aggExecute(thread_db* /*tdbb*/, Request* request) const
{
	auto& desc = request->getImpure<impure_value_ex>(impureOffset)->vlu_desc;
	return desc.dsc_dtype ? &desc : nullptr;
}

AggNode* CountAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) CountAggNode(dsqlScratch->getPool(), distinct, dialect1,
		doDsqlPass(dsqlScratch, arg));
}


//--------------------


static AggNode::Register<SumAggNode> sumAggInfo("SUM", blr_agg_total, blr_agg_total_distinct);

SumAggNode::SumAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg)
	: StatefulAggNode(pool, sumAggInfo, aDistinct, aDialect1, aArg)
{
}

DmlNode* SumAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp)
{
	SumAggNode* node = FB_NEW_POOL(pool) SumAggNode(pool, (blrOp == blr_agg_total_distinct),
		(csb->blrVersion == 4));

	node->arg = PAR_parse_value(tdbb, csb);

	return node;
}

void SumAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	if (DTYPE_IS_DECFLOAT(desc->dsc_dtype))
	{
		desc->dsc_dtype = dtype_dec128;
		desc->dsc_length = sizeof(Decimal128);
	}
	else if (dialect1)
	{
		if (!DTYPE_IS_NUMERIC(desc->dsc_dtype) && !DTYPE_IS_TEXT(desc->dsc_dtype))
		{
			ERRD_post(Arg::Gds(isc_expression_eval_err) <<
					  Arg::Gds(isc_dsql_agg_wrongarg) << Arg::Str("SUM"));
		}
		else if (desc->dsc_dtype == dtype_short)
		{
			desc->dsc_dtype = dtype_long;
			desc->dsc_length = sizeof(SLONG);
		}
		else if (desc->dsc_dtype == dtype_int64)
		{
			desc->dsc_dtype = dtype_double;
			desc->dsc_length = sizeof(double);
		}
		else if (DTYPE_IS_TEXT(desc->dsc_dtype))
		{
			desc->dsc_dtype = dtype_double;
			desc->dsc_length = sizeof(double);
		}
	}
	else
	{
		if (!DTYPE_IS_NUMERIC(desc->dsc_dtype))
		{
			ERRD_post(Arg::Gds(isc_expression_eval_err) <<
					  Arg::Gds(isc_dsql_agg2_wrongarg) << Arg::Str("SUM"));
		}
		else if (desc->dsc_dtype == dtype_int64 || desc->dsc_dtype == dtype_int128)
		{
			desc->dsc_dtype = dtype_int128;
			desc->dsc_length = sizeof(Int128);
		}
		else if (DTYPE_IS_EXACT(desc->dsc_dtype))
		{
			desc->dsc_dtype = dtype_int64;
			desc->dsc_length = sizeof(SINT64);
		}
		else
		{
			desc->dsc_dtype = dtype_double;
			desc->dsc_length = sizeof(double);
		}
	}
}

void SumAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
	m_inputType = desc->dsc_dtype;

	if (DTYPE_IS_DECFLOAT(desc->dsc_dtype))
	{
		desc->dsc_dtype = dtype_dec128;
		desc->dsc_length = sizeof(Decimal128);
		desc->dsc_sub_type = 0;
		desc->dsc_flags = 0;
		nodFlags |= FLAG_DECFLOAT;
		return;
	}

	if (dialect1)
	{
		switch (desc->dsc_dtype)
		{
			case dtype_short:
				desc->dsc_dtype = dtype_long;
				desc->dsc_length = sizeof(SLONG);
				nodScale = desc->dsc_scale;
				desc->dsc_flags = 0;
				return;

			case dtype_unknown:
				desc->dsc_dtype = dtype_unknown;
				desc->dsc_length = 0;
				nodScale = 0;
				desc->dsc_sub_type = 0;
				desc->dsc_flags = 0;
				return;

			case dtype_long:
			case dtype_int64:
			case dtype_real:
			case dtype_double:
			case dtype_text:
			case dtype_cstring:
			case dtype_varying:
				desc->dsc_dtype = DEFAULT_DOUBLE;
				desc->dsc_length = sizeof(double);
				desc->dsc_scale = 0;
				desc->dsc_sub_type = 0;
				desc->dsc_flags = 0;
				nodFlags |= FLAG_DOUBLE;
				return;

			case dtype_sql_time:
			case dtype_sql_date:
			case dtype_timestamp:
			case dtype_quad:
			case dtype_blob:
			case dtype_array:
			case dtype_dbkey:
				break;	// break to error reporting code

			default:
				fb_assert(false);
		}
	}
	else
	{
		switch (desc->dsc_dtype)
		{
			case dtype_short:
			case dtype_long:
				desc->dsc_dtype = dtype_int64;
				desc->dsc_length = sizeof(SINT64);
				nodScale = desc->dsc_scale;
				desc->dsc_flags = 0;
				return;

			case dtype_int64:
			case dtype_int128:
				desc->dsc_dtype = dtype_int128;
				desc->dsc_length = sizeof(Int128);
				desc->dsc_flags = 0;
				nodScale = desc->dsc_scale;
				nodFlags |= FLAG_INT128;
				return;

			case dtype_unknown:
				desc->dsc_dtype = dtype_unknown;
				desc->dsc_length = 0;
				nodScale = 0;
				desc->dsc_sub_type = 0;
				desc->dsc_flags = 0;
				return;

			case dtype_real:
			case dtype_double:
			case dtype_text:
			case dtype_cstring:
			case dtype_varying:
				desc->dsc_dtype = DEFAULT_DOUBLE;
				desc->dsc_length = sizeof(double);
				desc->dsc_scale = 0;
				desc->dsc_sub_type = 0;
				desc->dsc_flags = 0;
				nodFlags |= FLAG_DOUBLE;
				return;

			case dtype_sql_time:
			case dtype_sql_date:
			case dtype_timestamp:
			case dtype_quad:
			case dtype_blob:
			case dtype_array:
			case dtype_dbkey:
				break;	// break to error reporting code

			default:
				fb_assert(false);
		}
	}

	if (desc->dsc_dtype == dtype_quad)
		IBERROR(224);	// msg 224 quad word arithmetic not supported

	ERR_post(Arg::Gds(isc_datype_notsup));	// data type not supported for arithmetic
}

ValueExprNode* SumAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	SumAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) SumAggNode(*tdbb->getDefaultPool(),
		distinct, dialect1);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

string SumAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);
	return "SumAggNode";
}

const StatefulAggNode* SumAggNode::getIndependentAgg() const
{
	const bool supported = DTYPE_IS_EXACT(m_inputType) || DTYPE_IS_APPROX(m_inputType);
	return supported && !distinct && !sort && !dialect1 ? this : nullptr;
}

bool SumAggNode::supportsRollup() const
{
	// An INT128 input has no wider accumulator. A new subtotal order
	// can introduce or hide an intermediate overflow.
	return m_inputType != dtype_int128;
}

bool SumAggNode::supportsMerge() const
{
	return DTYPE_IS_EXACT(m_inputType) && supportsRollup() && getIndependentAgg();
}

void SumAggNode::initState(impure_value_ex& state) const
{
	if (dialect1)
		state.make_long(0);
	else
	{
		// The first addition promotes the accumulator when required by the argument type.
		state.make_int64(0, nodScale);
	}
}

void SumAggNode::addValue(thread_db* tdbb, State& state, const dsc* value) const
{
	addToTotal(tdbb, state, value);
	if (!(nodFlags & (FLAG_INT128 | FLAG_DOUBLE)))
	{
		state.minPrefix = MIN(state.minPrefix, state.vlu_misc.vlu_int64);
		state.maxPrefix = MAX(state.maxPrefix, state.vlu_misc.vlu_int64);
	}
}

void SumAggNode::mergeStates(thread_db* tdbb, State& target, const State& source) const
{
	if (!source.vlux_count)
		return;

	if (nodFlags & FLAG_INT128)
	{
		// At most MAX_SINT64 inputs of type BIGINT always fit in INT128.
		addToTotal(tdbb, target, &source.vlu_desc, source.vlux_count);
		return;
	}

	// A partial sum can hide an intermediate overflow, e.g. MAX + (1 - 1).
	// Translate both extremes of the source's running sum before appending it.
	const auto base = target.vlu_misc.vlu_int64;
	if ((base > 0 && source.maxPrefix > MAX_SINT64 - base) ||
		(base < 0 && source.minPrefix < MIN_SINT64 - base))
	{
		ERR_post(Arg::Gds(isc_exception_integer_overflow));
	}

	addToTotal(tdbb, target, &source.vlu_desc, source.vlux_count);
	target.minPrefix = MIN(target.minPrefix, base + source.minPrefix);
	target.maxPrefix = MAX(target.maxPrefix, base + source.maxPrefix);
}

void SumAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);
	initState(*request->getImpure<impure_value_ex>(impureOffset));
}

void SumAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	addToTotal(tdbb, *request->getImpure<impure_value_ex>(impureOffset), desc);
}

bool SumAggNode::supportsAggRemove(bool /*ignoreOrder*/) const
{
	// Approximate numerics are not exactly reversible.
	return !distinct && !dialect1 && !(nodFlags & (FLAG_DOUBLE | FLAG_DECFLOAT));
}

void SumAggNode::aggRemove(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	--impure->vlux_count;

	ArithmeticNode::add(tdbb, desc, &impure->vlu_desc, impure, blr_subtract, dialect1, nodScale, nodFlags);
}

dsc* SumAggNode::aggExecute(thread_db* /*tdbb*/, Request* request) const
{
	auto state = request->getImpure<impure_value_ex>(impureOffset);
	return state->vlux_count ? &state->vlu_desc : nullptr;
}

AggNode* SumAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) SumAggNode(dsqlScratch->getPool(), distinct, dialect1,
		doDsqlPass(dsqlScratch, arg));
}


//--------------------


static AggNode::Register<MaxMinAggNode> maxAggInfo("MAX", blr_agg_max);
static AggNode::Register<MaxMinAggNode> minAggInfo("MIN", blr_agg_min);

MaxMinAggNode::MaxMinAggNode(MemoryPool& pool, MaxMinType aType, ValueExprNode* aArg)
	: StatefulAggNode(pool, (aType == MaxMinAggNode::TYPE_MAX ? maxAggInfo : minAggInfo), false, false, aArg),
	  type(aType)
{
}

DmlNode* MaxMinAggNode::parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp)
{
	MaxMinAggNode* node = FB_NEW_POOL(pool) MaxMinAggNode(pool,
		(blrOp == blr_agg_max ? TYPE_MAX : TYPE_MIN));
	node->arg = PAR_parse_value(tdbb, csb);
	return node;
}

void MaxMinAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);
}

void MaxMinAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);
	// Keep values with collations, alternate representations (time zones),
	// floating-point exceptions or external storage on the ordinary path.
	m_fixed = desc->isExact() || desc->dsc_dtype == dtype_boolean ||
		desc->dsc_dtype == dtype_sql_date || desc->dsc_dtype == dtype_sql_time ||
		desc->dsc_dtype == dtype_timestamp;
}

ValueExprNode* MaxMinAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	MaxMinAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) MaxMinAggNode(*tdbb->getDefaultPool(),
		type);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

string MaxMinAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);

	return "MaxMinAggNode";
}

// Values passed to a MIN/MAX in a sliding window frame that may still become its result when the
// older ones are removed, in the order they were passed. Each one is better than all the later ones,
// so the first one is the result. Values are removed in the order they were passed, so it costs
// amortized O(1) per value.
class MaxMinAggNode::MonotonicQueue
{
private:
	struct Entry
	{
		FB_UINT64 number;
		impure_value value;
	};

private:
	// Memory limit of the queue. Above it, the queue is given up and the window aggregates again.
	static constexpr FB_SIZE_T MAX_MEMORY = 4 * 1024 * 1024;

public:
	explicit MonotonicQueue(MemoryPool& aPool)
		: pool(aPool),
		  entries(aPool)
	{
	}

	~MonotonicQueue()
	{
		clear();
	}

public:
	void clear()
	{
		for (auto i = head; i < entries.getCount(); ++i)
			releaseString(entries[i].value);

		entries.clear();
		head = 0;
		passed = removed = 0;
		stringBytes = 0;
	}

	bool isEmpty() const
	{
		return head == entries.getCount();
	}

	// The descriptor of the first value. Entries move in memory, so it's built here.
	dsc* getFirst()
	{
		fb_assert(!isEmpty());

		Entry& entry = entries[head];

		entry.value.vlu_desc.dsc_address = entry.value.vlu_string ?
			entry.value.vlu_string->str_data : reinterpret_cast<UCHAR*>(&entry.value.vlu_misc);

		return &entry.value.vlu_desc;
	}

	// Returns false when the memory used passed the limit. The queue is still consistent.
	bool pass(thread_db* tdbb, const dsc* desc, MaxMinType type)
	{
		// Remove the values that cannot become the result anymore.
		while (!isEmpty())
		{
			Entry& last = entries.back();

			dsc lastDesc = last.value.vlu_desc;
			lastDesc.dsc_address = last.value.vlu_string ?
				last.value.vlu_string->str_data : reinterpret_cast<UCHAR*>(&last.value.vlu_misc);

			const int result = MOV_compare(tdbb, desc, &lastDesc);

			if (!((type == TYPE_MAX && result > 0) || (type == TYPE_MIN && result < 0)))
				break;

			releaseString(last.value);
			entries.shrink(entries.getCount() - 1);
		}

		// Reclaim the space of the removed entries.
		if (head >= 64 && head >= entries.getCount() / 2)
		{
			entries.removeCount(0, head);
			head = 0;
		}

		Entry& entry = entries.add();
		entry.number = passed++;
		EVL_make_value(tdbb, desc, &entry.value, &pool);

		if (entry.value.vlu_string)
			stringBytes += sizeof(VaryingString) + entry.value.vlu_string->str_length;

		return entries.getCapacity() * sizeof(Entry) + stringBytes <= MAX_MEMORY;
	}

	void remove()
	{
		if (!isEmpty() && entries[head].number == removed)
		{
			releaseString(entries[head].value);
			++head;
		}

		++removed;
	}

private:
	void releaseString(impure_value& value)
	{
		if (value.vlu_string)
		{
			stringBytes -= sizeof(VaryingString) + value.vlu_string->str_length;
			delete value.vlu_string;
			value.vlu_string = nullptr;
		}
	}

private:
	MemoryPool& pool;
	Array<Entry> entries;
	FB_SIZE_T stringBytes = 0;
	FB_SIZE_T head = 0;
	FB_UINT64 passed = 0;
	FB_UINT64 removed = 0;
};

void MaxMinAggNode::prepareAggRemove(CompilerScratch* csb)
{
	if (!queueImpure)
		queueImpure = csb->allocImpure<QueueImpure>();
}

const StatefulAggNode* MaxMinAggNode::getIndependentAgg() const
{
	return m_fixed && !distinct && !sort && !indexed && !queueImpure ? this : nullptr;
}

bool MaxMinAggNode::supportsMerge() const
{
	return getIndependentAgg() != nullptr;
}

void MaxMinAggNode::initState(impure_value_ex& state) const
{
	state.vlu_desc.dsc_dtype = 0;
}

void MaxMinAggNode::addValue(thread_db* tdbb, State& state, const dsc* value) const
{
	consider(tdbb, state, value);
	state.vlux_count = 1;	// Only presence matters for MIN/MAX.
}

void MaxMinAggNode::mergeStates(thread_db* tdbb, State& target, const State& source) const
{
	if (source.vlux_count)
		addValue(tdbb, target, &source.vlu_desc);
}

void MaxMinAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);
	initState(*request->getImpure<impure_value_ex>(impureOffset));

	if (queueImpure)
	{
		const auto queueImpureValue = request->getImpure<QueueImpure>(queueImpure);

		if (queueImpureValue->queue)
			queueImpureValue->queue->clear();
		else if (!queueImpureValue->disabled)
		{
			queueImpureValue->queue = FB_NEW_POOL(*tdbb->getDefaultPool())
				MonotonicQueue(*tdbb->getDefaultPool());
		}
	}
}

void MaxMinAggNode::aggFinish(thread_db* tdbb, Request* request) const
{
	AggNode::aggFinish(tdbb, request);

	if (queueImpure)
	{
		const auto queueImpureValue = request->getImpure<QueueImpure>(queueImpure);
		delete queueImpureValue->queue;
		queueImpureValue->queue = nullptr;
		queueImpureValue->disabled = false;
	}
}

bool MaxMinAggNode::isAggRemoveAvailable(Request* request) const
{
	return !queueImpure || !request->getImpure<QueueImpure>(queueImpure)->disabled;
}

void MaxMinAggNode::aggRemove(thread_db* /*tdbb*/, Request* request, dsc* /*desc*/) const
{
	fb_assert(queueImpure);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	--impure->vlux_count;

	const auto queue = request->getImpure<QueueImpure>(queueImpure)->queue;
	fb_assert(queue);
	queue->remove();
}

void MaxMinAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	++impure->vlux_count;

	if (queueImpure)
	{
		const auto queueImpureValue = request->getImpure<QueueImpure>(queueImpure);

		if (const auto queue = queueImpureValue->queue)
		{
			if (!queue->pass(tdbb, desc, type))
			{
				// The queue uses too much memory. Its first value is the result of the values not
				// removed yet, so continue as a plain aggregation and make the caller stop removing.
				EVL_make_value(tdbb, queue->getFirst(), impure);

				delete queue;
				queueImpureValue->queue = nullptr;
				queueImpureValue->disabled = true;
			}

			return;
		}
	}

	consider(tdbb, *impure, desc);
}

void MaxMinAggNode::consider(thread_db* tdbb, impure_value_ex& state, const dsc* value) const
{
	if (!state.vlu_desc.dsc_dtype)
	{
		EVL_make_value(tdbb, value, &state);
		return;
	}

	const int result = MOV_compare(tdbb, value, &state.vlu_desc);
	if ((type == TYPE_MAX && result > 0) || (type == TYPE_MIN && result < 0))
		EVL_make_value(tdbb, value, &state);
}

dsc* MaxMinAggNode::aggExecute(thread_db* /*tdbb*/, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlux_count)
		return NULL;

	if (queueImpure)
	{
		if (const auto queue = request->getImpure<QueueImpure>(queueImpure)->queue)
			return queue->getFirst();
	}

	return &impure->vlu_desc;
}

AggNode* MaxMinAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) MaxMinAggNode(dsqlScratch->getPool(),
		type, doDsqlPass(dsqlScratch, arg));
}

//--------------------

static AggNode::RegisterFactory1<BinAggNode, BinAggNode::BinType> binAndAggInfo(
	"BIN_AND_AGG", BinAggNode::TYPE_BIN_AND);
static AggNode::RegisterFactory1<BinAggNode, BinAggNode::BinType> binOrAggInfo(
	"BIN_OR_AGG", BinAggNode::TYPE_BIN_OR);
static AggNode::RegisterFactory1<BinAggNode, BinAggNode::BinType> binXorAggInfo(
	"BIN_XOR_AGG", BinAggNode::TYPE_BIN_XOR);
static AggNode::RegisterFactory1<BinAggNode, BinAggNode::BinType> binXorDistinctAggInfo(
	"BIN_XOR_DISTINCT_AGG", BinAggNode::TYPE_BIN_XOR_DISTINCT);

BinAggNode::BinAggNode(MemoryPool& pool, BinType aType, ValueExprNode* aArg)
	: AggNode(pool,
		(aType == BinAggNode::TYPE_BIN_AND ? binAndAggInfo :
			aType == BinAggNode::TYPE_BIN_OR ? binOrAggInfo :
			aType == BinAggNode::TYPE_BIN_XOR ? binXorAggInfo : binXorDistinctAggInfo),
		(aType == BinAggNode::TYPE_BIN_XOR_DISTINCT), false, aArg),
	  type(aType)
{
}

void BinAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
}

void BinAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	if (!DTYPE_IS_EXACT(desc->dsc_dtype) || (desc->dsc_scale != 0))
	{
		switch (type)
		{
			case TYPE_BIN_AND:
				ERRD_post(Arg::Gds(isc_expression_eval_err) <<
						Arg::Gds(isc_dsql_agg2_wrongarg) << Arg::Str("BIN_AND_AGG"));
			break;

			case TYPE_BIN_OR:
				ERRD_post(Arg::Gds(isc_expression_eval_err) <<
						Arg::Gds(isc_dsql_agg2_wrongarg) << Arg::Str("BIN_OR_AGG"));
			break;

			case TYPE_BIN_XOR:
			case TYPE_BIN_XOR_DISTINCT:
				ERRD_post(Arg::Gds(isc_expression_eval_err) <<
						Arg::Gds(isc_dsql_agg2_wrongarg) << Arg::Str("BIN_XOR_AGG"));
			break;

			default:
				fb_assert(false);
			break;
		}
	}
}

void BinAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);

	if (desc->is128())
	{
		nodFlags |= FLAG_INT128;
		desc->makeInt128(0);
	}
	else
		desc->makeInt64(0);
}

ValueExprNode* BinAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	BinAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) BinAggNode(*tdbb->getDefaultPool(), type);
	node->arg = copier.copy(tdbb, arg);
	return node;
}

string BinAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);

	return "BinAggNode";
}

void BinAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	SINT64 initValue = 0;
	if (type == TYPE_BIN_AND)
		initValue = -1;

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	if (nodFlags & FLAG_INT128)
	{
		Firebird::Int128 i128;
		i128.set(initValue, 0);
		impure->make_decimal_fixed(i128, 0);
	}
	else
		impure->make_int64(initValue);
}

void BinAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	++impure->vlux_count;
	if (nodFlags & FLAG_INT128)
	{
		const auto value = MOV_get_int128(tdbb, desc, 0);
		switch (type)
		{
			case TYPE_BIN_AND:
				impure->vlu_misc.vlu_int128 &= value;
				break;

			case TYPE_BIN_OR:
				impure->vlu_misc.vlu_int128 |= value;
				break;

			case TYPE_BIN_XOR:
			case TYPE_BIN_XOR_DISTINCT:
				impure->vlu_misc.vlu_int128 ^= value;
				break;
		}
	}
	else
	{
		const auto value = MOV_get_int64(tdbb, desc, 0);
		switch (type)
		{
			case TYPE_BIN_AND:
				impure->vlu_misc.vlu_int64 &= value;
				break;

			case TYPE_BIN_OR:
				impure->vlu_misc.vlu_int64 |= value;
				break;

			case TYPE_BIN_XOR:
			case TYPE_BIN_XOR_DISTINCT:
				impure->vlu_misc.vlu_int64 ^= value;
				break;
		}
    }
}

dsc* BinAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlux_count)
		return nullptr;

	return &impure->vlu_desc;
}

AggNode* BinAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) BinAggNode(dsqlScratch->getPool(),
		type, doDsqlPass(dsqlScratch, arg));
}

//--------------------


static AggNode::RegisterFactory1<StdDevAggNode, StdDevAggNode::StdDevType> stdDevSampAggInfo(
	"STDDEV_SAMP", StdDevAggNode::TYPE_STDDEV_SAMP);
static AggNode::RegisterFactory1<StdDevAggNode, StdDevAggNode::StdDevType> stdDevPopAggInfo(
	"STDDEV_POP", StdDevAggNode::TYPE_STDDEV_POP);
static AggNode::RegisterFactory1<StdDevAggNode, StdDevAggNode::StdDevType> varSampAggInfo(
	"VAR_SAMP", StdDevAggNode::TYPE_VAR_SAMP);
static AggNode::RegisterFactory1<StdDevAggNode, StdDevAggNode::StdDevType> varPopAggInfo(
	"VAR_POP", StdDevAggNode::TYPE_VAR_POP);

StdDevAggNode::StdDevAggNode(MemoryPool& pool, StdDevType aType, ValueExprNode* aArg)
	: AggNode(pool,
		(aType == StdDevAggNode::TYPE_STDDEV_SAMP ? stdDevSampAggInfo :
		 aType == StdDevAggNode::TYPE_STDDEV_POP ? stdDevPopAggInfo :
		 aType == StdDevAggNode::TYPE_VAR_SAMP ? varSampAggInfo :
		 varPopAggInfo),
		false, false, aArg),
	  type(aType),
	  impure2Offset(0)
{
}

void StdDevAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
}

void StdDevAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	// makeDecimal128() and makeDouble() re-create the descriptor and clear its
	// flags, therefore mark the result as nullable again - the aggregates we
	// implement here return NULL for a degenerate set of values.

	if (desc->isDecOrInt128())
		desc->makeDecimal128();
	else
		desc->makeDouble();

	desc->setNullable(true);
}

void StdDevAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);

	if (desc->isDecOrInt128())
	{
		desc->makeDecimal128();
		nodFlags |= FLAG_DECFLOAT;
	}
	else
	{
		desc->makeDouble();
		nodFlags |= FLAG_DOUBLE;
	}
}

ValueExprNode* StdDevAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	StdDevAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) StdDevAggNode(*tdbb->getDefaultPool(), type);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	return node;
}

AggNode* StdDevAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	impure2Offset = csb->allocImpure<StdDevImpure>();

	return this;
}

string StdDevAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);
	NODE_PRINT(printer, impure2Offset);

	return "StdDevAggNode";
}

void StdDevAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	StdDevImpure* impure2 = request->getImpure<StdDevImpure>(impure2Offset);

	if (nodFlags & FLAG_DECFLOAT)
	{
		impure->make_decimal128(CDecimal128(0));
		impure2->dec.x = impure2->dec.x2 = CDecimal128(0);
	}
	else
	{
		impure->make_double(0);
		impure2->dbl.x = impure2->dbl.x2 = 0.0;
	}
}

void StdDevAggNode::aggPass(thread_db* tdbb, Request* request, dsc* desc) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	++impure->vlux_count;

	StdDevImpure* impure2 = request->getImpure<StdDevImpure>(impure2Offset);
	if (nodFlags & FLAG_DECFLOAT)
	{
		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		const Decimal128 d = MOV_get_dec128(tdbb, desc);

		impure2->dec.x = impure2->dec.x.add(decSt, d);
		impure2->dec.x2 = impure2->dec.x2.fma(decSt, d, d);
	}
	else
	{
		const double d = MOV_get_double(tdbb, desc);

		impure2->dbl.x += d;
		impure2->dbl.x2 += d * d;
	}
}

dsc* StdDevAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	StdDevImpure* impure2 = request->getImpure<StdDevImpure>(impure2Offset);
	double d;
	Decimal128 dec;

	DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
	Decimal128 cnt;
	if (nodFlags & FLAG_DECFLOAT)
		cnt.set(impure->vlux_count, decSt, 0);

	switch (type)
	{
		case TYPE_STDDEV_SAMP:
		case TYPE_VAR_SAMP:
			if (impure->vlux_count < 2)
				return NULL;

			if (nodFlags & FLAG_DECFLOAT)
			{
				Decimal128 cntMinus1;
				cntMinus1.set(impure->vlux_count - 1, decSt, 0);
				dec = impure2->dec.x.mul(decSt, impure2->dec.x).div(decSt, cnt);
				dec = impure2->dec.x2.sub(decSt, dec);
				dec = dec.div(decSt, cntMinus1);

				if (type == TYPE_STDDEV_SAMP)
					dec = dec.sqrt(decSt);
			}
			else
			{
				d = (impure2->dbl.x2 - impure2->dbl.x * impure2->dbl.x / impure->vlux_count) /
					(impure->vlux_count - 1);

				if (type == TYPE_STDDEV_SAMP)
					d = sqrt(d);
			}
			break;

		case TYPE_STDDEV_POP:
		case TYPE_VAR_POP:
			if (impure->vlux_count == 0)
				return NULL;

			if (nodFlags & FLAG_DECFLOAT)
			{
				dec = impure2->dec.x.mul(decSt, impure2->dec.x).div(decSt, cnt);
				dec = impure2->dec.x2.sub(decSt, dec);
				dec = dec.div(decSt, cnt);

				if (type == TYPE_STDDEV_POP)
					dec = dec.sqrt(decSt);
			}
			else
			{
				d = (impure2->dbl.x2 - impure2->dbl.x * impure2->dbl.x / impure->vlux_count) /
					impure->vlux_count;

				if (type == TYPE_STDDEV_POP)
					d = sqrt(d);
			}
			break;
	}

	dsc temp;
	if (nodFlags & FLAG_DECFLOAT)
		temp.makeDecimal128(&dec);
	else
		temp.makeDouble(&d);

	EVL_make_value(tdbb, &temp, impure);
	return &impure->vlu_desc;
}

AggNode* StdDevAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) StdDevAggNode(dsqlScratch->getPool(),
		type, doDsqlPass(dsqlScratch, arg));
}


//--------------------


static AggNode::RegisterFactory1<CorrAggNode, CorrAggNode::CorrType> coVarSampAggInfo(
	"COVAR_SAMP", CorrAggNode::TYPE_COVAR_SAMP);
static AggNode::RegisterFactory1<CorrAggNode, CorrAggNode::CorrType> coVarPopAggInfo(
	"COVAR_POP", CorrAggNode::TYPE_COVAR_POP);
static AggNode::RegisterFactory1<CorrAggNode, CorrAggNode::CorrType> corrAggInfo(
	"CORR", CorrAggNode::TYPE_CORR);

CorrAggNode::CorrAggNode(MemoryPool& pool, CorrType aType, ValueExprNode* aArg, ValueExprNode* aArg2)
	: AggNode(pool,
		(aType == CorrAggNode::TYPE_COVAR_SAMP ? coVarSampAggInfo :
		 aType == CorrAggNode::TYPE_COVAR_POP ? coVarPopAggInfo :
		 corrAggInfo),
		false, false, aArg),
	  type(aType),
	  arg2(aArg2),
	  impure2Offset(0)
{
}

void CorrAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
	arg2 = PAR_parse_value(tdbb, csb);
}

void CorrAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	// makeDecimal128() and makeDouble() re-create the descriptor and clear its
	// flags, therefore mark the result as nullable again - the aggregates we
	// implement here return NULL for a degenerate set of values.

	if (desc->isDecOrInt128())
		desc->makeDecimal128();
	else
		desc->makeDouble();

	desc->setNullable(true);
}

void CorrAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);

	if (desc->isDecOrInt128())
	{
		desc->makeDecimal128();
		nodFlags |= FLAG_DECFLOAT;
	}
	else
	{
		desc->makeDouble();
		nodFlags |= FLAG_DOUBLE;
	}
}

ValueExprNode* CorrAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	CorrAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) CorrAggNode(*tdbb->getDefaultPool(), type);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	node->arg2 = copier.copy(tdbb, arg2);
	return node;
}

AggNode* CorrAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	impure2Offset = csb->allocImpure<CorrImpure>();

	return this;
}

string CorrAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);
	NODE_PRINT(printer, arg2);

	return "CorrAggNode";
}

void CorrAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	CorrImpure* impure2 = request->getImpure<CorrImpure>(impure2Offset);

	if (nodFlags & FLAG_DECFLOAT)
	{
		impure->make_decimal128(CDecimal128(0));
		impure2->dec.x = impure2->dec.x2 = impure2->dec.y = impure2->dec.y2 = impure2->dec.xy = CDecimal128(0);
	}
	else
	{
		impure->make_double(0);
		impure2->dbl.x = impure2->dbl.x2 = impure2->dbl.y = impure2->dbl.y2 = impure2->dbl.xy = 0.0;
	}
}

bool CorrAggNode::aggPass(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	dsc* desc = NULL;
	dsc* desc2 = NULL;

	desc = EVL_expr(tdbb, request, arg);
	if (!desc)
		return false;

	desc2 = EVL_expr(tdbb, request, arg2);
	if (!desc2)
		return false;

	++impure->vlux_count;
	CorrImpure* impure2 = request->getImpure<CorrImpure>(impure2Offset);

	if (nodFlags & FLAG_DECFLOAT)
	{
		const Decimal128 y = MOV_get_dec128(tdbb, desc);
		const Decimal128 x = MOV_get_dec128(tdbb, desc2);

		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		impure2->dec.x = impure2->dec.x.add(decSt, x);
		impure2->dec.x2 = impure2->dec.x2.fma(decSt, x, x);
		impure2->dec.y = impure2->dec.y.add(decSt, y);
		impure2->dec.y2 = impure2->dec.y2.fma(decSt, y, y);
		impure2->dec.xy = impure2->dec.xy.fma(decSt, x, y);
	}
	else
	{
		const double y = MOV_get_double(tdbb, desc);
		const double x = MOV_get_double(tdbb, desc2);
		impure2->dbl.x += x;
		impure2->dbl.x2 += x * x;
		impure2->dbl.y += y;
		impure2->dbl.y2 += y * y;
		impure2->dbl.xy += x * y;
	}

	return true;
}

void CorrAggNode::aggPass(thread_db* /*tdbb*/, Request* /*request*/, dsc* /*desc*/) const
{
	fb_assert(false);
}

dsc* CorrAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	CorrImpure* impure2 = request->getImpure<CorrImpure>(impure2Offset);
	double d;
	Decimal128 dec;

	DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
	Decimal128 cnt;
	if (nodFlags & FLAG_DECFLOAT)
		cnt.set(impure->vlux_count, decSt, 0);

	switch (type)
	{
		case TYPE_COVAR_SAMP:
			if (impure->vlux_count < 2)
				return NULL;

			if (nodFlags & FLAG_DECFLOAT)
			{
				Decimal128 cntMinus1;
				cntMinus1.set(impure->vlux_count - 1, decSt, 0);
				dec = impure2->dec.x.mul(decSt, impure2->dec.y).div(decSt, cnt);
				dec = impure2->dec.xy.sub(decSt, dec);
				dec = dec.div(decSt, cntMinus1);
			}
			else
				d = (impure2->dbl.xy - impure2->dbl.y * impure2->dbl.x / impure->vlux_count) / (impure->vlux_count - 1);
			break;

		case TYPE_COVAR_POP:
			if (impure->vlux_count == 0)
				return NULL;

			if (nodFlags & FLAG_DECFLOAT)
			{
				dec = impure2->dec.x.mul(decSt, impure2->dec.y).div(decSt, cnt);
				dec = impure2->dec.xy.sub(decSt, dec);
				dec = dec.div(decSt, cnt);
			}
			else
				d = (impure2->dbl.xy - impure2->dbl.y * impure2->dbl.x / impure->vlux_count) / impure->vlux_count;
			break;

		case TYPE_CORR:
		{
			// COVAR_POP(Y, X) / (STDDEV_POP(X) * STDDEV_POP(Y))
			if (impure->vlux_count == 0)
				return NULL;

			if (nodFlags & FLAG_DECFLOAT)
			{
				dec = impure2->dec.x.mul(decSt, impure2->dec.y).div(decSt, cnt);
				dec = impure2->dec.xy.sub(decSt, dec);
				const Decimal128 covarPop = dec.div(decSt, cnt);

				dec = impure2->dec.x.mul(decSt, impure2->dec.x).div(decSt, cnt);
				dec = impure2->dec.x2.sub(decSt, dec);
				const Decimal128 varPopX = dec.div(decSt, cnt);

				dec = impure2->dec.y.mul(decSt, impure2->dec.y).div(decSt, cnt);
				dec = impure2->dec.y2.sub(decSt, dec);
				const Decimal128 varPopY = dec.div(decSt, cnt);

				const Decimal128 divisor = varPopX.sqrt(decSt).mul(decSt, varPopY.sqrt(decSt));

				if (divisor.compare(decSt, CDecimal128(0)) == 0)
					return NULL;

				dec = covarPop.div(decSt, divisor);
			}
			else
			{
				const double covarPop = (impure2->dbl.xy - impure2->dbl.y * impure2->dbl.x / impure->vlux_count) /
					impure->vlux_count;
				const double varPopX = (impure2->dbl.x2 - impure2->dbl.x * impure2->dbl.x / impure->vlux_count) /
					impure->vlux_count;
				const double varPopY = (impure2->dbl.y2 - impure2->dbl.y * impure2->dbl.y / impure->vlux_count) /
					impure->vlux_count;
				const double divisor = sqrt(varPopX) * sqrt(varPopY);

				if (divisor == 0.0)
					return NULL;

				d = covarPop / divisor;
			}
			break;
		}
	}

	dsc temp;
	if (nodFlags & FLAG_DECFLOAT)
		temp.makeDecimal128(&dec);
	else
		temp.makeDouble(&d);

	EVL_make_value(tdbb, &temp, impure);

	return &impure->vlu_desc;
}

AggNode* CorrAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) CorrAggNode(dsqlScratch->getPool(), type,
		doDsqlPass(dsqlScratch, arg), doDsqlPass(dsqlScratch, arg2));
}


//--------------------

static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrAvgxAggInfo(
	"REGR_AVGX", RegrAggNode::TYPE_REGR_AVGX);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrAvgyAggInfo(
	"REGR_AVGY", RegrAggNode::TYPE_REGR_AVGY);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrInterceptAggInfo(
	"REGR_INTERCEPT", RegrAggNode::TYPE_REGR_INTERCEPT);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrR2AggInfo(
	"REGR_R2", RegrAggNode::TYPE_REGR_R2);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrSlopeAggInfo(
	"REGR_SLOPE", RegrAggNode::TYPE_REGR_SLOPE);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrSxxAggInfo(
	"REGR_SXX", RegrAggNode::TYPE_REGR_SXX);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrSxyAggInfo(
	"REGR_SXY", RegrAggNode::TYPE_REGR_SXY);
static AggNode::RegisterFactory1<RegrAggNode, RegrAggNode::RegrType> regrSyyAggInfo(
	"REGR_SYY", RegrAggNode::TYPE_REGR_SYY);

RegrAggNode::RegrAggNode(MemoryPool& pool, RegrType aType, ValueExprNode* aArg, ValueExprNode* aArg2)
	: AggNode(pool,
		(aType == RegrAggNode::TYPE_REGR_AVGX ? regrAvgxAggInfo :
		 aType == RegrAggNode::TYPE_REGR_AVGY ? regrAvgyAggInfo :
		 aType == RegrAggNode::TYPE_REGR_INTERCEPT ? regrInterceptAggInfo :
		 aType == RegrAggNode::TYPE_REGR_R2 ? regrR2AggInfo :
		 aType == RegrAggNode::TYPE_REGR_SLOPE ? regrSlopeAggInfo :
		 aType == RegrAggNode::TYPE_REGR_SXX ? regrSxxAggInfo :
		 aType == RegrAggNode::TYPE_REGR_SXY ? regrSxyAggInfo :
		 aType == RegrAggNode::TYPE_REGR_SYY ? regrSyyAggInfo :
		 regrSyyAggInfo),
		false, false, aArg),
	  type(aType),
	  arg2(aArg2),
	  impure2Offset(0)
{
}

void RegrAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
	arg2 = PAR_parse_value(tdbb, csb);
}

void RegrAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	DsqlDescMaker::fromNode(dsqlScratch, desc, arg, true);

	if (desc->isNull())
		return;

	// makeDecimal128() and makeDouble() re-create the descriptor and clear its
	// flags, therefore mark the result as nullable again - the aggregates we
	// implement here return NULL for a degenerate set of values.

	if (desc->isDecOrInt128())
		desc->makeDecimal128();
	else
		desc->makeDouble();

	desc->setNullable(true);
}

void RegrAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	arg->getDesc(tdbb, csb, desc);

	if (desc->isDecOrInt128())
	{
		desc->makeDecimal128();
		nodFlags |= FLAG_DECFLOAT;
	}
	else
	{
		desc->makeDouble();
		nodFlags |= FLAG_DOUBLE;
	}
}

ValueExprNode* RegrAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	RegrAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) RegrAggNode(*tdbb->getDefaultPool(), type);
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	node->arg2 = copier.copy(tdbb, arg2);
	return node;
}

AggNode* RegrAggNode::pass2(thread_db* tdbb, CompilerScratch* csb)
{
	AggNode::pass2(tdbb, csb);

	impure2Offset = csb->allocImpure<RegrImpure>();

	return this;
}

string RegrAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, type);
	NODE_PRINT(printer, arg2);

	return "RegrAggNode";
}

void RegrAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	RegrImpure* impure2 = request->getImpure<RegrImpure>(impure2Offset);

	if (nodFlags & FLAG_DECFLOAT)
	{
		impure->make_decimal128(CDecimal128(0));
		impure2->dec.x = impure2->dec.x2 = impure2->dec.y = impure2->dec.y2 = impure2->dec.xy = CDecimal128(0);
	}
	else
	{
		impure->make_double(0);
		impure2->dbl.x = impure2->dbl.x2 = impure2->dbl.y = impure2->dbl.y2 = impure2->dbl.xy = 0.0;
	}
}

bool RegrAggNode::aggPass(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	dsc* desc = NULL;
	dsc* desc2 = NULL;

	desc = EVL_expr(tdbb, request, arg);
	if (!desc)
		return false;

	desc2 = EVL_expr(tdbb, request, arg2);
	if (!desc2)
		return false;

	++impure->vlux_count;
	RegrImpure* impure2 = request->getImpure<RegrImpure>(impure2Offset);

	if (nodFlags & FLAG_DECFLOAT)
	{
		const Decimal128 y = MOV_get_dec128(tdbb, desc);
		const Decimal128 x = MOV_get_dec128(tdbb, desc2);

		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		impure2->dec.x = impure2->dec.x.add(decSt, x);
		impure2->dec.x2 = impure2->dec.x2.fma(decSt, x, x);
		impure2->dec.y = impure2->dec.y.add(decSt, y);
		impure2->dec.y2 = impure2->dec.y2.fma(decSt, y, y);
		impure2->dec.xy = impure2->dec.xy.fma(decSt, x, y);
	}
	else
	{
		const double y = MOV_get_double(tdbb, desc);
		const double x = MOV_get_double(tdbb, desc2);

		impure2->dbl.x += x;
		impure2->dbl.x2 += x * x;
		impure2->dbl.y += y;
		impure2->dbl.y2 += y * y;
		impure2->dbl.xy += x * y;
	}

	return true;
}

void RegrAggNode::aggPass(thread_db* /*tdbb*/, Request* /*request*/, dsc* /*desc*/) const
{
	fb_assert(false);
}

dsc* RegrAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (impure->vlux_count == 0)
		return NULL;

	RegrImpure* impure2 = request->getImpure<RegrImpure>(impure2Offset);
	dsc temp;
	double doubleVal;
	Decimal128 decimal128Val;

	if (nodFlags & FLAG_DECFLOAT)
	{
		DecimalStatus decSt = tdbb->getAttachment()->att_dec_status;
		Decimal128 cnt;
		cnt.set(impure->vlux_count, decSt, 0);
		DecimalStatus safeDivide = decSt;
		safeDivide.decExtFlag &= ~DEC_Division_by_zero;

		const Decimal128 sxx = impure2->dec.x2.sub(decSt, impure2->dec.x.mul(decSt, impure2->dec.x).div(decSt, cnt));
		const Decimal128 syy = impure2->dec.y2.sub(decSt, impure2->dec.y.mul(decSt, impure2->dec.y).div(decSt, cnt));
		const Decimal128 sxy = impure2->dec.xy.sub(decSt, impure2->dec.x.mul(decSt, impure2->dec.y).div(decSt, cnt));
		const Decimal128 varPopX = sxx.div(decSt, cnt);
		const Decimal128 varPopY = syy.div(decSt, cnt);
		const Decimal128 covarPop = sxy.div(decSt, cnt);
		const Decimal128 avgX = impure2->dec.x.div(decSt, cnt);
		const Decimal128 avgY = impure2->dec.y.div(decSt, cnt);
		const Decimal128 slope = covarPop.div(safeDivide, varPopX);
		const Decimal128 sq = varPopX.sqrt(decSt).mul(decSt, varPopY.sqrt(decSt));
		const Decimal128 corr = covarPop.div(safeDivide, sq);

		switch (type)
		{
			case TYPE_REGR_AVGX:
				decimal128Val = avgX;
				break;

			case TYPE_REGR_AVGY:
				decimal128Val = avgY;
				break;

			case TYPE_REGR_INTERCEPT:
				if (varPopX.compare(decSt, CDecimal128(0)) == 0)
					return NULL;
				else
					decimal128Val = avgY.sub(decSt, slope.mul(decSt, avgX));
				break;

			case TYPE_REGR_R2:
				if (varPopX.compare(decSt, CDecimal128(0)) == 0)
					return NULL;
				else if (varPopY.compare(decSt, CDecimal128(0)) == 0)
					decimal128Val.set(1, decSt, 0);
				else if (sq.compare(decSt, CDecimal128(0)) == 0)
					return NULL;
				else
					decimal128Val = corr.mul(decSt, corr);
				break;

			case TYPE_REGR_SLOPE:
				if (varPopX.compare(decSt, CDecimal128(0)) == 0)
					return NULL;
				else
					decimal128Val = slope;
				break;

			case TYPE_REGR_SXX:
				decimal128Val = sxx;
				break;

			case TYPE_REGR_SXY:
				decimal128Val = sxy;
				break;

			case TYPE_REGR_SYY:
				decimal128Val = syy;
				break;
		}

		temp.makeDecimal128(&decimal128Val);
	}
	else
	{
		const double varPopX = (impure2->dbl.x2 - impure2->dbl.x * impure2->dbl.x / impure->vlux_count) / impure->vlux_count;
		const double varPopY = (impure2->dbl.y2 - impure2->dbl.y * impure2->dbl.y / impure->vlux_count) / impure->vlux_count;
		const double covarPop = (impure2->dbl.xy - impure2->dbl.y * impure2->dbl.x / impure->vlux_count) / impure->vlux_count;
		const double avgX = impure2->dbl.x / impure->vlux_count;
		const double avgY = impure2->dbl.y / impure->vlux_count;
		const double slope = covarPop / varPopX;
		const double sq = sqrt(varPopX) * sqrt(varPopY);
		const double corr = covarPop / sq;

		switch (type)
		{
			case TYPE_REGR_AVGX:
				doubleVal = avgX;
				break;

			case TYPE_REGR_AVGY:
				doubleVal = avgY;
				break;

			case TYPE_REGR_INTERCEPT:
				if (varPopX == 0.0)
					return NULL;
				else
					doubleVal = avgY - slope * avgX;
				break;

			case TYPE_REGR_R2:
				if (varPopX == 0.0)
					return NULL;
				else if (varPopY == 0.0)
					doubleVal = 1.0;
				else if (sq == 0.0)
					return NULL;
				else
					doubleVal = corr * corr;
				break;

			case TYPE_REGR_SLOPE:
				if (varPopX == 0.0)
					return NULL;
				else
					doubleVal = covarPop / varPopX;
				break;

			case TYPE_REGR_SXX:
				doubleVal = impure->vlux_count * varPopX;
				break;

			case TYPE_REGR_SXY:
				doubleVal = impure->vlux_count * covarPop;
				break;

			case TYPE_REGR_SYY:
				doubleVal = impure->vlux_count * varPopY;
				break;
		}

		temp.makeDouble(&doubleVal);
	}

	EVL_make_value(tdbb, &temp, impure);
	return &impure->vlu_desc;
}

AggNode* RegrAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) RegrAggNode(dsqlScratch->getPool(), type,
		doDsqlPass(dsqlScratch, arg), doDsqlPass(dsqlScratch, arg2));
}


//--------------------


static AggNode::RegisterFactory0<RegrCountAggNode> regrCountAggInfo("REGR_COUNT");

RegrCountAggNode::RegrCountAggNode(MemoryPool& pool, ValueExprNode* aArg, ValueExprNode* aArg2)
	: AggNode(pool, regrCountAggInfo, false, false, aArg),
	  arg2(aArg2)
{
}

void RegrCountAggNode::parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned /*count*/)
{
	arg = PAR_parse_value(tdbb, csb);
	arg2 = PAR_parse_value(tdbb, csb);
}

void RegrCountAggNode::make(DsqlCompilerScratch* dsqlScratch, dsc* desc)
{
	desc->makeInt64(0);
}

void RegrCountAggNode::getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc)
{
	desc->makeInt64(0);
}

ValueExprNode* RegrCountAggNode::copy(thread_db* tdbb, NodeCopier& copier) const
{
	RegrCountAggNode* node = FB_NEW_POOL(*tdbb->getDefaultPool()) RegrCountAggNode(*tdbb->getDefaultPool());
	node->nodScale = nodScale;
	node->arg = copier.copy(tdbb, arg);
	node->arg2 = copier.copy(tdbb, arg2);
	return node;
}

string RegrCountAggNode::internalPrint(NodePrinter& printer) const
{
	AggNode::internalPrint(printer);

	NODE_PRINT(printer, arg2);

	return "RegrCountAggNode";
}

void RegrCountAggNode::aggInit(thread_db* tdbb, Request* request) const
{
	AggNode::aggInit(tdbb, request);

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	impure->make_int64(0);
}

bool RegrCountAggNode::aggPass(thread_db* tdbb, Request* request) const
{
	if (!EVL_expr(tdbb, request, arg))
		return false;

	if (!EVL_expr(tdbb, request, arg2))
		return false;

	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);
	++impure->vlu_misc.vlu_int64;

	return true;
}

void RegrCountAggNode::aggPass(thread_db* /*tdbb*/, Request* /*request*/, dsc* /*desc*/) const
{
	fb_assert(false);
}

dsc* RegrCountAggNode::aggExecute(thread_db* tdbb, Request* request) const
{
	impure_value_ex* impure = request->getImpure<impure_value_ex>(impureOffset);

	if (!impure->vlu_desc.dsc_dtype)
		return NULL;

	return &impure->vlu_desc;
}

AggNode* RegrCountAggNode::dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/
{
	return FB_NEW_POOL(dsqlScratch->getPool()) RegrCountAggNode(dsqlScratch->getPool(),
		doDsqlPass(dsqlScratch, arg), doDsqlPass(dsqlScratch, arg2));
}


}	// namespace Jrd
