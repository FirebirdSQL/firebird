#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../dsql/AggNodes.h"
#include "../dsql/BoolNodes.h"
#include "../dsql/DsqlCompilerScratch.h"
#include "../dsql/ExprNodes.h"
#include "../dsql/GroupingSets.h"
#include "../dsql/Visitors.h"
#include "../dsql/dsql.h"
#include "../dsql/make_proto.h"
#include "../dsql/pass1_proto.h"
#include "../jrd/Attachment.h"
#include "../jrd/btr.h"
#include "../jrd/RecordSourceNodes.h"
#include "../jrd/cmp_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/par_proto.h"
#include "../jrd/recsrc/RecordSource.h"
#include "../jrd/trace/TraceManager.h"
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

	CompilerScratch* parseBlr(const Bytes& blr)
	{
		return PAR_parse(context, blr.data(), static_cast<ULONG>(blr.size()), false, 0, nullptr);
	}

	ISC_STATUS parse(const Bytes& blr)
	{
		try
		{
			AutoPtr<CompilerScratch> csb(parseBlr(blr));
			return 0;
		}
		catch (const status_exception& ex)
		{
			return ex.value()[1];
		}
	}
};

// Compile a SELECT with a zero-stream input. This exercises the real DSQL
// passes and aggregate generator without requiring an attached database.
struct GroupingSetsCompiler : GroupingSetsParser
{
	using Type = GroupingClause::Element::Type;

	GroupingSetsCompiler()
	{
		context->setDatabase(Database::create(nullptr, false));
		// There is no attachment for JRD_reschedule during expression matching.
		context->tdbb_quantum = std::numeric_limits<SLONG>::max();
	}

	~GroupingSetsCompiler()
	{
		Database::destroy(context->getDatabase());
	}

	ValueListNode* list(std::initializer_list<int> values)
	{
		auto result = FB_NEW_POOL(*pool) ValueListNode(*pool);
		for (int value : values)
			result->add(MAKE_const_slong(value));
		return result;
	}

	GroupingClause* clause()
	{
		return FB_NEW_POOL(*pool) GroupingClause(*pool);
	}

	SelectExprNode* selectExpr(ValueListNode* projection, GroupingClause* group = nullptr)
	{
		auto rse = FB_NEW_POOL(*pool) RseNode(*pool);
		rse->dsqlFrom = FB_NEW_POOL(*pool) RecSourceListNode(*pool, 0u);
		rse->dsqlSelectList = projection;
		rse->dsqlGroup = group;
		auto query = FB_NEW_POOL(*pool) SelectExprNode(*pool);
		query->querySpec = rse;
		return query;
	}

	Bytes compile(ValueListNode* projection, GroupingClause* group, UCHAR aggContext = 0)
	{
		auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
		scratch->clientDialect = SQL_DIALECT_V6;
		auto result = PASS1_rse(scratch, selectExpr(projection, group), nullptr);
		output = result->dsqlSelectList;
		BOOST_REQUIRE(!scratch->groupingScope.spec);
		BOOST_REQUIRE_EQUAL(result->dsqlStreams->items.getCount(), 1u);
		auto source = nodeAs<AggregateSourceNode>(result->dsqlStreams->items[0]);
		BOOST_REQUIRE(source);
		source->genBlr(scratch);

		const auto& blr = scratch->getBlrData();
		const Bytes header = {blr_aggregate, aggContext, blr_rse, 0, blr_end};
		BOOST_REQUIRE(blr.getCount() > header.size());
		BOOST_REQUIRE_EQUAL_COLLECTIONS(header.begin(), header.end(), blr.begin(), blr.begin() + header.size());
		return Bytes(blr.begin() + header.size(), blr.end());
	}

	ValueListNode* output = nullptr;
};

// Creating the first attachment starts a process-wide trace timer. The unit test
// executable has no provider shutdown to stop it after the last test.
struct TraceCleanup
{
	inline static bool started = false;

	~TraceCleanup()
	{
		if (started)
			TraceManager::shutdown();
	}
};

BOOST_TEST_GLOBAL_FIXTURE(TraceCleanup);

// MOV_compare and the arithmetic conversions use the attachment's decimal status.
struct GroupingStateTest : GroupingSetsCompiler
{
	StableAttachmentPart stable{Attachment::create(context->getDatabase(), nullptr)};

	GroupingStateTest()
	{
		TraceCleanup::started = true;
		auto attachment = stable.getHandle();
		attachment->setStable(&stable);
		stable.manualLock(attachment->att_flags);
		context->setAttachment(attachment);
	}

	~GroupingStateTest()
	{
		context->setAttachment(nullptr);
		Attachment::destroy(stable.getHandle());
	}

	static SINT64 readInt64(AggregateState& state, SCHAR scale = 0)
	{
		impure_value temp = {};
		const auto result = state.result(temp);
		BOOST_REQUIRE(result);
		BOOST_REQUIRE_EQUAL(result->dsc_dtype, dtype_int64);
		BOOST_CHECK_EQUAL(result->dsc_scale, scale);
		return *reinterpret_cast<const SINT64*>(result->dsc_address);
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

	BOOST_CHECK_EQUAL(parse(aggregate(rollup)), 0);
}

BOOST_AUTO_TEST_CASE(EmptyAndRepeatedSets)
{
	const Bytes empty = {blr_grouping_sets, 1, 0, 2, 0, 0, 0, 0, 0, blr_map, 0, 0};
	const auto desc = descriptor(empty);
	BOOST_CHECK_EQUAL(desc->setCount, 2);
	BOOST_CHECK(desc->masks.isEmpty());
	BOOST_CHECK_EQUAL(parse(aggregate(empty)), 0);

	// Interleave the three types of output fields. Repeat a set and an argument.
	const Bytes repeated = {blr_grouping_sets, 1, 1, blr_null, 3, 0, 1, 0, 1,
		1, 0, 2, 0, 0, 1, 0, 0, 0, 2, 0, 0, blr_map, 1, 0, 1, 0, blr_agg_count};
	const auto other = descriptor(repeated);
	BOOST_CHECK_EQUAL(other->indicator(0, 0), 0);
	BOOST_CHECK_EQUAL(other->indicator(1, 0), 3);
	BOOST_CHECK_EQUAL(other->indicator(2, 0), 0);
	BOOST_CHECK_EQUAL(parse(aggregate(repeated)), 0);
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
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
	std::string output;
	BOOST_CHECK_EQUAL(printBlr(aggregate(body), output), 0);

	Bytes many = {blr_grouping_sets, 1, 1, blr_null, 0, 16};
	many.insert(many.end(), 4096, 1);
	many.insert(many.end(), {0, 0, 0, 0, blr_map, 0, 0});
	BOOST_CHECK_EQUAL(parse(aggregate(many)), 0);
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

BOOST_FIXTURE_TEST_SUITE(GroupingSetsCompilerSuite, GroupingSetsCompiler)

BOOST_AUTO_TEST_CASE(CompileAndCopyGroupingSets)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	BOOST_REQUIRE(source->isGroupingSets());
	BOOST_CHECK(!source->isScalarAggregate());
	BOOST_CHECK(!source->group);

	StreamType remap[STREAM_MAP_LENGTH] = {};
	NodeCopier copier(*pool, csb, remap);
	auto copy = source->copy(context, copier);
	BOOST_CHECK_NE(copy->getStream(), source->getStream());
	BOOST_CHECK_EQUAL(copy->map->shellStream, copy->getStream());
	BOOST_CHECK_EQUAL(nodeAs<FieldNode>(copy->map->targetList[0])->fieldStream, copy->getStream());
	BOOST_REQUIRE(copy->groupingSets.getObject() != source->groupingSets.getObject());
	BOOST_CHECK(copy->groupingSets->masks.begin() != source->groupingSets->masks.begin());
	BOOST_CHECK_NE(copy->groupingSets->indicators[1].keys.begin(),
		source->groupingSets->indicators[1].keys.begin());
	BOOST_CHECK_EQUAL(copy->groupingSets->indicator(2, 1), 5);

	copy->pass1(context, csb);
	copy->pass2Rse(context, csb);
	const auto format = csb->csb_rpt[copy->getStream()].csb_format;
	BOOST_REQUIRE(format);
	BOOST_REQUIRE_EQUAL(format->fmt_count, 5);
	BOOST_CHECK(format->fmt_desc[0].isNullable());
	BOOST_CHECK(format->fmt_desc[1].isNullable());
	BOOST_CHECK_EQUAL(format->fmt_desc[2].dsc_dtype, dtype_long);
	BOOST_CHECK_EQUAL(format->fmt_desc[3].dsc_dtype, dtype_int64);
	BOOST_CHECK(!format->fmt_desc[3].isNullable());
	BOOST_CHECK_NE(format->fmt_desc[4].dsc_dtype, dtype_unknown);
}

BOOST_AUTO_TEST_CASE(EmitNullGroupingKeys)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	Record record(*pool, csb->csb_rpt[source->getStream()].csb_format);
	record.nullify();

	// Reuse a record that still holds non-NULL keys from a previous group.
	const UCHAR positions[] = {0, 1, 2};
	impure_value values[3] = {};
	const auto emit = [&](unsigned occurrence)
	{
		record.clearNull(0);
		record.clearNull(1);
		GroupingOutput::emit(context, &record, *source->groupingSets, occurrence, values, positions);
		BOOST_CHECK(record.isNull(0));
		BOOST_CHECK(record.isNull(1));
		BOOST_CHECK(!record.isNull(4));	// The aggregate field must be left intact.
	};
	const auto read = [&](USHORT id) -> SINT64
	{
		dsc field;
		BOOST_REQUIRE(EVL_field(nullptr, &record, id, &field));
		if (field.dsc_dtype == dtype_long)
			return *reinterpret_cast<SLONG*>(field.dsc_address);
		BOOST_REQUIRE_EQUAL(field.dsc_dtype, dtype_int64);
		return *reinterpret_cast<SINT64*>(field.dsc_address);
	};

	record.clearNull(4);	// SUM was already assigned by the aggregate.
	emit(0);
	BOOST_CHECK_EQUAL(read(2), 0);
	BOOST_CHECK_EQUAL(read(3), 0);

	emit(1);
	BOOST_CHECK_EQUAL(read(2), 0);	// Real NULL in b.
	BOOST_CHECK_EQUAL(read(3), 4);

	emit(2);
	BOOST_CHECK_EQUAL(read(2), 1);	// Omitted b.
	BOOST_CHECK_EQUAL(read(3), 5);

	emit(3);
	BOOST_CHECK_EQUAL(read(3), 7);
	emit(0);
	BOOST_CHECK_EQUAL(read(3), 0);
}

BOOST_AUTO_TEST_CASE(GroupingSortKeyLayout)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	auto& keys = source->groupingSets->keys;
	SortedStream::SortMap map(*pool);
	map.items.getBuffer(2);
	map.keyItems.getBuffer(4);
	dsc desc;
	desc.makeLong(0);
	map.makeKey(context, 0, keys[1], desc, ORDER_ASC, NULLS_DEFAULT);
	desc.makeVarying(12, CS_NONE);
	map.makeKey(context, 1, keys[0], desc, ORDER_ASC, NULLS_DEFAULT);
	map.finish(map.keyLength + sizeof(FB_UINT64));

	BOOST_CHECK_EQUAL(map.items[0].flagOffset, 0u);
	BOOST_CHECK_GT(map.items[1].flagOffset, map.keyItems[1].getSkdOffset());
	BOOST_CHECK_EQUAL(map.keyItems[3].skd_vary_offset, map.keyLength + sizeof(FB_UINT64));
	BOOST_CHECK_EQUAL(map.length, map.keyItems[3].skd_vary_offset + sizeof(USHORT));
	BOOST_CHECK(map.flags & SortedStream::FLAG_KEY_VARY);
}

BOOST_AUTO_TEST_CASE(InterleavedGroupingOutputs)
{
	// Key 0 is present in all sets. Key 1 can be omitted. The aggregate
	// sits between the two key fields and the indicator precedes both.
	const auto blr = aggregate({blr_grouping_sets, 1, 2,
		blr_literal, blr_long, 0, 1, 0, 0, 0, blr_literal, blr_short, 0, 2, 0,
		2, 0, 3, 1, 2, 0, 3, 0, 0, 1, 0, 1,
		1, 0, 0, 0, 2, 1, 0, blr_map, 1, 0, 2, 0, blr_agg_count});
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	const auto format = csb->csb_rpt[source->getStream()].csb_format;
	BOOST_REQUIRE(format);
	BOOST_REQUIRE_EQUAL(format->fmt_count, 4);
	BOOST_CHECK_EQUAL(format->fmt_desc[0].dsc_dtype, dtype_int64);
	BOOST_CHECK_EQUAL(format->fmt_desc[1].dsc_dtype, dtype_short);
	BOOST_CHECK(format->fmt_desc[1].isNullable());
	BOOST_CHECK_EQUAL(format->fmt_desc[2].dsc_dtype, dtype_int64);
	BOOST_CHECK_EQUAL(format->fmt_desc[3].dsc_dtype, dtype_long);
	BOOST_CHECK(!format->fmt_desc[3].isNullable());
	IPTR offset = FLAG_BYTES(format->fmt_count);
	for (const auto& field : format->fmt_desc)
	{
		const auto start = reinterpret_cast<IPTR>(field.dsc_address);
		BOOST_CHECK_GE(start, offset);
		offset = start + field.dsc_length;
	}
	BOOST_CHECK_EQUAL(format->fmt_length, offset);
}

