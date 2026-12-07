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
#include "../common/ipc/IpcChat.h"
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>

using namespace Firebird;
using namespace std::chrono_literals;


static std::string getTempPath()
{
	static std::atomic<int> counter{0};

	const auto now = std::chrono::system_clock::now();
	const auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();

	return "chat_test_" +
		std::to_string(nowNs) + "_" +
		std::to_string(counter.fetch_add(1));
}


BOOST_AUTO_TEST_SUITE(CommonSuite)
BOOST_AUTO_TEST_SUITE(IpcChatSuite)


BOOST_AUTO_TEST_CASE(IpcChatTest)
{
	struct Request
	{
		IpcChatClientAddress clientAddress;
		unsigned n;
	};

	struct Response
	{
		unsigned n;
	};

	using RequestMessage = std::variant<Request>;
	using ResponseMessage = std::variant<Response>;

	const auto testPath = getTempPath();

	const IpcMessageParameters parameters{
		.physicalName = testPath,
		.logicalName = "IpcChatClientTest",
		.type = 1,
		.version = 1
	};

	IpcChatServer<RequestMessage, ResponseMessage> server(parameters);
	IpcChatClient<RequestMessage, ResponseMessage> client(parameters);

	constexpr unsigned NUM_MESSAGES = 4'000;
	unsigned readCount = 0;

	std::thread consumerThread([&]() {
		for (readCount = 0; readCount < NUM_MESSAGES; ++readCount)
		{
			const auto requestMessageOpt = server.receive();

			if (!requestMessageOpt.has_value())
				continue;

			const auto& [requestMessage, clientAddress] = requestMessageOpt.value();

			if (clientAddress.pid != client.getAddress().pid || clientAddress.uid != client.getAddress().uid)
				throw std::domain_error("Invalid address");	// cannot use boost.test here in another thread

			if (std::holds_alternative<Request>(requestMessage))
			{
				const auto& request = std::get<Request>(requestMessage);
				server.sendTo(request.clientAddress, Response{ .n = request.n * 2 });
			}
		}
	});

	for (unsigned writeCount = 0; writeCount < NUM_MESSAGES; ++writeCount)
	{
		BOOST_CHECK(client.send(Request{ .clientAddress = client.getAddress(), .n = writeCount }));
		const auto responseMessageOpt = client.receive();
		const auto& responseMessage = responseMessageOpt.value();

		BOOST_CHECK(std::holds_alternative<Response>(responseMessage));
		BOOST_CHECK_EQUAL(std::get<Response>(responseMessage).n, writeCount * 2);
	}

	consumerThread.join();

	BOOST_CHECK_EQUAL(readCount, NUM_MESSAGES);
}


BOOST_AUTO_TEST_CASE(IpcChatShortLivedClientTest)
{
	// A client per request, as the profiler uses: the server's reply must not touch the
	// client's signals after the client has received the reply and gone away.

	struct Request
	{
		unsigned n;
	};

	struct Response
	{
		unsigned n;
	};

	using RequestMessage = std::variant<Request>;
	using ResponseMessage = std::variant<Response>;

	const auto testPath = getTempPath();

	const IpcMessageParameters parameters{
		.physicalName = testPath,
		.logicalName = "IpcChatShortLivedClientTest",
		.type = 1,
		.version = 1
	};

	IpcChatServer<RequestMessage, ResponseMessage> server(parameters);

	std::atomic<bool> serverFailed = false;
	std::string serverError;	// cannot use boost.test in another thread

	std::thread serverThread([&]() {
		try
		{
			while (!server.isDisconnected())
			{
				const auto requestMessageOpt = server.receive();

				if (!requestMessageOpt.has_value())
					continue;

				const auto& [requestMessage, clientAddress] = requestMessageOpt.value();
				const auto& request = std::get<Request>(requestMessage);

				if (!server.sendTo(clientAddress, Response{ .n = request.n * 2 }))
				{
					serverError = "sendTo failed";
					serverFailed = true;
					break;
				}
			}
		}
		catch (const Exception& ex)
		{
			serverError = ex.what();
			serverFailed = true;
		}
		catch (...)
		{
			serverError = "unexpected exception";
			serverFailed = true;
		}
	});

	constexpr unsigned NUM_CLIENTS = 50;
	unsigned answered = 0;

	// Without a server thread nobody answers and the client would wait forever.
	const auto giveUpIfServerFailed = [&] {
		if (serverFailed)
			throw std::runtime_error("server thread failed");
	};

	try
	{
		for (unsigned n = 0; n < NUM_CLIENTS; ++n)
		{
			IpcChatClient<RequestMessage, ResponseMessage> client(parameters);
			const auto responseMessageOpt = client.sendAndReceive(Request{ .n = n }, giveUpIfServerFailed);

			if (responseMessageOpt.has_value() && std::get<Response>(responseMessageOpt.value()).n == n * 2)
				++answered;
		}
	}
	catch (const std::runtime_error&)
	{
		// the server thread failed - reported below
	}
	catch (...)
	{
		// don't leave the server thread joinable: std::terminate would end the whole run
		server.disconnect();
		serverThread.join();
		throw;
	}

	server.disconnect();
	serverThread.join();

	BOOST_CHECK_MESSAGE(!serverFailed, "server thread failed: " + serverError);
	BOOST_CHECK_EQUAL(answered, NUM_CLIENTS);
}


BOOST_AUTO_TEST_SUITE_END()	// IpcChatSuite
BOOST_AUTO_TEST_SUITE_END()	// CommonSuite
