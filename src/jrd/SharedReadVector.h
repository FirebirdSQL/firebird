/*
 *	PROGRAM:	Engine Code
 *	MODULE:		SharedReadVector.h
 *	DESCRIPTION:	Shared read here means that any thread
 *			can read from vector using HP to it's generation.
 *			Vector can be modified only in single thread,
 *			and it's caller's responsibility that modifying
 *			thread is single.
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
 *  The Original Code was created by Alexander Peshkov
 *  for the Firebird Open Source RDBMS project.
 *
 *  Copyright (c) 2021 Alexander Peshkov <peshkoff@mail.ru>
 *  and all contributors signed below.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 *
 *
 */

#ifndef JRD_SHAREDREADVECTOR_H
#define JRD_SHAREDREADVECTOR_H

#include "../jrd/HazardPtr.h"
#include "../common/classes/alloc.h"
#include "../common/classes/array.h"
#include "fb_blk.h"

#include <atomic>

namespace Jrd {

template <typename T, FB_SIZE_T CAP>
class SharedReadVector
{
public:
	class Generation : public HazardObject, public pool_alloc_rpt<T>
	{
	private:
		Generation(FB_SIZE_T size)
			: count(0), capacity(size)
		{ }

		// Count is published with a release store so that the data[] slots
		// made visible by it are visible to the reader as well; readers load
		// it with acquire. Only the single modifying thread stores it, and
		// that thread uses the relaxed wc() view for its own bookkeeping.
		std::atomic<FB_SIZE_T> count;
		FB_SIZE_T capacity;
		T data[1];

		// count as seen by the modifying thread
		FB_SIZE_T wc() const
		{
			return count.load(std::memory_order_relaxed);
		}

	public:
		static Generation* create(FB_SIZE_T cap)
		{
			auto* rc = FB_NEW_RPT(*getDefaultMemoryPool(), cap) Generation(cap);
#ifdef DEBUG_SHARED_VECTOR
			void srvAcc(void*);
			srvAcc(rc);
#endif // DEBUG_SHARED_VECTOR
			return rc;;
		}

		FB_SIZE_T getCount() const
		{
			return count.load(std::memory_order_acquire);
		}

		FB_SIZE_T getCapacity() const
		{
			return capacity;
		}

		T* begin()
		{
			return &data[0];
		}

		T* end()
		{
			return &data[getCount()];
		}

		const T& value(FB_SIZE_T i) const
		{
			fb_assert(i < getCount());
			return data[i];
		}

		T& value(FB_SIZE_T i)
		{
			fb_assert(i < getCount());
			return data[i];
		}

		bool hasSpace(FB_SIZE_T needs = 1) const
		{
			return wc() + needs <= capacity;
		}

		bool add(const T& value)
		{
			if (!hasSpace())
				return false;
			const FB_SIZE_T c = wc();
			data[c] = value;
			// don't update the count before the assignment due to possible
			// races with concurrent readers
			count.store(c + 1, std::memory_order_release);
			return true;
		}

		bool add(const Generation* from)
		{
			const FB_SIZE_T fromCount = from->getCount();
			if (!hasSpace(fromCount))
				return false;
			const FB_SIZE_T c = wc();
			memcpy(&data[c], from->data, fromCount * sizeof(T));
			count.store(c + fromCount, std::memory_order_release);
			return true;
		}

		T* addStart()
		{
			if (!hasSpace())
				return nullptr;
			return &data[wc()];
		}

		void addComplete()
		{
			count.store(wc() + 1, std::memory_order_release);
		}

		void truncate(const T& notValue)
		{
			FB_SIZE_T c = wc();
			while (c && data[c - 1] == notValue)
				c--;
			count.store(c, std::memory_order_release);
		}

		void clear()
		{
			count.store(0, std::memory_order_release);
		}

		void grow(const FB_SIZE_T newCount)
		{
			fb_assert(newCount <= capacity);
			const FB_SIZE_T c = wc();
			if (newCount > c)
			{
				memset(data + c, 0, sizeof(T) * (newCount - c));
				count.store(newCount, std::memory_order_release);
			}
		}

		// Grow to newCount and place value at index in a single step. The
		// enlarged count is stored last, so a reader that sees the new count
		// also sees the value: it can never observe a count covering a slot
		// that still reads zero. Index must be at or beyond the current count,
		// that is, the slot must not be visible to readers yet.
		void growWith(const FB_SIZE_T newCount, const FB_SIZE_T i, const T& value)
		{
			fb_assert(newCount <= capacity);
			const FB_SIZE_T c = wc();
			if (newCount > c)
			{
				memset(data + c, 0, sizeof(T) * (newCount - c));
				data[i] = value;
				count.store(newCount, std::memory_order_release);
			}
			else
				data[i] = value;
		}

