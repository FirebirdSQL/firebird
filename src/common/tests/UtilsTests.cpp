#include "boost/test/unit_test.hpp"

#include "firebird.h"
#include "../utils_proto.h"

#if defined(LINUX) && !defined(ANDROID)
#include <sys/resource.h>
#endif


BOOST_AUTO_TEST_SUITE(UtilsSuite)
BOOST_AUTO_TEST_SUITE(RecursionChecks)

// Constant and utils

static FB_UINT64 counter = 0;

void recursionTest(const FB_UINT64 remaining)
{
	fb_utils::checkThreadStackDepth();

	if (remaining == 0)
		return;

	++counter;

	[[maybe_unused]]
	volatile UCHAR buffer[BUFFER_TINY]; // Grow stack;
	for (auto& value : buffer)
		value = 0;

	recursionTest(remaining - 1);

	// Avoid buffer removal in optimization
	[[maybe_unused]] const UCHAR observed = buffer[remaining % sizeof(buffer)];
}

BOOST_AUTO_TEST_CASE(StackSizeTest)
{
	counter = 0;
	BOOST_CHECK_EXCEPTION(recursionTest(std::numeric_limits<ULONG>::max()), Firebird::status_exception,
	[](const Firebird::status_exception& ex)
	{
		return ex.value()[1] == isc_stack_size_limit;
	});

	BOOST_TEST_CHECK(counter > 100); // Check error is not instant
}

#if defined(LINUX) && !defined(ANDROID)
BOOST_AUTO_TEST_CASE(MainStackGrowthTest)
{
	// Exercise more than the initial stack mapping on musl
	struct rlimit lim{};
	BOOST_REQUIRE(getrlimit(RLIMIT_STACK, &lim) == 0);
	if (lim.rlim_cur < 2 * 1024 * 1024)
		return;

	counter = 0;
	BOOST_CHECK_NO_THROW(recursionTest(1024));
	BOOST_TEST_CHECK(counter == 1024);
}
#endif

BOOST_AUTO_TEST_CASE(StackValidSizeTest)
{
	counter = 0;
	BOOST_CHECK_NO_THROW(recursionTest(50));
	BOOST_TEST_CHECK(counter == 50); // Check error is not instant
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE(Abs64Tests)

// A signed overflow is not allowed in a constant expression, thus the compiler checks here
// that abs64() has no undefined behaviour for MIN_SINT64.
static_assert(fb_utils::abs64(MIN_SINT64) == static_cast<FB_UINT64>(MAX_SINT64) + 1);

BOOST_AUTO_TEST_CASE(Abs64Test)
{
	struct
	{
		SINT64 value;
		FB_UINT64 expected;
	} const tests[] =
	{
		{0, 0},
		{1, 1},
		{-1, 1},
		{MAX_SLONG, 2147483647u},
		{MIN_SLONG, 2147483648u},
		{MAX_SINT64, static_cast<FB_UINT64>(MAX_SINT64)},
		{MIN_SINT64 + 1, static_cast<FB_UINT64>(MAX_SINT64)},
		{MIN_SINT64, static_cast<FB_UINT64>(MAX_SINT64) + 1}
	};

	for (const auto& test : tests)
	{
		const volatile SINT64 value = test.value;	// calculate at run time
		BOOST_TEST(fb_utils::abs64(value) == test.expected);
	}
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
