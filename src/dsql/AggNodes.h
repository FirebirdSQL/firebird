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
 *  Copyright (c) 2010 Adriano dos Santos Fernandes <adrianosf@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#ifndef DSQL_AGG_NODES_H
#define DSQL_AGG_NODES_H

#include "firebird/impl/blr.h"
#include "../dsql/Nodes.h"
#include "../jrd/val.h"
#include "../dsql/NodePrinter.h"

namespace Jrd {

class dsql_udf;

class CustomAggNode final : public AggNode
{
public:
	// These are stored in BLR
	inline static constexpr UCHAR MESSAGE_ACCUMULATE = 0;
	inline static constexpr UCHAR MESSAGE_OUTPUT = 1;
	inline static constexpr UCHAR MESSAGE_START = 2;
	inline static constexpr UCHAR MESSAGE_GROUP = 3;
	inline static constexpr UCHAR MESSAGE_FINISH = 4;

private:
	struct Impure
	{
		Request* funcRequest = nullptr;
		Firebird::IExternalAggregateInstance* externalAggregate = nullptr;
		bool active = false;
	};

public:
	explicit CustomAggNode(MemoryPool& pool, const QualifiedName& aName = {},
		ValueListNode* aArgs = nullptr);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(args);
		holder.add(dsqlFilter);
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	bool dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const override;
	void setParameterName(dsql_par* parameter) const override;
	void genBlr(DsqlCompilerScratch* dsqlScratch) override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass1(thread_db* tdbb, CompilerScratch* csb) override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggFinish(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) override;

private:
	bool invoke(thread_db* tdbb, Request* request, AggregateFunctionPhase phase) const;
	void cleanupRequest(thread_db* tdbb, Impure* impure) const;

public:
	QualifiedName name;
	NestConst<ValueListNode> args;
	NestConst<BoolExprNode> dsqlFilter;
	NestConst<Firebird::ObjectsArray<MetaName>> dsqlArgNames;
	SubRoutine<Function> function;
	dsql_udf* dsqlFunction = nullptr;

private:
	ULONG inputImpure = 0;
	ULONG outputImpure = 0;
	ULONG customImpure = 0;
};


class AnyValueAggNode final : public AggNode
{
public:
	explicit AnyValueAggNode(MemoryPool& pool, ValueExprNode* aArg = nullptr);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;
};

// A fixed-size accumulator belongs to one group in one execution. Its descriptor
// points into its own storage, so a live state must never be copied or moved.
class AggregateState
{
public:
	AggregateState() = default;
	AggregateState(const AggregateState&) = delete;
	AggregateState& operator=(const AggregateState&) = delete;

	bool init(const AggNode& node);
	void pass(thread_db* tdbb, Request* request);
	// An evaluated SQL NULL is skipped except for the argument-less COUNT(*).
	void accumulate(thread_db* tdbb, const dsc* value);

	// Append a consecutive group of rows from the same compiled aggregate.
	// Incompatible states return false. Arithmetic errors propagate as usual.
	[[nodiscard]] bool merge(thread_db* tdbb, const AggregateState& source);
	dsc* result(impure_value& temp);
	void finish();

	// Pointer-free representation for a spillable buffer owned by one aggregate map.
	struct Partial
	{
		SINT64 count;
		SINT64 minPrefix;
		SINT64 maxPrefix;
		UCHAR dtype;
		SCHAR scale;
		USHORT length;
		SSHORT subType;
		UCHAR value[sizeof(Firebird::Int128)];
	};

	void storePartial(UCHAR* dest) const;
	void mergePartial(thread_db* tdbb, const UCHAR* src);

	struct Value : impure_value_ex
	{
		// Bounds of the running total for SUM with a BIGINT accumulator.
		SINT64 minPrefix;
		SINT64 maxPrefix;
	};

private:
	const StatefulAggNode* m_node = nullptr;
	Value m_value = {};
};

// Only aggregates with self-contained storage can opt in. Merging may
// require stronger guarantees than maintaining independent groups.
class StatefulAggNode : public AggNode
{
	friend class AggregateState;

public:
	// Some accumulators require the original group order even without merging.
	virtual bool supportsRollup() const { return true; }
	virtual bool supportsMerge() const = 0;
	virtual bool supportsPartial() const { return false; }

protected:
	using AggNode::AggNode;
	using State = AggregateState::Value;

