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

#include "firebird.h"
#include "../common/Logger.h"
#include "firebird/Interface.h"
#include "../common/classes/init.h"
#include "../common/classes/ImplementHelper.h"
#include "../common/file_params.h"
#include "../common/isc_proto.h"
#include "../common/status.h"
#include "../common/os/mac_utils.h"
#include "../common/os/os_utils.h"
#include "../common/utils_proto.h"

#include <stdarg.h>
#include <string.h>
#include <time.h>

#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif

#ifdef HAVE_SYS_FILE_H
#include <sys/file.h>
#endif

#ifdef WIN_NT
#include <windows.h>
#endif

#ifdef ANDROID
#include <android/log.h>
#endif

namespace Firebird {

namespace
{
	struct ContextEntry
	{
		const char* key;
		LogContext::Getter getter;
		const void* arg;
	};

	thread_local ContextEntry contextEntries[LogContext::MAX_ENTRIES];
	thread_local unsigned contextCount = 0;

	void formatLogTime(time_t now, char* buffer, size_t bufferSize)
	{
#ifdef WIN_NT
		if (ctime_s(buffer, bufferSize, &now) != 0)
			buffer[0] = '\0';
#elif defined(HAVE_CTIME_R)
		if (!ctime_r(&now, buffer))
			buffer[0] = '\0';
#else
		static GlobalPtr<Mutex> ctimeMutex;
		MutexLockGuard guard(ctimeMutex, FB_FUNCTION);
		const char* value = ctime(&now);
		fb_utils::copy_terminate(buffer, value ? value : "", bufferSize);
#endif
	}

#ifdef WIN_NT
	// Same machine-wide mutex used by gds__trace_raw and the legacy log.
	class LogGuard
	{
	public:
		LogGuard()
			: handle(CreateMutex(ISC_get_security_desc(), FALSE, "firebird_trace_mutex"))
		{
			if (handle)
				WaitForSingleObject(handle, INFINITE);
		}

		~LogGuard()
		{
			if (handle)
			{
				ReleaseMutex(handle);
				CloseHandle(handle);
			}
		}

		LogGuard(const LogGuard&) = delete;
		LogGuard& operator=(const LogGuard&) = delete;

	private:
		HANDLE handle;
	};
#endif

	void logRaw(const char* text, unsigned length)
	{
#ifdef DARWIN
		if (isSandboxed())
		{
			osLog(text);
			return;
		}
#endif

		PathName name = fb_utils::getPrefix(IConfigManager::DIR_LOG, LOGFILE);

#ifdef WIN_NT
		LogGuard guard;
#endif

		FILE* file = os_utils::fopen(name.c_str(), "a");
		if (file)
		{
#ifndef WIN_NT
			// Get an exclusive lock on the file. That way potential race conditions
			// are avoided - both between threads and between processes.
#ifdef HAVE_FLOCK
			if (flock(fileno(file), LOCK_EX))
#else
			if (os_utils::lockf(fileno(file), F_LOCK, 0))
#endif
			{
				fclose(file);
				return;
			}

			// Make sure file is correctly positioned after lock is got
			fseek(file, 0, SEEK_END);
#endif

			fwrite(text, 1, length, file);
			fclose(file);
		}
	}

	// Transient view of a message, valid during the call to the plugins.
	class LogContextImpl final :
		public AutoIface<ILogContextImpl<LogContextImpl, CheckStatusWrapper>>
	{
	public:
		LogContextImpl(unsigned aFlags, unsigned aFieldsCount, const char* const* aKeys,
				const char* const* aValues, const char* aFormattedMessage)
			: flags(aFlags),
			  fieldsCount(aFieldsCount),
			  keys(aKeys),
			  values(aValues),
			  formattedMessage(aFormattedMessage)
		{
		}

	public:
		const char* getFormattedMessage() override
		{
			return formattedMessage;
		}

		unsigned getFlags() override
		{
			return flags;
		}

		unsigned getFieldCount() override
		{
			return fieldsCount;
		}

		const char* getFieldKey(unsigned index) override
		{
			return index < fieldsCount ? keys[index] : nullptr;
		}

		const char* getFieldValue(unsigned index) override
		{
			return index < fieldsCount ? values[index] : nullptr;
		}

	private:
		const unsigned flags;
		const unsigned fieldsCount;
		const char* const* const keys;
		const char* const* const values;
		const char* const formattedMessage;
	};

	void logMessage(unsigned flags, unsigned fieldsCount, const char* const* keys, const char* const* values,
		const char* formattedMessage)
	{
		const char* allKeys[LogContext::MAX_ENTRIES * 2 + 16];
		const char* allValues[LogContext::MAX_ENTRIES * 2 + 16];
		constexpr unsigned maxFields = FB_NELEM(allKeys);

		char buffers[LogContext::MAX_ENTRIES][LogContext::VALUE_BUFFER_SIZE];
		unsigned count = LogContext::collect(allKeys, allValues, buffers, LogContext::MAX_ENTRIES);

		for (unsigned i = 0; i < fieldsCount && count < maxFields; ++i)
		{
			if (!keys[i] || !values[i])
				continue;

			allKeys[count] = keys[i];
			allValues[count] = values[i];
			++count;
		}

		// Delivery to the plugins (and the fallback to the default log) is done by yvalve, the
		// only module that can guard against recursion for the whole process.
		LogContextImpl context(flags, count, allKeys, allValues, formattedMessage);

		FbLocalStatus status;
		MasterInterfacePtr()->log(&status, &context);

		// Fall back to the default log if yvalve is too old to have IMaster::log or failed.
		if (status->getState() & IStatus::STATE_ERRORS)
			Logger::logDefault(formattedMessage);
	}

