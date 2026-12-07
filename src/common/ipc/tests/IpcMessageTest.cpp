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
 *  The Original Code was created by Adriano dos Santos Fernandes
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2025 Adriano dos Santos Fernandes <adrianosf@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../common/classes/auto.h"
#include "../common/classes/fb_string.h"
#include "../common/ipc/IpcMessage.h"
#include "../common/isc_proto.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <cstdlib>

#ifndef WIN_NT
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace Firebird;
using namespace std::chrono_literals;


static std::string getTempPath()
{
	static std::atomic<int> counter{0};

	const auto now = std::chrono::system_clock::now();
	const auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();

	return "message_test_" +
		std::to_string(nowNs) + "_" +
		std::to_string(counter.fetch_add(1));
}


BOOST_AUTO_TEST_SUITE(CommonSuite)
BOOST_AUTO_TEST_SUITE(IpcMessageSuite)


BOOST_AUTO_TEST_CASE(ProducerConsumerMessageTest)
{
	struct Small
	{
		unsigned n;
	};

	struct Big
	{
		Big(unsigned aN)
			: n(aN)
		{
			memset(s, n % 256, sizeof(s));
		}

		Big()
		{}

		unsigned n;
		char s[32000]{};
	};

	struct Stop {};

	using TestMessage = std::variant<Small, Big, Stop>;

	constexpr unsigned MESSAGE_COUNT = 8'000;
	constexpr unsigned THREAD_COUNT = 2;

	constexpr auto ENV_NAME = "FB_PRODUCER_CONSUMER_MESSAGE_TEST_NAME";
	constexpr auto ENV_RECEIVER = "FB_PRODUCER_CONSUMER_MESSAGE_TEST_RECEIVER";
	constexpr auto ENV_PRODUCER_PROCESSES = "FB_PRODUCER_CONSUMER_MESSAGE_TEST_PRODUCER_PROCESSES";

	const char* const envName = std::getenv(ENV_NAME);
	const char* const envReceiver = std::getenv(ENV_RECEIVER);
	const auto envProducerProcesses = std::getenv(ENV_PRODUCER_PROCESSES);

	const bool multiProcess = envName != nullptr;
	const bool multiProcessIsReceiver = multiProcess && envReceiver != nullptr;
	const unsigned processCount = multiProcess ? (unsigned) std::stoi(envProducerProcesses) : 1u;
	const auto testPath = envName ? std::string(envName) : getTempPath();

	std::optional<IpcMessageReceiver<TestMessage>> receiver;

	if (multiProcessIsReceiver || !multiProcess)
	{
		receiver.emplace(IpcMessageParameters{
			.physicalName = testPath,
			.logicalName = "IpcMessageTest",
			.type = 1,
			.version = 1
		});
	}

	std::vector<std::unique_ptr<IpcMessageSender<TestMessage>>> senders;

	for (unsigned i = 0u; i < (multiProcessIsReceiver ? 0u : THREAD_COUNT); ++i)
	{
		senders.emplace_back(std::make_unique<IpcMessageSender<TestMessage>>(IpcMessageParameters{
			.physicalName = testPath,
			.logicalName = "IpcMessageTest",
			.type = 1,
			.version = 1
		}));
	}

	std::vector<unsigned> writeNum(THREAD_COUNT, 0);
	unsigned readCount = 0;
	unsigned stopReads = 0;
	unsigned smallReads = 0;
	unsigned bigReads = 0;
	std::atomic_uint problems = 0;
	std::vector<std::thread> threads;

	if (!multiProcess || !multiProcessIsReceiver)
	{
		const auto senderFunc = [&](unsigned i) {
			for (writeNum[i] = MESSAGE_COUNT * i; writeNum[i] - MESSAGE_COUNT * i < MESSAGE_COUNT; ++writeNum[i])
			{
				if (writeNum[i] % 2u == 0)
				{
					if (!senders[i]->send(Small{ writeNum[i] }))
						++problems;
				}
				else
				{
					if (!senders[i]->send(Big{ writeNum[i] }))
						++problems;
				}
			}

			if (!senders[i]->send(Stop{}))
				++problems;
		};

		for (unsigned i = 0u; i < THREAD_COUNT; ++i)
			threads.emplace_back(senderFunc, i);
	}

	if (!multiProcess || multiProcessIsReceiver)
	{
		threads.emplace_back([&]() {
			for (readCount = 0u; readCount < (MESSAGE_COUNT + 1u) * processCount * THREAD_COUNT;)
			{
				const auto message = receiver->receive();

				if (!message.has_value())
					continue;

				if (std::holds_alternative<Stop>(message.value()))
					++stopReads;
				else if (std::holds_alternative<Small>(message.value()))
					++smallReads;
				else
				{
					if (std::holds_alternative<Big>(message.value()))
					{
						const auto& big = std::get<Big>(message.value());

						char s[sizeof(big.s)];
						memset(s, big.n % 256, sizeof(s));
						if (memcmp(s, big.s, sizeof(s)) != 0)
							++problems;

						++bigReads;
					}
					else
						++problems;
				}

				++readCount;
			}
		});
	}

	for (auto& thread : threads)
		thread.join();

	BOOST_CHECK_EQUAL(problems, 0u);

	if (!multiProcess || !multiProcessIsReceiver)
	{
		for (unsigned i = 0u; i < THREAD_COUNT; ++i)
			BOOST_CHECK_EQUAL(writeNum[i], MESSAGE_COUNT * (i + 1u));
	}

	if (!multiProcess || multiProcessIsReceiver)
	{
		BOOST_CHECK_EQUAL(readCount, (MESSAGE_COUNT + 1u) * processCount * THREAD_COUNT);
		BOOST_CHECK_EQUAL(stopReads, processCount * THREAD_COUNT);
		BOOST_CHECK_EQUAL(smallReads, processCount * MESSAGE_COUNT * THREAD_COUNT / 2u);
		BOOST_CHECK_EQUAL(bigReads, processCount * MESSAGE_COUNT * THREAD_COUNT / 2u);
	}
}


