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
 *  The Original Code was created by Dmitry Yemanov
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2009 Dmitry Yemanov <dimitr@firebirdsql.org>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#ifndef JRD_RECORD_SOURCE_H
#define JRD_RECORD_SOURCE_H

#include <bitset>
#include <optional>
#include "../common/classes/array.h"
#include "../common/classes/auto.h"
#include "../common/classes/objects_array.h"
#include "../common/classes/NestConst.h"
#include "../jrd/RecordSourceNodes.h"
#include "../jrd/req.h"
#include "../jrd/RecordBuffer.h"
#include "firebird/impl/inf_pub.h"
#include "../jrd/evl_proto.h"
#include "../jrd/vio_proto.h"

namespace Jrd
{
	class thread_db;
	class Request;
	class jrd_prc;
	class jrd_rel;
	class AggNode;
	class AggregateState;
	class BoolExprNode;
	class DeclareLocalTableNode;
	class Sort;
	class CompilerScratch;
	class BtrPageGCLock;
	struct index_desc;
	struct record_param;
	struct temporary_key;
	struct win;
	class BaseBufferedStream;
	class BufferedStream;
	class PlanEntry;

	enum class JoinType { INNER, OUTER, SEMI, ANTI };

	// Common base for record sources, sub-queries and cursors.
	class AccessPath
	{
	public:
		explicit AccessPath(CompilerScratch* csb);
		virtual ~AccessPath() = default;

	public:
		ULONG getCursorId() const
		{
			return m_cursorId;
		}

		ULONG getRecSourceId() const
		{
			return m_recSourceId;
		}

		double getCardinality() const
		{
			return m_cardinality;
		}

		void getPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const;

		virtual void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const = 0;

	protected:
		virtual void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry,
			unsigned level, bool recurse) const = 0;

	protected:
		double m_cardinality = 0.0;