	void addToTotal(thread_db* tdbb, impure_value_ex& state, const dsc* value, SINT64 count = 1) const;

	virtual void initState(impure_value_ex& state) const = 0;
	virtual void addValue(thread_db* tdbb, State& state, const dsc* value) const = 0;
	virtual void mergeStates(thread_db* tdbb, State& target, const State& source) const = 0;
	virtual dsc* getResult(impure_value_ex& state, impure_value& temp) const;
};

class AvgAggNode final : public StatefulAggNode
{
public:
	explicit AvgAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg = NULL);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	const char* getCompatDialectVerb() override
	{
		return "avg";
	}

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

	const StatefulAggNode* getIndependentAgg() const override;
	bool supportsMerge() const override;
	bool supportsPartial() const override { return supportsMerge(); }
	bool supportsAggRemove(bool ignoreOrder) const override;
	void aggRemove(thread_db* tdbb, Request* request, dsc* desc) const override;

protected:
	void initState(impure_value_ex& state) const override;
	void addValue(thread_db* tdbb, State& state, const dsc* value) const override;
	void mergeStates(thread_db* tdbb, State& target, const State& source) const override;
	dsc* getResult(impure_value_ex& state, impure_value& temp) const override;

	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	void outputDesc(dsc* desc) const;
	ULONG tempImpure;
	UCHAR m_inputType = dtype_unknown;
};

class ListAggNode final : public AggNode
{
public:
	explicit ListAggNode(MemoryPool& pool, bool aDistinct, ValueExprNode* aArg = nullptr,
			ValueExprNode* aDelimiter = nullptr, ValueListNode* aOrderClause = nullptr);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	unsigned getCapabilities() const override
	{
		return CAP_WANTS_AGG_CALLS;
	}

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(delimiter);
	}

	bool dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const override;

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void genBlr(DsqlCompilerScratch* dsqlScratch) override;

	bool setParameterType(DsqlCompilerScratch* dsqlScratch,
		std::function<void (dsc*)> makeDesc, bool forceVarChar) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggFinish(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	NestConst<ValueExprNode> delimiter;
	NestConst<ValueListNode> dsqlOrderClause;
};

class PercentileAggNode final : public AggNode
{
public:
	enum PercentileType : UCHAR
	{
		TYPE_PERCENTILE_CONT,
		TYPE_PERCENTILE_DISC
	};

	struct PercentileImpure
	{
		SINT64 vlux_count;
		double percentile;
		double rn;
		SINT64 crn;
		SINT64 frn;
	};

	explicit PercentileAggNode(MemoryPool& pool, PercentileType aType, ValueExprNode* aArg = nullptr,
		ValueListNode* aOrderClause = nullptr);

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	unsigned getCapabilities() const override
	{
		return CAP_WANTS_AGG_CALLS;
	}

	bool dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const override;

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(valueArg);
	}

	bool dsqlInvalidReferenceFinder(InvalidReferenceFinder& visitor) override;

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void genBlr(DsqlCompilerScratch* dsqlScratch) override;

	void makeSortDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;

	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	bool aggPass(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	const PercentileType type;
	NestConst<ValueExprNode> valueArg;
	NestConst<ValueListNode> dsqlOrderClause;
	ULONG percentileImpureOffset = 0;
};

class RankAggNode final : public AggNode
{
public:
	enum RankType : UCHAR
	{
		TYPE_RANK,
		TYPE_DENSE_RANK,
		TYPE_PERCENT_RANK,
		TYPE_CUME_DIST
	};

	struct Impure
	{
		impure_value* orderValues;
		uint64_t vlux_count;
		uint64_t vlux_rank;
		uint64_t vlux_dense_rank;
	};

	explicit RankAggNode(MemoryPool& pool, RankType aType,
		ValueListNode* aArgList = nullptr, ValueListNode* aOrderClause = nullptr);

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	unsigned getCapabilities() const override
	{
		return 0;
	}

	bool isVariadicArgs() const override
	{
		return true;
	}

	bool dsqlMatch(DsqlCompilerScratch* dsqlScratch, const ExprNode* other, bool ignoreMapCast) const override;

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		ValueExprNode::getChildren(holder, dsql);

