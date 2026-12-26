#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../../jrd/blb.h"

#include "TestContext.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>


BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_AUTO_TEST_SUITE(JrdClassesSuite)


BOOST_AUTO_TEST_SUITE(BlobTests)


static constexpr UCHAR STREAM_BLOB_BPB[] = {
	isc_bpb_version1,
	isc_bpb_type, 1, isc_bpb_type_stream,
};

std::string getDefaultString(std::string_view header = "", int pageNumber = 0, std::optional<char> dum = std::nullopt)
{
	std::string output;
	output += header;

	// Bigger page size - level 1
	// Bigger 2 pages - level 2
	auto tdbb = JRD_get_thread_data();
	auto size = tdbb->getDatabase()->dbb_page_size;

	for (int i = 0 ; i < pageNumber; i++)
	{
		std::string dummy;
		dummy.resize(size, dum.value_or('0' + i));
		output += dummy;
	}

	return output;
}

Jrd::blb* makeBlob(Jrd::bid& id, std::string_view testData = "")
{
	auto tdbb = JRD_get_thread_data();

	Jrd::blb* blob = Jrd::blb::create2(tdbb, tdbb->getTransaction(), &id, sizeof(STREAM_BLOB_BPB), STREAM_BLOB_BPB);
	BOOST_REQUIRE(blob != nullptr);

	blob->BLB_put_data(tdbb, (const UCHAR*)testData.data(), testData.length());

	return blob;
}


std::string readBlob(Jrd::bid id)
{
	auto tdbb = JRD_get_thread_data();

	auto blob = Jrd::blb::open(tdbb, tdbb->getTransaction(), &id);

	std::string buffer;
	buffer.resize(blob->blb_length, '\0');
	const ULONG readLength = blob->BLB_get_data(tdbb, reinterpret_cast<UCHAR*>(buffer.data()), buffer.size(), true);
	BOOST_REQUIRE_EQUAL(readLength, buffer.size());

	return buffer;
}

BOOST_AUTO_TEST_SUITE(BlobModificationTests)

enum class ModifyFunction
{
	WRITE,
	PUT_DATA,
	PUT_SEGMENT,
};

void replaceInBlob(Jrd::thread_db* tdbb, Jrd::blb*& blob, const ULONG pos, const std::string_view replacement,
	const ModifyFunction modifyFunction)
{
	switch (modifyFunction)
	{
		case ModifyFunction::WRITE:
			blob->write(tdbb, pos, replacement.data(), replacement.length());
			break;
		case ModifyFunction::PUT_SEGMENT:
			BOOST_REQUIRE_LE(replacement.length(), MAX_USHORT);
			blob->BLB_lseek(0, pos);
			blob->BLB_put_segment(tdbb, (const UCHAR*)replacement.data(), replacement.length());
			break;
		case ModifyFunction::PUT_DATA:
			blob->BLB_lseek(0, pos);
			blob->BLB_put_data(tdbb, (const UCHAR*)replacement.data(), replacement.length());
			break;
	}

	blob->BLB_close(tdbb);
	blob = nullptr;
}

std::string replaceInContent(std::string sourceData, const ULONG posToInplace, const std::string_view contentToInplace)
{
	const auto position = std::min<std::size_t>(posToInplace, sourceData.size());
	sourceData.replace(position, contentToInplace.size(), contentToInplace);
	return sourceData;
}

static constexpr std::array functions = {ModifyFunction::PUT_DATA, ModifyFunction::PUT_SEGMENT, ModifyFunction::WRITE};

static const char* getFunctionName(ModifyFunction func)
{
	switch (func)
	{
		case ModifyFunction::WRITE:
			return "WRITE";
		case ModifyFunction::PUT_SEGMENT:
			return "PUT_SEGMENT";
		case ModifyFunction::PUT_DATA:
			return "PUT_DATA";
	}

	return "UNKNOWN";
}