		// Bulk form of the above: copy newCount elements and only then make
		// them visible. Slots beyond newCount keep their previous values.
		// Meant for a generation that is not visible to readers yet.
		void fillWith(const FB_SIZE_T newCount, const T* src)
		{
			fb_assert(newCount <= capacity);
			memcpy(data, src, sizeof(T) * newCount);
			if (newCount > wc())
				count.store(newCount, std::memory_order_release);
		}

		static void destroy(Generation* gen)
		{
			// delay delete - someone else may access it
#ifdef DEBUG_SHARED_VECTOR
			void srvDis(void*);
			srvDis(gen);
#endif // DEBUG_SHARED_VECTOR
			gen->retire();
		}
	};

	typedef HazardPtr<Generation> ReadAccessor;
	typedef Generation* WriteAccessor;

	SharedReadVector()
		: currentData(Generation::create(CAP))
	{ }

	WriteAccessor writeAccessor()
	{
		return currentData.load(std::memory_order_acquire);
	}

	ReadAccessor readAccessor() const
	{
		return HazardPtr<Generation>(currentData);
	}

	void grow(FB_SIZE_T const newSize, bool arrGrow)
	{
		// decide how much vector grows
		Generation* const oldGeneration = writeAccessor();
		FB_SIZE_T cap = oldGeneration->getCapacity();
		FB_SIZE_T doubleSize = oldGeneration->getCapacity() * 2;
		if (newSize > doubleSize)
			doubleSize = newSize;
		FB_SIZE_T singleSize = newSize ? newSize : doubleSize;

		if (cap >= singleSize)
		{
			// grow old generation inplace
			if (arrGrow)
				oldGeneration->grow(singleSize);
			return;
		}

		// create new generation and store it in the vector
		Generation* const newGeneration = Generation::create(doubleSize);
		newGeneration->add(oldGeneration);
		if (arrGrow)
			newGeneration->grow(singleSize);
		currentData.store(newGeneration, std::memory_order_release);

		// cleanup
		Generation::destroy(oldGeneration);
	}

	// Place value at index, growing the vector when needed, and publish the
	// enlarged count only after the value is in place. Unlike grow() followed
	// by an assignment, this never leaves a window where readers see a count
	// covering a slot that still reads zero.
	// Like any other mutator, must be called by the single modifying thread.
	void growAndSet(FB_SIZE_T index, const T& value)
	{
		Generation* const oldGeneration = writeAccessor();

		if (index < oldGeneration->getCount())
		{
			// The slot is already visible to readers, so update it in place:
			// a lock-free reader may read it while the store happens. The
			// element is a plain machine word, so a reader gets either the
			// old or the new value, never a torn one. Callers only take this
			// path to fill a slot they have just read as unset.
			oldGeneration->value(index) = value;
			return;
		}

		// same capacity policy as grow()
		const FB_SIZE_T newSize = index + 1;
		FB_SIZE_T doubleSize = oldGeneration->getCapacity() * 2;
		if (newSize > doubleSize)
			doubleSize = newSize;

		if (oldGeneration->getCapacity() >= newSize)
		{
			// grow old generation inplace, publishing the value with the count
			oldGeneration->growWith(newSize, index, value);
			return;
		}

		// create new generation, fill it, then publish it as a whole
		Generation* const newGeneration = Generation::create(doubleSize);
		newGeneration->add(oldGeneration);
		newGeneration->growWith(newSize, index, value);
		currentData.store(newGeneration, std::memory_order_release);

		// cleanup
		Generation::destroy(oldGeneration);
	}

	// Bulk form of growAndSet(): publish a list of count elements taken from
	// src. A fresh generation is always built and published with a single
	// release store, so nothing an already visible generation holds is
	// rewritten in place and lock-free readers never see a half-updated list.
	// Slots beyond count keep their previous values, so the vector never
	// shrinks; the capacity is only enlarged when count doesn't fit, so
	// repeated calls with the same count don't keep allocating more.
	//
	// Building a generation per call is what keeps the readers lock-free;
	// callers use this for a whole list at a time (scanning pages), not for
	// single elements -- use growAndSet() for those.
	void growAndFill(FB_SIZE_T count, const T* src)
	{
		Generation* const oldGeneration = writeAccessor();

		FB_SIZE_T capacity = oldGeneration->getCapacity();
		if (count > capacity)
		{
			capacity *= 2;
			if (count > capacity)
				capacity = count;
		}

		Generation* const newGeneration = Generation::create(capacity);
		newGeneration->add(oldGeneration);
		newGeneration->fillWith(count, src);
		currentData.store(newGeneration, std::memory_order_release);

		// cleanup
		Generation::destroy(oldGeneration);
	}

	~SharedReadVector()
	{
		Generation::destroy(currentData.load(std::memory_order_acquire));
	}

	void clear()
	{
		// expected to be called when going to destroy an object
		writeAccessor()->clear();
	}

	bool hasData()
	{
		return readAccessor()->getCount() != 0;
	}

private:
	std::atomic<Generation*> currentData;
};

} // namespace Jrd

#endif // JRD_SHAREDREADVECTOR_H
