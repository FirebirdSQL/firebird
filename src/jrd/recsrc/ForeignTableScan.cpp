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
 *  The Original Code was created by Vasiliy Yashkov
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2025 Vasiliy Yashkov <vasiliy.yashkov13@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "../jrd/intl.h"
#include "../jrd/intl_proto.h"
#include "../jrd/met.h"
#include "../jrd/req.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/met_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/vio_proto.h"
#include "../dsql/BoolNodes.h"
#include "../dsql/StmtNodes.h"

#include "../jrd/ForeignServer.h"
#include "RecordSource.h"

#include "../jrd/optimizer/Optimizer.h"
#include "../jrd/tra.h"

using namespace Firebird;
using namespace Jrd;

namespace
{
	bool getParameterSqlType(const dsc* value, string& sqlType)
	{
		if (!value)
		{
			sqlType = "varchar(1)";
			return true;
		}

		switch (value->dsc_dtype)
		{
			case dtype_text:
				sqlType.printf("char(%u)", MAX(1U, (unsigned) value->dsc_length));
				return true;

			case dtype_cstring:
				sqlType.printf("varchar(%u)", MAX(1U, (unsigned) value->dsc_length));
				return true;

			case dtype_varying:
				sqlType.printf("varchar(%u)",
					MAX(1U, (unsigned) value->dsc_length - (unsigned) sizeof(USHORT)));
				return true;

			case dtype_short:
				if (!value->dsc_scale)
					sqlType = "smallint";
				else
					sqlType.printf("numeric(4, %d)", -value->dsc_scale);
				return true;

			case dtype_long:
				if (!value->dsc_scale)
					sqlType = "integer";
				else
					sqlType.printf("numeric(9, %d)", -value->dsc_scale);
				return true;

			case dtype_int64:
				if (!value->dsc_scale)
					sqlType = "bigint";
				else
					sqlType.printf("numeric(18, %d)", -value->dsc_scale);
				return true;

			case dtype_int128:
				sqlType.printf("numeric(38, %d)", -value->dsc_scale);
				return true;

			case dtype_real:
				sqlType = "real";
				return true;

			case dtype_double:
			case dtype_d_float:
				sqlType = "double precision";
				return true;

			case dtype_dec64:
			case dtype_dec128:
				sqlType = "decfloat";
				return true;

			case dtype_sql_date:
				sqlType = "date";
				return true;

			case dtype_sql_time:
				sqlType = "time";
				return true;

			case dtype_timestamp:
				sqlType = "timestamp";
				return true;

			case dtype_sql_time_tz:
			case dtype_ex_time_tz:
				sqlType = "time with time zone";
				return true;

			case dtype_timestamp_tz:
			case dtype_ex_timestamp_tz:
				sqlType = "timestamp with time zone";
				return true;

			case dtype_boolean:
				sqlType = "boolean";
				return true;

			default:
				return false;
		}
	}

	void appendParameter(const dsc* value, string& sql, Array<dsc>& params, bool castType)
	{
		if (value)
			params.add(*value);
		else
		{
			dsc nullDesc;
			nullDesc.makeNullString();
			params.add(nullDesc);
		}

		string sqlType;
		if (castType && getParameterSqlType(value, sqlType))
		{
			sql.append(" cast(? as ");
			sql.append(sqlType);
			sql.append(") ");
		}
		else
			sql.append(" ? ");
	}
}

ForeignTableScan::ForeignTableScan(CompilerScratch* csb, const string& alias,
									StreamType stream, Rsc::Rel relation)
	: RecordStream(csb, stream),
	m_relation(relation),
	m_alias(csb->csb_pool, alias),
	m_filterNodes(csb->csb_pool),
	m_sortNode(NULL)
{
	m_impure = csb->allocImpure<Impure>();
	m_cardinality = csb->csb_rpt[stream].csb_cardinality;
}

