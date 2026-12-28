/*
 *	PROGRAM:		Firebird Engine Tests
 *	MODULE:			GroupingSetsTest.cpp
 *	DESCRIPTION:	Unit tests for native grouping sets (rollup-chain decomposition,
 *					ImpureGrouping bitmask, GroupingClause/GroupingNode AST).
 */

#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../common/classes/alloc.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/RecordSourceNodes.h"
#include "../jrd/exe.h"

using namespace Firebird;
using namespace Jrd;

namespace
{
	AggregateSourceNode::GroupingSet makeSet(MemoryPool& pool, std::initializer_list<USHORT> dims)
	{
		AggregateSourceNode::GroupingSet set(pool);
		for (const USHORT d : dims)
			set.dims.add(d);
		return set;
	}
}

BOOST_AUTO_TEST_SUITE(GroupingSetsTests)

BOOST_AUTO_TEST_CASE(ImpureGroupingBitmaskTest)
{
	ImpureGrouping mask;
	mask.clear();

	for (USHORT i = 0; i < 255; ++i)
		BOOST_CHECK(!mask.test(i));

	mask.set(0);
	mask.set(63);
	mask.set(64);
	mask.set(127);
	mask.set(128);
	mask.set(254);

	BOOST_CHECK(mask.test(0));
	BOOST_CHECK(!mask.test(1));
	BOOST_CHECK(mask.test(63));
	BOOST_CHECK(mask.test(64));
	BOOST_CHECK(!mask.test(65));
	BOOST_CHECK(mask.test(127));
	BOOST_CHECK(mask.test(128));
	BOOST_CHECK(mask.test(254));
	BOOST_CHECK(!mask.test(255));
}

BOOST_AUTO_TEST_CASE(DecomposeRollupSingleChainTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	ObjectsArray<AggregateSourceNode::GroupingSet> sets(*pool);
	sets.add(makeSet(*pool, {0, 1, 2}));
	sets.add(makeSet(*pool, {0, 1}));
	sets.add(makeSet(*pool, {0}));
	sets.add(makeSet(*pool, {}));

	ObjectsArray<AggregateSourceNode::RollupChain> chains(*pool);
	AggregateSourceNode::decomposeGroupingSets(*pool, sets, chains);

	// ROLLUP(a, b, c) must decompose into a SINGLE chain (zero BufferedStream!)
	BOOST_REQUIRE_EQUAL(chains.getCount(), 1u);
	const auto& chain = chains[0];
	BOOST_REQUIRE_EQUAL(chain.keyDims.getCount(), 3u);
	BOOST_CHECK_EQUAL(chain.keyDims[0], 0u);
	BOOST_CHECK_EQUAL(chain.keyDims[1], 1u);
	BOOST_CHECK_EQUAL(chain.keyDims[2], 2u);

	BOOST_REQUIRE_EQUAL(chain.levels.getCount(), 4u);
	BOOST_CHECK_EQUAL(chain.levels[0].prefixLen, 0u);
	BOOST_CHECK_EQUAL(chain.levels[1].prefixLen, 1u);
	BOOST_CHECK_EQUAL(chain.levels[2].prefixLen, 2u);
	BOOST_CHECK_EQUAL(chain.levels[3].prefixLen, 3u);

	for (const auto& lvl : chain.levels)
		BOOST_CHECK_EQUAL(lvl.repeatCount, 1u);
}

BOOST_AUTO_TEST_CASE(DecomposeCube2OptimalChainsTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	ObjectsArray<AggregateSourceNode::GroupingSet> sets(*pool);
	sets.add(makeSet(*pool, {0, 1}));
	sets.add(makeSet(*pool, {0}));
	sets.add(makeSet(*pool, {1}));
	sets.add(makeSet(*pool, {}));

	ObjectsArray<AggregateSourceNode::RollupChain> chains(*pool);
	AggregateSourceNode::decomposeGroupingSets(*pool, sets, chains);

	// CUBE(a, b) = 4 sets -> Dilworth minimum 2 chains
	BOOST_REQUIRE_EQUAL(chains.getCount(), 2u);

	FB_SIZE_T totalLevels = 0;
	for (const auto& chain : chains)
		totalLevels += chain.levels.getCount();
	BOOST_CHECK_EQUAL(totalLevels, 4u);
}

