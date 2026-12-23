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
#include "../jrd/Relation.h"

#include <atomic>
#include <thread>
#include <vector>

using namespace Firebird;
using namespace Firebird::Jrd;

BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_AUTO_TEST_SUITE(RelationPagesDataPagesSuite)

namespace
{
	MemoryPool& testPool()
	{
#ifndef CDS_UNAVAILABLE
		cds::gc::dhp::smr::attach_thread();
#endif
		return *getDefaultMemoryPool();
	}
}

// Uninitialized (0) counter must stay 0 on incDataPages / decDataPages so that
// DPM_data_pages() computes the full count from pointer pages on demand.
BOOST_AUTO_TEST_CASE(UninitializedIgnoresIncDec)
{
	MemoryPool& pool = testPool();
	RelationPages pages(pool, DB_PAGE_SPACE);

	BOOST_TEST(pages.getDataPages() == 0U);
	pages.incDataPages();
	BOOST_TEST(pages.getDataPages() == 0U);
	pages.incDataPages(8);
	BOOST_TEST(pages.getDataPages() == 0U);
	pages.decDataPages();
	BOOST_TEST(pages.getDataPages() == 0U);
	pages.decDataPages(8);
	BOOST_TEST(pages.getDataPages() == 0U);
}

// Basic init / inc / dec / underflow / overflow / reset semantics.
BOOST_AUTO_TEST_CASE(InitIncDecResetAndBounds)
{
	MemoryPool& pool = testPool();
	RelationPages pages(pool, DB_PAGE_SPACE);

	BOOST_TEST(pages.initDataPages(0) == 0U);
	BOOST_TEST(pages.getDataPages() == 0U);

	BOOST_TEST(pages.initDataPages(100) == 100U);
	BOOST_TEST(pages.getDataPages() == 100U);

	// Subsequent initDataPages must not overwrite an already-initialized value
	BOOST_TEST(pages.initDataPages(50) == 100U);
	BOOST_TEST(pages.getDataPages() == 100U);

	pages.incDataPages(0);
	BOOST_TEST(pages.getDataPages() == 100U);

	pages.incDataPages();
	BOOST_TEST(pages.getDataPages() == 101U);

	pages.decDataPages(0);
	BOOST_TEST(pages.getDataPages() == 101U);

	pages.decDataPages(13);
	BOOST_TEST(pages.getDataPages() == 88U);

	// Underflow must reset to 0 rather than wrapping around ULONG
	pages.decDataPages(100);
	BOOST_TEST(pages.getDataPages() == 0U);

	// Once reset to 0, incDataPages must stay 0
	pages.incDataPages(5);
	BOOST_TEST(pages.getDataPages() == 0U);

	// Overflow guard must reset to 0 rather than wrapping around ULONG
	BOOST_TEST(pages.initDataPages(MAX_ULONG - 2) == MAX_ULONG - 2);
	pages.incDataPages(8);
	BOOST_TEST(pages.getDataPages() == 0U);

	// Explicit reset clears the counter
	BOOST_TEST(pages.initDataPages(42) == 42U);
	pages.reset(nullptr);
	BOOST_TEST(pages.getDataPages() == 0U);
}

// Concurrent increments on an initialized counter must never lose updates.
BOOST_AUTO_TEST_CASE(ConcurrentIncrementsConserved)
{
	MemoryPool& pool = testPool();
	RelationPages pages(pool, DB_PAGE_SPACE);
	BOOST_TEST(pages.initDataPages(1) == 1U);

	constexpr int numThreads = 6;
	constexpr int iters = 20000;
	std::vector<std::thread> threads;
	threads.reserve(numThreads);

	for (int t = 0; t < numThreads; ++t)
	{
		threads.emplace_back([&pages]() {
			for (int i = 0; i < iters; ++i)
				pages.incDataPages(1);
		});
	}

	for (auto& th : threads)
		th.join();

	BOOST_TEST(pages.getDataPages() == 1U + static_cast<ULONG>(numThreads * iters));
}

// Concurrent decrements, increments and initializations must never cause
// ULONG underflow or wraparound.
BOOST_AUTO_TEST_CASE(ConcurrentDecIncNeverUnderflow)
{
	MemoryPool& pool = testPool();
	RelationPages pages(pool, DB_PAGE_SPACE);

	constexpr unsigned numDec = 4;
	constexpr unsigned numInc = 2;
	constexpr unsigned numInit = 1;
	constexpr unsigned totalThreads = numDec + numInc + numInit;
	constexpr ULONG iters = 40000;
	constexpr ULONG maxInit = 100;
	// Each non-zero interval starts at <= maxInit via initDataPages() and can grow
	// by at most numInc * iters increments across the entire run.
	constexpr ULONG maxValid = maxInit + static_cast<ULONG>(numInc) * iters;

	std::atomic<unsigned> ready{0};
	std::atomic<bool> start{false};
	std::atomic<bool> underflow{false};

	auto waitStart = [&]() {
		ready.fetch_add(1, std::memory_order_release);
		while (!start.load(std::memory_order_acquire))
			std::this_thread::yield();
	};

	std::vector<std::thread> threads;
	threads.reserve(totalThreads);

	// 4 decrementers hammering decDataPages(8) and decDataPages(1)
	for (unsigned t = 0; t < numDec; ++t)
	{
		threads.emplace_back([&]() {
			waitStart();
			for (ULONG i = 0; i < iters; ++i)
			{
				pages.decDataPages((i & 1) ? 8 : 1);
				if (pages.getDataPages() > maxValid)
					underflow.store(true, std::memory_order_relaxed);
			}
		});
	}
	// 2 incrementers
	for (unsigned t = 0; t < numInc; ++t)
	{
		threads.emplace_back([&]() {
			waitStart();
			for (ULONG i = 0; i < iters; ++i)
			{
				pages.incDataPages(1);
				if (pages.getDataPages() > maxValid)
					underflow.store(true, std::memory_order_relaxed);
			}
		});
	}
	// 1 initializer
	threads.emplace_back([&]() {
		waitStart();
		ULONG round = 10;
		for (ULONG i = 0; i < iters; ++i)
		{
			pages.initDataPages(round);
			round = (round % maxInit) + 1;
			if (pages.getDataPages() > maxValid)
				underflow.store(true, std::memory_order_relaxed);
		}
	});

	while (ready.load(std::memory_order_acquire) < totalThreads)
		std::this_thread::yield();
	start.store(true, std::memory_order_release);

	for (auto& th : threads)
		th.join();

	BOOST_TEST(!underflow.load());
	BOOST_TEST(pages.getDataPages() <= maxValid);
}

BOOST_AUTO_TEST_SUITE_END()	// RelationPagesDataPagesSuite
BOOST_AUTO_TEST_SUITE_END()	// EngineSuite