BOOST_AUTO_TEST_CASE(NoGroupingOutputs)
{
	const auto blr = aggregate({blr_grouping_sets, 1, 0, 2, 0, 0, 0, 0, 0, blr_map, 0, 0});
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	BOOST_CHECK(!source->isScalarAggregate());
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	const auto format = csb->csb_rpt[source->getStream()].csb_format;
	BOOST_REQUIRE(format);
	BOOST_CHECK_EQUAL(format->fmt_count, 0);
	BOOST_CHECK_EQUAL(format->fmt_length, FLAG_BYTES(0));
}

BOOST_AUTO_TEST_CASE(GroupingRecordSizeLimit)
{
	// Project the same 1 KiB key repeatedly. At the limit the data alone
	// would fit, but the record must also include the NULL bitmap.
	constexpr unsigned length = 1024;
	constexpr unsigned count = MAX_RECORD_SIZE / length;
	const auto recordLength = [&](unsigned fields)
	{
		Bytes body = {blr_grouping_sets, 1, 1, blr_cast, blr_text2, 0, 0,
			length & 0xFF, length >> 8, blr_null,
			1, 0, 1, static_cast<UCHAR>(fields), static_cast<UCHAR>(fields >> 8)};
		for (unsigned i = 0; i < fields; ++i)
			body.insert(body.end(), {static_cast<UCHAR>(i), static_cast<UCHAR>(i >> 8), 0});
		body.insert(body.end(), {0, 0, blr_map, 0, 0});

		const auto blr = aggregate(body);
		AutoPtr<CompilerScratch> csb(parseBlr(blr));
		auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
		source->pass1(context, csb);
		source->pass2Rse(context, csb);
		return csb->csb_rpt[source->getStream()].csb_format->fmt_length;
	};

	BOOST_CHECK_EQUAL(recordLength(count - 1), FLAG_BYTES(count - 1) + (count - 1) * length);
	BOOST_CHECK_EXCEPTION(recordLength(count), status_exception, [](const status_exception& ex)
		{ return fb_utils::containsErrorCode(ex.value(), isc_rec_size_err); });
}

BOOST_AUTO_TEST_CASE(DependenciesOfUnprojectedKey)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	const auto outer = csb->nextStream();
	CMP_csb_element(csb, outer);

	// Key 2 has no key output. Its only reference to the outer stream
	// must be visible to the optimizer even before choosing a sort order.
	source->groupingSets->keys[2] = PAR_gen_field(context, outer, 1);
	BOOST_CHECK(!source->computable(csb, source->getStream(), false, nullptr));
	csb->csb_rpt[outer].activate();
	BOOST_CHECK(source->computable(csb, source->getStream(), false, nullptr));
	SortedStreamList deps;
	source->findDependentFromStreams(csb, source->getStream(), &deps);
	BOOST_REQUIRE_EQUAL(deps.getCount(), 1u);
	BOOST_CHECK_EQUAL(deps[0], outer);

	const auto other = csb->nextStream();
	CMP_csb_element(csb, other);
	StreamType remap[STREAM_MAP_LENGTH] = {};
	remap[outer] = other;
	NodeCopier copier(*pool, csb, remap);
	auto copy = source->copy(context, copier);
	SortedStreamList streams;
	copy->collectStreams(streams);
	BOOST_CHECK(streams.exist(other));
	BOOST_CHECK(!streams.exist(outer));
	BOOST_CHECK(!copy->computable(csb, copy->getStream(), false, nullptr));
	csb->csb_rpt[other].activate();
	BOOST_CHECK(copy->computable(csb, copy->getStream(), false, nullptr));
}

BOOST_AUTO_TEST_CASE(RollupAndExplicitSets)
{
	// As in rollupDesc, with an additional output for c in position 5.
	auto projection = [&]()
	{
		auto items = list({1, 2});
		items->add(FB_NEW_POOL(*pool) GroupingNode(*pool, list({2})));
		items->add(FB_NEW_POOL(*pool) GroupingNode(*pool, list({6, 1, 2}), true));
		items->add(FB_NEW_POOL(*pool) SumAggNode(*pool, false, false, MAKE_const_slong(4)));
		items->add(MAKE_const_slong(3));
		return items;
	};

	auto units = clause()->addElement(Type::SIMPLE, list({1}))->addElement(Type::SIMPLE, list({2}))
		->addElement(Type::SIMPLE, list({6}));
	const auto body = compile(projection(), clause()->addElement(Type::ROLLUP, nullptr, units));
	auto sets = clause()->addElement(Type::SIMPLE, list({1, 2, 6}))->addElement(Type::SIMPLE, list({1, 2}))
		->addElement(Type::SIMPLE, list({1}))->addElement(Type::EMPTY);
	const auto other = compile(projection(), clause()->addElement(Type::GROUPING_SETS, nullptr, sets));
	BOOST_CHECK_EQUAL_COLLECTIONS(body.begin(), body.end(), other.begin(), other.end());
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
	const auto desc = descriptor(body);
	BOOST_REQUIRE_EQUAL(desc->keys.getCount(), 3u);
	for (unsigned i = 0; i < desc->keys.getCount(); ++i)
	{
		const auto key = nodeAs<LiteralNode>(desc->keys[i]);
		BOOST_REQUIRE(key);
		BOOST_CHECK_EQUAL(key->getSlong(), i + 1);
	}
	BOOST_REQUIRE_EQUAL(desc->keyOutputs.getCount(), 3u);
	BOOST_CHECK_EQUAL(desc->keyOutputs[2].fieldId, 5);
	BOOST_CHECK_EQUAL(desc->keyOutputs[2].keyId, 2);
	BOOST_REQUIRE_EQUAL(desc->indicators.getCount(), 2u);
	BOOST_REQUIRE_EQUAL(desc->setCount, 4);
	const auto expected = descriptor(rollup);
	for (unsigned i = 0; i < desc->setCount; ++i)
	{
		BOOST_CHECK_EQUAL(desc->indicator(i, 0), expected->indicator(i, 0));
		BOOST_CHECK_EQUAL(desc->indicator(i, 1), expected->indicator(i, 1));
	}
}

BOOST_AUTO_TEST_CASE(CubeAndExplicitSets)
{
	auto units = clause()->addElement(Type::SIMPLE, list({1}))->addElement(Type::SIMPLE, list({2}));
	const auto body = compile(list({10, 20}), clause()->addElement(Type::CUBE, nullptr, units));
	auto sets = clause()->addElement(Type::SIMPLE, list({1, 2}))->addElement(Type::SIMPLE, list({1}))
		->addElement(Type::SIMPLE, list({2}))->addElement(Type::EMPTY);
	const auto other = compile(list({10, 20}), clause()->addElement(Type::GROUPING_SETS, nullptr, sets));
	BOOST_CHECK_EQUAL_COLLECTIONS(body.begin(), body.end(), other.begin(), other.end());
	const auto desc = descriptor(body);
	const Bytes masks = {3, 1, 2, 0};
	BOOST_CHECK_EQUAL_COLLECTIONS(desc->masks.begin(), desc->masks.end(), masks.begin(), masks.end());
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
}

BOOST_AUTO_TEST_CASE(GroupingProductOrder)
{
	// ROLLUP(a), CUBE(b, c) keeps the left factor as the outer loop.
	auto roll = clause()->addElement(Type::SIMPLE, list({1}));
	auto cube = clause()->addElement(Type::SIMPLE, list({2}))->addElement(Type::SIMPLE, list({3}));
	auto group = clause()->addElement(Type::ROLLUP, nullptr, roll)->addElement(Type::CUBE, nullptr, cube);
	const auto desc = descriptor(compile(list({10, 20, 30}), group));
	const Bytes expected = {7, 3, 5, 1, 6, 2, 4, 0};
	BOOST_CHECK_EQUAL_COLLECTIONS(desc->masks.begin(), desc->masks.end(), expected.begin(), expected.end());

	// ROLLUP((a, b), a), GROUPING SETS ((b), (), (a)) produces two
	// identical prefixes. DISTINCT keeps their first occurrence in SQL order.
	for (const bool distinct : {false, true})
	{
		auto units = clause()->addElement(Type::SIMPLE, list({1, 2}))->addElement(Type::SIMPLE, list({1}));
		auto sets = clause()->addElement(Type::SIMPLE, list({2}))->addElement(Type::EMPTY)
			->addElement(Type::SIMPLE, list({1}));
		auto product = clause()->addElement(Type::ROLLUP, nullptr, units)
			->addElement(Type::GROUPING_SETS, nullptr, sets);
		product->distinct = distinct;
		const auto result = descriptor(compile(list({10, 20}), product));
		const Bytes masks = distinct ? Bytes{3, 2, 0, 1} : Bytes{3, 3, 3, 3, 3, 3, 2, 0, 1};
		BOOST_CHECK_EQUAL_COLLECTIONS(result->masks.begin(), result->masks.end(), masks.begin(), masks.end());
	}
}

BOOST_AUTO_TEST_CASE(DistinctGroupingSetLimits)
{
	const auto cube = [&](unsigned count)
	{
		auto units = clause();
		for (unsigned i = 0; i < count; ++i)
			units->addElement(Type::SIMPLE, list({1}));

		auto group = clause()->addElement(Type::CUBE, nullptr, units);
		group->distinct = true;
		return group;
	};

	// All units denote one key, but the limit applies before deduplication.
	const auto desc = descriptor(compile(list({10}), cube(12)));
	BOOST_REQUIRE_EQUAL(desc->setCount, 2);
	BOOST_CHECK_EQUAL(desc->masks[0], 1);
	BOOST_CHECK_EQUAL(desc->masks[1], 0);

	const auto invalid = [](const status_exception& ex)
	{
		return fb_utils::containsErrorCode(ex.value(), isc_dsql_command_err);
	};
	for (const unsigned count : {13u, 32u, 65u})
		BOOST_CHECK_EXCEPTION(compile(list({10}), cube(count)), status_exception, invalid);

	auto product = cube(12)->addElement(Type::ROLLUP, nullptr, clause()->addElement(Type::SIMPLE, list({1})));
	BOOST_CHECK_EXCEPTION(compile(list({10}), product), status_exception, invalid);
}

BOOST_AUTO_TEST_CASE(BoundAliasesAndDistinct)
{
	// The alias and position denote one key. Only the second key can be absent.
	for (const bool distinct : {false, true})
	{
		auto projection = list({});
		projection->add(FB_NEW_POOL(*pool) DsqlAliasNode(*pool, MetaName("A"), MAKE_const_slong(10)));
		projection->add(MAKE_const_slong(20));
		auto alias = list({});
		alias->add(MAKE_field_name("A"));
		auto sets = clause()->addElement(Type::SIMPLE, list({1, 1}))->addElement(Type::SIMPLE, alias)
			->addElement(Type::SIMPLE, list({1, 2}));
		auto group = clause()->addElement(Type::GROUPING_SETS, nullptr, sets);
		group->distinct = distinct;
		const auto body = compile(projection, group);
		const auto desc = descriptor(body);
		BOOST_REQUIRE_EQUAL(desc->keys.getCount(), 2u);
		BOOST_REQUIRE_EQUAL(desc->setCount, distinct ? 2 : 3);
		BOOST_CHECK_EQUAL(desc->masks[0], 1);
		BOOST_CHECK_EQUAL(desc->masks[desc->setCount - 1], 3);
		auto first = nodeAs<DsqlAliasNode>(output->items[0]);
		BOOST_REQUIRE(first && nodeIs<DsqlMapNode>(first->value));
		BOOST_CHECK(!nodeAs<DsqlMapNode>(first->value)->setNullable);
		BOOST_REQUIRE(nodeIs<DsqlMapNode>(output->items[1]));
		BOOST_CHECK(nodeAs<DsqlMapNode>(output->items[1])->setNullable);
		BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
	}
}

BOOST_AUTO_TEST_CASE(GroupingWithWindowAndRowLimit)
{
	// SELECT DISTINCT 10, COUNT(*) OVER () GROUP BY ROLLUP(1)
	// HAVING GROUPING(1) = 0 ORDER BY 1 OFFSET 1 ROW FETCH NEXT 2 ROWS ONLY
	auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
	scratch->clientDialect = SQL_DIALECT_V6;
	auto projection = list({10});
	auto count = FB_NEW_POOL(*pool) CountAggNode(*pool, false, false);
	projection->add(FB_NEW_POOL(*pool) OverNode(*pool, count, FB_NEW_POOL(*pool) WindowClause(*pool)));

	auto units = clause()->addElement(Type::SIMPLE, list({1}));
	auto query = selectExpr(projection, clause()->addElement(Type::ROLLUP, nullptr, units));
	auto input = nodeAs<RseNode>(query->querySpec);
	input->dsqlDistinct = list({});
	auto indicator = FB_NEW_POOL(*pool) GroupingNode(*pool, list({1}), false);
	input->dsqlHaving = FB_NEW_POOL(*pool) ComparativeBoolNode(*pool, blr_eql, indicator, MAKE_const_slong(0));
	query->orderClause = list({});
	query->orderClause->add(FB_NEW_POOL(*pool) OrderNode(*pool, MAKE_const_slong(1)));
	query->rowsClause = FB_NEW_POOL(*pool) RowsClause(*pool);
	query->rowsClause->skip = MAKE_const_slong(1);
	query->rowsClause->length = MAKE_const_slong(2);

	auto result = PASS1_rse(scratch, query, nullptr);
	BOOST_REQUIRE(result->dsqlDistinct && result->dsqlOrder && result->dsqlFirst && result->dsqlSkip);
	BOOST_CHECK_EQUAL(result->dsqlDistinct->items.getCount(), 2u);
	BOOST_CHECK(!result->dsqlWhere);
	BOOST_REQUIRE_EQUAL(result->dsqlStreams->items.getCount(), 1u);
	auto window = nodeAs<AggregateSourceNode>(result->dsqlStreams->items[0]);
	BOOST_REQUIRE(window && window->dsqlWindow);

	// HAVING filters the grouped rows before the window is evaluated.
	auto grouped = window->dsqlRse.getObject();
	BOOST_REQUIRE(grouped && grouped->dsqlWhere);
	BOOST_CHECK(!grouped->dsqlDistinct && !grouped->dsqlOrder && !grouped->dsqlFirst && !grouped->dsqlSkip);
	BOOST_REQUIRE_EQUAL(grouped->dsqlStreams->items.getCount(), 1u);
	auto aggregate = nodeAs<AggregateSourceNode>(grouped->dsqlStreams->items[0]);
	BOOST_REQUIRE(aggregate && aggregate->dsqlGroupingSets);
	BOOST_CHECK_EQUAL(aggregate->dsqlGroupingSets->sets.getCount(), 2u);
	BOOST_CHECK(!aggregate->dsqlRse->dsqlWhere);
}