void ForeignTableScan::internalOpen(thread_db* tdbb) const
{
	Database* const dbb = tdbb->getDatabase();
	Request* const request = tdbb->getRequest();
	Impure* const impure = request->getImpure<Impure>(m_impure);

	impure->irsb_flags = irsb_open;

	record_param* const rpb = &request->req_rpb[m_stream];
	rpb->getWindow(tdbb).win_flags = 0;

	// Append (using AND) priorly approved booleans into the WHERE part of the query.
	//
	// Convert FieldNode's with stream == m_stream into field names,
	// preserve expressions containing those fields "as is"
	// (transforming them into another syntax, if possible),
	// other nodes are evaluated and converted into literals.
	//
	// Examples (with m_stream == 0):
	//
	// ComparativeBoolNode (blr_geq)
	//   FieldNode(stream == 0)
	//   LiteralNode (1)
	//
	// The original condition looks like T1.ID >= 1
	// and it should be converted into:
	//   WHERE ... AND ID >= 1

	if (!impure->statement)
	{
		ForeignTableAdapter foreignAdapter(tdbb, m_relation(tdbb));

		string filterSql;
		Firebird::Array<dsc> filterParams(*tdbb->getDefaultPool());
		for (const auto boolean : m_filterNodes)
		{
			appendFilterValue(" and ", filterSql);
			decomposeBoolean(tdbb, filterSql, filterParams, boolean);
		}

		string orderSql;
		Firebird::Array<dsc> orderParams(*tdbb->getDefaultPool());
		if (m_sortNode)
		{
			orderSql.append(" order by ");

			const USHORT sortCnt = m_sortNode->expressions.getCount();
			for (USHORT i = 0; i < sortCnt; i++)
			{
				const ValueExprNode* node = m_sortNode->expressions[i];
				processArgument(tdbb, orderSql, orderParams, node, nodeIs<NotBoolNode>(node));
				const SortDirection direction = m_sortNode->direction[i];
				const NullsPlacement nulls = m_sortNode->nullOrder[i];

				if (direction == ORDER_ASC)
					orderSql.append(" asc ");
				else if (direction == ORDER_DESC)
					orderSql.append(" desc ");

				if (nulls == NULLS_FIRST)
					orderSql.append(" nulls first ");
				else if (nulls == NULLS_LAST)
					orderSql.append(" nulls last ");

				orderSql.append(", ");
			}

			orderSql.rtrim(", ");
		}

		impure->statement = foreignAdapter.createStatement(nullptr, nullptr, filterSql, orderSql,
			&filterParams, &orderParams);
		impure->statement->bindToRequest(request, &impure->statement);
	}

	ForeignTableAdapter foreignAdapter(tdbb, m_relation(tdbb));
	foreignAdapter.execute(impure->statement);

	VIO_record(tdbb, rpb, rpb->rpb_relation->currentFormat(tdbb), request->req_pool);

	rpb->rpb_number.setValue(BOF_NUMBER);
}

void ForeignTableScan::close(thread_db* tdbb) const
{
	Request* const request = tdbb->getRequest();

	invalidateRecords(request);

	Impure* const impure = request->getImpure<Impure>(m_impure);

	if (impure->irsb_flags & irsb_open)
	{
		impure->irsb_flags &= ~irsb_open;
		if (impure->statement)
		{
			impure->statement->close(tdbb);
			impure->statement = nullptr;
		}
	}
}

bool ForeignTableScan::internalGetRecord(thread_db* tdbb) const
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

	rpb->rpb_runtime_flags &= ~RPB_CLEAR_FLAGS;

	Record* const record = rpb->rpb_record;

	if (ForeignTableAdapter::fetch(tdbb, impure->statement, record))
	{
		rpb->rpb_number.increment();
		rpb->rpb_number.setValid(true);

		return true;
	}

	rpb->rpb_number.setValid(false);
	return false;
}

