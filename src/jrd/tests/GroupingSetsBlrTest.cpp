#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../jrd/RecordSourceNodes.h"
#include "../jrd/par_proto.h"
#include "../yvalve/gds_proto.h"

#include <limits>
#include <string>
#include <vector>

using namespace Firebird;
using namespace Jrd;

namespace {

using Bytes = std::vector<UCHAR>;

// ROLLUP(a, b, c) with GROUPING(b), GROUPING_ID(c, a, b) and SUM(x).
// Literals stand in for the input columns.
const Bytes rollupDesc = {
	blr_grouping_sets, 1, 3,
	blr_literal, blr_long, 0, 1, 0, 0, 0,
	blr_literal, blr_long, 0, 2, 0, 0, 0,
	blr_literal, blr_long, 0, 3, 0, 0, 0,
	4, 0, 7, 3, 1, 0,
	2, 0, 0, 0, 0, 1, 0, 1,
	2, 0, 2, 0, 1, 1, 3, 0, 3, 2, 0, 1
};

Bytes withMap(const Bytes& map)
{
	Bytes body(rollupDesc);
	body.insert(body.end(), map.begin(), map.end());
	return body;
}

const Bytes rollup = withMap({blr_map, 1, 0, 4, 0, blr_agg_total, blr_literal, blr_long, 0, 4, 0, 0, 0});

Bytes aggregate(const Bytes& body)
{
	Bytes blr = {blr_version5, blr_aggregate, 0, blr_rse, 0, blr_end};
	blr.insert(blr.end(), body.begin(), body.end());
	blr.push_back(blr_eoc);
	return blr;
}

struct GroupingSetsParser
{
	ThreadContextHolder context;
	AutoMemoryPool pool{MemoryPool::createPool()};
	Jrd::ContextPoolHolder holder{context, &*pool};

	const GroupingSetsDesc* descriptor(const Bytes& body)
	{
		auto csb = FB_NEW_POOL(*pool) CompilerScratch(*pool);
		csb->blrVersion = 5;
		csb->csb_blr_reader = BlrReader(body.data(), static_cast<unsigned>(body.size()));
		const auto desc = GroupingSetsDesc::parse(context, csb);
		BOOST_REQUIRE_EQUAL(csb->csb_blr_reader.peekByte(), blr_map);
		return desc;
	}

	ISC_STATUS parse(const Bytes& blr)
	{
		try
		{
			AutoPtr<CompilerScratch> csb(PAR_parse(context, blr.data(),
				static_cast<unsigned>(blr.size()), false, 0, nullptr));
			return 0;
		}
		catch (const status_exception& ex)
		{
			return ex.value()[1];
		}
	}
};

int printBlr(const Bytes& blr, std::string& output)
{
	return fb_print_blr(blr.data(), static_cast<ULONG>(blr.size()),
		[](void* arg, SSHORT, const char* line)
		{
			*static_cast<std::string*>(arg) += line;
		}, &output, 0);
}

} // namespace

BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_FIXTURE_TEST_SUITE(GroupingSetsBlrSuite, GroupingSetsParser)

BOOST_AUTO_TEST_CASE(RollupDescriptor)
{
	const auto desc = descriptor(rollup);
	BOOST_CHECK_EQUAL(desc->keys.getCount(), 3u);
	BOOST_CHECK_EQUAL(desc->setCount, 4);
	BOOST_REQUIRE_EQUAL(desc->keyOutputs.getCount(), 2u);
	BOOST_CHECK_EQUAL(desc->keyOutputs[1].fieldId, 1);
	BOOST_CHECK_EQUAL(desc->keyOutputs[1].keyId, 1);
	BOOST_REQUIRE_EQUAL(desc->indicators.getCount(), 2u);
	BOOST_CHECK_EQUAL(desc->indicators[1].fieldId, 3);

	const int expected[] = {0, 4, 5, 7};
	for (unsigned i = 0; i < desc->setCount; ++i)
	{
		BOOST_CHECK_EQUAL(desc->indicator(i, 0), i >= 2 ? 1 : 0);
		BOOST_CHECK_EQUAL(desc->indicator(i, 1), expected[i]);
	}

	// Until execution is implemented, a valid descriptor must be recognized
	// and rejected as unsupported, not interpreted as a scalar aggregate.
	BOOST_CHECK_EQUAL(parse(aggregate(rollup)), isc_wish_list);
}