BOOST_AUTO_TEST_CASE(GroupingInUnion)
{
	// SELECT 10 GROUP BY ROLLUP(1) UNION [ALL] SELECT 10 ORDER BY 1
	for (const bool all : {false, true})
	{
		auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
		scratch->clientDialect = SQL_DIALECT_V6;
		auto units = clause()->addElement(Type::SIMPLE, list({1}));
		auto group = clause()->addElement(Type::ROLLUP, nullptr, units);
		auto input = FB_NEW_POOL(*pool) UnionSourceNode(*pool);
		input->dsqlAll = all;
		input->dsqlClauses = FB_NEW_POOL(*pool) RecSourceListNode(*pool, 2);
		input->dsqlClauses->items[0] = selectExpr(list({10}), group)->querySpec;
		input->dsqlClauses->items[1] = selectExpr(list({10}))->querySpec;
		auto query = FB_NEW_POOL(*pool) SelectExprNode(*pool);
		query->querySpec = input;
		query->orderClause = list({});
		query->orderClause->add(FB_NEW_POOL(*pool) OrderNode(*pool, MAKE_const_slong(1)));

		auto result = PASS1_rse(scratch, query, nullptr);
		BOOST_CHECK(result->dsqlOrder);
		BOOST_CHECK_EQUAL(bool(result->dsqlDistinct), !all);
		BOOST_REQUIRE_EQUAL(result->dsqlStreams->items.getCount(), 1u);
		auto source = nodeAs<UnionSourceNode>(result->dsqlStreams->items[0]);
		BOOST_REQUIRE(source);
		BOOST_REQUIRE_EQUAL(source->dsqlClauses->items.getCount(), 2u);
		auto first = nodeAs<RseNode>(source->dsqlClauses->items[0]);
		BOOST_REQUIRE(first && first->dsqlStreams->items.getCount() == 1);
		auto aggregate = nodeAs<AggregateSourceNode>(first->dsqlStreams->items[0]);
		BOOST_REQUIRE(aggregate && aggregate->dsqlGroupingSets);
		BOOST_CHECK_EQUAL(aggregate->dsqlGroupingSets->sets.getCount(), 2u);
	}
}

BOOST_AUTO_TEST_CASE(NullableGroupingExpression)
{
	// The type of a nested expression can be cached before its key is
	// replaced by a reference to the grouped row.
	for (const bool omit : {false, true})
	{
		auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
		scratch->clientDialect = SQL_DIALECT_V6;
		GroupingSpec spec(*pool);
		spec.keys->add(MAKE_const_slong(10));
		GroupingSpec::Set set;
		set.add(0);
		spec.sets.add(set);
		if (omit)
			spec.sets.add(GroupingSpec::Set{});

		scratch->groupingScope.spec = &spec;
		auto ctx = FB_NEW_POOL(*pool) dsql_ctx(*pool);
		FieldRemapper remapper(*pool, scratch, ctx, false);

		auto negated = FB_NEW_POOL(*pool) NegateNode(*pool, MAKE_const_slong(10));
		auto cast = FB_NEW_POOL(*pool) CastNode(*pool, negated);
		cast->castDesc.makeInt64(0);
		DsqlDescMaker::fromNode(scratch, negated);
		DsqlDescMaker::fromNode(scratch, cast);
		BOOST_REQUIRE(!cast->getDsqlDesc().isNullable());

		BOOST_REQUIRE(remapper.visit(cast) == cast);
		BOOST_CHECK_EQUAL(negated->getDsqlDesc().isNullable(), omit);
		BOOST_CHECK_EQUAL(cast->getDsqlDesc().isNullable(), omit);
		BOOST_CHECK_EQUAL(cast->getDsqlDesc().dsc_dtype, dtype_int64);
		BOOST_CHECK(!spec.keys->items[0]->getDsqlDesc().isNullable());
	}
}

BOOST_AUTO_TEST_CASE(BoundCastKeys)
{
	auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
	GroupingSpec spec(*pool);
	scratch->groupingScope.spec = &spec;

	// Each explicit CAST in SELECT, GROUPING and GROUP BY gets its own
	// field object, even if its resolved type and source are identical.
	const auto makeCast = [&](SLONG value, SCHAR scale, USHORT precision)
	{
		auto field = FB_NEW_POOL(*pool) dsql_fld(*pool);
		field->precision = precision;
		auto cast = FB_NEW_POOL(*pool) CastNode(*pool, MAKE_const_slong(value), field);
		cast->castDesc.makeInt64(scale);
		return cast;
	};

	spec.keys->add(makeCast(10, -2, 15));
	BOOST_CHECK_EQUAL(spec.findKey(scratch, makeCast(10, -2, 15)), 0);
	BOOST_CHECK_EQUAL(spec.findKey(scratch, makeCast(11, -2, 15)), -1);
	BOOST_CHECK_EQUAL(spec.findKey(scratch, makeCast(10, -3, 15)), -1);
	BOOST_CHECK_EQUAL(spec.findKey(scratch, makeCast(10, -2, 16)), -1);
	BOOST_CHECK_EQUAL(spec.findKey(scratch, MAKE_const_slong(10)), -1);

	// Implicit casts in an IN list may have no castDesc yet.
	const auto implicitCast = [&]()
	{
		auto field = FB_NEW_POOL(*pool) dsql_fld(*pool);
		field->dtype = dtype_long;
		field->length = sizeof(SLONG);
		return FB_NEW_POOL(*pool) CastNode(*pool, MAKE_const_slong(10), field);
	};

	spec.keys->add(implicitCast());
	BOOST_CHECK_EQUAL(spec.findKey(scratch, implicitCast()), 1);
}

BOOST_AUTO_TEST_CASE(WindowAggregateGroupingArgument)
{
	auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
	scratch->clientDialect = SQL_DIALECT_V6;
	scratch->inSelectList = 1;
	GroupingSpec spec(*pool);
	spec.keys->add(MAKE_const_slong(10));
	scratch->groupingScope.spec = &spec;
	scratch->groupingScope.selectList = spec.keys;
	scratch->groupingScope.level = scratch->scopeLevel;

	const auto counter = [&]()
	{
		auto indicator = FB_NEW_POOL(*pool) GroupingNode(*pool, list({1}), false);
		return FB_NEW_POOL(*pool) CountAggNode(*pool, false, false, indicator);
	};
	const auto over = [&](AggNode* aggregate)
	{
		auto window = FB_NEW_POOL(*pool) WindowClause(*pool);
		return FB_NEW_POOL(*pool) OverNode(*pool, aggregate, window);
	};

	auto result = nodeAs<OverNode>(over(counter())->dsqlPass(scratch));
	BOOST_REQUIRE(result);
	auto aggregate = nodeAs<AggNode>(result->aggExpr);
	BOOST_REQUIRE(aggregate);
	BOOST_CHECK(nodeIs<GroupingNode>(aggregate->arg));

	// OVER applies only to the outer aggregate.
	auto nested = FB_NEW_POOL(*pool) SumAggNode(*pool, false, false, counter());
	BOOST_CHECK_THROW(over(nested)->dsqlPass(scratch), status_exception);
	BOOST_CHECK_THROW(counter()->dsqlPass(scratch), status_exception);
	BOOST_CHECK(!scratch->windowAggregate);
	BOOST_CHECK_EQUAL(scratch->inAggregateFunction, 0);
}

BOOST_AUTO_TEST_CASE(GroupingInNestedQueryBlocks)
{
	// SELECT 10 GROUP BY ROLLUP(1) HAVING GROUPING[_ID](1) = 0
	const auto subquery = [&](bool groupingId)
	{
		auto units = clause()->addElement(Type::SIMPLE, list({1}));
		auto query = selectExpr(list({10}), clause()->addElement(Type::ROLLUP, nullptr, units));
		auto indicator = FB_NEW_POOL(*pool) GroupingNode(*pool, list({1}), groupingId);
		nodeAs<RseNode>(query->querySpec)->dsqlHaving =
			FB_NEW_POOL(*pool) ComparativeBoolNode(*pool, blr_eql, indicator, MAKE_const_slong(0));
		return query;
	};

	for (const bool groupingId : {false, true})
	{
		const auto scalar = [&]()
		{
			auto query = subquery(groupingId);
			query->dsqlFlags = RecordSourceNode::DFLAG_SINGLETON | RecordSourceNode::DFLAG_VALUE;
			return FB_NEW_POOL(*pool) SubQueryNode(*pool, blr_via, query);
		};

		// Each subquery owns its HAVING, even inside a restricted outer clause.
		auto projection = list({});
		projection->add(FB_NEW_POOL(*pool) SumAggNode(*pool, false, false, scalar()));
		auto keys = list({});
		keys->add(scalar());
		auto query = selectExpr(projection, clause()->addElement(Type::SIMPLE, keys));
		nodeAs<RseNode>(query->querySpec)->dsqlWhere =
			FB_NEW_POOL(*pool) RseBoolNode(*pool, blr_any, subquery(groupingId));

		auto scratch = FB_NEW_POOL(*pool) DsqlCompilerScratch(*pool, nullptr, nullptr);
		scratch->clientDialect = SQL_DIALECT_V6;
		BOOST_REQUIRE(PASS1_rse(scratch, query, nullptr));
		BOOST_CHECK(!scratch->groupingScope.spec);
		BOOST_CHECK_EQUAL(scratch->inWhereClause, 0);
		BOOST_CHECK_EQUAL(scratch->inGroupByClause, 0);
		BOOST_CHECK_EQUAL(scratch->inAggregateFunction, 0);
	}
}

BOOST_AUTO_TEST_CASE(ScalarSubqueryKey)
{
	// The inner COUNT and the outer grouping each consume one context.
	auto inner = list({});
	inner->add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false));
	auto query = selectExpr(inner);
	query->dsqlFlags = RecordSourceNode::DFLAG_SINGLETON | RecordSourceNode::DFLAG_VALUE;
	auto subquery = FB_NEW_POOL(*pool) SubQueryNode(*pool, blr_via, query);
	auto projection = list({});
	projection->add(FB_NEW_POOL(*pool) DsqlAliasNode(*pool, MetaName("X"), subquery));
	auto args = list({1});
	args->add(MAKE_field_name("X"));
	projection->add(FB_NEW_POOL(*pool) GroupingNode(*pool, args, true));
	auto units = clause()->addElement(Type::SIMPLE, list({1}));
	const auto body = compile(projection, clause()->addElement(Type::ROLLUP, nullptr, units), 1);
	const auto desc = descriptor(body);
	BOOST_REQUIRE_EQUAL(desc->keys.getCount(), 1u);
	BOOST_REQUIRE_EQUAL(desc->keyOutputs.getCount(), 1u);
	BOOST_REQUIRE_EQUAL(desc->indicators.getCount(), 1u);
	BOOST_REQUIRE_EQUAL(desc->setCount, 2);
	BOOST_CHECK_EQUAL(desc->indicator(0, 0), 0);
	BOOST_CHECK_EQUAL(desc->indicator(1, 0), 3);
}

BOOST_AUTO_TEST_CASE(EmptySetsAndOrdinaryGroups)
{
	auto sets = clause()->addElement(Type::EMPTY)->addElement(Type::EMPTY);
	const auto body = compile(list({1}), clause()->addElement(Type::GROUPING_SETS, nullptr, sets));
	const auto desc = descriptor(body);
	BOOST_CHECK_EQUAL(desc->setCount, 2);
	BOOST_CHECK(desc->keys.isEmpty());
	BOOST_CHECK(desc->keyOutputs.isEmpty());
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);

	const auto simple = compile(list({10}), clause()->addElement(Type::SIMPLE, list({1})));
	BOOST_CHECK_EQUAL(simple.front(), blr_group_by);
	BOOST_CHECK_EQUAL(parse(aggregate(simple)), 0);
}

BOOST_AUTO_TEST_CASE(LargeCube)
{
	auto projection = list({});
	auto units = clause();
	for (int i = 1; i <= 12; ++i)
	{
		projection->add(MAKE_const_slong(i));
		units->addElement(Type::SIMPLE, list({i}));
	}
	const auto body = compile(projection, clause()->addElement(Type::CUBE, nullptr, units));
	const auto desc = descriptor(body);
	BOOST_REQUIRE_EQUAL(desc->setCount, 4096);
	BOOST_REQUIRE_EQUAL(desc->keys.getCount(), 12u);
	BOOST_CHECK(desc->contains(0, 11));
	BOOST_CHECK(!desc->contains(1, 11));
	BOOST_CHECK(!desc->contains(4095, 0));
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
}

