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
 *  The Original Code was created by the Firebird Project contributors
 *  for the Firebird Open Source RDBMS project.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../jrd/jrd.h"
#include "../jrd/btr.h"

#include <atomic>
#include <thread>

using namespace Jrd;

BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_AUTO_TEST_SUITE(IndexCreationSuite)

BOOST_AUTO_TEST_CASE(RecordZeroIsADuplicate)
{
	IndexCreation creation(IdxCreate::AtOnce, nullptr, nullptr, {}, nullptr);
	BOOST_TEST(!creation.hasDuplicate());
	BOOST_TEST(creation.getDuplicateRecord() == BOF_NUMBER);

	creation.reportDuplicate(0);
	creation.reportDuplicate(17);
	BOOST_TEST(creation.hasDuplicate());
	BOOST_TEST(creation.getDuplicateRecord() == 0);
}

BOOST_AUTO_TEST_CASE(WorkersAgreeOnFirstDuplicate)
{
	IndexCreation creation(IdxCreate::AtOnce, nullptr, nullptr, {}, nullptr);
	constexpr unsigned workerCount = 4;
	constexpr SINT64 base = SINT64(1) << 34;
	std::atomic<unsigned> ready{0};
	std::thread workers[workerCount];
	SINT64 observed[workerCount];

	for (unsigned i = 0; i < workerCount; ++i)
	{
		workers[i] = std::thread([&, i]
		{
			++ready;
			while (ready.load() != workerCount)
				std::this_thread::yield();

			creation.reportDuplicate(base + i);
			observed[i] = creation.getDuplicateRecord();
		});
	}

	for (auto& worker : workers)
		worker.join();

	const auto first = creation.getDuplicateRecord();
	BOOST_TEST(first >= base);
	BOOST_TEST(first < base + workerCount);
	for (const auto recordNumber : observed)
		BOOST_TEST(recordNumber == first);
}

BOOST_AUTO_TEST_SUITE_END()	// IndexCreationSuite
BOOST_AUTO_TEST_SUITE_END()	// EngineSuite
