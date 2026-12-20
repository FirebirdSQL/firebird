#include "TestContext.h"

#include "../jrd/blb.h"
#include "../jrd/blb_proto.h"
#include "../jrd/cch_proto.h"
#include "firebird/Message.h"
#include "boost/test/unit_test.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <string>
#include <string_view>

using namespace Firebird;
using namespace Jrd;

namespace
{
	enum class WriteMethod { direct, putData, putSegment };

	constexpr std::array writeMethods = {
		WriteMethod::direct, WriteMethod::putData, WriteMethod::putSegment
	};

	using BlobWriter = std::unique_ptr<blb, decltype([](blb* blob) { blob->BLB_cancel(); })>;

	struct Edit
	{
		FB_SIZE_T position;
		std::string_view bytes;
	};

	auto hasStatus(ISC_STATUS code)
	{
		return [code](const Exception& ex)
		{
			FbLocalStatus status;
			ex.stuffException(&status);
			return status[1] == code;
		};
	}

	FB_MESSAGE(BlobMessage, CheckStatusWrapper,
		(FB_BLOB, payload)
	);

	class BlobFixture : public TestContextHolder
	{
	protected:
		FB_SIZE_T pageSize() const
		{
			return tdbb->getDatabase()->dbb_page_size - BLP_SIZE;
		}

		BlobWriter createBlob(bid& id, std::string_view contents, UCHAR storage = isc_bpb_storage_main)
		{
			const UCHAR bpb[] = {
				isc_bpb_version1,
				isc_bpb_type, 1, isc_bpb_type_stream,
				isc_bpb_storage, 1, storage
			};
			BlobWriter blob(blb::create2(tdbb, tdbb->getTransaction(), &id, sizeof(bpb), bpb));
			blob->BLB_put_data(tdbb, reinterpret_cast<const UCHAR*>(contents.data()), contents.size());
			return blob;
		}

		void closeWriter(BlobWriter& blob)
		{
			blob->BLB_close(tdbb);
			blob.release();
		}

		std::string readBlob(const bid& id)
		{
			AutoBlb blob(tdbb, blb::open(tdbb, tdbb->getTransaction(), &id));
			std::string bytes(blob->blb_length, '\0');
			const auto count = blob->read(tdbb, 0, bytes.data(), bytes.size());
			BOOST_REQUIRE_EQUAL(count, bytes.size());
			return bytes;
		}

		void checkBytes(const std::string& actual, const std::string& expected)
		{
			BOOST_REQUIRE_EQUAL(actual.size(), expected.size());
			const auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
			BOOST_CHECK_EQUAL(static_cast<FB_SIZE_T>(mismatch.first - actual.begin()), actual.size());
		}

		void checkEdits(std::string_view contents, USHORT level, std::initializer_list<Edit> edits)
		{
			for (const auto method : writeMethods)
			{
				BOOST_TEST_CONTEXT("Write method " << static_cast<int>(method))
				{
					bid id;
					auto blob = createBlob(id, contents);
					BOOST_REQUIRE_EQUAL(blob->getLevel(), level);

					std::string expected(contents);
					for (const auto& edit : edits)
					{
						const auto* bytes = reinterpret_cast<const UCHAR*>(edit.bytes.data());
						const auto length = edit.bytes.size();
						if (method == WriteMethod::direct)
							blob->write(tdbb, edit.position, bytes, length);
						else
						{
							blob->BLB_lseek(0, edit.position);
							if (method == WriteMethod::putData)
								blob->BLB_put_data(tdbb, bytes, length);
							else
							{
								BOOST_REQUIRE_LE(length, MAX_USHORT);
								blob->BLB_put_segment(tdbb, bytes, length);
							}
						}

						expected.replace(edit.position, length, edit.bytes);
						BOOST_REQUIRE_EQUAL(blob->blb_length, expected.size());
					}

					closeWriter(blob);
					checkBytes(readBlob(id), expected);
				}
			}
		}
	};
}

BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_AUTO_TEST_SUITE(JrdClassesSuite)
BOOST_FIXTURE_TEST_SUITE(BlobTests, BlobFixture)

BOOST_AUTO_TEST_CASE(Level0Writes)
{
	checkEdits("0123456789", 0, {{0, "abc"}, {5, "xyz"}, {8, "extended"}, {16, " at EOF"}});
}

BOOST_AUTO_TEST_CASE(Level1Writes)
{
	const auto payload = pageSize();
	const auto level0Limit = tdbb->getDatabase()->dbb_page_size - sizeof(Ods::data_page) -
		sizeof(Ods::data_page::dpg_repeat) - sizeof(Ods::blh);

	// Level 1 with all of its data still in the open writer's buffer.
	checkEdits(std::string(level0Limit + 1, 'a'), 1, {{2, "buffer only"}});
	checkEdits(std::string(payload, 'a'), 1, {{payload, "append to a full buffer"}});

	const auto tail = 2 * payload;
	const auto length = tail + 40;
	checkEdits(std::string(length, 'a'), 1,
		{{tail - 4, "cross into the buffer"}, {tail + 6, "start in the buffer"},
		 {length, "append"}, {length + 4, "overwrite and extend"}});
}

BOOST_AUTO_TEST_CASE(Level2Writes)
{
	const auto payload = pageSize();
	const FB_SIZE_T pointerBoundary = payload * (payload / sizeof(ULONG));
	const auto tail = pointerBoundary + 2 * payload;
	const std::string acrossDataPages(2 * payload + 3, 'b');

	checkEdits(std::string(tail + 32, 'a'), 2,
		{{payload + 5, acrossDataPages}, {pointerBoundary - 4, "cross pointer pages"},
		 {tail - 6, "cross into the buffer"}, {tail + 8, "start in the buffer"},
		 {tail + 32, "append"}});
}

BOOST_AUTO_TEST_CASE(MaximumSegmentWrite)
{
	bid id;
	auto blob = createBlob(id, "abc");
	const std::string replacement(MAX_USHORT, 'x');
	blob->BLB_lseek(0, blob->blb_length);
	const auto previousCount = blob->getSegmentCount();
	blob->BLB_put_segment(tdbb, replacement.data(), MAX_USHORT);
	BOOST_CHECK_EQUAL(blob->getSegmentCount(), previousCount + 1);
	BOOST_CHECK_EQUAL(blob->getMaxSegment(), MAX_USHORT);
	closeWriter(blob);
	checkBytes(readBlob(id), "abc" + replacement);
}

BOOST_AUTO_TEST_CASE(WriteBoundsAndPendingSeek)
{
	bid id;
	auto blob = createBlob(id, "abcdef");
	constexpr SINT64 widePosition = SINT64(MAX_SLONG) + 1;

	BOOST_CHECK_EXCEPTION(blob->write(tdbb, -1, "X", 1), Exception,
		hasStatus(isc_blob_write_after_the_end));
	BOOST_CHECK_EXCEPTION(blob->write(tdbb, 7, "X", 1), Exception,
		hasStatus(isc_blob_write_after_the_end));
	BOOST_CHECK_EXCEPTION(blob->write(tdbb, widePosition, "X", 1), Exception,
		hasStatus(isc_blob_write_after_the_end));

	// The legacy API clamps to the start or end before a put.
	BOOST_REQUIRE_EQUAL(blob->BLB_lseek(0, -1), 0);
	blob->BLB_put_segment(tdbb, "A", 1);
	BOOST_REQUIRE_EQUAL(blob->BLB_lseek(0, 100), 6);
	blob->BLB_put_segment(tdbb, "G", 1);

	// A direct write consumes the pending seek, even if it never appends.
	blob->BLB_lseek(0, 0);
	blob->write(tdbb, 1, "B", 1);
	blob->BLB_put_segment(tdbb, "H", 1);
	blob->BLB_lseek(0, 0);
	blob->write(tdbb, 7, "hI", 2);

	// Negative counts are a no-op and never enter the unsigned overwrite code.
	blob->BLB_lseek(0, 2);
	blob->BLB_put_data(tdbb, nullptr, -1);
	blob->BLB_put_segment(tdbb, "C", 1);
	blob->write(tdbb, blob->blb_length, nullptr, 0);
	closeWriter(blob);
	BOOST_CHECK_EQUAL(readBlob(id), "ABCdefGhI");
}

