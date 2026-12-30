/*
 *	PROGRAM:		Firebird Common Tests
 *	MODULE:			ThreadCleanupCallbackTest.cpp
 *	DESCRIPTION:	Unit tests for Firebird::ThreadCleanupCallback.
 */

#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../common/classes/ThreadCleanupCallback.h"
#include "../common/classes/alloc.h"

#include <atomic>
#include <thread>
#include <vector>

using namespace Firebird;

BOOST_AUTO_TEST_SUITE(ThreadCleanupCallbackTests)

BOOST_AUTO_TEST_CASE(FiresOncePerArmedThread)
{
	std::atomic<int> count{0};
	auto callback = [](void* arg) {
		static_cast<std::atomic<int>*>(arg)->fetch_add(1, std::memory_order_relaxed);
	};

	ThreadCleanupCallback cleanup(*getDefaultMemoryPool(), callback, &count);

	constexpr int THREAD_COUNT = 16;
	std::vector<std::thread> threads;
	threads.reserve(THREAD_COUNT);

	for (int i = 0; i < THREAD_COUNT; ++i)
	{
		threads.emplace_back([&cleanup]() {
			// Repeated enable() calls on the same thread must be idempotent.
			cleanup.enable();
			cleanup.enable();
			cleanup.enable();
		});
	}

	for (auto& t : threads)
		t.join();

	BOOST_CHECK_EQUAL(count.load(), THREAD_COUNT);
}

BOOST_AUTO_TEST_CASE(DisableAndReenable)
{
	std::atomic<int> count{0};
	auto callback = [](void* arg) {
		static_cast<std::atomic<int>*>(arg)->fetch_add(1, std::memory_order_relaxed);
	};

	ThreadCleanupCallback cleanup(*getDefaultMemoryPool(), callback, &count);

	// Thread that enables then disables must not fire callback.
	std::thread disabledThread([&cleanup]() {
		cleanup.enable();
		cleanup.disable();
	});
	disabledThread.join();
	BOOST_CHECK_EQUAL(count.load(), 0);

	// Thread that never enables must not fire callback.
	std::thread unarmedThread([]() {});
	unarmedThread.join();
	BOOST_CHECK_EQUAL(count.load(), 0);

	// Thread that enables, disables, then re-enables must fire callback once.
	std::thread reenabledThread([&cleanup]() {
		cleanup.enable();
		cleanup.disable();
		cleanup.enable();
	});
	reenabledThread.join();
	BOOST_CHECK_EQUAL(count.load(), 1);
}

BOOST_AUTO_TEST_SUITE_END()