BOOST_AUTO_TEST_CASE(WideGroupingAndRepeatedArguments)
{
	auto projection = list({});
	auto positions = list({});
	for (int i = 1; i <= 255; ++i)
	{
		projection->add(MAKE_const_slong(i));
		positions->add(MAKE_const_slong(i));
	}
	auto args = list({});
	for (unsigned i = 0; i < 63; ++i)
		args->add(MAKE_const_slong(255));
	projection->add(FB_NEW_POOL(*pool) GroupingNode(*pool, args, true));

	auto sets = clause()->addElement(Type::SIMPLE, positions)->addElement(Type::EMPTY);
	const auto body = compile(projection, clause()->addElement(Type::GROUPING_SETS, nullptr, sets));
	const auto desc = descriptor(body);
	BOOST_REQUIRE_EQUAL(desc->setCount, 2);
	BOOST_REQUIRE_EQUAL(desc->keys.getCount(), 255u);
	BOOST_REQUIRE_EQUAL(desc->indicators.getCount(), 1u);
	BOOST_CHECK_EQUAL(desc->indicators[0].fieldId, 255);
	BOOST_CHECK_EQUAL(desc->indicator(0, 0), 0);
	BOOST_CHECK_EQUAL(desc->indicator(1, 0), std::numeric_limits<SINT64>::max());
	BOOST_CHECK_EQUAL(parse(aggregate(body)), 0);
}

BOOST_AUTO_TEST_CASE(InvalidIndicatorKey)
{
	auto projection = list({10, 20});
	projection->add(FB_NEW_POOL(*pool) GroupingNode(*pool, list({1, 2}), true));
	auto units = clause()->addElement(Type::SIMPLE, list({1}));
	auto group = clause()->addElement(Type::ROLLUP, nullptr, units);
	BOOST_CHECK_EXCEPTION(compile(projection, group), status_exception, [](const status_exception& ex)
		{ return fb_utils::containsErrorCode(ex.value(), isc_dsql_command_err); });
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(GroupingStateSuite, GroupingStateTest)

BOOST_AUTO_TEST_CASE(SinglePassRollupPrefixes)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);

	auto& grouping = *source->groupingSets;
	const auto makePlan = [&]()
	{
		return RollupStream::makePlan(context, csb, &grouping, source->map, source->getInputRse());
	};
	const auto full = makePlan();
	BOOST_REQUIRE(full);
	BOOST_REQUIRE_EQUAL(full->levels.getCount(), 4u);
	BOOST_CHECK_EQUAL(full->mergeCount, 1u);
	for (unsigned i = 0; i < 4; ++i)
	{
		BOOST_CHECK_EQUAL(full->levels[i].length, i);
		BOOST_CHECK_EQUAL(full->levels[i].occurrence, 3 - i);
	}

	// (a,b,c), (a,c), (c), () needs the physical order c,a,b.
	grouping.masks[1] = 5;
	grouping.masks[2] = 4;
	const auto permuted = makePlan();
	BOOST_REQUIRE(permuted);
	BOOST_CHECK_EQUAL(permuted->positions[0], 1u);
	BOOST_CHECK_EQUAL(permuted->positions[1], 2u);
	BOOST_CHECK_EQUAL(permuted->positions[2], 0u);
	BOOST_CHECK(permuted->sortMap.items[0].node == grouping.keys[2]);

	// Repeated (c), a composite step to (a,b,c) and no grand total.
	grouping.masks[1] = 4;
	--grouping.setCount;
	const auto sparse = makePlan();
	BOOST_REQUIRE(sparse);
	BOOST_REQUIRE_EQUAL(sparse->levels.getCount(), 2u);
	BOOST_CHECK_EQUAL(sparse->levels[0].length, 1u);
	BOOST_CHECK_EQUAL(sparse->levels[0].copies, 2u);
	BOOST_CHECK_EQUAL(sparse->levels[1].length, 3u);
	BOOST_CHECK_EQUAL(sparse->mergeCount, 1u);

	grouping.masks[1] = 1;	// (a) and (c) are incomparable
	BOOST_CHECK(!makePlan());
	grouping.masks[1] = 3;	// (a,b) does not contain (c)
	BOOST_CHECK(!makePlan());

	// Repeating the only set does not create a parent.
	grouping.masks[1] = grouping.masks[2] = 7;
	const auto repeated = makePlan();
	BOOST_REQUIRE(repeated);
	BOOST_CHECK_EQUAL(repeated->levels.getCount(), 1u);
	BOOST_CHECK_EQUAL(repeated->mergeCount, 0u);
	BOOST_CHECK(repeated->aggregates[0].strategy == GroupingAggregatePlan::Strategy::ACCUMULATE);
}

BOOST_AUTO_TEST_CASE(GroupingSetDependencies)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;
	const auto plan = [&](const Bytes& masks)
	{
		grouping.setCount = static_cast<USHORT>(masks.size());
		grouping.masks.clear();
		grouping.masks.add(masks.data(), grouping.setCount);
		return GroupingSetsStream::makeGraph(context, csb, grouping, *source->map, source->getInputRse());
	};

	// A full cube, out of order, with duplicate detail and total rows.
	const auto graph = plan({0, 3, 5, 6, 7, 4, 2, 1, 0, 7});
	BOOST_REQUIRE(graph);
	BOOST_CHECK_EQUAL(graph->roots, 1u);
	BOOST_REQUIRE_EQUAL(graph->steps.getCount(), 8u);
	BOOST_CHECK_EQUAL(graph->chains, 3u);
	BOOST_CHECK_EQUAL(graph->maxLevels, 4u);
	BOOST_CHECK_EQUAL(graph->buffers, 1u);
	bool live[8] = {};
	unsigned seen = 0;
	for (unsigned i = 0; i < graph->steps.getCount(); ++i)
	{
		const auto& step = graph->steps[i];
		const auto mask = grouping.masks[step.occurrence];
		BOOST_CHECK_EQUAL(step.copies, mask == 0 || mask == 7 ? 2u : 1u);
		BOOST_CHECK(!(seen & (1u << mask)));
		seen |= 1u << mask;
		live[i] = step.save;
		if (i == 0)
		{
			BOOST_CHECK_EQUAL(step.parent, MAX_USHORT);
			BOOST_CHECK_EQUAL(mask, 7u);
			continue;
		}

		BOOST_REQUIRE(step.parent < i);
		if (step.chained)
			BOOST_CHECK_EQUAL(step.parent + 1u, i);
		else
			BOOST_CHECK(live[step.parent]);
		const auto parent = grouping.masks[graph->steps[step.parent].occurrence];
		BOOST_CHECK_EQUAL(mask & parent, mask);
		const auto delta = parent ^ mask;
		BOOST_CHECK(delta && !(delta & (delta - 1)));
		if (!step.chained && step.lastChild)
			live[step.parent] = false;
	}
	for (bool saved : live)
		BOOST_CHECK(!saved);

	// Neither (a,b) nor (b,c) contains the other. The common (b) and
	// total still have exactly one source, without an artificial (a,b,c).
	const auto sparse = plan({3, 6, 2, 0});
	BOOST_REQUIRE(sparse);
	BOOST_CHECK_EQUAL(sparse->roots, 2u);
	BOOST_CHECK_EQUAL(sparse->steps.getCount(), 4u);
	BOOST_CHECK_EQUAL(sparse->chains, 2u);
	BOOST_CHECK_EQUAL(sparse->buffers, 0u);
	BOOST_CHECK(!plan({3, 4}));

	auto one = MAKE_const_slong(1);
	source->map->sourceList[0] = FB_NEW_POOL(*pool) CountAggNode(*pool, true, false, one);
	const auto distinct = plan({7, 3, 6, 0});
	BOOST_REQUIRE(distinct);
	BOOST_CHECK(!distinct->sharePartials);
	BOOST_CHECK_EQUAL(distinct->stateCount(), 0u);
	BOOST_CHECK_EQUAL(distinct->chains, 2u);
	BOOST_CHECK_EQUAL(distinct->buffers, 0u);
	BOOST_REQUIRE(distinct->distinctFormat);
	BOOST_CHECK_EQUAL(distinct->distinctFormat->fmt_count, 1u);
	auto gen = FB_NEW_POOL(*pool) GenIdNode(*pool, false, QualifiedName(), one, false, false);
	source->map->sourceList[0] = FB_NEW_POOL(*pool) CountAggNode(*pool, false, false, gen);
	BOOST_CHECK(!plan({7, 3, 6, 0}));
}

BOOST_AUTO_TEST_CASE(GroupingSetSharedSorts)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;
	const auto plan = [&](const Bytes& masks)
	{
		grouping.setCount = static_cast<USHORT>(masks.size());
		grouping.masks.clear();
		grouping.masks.add(masks.data(), grouping.setCount);
		return GroupingSetsStream::makeGraph(context, csb, grouping, *source->map, source->getInputRse());
	};

	LiteralNode arg(*pool);
	arg.litDesc.makeDouble();
	SumAggNode sum(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	source->map->sourceList[0] = &sum;
	source->map->sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false));

	const auto graph = plan({0, 3, 5, 6, 7, 4, 2, 1, 0, 7});
	BOOST_REQUIRE(graph);
	BOOST_REQUIRE_EQUAL(graph->aggregates.getCount(), 2u);
	BOOST_CHECK(!graph->sharePartials);
	BOOST_CHECK(graph->aggregates[0].strategy == GroupingAggregatePlan::Strategy::ACCUMULATE);
	BOOST_CHECK(graph->aggregates[1].strategy == GroupingAggregatePlan::Strategy::MERGE);
	BOOST_CHECK_EQUAL(graph->steps.getCount(), 8u);
	BOOST_CHECK_EQUAL(graph->chains, 3u);
	BOOST_CHECK_EQUAL(graph->roots, graph->chains);
	BOOST_CHECK_EQUAL(graph->steps.front().length, 3u);
	BOOST_CHECK_EQUAL(graph->buffers, 0u);
	for (const auto& step : graph->steps)
	{
		BOOST_CHECK(!step.save);
		BOOST_CHECK_EQUAL(step.chained, step.parent != MAX_USHORT);
		const auto mask = grouping.masks[step.occurrence];
		BOOST_CHECK_EQUAL(step.copies, mask == 0 || mask == 7 ? 2u : 1u);
	}

	const auto sparse = plan({3, 6, 2, 0});
	BOOST_REQUIRE(sparse);
	BOOST_CHECK_EQUAL(sparse->chains, 2u);
	BOOST_CHECK_EQUAL(sparse->buffers, 0u);
	BOOST_CHECK(!plan({3, 4}));

	arg.litDesc.makeInt128(0, &MAX_Int128);
	sum.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!plan({7, 3, 6, 0}));
}

BOOST_AUTO_TEST_CASE(GroupingSetChainSchedule)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;

	// Each chain covers at most one set of each cardinality. A complete
	// four-key cube needs at least six chains, a twelve-key cube at least 924.
	for (unsigned keys : {4u, 12u})
	{
		while (grouping.keys.getCount() < keys)
			grouping.keys.add(MAKE_const_slong(grouping.keys.getCount()));

		const unsigned width = (keys + 7) / 8;
		grouping.setCount = static_cast<USHORT>(1u << keys);
		grouping.masks.clear();
		for (unsigned mask = 0; mask < grouping.setCount; ++mask)
		{
			for (unsigned b = 0; b < width; ++b)
				grouping.masks.add(static_cast<UCHAR>(mask >> (8 * b)));
		}

		const auto graph = GroupingSetsStream::makeGraph(context, csb, grouping,
			*source->map, source->getInputRse());
		BOOST_REQUIRE(graph);
		BOOST_REQUIRE_EQUAL(graph->steps.getCount(), grouping.setCount);
		BOOST_CHECK_EQUAL(graph->roots, 1u);
		BOOST_CHECK_EQUAL(graph->chains, keys == 4 ? 6u : 924u);
		BOOST_CHECK_EQUAL(graph->maxLevels, keys + 1);

		// Slots are reused by key count. Check that the previous owner was
		// released and that each chain reads its own parent's states.
		USHORT owners[13] = {};
		unsigned saved = 0;
		for (unsigned i = 0; i < graph->steps.getCount(); ++i)
		{
			const auto& step = graph->steps[i];
			BOOST_REQUIRE(step.length <= keys);
			if (i)
			{
				BOOST_REQUIRE(step.parent < i);
				const auto& parent = graph->steps[step.parent];
				BOOST_CHECK_EQUAL(step.occurrence & parent.occurrence, step.occurrence);
				BOOST_CHECK_EQUAL(step.length + 1, parent.length);
				if (step.chained)
					BOOST_CHECK_EQUAL(step.parent + 1u, i);
				else
				{
					BOOST_CHECK_EQUAL(owners[parent.length], step.parent + 1u);
					if (step.lastChild)
						owners[parent.length] = 0;
				}
			}
			if (step.save)
			{
				BOOST_CHECK_EQUAL(owners[step.length], 0);
				owners[step.length] = static_cast<USHORT>(i + 1);
				++saved;
			}
		}

		BOOST_CHECK_EQUAL(saved, graph->buffers);
		for (auto owner : owners)
			BOOST_CHECK_EQUAL(owner, 0);
	}
}

