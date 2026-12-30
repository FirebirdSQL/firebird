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

#include <firebird/Interface.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

using namespace Firebird;


namespace
{
	class PluginModule : public IPluginModuleImpl<PluginModule, CheckStatusWrapper>
	{
	public:
		~PluginModule()
		{
			if (pluginManager)
			{
				pluginManager->unregisterModule(this);
				doClean();
			}
		}

	public:
		void registerMe(IPluginManager* m)
		{
			pluginManager = m;
			pluginManager->registerModule(this);
		}

		void doClean() override
		{
			pluginManager = nullptr;
		}

		void threadDetach() override
		{}

	private:
		IPluginManager* pluginManager = nullptr;
	};


	// New levels may be added between the known ones, so compare ranges instead of exact values.
	const char* levelName(unsigned level) noexcept
	{
		if (level >= ILogContext::LEVEL_FATAL)
			return "FATAL";

		if (level >= ILogContext::LEVEL_ERROR)
			return "ERROR";

		if (level >= ILogContext::LEVEL_WARNING)
			return "WARNING";

		if (level >= ILogContext::LEVEL_INFO)
			return "INFO";

		return "DEBUG";
	}


	class StdoutLogger : public ILoggerPluginImpl<StdoutLogger, CheckStatusWrapper>
	{
	public:
		explicit StdoutLogger(IPluginConfig*) noexcept
		{}

	public:
		void log(CheckStatusWrapper* status, ILogContext* context) override
		{
			// A fresh status has no errors; leave it alone on success.
			// GetPlugins treats absence of STATE_ERRORS as "message handled".

			const std::time_t now = std::time(nullptr);
			struct tm tmv{};
#ifdef _WIN32
			localtime_s(&tmv, &now);
#else
			localtime_r(&now, &tmv);
#endif
			char timeBuffer[20];
			strftime(timeBuffer, sizeof timeBuffer, "%Y-%m-%d %H:%M:%S", &tmv);

			// Format the whole line first, to keep the critical section short.
			std::string line = "fbSampleLogger [";
			line += timeBuffer;
			line += "] ";
			line += levelName(context->getLevel());

			const unsigned fieldCount = context->getFieldCount();

			for (unsigned i = 0; i < fieldCount; ++i)
			{
				line += ' ';
				line += context->getFieldKey(i);
				line += '=';
				line += context->getFieldValue(i);
			}

			const char* text = context->getFormattedMessage();

			line += ": ";
			line += (text ? text : "(null)");
			line += '\n';

			std::lock_guard<std::mutex> guard(outputMutex);

			fwrite(line.data(), 1, line.length(), stdout);
			fflush(stdout);
		}

		int release() override
		{
			if (--refCounter == 0)
			{
				delete this;
				return 0;
			}

			return 1;
		}

		void addRef() override
		{
			++refCounter;
		}

		void setOwner(IReferenceCounted* o) override
		{
			owner = o;
		}

		IReferenceCounted* getOwner() override
		{
			return owner;
		}

	private:
		static std::mutex outputMutex;
		std::atomic_int refCounter{0};
		IReferenceCounted* owner = nullptr;
	};

	std::mutex StdoutLogger::outputMutex;


	class Factory : public IPluginFactoryImpl<Factory, CheckStatusWrapper>
	{
	public:
		IPluginBase* createPlugin(CheckStatusWrapper* status, IPluginConfig* factoryParameter) override
		{
			const auto p = new StdoutLogger(factoryParameter);
			p->addRef();
			return p;
		}
	};


	PluginModule module;
	Factory factory;
} // anonymous namespace


extern "C" FB_DLL_EXPORT void FB_PLUGIN_ENTRY_POINT(IMaster* master)
{
	IPluginManager* pluginManager = master->getPluginManager();

	module.registerMe(pluginManager);
	pluginManager->registerPluginFactory(IPluginManager::TYPE_LOGGER, "fbSampleLogger", &factory);
}