bool ForeignTableScan::refetchRecord(thread_db* /*tdbb*/) const
{
	return true;
}

WriteLockResult ForeignTableScan::lockRecord(thread_db* tdbb) const
{
	SET_TDBB(tdbb);

	status_exception::raise(Arg::Gds(isc_record_lock_not_supp));
}

void ForeignTableScan::getLegacyPlan(thread_db* tdbb, string& plan, unsigned level) const
{
	if (!level)
		plan += "(";

	plan += printName(tdbb, m_alias) + " NATURAL";

	if (!level)
		plan += ")";
}

void ForeignTableScan::internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const
{
	planEntry.className = "ForeignTableScan";

	planEntry.lines.add().text = "Table " +
		printName(tdbb, m_relation()->getName().toQuotedString(), m_alias) + " Full Scan";
	printOptInfo(planEntry.lines);

	planEntry.objectType = m_relation()->getObjectType();
	planEntry.objectName = m_relation()->getName();

	if (m_alias.hasData() && m_relation()->getName().toQuotedString() != m_alias)
		planEntry.alias = m_alias;
}

bool ForeignTableScan::applyBoolean(thread_db* tdbb, const BoolExprNode* boolean)
{
	// Check whether the boolean can be decoded into a condition
	// which is computable on the foreign server.
	//
	// If so, save it inside the object and return true.
	//
	// Maybe also do:
	//
	// m_cardinality *= Optimizer::getSelectivity(boolean);
	//
	// Beware:	boolean could also be BinaryBoolNode(blr_or) with either value expressions
	// 			or BinaryBoolNode(blr_or)'s or BinaryBoolNode(blr_and)'s buried inside.
	//
	// If the decision whether this boolean can be applied is deferred till the execution time,
	// return false so that the optimizer would re-check this condition after retrieval.

	if (checkBoolean(tdbb, boolean))
	{
		m_cardinality *= Optimizer::getSelectivity(boolean);
		m_filterNodes.add(boolean);

		return true;
	}

	return false;
}

bool ForeignTableScan::checkBoolean(thread_db* tdbb, const BoolExprNode* boolean)
{
	if (const auto notNode = nodeAs<NotBoolNode>(boolean))
	{
		if (checkBoolean(tdbb, notNode->arg))
			return true;
	}
	else if (const auto binaryNode = nodeAs<BinaryBoolNode>(boolean))
	{
		if (checkOperator(tdbb, binaryNode->blrOp) &&
			checkBoolean(tdbb, binaryNode->arg1) &&
			checkBoolean(tdbb, binaryNode->arg2))
		{
			return true;
		}
	}
	else if (const auto comparativeNode = nodeAs<ComparativeBoolNode>(boolean))
	{
		if (checkOperator(tdbb, comparativeNode->blrOp) &&
			checkArgument(tdbb, comparativeNode->arg1) &&
			checkArgument(tdbb, comparativeNode->arg2))
		{
			if (comparativeNode->arg3)
				return checkArgument(tdbb, comparativeNode->arg3);
			return true;
		}
	}
	else if (const auto missingBoolNode = nodeAs<MissingBoolNode>(boolean))
	{
		if (checkArgument(tdbb, missingBoolNode->arg))
			return true;
	}

	return false;
}