	void formatAndLog(unsigned flags, unsigned fieldsCount, const char* const* keys, const char* const* values,
		const char* format, va_list args) noexcept
	{
		// Used when there is no memory to format the message. It's truncated if it doesn't fit.
		char fallback[1024];

		va_list argsCopy;
		va_copy(argsCopy, args);

		try
		{
			string message;
			const char* text;

			try
			{
				message.vprintf(format, args);
				text = message.c_str();
			}
			catch (const Exception&)
			{
				vsnprintf(fallback, sizeof(fallback), format, argsCopy);
				text = fallback;
			}

			logMessage(flags, fieldsCount, keys, values, text);
		}
		catch (...)
		{
			// There is nowhere to report it
		}

		va_end(argsCopy);
	}
}


// LogContext

LogContext::Holder::Holder() noexcept
	: savedCount(contextCount)
{
	for (unsigned i = 0; i < contextCount; ++i)
		saved[i] = {contextEntries[i].key, contextEntries[i].getter, contextEntries[i].arg};
}

LogContext::Holder::~Holder()
{
	contextCount = savedCount;

	for (unsigned i = 0; i < savedCount; ++i)
		contextEntries[i] = {saved[i].key, saved[i].getter, saved[i].arg};
}

void LogContext::Holder::put(const char* key, Getter getter, const void* arg) noexcept
{
	for (unsigned i = 0; i < contextCount; ++i)
	{
		if (strcmp(contextEntries[i].key, key) == 0)
		{
			contextEntries[i] = {key, getter, arg};
			return;
		}
	}

	if (contextCount < MAX_ENTRIES)
		contextEntries[contextCount++] = {key, getter, arg};
}

void LogContext::Holder::remove(const char* key) noexcept
{
	for (unsigned i = 0; i < contextCount; ++i)
	{
		if (strcmp(contextEntries[i].key, key) == 0)
		{
			for (unsigned j = i + 1; j < contextCount; ++j)
				contextEntries[j - 1] = contextEntries[j];

			--contextCount;
			return;
		}
	}
}

unsigned LogContext::collect(const char** keys, const char** values,
	char (*buffers)[VALUE_BUFFER_SIZE], unsigned maxCount) noexcept
{
	unsigned count = 0;

	for (unsigned i = 0; i < contextCount && count < maxCount; ++i)
	{
		buffers[count][0] = '\0';
		const char* value = contextEntries[i].getter(contextEntries[i].arg, buffers[count], VALUE_BUFFER_SIZE);

		if (value && *value)
		{
			keys[count] = contextEntries[i].key;
			values[count] = value;
			++count;
		}
	}

	return count;
}


// Logger

void Logger::log(const char* format, ...) noexcept
{
	va_list ptr;
	va_start(ptr, format);
	formatAndLog(0, 0, nullptr, nullptr, format, ptr);
	va_end(ptr);
}

void Logger::vlog(const char* format, va_list args) noexcept
{
	formatAndLog(0, 0, nullptr, nullptr, format, args);
}

void Logger::logFields(unsigned fieldsCount, const char* const* keys, const char* const* values,
	const char* format, ...) noexcept
{
	va_list ptr;
	va_start(ptr, format);
	formatAndLog(0, fieldsCount, keys, values, format, ptr);
	va_end(ptr);
}

void Logger::logFatal(const char* format, ...) noexcept
{
	va_list ptr;
	va_start(ptr, format);
	formatAndLog(ILogContext::FLAG_FATAL, 0, nullptr, nullptr, format, ptr);
	va_end(ptr);
}

void Logger::logAssert(const char* expression, std::source_location location) noexcept
{
	char lineBuffer[LogContext::VALUE_BUFFER_SIZE];
	snprintf(lineBuffer, sizeof(lineBuffer), "%u", location.line());

	const char* keys[] = {"file", "line", "function"};
	const char* values[] = {location.file_name(), lineBuffer, location.function_name()};

	logFields(FB_NELEM(keys), keys, values, "Assertion (%s) failure: %s %u",
		expression, location.file_name(), location.line());
}

void Logger::logDefault(const char* text) noexcept
{
	try
	{
		TEXT hostName[MAXPATHLEN];
		ISC_get_host(hostName, MAXPATHLEN);

		time_t now;

#ifdef HAVE_GETTIMEOFDAY
		struct timeval tv;
		GETTIMEOFDAY(&tv);
		now = tv.tv_sec;
#else
		now = time(nullptr);
#endif

		char timeBuffer[26];
		formatLogTime(now, timeBuffer, sizeof(timeBuffer));

		string record;
		record.printf("\n%s\t%.25s\t", hostName, timeBuffer);
		record += text;
		record += "\n\n";

		logRaw(record.c_str(), static_cast<unsigned>(record.length()));

#ifdef ANDROID
		__android_log_print(ANDROID_LOG_INFO, "FIREBIRD", "%s", text);
#endif
	}
	catch (...)
	{
		// There is nowhere to report it
	}
}

} // namespace Firebird