BOOST_FIXTURE_TEST_CASE(Level0WriteTest, TestContextHolder)
{
	Jrd::bid id;

	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			const std::string testData = "Hello World, BLB_get_data, level=0";

			// Full rewrite
			auto blob = makeBlob(id, testData);
			std::string buffer;
			buffer.resize(blob->blb_length, '*');
			replaceInBlob(tdbb, blob, 0, buffer, type);
			BOOST_TEST(readBlob(id) == buffer);

			// Middle write
			blob = makeBlob(id, testData);
			replaceInBlob(tdbb, blob, 12, " __write_,", type);
			BOOST_TEST(readBlob(id) == replaceInContent(testData, 12, " __write_,"));

			// Ending is out of range - add to end
			blob = makeBlob(id, testData);
			replaceInBlob(tdbb, blob, 27, testData, type);
			BOOST_TEST(readBlob(id) == replaceInContent(testData, 27, testData));
		}
	}
}

BOOST_FIXTURE_TEST_CASE(WriteBounds, TestContextHolder)
{
	// Absolute positions shared by write() and BLB_lseek(0, ...) + put
	struct WriteCase
	{
		std::string_view initial;
		ULONG position;
		std::string_view replacement;
		std::string_view expected;
	};

	constexpr WriteCase cases[] = {
		{"", 0, "XY", "XY"},
		{"", 10, "XY", "XY"},
		{"abcdef", 0, "XY", "XYcdef"},
		{"abcdef", 2, "XY", "abXYef"},
		{"abcdef", 4, "XY", "abcdXY"},
		{"abcdef", 4, "XYZ", "abcdXYZ"},
		{"abcdef", 6, "XY", "abcdefXY"},
		{"abcdef", 7, "XY", "abcdefXY"},
		{"abcdef", MAX_SLONG, "XY", "abcdefXY"},
		{"abcdef", 7, "", "abcdef"}
	};

	for (const auto& test : cases)
	{
		for (const auto type : functions)
		{
			BOOST_TEST_CONTEXT("Initial size " << test.initial.size() << ", position " << test.position
				<< ", replacement size " << test.replacement.size() << ", method " << getFunctionName(type))
			{
				Jrd::bid id;
				auto blob = makeBlob(id, test.initial);
				replaceInBlob(tdbb, blob, test.position, test.replacement, type);
				BOOST_TEST(readBlob(id) == test.expected);
			}
		}
	}

	// write() also accepts positions wider than BLB_lseek's signed 32-bit offset
	// Truncating this offset to 32 bits would overwrite byte 2
	Jrd::bid id;
	auto blob = makeBlob(id, "abcdef");
	blob->write(tdbb, (FB_UINT64(1) << 32) + 2, "XY", 2);
	blob->BLB_close(tdbb);
	BOOST_TEST(readBlob(id) == "abcdefXY");
}

BOOST_FIXTURE_TEST_CASE(WriteConsumesPendingSeek, TestContextHolder)
{
	Jrd::bid id;
	auto blob = makeBlob(id, "abcdef");
	blob->BLB_lseek(0, 0);
	blob->write(tdbb, 2, "XY", 2);
	blob->BLB_put_segment(tdbb, "!", 1);
	blob->BLB_close(tdbb);
	BOOST_TEST(readBlob(id) == "abXYef!");
}

BOOST_FIXTURE_TEST_CASE(FailedReadPreservesWritePosition, TestContextHolder)
{
	for (const auto length : {0u, 1u})
	{
		for (const bool pendingSeek : {false, true})
		{
			BOOST_TEST_CONTEXT("Read length " << length << ", pending seek " << pendingSeek)
			{
				Jrd::bid id;
				auto blob = makeBlob(id, "abcdef");
				if (pendingSeek)
					blob->BLB_lseek(0, 4);

				// Isolate the expected error from the subsequent write
				{
					Jrd::ThreadStatusGuard guard(tdbb);
					char byte;
					BOOST_CHECK_EXCEPTION(blob->read(tdbb, 2, &byte, length), Firebird::status_exception,
						[](const Firebird::status_exception& ex) { return ex.value()[1] == isc_cannot_read_new_blob; });
				}

				blob->BLB_put_segment(tdbb, "!", 1);
				blob->BLB_close(tdbb);
				BOOST_TEST(readBlob(id) == (pendingSeek ? "abcd!f" : "abcdef!"));
			}
		}
	}
}