BOOST_AUTO_TEST_CASE(SinglePassRollupAggregates)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	MapNode map(*pool, 0);
	const auto makePlan = [&]()
	{
		return RollupStream::makePlan(context, csb, source->groupingSets, &map, source->getInputRse());
	};

	const auto keysOnly = makePlan();
	BOOST_REQUIRE(keysOnly);
	BOOST_CHECK_EQUAL(keysOnly->mergeCount, 0u);

	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false));
	const auto count = makePlan();
	BOOST_REQUIRE(count);
	BOOST_CHECK_EQUAL(count->mergeCount, 1u);

	auto arg = MAKE_const_slong(1);
	auto avg = FB_NEW_POOL(*pool) AvgAggNode(*pool, false, false, arg);
	map.sourceList.add(avg);
	BOOST_CHECK(!makePlan());	// AVG needs a resolved argument type.

	dsc desc;
	avg->getDesc(context, csb, &desc);
	map.sourceList.add(source->map->sourceList[0]);	// SUM from the BLR map
	for (auto type : {MaxMinAggNode::TYPE_MIN, MaxMinAggNode::TYPE_MAX})
	{
		auto node = FB_NEW_POOL(*pool) MaxMinAggNode(*pool, type, arg);
		node->getDesc(context, csb, &desc);
		map.sourceList.add(node);
	}
	const auto mixed = makePlan();
	BOOST_REQUIRE(mixed);
	BOOST_CHECK_EQUAL(mixed->mergeCount, 5u);

	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, false, arg));
	const auto hybrid = makePlan();
	BOOST_REQUIRE(hybrid);
	BOOST_CHECK_EQUAL(hybrid->mergeCount, 5u);
	BOOST_CHECK_EQUAL(hybrid->stateCount(), 5u);
	BOOST_REQUIRE_EQUAL(hybrid->distinct.getCount(), 1u);
	BOOST_CHECK_EQUAL(hybrid->distinct[0], 5u);
	BOOST_CHECK(hybrid->aggregates[5].strategy == GroupingAggregatePlan::Strategy::DISTINCT);
	BOOST_REQUIRE(hybrid->distinctFormat);
	BOOST_CHECK_EQUAL(hybrid->distinctFormat->fmt_desc[0].dsc_dtype, dtype_long);
	BOOST_CHECK_EQUAL(hybrid->sortMap.items.back().desc.dsc_dtype, dtype_long);
}

BOOST_AUTO_TEST_CASE(RollupSubqueryArguments)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);

	RseNode input(*pool);
	MapNode map(*pool, 0);
	const auto makePlan = [&]()
	{
		return RollupStream::makePlan(context, csb, source->groupingSets, &map, &input);
	};

	auto one = MAKE_const_slong(1);
	auto inner = FB_NEW_POOL(*pool) RseNode(*pool);
	auto query = FB_NEW_POOL(*pool) SubQueryNode(*pool, blr_via, nullptr, one);
	query->rse = inner;
	auto condition = FB_NEW_POOL(*pool) MissingBoolNode(*pool, one);
	auto arg = FB_NEW_POOL(*pool) ValueIfNode(*pool, condition, query, one);
	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false, arg));

	const auto plan = makePlan();
	BOOST_REQUIRE(plan);
	BOOST_CHECK(plan->subqueryArguments);
	BOOST_CHECK_EQUAL(plan->mergeCount, 1u);

	auto gen = FB_NEW_POOL(*pool) GenIdNode(*pool, false, QualifiedName(), one, false, false);
	auto predicate = FB_NEW_POOL(*pool) MissingBoolNode(*pool, gen);
	inner->rse_boolean = predicate;
	BOOST_CHECK(!makePlan());
	inner->rse_boolean = nullptr;
	input.rse_boolean = predicate;
	BOOST_CHECK(!makePlan());
	input.rse_boolean = nullptr;
	inner->flags |= RseNode::FLAG_WRITELOCK;
	BOOST_CHECK(!makePlan());
	inner->flags &= ~RseNode::FLAG_WRITELOCK;
	inner->rse_first = one;
	BOOST_CHECK(!makePlan());
	inner->rse_first = nullptr;

	// The scalar aggregate's argument lives in its map, outside the
	// generic expression tree traversed for the enclosing CASE.
	const auto scalarBlr = aggregate({blr_group_by, 0, blr_map, 1, 0, 0, 0,
		blr_agg_total, blr_literal, blr_long, 0, 1, 0, 0, 0});
	AutoPtr<CompilerScratch> scalarCsb(parseBlr(scalarBlr));
	auto scalar = static_cast<AggregateSourceNode*>(scalarCsb->csb_node);
	inner->rse_relations.add(scalar);
	BOOST_REQUIRE(makePlan());
	scalar->map->sourceList[0] = FB_NEW_POOL(*pool) SumAggNode(*pool, false, false, gen);
	BOOST_CHECK(!makePlan());
	inner->rse_relations.clear();

	auto exists = FB_NEW_POOL(*pool) RseBoolNode(*pool, blr_any);
	exists->rse = inner;
	auto conditional = FB_NEW_POOL(*pool) ValueIfNode(*pool, exists, one, one);
	map.sourceList[0] = FB_NEW_POOL(*pool) CountAggNode(*pool, false, false, conditional);
	BOOST_REQUIRE(makePlan());
	inner->rse_boolean = predicate;
	BOOST_CHECK(!makePlan());
}

BOOST_AUTO_TEST_CASE(RollupDistinctArguments)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	MapNode map(*pool, 0);
	const auto makePlan = [&]()
	{
		return RollupStream::makePlan(context, csb, source->groupingSets, &map, source->getInputRse());
	};

	auto arg = MAKE_const_slong(2);
	map.sourceList.add(FB_NEW_POOL(*pool) SumAggNode(*pool, true, false, arg));
	map.sourceList.add(FB_NEW_POOL(*pool) AvgAggNode(*pool, true, false, arg));
	const auto only = makePlan();
	BOOST_REQUIRE(only);
	BOOST_CHECK_EQUAL(only->stateCount(), 0u);
	BOOST_CHECK_EQUAL(only->mergeCount, 0u);

	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false, arg));
	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, false, arg));
	map.sourceList.add(source->map->sourceList[0]);
	const auto mixed = makePlan();
	BOOST_REQUIRE(mixed);
	BOOST_CHECK_EQUAL(mixed->stateCount(), 2u);
	BOOST_CHECK_EQUAL(mixed->mergeCount, 2u);
	BOOST_REQUIRE_EQUAL(mixed->distinct.getCount(), 3u);
	BOOST_CHECK_EQUAL(mixed->distinct[2], 3u);
	BOOST_CHECK_EQUAL(mixed->aggregates[2].slot, 0u);
	BOOST_CHECK_EQUAL(mixed->aggregates[3].slot, 2u);
	BOOST_CHECK_EQUAL(mixed->aggregates[4].slot, 1u);
	BOOST_CHECK_EQUAL(mixed->sortMap.items[8].desc.dsc_dtype, dtype_boolean);
	BOOST_CHECK_EQUAL(mixed->sortMap.items[9].desc.dsc_dtype, dtype_long);

	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, true, arg));
	BOOST_CHECK(!makePlan());
}

BOOST_AUTO_TEST_CASE(GroupingSetsDistinctArguments)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;
	const UCHAR masks[] = {7, 0, 3, 4, 5, 6, 1, 2, 0, 7};
	grouping.setCount = sizeof(masks);
	grouping.masks.clear();
	grouping.masks.add(masks, grouping.setCount);
	MapNode map(*pool, 0);
	const auto plan = [&]()
	{
		return GroupingSetsStream::makeGraph(context, csb, grouping, map, source->getInputRse());
	};

	auto arg = MAKE_const_slong(2);
	map.sourceList.add(FB_NEW_POOL(*pool) SumAggNode(*pool, true, false, arg));
	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, false, false));
	map.sourceList.add(FB_NEW_POOL(*pool) AvgAggNode(*pool, true, false, arg));
	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, false, arg));
	map.sourceList.add(source->map->sourceList[0]);

	const auto graph = plan();
	BOOST_REQUIRE(graph && graph->cube);
	BOOST_CHECK(!graph->sharePartials);
	BOOST_CHECK_EQUAL(graph->steps.getCount(), 8u);
	BOOST_CHECK_EQUAL(graph->chains, 3u);
	BOOST_CHECK_EQUAL(graph->roots, 3u);
	BOOST_CHECK_EQUAL(graph->buffers, 0u);
	BOOST_CHECK_EQUAL(graph->stateCount(), 2u);
	BOOST_CHECK_EQUAL(graph->mergeCount, 2u);
	BOOST_REQUIRE(graph->distinctFormat);
	BOOST_REQUIRE_EQUAL(graph->distinctFormat->fmt_count, 3u);
	BOOST_REQUIRE_EQUAL(graph->distinct.getCount(), 3u);
	BOOST_CHECK_EQUAL(graph->distinct[1], 2u);
	BOOST_CHECK_EQUAL(graph->aggregates[1].slot, 0u);
	BOOST_CHECK_EQUAL(graph->aggregates[3].slot, 2u);
	BOOST_CHECK_EQUAL(graph->aggregates[4].slot, 1u);
	for (const auto& step : graph->steps)
	{
		BOOST_CHECK(!step.save);
		const auto mask = masks[step.occurrence];
		BOOST_CHECK_EQUAL(step.copies, mask == 0 || mask == 7 ? 2u : 1u);
	}

	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, true, arg));
	BOOST_CHECK(!plan());
}

BOOST_AUTO_TEST_CASE(SinglePassRollupSortLayout)
{
	const auto makePlan = [&](UCHAR aggregateCode)
	{
		// Literal parsing infers the type from the digits. Use a value wider than BIGINT.
		Bytes map = {blr_map, 1, 0, 4, 0, aggregateCode, blr_literal, blr_int128, 0, 20, 0};
		map.insert(map.end(), 20, '9');
		const auto blr = aggregate(withMap(map));
		AutoPtr<CompilerScratch> csb(parseBlr(blr));
		auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
		source->pass1(context, csb);
		source->pass2Rse(context, csb);

		return RollupStream::makePlan(context, csb, source->groupingSets, source->map, source->getInputRse());
	};

	// Only the null flag is needed, regardless of the argument width.
	const auto countPlan = makePlan(blr_agg_count2);
	BOOST_REQUIRE(countPlan);
	BOOST_CHECK_GT(countPlan->sortMap.keyLength, 0u);
	BOOST_CHECK_LE(countPlan->sortMap.length, countPlan->sortMap.keyLength + sizeof(SLONG));

	// The same INT128 state can be accumulated independently, but changing
	// the input order can cause an intermediate overflow (MAX, -1, 1).
	BOOST_CHECK(!makePlan(blr_agg_total));
}

BOOST_AUTO_TEST_CASE(GroupingLevelCopiesAndReopen)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	Record record(*pool, csb->csb_rpt[source->getStream()].csb_format);
	GroupingAggregatePlan plan(*pool);
	BOOST_REQUIRE(plan.build(context, csb, *source->groupingSets, *source->map,
		source->getInputRse(), true));
	BOOST_REQUIRE_EQUAL(plan.mergeCount, 1u);

	// SUM(4) over two sibling groups of two rows and one row. The first
	// group is emitted twice, but contributes just once to the parent.
	GroupingLevels levels(*pool, plan, *source->map, 2);
	const auto emit = [&](unsigned copies, SINT64 expected)
	{
		if (levels.firstCopy())
			levels.merge(context);

		record.nullify();
		const bool last = levels.emit(context, &record, copies);
		dsc result;
		BOOST_REQUIRE(EVL_field(nullptr, &record, 4, &result));
		BOOST_REQUIRE_EQUAL(result.dsc_dtype, dtype_int64);
		BOOST_CHECK_EQUAL(*reinterpret_cast<SINT64*>(result.dsc_address), expected);
		return last;
	};

	levels.openLevel();
	levels.openLevel();
	levels.accumulate(context, nullptr);
	levels.accumulate(context, nullptr);
	BOOST_CHECK(!emit(2, 8));
	BOOST_CHECK_EQUAL(levels.count(), 2u);
	BOOST_CHECK(emit(2, 8));
	BOOST_CHECK_EQUAL(levels.count(), 1u);
	levels.openLevel();
	levels.accumulate(context, nullptr);
	BOOST_CHECK(emit(1, 4));
	BOOST_CHECK(emit(1, 12));
	BOOST_CHECK_EQUAL(levels.count(), 0u);

	// Simulate closing the cursor between duplicate occurrences.
	levels.openLevel();
	levels.accumulate(context, nullptr);
	BOOST_CHECK(!emit(2, 4));
}

BOOST_AUTO_TEST_CASE(CompiledAggregateStates)
{
	// Use the SUM(4) from the BLR map, after the compiler has assigned a request slot.
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	const auto sum = nodeAs<AggNode>(source->map->sourceList[0]);
	BOOST_REQUIRE(sum);
	const auto offset = sum->impureOffset;
	AggregateState detail, total;
	BOOST_REQUIRE(total.init(*sum));
	for (unsigned i = 0; i < 3; ++i)
	{
		BOOST_REQUIRE(detail.init(*sum));
		detail.pass(context, nullptr);
		total.pass(context, nullptr);
		BOOST_CHECK_EQUAL(readInt64(detail), 4);
		detail.finish();
		BOOST_CHECK_EQUAL(readInt64(total), 4 * (i + 1));
	}
	total.finish();
	BOOST_CHECK_EQUAL(sum->impureOffset, offset);
}

