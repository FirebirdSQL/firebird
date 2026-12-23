#include "boost/test/unit_test.hpp"

#include "firebird.h"
#include "../utils_proto.h"

#if defined(LINUX) && !defined(ANDROID)
#include <sys/resource.h>
#endif

using namespace Firebird;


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
	BOOST_CHECK_EXCEPTION(recursionTest(std::numeric_limits<ULONG>::max()), status_exception,
	[](const status_exception& ex)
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
BOOST_AUTO_TEST_SUITE_END()