BOOST_FIXTURE_TEST_CASE(RelativeSeekAfterWrite, TestContextHolder)
{
	for (const auto type : {ModifyFunction::PUT_SEGMENT, ModifyFunction::WRITE})
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			Jrd::bid id;
			auto blob = makeBlob(id, "abcdef");
			if (type == ModifyFunction::WRITE)
				blob->write(tdbb, 2, "XY", 2);
			else
			{
				blob->BLB_lseek(0, 2);
				blob->BLB_put_segment(tdbb, "XY", 2);
			}

			// A relative seek uses the start of the positioned write as its base
			BOOST_CHECK_EQUAL(blob->BLB_lseek(1, 1), 3);
			blob->BLB_put_segment(tdbb, "!", 1);
			blob->BLB_close(tdbb);
			BOOST_TEST(readBlob(id) == "abX!ef");
		}
	}
}

// Run long test manual: gen/Debug/firebird/tests/libEngine14_test --run_test=EngineSuite/JrdClassesSuite/BlobTests/BlobModificationTests
BOOST_FIXTURE_TEST_CASE(Level1WriteTest, TestContextHolder, * boost::unit_test::disabled())
{
	Jrd::bid id;
	Jrd::blb* blob = nullptr;

	std::string result;
	std::string expected;

	const std::string_view testData = "Hello World, BLB_get_data, level=1 | ";
	std::string defaultData = getDefaultString(testData, 1);
	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			// A seek beyond the end of a paged blob must append without padding
			auto blob = makeBlob(id, defaultData);
			const auto pastEnd = static_cast<ULONG>(defaultData.size() + 10);
			replaceInBlob(tdbb, blob, pastEnd, "new data", type);
			BOOST_TEST(readBlob(id) == replaceInContent(defaultData, pastEnd, "new data"));

			blob = makeBlob(id, defaultData);
			replaceInBlob(tdbb, blob, 0, "new data", type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, 0, "new data");
			BOOST_TEST(result == expected);
		}
	}

	std::string replacement;
	replacement.resize(200, '*');

	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			// Middle to end write
			blob = makeBlob(id, defaultData);
			replaceInBlob(tdbb, blob, blob->blb_length - 200, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, defaultData.length() - 200, replacement);
			BOOST_TEST(result.length() == expected.length());
			BOOST_REQUIRE(result.substr(0, 400) == expected.substr(0, 400));
			BOOST_REQUIRE(result.substr(result.length() - 300) == expected.substr(expected.length() - 300));
			BOOST_TEST(result == expected);
		}
	}

	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			// Middle
			replacement.resize(200, '*');
			blob = makeBlob(id, defaultData);
			replaceInBlob(tdbb, blob, blob->blb_length - 4000, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, defaultData.length() - 4000, replacement);
			BOOST_REQUIRE(result.length() == expected.length());
			BOOST_REQUIRE(result.substr(result.length() - 4000, 300) == expected.substr(expected.length() - 4000, 300));
			BOOST_TEST(result == expected);
		}
	}

	replacement.clear();
	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			// Ending is out of range - add to end
			blob = makeBlob(id, defaultData);
			replacement.resize(blob->blb_length, '@');

			const auto insertPos = blob->blb_length - 1000;
			replaceInBlob(tdbb, blob, insertPos, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, insertPos, replacement);
			BOOST_REQUIRE(result.length() == expected.length());
			BOOST_REQUIRE(result.substr(0, 400) == expected.substr(0, 400));
			BOOST_REQUIRE(result.substr(result.length() - 300) == expected.substr(expected.length() - 300));
			BOOST_TEST(result == expected);
		}
	}

	defaultData = getDefaultString(testData, 8);
	replacement = getDefaultString(testData, 3, '*');
	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			// Big
			blob = makeBlob(id, defaultData);

			const auto insertPos = blob->blb_length / 2;
			replaceInBlob(tdbb, blob, insertPos, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, insertPos, replacement);
			BOOST_REQUIRE(result.length() == expected.length());

			std::string_view resultView(result);
			std::string_view expectedView(expected);
			for (FB_SIZE_T i = 0; i < expected.length(); i += 1000)
			{
				auto left = std::min<int>(1000, expected.length() - i);
				BOOST_TEST(resultView.substr(i, left) == expectedView.substr(i, left));
			}
		}
	}
}