BOOST_AUTO_TEST_CASE(PositionalReads)
{
	constexpr SINT64 widePosition = SINT64(MAX_SLONG) + 1;
	for (const auto size : {FB_SIZE_T(20), 2 * pageSize() + 10})
	{
		std::string expected(size, 'a');
		expected.replace(size / 2, 4, "mark");

		bid id;
		auto writer = createBlob(id, expected);
		const auto level = writer->getLevel();
		BOOST_REQUIRE_EQUAL(level, size < pageSize() ? 0 : 1);
		closeWriter(writer);

		AutoBlb reader(tdbb, blb::open(tdbb, tdbb->getTransaction(), &id));
		BOOST_REQUIRE_EQUAL(reader->getLevel(), level);
		std::string bytes(size, '\0');
		const auto count = reader->read(tdbb, size / 2, bytes.data(), bytes.size());
		BOOST_REQUIRE_EQUAL(count, size - size / 2);
		BOOST_CHECK_EQUAL(bytes.substr(0, count), expected.substr(size / 2));
		BOOST_CHECK_EQUAL(reader->read(tdbb, size, bytes.data(), bytes.size()), 0);
		BOOST_CHECK_EQUAL(reader->read(tdbb, widePosition, bytes.data(), bytes.size()), 0);
		BOOST_REQUIRE_EQUAL(reader->read(tdbb, -1, bytes.data(), bytes.size()), size);
		BOOST_CHECK_EQUAL(bytes, expected);
	}
}

BOOST_AUTO_TEST_CASE(SegmentedBlobSupportsOnlySequentialIO)
{
	bid id;
	BlobWriter writer(blb::create(tdbb, tdbb->getTransaction(), &id));
	BOOST_REQUIRE(writer->isSegmented());
	BOOST_CHECK_EXCEPTION(writer->write(tdbb, 0, "X", 1), Exception, hasStatus(isc_bad_segstr_type));
	BOOST_CHECK_EXCEPTION(writer->BLB_lseek(0, 0), Exception, hasStatus(isc_bad_segstr_type));
	writer->BLB_put_segment(tdbb, "abc", 3);
	closeWriter(writer);

	AutoBlb reader(tdbb, blb::open(tdbb, tdbb->getTransaction(), &id));
	char bytes[3]{};
	BOOST_CHECK_EXCEPTION(reader->read(tdbb, 0, bytes, sizeof(bytes)), Exception,
		hasStatus(isc_bad_segstr_type));
	BOOST_REQUIRE_EQUAL(reader->BLB_get_segment(tdbb, bytes, sizeof(bytes)), sizeof(bytes));
	BOOST_CHECK_EQUAL(std::string_view(bytes, sizeof(bytes)), "abc");
}