BOOST_AUTO_TEST_CASE(ServerDisconnectMessageTest)
{
	struct Message
	{
		unsigned n;
	};

	using TestMessage = std::variant<Message>;

	const auto testPath = getTempPath();

	IpcMessageReceiver<TestMessage> server({
		.physicalName = testPath,
		.logicalName = "IpcMessageTest",
		.type = 1,
		.version = 1
	});
	IpcMessageSender<TestMessage> client({
		.physicalName = testPath,
		.logicalName = "IpcMessageTest",
		.type = 1,
		.version = 1
	});

	unsigned produced = 0;
	unsigned consumed = 0;

	std::thread producerThread([&]() {
		try
		{
			while (!client.isDisconnected())
			{
				if (client.send(Message{0}))
					++produced;
			}
		}
		catch (...)
		{
		}
	});

	std::thread consumerThread([&]() {
		try
		{
			while (!server.isDisconnected())
			{
				const auto message = server.receive();

				if (message.has_value())
					++consumed;
			}
		}
		catch (...)
		{
		}
	});

	std::this_thread::sleep_for(1s);
	server.disconnect();

	producerThread.join();
	consumerThread.join();

	BOOST_CHECK_GT(produced, 0u);
	BOOST_CHECK_GT(consumed, 0u);
	BOOST_CHECK(produced == consumed || produced - 1u == consumed);
}


BOOST_AUTO_TEST_CASE(SendToGoneReceiverTest)
{
	// A reply to a chat client that has already gone opens a new, empty file: its signals were
	// never built and nobody is alive. The sender must give up at once and leave no file behind.

	struct Small
	{
		unsigned n;
	};

	using Message = std::variant<Small>;

	const auto testPath = getTempPath();

	const IpcMessageParameters parameters{
		.physicalName = testPath,
		.logicalName = "SendToGoneReceiverTest",
		.type = 1,
		.version = 1
	};

	{	// scope
		IpcMessageReceiver<Message> receiver(parameters);
	}

	bool sent = true;
	const auto start = std::chrono::steady_clock::now();

	BOOST_CHECK_NO_THROW(sent = IpcMessageSender<Message>::sendTo(parameters, Small{ .n = 1 }));

	const auto elapsed = std::chrono::steady_clock::now() - start;

	BOOST_CHECK(!sent);
	BOOST_CHECK(elapsed < IPC_MESSAGE_TIMEOUT);

#ifndef WIN_NT
	TEXT fileName[MAXPATHLEN];
	iscPrefixLock(fileName, testPath.c_str(), false);
	BOOST_CHECK(access(fileName, F_OK) != 0);
#endif
}