	private:
		const ULONG m_cursorId;
		const ULONG m_recSourceId;
	};

	class PlanEntry final : public Firebird::AutoStorage
	{
	public:
		struct Line
		{
			explicit Line(MemoryPool& pool)
				: text(pool)
			{}

			unsigned level = 0;
			Firebird::string text;
		};

	public:
		explicit PlanEntry(MemoryPool& pool)
			: AutoStorage(pool)
		{
		}

		PlanEntry() = default;

	public:
		void getDescriptionAsString(Firebird::string& str, bool initialIndentation = false) const;
		void asFlatList(Firebird::Array<Firebird::NonPooledPair<const PlanEntry*, const PlanEntry*>>& list) const;
		void asString(Firebird::string& str) const;

	public:
		Firebird::string className{getPool()};
		Firebird::ObjectsArray<Line> lines{getPool()};
		Firebird::ObjectsArray<PlanEntry> children{getPool()};
		std::optional<ObjectType> objectType;
		QualifiedName objectName;
		Firebird::string alias{getPool()};
		const AccessPath* accessPath = nullptr;
		ULONG recordLength = 0;
		ULONG keyLength = 0;
		unsigned level = 0;
	};

	// Abstract base class for record sources.
	class RecordSource : public AccessPath
	{
	public:
		virtual void close(thread_db* tdbb) const = 0;

		virtual bool refetchRecord(thread_db* tdbb) const = 0;
		virtual WriteLockResult lockRecord(thread_db* tdbb) const = 0;

		virtual void markRecursive() = 0;
		virtual void invalidateRecords(Request* request) const = 0;

		virtual void findUsedStreams(StreamList& streams, bool expandAll = false) const = 0;
		virtual bool isDependent(const StreamList& streams) const = 0;
		virtual void nullRecords(thread_db* tdbb) const = 0;

		virtual void setAnyBoolean(BoolExprNode* /*anyBoolean*/, bool /*ansiAny*/, bool /*ansiNot*/)
		{
			fb_assert(false);
		}

		static bool rejectDuplicate(const UCHAR* /*data1*/, const UCHAR* /*data2*/, void* /*userArg*/)
		{
			return true;
		}

		void open(thread_db* tdbb) const;

		bool getRecord(thread_db* tdbb) const;

	protected:
		// Generic impure block
		struct Impure
		{
			ULONG irsb_flags;
		};

		static const ULONG irsb_open = 1;
		static const ULONG irsb_first = 2;
		static const ULONG irsb_joined = 4;
		static const ULONG irsb_mustread = 8;
		static const ULONG irsb_singular_processed = 16;
		static const ULONG irsb_inner_empty = 32;

		RecordSource(CompilerScratch* csb);

		static Firebird::string printName(thread_db* tdbb, const Firebird::string& name,
										  const Firebird::string& alias = {});

		static bool isInversionDependent(const InversionNode* node, const StreamList& streams);
		static void printInversion(thread_db* tdbb, const InversionNode* inversion,
								   Firebird::ObjectsArray<PlanEntry::Line>& planLines,
								   bool detailed, unsigned level, bool navigation);

		static void printLegacyInversion(thread_db* tdbb, const InversionNode* inversion, Firebird::string& plan);

		void printOptInfo(Firebird::ObjectsArray<PlanEntry::Line>& plan) const;

		static void saveRecord(thread_db* tdbb, record_param* rpb);
		static void restoreRecord(thread_db* tdbb, record_param* rpb);

		virtual void internalOpen(thread_db* tdbb) const = 0;
		virtual bool internalGetRecord(thread_db* tdbb) const = 0;

		ULONG m_impure = 0;
		bool m_recursive = false;
	};


	// Helper class implementing some common methods

	class RecordStream : public RecordSource
	{
	public:
		RecordStream(CompilerScratch* csb, StreamType stream, const Format* format = NULL);

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		void nullRecords(thread_db* tdbb) const override;

		bool isDependent(const StreamList& /*streams*/) const override
		{
			return false;
		}

	protected:
		const StreamType m_stream;
		mutable const Format* m_format;
	};


	// Primary (table scan) access methods

	class LocalTableContext final
	{
	public:
		LocalTableContext(thread_db* tdbb, Request* request,
			const DeclareLocalTableNode* table, bool outerDecl);
		~LocalTableContext();

		LocalTableContext(const LocalTableContext&) = delete;
		LocalTableContext& operator= (const LocalTableContext&) = delete;

	public:
		jrd_tra* getTransaction() const noexcept
		{
			return m_transaction;
		}

		Request* getLocalTableRequest() const noexcept
		{
			return m_localTableRequest;
		}

		Request* getRequest() const noexcept
		{
			return m_request;
		}

		FB_UINT64 getFrameId() const noexcept
		{
			return m_frameId;
		}

	private:
		thread_db* m_tdbb;
		Request* m_request;
		Request* m_localTableRequest;
		jrd_tra* m_oldTransaction;
		jrd_tra* m_transaction;
		FB_UINT64 m_oldFrameId;
		FB_UINT64 m_frameId;
		Request::SnapshotData m_oldSnapshot;
		bool m_restoreSnapshot = false;
		bool m_switched = false;
	};

	class LocalTableScan : public RecordStream
	{
	protected:
		struct LocalImpure : public RecordSource::Impure
		{
			Request* localTableRequest = nullptr;
			jrd_tra* cursorTransaction = nullptr;
			SavNumber cursorSavepoint;
		};

	protected:
		LocalTableScan(CompilerScratch* csb, StreamType stream,
			const DeclareLocalTableNode* table = nullptr, bool outerDecl = false,
			const Format* format = nullptr);

	protected:
		void setupLocalTable(thread_db* tdbb, const LocalTableContext& context) const;
		void initializeLocalTable(const LocalTableContext& context) const;
		void closeLocalTable(thread_db* tdbb) const;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;
		void nullRecords(thread_db* tdbb) const override;

	protected:
		const DeclareLocalTableNode* m_localTable;
		const bool m_outerDecl;
		const ULONG m_localImpure;
	};

	class LocalTableRecordSource final : public RecordSource
	{
		struct Impure : public RecordSource::Impure
		{
			Request* localTableRequest = nullptr;
			jrd_tra* cursorTransaction = nullptr;
			SavNumber cursorSavepoint;
		};

	public:
		LocalTableRecordSource(CompilerScratch* csb, StreamType stream, RecordSource* next,
			const DeclareLocalTableNode* table, bool outerDecl);

	public:
		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void setAnyBoolean(BoolExprNode* anyBoolean, bool ansiAny, bool ansiNot) override
		{
			m_next->setAnyBoolean(anyBoolean, ansiAny, ansiNot);
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		const StreamType m_stream;
		NestConst<RecordSource> m_next;
		const DeclareLocalTableNode* m_localTable;
		const bool m_outerDecl;
	};

	class FullTableScan final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			RecordNumber irsb_lower;
			RecordNumber irsb_upper;
		};

	public:
		FullTableScan(CompilerScratch* csb, const Firebird::string& alias,
					  StreamType stream, Rsc::Rel relation,
					  const Firebird::Array<DbKeyRangeNode*>& dbkeyRanges);

		void close(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		const Firebird::string m_alias;
		const Rsc::Rel m_relation;
		Firebird::Array<DbKeyRangeNode*> m_dbkeyRanges;
	};

	class BitmapTableScan final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			RecordBitmap** irsb_bitmap;
		};

	public:
		BitmapTableScan(CompilerScratch* csb, const Firebird::string& alias,
						StreamType stream, Rsc::Rel relation,
						InversionNode* inversion, double selectivity);

		void close(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		const Firebird::string m_alias;
		const Rsc::Rel m_relation;
		NestConst<InversionNode> const m_inversion;
	};

	class IndexTableScan final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			RecordNumber irsb_nav_number;				// last record number
			ULONG irsb_nav_page;						// index page number
			SLONG irsb_nav_incarnation;					// buffer/page incarnation counter
			RecordBitmap** irsb_nav_bitmap;				// bitmap for inversion tree
			RecordBitmap* irsb_nav_records_visited;		// bitmap of records already retrieved
			BtrPageGCLock* irsb_nav_btr_gc_lock;		// lock to prevent removal of currently walked index page
			temporary_key* irsb_nav_lower;				// lower (possible multiple) key
			temporary_key* irsb_nav_upper;				// upper (possible multiple) key
			temporary_key* irsb_nav_current_lower;		// current lower key
			temporary_key* irsb_nav_current_upper;		// current upper key
			IndexScanListIterator* irsb_iterator;		// key list iterator
			USHORT irsb_nav_offset;						// page offset of current index node
			USHORT irsb_nav_upper_length;				// length of upper key value
			USHORT irsb_nav_length;						// length of expanded key
			UCHAR irsb_nav_data[1];						// expanded key, upper bound, and index desc
		};

	public:
		IndexTableScan(CompilerScratch* csb, const Firebird::string& alias,
					   StreamType stream, Rsc::Rel relation,
					   InversionNode* index, USHORT keyLength,
					   double selectivity);

		void close(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void setInversion(InversionNode* inversion, BoolExprNode* condition)
		{
			fb_assert(!m_inversion && !m_condition);
			m_inversion = inversion;
			m_condition = condition;
		}

		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		int compareKeys(const index_desc*, const UCHAR*, USHORT, const temporary_key*, USHORT) const;
		bool findSavedNode(thread_db* tdbb, Impure* impure, win* window, UCHAR**) const;
		void advanceStream(thread_db* tdbb, Impure* impure, win* window) const;
		UCHAR* getPosition(thread_db* tdbb, Impure* impure, win* window) const;
		UCHAR* getStreamPosition(thread_db* tdbb, Impure* impure, win* window) const;
		UCHAR* openStream(thread_db* tdbb, Impure* impure, win* window) const;
		void setPage(thread_db* tdbb, Impure* impure, win* window) const;
		void setPosition(thread_db* tdbb, Impure* impure, record_param*,
						 win* window, const UCHAR*, const temporary_key&) const;
		bool setupBitmaps(thread_db* tdbb, Impure* impure) const;

		const Firebird::string m_alias;
		const Rsc::Rel m_relation;
		NestConst<InversionNode> const m_index;
		NestConst<InversionNode> m_inversion;
		NestConst<BoolExprNode> m_condition;
		const FB_SIZE_T m_length;
		FB_SIZE_T m_offset;
	};

	class ExternalTableScan final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			FB_UINT64 irsb_position;
		};

	public:
		ExternalTableScan(CompilerScratch* csb, const Firebird::string& alias,
						  StreamType stream, Rsc::Rel relation);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;

	private:
		const Rsc::Rel m_relation;
		const Firebird::string m_alias;
	};

	class VirtualTableScan : public RecordStream
	{
	public:
		VirtualTableScan(CompilerScratch* csb, const Firebird::string& alias,
						 StreamType stream, Rsc::Rel relation);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

		virtual const Format* getFormat(thread_db* tdbb, RelationPermanent* relation) const = 0;
		virtual bool retrieveRecord(thread_db* tdbb, jrd_rel* relation,
									FB_UINT64 position, Record* record) const = 0;

	private:
		const Rsc::Rel m_relation;
		const Firebird::string m_alias;
	};

	class ProcedureScan final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			Request* irsb_req_handle;
			UCHAR* irsb_message;
		};

	public:
		ProcedureScan(thread_db* tdbb, CompilerScratch* csb, const Firebird::string& alias,
					  StreamType stream, const SubRoutine<jrd_prc>& procedure, const ValueListNode* sourceList,
					  const ValueListNode* targetList, MessageNode* message);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;
		bool isDependent(const StreamList& streams) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		void assignParams(thread_db* tdbb, const dsc* from_desc, const dsc* flag_desc,
						  const UCHAR* msg, const dsc* to_desc, SSHORT to_id, Record* record) const;

		const Firebird::string m_alias;
		const SubRoutine<jrd_prc> m_procedure;
		const ValueListNode* m_sourceList;
		const ValueListNode* m_targetList;
		NestConst<MessageNode> const m_message;
	};


	// Filtering (one -> one) access methods

	class SingularStream : public RecordSource
	{
	public:
		SingularStream(CompilerScratch* csb, RecordSource* next);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		void process(thread_db* tdbb) const;

		NestConst<RecordSource> m_next;
		StreamList m_streams;
	};

	class LockedStream : public RecordSource
	{
	public:
		LockedStream(CompilerScratch* csb, RecordSource* next);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		NestConst<RecordSource> m_next;
	};

	class FirstRowsStream : public RecordSource
	{
		struct Impure : public RecordSource::Impure
		{
			SINT64 irsb_count;
		};

	public:
		FirstRowsStream(CompilerScratch* csb, RecordSource* next, ValueExprNode* value);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void setAnyBoolean(BoolExprNode* anyBoolean, bool ansiAny, bool ansiNot) override
		{
			m_next->setAnyBoolean(anyBoolean, ansiAny, ansiNot);
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		NestConst<RecordSource> m_next;
		NestConst<ValueExprNode> const m_value;
	};

	class SkipRowsStream : public RecordSource
	{
		struct Impure : public RecordSource::Impure
		{
			SINT64 irsb_count;
		};

	public:
		SkipRowsStream(CompilerScratch* csb, RecordSource* next, ValueExprNode* value);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void setAnyBoolean(BoolExprNode* anyBoolean, bool ansiAny, bool ansiNot) override
		{
			m_next->setAnyBoolean(anyBoolean, ansiAny, ansiNot);
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		NestConst<RecordSource> m_next;
		NestConst<ValueExprNode> const m_value;
	};

	class FilteredStream : public RecordSource
	{
	public:
		FilteredStream(CompilerScratch* csb, RecordSource* next,
					   BoolExprNode* boolean, double selectivity);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void setAnyBoolean(BoolExprNode* anyBoolean, bool ansiAny, bool ansiNot) override
		{
			fb_assert(!m_anyBoolean);
			m_anyBoolean = anyBoolean;

			m_ansiAny = ansiAny;
			m_ansiAll = !ansiAny;
			m_ansiNot = ansiNot;
		}

	protected:
		FilteredStream(CompilerScratch* csb, RecordSource* next, BoolExprNode* boolean);

		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

		const bool m_invariant;

	private:
		Firebird::TriState evaluateBoolean(thread_db* tdbb) const;

		NestConst<RecordSource> m_next;
		NestConst<BoolExprNode> const m_boolean;
		NestConst<BoolExprNode> m_anyBoolean;
		bool m_ansiAny = false;
		bool m_ansiAll = false;
		bool m_ansiNot = false;
	};

	class PreFilteredStream : public FilteredStream
	{
	public:
		PreFilteredStream(CompilerScratch* csb, RecordSource* next,
						  BoolExprNode* boolean)
			: FilteredStream(csb, next, boolean)
		{}
	};

	class SortedStream : public RecordSource
	{
		struct Impure : public RecordSource::Impure
		{
			Sort* irsb_sort;
		};

	public:
		static const USHORT FLAG_PROJECT	= 0x1;	// sort is really a project
		static const USHORT FLAG_UNIQUE		= 0x2;	// sorts using unique key - for distinct and group by
		static const USHORT FLAG_KEY_VARY	= 0x4;	// sort key contains varying length string(s)
		static const USHORT FLAG_REFETCH	= 0x8;	// refetch data after sorting

		// Special values for SortMap::Item::fieldId.
		static const SSHORT ID_DBKEY		= -1;	// dbkey value
		static const SSHORT ID_DBKEY_VALID	= -2;	// dbkey valid flag
		static const SSHORT ID_TRANS 		= -3;	// transaction id of record

		// Sort map block
		class SortMap : public Firebird::PermanentStorage
		{
		public:
			struct Item
			{
				void reset(NestConst<ValueExprNode> _node, ULONG _flagOffset = 0)
				{
					desc.clear();
					stream = fieldId = 0;
					node = _node;
					flagOffset = _flagOffset;
				}

				void reset(StreamType _stream, SSHORT _fieldId, ULONG _flagOffset = 0)
				{
					desc.clear();
					node = nullptr;
					stream = _stream;
					fieldId = _fieldId;
					flagOffset = _flagOffset;
				}

				dsc readValue(UCHAR* row) const
				{
					auto value = desc;
					value.dsc_address = row[flagOffset] ? nullptr : row + (IPTR) value.dsc_address;
					return value;
				}

				StreamType stream;			// stream for field id
				dsc desc;					// relative descriptor
				ULONG flagOffset;			// offset of missing flag
				SSHORT fieldId;				// id for field (or ID constants)
				NestConst<ValueExprNode> node;	// expression node
			};

			explicit SortMap(MemoryPool& p)
				: PermanentStorage(p),
				  length(0),
				  keyLength(0),
				  flags(0),
				  keyItems(p),
				  items(p)
			{
			}

			void makeKey(thread_db* tdbb, unsigned index, NestConst<ValueExprNode> node,
				dsc descriptor, SortDirection direction, NullsPlacement nullOrder);
			void finish(ULONG size);
			void putRecord(thread_db* tdbb, Request* request, UCHAR* data) const;
			void putValue(thread_db* tdbb, UCHAR* data, const Item& item, dsc* from) const;

			ULONG length;			// sort record length
			ULONG keyLength;		// key length
			USHORT flags;			// misc sort flags
			Firebird::Array<sort_key_def> keyItems;	// address of key descriptors
			Firebird::Array<Item> items;
		};

		SortedStream(CompilerScratch* csb, RecordSource* next, SortMap* map);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void setAnyBoolean(BoolExprNode* anyBoolean, bool ansiAny, bool ansiNot) override
		{
			m_next->setAnyBoolean(anyBoolean, ansiAny, ansiNot);
		}

		ULONG getLength() const
		{
			return m_map->length;
		}

		ULONG getKeyLength() const
		{
			return m_map->keyLength;
		}

		bool compareKeys(const UCHAR* p, const UCHAR* q) const;

		UCHAR* getData(thread_db* tdbb) const;
		void mapData(thread_db* tdbb, Request* request, UCHAR* data) const;

		bool isKey(const dsc* desc) const
		{
			return ((ULONG)(IPTR) desc->dsc_address < m_map->keyLength);
		}

		static bool hasVolatileKey(const dsc* desc)
		{
			// International type text has a computed key.
			// Different decimal float values sometimes have same keys.
			// The same for date/time with time zones.
			return (IS_INTL_DATA(desc) || desc->isDecFloat() || desc->isDateTimeTz());
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		Sort* init(thread_db* tdbb) const;

		NestConst<RecordSource> m_next;
		const SortMap* const m_map;
	};

	// Make moves in a window without going out of partition boundaries.
	class SlidingWindow
	{
	public:
		SlidingWindow(thread_db* aTdbb, const BaseBufferedStream* aStream, Request* request,
			SINT64 aPartitionStart, SINT64 aPartitionEnd,
			SINT64 aFrameStart, SINT64 aFrameEnd,
			SINT64 aExclusionStart1, SINT64 aExclusionEnd1,
			SINT64 aExclusionStart2, SINT64 aExclusionEnd2);
		~SlidingWindow();

		SINT64 getPartitionStart() const
		{
			return partitionStart;
		}

		SINT64 getPartitionEnd() const
		{
			return partitionEnd;
		}

		SINT64 getPartitionSize() const
		{
			return partitionEnd - partitionStart + 1;
		}

		SINT64 getFrameStart() const
		{
			return frameStart;
		}

		SINT64 getFrameEnd() const
		{
			return frameEnd;
		}

		SINT64 getFrameSize() const
		{
			return getEffectiveFrameSize();
		}

		SINT64 getRecordPosition() const
		{
			return savedPosition;
		}

		SINT64 getInFrameOffset() const
		{
			return savedPosition - frameStart;
		}

		void restore()
		{
			if (!moved)
				return;

			// Position the stream where we received it.
			moveWithinPartition(0);
		}

		bool moveWithinPartition(SINT64 delta);
		bool moveWithinFrame(SINT64 delta);
		bool moveToFrameStart();
		bool moveToFrameEnd();
		bool moveToFrameOffset(SINT64 offset);
		SINT64 getEffectiveFrameSize() const;

	private:
		bool hasFrame() const
		{
			return frameStart <= frameEnd && frameStart >= partitionStart && frameEnd <= partitionEnd;
		}

		bool isExcluded(SINT64 position) const
		{
			return (position >= exclusionStart1 && position <= exclusionEnd1) ||
				(position >= exclusionStart2 && position <= exclusionEnd2);
		}

		bool moveToFramePosition(SINT64 position);

	private:
		thread_db* tdbb;
		const BaseBufferedStream* const stream;
		SINT64 partitionStart;
		SINT64 partitionEnd;
		SINT64 frameStart;
		SINT64 frameEnd;
		SINT64 exclusionStart1;
		SINT64 exclusionEnd1;
		SINT64 exclusionStart2;
		SINT64 exclusionEnd2;
		SINT64 savedPosition;
		bool moved = false;
	};

	// Length of the shared prefix, or count if all cached keys match.
	unsigned firstChangedKey(thread_db* tdbb, unsigned count,
		const impure_value* previous, const impure_value* current);

	template <typename ThisType, typename NextType>
	class BaseAggWinStream : public RecordStream
	{
	protected:
		enum State
		{
			STATE_EOF,			// We processed everything now process EOF
			STATE_FETCHED,		// Values are pending from a prior fetch
			STATE_GROUPING		// Entering EVL group before fetching the first record
		};

		struct Impure : public RecordSource::Impure
		{
			impure_value* groupValues;
			State state;
		};

		struct DummyAdjustFunctor
		{
			void operator ()(thread_db* /*tdbb*/, impure_value* /*target*/)
			{
			}
		};

	public:
		BaseAggWinStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
			const NestValueArray* group, MapNode* groupMap, bool oneRowWhenEmpty, NextType* next);

	public:
		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalOpen(thread_db* tdbb) const override;

		Impure* getImpure(Request* request) const
		{
			return request->getImpure<typename ThisType::Impure>(m_impure);
		}

		bool evaluateGroup(thread_db* tdbb) const
		{
			return evaluateGroup(tdbb, m_group, m_oneRowWhenEmpty);
		}

		bool evaluateGroup(thread_db* tdbb, const NestValueArray* group, bool oneRowWhenEmpty,
			unsigned* commonPrefix = nullptr) const;

		bool fetchRecord(thread_db* tdbb, Request* /*request*/) const
		{
			return m_next->getRecord(tdbb);
		}

		dsc* getGroupValue(thread_db* tdbb, Request* request, const ValueExprNode* node,
			unsigned /*index*/, dsc& /*temp*/) const
		{
			return EVL_expr(tdbb, request, node);
		}

		void aggInit(thread_db* tdbb, Request* request, const MapNode* map) const;
		bool aggPass(thread_db* tdbb, Request* request,
			const NestValueArray& sourceList, const NestValueArray& targetList) const;
		void aggExecute(thread_db* tdbb, Request* request,
			const NestValueArray& sourceList, const NestValueArray& targetList) const;
		void aggFinish(thread_db* tdbb, Request* request, const MapNode* map) const;

		// Cache the values of a group/order in the impure.
		template <typename AdjustFunctor>
		void cacheValues(thread_db* tdbb, Request* request,
			const NestValueArray* group, impure_value* values,
			AdjustFunctor adjustFunctor, unsigned start = 0) const
		{
			if (!group)
				return;

			for (unsigned index = start; index < group->getCount(); ++index)
			{
				impure_value* target = &values[index];
				dsc temp;
				const auto desc = static_cast<const ThisType*>(this)->getGroupValue(
					tdbb, request, (*group)[index], index, temp);

				if (!desc)
					target->vlu_desc.dsc_address = nullptr;
				else
				{
					EVL_make_value(tdbb, desc, target);
					adjustFunctor(tdbb, target);
				}
			}
		}

		int lookForChange(thread_db* tdbb, Request* request,
			const NestValueArray* group, const SortNode* sort, impure_value* values,
			unsigned* commonPrefix = nullptr) const;

	private:
		bool getNextRecord(thread_db* tdbb, Request* request) const;

	protected:
		NestConst<NextType> m_next;
		const NestValueArray* const m_group;
		NestConst<MapNode> m_groupMap;
		bool m_oneRowWhenEmpty;
	};

	class AggregatedStream final : public BaseAggWinStream<AggregatedStream, RecordSource>
	{
	public:
		AggregatedStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
			const NestValueArray* group, MapNode* map, RecordSource* next);

	public:
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	public:
		// Called by evaluateGroup for each record that belongs to the group being evaluated.
		void groupRecord(thread_db* /*tdbb*/, Request* /*request*/, bool /*first*/) const
		{
		}
	};

	// Key values are cached in physical grouping order. Output bindings and
	// grouping indicators always refer to logical key IDs.
	class GroupingOutput
	{
	public:
		static void emit(thread_db* tdbb, Record* record, const GroupingSetsDesc& grouping,
			unsigned occurrence, const impure_value* values, const UCHAR* positions);
	};

	// Both a single ROLLUP and a family of sort chains use the same
	// aggregate strategies and the same layout for DISTINCT arguments.
	struct GroupingAggregatePlan
	{
		enum class Strategy { ACCUMULATE, MERGE, DISTINCT };

		struct Aggregate
		{
			Strategy strategy;
			unsigned slot;	// independent state or buffered DISTINCT field
		};

		explicit GroupingAggregatePlan(MemoryPool& pool)
			: aggregates(pool), distinct(pool)
		{}

		bool build(thread_db* tdbb, CompilerScratch* csb, const GroupingSetsDesc& grouping,
			MapNode& map, const RseNode* input, bool mergeLevels);

		static void reserveField(dsc& desc, ULONG& length);
		bool fits(unsigned levels) const;

		unsigned stateCount() const
		{
			return aggregates.getCount() - distinct.getCount();
		}

		Firebird::Array<Aggregate> aggregates;
		Firebird::Array<unsigned> distinct;	// buffered field -> aggregate index
		const Format* distinctFormat = nullptr;
		unsigned mergeCount = 0;
		bool sharePartials = true;
		bool subqueryArguments = false;
	};

	// One execution of a chain. Level zero is the shortest requested
	// prefix, regardless of the order in which the plan stores the sets.
	class GroupingLevels
	{
		class DistinctBuffer;

	public:
		GroupingLevels(MemoryPool& pool, const GroupingAggregatePlan& plan, const MapNode& map,
			unsigned capacity);
		~GroupingLevels();

		unsigned count() const
		{
			return active;
		}

		bool firstCopy() const
		{
			return !emitted;
		}

		void openLevel();
		void closeLevel();
		AggregateState* current();
		void accumulate(thread_db* tdbb, Request* request,
			const SortedStream::SortMap::Item* items = nullptr, UCHAR* row = nullptr);
		void merge(thread_db* tdbb);
		void evaluateDistinct(thread_db* tdbb);
		bool emit(thread_db* tdbb, Record* record, unsigned copies);

	private:
		using Strategy = GroupingAggregatePlan::Strategy;

		const GroupingAggregatePlan& plan;
		const MapNode& map;
		const unsigned capacity;
		Firebird::AutoPtr<AggregateState, Firebird::ArrayDelete> states;
		Firebird::AutoPtr<DistinctBuffer> distinct;
		unsigned active = 0;
		unsigned emitted = 0;
	};

	// Full-key statistics shared by input costing and output cardinality.
	struct GroupingStatistics
	{
		double estimate(double rows) const;

		double indexedGroups = 0;
		double combinedBase = 0;		// largest contributor to a multi-index estimate
		bool unique = false;
		bool completeStats = false;
	};

	class GroupingSetsStream final : public BaseAggWinStream<GroupingSetsStream, RecordSource>
	{
		struct Partials;

	public:
		struct Step
		{
			USHORT occurrence;
			USHORT copies;
			USHORT parent;		// earlier step or MAX_USHORT for the input buffer
			UCHAR length;		// prefix length in the current chain
			bool chained : 1;	// share the preceding level's sort
			bool save : 1;		// a different chain needs this level
			bool lastChild : 1;
		};

		// Costs of producing the first, full-key chain. The remaining
		// chains consume the same partials regardless of this decision.
		struct Estimate
		{
			double rows = 0;
			double groups = 0;
			double sortCost = 0;
			double hashCost = 0;

			bool useHash() const
			{
				return hashCost > 0 && hashCost < sortCost;
			}
		};

		struct Graph : public GroupingAggregatePlan
		{
			Graph(MemoryPool& pool, const GroupingSetsDesc& desc, const MapNode& aMap)
				: GroupingAggregatePlan(pool), steps(pool), grouping(desc), map(aMap)
			{}

			unsigned chainEnd(unsigned first) const;
			void setOrder(SortNode& order, UCHAR* ends, unsigned first) const;
			void useIndex(const index_desc& index, unsigned first = 0);
			Estimate estimate(double rows, bool firstRows) const;

			Firebird::Array<Step> steps;
			const GroupingSetsDesc& grouping;
			const MapNode& map;
			const Format* format = nullptr;
			Estimate costs;
			GroupingStatistics statistics;
			unsigned hashCapacity = 0;
			unsigned hashBudget = 0;
			bool cube = false;
			unsigned orderedRoot = MAX_USHORT;	// step whose input is in index order
			unsigned roots = 0;
			unsigned chains = 0;
			unsigned maxLevels = 0;
			unsigned buffers = 0;
		};

		static Graph* makeGraph(thread_db* tdbb, CompilerScratch* csb,
			const GroupingSetsDesc& grouping, MapNode& map, const RseNode* input);

		struct Impure final : public BaseAggWinStream::Impure
		{
			NestValueArray* group;
			Sort* sort;
			Partials* partials;
			Record* sortRecord;
			ULONG payloadOffset;
			unsigned nextSet;
			UCHAR positions[MAX_UCHAR];
			UCHAR keyIds[MAX_UCHAR];
		};

		static GroupingSetsStream* compile(thread_db* tdbb, Optimizer* opt, StreamType stream,
			GroupingSetsDesc* grouping, MapNode* map, RseNode* rse);

		void close(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;
		bool fetchRecord(thread_db* tdbb, Request* request) const;
		dsc* getGroupValue(thread_db* tdbb, Request* request, const ValueExprNode* node,
			unsigned index, dsc& temp) const;

		void groupRecord(thread_db* tdbb, Request* request, bool first) const;

	protected:
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;

	private:
		GroupingSetsStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
			GroupingSetsDesc* grouping, MapNode* map, RecordSource* next,
			BufferedStream* buffer, const Graph* graph, double cardinality);

		void startChain(thread_db* tdbb, Request* request, Impure* impure) const;
		bool readInput(thread_db* tdbb, Impure* impure, FB_UINT64 position) const;
		void saveGroup(thread_db* tdbb, Impure* impure, RecordBuffer* target) const;
		void emitGroup(thread_db* tdbb, Impure* impure, Record* record) const;

		const GroupingSetsDesc& m_grouping;
		const Graph* const m_graph;
		const BufferedStream* const m_buffer;
		const Format* m_partialFormat = nullptr;
	};

	// Compilation only. Retain the matching index prefixes until the input
	// cardinality is known, independently of navigation and hash eligibility.
	class GroupingCardinality
	{
		using KeyMask = std::bitset<MAX_SORT_ITEMS>;

		struct Prefix
		{
			KeyMask keys;
			double groups;
			unsigned length;
			MetaId indexId;
		};

	public:
		explicit GroupingCardinality(const GroupingSetsDesc& desc, GroupingSetsStream::Graph* aGraph = nullptr)
			: graph(aGraph), grouping(desc), prefixes(desc.getPool())
		{}

		void considerIndexes(const index_desc* indexes, unsigned count, StreamType stream,
			const jrd_rel* relation, const Format* format);
		double estimate(double rows) const;

		GroupingSetsStream::Graph* const graph;
		GroupingStatistics statistics;

	private:
		const GroupingSetsDesc& grouping;
		Firebird::Array<Prefix> prefixes;
	};

	// A chain of nested sets, with one active state per distinct prefix and aggregate.
	class RollupStream final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			Sort* sort;
			GroupingLevels* levels;
			impure_value* keys;
			impure_value* pendingKeys;
			UCHAR* row;
			int common;		// number of shared keys, -1 at EOF
			bool pending;
			bool eof;
		};

	public:
		struct Level
		{
			USHORT occurrence;
			USHORT copies;
			UCHAR length;
		};

		struct Plan : public GroupingAggregatePlan
		{
			explicit Plan(MemoryPool& pool)
				: GroupingAggregatePlan(pool), levels(pool), positions(pool), sortMap(pool)
			{}

			Firebird::Array<Level> levels;		// shortest prefix first
			Firebird::Array<UCHAR> positions;	// logical key id -> physical position
			SortedStream::SortMap sortMap;
		};

		static Plan* makePlan(thread_db* tdbb, CompilerScratch* csb,
			GroupingSetsDesc* grouping, MapNode* map, const RseNode* input);
		static RollupStream* tryCompile(thread_db* tdbb, Optimizer* opt, StreamType stream,
			GroupingSetsDesc* grouping, MapNode* map, RseNode* rse);

		void close(thread_db* tdbb) const override;
		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;
		void markRecursive() override;
		void invalidateRecords(Request* request) const override;
		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;

	private:
		RollupStream(CompilerScratch* csb, StreamType stream, const GroupingSetsDesc& grouping,
			const MapNode& map, RecordSource* next, const Plan& plan, bool ordered, double cardinality);
		void prepareInput(thread_db* tdbb, Request* request, Impure* impure) const;
		bool fetch(thread_db* tdbb, Request* request, Impure* impure) const;
		void consume(thread_db* tdbb, Impure* impure) const;
		void emit(thread_db* tdbb, Impure* impure, Record* record) const;

		const GroupingSetsDesc& m_grouping;
		const MapNode& m_map;
		NestConst<RecordSource> m_next;
		const Plan& m_plan;
		const bool m_ordered;
	};

	class WindowedStream : public RecordSource
	{
	public:
		using Frame = WindowClause::Frame;
		using FrameExtent = WindowClause::FrameExtent;
		using Exclusion = WindowClause::Exclusion;

		class WindowStream final : public BaseAggWinStream<WindowStream, BaseBufferedStream>
		{
		private:
			struct AdjustFunctor
			{
				AdjustFunctor(const ArithmeticNode* aArithNode, const dsc* aOffsetDesc)
					: arithNode(aArithNode),
					  offsetDesc(aOffsetDesc)
				{
				}

				void operator ()(thread_db* tdbb, impure_value* target)
				{
					ArithmeticNode::add(tdbb, offsetDesc, &target->vlu_desc, target, arithNode->blrOp, false,
						arithNode->nodScale, arithNode->nodFlags);
				}

				const ArithmeticNode* arithNode;
				const dsc* offsetDesc;
			};

			struct Block
			{
				SINT64 startPosition;
				SINT64 endPosition;

				void invalidate()
				{
					startPosition = endPosition = MIN_SINT64;
				}

				bool isValid() const
				{
					return !(startPosition == MIN_SINT64 && endPosition == MIN_SINT64);
				}
			};

		public:
			struct Impure final : public BaseAggWinStream::Impure
			{
				impure_value* orderValues;
				SINT64 partitionPending, rangePending;
				Block partitionBlock, windowBlock;
				impure_value_ex startOffset, endOffset;

				// Positions where the scans for RANGE frame bounds with invariant offsets stopped in the
				// partition, for the frame start and end.
				SINT64 rangeScan[2];
				bool rangeScanCurrent[2];	// the last search found the bound at the current record

				// Peer group of the current record, for RANGE frames located per record and GROUPS frames.
				SINT64 peerGroupStart, peerGroupEnd;
				SINT64 groupIndex;		// index of the peer group of the current record in the partition

				// Peer groups where the searches for GROUPS frame bounds stopped, for the frame start and end.
				SINT64 groupScanIndex[2];
				SINT64 groupScanStart[2];

				// Exclusion blocks of the last window, for frames with exclusion.
				Block lastExclusion1, lastExclusion2;

				// Last positions of the peer groups of the partition, found when it is evaluated.
				// Bit n is set when the record at position peerBase + n ends its peer group.
				FB_UINT64* peerBits;
				ULONG peerCapacity;		// allocated words
				ULONG peerUsed;			// words that may have bits set
				SINT64 peerBase;
				bool peerOverflow;		// the partition is too big for the bitmap
			};

		public:
			WindowStream(thread_db* tdbb, CompilerScratch* csb, StreamType stream,
				const NestValueArray* group, BaseBufferedStream* next,
				SortNode* order, MapNode* windowMap,
				FrameExtent* frameExtent,
				Exclusion exclusion);

		public:
			void close(thread_db* tdbb) const override;

			void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

			void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
			bool isDependent(const StreamList& streams) const override;
			void nullRecords(thread_db* tdbb) const override;

			void groupRecord(thread_db* tdbb, Request* request, bool first) const;

		protected:
			void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
			void internalOpen(thread_db* tdbb) const override;
			bool internalGetRecord(thread_db* tdbb) const override;

			Impure* getImpure(Request* request) const
			{
				return request->getImpure<Impure>(m_impure);
			}

		private:
			void getFrameValue(thread_db* tdbb, Request* request,
				const Frame* frame, impure_value_ex* impureValue, bool* changed = nullptr) const;

			Block getPeerBlock(thread_db* tdbb, Request* request, Impure* impure,
				SINT64 position) const;
			void getExclusionBlocks(thread_db* tdbb, Request* request, Impure* impure,
				SINT64 position, Block* exclusion1, Block* exclusion2) const;
			bool isExcluded(SINT64 position, const Block& exclusion1, const Block& exclusion2) const;
			unsigned getIncludedBlocks(const Block& window, const Block& exclusion1, const Block& exclusion2,
				Block* included) const;

			bool reusesPeerFrame() const;
			SINT64 locateFrameRange(thread_db* tdbb, Request* request, Impure* impure,
				const Frame* frame, const dsc* offsetDesc, SINT64 position) const;
			SINT64 locateFrameGroups(thread_db* tdbb, Request* request, Impure* impure,
				const Frame* frame, const impure_value_ex* offsetValue, SINT64 position,
				bool startFrame) const;
			SINT64 locatePeerGroupEnd(thread_db* tdbb, Request* request, Impure* impure,
				SINT64 position) const;
			bool hasPeerBits(const Impure* impure) const;
			SINT64 getPeerBitsStart(const Impure* impure, SINT64 position) const;
			SINT64 getPeerBitsEnd(const Impure* impure, SINT64 position) const;
			void aggRemove(thread_db* tdbb, Request* request) const;

		private:
			NestConst<SortNode> m_order;
			const MapNode* m_windowMap;
			NestConst<FrameExtent> m_frameExtent;
			Firebird::Array<NestConst<ArithmeticNode> > m_arithNodes;
			NestValueArray m_aggSources, m_aggTargets;
			NestValueArray m_winPassSources, m_winPassTargets;
			Exclusion m_exclusion;
			UCHAR m_invariantOffsets;	// 0x1 | 0x2 bitmask
			bool m_needsFrame = false;	// some function depends on the frame
			bool m_usesPeerGroupEnd = false;	// peer group ends are found when evaluating the partition
			bool m_supportsAggRemove = false;	// all aggregate functions support aggRemove
			bool m_supportsExclusionRemove = false;	// excluded records may be removed from the aggregation
		};

	public:
		WindowedStream(thread_db* tdbb, Optimizer* opt,
			Firebird::ObjectsArray<WindowSourceNode::Window>& windows, RecordSource* next);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		NestConst<BufferedStream> m_next;
		NestConst<RecordSource> m_joinedStream;
	};

	// Abstract class for different implementations of buffered streams.
	class BaseBufferedStream : public RecordSource
	{
	public:
		BaseBufferedStream(CompilerScratch* csb)
			: RecordSource(csb)
		{}

		virtual void locate(thread_db* tdbb, FB_UINT64 position) const = 0;
		virtual FB_UINT64 getCount(thread_db* tdbb) const = 0;
		virtual FB_UINT64 getPosition(Request* request) const = 0;
	};

	class BufferedStream : public BaseBufferedStream
	{
		struct FieldMap
		{
			static const UCHAR REGULAR_FIELD = 1;
			static const UCHAR TRANSACTION_ID = 2;
			static const UCHAR DBKEY_NUMBER = 3;
			static const UCHAR DBKEY_VALID = 4;

			FieldMap() : map_stream(0), map_id(0), map_type(0)
			{}

			FieldMap(UCHAR type, StreamType stream, ULONG id)
				: map_stream(stream), map_id(id), map_type(type)
			{}

			StreamType map_stream;
			USHORT map_id;
			UCHAR map_type;
		};

	protected:
		struct Impure : public RecordSource::Impure
		{
			RecordBuffer* irsb_buffer;
			FB_UINT64 irsb_position;
		};

	public:
		BufferedStream(CompilerScratch* csb, RecordSource* next);
		BufferedStream(thread_db* tdbb, CompilerScratch* csb, RecordSource* next,
			NestValueArray* projection);

		const dsc& getProjectedDesc(unsigned index) const
		{
			return m_format->fmt_desc[m_projection[index]];
		}

		dsc* getProjectedValue(thread_db* tdbb, Request* request, unsigned index, dsc& temp) const;

		const Format* getPartialFormat() const
		{
			return m_partials ? m_format : nullptr;
		}

		const Record* getPartialRecord(Request* request) const;
		RecordBuffer* materialize(thread_db* tdbb) const;
		void mapRecord(thread_db* tdbb, Request* request, Record* record) const;

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

		void locate(thread_db* tdbb, FB_UINT64 position) const override;
		FB_UINT64 getCount(thread_db* tdbb) const override;

		FB_UINT64 getPosition(Request* request) const override
		{
			Impure* const impure = request->getImpure<Impure>(m_impure);
			return impure->irsb_position;
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

		BufferedStream(CompilerScratch* csb, RecordSource* next, const Format* partialFormat);

		NestConst<RecordSource> m_next;
		const Format* m_format;

	private:
		Firebird::HalfStaticArray<FieldMap, OPT_STATIC_ITEMS> m_map;
		Firebird::Array<USHORT> m_projection;
		NestValueArray m_expressions;
		const bool m_partials;
	};

	// Reduce the full grouping key before sorting a shared-state chain.
	class HashAggregateStream final : public BufferedStream
	{
	public:
		HashAggregateStream(thread_db* tdbb, CompilerScratch* csb, RecordSource* next,
			const Format* format, const NestValueArray& keys, const MapNode& map, unsigned budget);

		static unsigned getBudget(FB_UINT64 cache);
		static unsigned getCapacity(unsigned budget, unsigned keyLength, unsigned aggregates);

		static bool supportsKey(const dsc& desc);
		static bool equalKeys(thread_db* tdbb, const Record& row, const UCHAR* other);

	protected:
		bool internalGetRecord(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;

	private:
		class Table;
		void build(thread_db* tdbb, Request* request, RecordBuffer* buffer) const;
		unsigned makeKey(thread_db* tdbb, Request* request, Record& row, UCHAR* scratch) const;

		const NestValueArray& m_keys;
		const MapNode& m_map;
		Firebird::Array<USHORT> m_lengths;
		const unsigned m_budget;
		USHORT m_scratchLength = 0;
	};

	// Multiplexing (many -> one) access methods

	template <class Arg>
	class Join : public RecordSource
	{
	public:
		Join(CompilerScratch* csb, FB_SIZE_T count, JoinType joinType, BoolExprNode* boolean = nullptr)
			: RecordSource(csb), m_joinType(joinType), m_boolean(boolean),
			  m_args(csb->csb_pool, count)
		{
			fb_assert(!m_boolean || m_joinType == JoinType::OUTER);
		}

		void close(thread_db* tdbb) const override
		{
			for (const auto& arg : m_args)
				arg->close(tdbb);
		}

		bool refetchRecord(thread_db* /*tdbb*/) const override
		{
			return true;
		}

		WriteLockResult lockRecord(thread_db* tdbb) const override
		{
			if (m_joinType == JoinType::SEMI || m_joinType == JoinType::ANTI)
				return m_args.front()->lockRecord(tdbb);

			Firebird::status_exception::raise(Firebird::Arg::Gds(isc_record_lock_not_supp));
		}

		void markRecursive() override
		{
			for (auto& arg : m_args)
				arg->markRecursive();
		}

		void findUsedStreams(StreamList& streams, bool expandAll) const override
		{
			for (const auto& arg : m_args)
				arg->findUsedStreams(streams, expandAll);
		}

		bool isDependent(const StreamList& streams) const override
		{
			for (const auto& arg : m_args)
			{
				if (arg->isDependent(streams))
					return true;
			}

			return (m_boolean && m_boolean->containsAnyStream(streams));
		}

		void invalidateRecords(Request* request) const override
		{
			for (const auto& arg : m_args)
				arg->invalidateRecords(request);
		}

		void nullRecords(thread_db* tdbb) const override
		{
			for (const auto& arg : m_args)
				arg->nullRecords(tdbb);
		}

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override
		{
			for (const auto& arg : m_args)
			{
				if (arg != m_args.front())
					plan += ", ";

				arg->getLegacyPlan(tdbb, plan, level);
			}
		}

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override
		{
			if (recurse)
			{
				++level;

				for (const auto& arg : m_args)
					arg->getPlan(tdbb, planEntry.children.add(), level, recurse);
			}
		}

		const Firebird::string printType() const
		{
			switch (m_joinType)
			{
				case JoinType::INNER:
					return "(inner)";

				case JoinType::OUTER:
					return "(outer)";

				case JoinType::SEMI:
					return "(semi)";

				case JoinType::ANTI:
					return "(anti)";

				default:
					fb_assert(false);
			}

			return "";
		}

	protected:
		const JoinType m_joinType;
		const NestConst<BoolExprNode> m_boolean;
		Firebird::Array<NestConst<Arg>> m_args;
	};

	class NestedLoopJoin : public Join<RecordSource>
	{
	public:
		NestedLoopJoin(CompilerScratch* csb, JoinType joinType,
					   FB_SIZE_T count, RecordSource* const* args);
		NestedLoopJoin(CompilerScratch* csb, RecordSource* outer, RecordSource* inner,
					   BoolExprNode* boolean);

		void close(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		bool fetchRecord(thread_db*, FB_SIZE_T) const;
	};

	class FullOuterJoin : public Join<RecordSource>
	{
	public:
		FullOuterJoin(CompilerScratch* csb, RecordSource* arg1, RecordSource* arg2,
					  const StreamList& checkStreams);

		void close(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		const StreamList m_checkStreams;
	};

	class HashJoin final : public Join<RecordSource>
	{
		class HashTable;

		struct SubStream
		{
			union
			{
				RecordSource* source;
				BufferedStream* buffer;
			};

			NestValueArray* keys;
			ULONG* keyLengths;
			ULONG totalKeyLength;
		};

		struct Impure : public RecordSource::Impure
		{
			HashTable* irsb_hash_table;
			UCHAR* irsb_leader_buffer;
			ULONG irsb_leader_hash;
		};

	public:
		HashJoin(thread_db* tdbb, CompilerScratch* csb, JoinType joinType,
				 FB_SIZE_T count, RecordSource* const* args, NestValueArray* const* keys,
				 double selectivity = 0);
		HashJoin(thread_db* tdbb, CompilerScratch* csb,
				 BoolExprNode* boolean,
				 RecordSource* const* args, NestValueArray* const* keys,
				 double selectivity = 0);

		void close(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		static unsigned maxCapacity() noexcept;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		void init(thread_db* tdbb, CompilerScratch* csb, FB_SIZE_T count,
				  RecordSource* const* args, NestValueArray* const* keys,
				  double selectivity);
		ULONG computeHash(thread_db* tdbb, Request* request,
						  const SubStream& sub, UCHAR* buffer) const;
		bool fetchRecord(thread_db* tdbb, Impure* impure, FB_SIZE_T stream) const;

		SubStream m_leader;
		Firebird::Array<SubStream> m_subs;
	};

	class MergeJoin : public Join<SortedStream>
	{
		struct MergeFile
		{
			TempSpace* mfb_space;				// merge file uses SORT I/O routines
			ULONG mfb_equal_records;			// equality group cardinality
			ULONG mfb_record_size;				// matches sort map length
			ULONG mfb_current_block;			// current merge block in buffer
			ULONG mfb_block_size;				// merge block I/O size
			ULONG mfb_blocking_factor;			// merge equality records per block
			UCHAR* mfb_block_data;				// merge block I/O buffer
		};

		struct Impure : public RecordSource::Impure
		{
			// CVC: should this value exist for compatibility? It's not used.
			USHORT irsb_mrg_count;				// next stream in group
			struct irsb_mrg_repeat
			{
				SLONG irsb_mrg_equal;			// queue of equal records
				SLONG irsb_mrg_equal_end;		// end of the equal queue
				SLONG irsb_mrg_equal_current;	// last fetched record from equal queue
				SLONG irsb_mrg_last_fetched;	// first sort merge record of next group
				SSHORT irsb_mrg_order;			// logical merge order by substream
				MergeFile irsb_mrg_file;		// merge equivalence file
			} irsb_mrg_rpt[1];
		};

		static const FB_SIZE_T MERGE_BLOCK_SIZE = 65536;

	public:
		MergeJoin(CompilerScratch* csb, FB_SIZE_T count,
				  SortedStream* const* args,
				  const NestValueArray* const* keys);

		void close(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		int compare(thread_db* tdbb, const NestValueArray* node1,
			const NestValueArray* node2) const;
		UCHAR* getData(thread_db* tdbb, MergeFile* mfb, SLONG record) const;
		SLONG getRecordByIndex(thread_db* tdbb, FB_SIZE_T index) const;
		bool fetchRecord(thread_db* tdbb, FB_SIZE_T index) const;

		Firebird::Array<const NestValueArray*> m_keys;
	};

	class LocalTableStream final : public LocalTableScan
	{
	public:
		LocalTableStream(CompilerScratch* csb, StreamType stream, const DeclareLocalTableNode* table,
			bool outerDecl);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		using Impure = LocalTableScan::LocalImpure;

		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;
	};

	class Union final : public RecordStream
	{
		struct Impure : public RecordSource::Impure
		{
			USHORT irsb_count;
		};

	public:
		Union(CompilerScratch* csb, StreamType stream,
			  FB_SIZE_T argCount, RecordSource* const* args, NestConst<MapNode>* maps,
			  const StreamList& streams);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;
		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		Firebird::Array<NestConst<RecordSource> > m_args;
		Firebird::Array<NestConst<MapNode> > m_maps;
		StreamList m_streams;
	};

	class RecursiveStream final : public RecordStream
	{
		static const FB_SIZE_T MAX_RECURSE_LEVEL = 1024;

		enum Mode { ROOT, RECURSE };

		struct Impure: public RecordSource::Impure
		{
			USHORT irsb_level;
			Mode irsb_mode;
			UCHAR* irsb_stack;
			UCHAR* irsb_data;
		};

	public:
		RecursiveStream(CompilerScratch* csb, StreamType stream, StreamType mapStream,
					    RecordSource* root, RecordSource* inner,
					    const MapNode* rootMap, const MapNode* innerMap,
					    const StreamList& innerStreams,
					    ULONG saveOffset);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;
		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		void cleanupLevel(Request* request, Impure* impure) const;

		const StreamType m_mapStream;
		NestConst<RecordSource> m_root;
		NestConst<RecordSource> m_inner;
		const MapNode* const m_rootMap;
		const MapNode* const m_innerMap;
		StreamList m_innerStreams;
		const ULONG m_saveOffset;
		FB_SIZE_T m_saveSize;
	};

	class ConditionalStream : public RecordSource
	{
		struct Impure : public RecordSource::Impure
		{
			const RecordSource* irsb_next;
		};

	public:
		ConditionalStream(CompilerScratch* csb, RecordSource* first, RecordSource* second,
						  BoolExprNode* boolean);

		void close(thread_db* tdbb) const override;

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;

		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

		void markRecursive() override;
		void invalidateRecords(Request* request) const override;

		void findUsedStreams(StreamList& streams, bool expandAll = false) const override;
		bool isDependent(const StreamList& streams) const override;
		void nullRecords(thread_db* tdbb) const override;

	protected:
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		void internalOpen(thread_db* tdbb) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

	private:
		NestConst<RecordSource> m_first;
		NestConst<RecordSource> m_second;
		NestConst<BoolExprNode> const m_boolean;
	};

	class TableValueFunctionScan : public RecordStream
	{
	protected:
		struct Impure : public RecordSource::Impure
		{
			RecordBuffer* m_recordBuffer;
		};

	public:
		TableValueFunctionScan(CompilerScratch* csb, StreamType stream,
							   const Firebird::string& alias);

		bool refetchRecord(thread_db* tdbb) const override;
		WriteLockResult lockRecord(thread_db* tdbb) const override;
		void getLegacyPlan(thread_db* tdbb, Firebird::string& plan, unsigned level) const override;

	protected:
		bool internalGetRecord(thread_db* tdbb) const override;
		void assignParameter(thread_db* tdbb, dsc* fromDesc, const dsc* toDesc, SSHORT toId,
							 Record* record) const;

		virtual bool nextBuffer(thread_db* tdbb) const = 0;

		MetaName m_name;
		const Firebird::string m_alias;
	};

	class UnlistFunctionScan final : public TableValueFunctionScan
	{
		enum UnlistTypeItemIndex : unsigned
		{
			UNLIST_INDEX_STRING = 0,
			UNLIST_INDEX_SEPARATOR = 1,
			UNLIST_INDEX_LAST = 2
		};

		struct Impure final : public TableValueFunctionScan::Impure
		{
			blb* m_blob;
			Firebird::string* m_separatorStr;
			Firebird::string* m_resultStr;
		};

	public:
		UnlistFunctionScan(CompilerScratch* csb, StreamType stream, const Firebird::string& alias,
						   ValueListNode* list);

	protected:
		void close(thread_db* tdbb) const final;
		void internalOpen(thread_db* tdbb) const final;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const final;

		bool nextBuffer(thread_db* tdbb) const final;

	private:
		NestConst<ValueListNode> m_inputList;
	};

	class GenSeriesFunctionScan final : public TableValueFunctionScan
	{
		enum GenSeriesTypeItemIndex : UCHAR
		{
			GEN_SERIES_INDEX_START = 0,
			GEN_SERIES_INDEX_FINISH = 1,
			GEN_SERIES_INDEX_STEP = 2,
			GEN_SERIES_INDEX_LAST = 3
		};

		struct Impure final : public TableValueFunctionScan::Impure
		{
			impure_value m_start;
			impure_value m_finish;
			impure_value m_step;
			impure_value m_result;

			USHORT m_flags;
			SCHAR m_scale;
			SCHAR m_stepSign;
		};

	public:
		GenSeriesFunctionScan(CompilerScratch* csb, StreamType stream, const Firebird::string& alias,
						   ValueListNode* list);

	protected:
		void close(thread_db* tdbb) const override;
		void internalOpen(thread_db* tdbb) const override;
		void internalGetPlan(thread_db* tdbb, PlanEntry& planEntry, unsigned level, bool recurse) const override;
		bool internalGetRecord(thread_db* tdbb) const override;

		bool nextBuffer(thread_db* tdbb) const override;

	private:
		NestConst<ValueListNode> m_inputList;
	};

} // namespace

#endif // JRD_RECORD_SOURCE_H