BOOST_AUTO_TEST_CASE(EmptyAndRepeatedSets)
{
	const Bytes empty = {blr_grouping_sets, 1, 0, 2, 0, 0, 0, 0, 0, blr_map, 0, 0};
	const auto desc = descriptor(empty);
	BOOST_CHECK_EQUAL(desc->setCount, 2);
	BOOST_CHECK(desc->masks.isEmpty());
	BOOST_CHECK_EQUAL(parse(aggregate(empty)), isc_wish_list);

	// Interleave the three types of output fields. Repeat a set and an argument.
	const Bytes repeated = {blr_grouping_sets, 1, 1, blr_null, 3, 0, 1, 0, 1,
		1, 0, 2, 0, 0, 1, 0, 0, 0, 2, 0, 0, blr_map, 1, 0, 1, 0, blr_agg_count};
	const auto other = descriptor(repeated);
	BOOST_CHECK_EQUAL(other->indicator(0, 0), 0);
	BOOST_CHECK_EQUAL(other->indicator(1, 0), 3);
	BOOST_CHECK_EQUAL(other->indicator(2, 0), 0);
	BOOST_CHECK_EQUAL(parse(aggregate(repeated)), isc_wish_list);
}

BOOST_AUTO_TEST_CASE(LargeMasksAndIndicators)
{
	Bytes body = {blr_grouping_sets, 1, 255};
	body.insert(body.end(), 255, blr_null);
	body.insert(body.end(), {2, 0, 0x80, 1});
	body.insert(body.end(), 29, 0);
	body.push_back(0x40);
	body.insert(body.end(), 32, 0);
	body.insert(body.end(), {0, 0, 1, 0, 0, 0, 63});
	body.insert(body.end(), 63, 254);
	body.insert(body.end(), {blr_map, 0, 0});
	const auto desc = descriptor(body);
	BOOST_CHECK(!desc->contains(0, 6));
	BOOST_CHECK(desc->contains(0, 7));
	BOOST_CHECK(desc->contains(0, 8));
	BOOST_CHECK(desc->contains(0, 254));
	BOOST_CHECK_EQUAL(desc->indicator(0, 0), 0);
	BOOST_CHECK_EQUAL(desc->indicator(1, 0), std::numeric_limits<SINT64>::max());
	BOOST_CHECK_EQUAL(parse(aggregate(body)), isc_wish_list);
	std::string output;
	BOOST_CHECK_EQUAL(printBlr(aggregate(body), output), 0);

	Bytes many = {blr_grouping_sets, 1, 1, blr_null, 0, 16};
	many.insert(many.end(), 4096, 1);
	many.insert(many.end(), {0, 0, 0, 0, blr_map, 0, 0});
	BOOST_CHECK_EQUAL(parse(aggregate(many)), isc_wish_list);
}

BOOST_AUTO_TEST_CASE(PrintAndLegacy)
{
	std::string output;
	BOOST_REQUIRE_EQUAL(printBlr(aggregate(rollup), output), 0);
	BOOST_CHECK(output.find("blr_grouping_sets") != std::string::npos);
	BOOST_CHECK(output.find("blr_map") != std::string::npos);
	BOOST_CHECK(output.find("blr_agg_total") != std::string::npos);
	BOOST_CHECK(output.find("blr_eoc") != std::string::npos);

	const auto legacy = aggregate({blr_group_by, 1, blr_null, blr_map, 1, 0, 0, 0, blr_agg_count});
	BOOST_CHECK_EQUAL(parse(legacy), 0);
	output.clear();
	BOOST_REQUIRE_EQUAL(printBlr(legacy, output), 0);
	BOOST_CHECK(output.find("blr_group_by") != std::string::npos);
	BOOST_CHECK(output.find("blr_grouping_sets") == std::string::npos);
	BOOST_CHECK_EQUAL(parse(aggregate({blr_group_by, 0, blr_map, 0, 0})), 0);
}

