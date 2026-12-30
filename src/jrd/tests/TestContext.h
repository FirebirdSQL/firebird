#ifndef TEST_CONTEXT_H
#define TEST_CONTEXT_H

#include "firebird.h"
#include "../jrd/jrd.h"

#include <memory>

class TestContextHolder
{
protected:
	TestContextHolder();
	~TestContextHolder();

	Firebird::IAttachment* getAttachment() const;
	Firebird::ITransaction* getTransaction() const;

private:
	struct Database;
	std::unique_ptr<Database> m_database;
	Jrd::EngineContextHolder m_context;

protected:
	Jrd::thread_db* const tdbb;
};

#endif // TEST_CONTEXT_H
