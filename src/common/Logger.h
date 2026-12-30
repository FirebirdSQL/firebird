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
 *  Copyright (c) 2026 Adriano dos Santos Fernandes <adrianosf@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#ifndef COMMON_LOGGER_H
#define COMMON_LOGGER_H

#include "firebird.h"
#include "firebird/Interface.h"
#include <stdarg.h>
#include <source_location>

namespace Firebird {

// Severity of a message.
enum class LogLevel : unsigned
{
	Debug = ILogContext::LEVEL_DEBUG,		// development diagnostics
	Info = ILogContext::LEVEL_INFO,			// normal events
	Warning = ILogContext::LEVEL_WARNING,	// something is abnormal, but it was worked around or ignored
	Error = ILogContext::LEVEL_ERROR,		// an operation failed or a corruption was found
	Fatal = ILogContext::LEVEL_FATAL		// the process is about to terminate
};

// Thread-local logging context (MDC). Entries are key/value pairs sent to logger plugins with
// every message logged by the thread. Values are obtained lazily, when the message is logged.
class LogContext
{
public:
	// Returns the value, either a pointer to stable storage or the supplied buffer.
	using Getter = const char* (*)(const void* arg, char* buffer, unsigned bufferSize);

	static constexpr unsigned MAX_ENTRIES = 8;

	// Enough for any 64-bit integer. Getters that return longer values must return stable storage
	// instead of using the buffer.
	static constexpr unsigned VALUE_BUFFER_SIZE = 32;

	// Keys known to Firebird. They are part of the contract with logger plugins.
	static constexpr const char* KEY_DATABASE = "database";
	static constexpr const char* KEY_ATTACHMENT_ID = "attachment_id";
	static constexpr const char* KEY_TRANSACTION_ID = "transaction_id";
	static constexpr const char* KEY_USER = "user";
	static constexpr const char* KEY_REMOTE_ADDRESS = "remote_address";

	// Scope of the logging context of the thread: saves the current context on construction and
	// restores it on destruction. Entries should be added only through a Holder.
	class Holder
	{
	public:
		Holder() noexcept;
		~Holder();

		Holder(const Holder&) = delete;
		Holder& operator=(const Holder&) = delete;

	public:
		// key must be a string with static lifetime. Replaces the entry with the same key.
		void put(const char* key, Getter getter, const void* arg) noexcept;
		void remove(const char* key) noexcept;

	private:
		struct Entry
		{
			const char* key;
			Getter getter;
			const void* arg;
		};

		Entry saved[MAX_ENTRIES];
		unsigned savedCount;
	};

	// Evaluates the entries. Entries with null or empty value are skipped.
	// Returns the number of filled items. buffers must have maxCount items.
	static unsigned collect(const char** keys, const char** values,
		char (*buffers)[VALUE_BUFFER_SIZE], unsigned maxCount) noexcept;
};

// Nothing here throws, as messages are frequently logged by exception handlers and cleanup code.
class Logger
{
public:
	static void log(LogLevel level, const char* format, ...) noexcept ATTRIBUTE_FORMAT(2, 3);
	static void vlog(LogLevel level, const char* format, va_list args) noexcept;

	// Same as log, with explicit fields added to the ones of LogContext.
	static void logFields(LogLevel level, unsigned fieldsCount, const char* const* keys, const char* const* values,
		const char* format, ...) noexcept ATTRIBUTE_FORMAT(5, 6);

	// Logs an assertion failure, with "file", "line" and "function" fields of the caller.
	static void logAssert(const char* expression,
		std::source_location location = std::source_location::current()) noexcept;

	// Writes to the default log (firebird.log), bypassing plugins and context.
	static void logDefault(const char* text) noexcept;
};

} // namespace Firebird

#endif // COMMON_LOGGER_H