bool ForeignTableScan::checkArgument(thread_db* tdbb, const ValueExprNode* node)
{
	if (const auto arithmeticNone = nodeAs<ArithmeticNode>(node))
	{
		if (checkOperator(tdbb, arithmeticNone->blrOp) &&
			checkArgument(tdbb, arithmeticNone->arg1) &&
			checkArgument(tdbb, arithmeticNone->arg2))
		{
			return true;
		}
	}
	else if (const auto concatenateNode = nodeAs<ConcatenateNode>(node))
	{
		if (checkOperator(tdbb, blr_concatenate) &&
			checkArgument(tdbb, concatenateNode->arg1) &&
			checkArgument(tdbb, concatenateNode->arg2))
		{
			return true;
		}
	}
	else if (const auto negateNode = nodeAs<NegateNode>(node))
	{
		if (checkOperator(tdbb, blr_negate) && checkArgument(tdbb, negateNode->arg))
			return true;
	}
	else if (const auto strCaseNode = nodeAs<StrCaseNode>(node))
	{
		if (checkOperator(tdbb, strCaseNode->blrOp) && checkArgument(tdbb, strCaseNode->arg))
			return true;
	}
	else if (nodeIs<FieldNode>(node) || nodeIs<LiteralNode>(node) || nodeAs<NullNode>(node) ||
		nodeAs<ParameterNode> (node) || nodeAs<VariableNode>(node))
	{
		if (const auto fieldNode = nodeAs<FieldNode>(node))
		{
			// If node is a blob field, exclude it
			const dsc& desc = fieldNode->format->fmt_desc[fieldNode->fieldId];
			if (desc.isBlob())
				return false;
		}
		else if (const auto variableNode = nodeAs<VariableNode>(node))
		{
			const auto varDesc = variableNode->varDecl->varDesc;
			if (varDesc.isBlob())
				return false;
		}
		return true;
	}

	return false;
}

bool ForeignTableScan::checkOperator(thread_db* tdbb, const UCHAR op)
{
	switch (op)
	{
		case blr_add:
		case blr_subtract:
		case blr_multiply:
		case blr_divide:
		case blr_negate:
		case blr_eql:
		case blr_neq:
		case blr_gtr:
		case blr_geq:
		case blr_lss:
		case blr_leq:
		case blr_or:
		case blr_and:
		case blr_lowcase:
		case blr_upcase:
		case blr_between:
		case blr_like:
			return true;

		case blr_concatenate:
			return externalSqlFeatureSupport(tdbb, fb_feature_sql_op_concatenate);

		case blr_equiv:
			return externalSqlFeatureSupport(tdbb, fb_feature_sql_op_equiv);

		default:
			return false;
	}
}

void ForeignTableScan::decomposeBoolean(thread_db* tdbb, string& conjunctSql, Array<dsc>& params,
	const BoolExprNode* boolean, const bool isNotBoolNode) const
{
	if (const auto notNode = nodeAs<NotBoolNode>(boolean))
	{
		appendFilterValue("not (", conjunctSql);
		decomposeBoolean(tdbb, conjunctSql, params, notNode->arg, false);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto binaryNode = nodeAs<BinaryBoolNode>(boolean))
	{
		appendFilterValue("(", conjunctSql);
		decomposeBoolean(tdbb, conjunctSql, params, binaryNode->arg1, isNotBoolNode);
		processOperation(tdbb, conjunctSql, binaryNode->blrOp, isNotBoolNode);
		decomposeBoolean(tdbb, conjunctSql, params, binaryNode->arg2, isNotBoolNode);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto comparativeNode = nodeAs<ComparativeBoolNode>(boolean))
	{
		const auto isNotOp = isNotBoolNode && (comparativeNode->blrOp != blr_equiv);
		if (isNotOp)
			appendFilterValue(" not ", conjunctSql);
		appendFilterValue("(", conjunctSql);

		processArgument(tdbb, conjunctSql, params, comparativeNode->arg1, isNotBoolNode);
		processOperation(tdbb, conjunctSql, comparativeNode->blrOp, isNotBoolNode);
		processArgument(tdbb, conjunctSql, params, comparativeNode->arg2, isNotBoolNode);
		if (comparativeNode->arg3)
			processOptionalArgument(tdbb, conjunctSql, params, comparativeNode->arg3,
				comparativeNode->blrOp, isNotBoolNode);

		appendFilterValue(")", conjunctSql);
	}
	else if (const auto missingBoolNode = nodeAs<MissingBoolNode>(boolean))
	{
		appendFilterValue("(", conjunctSql);
		processArgument(tdbb, conjunctSql, params, missingBoolNode->arg, isNotBoolNode);
		appendFilterValue(" is ", conjunctSql);

		if (isNotBoolNode)
			appendFilterValue(" not ", conjunctSql);

		// The specification does not make a distinction between the NULL value of BOOLEAN data type,
		// and the truth value UNKNOWN that is the result of an SQL predicate, search condition,
		// or Boolean value expression: they may be used interchangeably to mean exactly the same thing.
		appendFilterValue(" null ", conjunctSql);
		appendFilterValue(")", conjunctSql);
	}
}