BOOST_AUTO_TEST_CASE(IndependentCounts)
{
	CountAggNode count(*pool, false, false);
	AggregateState detail, total;
	BOOST_REQUIRE(detail.init(count));
	BOOST_REQUIRE(total.init(count));
	BOOST_CHECK_EQUAL(readInt64(detail), 0);
	total.pass(context, nullptr);
	detail.pass(context, nullptr);
	total.pass(context, nullptr);
	BOOST_CHECK_EQUAL(readInt64(detail), 1);
	BOOST_CHECK_EQUAL(readInt64(total), 2);
	detail.finish();

	// COUNT(expr) ignores NULL, unlike the argument-less COUNT(*).
	auto arg = MAKE_const_slong(0);
	CountAggNode countExpr(*pool, false, false, arg);
	BOOST_REQUIRE(detail.init(countExpr));
	detail.accumulate(context, nullptr);
	BOOST_CHECK_EQUAL(readInt64(detail), 0);
	detail.pass(context, nullptr);
	total.finish();
	BOOST_CHECK_EQUAL(readInt64(detail), 1);
	detail.finish();

	CountAggNode countNull(*pool, false, false, NullNode::instance());
	BOOST_REQUIRE(detail.init(countNull));
	detail.pass(context, nullptr);
	BOOST_CHECK_EQUAL(readInt64(detail), 0);
	detail.finish();
}

BOOST_AUTO_TEST_CASE(IndependentScaledSums)
{
	SLONG value = 125;
	LiteralNode arg(*pool);
	arg.litDesc.makeLong(-2, &value);
	SumAggNode sum(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	BOOST_CHECK_EQUAL(desc.dsc_dtype, dtype_int64);

	AggregateState detail, total;
	impure_value temp = {};
	BOOST_REQUIRE(total.init(sum));
	BOOST_REQUIRE(detail.init(sum));
	BOOST_CHECK(!detail.result(temp));
	detail.accumulate(context, nullptr);
	BOOST_CHECK(!detail.result(temp));
	total.pass(context, nullptr);
	detail.pass(context, nullptr);
	value = -125;
	detail.accumulate(context, &arg.litDesc);
	BOOST_CHECK_EQUAL(readInt64(detail, -2), 0);
	detail.finish();

	BOOST_REQUIRE(detail.init(sum));
	BOOST_CHECK(!detail.result(temp));
	value = std::numeric_limits<SLONG>::max();
	detail.accumulate(context, &arg.litDesc);
	total.accumulate(context, &arg.litDesc);
	BOOST_CHECK_EQUAL(readInt64(total, -2), SINT64(value) + 125);
	total.finish();
	BOOST_CHECK_EQUAL(readInt64(detail, -2), value);
	detail.finish();
}

BOOST_AUTO_TEST_CASE(IndependentWideSums)
{
	SINT64 value = std::numeric_limits<SINT64>::max();
	LiteralNode arg(*pool);
	arg.litDesc.makeInt64(-3, &value);
	SumAggNode sum(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	AggregateState state;
	BOOST_REQUIRE(state.init(sum));
	state.accumulate(context, &arg.litDesc);
	state.accumulate(context, &arg.litDesc);
	impure_value temp = {};
	const auto result = state.result(temp);
	BOOST_REQUIRE(result);
	BOOST_REQUIRE_EQUAL(result->dsc_dtype, dtype_int128);
	BOOST_CHECK_EQUAL(result->dsc_scale, -3);
	const auto wide = reinterpret_cast<const Int128*>(result->dsc_address);
	BOOST_CHECK(*wide == CInt128(value).add(CInt128(value)));
	state.finish();

	// Overflow in one level must not affect a second level or a subsequent group.
	arg.litDesc.makeInt128(0, &MAX_Int128);
	SumAggNode large(*pool, false, false, &arg);
	large.getDesc(context, nullptr, &desc);
	AggregateState other;
	BOOST_REQUIRE(other.init(large));
	BOOST_REQUIRE(state.init(large));
	state.accumulate(context, &arg.litDesc);
	CInt128 one(1);
	arg.litDesc.makeInt128(0, &one);
	other.accumulate(context, &arg.litDesc);
	BOOST_CHECK_EXCEPTION(state.accumulate(context, &arg.litDesc), status_exception,
		[](const status_exception& ex)
		{ return fb_utils::containsErrorCode(ex.value(), isc_exception_integer_overflow); });
	state.finish();
	BOOST_REQUIRE(state.init(large));
	BOOST_CHECK(!state.result(temp));
	BOOST_REQUIRE(other.result(temp));
	BOOST_CHECK(*reinterpret_cast<const Int128*>(other.result(temp)->dsc_address) == one);
	other.finish();
	state.finish();
}

BOOST_AUTO_TEST_CASE(IndependentStateEligibility)
{
	LiteralNode arg(*pool);
	arg.litDesc.makeShort(-2);
	AggregateState state;
	dsc desc;
	SumAggNode sum(*pool, false, false, &arg);
	BOOST_CHECK(!state.init(sum));
	sum.getDesc(context, nullptr, &desc);
	BOOST_REQUIRE(state.init(sum));
	state.finish();
	sum.sort = FB_NEW_POOL(*pool) SortNode(*pool);
	BOOST_CHECK(!state.init(sum));

	CountAggNode countDistinct(*pool, true, false, &arg);
	CountAggNode countDialect1(*pool, false, true);
	AvgAggNode avg(*pool, false, false, &arg);
	BOOST_CHECK(!state.init(countDistinct));
	BOOST_CHECK(!state.init(countDialect1));
	BOOST_CHECK(!state.init(avg));

	SumAggNode distinctSum(*pool, true, false, &arg);
	distinctSum.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!state.init(distinctSum));
	SumAggNode legacySum(*pool, false, true, &arg);
	legacySum.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!state.init(legacySum));
	arg.litDesc.makeDouble();
	SumAggNode floating(*pool, false, false, &arg);
	floating.getDesc(context, nullptr, &desc);
	BOOST_REQUIRE(state.init(floating));
	BOOST_CHECK(!floating.supportsMerge());
	BOOST_CHECK(!floating.supportsPartial());
	state.finish();
	arg.litDesc.makeDecimal128();
	SumAggNode decimal(*pool, false, false, &arg);
	decimal.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!state.init(decimal));
}

BOOST_AUTO_TEST_CASE(GroupingPlanCosts)
{
	constexpr unsigned MB = 1024 * 1024;
	const auto small = HashAggregateStream::getBudget(MB);
	const auto large = HashAggregateStream::getBudget(64 * MB);
	BOOST_CHECK_EQUAL(HashAggregateStream::getBudget(0), 0u);
	BOOST_CHECK_EQUAL(small, MB / 4);
	BOOST_CHECK_LT(small, large);
	BOOST_CHECK_EQUAL(HashAggregateStream::getCapacity(0, 16, 3), 0u);
	BOOST_CHECK_EQUAL(HashAggregateStream::getCapacity(small, 24000, 3), 0u);
	BOOST_CHECK_GT(HashAggregateStream::getCapacity(large, 16, 3), 2048u);
	BOOST_CHECK_LT(HashAggregateStream::getCapacity(large, 16, 10),
		HashAggregateStream::getCapacity(large, 16, 3));

	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	auto& grouping = *source->groupingSets;
	GroupingSetsStream::Graph graph(*pool, grouping, *source->map);
	auto format = Format::newFormat(*pool, 3);
	format->fmt_length = 160;
	graph.format = format;
	graph.hashCapacity = HashAggregateStream::getCapacity(large, 16, 3);
	graph.statistics.completeStats = true;
	graph.statistics.indexedGroups = 6400;
	BOOST_CHECK(graph.estimate(100000, false).useHash());
	BOOST_CHECK(!graph.estimate(1, false).useHash());
	graph.hashCapacity = HashAggregateStream::getCapacity(small, 16, 3);
	BOOST_CHECK(!graph.estimate(100000, false).useHash());
	// The same marginals can describe very different pairs. Only
	// discount a possible spill when the measured prefix still fits.
	const auto spill = graph.estimate(100000, false).hashCost;
	graph.statistics.combinedBase = 500;
	const auto uncertain = graph.estimate(100000, false);
	BOOST_CHECK_EQUAL(uncertain.groups, 6400);
	BOOST_CHECK_LT(uncertain.hashCost, spill);
	graph.statistics.combinedBase = 2000;
	BOOST_CHECK_EQUAL(graph.estimate(100000, false).hashCost, spill);
	graph.statistics.combinedBase = 0;
	graph.statistics.indexedGroups = 100;
	BOOST_CHECK(graph.estimate(100000, false).useHash());
	BOOST_CHECK_GT(graph.estimate(100000, true).hashCost, graph.estimate(100000, false).hashCost);
	graph.statistics.indexedGroups = 99000;
	BOOST_CHECK(!graph.estimate(100000, false).useHash());
}

BOOST_AUTO_TEST_CASE(HashGroupingCapacity)
{
	// A small table must not pay for the maximum bucket directory.
	const auto capacity = [](unsigned budget)
	{
		return HashAggregateStream::getCapacity(budget, 16, 2);
	};
	BOOST_CHECK_EQUAL(capacity(1), 0u);
	BOOST_CHECK_GT(capacity(32 * 1024), 0u);

	// Raising the budget must never lose slots as the directory grows.
	unsigned previous = 0;
	for (unsigned budget = 0; budget <= 4 * 1024 * 1024; budget += 1024)
	{
		const auto groups = capacity(budget);
		BOOST_REQUIRE(groups >= previous);
		BOOST_REQUIRE(groups * (16 + 2 * sizeof(AggregateState)) <= budget);
		previous = groups;
	}

	// A single partition may now address more than 65535 entries.
	const auto large = HashAggregateStream::getBudget(128 * 1024 * 1024);
	BOOST_CHECK_GT(HashAggregateStream::getCapacity(large, 16, 1), MAX_USHORT);
}

BOOST_AUTO_TEST_CASE(GroupingIndexStatisticsAndOrder)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;
	const UCHAR masks[] = {7, 4, 6, 2, 0, 3, 5, 1, 4, 6, 6};
	grouping.setCount = sizeof(masks);
	grouping.masks.clear();
	grouping.masks.add(masks, grouping.setCount);
	const auto graph = GroupingSetsStream::makeGraph(context, csb, grouping,
		*source->map, source->getInputRse());
	BOOST_REQUIRE(graph && graph->cube);
	const GroupingCardinality planned(grouping, graph);
	const GroupingCardinality unplanned(grouping);
	BOOST_CHECK_CLOSE(planned.estimate(4096), unplanned.estimate(4096), 0.00001);
	BOOST_CHECK_EQUAL(planned.estimate(1), grouping.setCount);
	graph->format = Format::newFormat(*pool, 3);
	for (unsigned i = 0; i < 3; ++i)
		grouping.keys[i] = FB_NEW_POOL(*pool) FieldNode(*pool, 1, static_cast<USHORT>(i), true);

	index_desc index = {};
	index.idx_count = 3;
	for (unsigned i = 0; i < 3; ++i)
	{
		index.idx_rpt[i].idx_field = 2 - i;
		index.idx_rpt[i].idx_selectivity = 1.0f / (4u << i);
	}

	GroupingCardinality cardinality(grouping);
	index.idx_flags = idx_condition;
	cardinality.considerIndexes(&index, 1, 1, nullptr, graph->format);
	BOOST_CHECK_EQUAL(cardinality.statistics.indexedGroups, 0);
	index.idx_flags = 0;
	cardinality.considerIndexes(&index, 1, 2, nullptr, graph->format);
	BOOST_CHECK_EQUAL(cardinality.statistics.indexedGroups, 0);
	index.idx_count = 2;
	cardinality.considerIndexes(&index, 1, 1, nullptr, graph->format);
	BOOST_CHECK_EQUAL(cardinality.statistics.indexedGroups, 8);
	BOOST_CHECK(!cardinality.statistics.completeStats);
	index.idx_count = 3;
	cardinality.considerIndexes(&index, 1, 1, nullptr, graph->format);
	BOOST_CHECK_EQUAL(cardinality.statistics.indexedGroups, 16);
	BOOST_CHECK(cardinality.statistics.completeStats);

	graph->useIndex(index);
	BOOST_REQUIRE_EQUAL(graph->steps.getCount(), 8u);
	BOOST_CHECK_EQUAL(grouping.masks[graph->steps[1].occurrence], 6u);
	BOOST_CHECK_EQUAL(grouping.masks[graph->steps[2].occurrence], 4u);
	unsigned seen = 0;
	for (const auto& step : graph->steps)
	{
		const auto mask = grouping.masks[step.occurrence];
		BOOST_CHECK_EQUAL(step.copies, mask == 6 ? 3u : mask == 4 ? 2u : 1u);
		seen |= 1u << mask;
		if (step.parent != MAX_USHORT)
			BOOST_CHECK_EQUAL(grouping.masks[graph->steps[step.parent].occurrence] & mask, mask);
	}
	BOOST_CHECK_EQUAL(seen, 255u);
	index.idx_flags = idx_unique;
	cardinality.considerIndexes(&index, 1, 1, nullptr, graph->format);
	BOOST_CHECK(!cardinality.statistics.unique);
	BOOST_CHECK_EQUAL(cardinality.statistics.estimate(100000), 16);

	index.idx_flags |= idx_primary;
	cardinality.considerIndexes(&index, 1, 1, nullptr, graph->format);
	BOOST_CHECK(cardinality.statistics.unique);
	BOOST_CHECK_EQUAL(cardinality.statistics.estimate(100000), 100000);
}