// Run log test manual: gen/Debug/firebird/tests/libEngine14_test --run_test=EngineSuite/JrdClassesSuite/BlobTests/BlobModificationTests
BOOST_FIXTURE_TEST_CASE(Level2WriteTest, TestContextHolder, * boost::unit_test::disabled())
{
	// Takes some time

	Jrd::bid id;
	Jrd::blb* blob = nullptr;

	std::string result;
	std::string expected;

	const std::string_view testData = "Hello World, BLB_get_data, level=2 | ";
	const auto defaultData = getDefaultString(testData, 5050);
	std::string replacement(MAX_USHORT, '*');

	for (const auto type : functions)
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			blob = makeBlob(id, defaultData);

			// Exercise a full-sized segment that overwrites the tail and extends the blob
			BOOST_REQUIRE_EQUAL(blob->getLevel(), 2);
			const auto insertPos = static_cast<ULONG>(defaultData.size() - 3);
			replaceInBlob(tdbb, blob, insertPos, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, insertPos, replacement);
			BOOST_REQUIRE(result.length() == expected.length());

			std::string_view resultView(result);
			std::string_view expectedView(expected);
			for (FB_SIZE_T i = 0; i < expected.length(); i += 1000)
			{
				auto left = std::min<int>(1000, expected.length() - i);
				BOOST_TEST_INFO("Chunk position is " + std::to_string(i));
				BOOST_TEST(resultView.substr(i, left) == expectedView.substr(i, left));
			}
		}
	}

	replacement = getDefaultString(testData, 150, '*');
	for (const auto type :  {ModifyFunction::PUT_DATA, ModifyFunction::WRITE})
	{
		BOOST_TEST_CONTEXT("Modify function " << getFunctionName(type))
		{
			blob = makeBlob(id, defaultData);

			const auto insertPos = 1998;
			replaceInBlob(tdbb, blob, insertPos, replacement, type);

			result = readBlob(id);
			expected = replaceInContent(defaultData, insertPos, replacement);
			BOOST_REQUIRE(result.length() == expected.length());

			std::string_view resultView(result);
			std::string_view expectedView(expected);
			for (FB_SIZE_T i = 0; i < expected.length(); i += 1000)
			{
				auto left = std::min<int>(1000, expected.length() - i);
				BOOST_TEST_INFO("Chunk position is " + std::to_string(i));
				BOOST_TEST(resultView.substr(i, left) == expectedView.substr(i, left));
			}
		}
	}
}

BOOST_FIXTURE_TEST_CASE(Level0ReadTest, TestContextHolder)
{
	Jrd::bid id;

	const std::string_view testData = "Hello World, read, level=0";
	auto blob = makeBlob(id, testData);
	blob->BLB_close(tdbb);
	blob = Jrd::blb::open(tdbb, tdbb->getTransaction(), &id);

	std::string buffer;
	buffer.resize(blob->blb_length, '\0');
	blob->read(tdbb, 0, buffer.data(), buffer.length());
	BOOST_TEST(buffer == testData);

	auto read = blob->read(tdbb, 5, buffer.data(), buffer.length());
	BOOST_TEST(read == buffer.length() - 5);

	BOOST_TEST(buffer.substr(0,  read) == testData.substr(5));

	blob->BLB_close(tdbb);
}

BOOST_FIXTURE_TEST_CASE(Level1ReadTest, TestContextHolder)
{
	Jrd::bid id;

	std::string result;
	std::string expected;

	const std::string_view testData = "Hello World, read, level=1 | ";
	std::string defaultData = getDefaultString(testData, 8);

	auto blob = makeBlob(id, defaultData);
	blob->BLB_close(tdbb);
	blob = Jrd::blb::open(tdbb, tdbb->getTransaction(), &id);

	std::string buffer;
	buffer.resize(blob->blb_length, '\0');
	auto read = blob->read(tdbb, blob->blb_length / 2, buffer.data(), buffer.length());
	BOOST_TEST(buffer.substr(0, read) == defaultData.substr(blob->blb_length / 2, read));

	read = blob->read(tdbb, 0, buffer.data(), buffer.length());
	BOOST_TEST(read == buffer.length());
	BOOST_TEST(buffer == defaultData);

	blob->BLB_close(tdbb);
}

BOOST_AUTO_TEST_SUITE_END()	// BlobModificationTests

BOOST_AUTO_TEST_SUITE_END()	// BlobTests

BOOST_AUTO_TEST_SUITE_END()	// JrdClassesSuite
BOOST_AUTO_TEST_SUITE_END()	// EngineSuite