void ForeignTableScan::processArgument(thread_db* tdbb, string& conjunctSql, Array<dsc>& params,
	const ValueExprNode* node, const bool isNotBoolNode, const bool castType) const
{
	if (const auto arithmeticNone = nodeAs<ArithmeticNode>(node))
	{
		appendFilterValue("(", conjunctSql);
		processArgument(tdbb, conjunctSql, params, arithmeticNone->arg1, isNotBoolNode, true);
		processOperation(tdbb, conjunctSql, arithmeticNone->blrOp, isNotBoolNode);
		processArgument(tdbb, conjunctSql, params, arithmeticNone->arg2, isNotBoolNode, true);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto concatenateNode = nodeAs<ConcatenateNode>(node))
	{
		appendFilterValue("(", conjunctSql);
		processArgument(tdbb, conjunctSql, params, concatenateNode->arg1, isNotBoolNode, true);
		appendFilterValue(" || ", conjunctSql);
		processArgument(tdbb, conjunctSql, params, concatenateNode->arg2, isNotBoolNode, true);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto negateNode = nodeAs<NegateNode>(node))
	{
		appendFilterValue("(", conjunctSql);
		processOperation(tdbb, conjunctSql, blr_negate, isNotBoolNode);
		processArgument(tdbb, conjunctSql, params, negateNode->arg, isNotBoolNode, true);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto strCaseNode = nodeAs<StrCaseNode>(node))
	{
		string strCaseOpSql;
		string strCaseArgSql;

		processOperation(tdbb, strCaseOpSql, strCaseNode->blrOp, isNotBoolNode);
		processArgument(tdbb, strCaseArgSql, params, strCaseNode->arg, isNotBoolNode, true);
		appendFilterValue(strCaseOpSql, conjunctSql);
		appendFilterValue("(", conjunctSql);
		appendFilterValue(strCaseArgSql, conjunctSql);
		appendFilterValue(")", conjunctSql);
	}
	else if (const auto fieldNode = nodeAs<FieldNode>(node))
	{
		const jrd_fld* field = MET_get_field(m_relation(tdbb), fieldNode->fieldId);
		const ForeignTableInfo* const foreignTable = m_relation(tdbb)->getForeignTable();
		fb_assert(foreignTable);
		string value = foreignTable->getOriginalTableName();
		value += ".";
		value += foreignTable->getOriginalFieldName(field->fld_name.c_str());
		appendFilterValue(value, conjunctSql);
	}
	else if (const auto literalNode = nodeAs<LiteralNode>(node))
	{
		appendParameter(&literalNode->litDesc, conjunctSql, params, castType);
	}
	else if (const auto parameterNode = nodeAs<ParameterNode>(node))
	{
		const dsc* value = EVL_expr(tdbb, tdbb->getRequest(), node);
		if (!value)
		{
			Request* const request = tdbb->getRequest();
			const auto paramRequest = parameterNode->getParamRequest(request);
			dsc nullValue = parameterNode->message->getFormat(paramRequest)->fmt_desc[parameterNode->argNumber];
			nullValue.setNull();
			nullValue.dsc_address = nullptr;
			appendParameter(&nullValue, conjunctSql, params, castType);
		}
		else
			appendParameter(value, conjunctSql, params, castType);
	}
	else if (nodeIs<NullNode>(node))
	{
		appendParameter(nullptr, conjunctSql, params, castType);
	}
	else if (const auto variableNode = nodeAs<VariableNode>(node))
	{
		const dsc* value = EVL_expr(tdbb, tdbb->getRequest(), node);
		if (!value)
		{
			dsc nullValue = variableNode->varDecl->varDesc;
			nullValue.setNull();
			nullValue.dsc_address = nullptr;
			appendParameter(&nullValue, conjunctSql, params, castType);
		}
		else
			appendParameter(value, conjunctSql, params, castType);
	}
	else
		fb_assert(false);
}