BOOST_AUTO_TEST_CASE(BufferedGroupingIndexOrder)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	source->pass1(context, csb);
	source->pass2Rse(context, csb);
	auto& grouping = *source->groupingSets;
	for (unsigned i = 0; i < 3; ++i)
		grouping.keys[i] = FB_NEW_POOL(*pool) FieldNode(*pool, 1, static_cast<USHORT>(i), true);

	MapNode map(*pool, 0);
	map.sourceList.add(FB_NEW_POOL(*pool) CountAggNode(*pool, true, false, MAKE_const_slong(2)));
	const auto plan = [&](const Bytes& masks)
	{
		grouping.setCount = static_cast<USHORT>(masks.size());
		grouping.masks.clear();
		grouping.masks.add(masks.data(), grouping.setCount);
		return GroupingSetsStream::makeGraph(context, csb, grouping, map, source->getInputRse());
	};

	// CUBE with a repeated subtotal. The index permutes the masks of all
	// chains, including independent ones that must still sort buffered rows.
	auto graph = plan({0, 1, 2, 3, 4, 5, 6, 7, 4});
	BOOST_REQUIRE(graph && graph->cube && !graph->sharePartials);
	BOOST_CHECK_EQUAL(graph->roots, 3u);
	SortNode order(*pool);
	UCHAR ends[3];
	graph->setOrder(order, ends, 0);
	BOOST_REQUIRE_EQUAL(order.expressions.getCount(), 3u);
	BOOST_CHECK_EQUAL(ends[0], 3u);
	index_desc index = {};
	index.idx_count = 3;
	for (unsigned i = 0; i < 3; ++i)
		index.idx_rpt[i].idx_field = 2 - i;
	graph->useIndex(index);
	BOOST_CHECK_EQUAL(graph->orderedRoot, 0u);
	BOOST_CHECK_EQUAL(grouping.masks[graph->steps[1].occurrence], 6u);
	BOOST_CHECK_EQUAL(grouping.masks[graph->steps[2].occurrence], 4u);
	BOOST_CHECK_EQUAL(graph->steps[2].copies, 2u);

	// GROUPING SETS ((a, b), (a), (c), ()). Only the second root can
	// use an index on c. The first root still requires a before b.
	graph = plan({3, 1, 4, 0});
	BOOST_REQUIRE(graph && !graph->cube && graph->roots == 2);
	graph->setOrder(order, ends, 0);
	BOOST_REQUIRE_EQUAL(order.expressions.getCount(), 2u);
	BOOST_CHECK_EQUAL(ends[0], 1u);
	BOOST_CHECK_EQUAL(ends[1], 2u);
	const auto other = graph->steps.getCount() - 1;
	graph->setOrder(order, ends, other);
	BOOST_REQUIRE_EQUAL(order.expressions.getCount(), 1u);
	BOOST_CHECK(order.expressions[0] == grouping.keys[2]);
	index.idx_count = 1;
	graph->useIndex(index, other);
	BOOST_CHECK_EQUAL(graph->orderedRoot, other);
}

BOOST_AUTO_TEST_CASE(GroupingOutputCardinality)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	auto& grouping = *source->groupingSets;
	auto format = Format::newFormat(*pool, 3);
	for (unsigned i = 0; i < 3; ++i)
		grouping.keys[i] = FB_NEW_POOL(*pool) FieldNode(*pool, 1, static_cast<USHORT>(i), true);

	GroupingCardinality cardinality(grouping);
	const auto check = [&](double rows)
	{
		double estimates[8];
		grouping.setCount = 1;
		for (unsigned mask = 0; mask < 8; ++mask)
		{
			grouping.masks[0] = mask;
			estimates[mask] = cardinality.estimate(rows);
			BOOST_CHECK_GE(estimates[mask], 1);
			BOOST_CHECK_LE(estimates[mask], MAX(rows, 1.0));
			for (unsigned subset = 0; subset < mask; ++subset)
			{
				if ((subset & mask) == subset)
					BOOST_CHECK_LE(estimates[subset], estimates[mask]);
			}
		}

		BOOST_CHECK_EQUAL(estimates[0], 1);
		BOOST_CHECK_EQUAL(estimates[7], cardinality.statistics.estimate(MAX(rows, 1.0)));
		const UCHAR masks[] = {7, 1, 0, 3, 1, 0};
		grouping.setCount = sizeof(masks);
		grouping.masks.clear();
		grouping.masks.add(masks, grouping.setCount);
		BOOST_CHECK_CLOSE(cardinality.estimate(rows),
			estimates[7] + 2 * estimates[1] + estimates[3] + 2, 0.00001);
	};

	check(0);
	check(4096);
	index_desc index = {};
	index.idx_count = 3;
	index.idx_flags = idx_unique;
	for (unsigned i = 0; i < 3; ++i)
	{
		index.idx_rpt[i].idx_field = i;
		index.idx_rpt[i].idx_selectivity = 1.0f / (2u << (2 * i));
	}

	// Nullable UNIQUE uses the statistics for (a), (a,b) and (a,b,c).
	cardinality.considerIndexes(&index, 1, 1, nullptr, format);
	check(4);
	check(4096);
	BOOST_CHECK_EQUAL(cardinality.estimate(4096), 32 + 2 * 2 + 8 + 2);

	// Conflicting statistics cannot put (a,b) below (a).
	index.idx_rpt[0].idx_selectivity = 1.0f / 64;
	cardinality.considerIndexes(&index, 1, 1, nullptr, format);
	check(4096);
	BOOST_CHECK_EQUAL(cardinality.estimate(4096), 4 * 64 + 2);

	// A proven unique subset saturates its supersets, even without stats.
	index.idx_count = 1;
	index.idx_flags |= idx_primary;
	index.idx_rpt[0].idx_selectivity = 0;
	cardinality.considerIndexes(&index, 1, 1, nullptr, format);
	check(4096);
	BOOST_CHECK_EQUAL(cardinality.estimate(4096), 4 * 4096 + 2);

	GroupingSetsDesc empty(*pool);
	empty.setCount = 3;
	BOOST_CHECK_EQUAL(GroupingCardinality(empty).estimate(0), 3);
}

BOOST_AUTO_TEST_CASE(GroupingSeparateIndexes)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	auto& grouping = *source->groupingSets;
	auto format = Format::newFormat(*pool, 3);
	for (unsigned i = 0; i < 3; ++i)
	{
		grouping.keys[i] = FB_NEW_POOL(*pool) FieldNode(*pool, 1, static_cast<USHORT>(i), true);
		format->fmt_desc[i].makeLong(0);
	}

	index_desc indexes[5] = {};
	for (unsigned i = 0; i < 5; ++i)
	{
		auto& index = indexes[i];
		index.idx_id = i;
		index.idx_count = 1;
		index.idx_rpt[0].idx_field = i % 3;
		index.idx_rpt[0].idx_selectivity = 1.0f / (4u << (i % 3));
	}

	const auto check = [&](unsigned count, double distinct, bool complete, bool combined)
	{
		GroupingCardinality cardinality(grouping);
		cardinality.considerIndexes(indexes, count, 1, nullptr, format);
		BOOST_CHECK_EQUAL(cardinality.statistics.indexedGroups, distinct);
		BOOST_CHECK_EQUAL(cardinality.statistics.completeStats, complete);
		BOOST_CHECK_EQUAL(cardinality.statistics.combinedBase > 0, combined);
		BOOST_CHECK_EQUAL(cardinality.statistics.estimate(4), 4);
		if (count == 3)
		{
			// A product near the input size does not establish uniqueness.
			BOOST_CHECK_EQUAL(cardinality.statistics.estimate(1024), 128);
			BOOST_CHECK_EQUAL(cardinality.statistics.estimate(65536), 512);
		}
	};

	// Missing columns keep the fallback. Duplicated indexes add no new keys.
	check(2, 32, false, true);
	check(3, 512, true, true);
	check(5, 512, true, true);

	// Prefer a joint prefix even when its estimate is lower than the product.
	indexes[3].idx_count = 2;
	indexes[3].idx_rpt[1].idx_field = 1;
	indexes[3].idx_rpt[1].idx_selectivity = 1.0f / 8;
	check(4, 128, true, true);

	// Overlapping (b,c) must not multiply (a,b) by another factor of b.
	indexes[4].idx_count = 2;
	indexes[4].idx_rpt[1].idx_field = 2;
	indexes[4].idx_rpt[1].idx_selectivity = 1.0f / 32;
	check(5, 128, true, true);
	std::swap(indexes[4], indexes[0]);
	check(5, 128, true, true);

	indexes[3].idx_count = 3;
	indexes[3].idx_rpt[2].idx_field = 2;
	indexes[3].idx_rpt[2].idx_selectivity = 1.0f / 64;
	check(5, 64, true, false);
	indexes[3].idx_flags = idx_condition | idx_unique;
	check(5, 128, true, true);
}

BOOST_AUTO_TEST_CASE(GroupingExpressionStatistics)
{
	const auto blr = aggregate(rollup);
	AutoPtr<CompilerScratch> csb(parseBlr(blr));
	auto source = static_cast<AggregateSourceNode*>(csb->csb_node);
	auto& grouping = *source->groupingSets;
	auto format = Format::newFormat(*pool, 8);
	format->fmt_desc[7].makeInt64(0);

	FieldNode field(*pool, 1, 7, true);
	FieldNode indexed(*pool, 0, 7, true);
	SLONG value = 2;
	LiteralNode literal(*pool);
	literal.litDesc.makeLong(0);
	literal.litDesc.dsc_address = reinterpret_cast<UCHAR*>(&value);
	ArithmeticNode key(*pool, blr_multiply, false, &field, &literal);
	ArithmeticNode expression(*pool, blr_multiply, false, &indexed, &literal);
	grouping.keys[0] = &key;

	index_desc index = {};
	index.idx_count = 1;
	index.idx_rpt[0].idx_field = 7;
	index.idx_rpt[0].idx_selectivity = 1.0f / 64;
	const auto groups = [&](StreamType stream)
	{
		GroupingCardinality cardinality(grouping);
		cardinality.considerIndexes(&index, 1, stream, nullptr, format);
		return cardinality.statistics.estimate(1024);
	};

	BOOST_CHECK_EQUAL(groups(1), 32);
	index.idx_flags = idx_expression;
	index.idx_expression_node = &expression;
	BOOST_CHECK_EQUAL(groups(1), 64);
	BOOST_CHECK_EQUAL(groups(2), 32);
	index.idx_flags |= idx_unique;
	// The indexed expression can return NULL even for a NOT NULL input.
	BOOST_CHECK_EQUAL(groups(1), 64);
	index.idx_flags |= idx_condition;
	BOOST_CHECK_EQUAL(groups(1), 32);

	ArithmeticNode shifted(*pool, blr_add, false, &field, &literal);
	grouping.keys[0] = &shifted;
	index.idx_flags = idx_expression;
	BOOST_CHECK_EQUAL(groups(1), 32);
	index.idx_flags = 0;
	BOOST_CHECK_EQUAL(groups(1), 64);
	format->fmt_desc[7].makeDouble();
	BOOST_CHECK_EQUAL(groups(1), 32);
}

BOOST_AUTO_TEST_CASE(HashGroupingKeys)
{
	auto format = Format::newFormat(*pool, 2);
	auto& amount = format->fmt_desc[0];
	amount.makeLong(-2);
	BOOST_CHECK(HashAggregateStream::supportsKey(amount));
	amount.dsc_address = (UCHAR*)(IPTR) sizeof(SLONG);
	auto& id = format->fmt_desc[1];
	id.makeInt64(0);
	id.dsc_address = (UCHAR*)(IPTR) sizeof(SINT64);
	format->fmt_length = 2 * sizeof(SINT64);

	Record a(*pool, format), b(*pool, format);
	a.nullify();
	b.nullify();
	const auto matches = [&]() { return HashAggregateStream::equalKeys(context, a, b.getData()); };
	BOOST_CHECK(matches());

	// Candidates in the same bucket must match every key, including null flags.
	a.clearNull(0);
	BOOST_CHECK(!matches());
	b.clearNull(0);
	BOOST_CHECK(matches());
	const SLONG scaled = 125;
	memcpy(a.getData() + sizeof(SLONG), &scaled, sizeof(scaled));
	BOOST_CHECK(!matches());
	memcpy(b.getData() + sizeof(SLONG), &scaled, sizeof(scaled));
	BOOST_CHECK(matches());
	b.clearNull(1);
	BOOST_CHECK(!matches());
	a.clearNull(1);
	BOOST_CHECK(matches());
	b.getData()[sizeof(SINT64)] = 1;
	BOOST_CHECK(!matches());

	dsc desc;
	desc.makeVarying(20, CS_NONE);
	BOOST_CHECK(HashAggregateStream::supportsKey(desc));
	desc.makeDouble();
	BOOST_CHECK(!HashAggregateStream::supportsKey(desc));
}