		for (FB_SIZE_T i = 0; i < valueListArg->items.getCount(); i++)
			holder.add(valueListArg->items[i]);
	}

	bool dsqlInvalidReferenceFinder(InvalidReferenceFinder& visitor) override;

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void genBlr(DsqlCompilerScratch* dsqlScratch) override;

	void makeSortDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;

	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	int lookForChange(thread_db* tdbb, Request* request, UCHAR* data, impure_value* values) const;
	void cacheValues(thread_db* tdbb, Request* request, UCHAR* data, impure_value* values) const;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggFinish(thread_db* tdbb, Request* request) const override;
	bool aggPass(thread_db* tdbb, Request* request) const override;
	dsc* execute(thread_db* tdbb, Request* request) const override;

	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	const RankType type;
	NestConst<ValueListNode> valueListArg;
	NestConst<ValueListNode> dsqlOrderClause;
	ULONG impureArgsOffset = 0;
	ULONG m_impureOrder = 0;
};

class CountAggNode final : public StatefulAggNode
{
public:
	explicit CountAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg = NULL);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void genBlr(DsqlCompilerScratch* dsqlScratch) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

	const StatefulAggNode* getIndependentAgg() const override;
	bool supportsMerge() const override;
	bool supportsPartial() const override { return supportsMerge(); }
	bool supportsAggRemove(bool ignoreOrder) const override;
	void aggRemove(thread_db* tdbb, Request* request, dsc* desc) const override;

protected:
	void initState(impure_value_ex& state) const override;
	void addValue(thread_db* tdbb, State& state, const dsc* value) const override;
	void mergeStates(thread_db* tdbb, State& target, const State& source) const override;
	dsc* getResult(impure_value_ex& state, impure_value& temp) const override;

	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;
};

class SumAggNode final : public StatefulAggNode
{
public:
	explicit SumAggNode(MemoryPool& pool, bool aDistinct, bool aDialect1, ValueExprNode* aArg = NULL);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	const char* getCompatDialectVerb() override
	{
		return "sum";
	}

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

	const StatefulAggNode* getIndependentAgg() const override;
	bool supportsRollup() const override;
	bool supportsMerge() const override;
	bool supportsPartial() const override { return supportsMerge(); }
	bool supportsAggRemove(bool ignoreOrder) const override;
	void aggRemove(thread_db* tdbb, Request* request, dsc* desc) const override;

protected:
	void initState(impure_value_ex& state) const override;
	void addValue(thread_db* tdbb, State& state, const dsc* value) const override;
	void mergeStates(thread_db* tdbb, State& target, const State& source) const override;

	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	UCHAR m_inputType = dtype_unknown;
};

class MaxMinAggNode final : public StatefulAggNode
{
public:
	enum MaxMinType
	{
		TYPE_MAX,
		TYPE_MIN
	};

	explicit MaxMinAggNode(MemoryPool& pool, MaxMinType aType, ValueExprNode* aArg = NULL);

	static DmlNode* parse(thread_db* tdbb, MemoryPool& pool, CompilerScratch* csb, const UCHAR blrOp);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggFinish(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

	const StatefulAggNode* getIndependentAgg() const override;
	bool supportsMerge() const override;
	bool supportsPartial() const override { return supportsMerge(); }
	bool supportsAggRemove(bool ignoreOrder) const override
	{
		return !ignoreOrder;
	}

	void prepareAggRemove(CompilerScratch* csb) override;
	bool isAggRemoveAvailable(Request* request) const override;
	void aggRemove(thread_db* tdbb, Request* request, dsc* desc) const override;

protected:
	void initState(impure_value_ex& state) const override;
	void addValue(thread_db* tdbb, State& state, const dsc* value) const override;
	void mergeStates(thread_db* tdbb, State& target, const State& source) const override;
	void consider(thread_db* tdbb, impure_value_ex& state, const dsc* value) const;

	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

private:
	class MonotonicQueue;

	struct QueueImpure
	{
		MonotonicQueue* queue;
		bool disabled;	// the queue used too much memory, until aggFinish
	};

public:
	const MaxMinType type;

private:
	ULONG queueImpure = 0;	// QueueImpure offset, when aggRemove may be used
	bool m_fixed = false;
};

class BinAggNode final : public AggNode
{
public:
    enum BinType : UCHAR
	{
        TYPE_BIN_AND,
		TYPE_BIN_OR,
		TYPE_BIN_XOR,
		TYPE_BIN_XOR_DISTINCT
	};