void ForeignTableScan::processOptionalArgument(thread_db* tdbb, Firebird::string& conjunctSql,
	Array<dsc>& params, const ValueExprNode* node, const UCHAR op, bool isNotBoolNode) const
{
	conjunctSql.append(" ");

	switch (op)
	{
		case blr_between:
			conjunctSql.append(" and ");
			break;
		case blr_like:
			conjunctSql.append(" escape ");
			break;
		default:
			fb_assert(false);
	}

	processArgument(tdbb, conjunctSql, params, node, isNotBoolNode);
	conjunctSql.append(" ");
}

void ForeignTableScan::processOperation(thread_db* /*tdbb*/, string& conjunctSql, const UCHAR op,
	const bool isNotBoolNode) const
{
	conjunctSql.append(" ");

	switch (op)
	{
		case blr_add:
			conjunctSql.append("+");
			break;
		case blr_multiply:
			conjunctSql.append("*");
			break;
		case blr_divide:
			conjunctSql.append("/");
			break;
		case blr_subtract:
		case blr_negate:
			conjunctSql.append("-");
			break;
		case blr_eql:
			conjunctSql.append("=");
			break;
		case blr_neq:
			conjunctSql.append("!=");
			break;
		case blr_gtr:
			conjunctSql.append(">");
			break;
		case blr_geq:
			conjunctSql.append(">=");
			break;
		case blr_lss:
			conjunctSql.append("<");
			break;
		case blr_leq:
			conjunctSql.append("<=");
			break;
		case blr_or:
			conjunctSql.append("or");
			break;
		case blr_and:
			conjunctSql.append("and");
			break;
		case blr_lowcase:
			conjunctSql.append("lower");
			break;
		case blr_upcase:
			conjunctSql.append("upper");
			break;
		case blr_equiv:
			if (isNotBoolNode)
				conjunctSql.append("is distinct from");
			else
				conjunctSql.append("is not distinct from");
			break;
		case blr_between:
			conjunctSql.append("between");
			break;
		case blr_like:
			conjunctSql.append("like");
			break;
		default:
			fb_assert(false);
	}

	conjunctSql.append(" ");
}

void ForeignTableScan::appendFilterValue(const string& value, string& conjunctSql) const
{
	conjunctSql.append(value);
}

bool ForeignTableScan::applySort(thread_db* tdbb, const SortNode* sort)
{
	const bool extNullOrdering = externalSqlFeatureSupport(tdbb, fb_feature_sql_op_null_ordering);
	const USHORT sortCnt = sort->expressions.getCount();

	fb_assert(!m_sortNode);

	for (USHORT i = 0; i < sortCnt; i++)
	{
		const NullsPlacement nulls = sort->nullOrder[i];
		if (!extNullOrdering && nulls != NULLS_DEFAULT)
			return false;

		const ValueExprNode* node = sort->expressions[i];
		if (!checkArgument(tdbb, node))
			return false;
	}

	m_sortNode = sort;

	return true;
}

const bool ForeignTableScan::externalSqlFeatureSupport(thread_db* tdbb, info_sql_features feature) const
{
	ForeignTableAdapter foreignAdapter(tdbb, m_relation(tdbb));
	return foreignAdapter.testSqlFeature(feature);
}