BOOST_AUTO_TEST_CASE(MergePartitions)
{
	LiteralNode arg(*pool);
	const auto check = [&](auto& value)
	{
		CountAggNode rows(*pool, false, false);
		CountAggNode count(*pool, false, false, &arg);
		SumAggNode sum(*pool, false, false, &arg);
		AvgAggNode avg(*pool, false, false, &arg);
		MaxMinAggNode minimum(*pool, MaxMinAggNode::TYPE_MIN, &arg);
		MaxMinAggNode maximum(*pool, MaxMinAggNode::TYPE_MAX, &arg);
		StatefulAggNode* nodes[] = {&rows, &count, &sum, &avg, &minimum, &maximum};

		// NULL, 125, -411, NULL, 0, 9. Try every split between consecutive rows.
		const SSHORT input[] = {0, 125, -411, 0, 0, 9};
		for (auto node : nodes)
		{
			dsc desc;
			node->getDesc(context, nullptr, &desc);
			BOOST_REQUIRE(node->supportsMerge());
			AggregateState direct;
			BOOST_REQUIRE(direct.init(*node));
			const auto append = [&](AggregateState& state, unsigned index)
			{
				value = input[index];
				state.accumulate(context, index == 0 || index == 3 ? nullptr : &arg.litDesc);
			};
			for (unsigned i = 0; i < FB_NELEM(input); ++i)
				append(direct, i);

			impure_value temp = {};
			const auto expected = direct.result(temp);
			BOOST_REQUIRE(expected);
			for (unsigned cuts = 0; cuts < (1u << (FB_NELEM(input) - 1)); ++cuts)
			{
				AggregateState total, part, buffered;
				BOOST_REQUIRE(total.init(*node));
				BOOST_REQUIRE(buffered.init(*node));
				BOOST_REQUIRE(node->supportsPartial());
				BOOST_REQUIRE(part.init(*node));
				BOOST_REQUIRE(total.merge(context, part));
				for (unsigned i = 0; i < FB_NELEM(input); ++i)
				{
					append(part, i);
					if (i + 1 == FB_NELEM(input) || (cuts & (1u << i)))
					{
						BOOST_REQUIRE(total.merge(context, part));
						UCHAR row[sizeof(AggregateState::Partial) + 1];
						part.storePartial(row + 1);
						part.finish();
						buffered.mergePartial(context, row + 1);
						BOOST_REQUIRE(part.init(*node));
					}
				}

				BOOST_REQUIRE(total.merge(context, part));
				impure_value output = {};
				const auto result = total.result(output);
				BOOST_REQUIRE(result);
				BOOST_CHECK_EQUAL(result->dsc_dtype, desc.dsc_dtype);
				BOOST_CHECK_EQUAL(result->dsc_scale, desc.dsc_scale);
				BOOST_CHECK_EQUAL(MOV_compare(context, result, expected), 0);
				const auto restored = buffered.result(output);
				BOOST_REQUIRE(restored);
				BOOST_CHECK_EQUAL(MOV_compare(context, restored, expected), 0);
				buffered.finish();
				part.finish();
				total.finish();
			}
			direct.finish();
		}
	};

	SSHORT small = 0;
	SLONG integer = 0;
	SINT64 big = 0;
	arg.litDesc.makeShort(-2, &small);
	check(small);
	arg.litDesc.makeLong(-2, &integer);
	check(integer);
	arg.litDesc.makeInt64(-2, &big);
	check(big);
}

BOOST_AUTO_TEST_CASE(MergeWideTotals)
{
	SINT64 value = MAX_SINT64;
	LiteralNode arg(*pool);
	arg.litDesc.makeInt64(-3, &value);
	SumAggNode sum(*pool, false, false, &arg);
	AvgAggNode avg(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	avg.getDesc(context, nullptr, &desc);
	AggregateState left, right;
	BOOST_REQUIRE(left.init(sum));
	BOOST_REQUIRE(right.init(sum));
	left.pass(context, nullptr);
	right.pass(context, nullptr);
	BOOST_REQUIRE(left.merge(context, right));
	right.finish();
	impure_value temp = {};
	const auto result = left.result(temp);
	BOOST_REQUIRE(result);
	BOOST_CHECK_EQUAL(result->dsc_dtype, dtype_int128);
	BOOST_CHECK_EQUAL(result->dsc_scale, -3);
	BOOST_CHECK(*reinterpret_cast<const Int128*>(result->dsc_address) == CInt128(value).add(CInt128(value)));
	left.finish();

	// Finalizing a partial average must not lose the sum, count or remainder.
	BOOST_REQUIRE(left.init(avg));
	BOOST_REQUIRE(right.init(avg));
	BOOST_REQUIRE(left.merge(context, right));
	BOOST_CHECK(!left.result(temp));
	right.pass(context, nullptr);
	right.pass(context, nullptr);
	BOOST_CHECK_EQUAL(readInt64(right, -3), MAX_SINT64);
	value = -MAX_SINT64;
	left.pass(context, nullptr);
	BOOST_REQUIRE(left.merge(context, right));
	BOOST_CHECK_EQUAL(readInt64(right, -3), MAX_SINT64);
	BOOST_CHECK_EQUAL(readInt64(left, -3), MAX_SINT64 / 3);
	right.finish();
	left.pass(context, nullptr);
	BOOST_CHECK_EQUAL(readInt64(left, -3), 0);
	left.finish();
}

BOOST_AUTO_TEST_CASE(FloatingPointLevels)
{
	LiteralNode arg(*pool);
	double value = 2.5;
	arg.litDesc.makeDouble(&value);
	SumAggNode sum(*pool, false, false, &arg);
	AvgAggNode avg(*pool, false, false, &arg);
	StatefulAggNode* nodes[] = {&sum, &avg};
	for (auto node : nodes)
	{
		dsc desc;
		node->getDesc(context, nullptr, &desc);
		BOOST_CHECK_EQUAL(desc.dsc_dtype, dtype_double);
		BOOST_CHECK(!node->supportsMerge());
		BOOST_CHECK(!node->supportsPartial());
		AggregateState detail, total;
		BOOST_REQUIRE(detail.init(*node));
		BOOST_REQUIRE(total.init(*node));
		impure_value temp = {};
		detail.accumulate(context, nullptr);
		BOOST_CHECK(!detail.result(temp));
		value = 2.5;
		detail.accumulate(context, &arg.litDesc);
		total.accumulate(context, &arg.litDesc);
		BOOST_CHECK(!total.merge(context, detail));
		value = -1;
		total.accumulate(context, &arg.litDesc);
		const auto read = [&](AggregateState& state)
		{
			const auto result = state.result(temp);
			BOOST_REQUIRE(result);
			BOOST_REQUIRE_EQUAL(result->dsc_dtype, dtype_double);
			return *reinterpret_cast<const double*>(result->dsc_address);
		};
		BOOST_CHECK_EQUAL(read(detail), 2.5);
		const double expected = node == &sum ? 1.5 : 0.75;
		BOOST_CHECK_EQUAL(read(total), expected);
		// Repeated grouping sets may finalize the same average more than once.
		BOOST_CHECK_EQUAL(read(total), expected);
		detail.finish();
		total.finish();
	}
}

BOOST_AUTO_TEST_CASE(MergeCompatibility)
{
	CountAggNode count(*pool, false, false), other(*pool, false, false);
	AggregateState target, source;
	BOOST_CHECK(!target.merge(context, source));
	BOOST_REQUIRE(target.init(count));
	target.pass(context, nullptr);
	BOOST_CHECK(!target.merge(context, target));
	BOOST_CHECK(!target.merge(context, source));
	BOOST_REQUIRE(source.init(other));
	source.pass(context, nullptr);
	BOOST_CHECK(!target.merge(context, source));
	BOOST_CHECK_EQUAL(readInt64(target), 1);
	source.finish();
	target.finish();

	LiteralNode arg(*pool);
	arg.litDesc.makeInt128(0, &MAX_Int128);
	SumAggNode sum(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	BOOST_REQUIRE(target.init(sum));
	BOOST_REQUIRE(source.init(sum));
	BOOST_CHECK(!sum.supportsMerge());
	BOOST_CHECK(!target.merge(context, source));
	target.finish();
	source.finish();

	AvgAggNode avg(*pool, false, false, &arg);
	avg.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!avg.supportsMerge());
	arg.litDesc.makeDouble();
	avg.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!avg.supportsMerge());
	MaxMinAggNode minimum(*pool, MaxMinAggNode::TYPE_MIN, &arg);
	minimum.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!minimum.supportsMerge());
	arg.litDesc.makeTimeTz();
	minimum.getDesc(context, nullptr, &desc);
	BOOST_CHECK(!minimum.supportsMerge());
}

BOOST_AUTO_TEST_CASE(MergeFixedExtrema)
{
	SSHORT small = -123;
	SINT64 big = MIN_SINT64;
	UCHAR flag = 1;
	GDS_DATE date = 60000;
	GDS_TIME time = 123456;
	GDS_TIMESTAMP stamp = {date, time};
	dsc inputs[7];
	inputs[0].makeShort(-2, &small);
	inputs[1].makeInt64(-4, &big);
	inputs[2].makeInt128(-6, &MAX_Int128);
	inputs[3].makeBoolean(&flag);
	inputs[4].makeDate(&date);
	inputs[5].makeTime(&time);
	inputs[6].makeTimestamp(&stamp);
	for (const auto& input : inputs)
	{
		LiteralNode arg(*pool);
		arg.litDesc = input;
		for (auto type : {MaxMinAggNode::TYPE_MIN, MaxMinAggNode::TYPE_MAX})
		{
			MaxMinAggNode node(*pool, type, &arg);
			dsc desc;
			node.getDesc(context, nullptr, &desc);
			AggregateState target, source;
			BOOST_REQUIRE(target.init(node));
			BOOST_REQUIRE(source.init(node));
			impure_value temp = {};
			source.accumulate(context, nullptr);
			BOOST_REQUIRE(target.merge(context, source));
			BOOST_CHECK(!target.result(temp));
			source.accumulate(context, &input);
			BOOST_REQUIRE(target.merge(context, source));
			const auto result = target.result(temp);
			BOOST_REQUIRE(result);
			BOOST_CHECK(result->dsc_address != source.result(temp)->dsc_address);
			source.finish();
			BOOST_CHECK_EQUAL(result->dsc_dtype, desc.dsc_dtype);
			BOOST_CHECK_EQUAL(result->dsc_scale, desc.dsc_scale);
			BOOST_CHECK_EQUAL(MOV_compare(context, result, &input), 0);
			target.finish();
		}
	}
}

BOOST_AUTO_TEST_CASE(MergeOverflow)
{
	SLONG value = 1;
	LiteralNode arg(*pool);
	arg.litDesc.makeLong(0, &value);
	CountAggNode count(*pool, false, false);
	SumAggNode sum(*pool, false, false, &arg);
	dsc desc;
	sum.getDesc(context, nullptr, &desc);
	const auto overflow = [](const status_exception& ex)
	{
		return fb_utils::containsErrorCode(ex.value(), isc_exception_integer_overflow);
	};

	// Build very large groups by doubling a partial state, without a huge input.
	const auto fill = [&](AggregateState& total, StatefulAggNode& node, unsigned steps)
	{
		BOOST_REQUIRE(total.init(node));
		for (unsigned i = 0; i < steps; ++i)
		{
			AggregateState copy;
			BOOST_REQUIRE(copy.init(node));
			BOOST_REQUIRE(copy.merge(context, total));
			BOOST_REQUIRE(total.merge(context, copy));
			total.pass(context, nullptr);
			copy.finish();
		}
	};

	AggregateState rows, one;
	fill(rows, count, 63);
	BOOST_REQUIRE(one.init(count));
	one.pass(context, nullptr);
	BOOST_CHECK_EXCEPTION((void) rows.merge(context, one), status_exception, overflow);
	BOOST_CHECK_EQUAL(readInt64(rows), MAX_SINT64);
	BOOST_CHECK_EQUAL(readInt64(one), 1);
	one.finish();
	rows.finish();

	for (int sign : {1, -1})
	{
		AggregateState total, part;
		value = 4 * sign;
		fill(total, sum, 61);
		value = sign > 0 ? 3 : -4;
		total.pass(context, nullptr);
		const SINT64 limit = sign > 0 ? MAX_SINT64 : MIN_SINT64;
		BOOST_CHECK_EQUAL(readInt64(total), limit);

		// The subtotal (-1) + (2 - 1) is zero, but its peak must survive
		// the first merge and trigger overflow when appended to the limit.
		AggregateState tail;
		BOOST_REQUIRE(part.init(sum));
		BOOST_REQUIRE(tail.init(sum));
		value = -sign;
		part.pass(context, nullptr);
		value = 2 * sign;
		tail.pass(context, nullptr);
		value = -sign;
		tail.pass(context, nullptr);
		BOOST_REQUIRE(part.merge(context, tail));
		tail.finish();
		BOOST_CHECK_EQUAL(readInt64(part), 0);
		BOOST_CHECK_EXCEPTION((void) total.merge(context, part), status_exception, overflow);
		UCHAR packed[sizeof(AggregateState::Partial)];
		part.storePartial(packed);
		BOOST_CHECK_EXCEPTION(total.mergePartial(context, packed), status_exception, overflow);
		BOOST_CHECK_EQUAL(readInt64(total), limit);
		total.pass(context, nullptr);
		BOOST_REQUIRE(total.merge(context, part));
		BOOST_CHECK_EQUAL(readInt64(total), limit - sign);
		part.finish();
		total.finish();
	}
}

BOOST_AUTO_TEST_CASE(FirstChangedKey)
{
	impure_value previous[3] = {}, current[3] = {};
	const auto prefix = [&]() { return firstChangedKey(context, 3, previous, current); };
	BOOST_CHECK_EQUAL(firstChangedKey(context, 0, nullptr, nullptr), 0u);
	BOOST_CHECK_EQUAL(prefix(), 3u);
	previous[2].make_long(1);
	BOOST_CHECK_EQUAL(prefix(), 2u);
	current[2].make_long(2);
	BOOST_CHECK_EQUAL(prefix(), 2u);
	current[1].make_long(5);
	BOOST_CHECK_EQUAL(prefix(), 1u);
	previous[0].make_long(-1);
	current[0].make_long(1);
	BOOST_CHECK_EQUAL(prefix(), 0u);
	current[0].make_long(-1);
	previous[1].make_int64(500, -2);
	BOOST_CHECK_EQUAL(prefix(), 2u);
	current[2].make_long(1);
	BOOST_CHECK_EQUAL(prefix(), 3u);
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