	explicit BinAggNode(MemoryPool& pool, BinType aType, ValueExprNode* aArg = nullptr);

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

public:
	const BinType type;
};

class StdDevAggNode final : public AggNode
{
public:
	enum StdDevType
	{
		TYPE_STDDEV_SAMP,
		TYPE_STDDEV_POP,
		TYPE_VAR_SAMP,
		TYPE_VAR_POP
	};

	union StdDevImpure
	{
		struct
		{
			double x, x2;
		} dbl;
		struct
		{
			Firebird::Decimal128 x, x2;
		} dec;
	};

	explicit StdDevAggNode(MemoryPool& pool, StdDevType aType, ValueExprNode* aArg = NULL);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

public:
	const StdDevType type;

private:
	ULONG impure2Offset;
};

class CorrAggNode final : public AggNode
{
public:
	enum CorrType
	{
		TYPE_COVAR_SAMP,
		TYPE_COVAR_POP,
		TYPE_CORR
	};

	union CorrImpure
	{
		struct
		{
			double x, x2, y, y2, xy;
		} dbl;
		struct
		{
			Firebird::Decimal128 x, x2, y, y2, xy;
		} dec;
	};

	explicit CorrAggNode(MemoryPool& pool, CorrType aType,
		ValueExprNode* aArg = NULL, ValueExprNode* aArg2 = NULL);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(arg2);
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	bool aggPass(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

public:
	const CorrType type;
	NestConst<ValueExprNode> arg2;

private:
	ULONG impure2Offset;
};

class RegrAggNode final : public AggNode
{
public:
	enum RegrType
	{
		TYPE_REGR_AVGX,
		TYPE_REGR_AVGY,
		TYPE_REGR_INTERCEPT,
		TYPE_REGR_R2,
		TYPE_REGR_SLOPE,
		TYPE_REGR_SXX,
		TYPE_REGR_SXY,
		TYPE_REGR_SYY
	};

	union RegrImpure
	{
		struct
		{
			double x, x2, y, y2, xy;
		} dbl;
		struct
		{
			Firebird::Decimal128 x, x2, y, y2, xy;
		} dec;
	};

	explicit RegrAggNode(MemoryPool& pool, RegrType aType,
		ValueExprNode* aArg = NULL, ValueExprNode* aArg2 = NULL);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(arg2);
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;
	AggNode* pass2(thread_db* tdbb, CompilerScratch* csb) override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	bool aggPass(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

public:
	const RegrType type;
	NestConst<ValueExprNode> arg2;

private:
	ULONG impure2Offset;
};

class RegrCountAggNode final : public AggNode
{
public:
	explicit RegrCountAggNode(MemoryPool& pool,
		ValueExprNode* aArg = NULL, ValueExprNode* aArg2 = NULL);

	unsigned getCapabilities() const override
	{
		return CAP_RESPECTS_WINDOW_FRAME | CAP_WANTS_AGG_CALLS;
	}

	void parseArgs(thread_db* tdbb, CompilerScratch* csb, unsigned count) override;

	void getChildren(NodeRefsHolder& holder, bool dsql) const override
	{
		AggNode::getChildren(holder, dsql);
		holder.add(arg2);
	}

	Firebird::string internalPrint(NodePrinter& printer) const override;
	void make(DsqlCompilerScratch* dsqlScratch, dsc* desc) override;
	void getDesc(thread_db* tdbb, CompilerScratch* csb, dsc* desc) override;
	ValueExprNode* copy(thread_db* tdbb, NodeCopier& copier) const override;

	void aggInit(thread_db* tdbb, Request* request) const override;
	bool aggPass(thread_db* tdbb, Request* request) const override;
	void aggPass(thread_db* tdbb, Request* request, dsc* desc) const override;
	dsc* aggExecute(thread_db* tdbb, Request* request) const override;

protected:
	AggNode* dsqlCopy(DsqlCompilerScratch* dsqlScratch) /*const*/ override;

public:
	NestConst<ValueExprNode> arg2;
};

} // namespace

#endif // DSQL_AGG_NODES_H
