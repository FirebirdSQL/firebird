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
 *  The Original Code was created by Vasiliy Yashkov
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2025 Vasiliy Yashkov <vasiliy.yashkov13@gmail.com>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#ifndef JRD_FOREIGN_SERVER_H
#define JRD_FOREIGN_SERVER_H

#include "../common/utils_proto.h"
#include "../common/classes/ClumpletWriter.h"
#include "../jrd/jrd.h"
#include "../jrd/recsrc/RecordSource.h"
#include "../dsql/Nodes.h"
#include "../jrd/extds/IscDS.h"

// Foreign server option constants
const char* const FOREIGN_SERVER_PROVIDER			= "PROVIDER";
const char* const FOREIGN_SERVER_CONNECTION_STRING	= "CONNECTION_STRING";
const char* const FOREIGN_SERVER_USER				= "USER";
const char* const FOREIGN_SERVER_PASSWORD			= "PASSWORD";
const char* const FOREIGN_SERVER_ROLE				= "ROLE";
const char* const FOREIGN_SERVER_CHARSET			= "CHARSET";

// Foreign table option constants
const char* const FOREIGN_TABLE_SCHEMA_NAME			= "SCHEMA_NAME";
const char* const FOREIGN_TABLE_NAME				= "TABLE_NAME";

// Foreign table column option constants
const char* const FOREIGN_TABLE_COLUMN_NAME			= "COLUMN_NAME";
const char* const FOREIGN_TABLE_COLUMN_PK			= "PRIMARY_KEY";
// Marks the field as read-only. The value of this field is computed by a foreign server.
// Insert, update and delete operations are prohibited for this field.
const char* const FOREIGN_TABLE_COLUMN_READONLY		= "READONLY";

static const char* FOREIGN_GENERAL_OPTIONS[] =
{
	FOREIGN_SERVER_CONNECTION_STRING,
	FOREIGN_SERVER_USER,
	FOREIGN_SERVER_PASSWORD,
	FOREIGN_SERVER_ROLE
};

namespace Jrd
{
	bool getExternalValue(const Firebird::string& value, const ExternalValueType type, Firebird::string& output);

	Firebird::string getUniqueName(const MetaName& pUser, const MetaName& pServer);

	struct ForeignOption
	{
		ForeignOption(MemoryPool& p)
			: m_name(p),
			  m_value(p),
			  m_type(ExternalValueType::TYPE_STRING)
		{}

		ForeignOption(MemoryPool& p, const ForeignOption& o)
			: m_name(p, o.m_name),
			  m_value(p, o.m_value),
			  m_type(o.m_type)
		{}

		Firebird::string getActualValue() const
		{
			Firebird::string out;
			if (getExternalValue(m_value, m_type, out))
				return out;

			return m_value;
		}

		Firebird::MetaString m_name;
		Firebird::string m_value;
		ExternalValueType m_type;
	};

	typedef Firebird::FullPooledPair<Firebird::MetaString, ForeignOption> MetaStringOptionPair;

	class ForeignServer
	{
	public:
		explicit ForeignServer(MemoryPool& pool, const MetaName& aName, const MetaName& aPlugin,
			const MetaName& aSecurityClass)
			: name(pool, aName), plugin(pool, aPlugin), securityClass(pool, aSecurityClass), options(pool)
		{}

		void addOption(const MetaName& name, const Firebird::string& value, const ExternalValueType type);
		const Firebird::GenericMap<MetaStringOptionPair>& getOptions() const;

		const MetaName& getServerName() const
		{
			return name;
		}

		const MetaName& getPluginName() const
		{
			return plugin;
		}

		const MetaName& getSecurityClass() const
		{
			return securityClass;
		}

	private:
		const MetaName name;
		const MetaName plugin;
		const MetaName securityClass;
		Firebird::GenericMap<MetaStringOptionPair> options;
	};

	class ForeignTableStatement;
	class ForeignTableProvider;

	class ForeignTableConnection final : public EDS::IscConnection
	{
	public:
		void attach(thread_db* tdbb) override;

		// Test specified SQL feature flag
		bool testSqlFeature(info_sql_features value) const noexcept { return m_sqlFeatures[value]; }

	private:
		friend class ForeignTableProvider;

		explicit ForeignTableConnection(ForeignTableProvider& provider);

		void getProviderInfo(thread_db* tdbb);
		// Set specified SQL feature flag
		void setSqlFeature(info_sql_features value) { m_sqlFeatures[value] = true; }
		EDS::Statement* doCreateStatement() override;

		bool m_sqlFeatures[fb_feature_sql_max]{};
	};

	class ForeignTableProvider final : public EDS::FBProvider
	{
	public:
		explicit ForeignTableProvider(const char* prvName);

		ForeignTableConnection* createForeignConnection(thread_db* tdbb, const ForeignServer* server);
		static void makeOptionsString(const Firebird::GenericMap<MetaStringOptionPair>& optionsMap,
			Firebird::string& options);

	private:
		EDS::Connection* doCreateConnection() override;

		// Test if an option is general
		static bool isGenericOption(const MetaName& option);
	};