BOOST_AUTO_TEST_CASE(FilteredBlobRejectsPositionalIO)
{
	const UCHAR createBpb[] = {
		isc_bpb_version1,
		isc_bpb_type, 1, isc_bpb_type_stream,
		isc_bpb_source_type, 1, isc_blob_text,
		isc_bpb_target_type, 1, isc_blob_text,
		isc_bpb_source_interp, 1, static_cast<UCHAR>(CS_UTF8),
		isc_bpb_target_interp, 1, static_cast<UCHAR>(CS_ISO8859_1)
	};
	const UCHAR readBpb[] = {
		isc_bpb_version1,
		isc_bpb_source_type, 1, isc_blob_text,
		isc_bpb_target_type, 1, isc_blob_text,
		isc_bpb_source_interp, 1, static_cast<UCHAR>(CS_ISO8859_1),
		isc_bpb_target_interp, 1, static_cast<UCHAR>(CS_UTF8)
	};

	bid id;
	BlobWriter writer(blb::create2(tdbb, tdbb->getTransaction(), &id, sizeof(createBpb), createBpb));
	const UCHAR text[] = {0xc3, 0xa9};
	BOOST_CHECK_EXCEPTION(writer->write(tdbb, 0, text, sizeof(text)), Exception,
		hasStatus(isc_seek_for_filter));
	writer->BLB_lseek(0, 0);
	BOOST_CHECK_EXCEPTION(writer->BLB_put_segment(tdbb, text, sizeof(text)), Exception,
		hasStatus(isc_seek_for_filter));
	writer->BLB_put_data(tdbb, text, sizeof(text));
	closeWriter(writer);

	const std::string encoded(1, '\xe9');
	BOOST_CHECK_EQUAL(readBlob(id), encoded);

	AutoBlb reader(tdbb, blb::open2(tdbb, tdbb->getTransaction(), &id, sizeof(readBpb), readBpb));
	UCHAR bytes[sizeof(text)]{};
	BOOST_CHECK_EXCEPTION(reader->read(tdbb, 0, bytes, sizeof(bytes)), Exception,
		hasStatus(isc_seek_for_filter));
	BOOST_REQUIRE_EQUAL(reader->BLB_get_segment(tdbb, bytes, sizeof(bytes)), sizeof(bytes));
	BOOST_CHECK(std::equal(std::begin(bytes), std::end(bytes), std::begin(text)));
}

BOOST_AUTO_TEST_CASE(MaterializedOverwriteSurvivesCommit)
{
	FbLocalStatus status;
	auto* attachment = getAttachment();
	auto* transaction = getTransaction();
	attachment->execute(&status, transaction, 0, "create table blob_writes (payload blob)", 3,
		nullptr, nullptr, nullptr, nullptr);
	status.check();
	transaction->commitRetaining(&status);
	status.check();

	const auto payload = pageSize();
	const FB_SIZE_T pointerBoundary = payload * (payload / sizeof(ULONG));

	for (const auto storage : {isc_bpb_storage_main, isc_bpb_storage_temp})
	{
		std::string expected(pointerBoundary + 2 * payload + 32, 'a');
		bid id;
		auto writer = createBlob(id, expected, storage);
		BOOST_REQUIRE_EQUAL(writer->getLevel(), 2);

		// Flush existing pages first, then dirty two data pages with existing pointers.
		CCH_flush(tdbb, FLUSH_ALL, 0);
		constexpr std::string_view replacement = "across pointer pages";
		const auto position = pointerBoundary - 4;
		writer->write(tdbb, position, replacement.data(), replacement.size());
		expected.replace(position, replacement.size(), replacement);
		closeWriter(writer);

		BlobMessage message(&status, fb_get_master_interface());
		static_assert(sizeof(message->payload) == sizeof(id));
		memcpy(&message->payload, &id, sizeof(id));
		message->payloadNull = false;
		attachment->execute(&status, transaction, 0, "insert into blob_writes values (?)", 3,
			message.getMetadata(), message.getData(), nullptr, nullptr);
		status.check();
		transaction->commitRetaining(&status);
		status.check();

		attachment->execute(&status, transaction, 0, "select payload from blob_writes", 3,
			nullptr, nullptr, message.getMetadata(), message.getData());
		status.check();
		memcpy(&id, &message->payload, sizeof(id));
		BOOST_REQUIRE(id.bid_internal.bid_relation_id != 0);
		checkBytes(readBlob(id), expected);

		attachment->execute(&status, transaction, 0, "delete from blob_writes", 3,
			nullptr, nullptr, nullptr, nullptr);
		status.check();
		transaction->commitRetaining(&status);
		status.check();
	}
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