BOOST_AUTO_TEST_CASE(ReceiverDestroyWhileSenderHoldsLockTest)
{
	// A sender holds the shared memory mutex for its whole send(). If it never lets go - its process
	// died inside send(), and macOS has no robust mutexes - the receiver's destructor must not wait forever.

	struct Small
	{
		unsigned n;
	};

	using Message = std::variant<Small>;

	const auto testPath = getTempPath();

	const IpcMessageParameters parameters{
		.physicalName = testPath,
		.logicalName = "ReceiverDestroyWhileSenderHoldsLockTest",
		.type = 1,
		.version = 1
	};

	auto receiver = std::make_unique<IpcMessageReceiver<Message>>(parameters);

	std::atomic<bool> senderIdle = false;
	std::atomic<bool> releaseSender = false;
	bool sent = true;

	std::atomic<bool> senderFailed = false;

	std::thread senderThread([&]() {
		try
		{
			IpcMessageSender<Message> sender(parameters);

			// Nobody receives, so send() waits for an acknowledgement while holding the mutex,
			// and calls idleFunc on every timeout. Stand in for a dead process for up to 5 seconds.
			sent = sender.send(Small{ .n = 1 }, [&] {
				senderIdle = true;

				for (int i = 0; i < 50 && !releaseSender; ++i)
					std::this_thread::sleep_for(100ms);
			});
		}
		catch (...)
		{
			senderFailed = true;	// cannot use boost.test in another thread
		}
	});

	for (int i = 0; i < 500 && !senderIdle && !senderFailed; ++i)
		std::this_thread::sleep_for(10ms);

	if (!senderIdle)
	{
		releaseSender = true;
		senderThread.join();
		BOOST_FAIL("the sender never waited for an acknowledgement");
	}

	const auto start = std::chrono::steady_clock::now();
	receiver.reset();
	const auto elapsed = std::chrono::steady_clock::now() - start;

	releaseSender = true;
	senderThread.join();

	BOOST_CHECK(elapsed < 3s);
	BOOST_CHECK(!senderFailed);
	BOOST_CHECK(!sent);
}


#ifndef WIN_NT
BOOST_AUTO_TEST_CASE(SendToDeadReceiverFileTest)
{
	// A receiver whose process died leaves its file behind with alive still set. The next
	// sender gets the file afresh and must see that nobody is alive, not wait for an
	// acknowledgement forever.

	struct Small
	{
		unsigned n;
	};

	using Message = std::variant<Small>;

	const auto testPath = getTempPath();

	const IpcMessageParameters parameters{
		.physicalName = testPath,
		.logicalName = "SendToDeadReceiverFileTest",
		.type = 1,
		.version = 1
	};

	const pid_t child = fork();

	if (child == 0)
	{
		// Die with the receiver still in place: no destructors, no cleanup.
		new IpcMessageReceiver<Message>(parameters);
		_exit(0);
	}

	BOOST_REQUIRE(child > 0);
	int status = 0;
	BOOST_REQUIRE_EQUAL(waitpid(child, &status, 0), child);

	unsigned idleCalls = 0;
	bool sent = true;

	// Give up after a few timeouts instead of hanging the run.
	BOOST_CHECK_NO_THROW(sent = IpcMessageSender<Message>::sendTo(parameters, Small{ .n = 1 }, [&] {
		if (++idleCalls >= 3)
			throw std::runtime_error("still waiting for a dead receiver");
	}));

	BOOST_CHECK(!sent);

	TEXT fileName[MAXPATHLEN];
	iscPrefixLock(fileName, testPath.c_str(), false);
	BOOST_CHECK(access(fileName, F_OK) != 0);
}
#endif


#ifdef IPC_MESSAGE_USE_SHARED_SIGNAL
BOOST_AUTO_TEST_CASE(SharedSignalWaitTimeoutTest)
{
	// An unsignalled wait must last its timeout, or every wait loop in IpcMessage spins.
	IpcSharedSignal signal;

	const auto start = std::chrono::steady_clock::now();
	const bool signalled = signal.wait(200ms);
	const auto elapsed = std::chrono::steady_clock::now() - start;

	BOOST_CHECK(!signalled);
	BOOST_CHECK(elapsed >= 150ms);

	signal.signal();
	BOOST_CHECK(signal.wait(200ms));
}
#endif


BOOST_AUTO_TEST_SUITE_END()	// IpcMessageSuite
BOOST_AUTO_TEST_SUITE_END()	// CommonSuite