	class ForeignTableStatement final : public EDS::IscStatement
	{
	public:
		void setExternalParams(const Firebird::Array<dsc>* filterParams,
			const Firebird::Array<dsc>* orderParams);
		void openInternal(thread_db* tdbb, EDS::IscTransaction* transaction);
		void executeInternal(thread_db* tdbb, EDS::IscTransaction* transaction, record_param* org_rpb,
			record_param* new_rpb, bool usePrimaryKeys, const Firebird::SortedArray<int>* skippedOrgRpb = nullptr,
			const Firebird::SortedArray<int>* skippedNewRpb = nullptr);
		bool fetchInternal(thread_db* tdbb, Record* record);

	private:
		friend class ForeignTableConnection;

		explicit ForeignTableStatement(ForeignTableConnection& connection);

		void addRecordDescs(DescList& outDescs,
			Record* record,
			const Firebird::SortedArray<int>* skippedParameters = nullptr,
			const USHORT multiplier = 1);
		void setInParamsInternal(thread_db* tdbb,
			record_param* rpb,
			const USHORT offset,
			const Firebird::SortedArray<int>* skippedParameters = nullptr,
			const USHORT multiplier = 1);
		void setInParamsInternal(thread_db* tdbb);

		Firebird::Array<dsc> m_externalParams;
		Firebird::UCharBuffer m_externalParamsBuffer;
	};

	class ForeignTableInfo final
	{
	public:
		class ForeignField
		{
		public:
			explicit ForeignField(MemoryPool& pool)
				: name(pool),
				options(pool)
			{
			}

			MetaName name;
			Firebird::GenericMap<MetaStringOptionPair> options;
		};

		ForeignTableInfo(MemoryPool& pool, const jrd_rel* relation, ForeignServer* server);
		~ForeignTableInfo();

		void clearTableOptions();

		bool isTableOptionsLoaded() const noexcept
		{
			return m_tableOptionsLoaded;
		}

		void setTableOptionsLoaded() noexcept
		{
			m_tableOptionsLoaded = true;
		}

		void addTableOption(const MetaName& name, const Firebird::string& value,
			const ExternalValueType type);
		void addTableField(const MetaName& fieldName, const MetaName& optionName, const Firebird::string& value,
			const ExternalValueType type);

		const Firebird::string getOriginalTableName() const;
		const Firebird::string getOriginalFieldName(const MetaName& name) const;
		bool isFieldReadOnlyOrComputed(const jrd_fld* field) const;

		bool isPrimaryKey(const MetaName& name) const
		{
			return m_foreignPKNames.exist(name);
		}

		bool hasPrimaryKeys() const noexcept
		{
			return m_foreignPKNames.hasData();
		}

		const Firebird::SortedArray<MetaName>& getPrimaryKeys() const noexcept
		{
			return m_foreignPKNames;
		}

		const ForeignServer* getServer() const noexcept
		{
			return m_server;
		}

	private:
		MemoryPool& m_pool;
		const jrd_rel* m_relation;
		Firebird::AutoPtr<ForeignServer> m_server;

		Firebird::GenericMap<MetaStringOptionPair> m_tableOptions;
		Firebird::LeftPooledMap<Firebird::MetaString, ForeignField*> m_foreignFields;
		Firebird::SortedArray<MetaName> m_foreignPKNames;
		Firebird::SortedArray<MetaName> m_readOnlyNames;
		bool m_tableOptionsLoaded = false;
	};

	class ForeignTableAdapter
	{
	public:
		ForeignTableAdapter(thread_db* tdbb, const jrd_rel* relation,
			ForeignTableConnection* connection = nullptr);

		EDS::Statement* createStatement(record_param* org_rpb = nullptr, record_param* new_rpb = nullptr,
			const Firebird::string& filter = {}, const Firebird::string& order = {},
			const Firebird::Array<dsc>* filterParams = nullptr,
			const Firebird::Array<dsc>* orderParams = nullptr);
		void execute(EDS::Statement* statement, record_param* org_rpb = nullptr,
			record_param* new_rpb = nullptr);
		static bool fetch(thread_db* tdbb, EDS::Statement* statement, Record* record);
		bool testSqlFeature(info_sql_features value);

	private:
		void ensureConnect();
		void getSql(Firebird::string& sql, const Firebird::string& filter, const Firebird::string& order,
			record_param* org_rpb, record_param* new_rpb) const;
		Firebird::string getRelationFieldsSql(bool select) const;
		const Firebird::string getWhereClauseSql() const;
		void processRecord(Firebird::SortedArray<int>& outSkippedRpbIdx, record_param* rpb,
			bool isNewRecord = false);
		bool isFieldReadOnlyOrComputed(const jrd_fld* field) const;

		thread_db* m_tdbb;
		const jrd_rel* m_relation;
		const ForeignTableInfo* m_info;
		ForeignTableConnection* m_connection;
		Firebird::SortedArray<int> m_skippedNewRpbIdx;
		Firebird::SortedArray<int> m_skippedOrgRpbIdx;
	};
}

#endif // JRD_FOREIGN_SERVER_H