// The last expression may end immediately before blr_eoc. In particular,
// the encoded lengths of zoned and numeric literals differ from dsc_length.
BOOST_AUTO_TEST_CASE(LiteralBoundaries)
{
	const Bytes literals[] = {
		{blr_bool, 1},
		{blr_long, 0, 1, 0, 0, 0},
		{blr_int64, 0, 1, 0, 0, 0, 0, 0, 0, 0},
		{blr_text, 3, 0, 'a', 'b', 'c'},
		{blr_double, 4, 0, '1', '.', '2', '5'},
		{blr_sql_time_tz, 0, 0, 0, 0, 0, 0},
		{blr_timestamp_tz, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}
	};
	for (const auto& literal : literals)
	{
		Bytes blr = {blr_version5, blr_literal};
		blr.insert(blr.end(), literal.begin(), literal.end());
		blr.push_back(blr_eoc);
		BOOST_CHECK_EQUAL(parse(blr), 0);
		blr.pop_back();
		BOOST_CHECK_EQUAL(parse(blr), isc_invalid_blr);
		blr.pop_back();
		BOOST_CHECK_EQUAL(parse(blr), isc_invalid_blr);
	}
}

BOOST_AUTO_TEST_CASE(UnsignedMapCount)
{
	// A count with the high bit set must not terminate the printer's map loop.
	Bytes body = {blr_grouping_sets, 1, 0, 1, 0, 0, 0, 0, 0, blr_map, 1, 128};
	for (unsigned i = 0; i < 32769; ++i)
		body.insert(body.end(), {static_cast<UCHAR>(i), static_cast<UCHAR>(i >> 8), blr_agg_count});

	std::string output;
	BOOST_CHECK_EQUAL(printBlr(aggregate(body), output), 0);
}

BOOST_AUTO_TEST_CASE(InvalidDescriptors)
{
	const Bytes invalid[] = {
		{blr_grouping_sets, 2},	// unknown version
		{blr_grouping_sets, 1, 0, 0, 0},	// no sets
		{blr_grouping_sets, 1, 0, 1, 16},	// 4097 sets
		{blr_grouping_sets, 1, 1, blr_agg_count, 1, 0, 1, 0, 0, 0, 0},
		{blr_grouping_sets, 1, 1, blr_null, 1, 0, 2, 0, 0, 0, 0},	// unused bit
		{blr_grouping_sets, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0},	// missing key
		{blr_grouping_sets, 1, 1, blr_null, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0},
		{blr_grouping_sets, 1, 1, blr_null, 1, 0, 1, 0, 0, 1, 0, 0, 0, 64},
		{blr_grouping_sets, 1, 1, blr_null, 1, 0, 1, 0, 0, 1, 0, 0, 0, 1, 1}
	};
	for (auto body : invalid)
	{
		body.insert(body.end(), {blr_map, 0, 0});
		BOOST_CHECK_EQUAL(parse(aggregate(body)), isc_invalid_blr);
	}

	const auto blr = aggregate(rollup);
	for (size_t size = 6; size < blr.size() - 1; ++size)
	{
		const Bytes truncated(blr.begin(), blr.begin() + size);
		BOOST_CHECK_EQUAL(parse(truncated), isc_invalid_blr);
		std::string output;
		BOOST_CHECK_NE(printBlr(truncated, output), 0);
	}
}

BOOST_AUTO_TEST_CASE(InvalidMaps)
{
	// Parsing a named aggregate needs the database's metadata dictionary.
	context->setDatabase(Database::create(nullptr, false));

	const Bytes maps[] = {
		{blr_group_by, 0},
		{blr_map, 1, 0, 0, 0, blr_agg_count},	// duplicate key output
		{blr_map, 1, 0, 3, 0, blr_agg_count},	// duplicate indicator
		{blr_map, 1, 0, 5, 0, blr_agg_count},	// gap
		{blr_map, 1, 0, 4, 0, blr_null},
		{blr_map, 1, 0, 4, 0, blr_agg_function, 10,
			'R', 'O', 'W', '_', 'N', 'U', 'M', 'B', 'E', 'R', 0}
	};
	for (const auto& map : maps)
		BOOST_CHECK_EQUAL(parse(aggregate(withMap(map))), isc_invalid_blr);

	Database::destroy(context->getDatabase());
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
