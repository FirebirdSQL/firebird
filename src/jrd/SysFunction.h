/*
 *	PROGRAM:	JRD System Functions
 *	MODULE:		SysFunctions.h
 *	DESCRIPTION:	System Functions
 *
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
 *  for the Firebird Open Source RDBMS project, based on work done
 *  in Yaffil by Oleg Loa <loa@mail.ru> and Alexey Karyakin <aleksey.karyakin@mail.ru>
 *
 *  Copyright (c) 2007 Adriano dos Santos Fernandes <adrianosf@uol.com.br>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 *    Oleg Loa <loa@mail.ru>
 *    Alexey Karyakin <aleksey.karyakin@mail.ru>
 *
 */

#ifndef JRD_SYSFUNCTION_H
#define JRD_SYSFUNCTION_H

#include "../jrd/MetaName.h"
#include "../jrd/DataTypeUtil.h"
#include "../dsql/Nodes.h"
#include "../common/dsc.h"

namespace Jrd
{
	class thread_db;
	struct impure_value;
}


class SysFunction
{
public:
	enum Flags : UCHAR
	{
		DETERMINISTIC = 1,
		CONSTANT = 2
	};

	typedef void (*SetParamsFunc)(DataTypeUtilBase* dataTypeUtil, const SysFunction* function, int, dsc**);
	typedef void (*MakeFunc)(DataTypeUtilBase* dataTypeUtil, const SysFunction* function, dsc*, int, const dsc**);
	typedef dsc* (*EvlFunc)(Jrd::thread_db*, const SysFunction* function,
		const Jrd::NestValueArray&, Jrd::impure_value*);

	// What a NULL argument does to the result. The optimizer needs the rule for a condition
	// above an outer join (SysFuncCallNode::ignoreNulls and possiblyUnknown).
	// An argument where NULL raises an error counts as an argument where NULL gives NULL.
	enum NullRule
	{
		NULL_RULE_ALL,		// NULL in any argument gives NULL
		NULL_RULE_FIRST,	// NULL in the first argument gives NULL, NULL in another can give a value
		NULL_RULE_NONE		// NULL in any argument can give a value
	};

	const char* name;
	int minArgCount;
	int maxArgCount;	// -1 for no limit
	UCHAR flags;
	SetParamsFunc setParamsFunc;
	MakeFunc makeFunc;
	EvlFunc evlFunc;
	void* misc;
	NullRule nullRule = NULL_RULE_ALL;

	static const SysFunction* lookup(const Jrd::MetaName& name);

	void checkArgsMismatch(int count) const;

	inline bool isDeterministic() const
	{
		return flags & DETERMINISTIC;
	}

	inline bool isConstant() const
	{
		return flags & CONSTANT;
	}

private:
	const static SysFunction functions[];
};


#endif	// JRD_SYSFUNCTION_H

