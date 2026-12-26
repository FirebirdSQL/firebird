#include "TestContext.h"

#include "../common/classes/ClumpletWriter.h"
#include "../common/classes/TempFile.h"
#include "../jrd/trace/TraceManager.h"

#include <cstdio>

using namespace Firebird;
using namespace Jrd;

namespace
{
	struct TraceCleanup
	{
		~TraceCleanup()
		{
			TraceManager::shutdown();
		}
	};

	struct DatabaseFile
	{
		DatabaseFile()
			: path(*getDefaultMemoryPool(), TempFile::create("firebird_engine_test_"))
		{
			if (path.isEmpty())
				status_exception::raise(Arg::Gds(isc_io_create_err));
		}

		~DatabaseFile()
		{
			std::remove(path.c_str());
		}

		const PathName path;
	};
}

struct TestContextHolder::Database
{
	Database()
	{
		ClumpletWriter dpb(ClumpletReader::dpbList, MAX_DPB_SIZE);
		dpb.insertInt(isc_dpb_page_size, MIN_PAGE_SIZE);
		dpb.insertInt(isc_dpb_overwrite, 1); // The temporary path is reserved by an empty file.

		attachment.reset(provider->createDatabase(&status, file.path.c_str(),
			dpb.getBufferLength(), dpb.getBuffer()));
		status.check();

		// The tests use the provider directly, so stop the shared trace once at exit
		static TraceCleanup traceCleanup;

		transaction.reset(attachment->startTransaction(&status, 0, nullptr));
		status.check();
	}

	DatabaseFile file;
	AutoPlugin<JProvider> provider{JProvider::getInstance()};
	FbLocalStatus status{*getDefaultMemoryPool()};
	AutoRelease<JAttachment> attachment;
	AutoRelease<JTransaction> transaction;
};

TestContextHolder::TestContextHolder()
	: m_database(std::make_unique<Database>()),
	  m_context(&m_database->status, m_database->attachment.get(), FB_FUNCTION),
	  tdbb(m_context)
{
	tdbb->setTransaction(m_database->transaction.get()->getHandle());
}

TestContextHolder::~TestContextHolder()
{
	tdbb->setTransaction(nullptr);
}

IAttachment* TestContextHolder::getAttachment() const
{
	return m_database->attachment.get();
}

ITransaction* TestContextHolder::getTransaction() const
{
	return m_database->transaction.get();
}
