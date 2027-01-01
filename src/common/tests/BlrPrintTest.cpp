#include "firebird.h"
#include "firebird/ibase.h"
#include "boost/test/unit_test.hpp"
#include <string>


BOOST_AUTO_TEST_SUITE(CommonSuite)
BOOST_AUTO_TEST_SUITE(BlrPrintSuite)


BOOST_AUTO_TEST_CASE(RecursiveUnion)
{
	// The second context number is zero, but there are two branches.
	const UCHAR blr[] = {
		blr_version5, blr_recurse, 1, 0, 2,
		blr_rse, 0, blr_end, blr_map, 0, 0,
		blr_rse, 0, blr_end, blr_map, 0, 0, blr_eoc
	};

	const auto print = [](void* arg, SSHORT offset, const char* line)
	{
		auto& output = *static_cast<std::string*>(arg);
		output += std::to_string(offset) + " " + line + "\n";
	};

	std::string output;
	BOOST_REQUIRE_EQUAL(fb_print_blr(blr, sizeof(blr), print, &output, 0), 0);
	BOOST_CHECK_EQUAL(output,
		"0 blr_version5,\n"
		"1 blr_recurse, 1, 0, 2, \n"
		"5    blr_rse, 0, \n"
		"7       blr_end, \n"
		"8    blr_map, 0,0, \n"
		"11    blr_rse, 0, \n"
		"13       blr_end, \n"
		"14    blr_map, 0,0, \n"
		"17 blr_eoc\n");
}


BOOST_AUTO_TEST_SUITE_END()	// BlrPrintSuite
BOOST_AUTO_TEST_SUITE_END()	// CommonSuite