BOOST_AUTO_TEST_CASE(DecomposeCube3OptimalChainsTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	ObjectsArray<AggregateSourceNode::GroupingSet> sets(*pool);
	sets.add(makeSet(*pool, {0, 1, 2}));
	sets.add(makeSet(*pool, {0, 1}));
	sets.add(makeSet(*pool, {0, 2}));
	sets.add(makeSet(*pool, {1, 2}));
	sets.add(makeSet(*pool, {0}));
	sets.add(makeSet(*pool, {1}));
	sets.add(makeSet(*pool, {2}));
	sets.add(makeSet(*pool, {}));

	ObjectsArray<AggregateSourceNode::RollupChain> chains(*pool);
	AggregateSourceNode::decomposeGroupingSets(*pool, sets, chains);

	// CUBE(a, b, c) = 8 sets -> Dilworth minimum 3 chains
	BOOST_REQUIRE_EQUAL(chains.getCount(), 3u);

	FB_SIZE_T totalLevels = 0;
	for (const auto& chain : chains)
		totalLevels += chain.levels.getCount();
	BOOST_CHECK_EQUAL(totalLevels, 8u);
}

BOOST_AUTO_TEST_CASE(DecomposeDuplicateSetsRepeatCountTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	ObjectsArray<AggregateSourceNode::GroupingSet> sets(*pool);
	sets.add(makeSet(*pool, {0, 1}));
	sets.add(makeSet(*pool, {0, 1}));
	sets.add(makeSet(*pool, {0}));
	sets.add(makeSet(*pool, {}));
	sets.add(makeSet(*pool, {}));
	sets.add(makeSet(*pool, {}));

	ObjectsArray<AggregateSourceNode::RollupChain> chains(*pool);
	AggregateSourceNode::decomposeGroupingSets(*pool, sets, chains);

	// Duplicate sets collapse into repeatCount within a single chain
	BOOST_REQUIRE_EQUAL(chains.getCount(), 1u);
	const auto& chain = chains[0];
	BOOST_REQUIRE_EQUAL(chain.levels.getCount(), 3u);
	BOOST_CHECK_EQUAL(chain.levels[0].prefixLen, 0u);
	BOOST_CHECK_EQUAL(chain.levels[0].repeatCount, 3u);
	BOOST_CHECK_EQUAL(chain.levels[1].prefixLen, 1u);
	BOOST_CHECK_EQUAL(chain.levels[1].repeatCount, 1u);
	BOOST_CHECK_EQUAL(chain.levels[2].prefixLen, 2u);
	BOOST_CHECK_EQUAL(chain.levels[2].repeatCount, 2u);
}

BOOST_AUTO_TEST_CASE(DecomposeEmptySetsOnlyTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	ObjectsArray<AggregateSourceNode::GroupingSet> sets(*pool);
	sets.add(makeSet(*pool, {}));
	sets.add(makeSet(*pool, {}));

	ObjectsArray<AggregateSourceNode::RollupChain> chains(*pool);
	AggregateSourceNode::decomposeGroupingSets(*pool, sets, chains);

	BOOST_REQUIRE_EQUAL(chains.getCount(), 1u);
	BOOST_CHECK(chains[0].keyDims.isEmpty());
	BOOST_REQUIRE_EQUAL(chains[0].levels.getCount(), 1u);
	BOOST_CHECK_EQUAL(chains[0].levels[0].prefixLen, 0u);
	BOOST_CHECK_EQUAL(chains[0].levels[0].repeatCount, 2u);
}

BOOST_AUTO_TEST_CASE(GroupingNodeDescriptorAndReturnTypeTest)
{
	AutoMemoryPool pool(MemoryPool::createPool());
	auto* single = FB_NEW_POOL(*pool) GroupingNode(*pool, nullptr, false);
	single->dimIndices.add(0);
	single->setDsqlDesc();

	BOOST_CHECK(!single->returnsInt64());
	BOOST_CHECK_EQUAL(single->getDsqlDesc().dsc_dtype, dtype_long);
	BOOST_CHECK_EQUAL(std::string(single->getDsqlFunctionName()), "GROUPING");

	auto* multi = FB_NEW_POOL(*pool) GroupingNode(*pool, nullptr, true);
	multi->dimIndices.add(0);
	multi->dimIndices.add(1);
	multi->setDsqlDesc();

	BOOST_CHECK(multi->returnsInt64());
	BOOST_CHECK_EQUAL(multi->getDsqlDesc().dsc_dtype, dtype_int64);
	BOOST_CHECK_EQUAL(std::string(multi->getDsqlFunctionName()), "GROUPING_ID");
}

BOOST_AUTO_TEST_SUITE_END()
