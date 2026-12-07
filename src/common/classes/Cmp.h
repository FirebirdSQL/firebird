/*
 *	PROGRAM:	Client/Server Common Code
 *	MODULE:		Cmp.h
 *	DESCRIPTION:	Resulp of comparison (CVT_compare & related funcs)
 *
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.firebirdsql.org/en/initial-developer-s-public-license-version-1-0/
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  The Original Code was created by Alexander Peshkov
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2026 Alexander Peshkov <peshkoff@mail.ru>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 *
 *
 */

#ifndef CMP_H
#define CMP_H

#include "../common/StatusArg.h"
#include "../common/classes/ImplementHelper.h"

#include <utility>


namespace Firebird {

class Cmp
{
public:
	Cmp(int cmp) noexcept
		: comparison(cmp)
	{ }

	Cmp() noexcept				// Undefined state by default
		: errorCode(UndefState)
	{ }

	Cmp& operator=(const Cmp& from) = default;

	Cmp(const Cmp& from) noexcept
		: errorCode(from.errorCode), comparison(from.comparison)
	{ }

	Cmp& operator=(int cmp) noexcept
	{
		errorCode = 0;
		comparison = cmp;

		return *this;
	}

	Cmp operator-() const noexcept
	{
		Cmp neg(*this);
		neg.comparison = -comparison;

		return neg;
	}

public:
	// possible requests re Cmp state, may be ORed
	static inline constexpr int Undef =		0x1;
	static inline constexpr int Less =		0x2;
	static inline constexpr int Equal =		0x4;
	static inline constexpr int Greater =	0x8;

	// useful combo
	static inline constexpr int NotEq = Less | Greater;
	static inline constexpr int GrEq = Greater | Equal;
	static inline constexpr int LeEq = Less | Equal;
	static inline constexpr int Distinct = NotEq | Undef;

public:
	int getValue() const noexcept
	{
		return comparison;
	}

	void setError(ISC_STATUS code) noexcept
	{
		// gds error codes always fit into 32 bit
		errorCode = code;
		fb_assert(code == ISC_STATUS(errorCode));
	}

	// check Cmp state
	bool is(int flags) const noexcept
	{
		if (errorCode)
			return flags & Undef;	// ignore comparison - any request except UNDEF is false

		if ((comparison < 0) && (flags & Less))
			return true;
		if ((comparison == 0) && (flags & Equal))
			return true;
		if ((comparison > 0) && (flags & Greater))
			return true;

		return false;
	}

	// raise stored error if one was set
	void raise()
	{
		if (errorCode && errorCode != UndefState)
			Arg::Gds(errorCode).raise();
	}

private:
	static inline constexpr ULONG UndefState = 1u;

	ULONG errorCode = 0;
	int comparison = 0;
};

} // namespace Firebird

#endif // CMP_H
