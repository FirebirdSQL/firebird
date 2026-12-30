/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		blb.cpp
 *	DESCRIPTION:	Blob handler
 *
 * The contents of this file are subject to the Interbase Public
 * License Version 1.0 (the "License"); you may not use this file
 * except in compliance with the License. You may obtain a copy
 * of the License at http://www.Inprise.com/IPL.html
 *
 * Software distributed under the License is distributed on an
 * "AS IS" basis, WITHOUT WARRANTY OF ANY KIND, either express
 * or implied. See the License for the specific language governing
 * rights and limitations under the License.
 *
 * The Original Code was created by Inprise Corporation
 * and its predecessors. Portions created by Inprise Corporation are
 * Copyright (C) Inprise Corporation.
 *
 * All Rights Reserved.
 * Contributor(s): ______________________________________.
 *
 * 2001.6.23 Claudio Valderrama: move_from_string to accept assignments
 * from string to blob field. First use was to allow inserting a literal string
 * in a blob field without requiring an UDF.
 *
 * 2001.07.06 Sean Leyne - Code Cleanup, removed "#ifdef READONLY_DATABASE"
 *                         conditionals, as the engine now fully supports
 *                         readonly databases.
 *
 * 2002.10.28 Sean Leyne - Code cleanup, removed obsolete "MPEXL" port
 * 2002.10.28 Sean Leyne - Code cleanup, removed obsolete "DecOSF" port
 *
 * Adriano dos Santos Fernandes
 *
 */

#include "firebird.h"
#include "memory_routines.h"
#include <string.h>

#include "../jrd/jrd.h"
#include "../jrd/tra.h"
#include "../jrd/val.h"
#include "../jrd/exe.h"
#include "../jrd/req.h"
#include "../jrd/blb.h"
#include "../jrd/ods.h"
#include "../jrd/lls.h"
#include "iberror.h"
#include "../jrd/blob_filter.h"
#include "../common/sdl.h"
#include "../jrd/intl.h"
#include "../jrd/cch.h"
#include "../jrd/met.h"
#include "../common/gdsassert.h"
#include "../jrd/blb_proto.h"
#include "../jrd/blf_proto.h"
#include "../jrd/cch_proto.h"
#include "../jrd/dpm_proto.h"
#include "../jrd/err_proto.h"
#include "../jrd/evl_proto.h"
#include "../jrd/exe_proto.h"
#include "../jrd/filte_proto.h"
#include "../yvalve/gds_proto.h"
#include "../jrd/intl_proto.h"
#include "../jrd/jrd_proto.h"
#include "../jrd/met_proto.h"
#include "../jrd/mov_proto.h"
#include "../jrd/pag_proto.h"
#include "../jrd/scl_proto.h"
#include "../jrd/BulkInsert.h"
#include "../common/sdl_proto.h"
#include "../common/dsc_proto.h"
#include "../common/classes/array.h"
#include "../common/classes/VaryStr.h"
#include "../jrd/Statement.h"

using namespace Jrd;
using namespace Firebird;

typedef Ods::blob_page blob_page;

static ArrayField* alloc_array(jrd_tra*, Ods::InternalArrayDesc*);
static ISC_STATUS blob_filter(USHORT, BlobControl*);
static ArrayField* find_array(jrd_tra*, const bid*);
static BlobFilter* find_filter(thread_db*, SSHORT, SSHORT);
static void move_from_string(Jrd::thread_db*, const dsc*, dsc*, jrd_rel*, Record*, USHORT);
static void move_to_string(Jrd::thread_db*, dsc*, dsc*);
static void slice_callback(array_slice*, ULONG, dsc*);
static blb* store_array(thread_db*, jrd_tra*, bid*);

namespace {

// A helper class to track positions input buffer writing process
class DataModifyHelper
{
public:
	DataModifyHelper(const offset_t position, const void* buffer, const ULONG length,
		const USHORT dataPageSize)
		: m_newData(buffer), m_newLength(length),
		  m_dataPageSize(dataPageSize)
	{
		m_byteOffsetInPage = position % m_dataPageSize;
	}

	// Replace content on blob data page
	inline void replaceInPage(blob_page* page) noexcept
	{
		fb_assert(needWrite());

		UCHAR* data = reinterpret_cast<UCHAR*>(page->blp_page);
		const ULONG dataLength = std::min<ULONG>(m_dataPageSize - m_byteOffsetInPage, m_newLength - m_written);
		fb_assert(dataLength <= m_dataPageSize);

		memcpy(data + m_byteOffsetInPage, reinterpret_cast<const UCHAR*>(m_newData) + m_written, dataLength);
		m_written += dataLength;
		m_byteOffsetInPage = 0; // Offset only in the first page
	};

	inline bool needWrite() const noexcept
	{
		return m_written < m_newLength;
	}

	inline ULONG getWrittenLength() const noexcept
	{
		return m_written;
	}

private:
	const void* m_newData;
	const ULONG m_newLength;

	// Where to replace
	offset_t m_byteOffsetInPage = 0;
	const USHORT m_dataPageSize;

	ULONG m_written = 0;
};

// A helper class to track positions pages
class PageIterator
{
public:
	PageIterator(const ULONG pageId, const ULONG* blbPages, const FB_SIZE_T pagesCount)
		: m_pageId(pageId),
		  m_pagesId(blbPages),
		  m_numberOfPages(pagesCount)
	{ }

	PageIterator(const ULONG pageId, const vcl& blbPages)
		: m_pageId(pageId),
		  m_pagesId(blbPages.begin()),
		  m_numberOfPages(blbPages.count())
	{ }

	// Get blob pointer page ID (for blob level 2) or a blob data page (for blob level 1)
	inline ULONG getNextPageId() noexcept
	{
		return m_pagesId[m_pageId++];
	}

	inline bool hasPages() const noexcept
	{
		return m_pageId < m_numberOfPages;
	}

private:
	ULONG m_pageId = 0;
	const ULONG* m_pagesId = nullptr; // Data pages (for BLOB level 1) or pointer pages (for BLOB level 2)
	const ULONG m_numberOfPages = 0;
};

} // namespace

void blb::BLB_cancel(thread_db* tdbb)
{
/**************************************
 *
 *      b l b : : c a n c e l
 *
 **************************************
 *
 * Functional description
 *      Abort a blob operation.  If the blob is a partially created
 *      temporary blob, free up any allocated pages.  In any case,
 *      get rid of the blob block.
 *
 **************************************/

	SET_TDBB(tdbb);

	// Release filter control resources

	if (blb_flags & BLB_temporary)
	{
		if (!(blb_flags & BLB_closed))
			blb_transaction->tra_temp_blobs_count--;

		delete_blob(tdbb, 0);
	}

	destroy(true);
}


void blb::BLB_check_well_formed(Jrd::thread_db* tdbb, const dsc* desc)
{
/**************************************
 *
 *      b l b : : c h e c k _ w e l l _ f o r m e d
 *
 **************************************
 *
 * Functional description
 *      Check if a text BLOB is well formed.
 *
 **************************************/

	SET_TDBB(tdbb);

	// Need to verify this to work in database creation, as the charsets didn't exist yet.
	if (desc->getCharSet() == CS_NONE || desc->getCharSet() == CS_BINARY)
		return;

	CharSet* charSet = INTL_charset_lookup(tdbb, desc->getCharSet());

	if (!charSet->shouldCheckWellFormedness())
		return;

	HalfStaticArray<UCHAR, BUFFER_MEDIUM> buffer;
	ULONG pos = 0;

	while (!(blb_flags & BLB_eof))
	{
		const ULONG len = BLB_get_data(tdbb,
			buffer.getBuffer(buffer.getCapacity()) + pos, buffer.getCapacity() - pos, false);
		buffer.resize(pos + len);

		if (charSet->wellFormed(pos + len, buffer.begin(), &pos))
			pos = 0;
		else
		{
			if (pos == 0)
				status_exception::raise(Arg::Gds(isc_malformed_string));
			else
			{
				buffer.removeCount(0, pos);
				pos = buffer.getCount();
			}
		}
	}

	if (pos != 0)
		status_exception::raise(Arg::Gds(isc_malformed_string));
}


bool blb::BLB_close(thread_db* tdbb)
{
/**************************************
 *
 *      b l b : : c l o s e
 *
 **************************************
 *
 * Functional description
 *      Close a blob.  If the blob is open for retrieval, release the
 *      blob block.  If it's a temporary blob, flush out the last page
 *      (if necessary) in preparation for materialization.
 *      Return true if the blob was physically destroyed.
 *
 **************************************/

	SET_TDBB(tdbb);

	const bool alreadyClosed = (blb_flags & BLB_closed);

	// Release filter control resources

	if (blb_filter)
		BLF_close_blob(tdbb, &blb_filter);

	blb_flags &= ~BLB_close_on_read;
	blb_flags |= BLB_closed;

	if (!(blb_flags & BLB_temporary))
	{
		destroy(true);
		return true;
	}

	if (!alreadyClosed)
		blb_transaction->tra_temp_blobs_count--;

	if (blb_level == 0)
	{
		//Database* dbb = tdbb->getDatabase();

		blb_temp_size = blb_clump_size - blb_space_remaining;

		if (blb_temp_size > 0)
		{
			blb_temp_size += BLP_SIZE;
			TempSpace* const tempSpace = blb_transaction->getBlobSpace();

			blb_temp_offset = tempSpace->allocateSpace(blb_temp_size);
			tempSpace->write(blb_temp_offset, getBuffer(), blb_temp_size);
		}
	}
	else if (blb_level >= 1 && blb_space_remaining < blb_clump_size)
	{
		insert_page(tdbb);
	}

	freeBuffer();
	return false;
}


blb* blb::create(thread_db* tdbb, jrd_tra* transaction, bid* blob_id)
{
/**************************************
 *
 *      b l b : : c r e a t e
 *
 **************************************
 *
 * Functional description
 *      Create a shiney, new, empty blob.
 *
 **************************************/

	SET_TDBB(tdbb);
	return create2(tdbb, transaction, blob_id, 0, NULL);
}


blb* blb::create2(thread_db* tdbb,
				jrd_tra* transaction, bid* blob_id,
				USHORT bpb_length, const UCHAR* bpb,
				bool userBlob)
{
/**************************************
 *
 *      b l b : : c r e a t e 2
 *
 **************************************
 *
 * Functional description
 *      Create a shiney, new, empty blob.
 *      Basically blb::create() with BPB structure.
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	if constexpr (MAX_TEMP_BLOBS == 0) {
		// unlimited temp blobs
	}
	else if (transaction->tra_temp_blobs_count >= MAX_TEMP_BLOBS)
	{
		const Request* request = tdbb->getRequest();
		string info;

		if (userBlob)
		{
			Attachment* att = tdbb->getAttachment();
			info = "By user application";
			if (att->att_remote_process.hasData())
			{
				info += string(" (") + att->att_remote_process.c_str() + ")";
			}
		}
		else if (request)
		{
			const Statement* const statement = request->getStatement();
			if (statement && statement->sqlText)
				info = string("By query: ") + *statement->sqlText;

			string stack;
			if (EXE_get_stack_trace(request, stack))
			{
				info += "\n";
				info += stack;
			}
		}

		gds__log("Too many temporary blobs (%u allowed)\n%s", MAX_TEMP_BLOBS, info.c_str());

		ERR_post(Arg::Gds(isc_random) << Arg::Str("Too many temporary blobs"));
	}

	// Create a blob large enough to hold a single data page
	SSHORT from, to;
	SSHORT from_charset, to_charset;
	const SSHORT type = gds__parse_bpb2(bpb_length,
						   bpb,
						   &from,
						   &to,
						   reinterpret_cast<USHORT*>(&from_charset),	// safe - alignment not changed
						   reinterpret_cast<USHORT*>(&to_charset),		// safe - alignment not changed
						   NULL, NULL, NULL, NULL);

	blb* blob = allocate_blob(tdbb, transaction);

	if (userBlob)
		blob->blb_flags |= BLB_user;

	if (type & isc_bpb_type_stream)
		blob->blb_flags |= BLB_stream;

	if ((type & isc_bpb_storage_temp) || dbb->readOnly()) {
		blob->blb_pg_space_id = dbb->dbb_page_manager.getTempPageSpaceID(tdbb);
	}
	else {
		blob->blb_pg_space_id = DB_PAGE_SPACE;
	}

	blob->blb_sub_type = to;

	bool filter_required = false;
	BlobFilter* filter = NULL;
	if (to && from != to)
	{
		// ASF: filter_text is not supported for write operations
		if (!(from == 0 && to == isc_blob_text) &&
			!(to == isc_blob_text && to_charset == CS_BINARY))
		{
			filter = find_filter(tdbb, from, to);
			filter_required = true;
		}
	}
	else if (to == isc_blob_text && from_charset != to_charset)
	{
		if (from_charset == CS_dynamic)
			from_charset = tdbb->getCharSet();
		if (to_charset == CS_dynamic)
			to_charset = tdbb->getCharSet();

		if (to_charset != CS_NONE && from_charset != CS_NONE &&
			to_charset != CS_BINARY && from_charset != CS_BINARY &&
			from_charset != to_charset)
		{
			filter = find_filter(tdbb, from, to);
			filter_required = true;
		}
	}

	blob->blb_space_remaining = blob->blb_clump_size;
	blob->blb_flags |= BLB_temporary;
	blob->blb_transaction->tra_temp_blobs_count++;

	if (filter_required)
	{
		BLF_create_blob(tdbb,
						transaction,
						&blob->blb_filter,
						blob_id,
						bpb_length,
						bpb,
						blob_filter,
						filter);
		return blob;
	}

	// Set up for a "small" blob -- a blob that fits on an ordinary blob page

	blob_page* page = (blob_page*) blob->getBuffer();
	memset(page, 0, BLP_SIZE);	// initialize page header with NULLs
	page->blp_header.pag_type = pag_blob;
	blob->blb_segment = (UCHAR*) page->blp_page;

	// Bind non-user blob to the request

	Request* request = tdbb->getRequest();
	if (!userBlob && request)
	{
		transaction->tra_blobs->locate(blob->blb_temp_id);
		BlobIndex* current = &transaction->tra_blobs->current();

		Request* blob_request = request;
		while (blob_request->req_caller)
			blob_request = blob_request->req_caller;

		current->bli_request = blob_request;
		current->bli_request->req_blobs.add(blob->blb_temp_id);
	}

	// Format blob id and return blob handle

	blob_id->set_temporary(blob->blb_temp_id);

	return blob;
}


//
// This function makes linear stacks lookup. Therefore
// in case of big stacks garbage collection speed may become
// real problem. Stacks should be sorted before run?
// 2006.03.17 hvlad: it is sorted now
void BLB_garbage_collect(thread_db* tdbb,
						 RecordStack& going,
						 RecordStack& staying,
						 ULONG prior_page, jrd_rel* relation)
{
/**************************************
 *
 *      B L B _ g a r b a g e _ c o l l e c t
 *
 **************************************
 *
 * Functional description
 *      Garbage collect indices and blobs.  Garbage_collect is passed a
 *      stack of record blocks of records that are being deleted and a stack
 *      of records blocks of records that are staying.  Garbage_collect
 *      can be called from four operations:
 *
 *              VIO_backout     -- removing top record
 *              expunge         -- removing all versions of a record
 *              purge           -- removing all but top version of a record
 *              update_in_place -- replace the top level record.
 *
 *	hvlad: note that same blob_id can be reused by the staying record version
 *		in the different field than it was in going record. This is happening
 *		with 3 blob fields and update_in_place
 *
 **************************************/
	SET_TDBB(tdbb);

	fb_assert(prior_page > 0);
	RecordBitmap bmGoing;
	ULONG cntGoing = 0;

	// Loop thru records on the way out looking for blobs to garbage collect
	for (RecordStack::iterator stack1(going); stack1.hasData(); ++stack1)
	{
		Record* rec = stack1.object();
		if (!rec)
			continue;

		// Look for active blob records
		const Format* format = rec->getFormat();
		for (USHORT id = 0; id < format->fmt_count; id++)
		{
			DSC desc;
			if (DTYPE_IS_BLOB(format->fmt_desc[id].dsc_dtype) && EVL_field(0, rec, id, &desc))
			{
				const bid* blob = (bid*) desc.dsc_address;
				if (!blob->isEmpty())
				{
					if (blob->bid_internal.bid_relation_id == relation->getId())
					{
						const RecordNumber number = blob->get_permanent_number();
						bmGoing.set(number.getValue());
						cntGoing++;
					}
					else if (!(relation->getPermanent()->rel_flags & REL_temp_frame) ||
						blob->bid_internal.bid_relation_id)
					{
						// hvlad: blob_id in descriptor is not from our relation. Yes, it is
						// garbage in user data but we can handle it without bugcheck - just
						// ignore it. To be reconsider latter based on real user reports.
						// The same about staying blob few lines below
						gds__log("going blob (%ld:%ld) is not owned by relation (id = %d), ignored",
							blob->bid_quad.bid_quad_high, blob->bid_quad.bid_quad_low, relation->getId());
					}
				}
			}
		}
	}

	if (!cntGoing)
		return;

	// Make sure the blob doesn't stay in any record remaining
	for (RecordStack::iterator stack2(staying); stack2.hasData(); ++stack2)
	{
		Record* rec = stack2.object();
		if (!rec)
			continue;

		const Format* format = rec->getFormat();
		for (USHORT id = 0; id < format->fmt_count; id++)
		{
			DSC desc;
			if (DTYPE_IS_BLOB(format->fmt_desc[id].dsc_dtype) && EVL_field(0, rec, id, &desc))
			{
				const bid* blob = (bid*) desc.dsc_address;
				if (!blob->isEmpty())
				{
					if (blob->bid_internal.bid_relation_id == relation->getId())
					{
						const RecordNumber number = blob->get_permanent_number();
						if (bmGoing.test(number.getValue()))
						{
							bmGoing.clear(number.getValue());
							if (!--cntGoing)
								return;
						}
					}
					else if (!(relation->getPermanent()->rel_flags & REL_temp_frame) ||
						blob->bid_internal.bid_relation_id)
					{
						gds__log("staying blob (%ld:%ld) is not owned by relation (id = %d), ignored",
							blob->bid_quad.bid_quad_high, blob->bid_quad.bid_quad_low, relation->getId());
					}
				}
			}
		}
	}

	// Get rid of blob
	if (bmGoing.getFirst())
	{
		do {
			const FB_UINT64 id = bmGoing.current();

			bid blob;
			blob.set_permanent(relation->getId(), RecordNumber(id));

			blb::delete_blob_id(tdbb, &blob, prior_page, relation);
		} while (bmGoing.getNext());
	}
}


void BLB_gen_bpb(SSHORT source, SSHORT target, UCHAR sourceCharset, UCHAR targetCharset, UCharBuffer& bpb)
{
	bpb.resize(15);

	UCHAR* p = bpb.begin();
	*p++ = isc_bpb_version1;

	*p++ = isc_bpb_source_type;
	*p++ = 2;
	put_vax_short(p, source);
	p += 2;
	if (source == isc_blob_text)
	{
		*p++ = isc_bpb_source_interp;
		*p++ = 1;
		*p++ = sourceCharset;
	}

	*p++ = isc_bpb_target_type;
	*p++ = 2;
	put_vax_short(p, target);
	p += 2;
	if (target == isc_blob_text)
	{
		*p++ = isc_bpb_target_interp;
		*p++ = 1;
		*p++ = targetCharset;
	}
	fb_assert(static_cast<size_t>(p - bpb.begin()) <= bpb.getCount());

	// set the array count to the number of bytes we used
	bpb.shrink(p - bpb.begin());
}


void BLB_gen_bpb_from_descs(const dsc* fromDesc, const dsc* toDesc, UCharBuffer& bpb)
{
	BLB_gen_bpb(fromDesc->getBlobSubType(), toDesc->getBlobSubType(),
		fromDesc->getCharSet(), toDesc->getCharSet(), bpb);
}


blb* blb::get_array(thread_db* tdbb, jrd_tra* transaction, const bid* blob_id, BufferArrayDesc& desc)
{
/**************************************
 *
 *      b l b : : g e t _ a r r a y
 *
 **************************************
 *
 * Functional description
 *      Get array blob and array descriptor.
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);

	blb* blob = open2(tdbb, transaction, blob_id, 0, 0);

	if (blob->blb_length < sizeof(Ods::InternalArrayDesc))
	{
		blob->BLB_close(tdbb);
		IBERROR(193);			// msg 193 null or invalid array
	}

	blob->BLB_get_segment(tdbb, desc, sizeof(Ods::InternalArrayDesc));

	if (desc->iad_length < sizeof(Ods::InternalArrayDesc) ||
		desc->iad_length > BufferArrayDesc::CAPACITY ||
		desc->iad_length > blob->blb_length)
	{
		blob->BLB_close(tdbb);
		IBERROR(193);			// msg 193 null or invalid array
	}

	const USHORT n = desc->iad_length - sizeof(Ods::InternalArrayDesc);
	if (n) {
		blob->BLB_get_segment(tdbb, static_cast<char*>(desc) + sizeof(Ods::InternalArrayDesc), n);
	}

	return blob;
}


ULONG blb::BLB_get_data(thread_db* tdbb, UCHAR* buffer, SLONG length, bool close)
{
/**************************************
 *
 *      b l b : : g e t _ d a t a
 *
 **************************************
 *
 * Functional description
 *      Get a large hunk of data from a blob, which can then be
 *      closed (if close == true).  Return total number of bytes read.
 *      Don't worry about segment boundaries.
 *
 **************************************/
	SET_TDBB(tdbb);
	BLOB_PTR* p = buffer;

	while (length > 0)
	{
		// I have no idea why this limit is 32768 instead of 32767
		// 1994-August-12 David Schnepper
		USHORT n = (USHORT) MIN(length, (SLONG) 32768);
		n = BLB_get_segment(tdbb, p, n);
		p += n;
		length -= n;
		if ((blb_flags & BLB_eof) || (n == 0))
			break;
	}

	if (close)
		BLB_close(tdbb);

	return (ULONG)(p - buffer);
}


USHORT blb::BLB_get_segment(thread_db* tdbb, void* segment, USHORT buffer_length)
{
/**************************************
 *
 *      b l b : : g e t _ s e g m e n t
 *
 **************************************
 *
 * Functional description
 *      Get next segment or fragment from a blob.  Return the number
 *      of bytes returned.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();

	verifyReadable();

	JRD_reschedule(tdbb);

	// If we reached end of file, we're still there

	if (blb_flags & BLB_eof)
		return 0;

	if (blb_filter)
	{
		blb_fragment_size = 0;
		USHORT tmp_len = 0;
		const ISC_STATUS status =
			BLF_get_segment(tdbb, &blb_filter, &tmp_len, buffer_length, segment);

		switch (status)
		{
			case isc_segstr_eof:
				blb_flags |= BLB_eof;
				break;
			case isc_segment:
				blb_fragment_size = 1;
				break;
			default:
				fb_assert(status == 0);
		}

		return tmp_len;
	}

	// If there is a seek pending, handle it here

	USHORT seek = 0;

	if (blb_flags & BLB_seek)
	{
		if (blb_seek >= blb_length)
		{
			blb_flags |= BLB_eof;
			return 0;
		}
		const USHORT l = dbb->dbb_page_size - BLP_SIZE;
		blb_sequence = blb_seek / l;
		seek = (USHORT)(blb_seek % l);	// safe cast
		blb_flags &= ~BLB_seek;
		blb_fragment_size = 0;
		if (blb_level)
		{
			blb_space_remaining = 0;
			blb_segment = NULL;
		}
		else
		{
			blb_space_remaining = blb_length - seek;
			blb_segment = ((UCHAR*) ((blob_page*) getBuffer())->blp_page) + seek;
		}
	}

	if (!blb_space_remaining && blb_segment)
	{
		blb_flags |= BLB_eof;
		return 0;
	}

	// Figure out how much data is to be moved, move it, and if necessary,
	// advance to the next page.  The length is a function of segment
	// size (or fragment size), buffer size, and amount of data left in the blob.

	UCHAR* to = static_cast<UCHAR*>(segment);
	const BLOB_PTR* from = blb_segment;
	USHORT length = blb_space_remaining;
	bool active_page = false;
	fb_assert(blb_pg_space_id);
	WIN window(blb_pg_space_id, -1); // there was no initialization of win_page here.
	if (blb_flags & BLB_large_scan)
	{
		window.win_flags = WIN_large_scan;
		window.win_scans = 1;
	}

	while (true)
	{
		// If the blob is segmented, and this isn't a fragment, pick up
		// the length of the next segment.

		if (isSegmented() && !blb_fragment_size)
		{
			while (length < 2)
			{
				if (active_page)
				{
					if (window.win_flags & WIN_large_scan)
						CCH_RELEASE_TAIL(tdbb, &window);
					else
						CCH_RELEASE(tdbb, &window);
				}
				const blob_page* page = get_next_page(tdbb, &window);
				if (!page)
				{
					blb_flags |= BLB_eof;
					return 0;
				}
				from = (const UCHAR*) page->blp_page;
				length = page->blp_length;
				active_page = true;
			}

			UCHAR* p = (UCHAR*) &blb_fragment_size;
			*p++ = *from++;
			*p++ = *from++;
			length -= 2;
		}

		// Figure out how much data can be moved.  Then account for the space, and move the data

		USHORT l = MIN(buffer_length, length);

		if (isSegmented())
		{
			l = MIN(l, blb_fragment_size);
			blb_fragment_size -= l;
		}

		length -= l;
		buffer_length -= l;

		memcpy(to, from, l);

		to += l;
		from += l;

		// If we ran out of space in the data clump, and there is a next clump, get it.

		if (!length)
		{
			if (active_page)
			{
				if (window.win_flags & WIN_large_scan)
					CCH_RELEASE_TAIL(tdbb, &window);
				else
					CCH_RELEASE(tdbb, &window);
			}
			const blob_page* page = get_next_page(tdbb, &window);
			if (!page)
			{
				active_page = false;
				break;
			}
			from = reinterpret_cast<const UCHAR*>(page->blp_page) + seek;
			length = page->blp_length - seek;
			seek = 0;
			active_page = true;
		}

		// If either the buffer or the fragment is exhausted, we're done.

		if (!buffer_length || (isSegmented() && !blb_fragment_size))
			break;
	}

	if (active_page)
	{
		UCHAR* buffer = getBuffer();
		memcpy(buffer, from, length);
		from = buffer;

		if (window.win_flags & WIN_large_scan)
			CCH_RELEASE_TAIL(tdbb, &window);
		else
			CCH_RELEASE(tdbb, &window);
	}

	blb_segment = const_cast<UCHAR*>(from); // safe cast
	blb_space_remaining = length;
	length = to - static_cast<UCHAR*>(segment);
	blb_seek += length;

	// If this is a stream blob, fake fragment unless we're at the end

	if (!isSegmented())
	{
		// stream blob
		blb_fragment_size = (blb_seek == blb_length) ? 0 : 1;
	}

	return length;
}


SLONG blb::get_slice(thread_db* tdbb,
					jrd_tra* transaction,
					const bid* blob_id,
					const UCHAR* sdl,
					USHORT param_length,
					const UCHAR* param, SLONG slice_length, UCHAR* slice_addr)
{
/**************************************
 *
 *      b l b : : g e t _ s l i c e
 *
 **************************************
 *
 * Functional description
 *      Fetch a slice of an array.
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);
    //Database* database = GET_DBB();
	Jrd::ContextPoolHolder context(tdbb, transaction->tra_pool);

	// Checkout slice description language
	SLONG variables[64];
	sdl_info info;
	memcpy(variables, param, MIN(sizeof(variables), param_length));

	if (SDL_info(tdbb->tdbb_status_vector, sdl, &info, variables)) {
		ERR_punt();
	}

	BufferArrayDesc desc;
	blb* blob = get_array(tdbb, transaction, blob_id, desc);
	SLONG length = desc->iad_total_length;

	// Get someplace to put data

	UCharBuffer data_buffer;
	UCHAR* const data = data_buffer.getBuffer(desc->iad_total_length);

	// zero out memory, so that it does not have to be done for each element

	memset(data, 0, desc->iad_total_length);

	SLONG offset = 0;

	array_slice arg;

	// If we know something about the subscript bounds, prepare
	// to fetch only stuff we really care about

	if (info.sdl_info_dimensions)
	{
		const SLONG from = SDL_compute_subscript(tdbb->tdbb_status_vector, desc,
								  				 info.sdl_info_dimensions, info.sdl_info_lower);
		const SLONG to = SDL_compute_subscript(tdbb->tdbb_status_vector, desc,
								  			   info.sdl_info_dimensions, info.sdl_info_upper);
		if (from != -1 && to != -1)
		{
			if (from)
			{
				offset = from * desc->iad_element_length;
				blob->BLB_lseek(0, offset + (SLONG) desc->iad_length);
			}
			length = (to - from + 1) * desc->iad_element_length;
		}
	}

	length = blob->BLB_get_data(tdbb, data + offset, length) + offset;

	// Walk array
	arg.slice_desc = info.sdl_info_element;
	arg.slice_desc.dsc_address = slice_addr;
	arg.slice_end = slice_addr + slice_length;
	arg.slice_count = 0;
	arg.slice_element_length = info.sdl_info_element.dsc_length;
	arg.slice_direction = array_slice::slc_reading_array;	// fetching from array
	arg.slice_high_water = data + length;
	arg.slice_base = data + offset;

	ISC_STATUS status = SDL_walk(tdbb->tdbb_status_vector, sdl,
								 data, desc, variables, slice_callback, &arg);

	if (status) {
		ERR_punt();
	}

	return (SLONG) (arg.slice_count * arg.slice_element_length);
}


SLONG blb::BLB_lseek(USHORT mode, SLONG offset)
{
/**************************************
 *
 *      b l b : : l s e e k
 *
 **************************************
 *
 * Functional description
 *      Position a blob for direct access.  Seek is only defined for stream
 *      type blobs.
 *
 **************************************/

	if (isSegmented())
		ERR_post(Arg::Gds(isc_bad_segstr_type));

	SINT64 position = offset;

	if (mode == 1)
		position += static_cast<SINT64>(blb_seek);
	else if (mode == 2)
		position += static_cast<SINT64>(blb_length);

	setSeekPosition(position < 0 ? 0 : FB_UINT64(position));
	return static_cast<SLONG>(blb_seek);
}

void blb::setSeekPosition(const FB_UINT64 position)
{
	if (position > blb_length)
		blb_seek = blb_length;
	else
		blb_seek = position;

	blb_flags |= BLB_seek;
	blb_flags &= ~BLB_eof;
}


// This function can't take from_desc as const because it may call store_array,
// which in turn calls blb::create2 that writes in the blob id. Although the
// compiler allows to modify from_desc->dsc_address' contents when from_desc is
// constant, this is misleading so I didn't make the source descriptor constant.
void blb::move(thread_db* tdbb, dsc* from_desc, dsc* to_desc,
			   jrd_rel* relation, Record* record, USHORT fieldId, bool bulk)
{
/**************************************
 *
 *      b l b : : m o v e
 *
 **************************************
 *
 * Functional description
 *      Perform an assignment to a blob field or a blob descriptor.
 *      When assigning to a field, unless the blob is null,
 *      this requires that either a temporary blob be materialized or that
 *      a permanent blob be copied.  Note: it is illegal to have a blob
 *      field in a message.
 *
 **************************************/
	SET_TDBB(tdbb);

	if (to_desc->dsc_dtype == dtype_array)
	{
		// only array->array conversions are allowed
		if (from_desc->dsc_dtype != dtype_array && from_desc->dsc_dtype != dtype_quad)
		{
			ERR_post(Arg::Gds(isc_array_convert_error));
		}
	}
	else if (DTYPE_IS_BLOB_OR_QUAD(to_desc->dsc_dtype))
	{
		if (!DTYPE_IS_BLOB_OR_QUAD(from_desc->dsc_dtype))
		{
			// anything that can be copied into a string can be copied into a blob
			move_from_string(tdbb, from_desc, to_desc, relation, record, fieldId);
			return;
		}
	}
	else if (DTYPE_IS_BLOB_OR_QUAD(from_desc->dsc_dtype))
	{
		move_to_string(tdbb, from_desc, to_desc);
		return;
	}
	else
		fb_assert(false);

	// If the target node is a field, we need more work to do.

	// We should not materialize the blob if the destination field
	// stream (nod_union, for example) doesn't have a relation.
	const bool simpleMove = !relation;

	// Use local copy of source blob id to not change contents of from_desc in
	// a case when it points to materialized temporary blob (see below for
	// assignment to *source).
	bid srcBlobID = *(bid*) from_desc->dsc_address;
	bid* source = &srcBlobID;
	bid* destination = (bid*) to_desc->dsc_address;

	// If nothing changed, do nothing.  If it isn't broken, don't fix it.
	if (*source == *destination)
		return;

	const UCHAR fromCharSet = from_desc->getCharSet();
	const UCHAR toCharSet = to_desc->getCharSet();

	const bool needFilter =
		(from_desc->dsc_sub_type != isc_blob_untyped && to_desc->dsc_sub_type != isc_blob_untyped &&
			(from_desc->dsc_sub_type != to_desc->dsc_sub_type ||
		 		(from_desc->dsc_sub_type == isc_blob_text &&
					fromCharSet != toCharSet &&
					toCharSet != CS_NONE && toCharSet != CS_BINARY &&
					fromCharSet != CS_NONE && fromCharSet != CS_BINARY)));

	if (!needFilter && to_desc->isBlob() &&
        (fromCharSet == CS_NONE || fromCharSet == CS_BINARY) &&
        (toCharSet != CS_NONE && toCharSet != CS_BINARY))
	{
		AutoBlb blob(tdbb, blb::open(tdbb, tdbb->getTransaction(), source));
		blob.getBlb()->BLB_check_well_formed(tdbb, to_desc);
	}

	// If the target node is not a field, just copy the blob id and return.
	if (simpleMove)
	{
		// But if the sub_type or charset is different, create a new blob.
		if (DTYPE_IS_BLOB_OR_QUAD(from_desc->dsc_dtype) &&
			DTYPE_IS_BLOB_OR_QUAD(to_desc->dsc_dtype) &&
			needFilter)
		{
			UCharBuffer bpb;
			BLB_gen_bpb_from_descs(from_desc, to_desc, bpb);

			Database* dbb = tdbb->getDatabase();
			const ULONG pageSpace = dbb->readOnly() ?
				dbb->dbb_page_manager.getTempPageSpaceID(tdbb) : DB_PAGE_SPACE;

			copy_blob(tdbb, source, destination, bpb.getCount(), bpb.begin(), pageSpace);
		}
		else
			*destination = *source;

		return;
	}

	Request* request = tdbb->getRequest();

	if (relation->getPermanent()->isVirtual())
		ERR_post(Arg::Gds(isc_read_only));

	const auto relPages = relation->getPages(tdbb);

	// If either the source value is null or the blob id itself is null
	// (all zeros), then the blob is null.

	if (source->isEmpty())
	{
		record->setNull(fieldId);
		destination->clear();
		return;
	}

	record->clearNull(fieldId);
	jrd_tra* transaction = request ? request->req_transaction : tdbb->getTransaction();
	transaction = transaction->getOuter();

	// Declared LTT records live only in an execution frame, while their BLOB
	// values must be usable outside that frame. Keep the value as a transaction
	// temporary BLOB instead of storing a frame-scoped permanent ID.
	if (MetadataCache::isDeclaredLTT(relation->getId()))
	{
		bool directMove = false;

		if (!needFilter && !source->bid_internal.bid_relation_id &&
			transaction->tra_blobs->locate(source->bid_temp_id()))
		{
			const auto sourceIndex = &transaction->tra_blobs->current();

			if (!sourceIndex->bli_materialized)
			{
				const auto sourceBlob = sourceIndex->bli_blob_object;

				if (!sourceBlob || !(sourceBlob->blb_flags & BLB_closed))
				{
					if (sourceBlob && (sourceBlob->blb_flags & BLB_close_on_read))
						sourceBlob->BLB_close(tdbb);
					else
						ERR_post(Arg::Gds(isc_bad_segstr_id));
				}

				directMove = true;
			}
		}

		if (directMove)
			*destination = *source;
		else
		{
			UCharBuffer bpb;
			if (needFilter)
				BLB_gen_bpb_from_descs(from_desc, to_desc, bpb);

			const auto dbb = tdbb->getDatabase();
			const USHORT pageSpace = dbb->dbb_page_manager.getTempPageSpaceID(tdbb);
			blb* const blob = copy_blob(tdbb, source, destination,
				bpb.getCount(), bpb.begin(), pageSpace);

			blob->blb_flags |= BLB_dltt;
			blob->blb_sub_type = to_desc->getBlobSubType();
			blob->blb_charset = to_desc->getCharSet();
		}

		fb_assert(!destination->bid_internal.bid_relation_id);
		fb_assert(transaction);

		if (!transaction->tra_blobs->locate(destination->bid_temp_id()))
			BUGCHECK(305); // msg 305 Blobs accounting is inconsistent

		BlobIndex* const blobIndex = &transaction->tra_blobs->current();
		fb_assert(!blobIndex->bli_materialized);
		fb_assert(blobIndex->bli_blob_object);

		return;
	}

	// If the target is a view, this must be from a view update trigger.
	// Just pass the blob id thru.

	if (relation->isView())
	{
		// But if the sub_type or charset is different, create a new blob.
		if (DTYPE_IS_BLOB_OR_QUAD(from_desc->dsc_dtype) &&
			DTYPE_IS_BLOB_OR_QUAD(to_desc->dsc_dtype) &&
			needFilter)
		{
			UCharBuffer bpb;
			BLB_gen_bpb_from_descs(from_desc, to_desc, bpb);

			Database* dbb = tdbb->getDatabase();
			const ULONG pageSpace = dbb->readOnly() ?
				dbb->dbb_page_manager.getTempPageSpaceID(tdbb) : DB_PAGE_SPACE;

			copy_blob(tdbb, source, destination, bpb.getCount(), bpb.begin(), pageSpace);
		}
		else
			*destination = *source;

		return;
	}

	// If the source is a permanent blob, then the blob must be copied.
	// Otherwise find the temporary blob referenced.

	ArrayField* array = NULL;
	BlobIndex* blobIndex;
	blb* blob = NULL;
	bool materialized_blob; // Set if we materialized temporary blob in this routine

	UCharBuffer bpb;
	if (needFilter)
		BLB_gen_bpb_from_descs(from_desc, to_desc, bpb);

	while (true)
	{
		materialized_blob = false;
		blobIndex = NULL;
		if (source->bid_internal.bid_relation_id || needFilter)
		{
			blob = copy_blob(tdbb, source, destination,
							 bpb.getCount(), bpb.begin(), relPages->getPageSpaceId());
		}
		else if ((to_desc->dsc_dtype == dtype_array) && (array = find_array(transaction, source)) &&
			(blob = store_array(tdbb, transaction, source)))
		{
			materialized_blob = true;
		}
		else
		{
			if (transaction->tra_blobs->locate(source->bid_temp_id()))
			{
				blobIndex = &transaction->tra_blobs->current();

				if (blobIndex->bli_materialized)
				{
					/*** ASF: This sanity check is not correct for EXECUTE STATEMENT. See CORE-4752.
					if (blobIndex->bli_request)
					{
						// Walk through call stack looking if our BLOB is
						// owned by somebody from our call chain
						Request* temp_req = request;
						do {
							if (blobIndex->bli_request == temp_req)
								break;
							temp_req = temp_req->req_caller;
						} while (temp_req);

						if (!temp_req)
						{
							// Trying to use temporary id of materialized blob from another request
							ERR_post(Arg::Gds(isc_bad_segstr_id));
						}
					}
					***/

					*source = blobIndex->bli_blob_id;
					continue;
				}

				materialized_blob = true;
				blob = blobIndex->bli_blob_object;

				if (!blob || !(blob->blb_flags & BLB_closed))
				{
					if (blob && (blob->blb_flags & BLB_close_on_read))
						blob->BLB_close(tdbb);
					else
						ERR_post(Arg::Gds(isc_bad_segstr_id));
				}

				if (blob->blb_level && (blob->blb_pg_space_id != relPages->getPageSpaceId()))
				{
					const ULONG oldTempID = blob->blb_temp_id;
					blb* newBlob = copy_blob(tdbb, source, destination,
						bpb.getCount(), bpb.begin(), relPages->getPageSpaceId());

					transaction->tra_blobs->locate(newBlob->blb_temp_id);
					BlobIndex* newBlobIndex = &transaction->tra_blobs->current();

					transaction->tra_blobs->locate(oldTempID);
					blobIndex = &transaction->tra_blobs->current();

					newBlobIndex->bli_blob_object = blob;
					blobIndex->bli_blob_object = newBlob;

					blob->blb_temp_id = newBlob->blb_temp_id;
					newBlob->blb_temp_id = oldTempID;

					blob->BLB_cancel(tdbb);
					blob = newBlob;

					transaction->tra_blobs->locate(blob->blb_temp_id);
					blobIndex = &transaction->tra_blobs->current();
				}
			}
		}

		if (!blob || !(blob->blb_flags & BLB_closed))
		{
			ERR_post(Arg::Gds(isc_bad_segstr_id));
		}

		break;
	}

	blob->blb_sub_type = to_desc->getBlobSubType();
	blob->blb_charset = to_desc->getCharSet();
#ifdef CHECK_BLOB_FIELD_ACCESS_FOR_SELECT
	blob->blb_fld_id = fieldId;
#endif
	BulkInsert* bulkInsert = bulk ? transaction->getBulkInsert(tdbb, relation, false) : nullptr;

	if (bulkInsert)
		destination->set_permanent(relation->getId(), bulkInsert->putBlob(tdbb, blob, record));
	else
		destination->set_permanent(relation->getId(), DPM_store_blob(tdbb, blob, relation, record));

	// This is the only place in the engine where blobs are materialized
	// If new places appear code below should transform to common sub-routine
	if (materialized_blob)
	{
		// hvlad: we have possible thread switch in DPM_store_blob above and somebody
		// can modify transaction->tra_blobs therefore we must update our blobIndex
		if (!transaction->tra_blobs->locate(blob->blb_temp_id))
		{
			// If we didn't find materialized blob in transaction blob index it
			// means memory structures are inconsistent and crash is appropriate
			BUGCHECK(305); // msg 305 Blobs accounting is inconsistent
		}
		blobIndex = &transaction->tra_blobs->current();

		blobIndex->bli_materialized = true;
		blobIndex->bli_blob_id = *destination;

		if (request)
		{
			// Assign temporary BLOB ownership to top-level request if it is not assigned yet
			Request* own_request;
			if (blobIndex->bli_request) {
				own_request = blobIndex->bli_request;
			}
			else
			{
				own_request = request;
				while (own_request->req_caller)
					own_request = own_request->req_caller;
				blobIndex->bli_request = own_request;
				own_request->req_blobs.add(blob->blb_temp_id);
			}
			// Not sure that this ownership is entirely correct for arrays, but
			// even if I make mistake here widening array lifetime this should not hurt much
			if (array)
				array->arr_request = own_request;
		}
		else if (array)
		{
			// Direct-VIO burp path (no request exists). The array payload has
			// already been copied into the blob by store_array and the blob
			// stored above, so the ArrayField is no longer needed. Release it
			// immediately to keep memory bounded to the current batch instead
			// of accumulating full array buffers until transaction end (the
			// request-owned path releases at request end; here there is no
			// request, so without this the 1MB message-batch limit would not
			// bound engine allocations).
			release_array(array);
			array = nullptr;
		}
	}

	const bool purgeBlob = !materialized_blob ||
		((transaction->tra_flags & TRA_auto_release_temp_blobid) && (blob->blb_flags & BLB_user));
	blob->destroy(purgeBlob);
}


blb* blb::open(thread_db* tdbb, jrd_tra* transaction, const bid* blob_id)
{
/**************************************
 *
 *      b l b : : o p e n
 *
 **************************************
 *
 * Functional description
 *      Open an existing blob.
 *
 **************************************/

	SET_TDBB(tdbb);
	return open2(tdbb, transaction, blob_id, 0, 0);
}


blb* blb::open2(thread_db* tdbb,
			  jrd_tra* transaction, const bid* blob_id,
			  USHORT bpb_length, const UCHAR* bpb,
			  bool external_call)
{
/**************************************
 *
 *      b l b : : o p e n 2
 *
 **************************************
 *
 * Functional description
 *      Open an existing blob.
 *      Basically blb::open() with BPB structure.
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();

	// Use local copy of input blob id to not change contents of *blob_id in a
	// case when it points to materialized temporary blob.
	bid blobId = *blob_id;

	// Handle filter case
	SSHORT from, to;
	SSHORT from_charset, to_charset;
	bool from_type_specified;
	bool from_charset_specified;
	bool to_type_specified;
	bool to_charset_specified;

	gds__parse_bpb2(bpb_length,
					bpb,
					&from,
					&to,
					reinterpret_cast<USHORT*>(&from_charset),	// safe - alignment not changed
					reinterpret_cast<USHORT*>(&to_charset),		// safe - alignment not changed
					&from_type_specified, &from_charset_specified,
					&to_type_specified, &to_charset_specified);

	blb* const blob = allocate_blob(tdbb, transaction);

	bool try_relations = false;
	BlobIndex* current = NULL;

	if (!blobId.bid_internal.bid_relation_id)
	{
		if (blobId.isEmpty())
			blob->blb_flags |= BLB_eof;
		else
		{
			/* Note: Prior to 1991, we would immediately report bad_segstr_id here,
			 * but then we decided to allow a newly created blob to be opened,
			 * leaving the possibility of receiving a garbage blob ID from
			 * the application.
			 * The following does some checks to try and protect ourselves
			 * better.  94-Jan-07 Daves.
			 */

			// Search the index of transaction blobs for a match
			blb* new_blob = NULL;
			if (transaction->tra_blobs->locate(blobId.bid_temp_id()))
			{
				current = &transaction->tra_blobs->current();
				if (!current->bli_materialized)
					new_blob = current->bli_blob_object;
				else
					blobId = current->bli_blob_id;
			}

			if (!current || !current->bli_materialized)
			{
				if (!new_blob || !(new_blob->blb_flags & BLB_temporary) ||
					!(new_blob->blb_flags & BLB_closed))
				{
					if (new_blob && (new_blob->blb_flags & BLB_close_on_read))
						new_blob->BLB_close(tdbb);
					else
						ERR_post(Arg::Gds(isc_bad_segstr_id));
				}

				blob->blb_lead_page = new_blob->blb_lead_page;
				blob->blb_max_sequence = new_blob->blb_max_sequence;
				blob->blb_count = new_blob->blb_count;
				blob->blb_length = new_blob->blb_length;
				blob->blb_max_segment = new_blob->blb_max_segment;
				blob->blb_level = new_blob->blb_level;
				blob->blb_flags = new_blob->blb_flags & BLB_stream;
				blob->blb_pg_space_id = new_blob->blb_pg_space_id;

				if (new_blob->blb_temp_size > 0)
				{
					transaction->getBlobSpace()->read(new_blob->blb_temp_offset,
						blob->getBuffer(), new_blob->blb_temp_size);
				}

				const vcl* pages = new_blob->blb_pages;
				if (pages)
				{
					vcl* new_pages = vcl::newVector(*transaction->tra_pool, *pages);
					blob->blb_pages = new_pages;
				}

				if (blob->blb_level == 0)
				{
					blob->blb_space_remaining =
						new_blob->blb_clump_size - new_blob->blb_space_remaining;
					blob->blb_segment =
						(UCHAR*) ((blob_page*) blob->getBuffer())->blp_page;
				}
			}
			else
				try_relations = true;
		}
	}
	else
		try_relations = true;

	if (try_relations)
	{
		// Ordinarily, we call with AUTOCREATE set to get the relation by id.
		// However, since the blob id must be considered suspect, this is
		// not a good idea.  On the other hand, if we don't already
		// know about the relation, the blob id has got to be invalid
		// anyway.

		blob->blb_relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, blobId.bid_internal.bid_relation_id, 0);
		if (!blob->blb_relation)
			ERR_post(Arg::Gds(isc_bad_segstr_id));

		blob->blb_pg_space_id = blob->blb_relation->getPages(tdbb)->getPageSpaceId();
		DPM_get_blob(tdbb, blob, blob->blb_relation, blobId.get_permanent_number(), false, 0);

#ifdef CHECK_BLOB_FIELD_ACCESS_FOR_SELECT
		if (!relation->isSystem() && blob->blb_fld_id < relation->rel_fields->count())
		{
			jrd_fld* fld = (*blob->blb_relation->rel_fields)[blob->blb_fld_id];
			transaction->checkBlob(tdbb, &blobId, fld, true);
		}
#endif

		// If the blob is known to be damaged, ignore it.

		if (blob->blb_flags & BLB_damaged)
		{
			if (!(dbb->dbb_flags & DBB_damaged))
				IBERROR(194);	// msg 194 blob not found

			blob->blb_flags |= BLB_eof;
			blob->blb_count = 0;
			blob->blb_max_segment = 0;
			blob->blb_length = 0;
			return blob;
		}

		// Get first data page in anticipation of reading.

		if (blob->blb_level == 0)
			blob->blb_segment = (UCHAR*) ((blob_page*) blob->getBuffer())->blp_page;
	}

	UCharBuffer new_bpb;

	if (external_call)
	{
		if (!from_type_specified)
			from = blob->blb_sub_type;
		if (!from_charset_specified)
			from_charset = blob->blb_charset;

		if (from == isc_blob_text)
		{
			if (!to_type_specified)
				to = isc_blob_text;
			// Source is either a temporary BLOB already created by data coercion logic
			// or a permanent blob which ID was delivered to client "as is" i.e. data coercion is not needed.
			// In either case it is already in needed character set and further filtering is not needed
			if (!to_charset_specified)
				to_charset = blob->blb_charset;
		}

		BLB_gen_bpb(from, to, from_charset, to_charset, new_bpb);
		bpb = new_bpb.begin();
		bpb_length = new_bpb.getCount();
	}

	//blob->blb_target_interp = to_charset;
	//blob->blb_source_interp = from_charset;

	BlobFilter* filter = NULL;
	bool filter_required = false;
	if (to && from != to)
	{
		if (!(to == isc_blob_text && to_charset == CS_BINARY))
		{
			filter = find_filter(tdbb, from, to);
			filter_required = true;
		}
	}
	else if (to == isc_blob_text && from_charset != to_charset)
	{
		if (from_charset == CS_dynamic)
			from_charset = tdbb->getCharSet();
		if (to_charset == CS_dynamic)
			to_charset = tdbb->getCharSet();

		if (to_charset != CS_NONE && from_charset != CS_NONE &&
			to_charset != CS_BINARY && from_charset != CS_BINARY &&
			from_charset != to_charset)
		{
			filter = find_filter(tdbb, from, to);
			filter_required = true;
		}
	}

	if (filter_required)
	{
		BlobControl* control = 0;
		BLF_open_blob(tdbb, transaction, &control, blob_id, bpb_length, bpb, blob_filter, filter);
		blob->blb_filter = control;
		blob->blb_max_segment = control->ctl_max_segment;
		blob->blb_count = control->ctl_number_segments;
		blob->blb_length = control->ctl_total_length;
		return blob;
	}

	return blob;
}


void blb::BLB_put_data(thread_db* tdbb, const UCHAR* buffer, SLONG length)
{
/**************************************
 *
 *      b l b : : p u t _ d a t a
 *
 **************************************
 *
 * Functional description
 *      Write data to a blob.
 *      Don't worry about segment boundaries.
 *
 **************************************/
	SET_TDBB(tdbb);
	if (length < 0)
		return;

	// Apply the seek to the whole write before splitting any append into segments.
	if (blb_flags & BLB_seek)
	{
		verifyModifiable();
		blb_flags &= ~BLB_seek;

		const auto overwritten = overwriteData(tdbb, blb_seek, buffer, length);
		if (overwritten == static_cast<FB_SIZE_T>(length))
			return;

		buffer += overwritten;
		length -= static_cast<SLONG>(overwritten);
		// Continue and append the rest
	}

	appendData(tdbb, buffer, length);
}

void blb::appendData(thread_db* tdbb, const UCHAR* buffer, FB_SIZE_T length)
{
	fb_assert(!(blb_flags & BLB_seek));

	while (length > 0)
	{
		// ASF: the comment below was copied from BLB_get_data
		// I have no idea why this limit is 32768 instead of 32767
		// 1994-August-12 David Schnepper
		const USHORT n = (USHORT) MIN(length, (SLONG) 32768);
		BLB_put_segment(tdbb, buffer, n);
		buffer += n;
		length -= n;
	}
}


void blb::BLB_put_segment(thread_db* tdbb, const void* seg, USHORT segment_length)
{
/**************************************
 *
 *      b l b : : p u t _ s e g m e n t
 *
 **************************************
 *
 * Functional description
 *      Add a segment to a blob.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	const UCHAR* segment = static_cast<const UCHAR*>(seg);

	verifyModifiable();

	if (blb_flags & BLB_seek)
	{
		blb_flags &= ~BLB_seek;

		// Modify part inside existing data
		const auto overwritten = overwriteData(tdbb, blb_seek, segment, segment_length);
		if (overwritten == segment_length)
			return;

		segment += overwritten;
		fb_assert(segment_length > overwritten);
		segment_length -= static_cast<USHORT>(overwritten);
		// Continue and append the rest
	}

	if (blb_filter)
	{
		BLF_put_segment(tdbb, &blb_filter, segment_length, segment);
		return;
	}

	// Account for new segment

	blb_count++;
	blb_length += segment_length;

	if (segment_length > blb_max_segment)
		blb_max_segment = segment_length;

	// Compute the effective length of the segment (counts length unless
	// the blob is a stream blob).

	ULONG length;				// length of segment + overhead
	bool length_flag;
	if (isSegmented())
	{
		length = segment_length + 2;
		length_flag = true;
	}
	else
	{
		length = segment_length;
		length_flag = false;
	}

	// Case 0: Transition from small blob to medium size blob.  This really
	// just does a form transformation and drops into the next case.

	if (blb_level == 0 && length > (ULONG) blb_space_remaining)
	{
		blb_pages = vcl::newVector(*blb_transaction->tra_pool, 0);
		const USHORT l = dbb->dbb_page_size - BLP_SIZE;
		blb_space_remaining += l - blb_clump_size;
		blb_clump_size = l;
		blb_level = 1;
	}

	// Case 1: The segment fits.  In what is immaterial.  Just move the segment and get out!

	BLOB_PTR* p = blb_segment;

	if (length_flag && blb_space_remaining >= 2)
	{
		const BLOB_PTR* q = (UCHAR*) &segment_length;
		*p++ = *q++;
		*p++ = *q++;
		blb_space_remaining -= 2;
		length_flag = false;
	}

	if (!length_flag && segment_length <= blb_space_remaining)
	{
		blb_space_remaining -= segment_length;
		memcpy(p, segment, segment_length);
		blb_segment = p + segment_length;
		return;
	}

	// The segment cannot be contained in the current clump.  What does
	// bit is copied to the current page image.  Then allocate a page to
	// hold the current page, copy the page image to the buffer, and release
	// the page.  Since a segment can be much larger than a page, this whole
	// mess is done in a loop.

	while (length_flag || segment_length)
	{
		// Move what fits.  At this point, the length is known not to fit.

		const USHORT l = MIN(segment_length, blb_space_remaining);

		if (!length_flag && l)
		{
			segment_length -= l;
			blb_space_remaining -= l;

			memcpy(p, segment, l);
			p += l;
			segment += l;

			if (segment_length == 0)
			{
				blb_segment = p;
				return;
			}
		}

		// Data page is full.  Add the page to the blob data structure.

		insert_page(tdbb);
		blb_sequence++;

		// Get ready to start filling the next page.

		blob_page* page = (blob_page*) getBuffer();
		p = blb_segment = (UCHAR*) page->blp_page;
		blb_space_remaining = blb_clump_size;

		// If there's still a length waiting to be moved, move it already!

		if (length_flag)
		{
			const BLOB_PTR* q = (UCHAR*) &segment_length;
			*p++ = *q++;
			*p++ = *q++;
			blb_space_remaining -= 2;
			length_flag = false;
			blb_segment = p;
		}
	}

}


void blb::put_slice(thread_db*	tdbb,
					jrd_tra*		transaction,
					bid*		blob_id,
					const UCHAR*	sdl,
					USHORT	param_length,
					const UCHAR*	param,
					SLONG	slice_length,
					UCHAR*	slice_addr)
{
/**************************************
 *
 *      b l b : : p u t _ s l i c e
 *
 **************************************
 *
 * Functional description
 *      Put a slice of an array.
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);
	Jrd::ContextPoolHolder context(tdbb, transaction->tra_pool);

	// Do initial parse of slice description to get relation and field identification
	sdl_info info;
	if (SDL_info(tdbb->tdbb_status_vector, sdl, &info, 0))
		ERR_punt();

	jrd_rel* relation;
	if (info.sdl_info_relation.object.hasData())
	{
		QualifiedName infoRelationName(info.sdl_info_relation);
		tdbb->getAttachment()->qualifyExistingName(tdbb, infoRelationName, {obj_relation});
		relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, infoRelationName, CacheFlag::AUTOCREATE);
	}
	else
		relation = MetadataCache::getVersioned<Cached::Relation>(tdbb, info.sdl_info_rid, CacheFlag::AUTOCREATE);

	if (!relation)
		IBERROR(196);			// msg 196 relation for array not known

	SSHORT	n;
	if (info.sdl_info_field.length())
	    n = MET_lookup_field(tdbb, relation, info.sdl_info_field);
	else
		n = info.sdl_info_fid;

	jrd_fld* field;
	if (n < 0 || !(field = MET_get_field(relation, n)))
		IBERROR(197);			// msg 197 field for array not known

	ArrayField* array_desc = field->fld_array;
	if (!array_desc)
		ERR_post(Arg::Gds(isc_invalid_dimension) << Arg::Num(0) << Arg::Num(1));

	// Find and/or allocate array block.  There are three distinct cases:

	// 1.  Array is totally new.
	// 2.  Array is still in "temporary" state.
	// 3.  Array exists and is being updated.

	ArrayField* array = 0;
	array_slice arg;
	if (blob_id->bid_internal.bid_relation_id)
	{
		for (array = transaction->tra_arrays; array; array = array->arr_next)
		{
			if (array->arr_blob && array->arr_blob->blb_blob_id == *blob_id)
			{
				break;
			}
		}
		if (array)
		{
			arg.slice_high_water = array->arr_data + array->arr_effective_length;
		}
		else
		{
			// CVC: maybe char temp[IAD_LEN(16)]; may work but it won't be aligned.
			BufferArrayDesc desc;
			blb* blob = get_array(tdbb, transaction, blob_id, desc);
			array =	alloc_array(transaction, desc);
			array->arr_effective_length = blob->blb_length - array->arr_desc.iad_length;
			blob->BLB_get_data(tdbb, array->arr_data, array->arr_desc.iad_total_length);
			arg.slice_high_water = array->arr_data + array->arr_effective_length;
			array->arr_blob = allocate_blob(tdbb, transaction);
			array->arr_blob->blb_blob_id = *blob_id;
		}
	}
	else if (blob_id->bid_temp_id())
	{
		array = find_array(transaction, blob_id);
		if (!array) {
			ERR_post(Arg::Gds(isc_invalid_array_id));
		}

		arg.slice_high_water = array->arr_data + array->arr_effective_length;
	}
	else
	{
		array = alloc_array(transaction, &array_desc->arr_desc);
		arg.slice_high_water = array->arr_data;
	}

	// Walk array

	arg.slice_desc = info.sdl_info_element;
	arg.slice_desc.dsc_address = slice_addr;
	arg.slice_end = slice_addr + slice_length;
	arg.slice_count = 0;
	arg.slice_element_length = info.sdl_info_element.dsc_length;
	arg.slice_direction = array_slice::slc_writing_array;	// storing INTO array
	arg.slice_base = array->arr_data;

	SLONG variables[64];
	memcpy(variables, param, MIN(sizeof(variables), param_length));

	if (SDL_walk(tdbb->tdbb_status_vector, sdl, array->arr_data, &array_desc->arr_desc,
				 variables, slice_callback, &arg))
	{
		ERR_punt();
	}

	const SLONG length = arg.slice_high_water - array->arr_data;

	if (length > array->arr_effective_length) {
		array->arr_effective_length = length;
	}

	blob_id->set_temporary(array->arr_temp_id);
}


void blb::release_array(ArrayField* array)
{
/**************************************
 *
 *      b l b : : r e l e a s e _ a r r a y
 *
 **************************************
 *
 * Functional description
 *      Release an array block and friends and relations.
 *
 **************************************/

	delete[] array->arr_data;

	jrd_tra* transaction = array->arr_transaction;
	if (transaction)
	{
		for (ArrayField** ptr = &transaction->tra_arrays; *ptr; ptr = &(*ptr)->arr_next)
		{
			if (*ptr == array)
			{
				*ptr = array->arr_next;
				break;
			}
		}
	}

	delete array;
}


void blb::releaseRequestlessArrays(jrd_tra* transaction)
{
	if (!transaction)
		return;

	for (ArrayField** ptr = &transaction->tra_arrays; *ptr;)
	{
		const auto array = *ptr;

		if (!array->arr_request)
			release_array(array);
		else
			ptr = &(*ptr)->arr_next;
	}
}


void blb::scalar(thread_db*		tdbb,
				jrd_tra*		transaction,
				const bid*		blob_id,
				USHORT			count,
				const SLONG*	subscripts,
				impure_value*	value)
{
/**************************************
 *
 *      b l b : : s c a l a r
 *
 **************************************
 *
 * Functional description
 *
 **************************************/
	transaction = transaction->getOuter();

	SET_TDBB(tdbb);

	BufferArrayDesc array_desc;
	blb* blob = get_array(tdbb, transaction, blob_id, array_desc);

	// Get someplace to put data.
	// We need DOUBLE_ALIGNed buffer, that's why some tricks
	HalfStaticArray<double, 64> temp;
	dsc desc = array_desc->iad_rpt[0].iad_desc;
	desc.dsc_address = reinterpret_cast<UCHAR*>(temp.getBuffer((desc.dsc_length / sizeof(double)) +
												(desc.dsc_length % sizeof(double) ? 1 : 0)));

	const SLONG number = SDL_compute_subscript(tdbb->tdbb_status_vector, array_desc, count, subscripts);
	if (number < 0)
	{
		blob->BLB_close(tdbb);
		ERR_punt();
	}

	const SLONG offset = number * array_desc->iad_element_length;
	blob->BLB_lseek(0, offset + (SLONG) array_desc->iad_length);
	blob->BLB_get_segment(tdbb, desc.dsc_address, desc.dsc_length);

	// If we have run out of data, then clear the data buffer.

	if (blob->blb_flags & BLB_eof) {
		memset(desc.dsc_address, 0, (int) desc.dsc_length);
	}
	EVL_make_value(tdbb, &desc, value);
	blob->BLB_close(tdbb);
}

void blb::verifyReadable() const
{
	if (blb_flags & BLB_temporary)
		ERR_post(Arg::Gds(isc_cannot_read_new_blob));
}

void blb::verifyModifiable() const
{
	if (!(blb_flags & BLB_temporary) || (blb_flags & BLB_closed))
		ERR_post(Arg::Gds(isc_cannot_update_old_blob));
}

void blb::verifyPositionable() const
{
	if (isSegmented())
		ERR_post(Arg::Gds(isc_bad_segstr_type));

	if (blb_filter)
		ERR_post(Arg::Gds(isc_seek_for_filter));
}

// Replace bytes already in the blob and return the number overwritten.
//* Run the unit tests in case of function change:
//* gen/Debug/firebird/tests/libEngine14_test --run_test=EngineSuite/JrdClassesSuite/BlobTests/BlobModificationTests
FB_SIZE_T blb::overwriteData(thread_db* tdbb, offset_t position, const UCHAR* buffer, FB_SIZE_T length)
{
	// All BLOB data is stored in the following format: <pages> <record>
	//
	// <record> (blb_buffer) contains unflushed data and is easy to modify.
	// <pages> (blb_pages) must be fetched, marked, modified, and released.
	//
	// Depending on the BLOB level, the algorithm works as follows:
	//
	// Level 0: All data is inside blb_buffer.
	//           This is the simplest case: just perform a memcpy, and we're done.
	//
	// Level 1: Flushed data is located on pages (blb_pages), unflushed data is in blb_buffer.
	//           To modify the data:
	//           1. Find the first blob data page that needs modification, read, mark, modify and release it.
	//           2. If the remaining data to modify exceeds the current page size, proceed to the next data page.
	//           3. If there are no more data pages but there is still data to modify, update the <record>.
	//
	// Level 2: Flushed data is organized in a pages tree.
	//           - The blb_pages array contains BLOB pointer pages.
	//           - Each pointer page holds a list of BLOB data page IDs.
	//
	//           To locate and modify the required page:
	//           1. Calculate the pointer page offset:
	//                  NUMBER_OF_USED_PAGES = position / <page size>
	//                  POINTER_PAGE_ID = NUMBER_OF_USED_PAGES / <number of IDs per pointer page> .
	//           2. Determine the target data page:
	//                  DATA_PAGE_ID = NUMBER_OF_USED_PAGES % <number of IDs per pointer page>.
	//           3. Compute the offset (in bytes) within the data page:
	//                  BYTE_OFFSET = position % <page size>.
	//           4. Modify the first relevant data page, then move to the next one.
	//           5. If no more data pages are available, advance to the next pointer page,
	//              read its first data page, and continue modifying next data pages.
	//           6. If all pages have been processed but there is still input data left, update the <record>.


	verifyPositionable();
	verifyModifiable();

	fb_assert((blb_flags & BLB_temporary) && !(blb_flags & BLB_closed)); // Can update only new blob
	fb_assert(position <= blb_length);

	// Update only existing data
	length = static_cast<FB_SIZE_T>(std::min<FB_UINT64>(length, blb_length - position));
	if (length == 0)
		return 0;

	if (blb_level == 0) // No pages, just a buffer (<record>)
	{
		blob_page* page = (blob_page*) getBuffer();
		memcpy(reinterpret_cast<char*>(page->blp_page) + position, buffer, length);
		return length;
	}

	// Use helper to simplify pages modification
	const auto maxDataPagesNumber = blb_pointers;
	const auto dataPageSize = tdbb->getDatabase()->dbb_page_size - BLP_SIZE;

	const auto numberOfUsedDataPages = position / dataPageSize;

	DataModifyHelper helper(position, buffer, length, dataPageSize);
	blob_page* page = nullptr;

	WIN window(blb_pg_space_id, -1);
	if (blb_flags & BLB_large_scan)
	{
		window.win_flags = WIN_large_scan;
		window.win_scans = 1;
	}

	const auto releasePage = [&]()
	{
		if (window.win_flags & WIN_large_scan)
			CCH_RELEASE_TAIL(tdbb, &window);
		else
			CCH_RELEASE(tdbb, &window);
	};

	// Level 1 blobs are much easier -- page number is in vector.
	if (blb_level == 1)
	{
		// Work with data pages
		fb_assert(blb_pages);

		const auto dataPageId = numberOfUsedDataPages;
		fb_assert(dataPageId <= blb_pages->count());

		// Update data on pages one by one
		PageIterator dataPagesIt(dataPageId, *blb_pages);
		while (helper.needWrite())
		{
			if (!dataPagesIt.hasPages()) // The last data chunk is in the blb_buffer
			{
				page = reinterpret_cast<blob_page*>(getBuffer());
				helper.replaceInPage(page);
				break;
			}

			// Work with data page
			window.win_page = dataPagesIt.getNextPageId();
			page = reinterpret_cast<blob_page*>(CCH_FETCH(tdbb, &window, LCK_write, pag_blob));

			CCH_MARK(tdbb, &window); // Mark as dirty
			helper.replaceInPage(page);
			releasePage();
		}
	}
	else
	{
		fb_assert(blb_level == 2);

		// blb_pages contains pointer pages ID
		// A pointer page constains a list of data page IDs

		const ULONG pointerPageId = numberOfUsedDataPages / maxDataPagesNumber;	// Example: 100000 / 8000 = 12
		ULONG dataPageId = numberOfUsedDataPages % maxDataPagesNumber;		// Example: 100000 % 8000 = 4000

		Array<ULONG> pages(maxDataPagesNumber);
		PageIterator pointerPagesIt(pointerPageId, *blb_pages);
		while (helper.needWrite())
		{
			if (!pointerPagesIt.hasPages()) // The last data is in the blb_buffer
			{
				page = reinterpret_cast<blob_page*>(getBuffer());
				helper.replaceInPage(page);
				break;
			}

			// Get pointer page
			window.win_page = pointerPagesIt.getNextPageId();
			page = reinterpret_cast<blob_page*>(CCH_FETCH(tdbb, &window, LCK_read, pag_blob));

			if (!(page->blp_header.pag_flags & Ods::blp_pointers) ||
				page->blp_lead_page != blb_lead_page ||
				page->blp_length == 0 ||
				page->blp_length > dataPageSize ||
				page->blp_length % sizeof(ULONG) != 0)
			{
				releasePage();
				CORRUPT(201); // msg 201 cannot find blob page
			}

			const ULONG numberOfDataPages = page->blp_length / sizeof(ULONG);

			// CCH_HANDOFF will unlock the pages so make copy of it
			pages.clear();
			pages.add(page->blp_page, numberOfDataPages);

			// Get data pages one by one and update
			PageIterator dataPagesIt(dataPageId, pages.begin(), pages.getCount());
			while (dataPagesIt.hasPages() && helper.needWrite())
			{
				auto dataPage = reinterpret_cast<blob_page*>(CCH_HANDOFF(tdbb, &window,
					dataPagesIt.getNextPageId(),
					LCK_write, pag_blob));

				CCH_MARK(tdbb, &window); // Mark as dirty
				helper.replaceInPage(dataPage);
			}
			releasePage();

			dataPageId = 0; // Offset only for the first pointer pages
		}
	}

	if (helper.needWrite()) // getWrittenLength() != length
	{
		fb_assert(false);
		status_exception::raise(Arg::Gds(isc_blob_writing_error));
	}

	return helper.getWrittenLength();
}

static ArrayField* alloc_array(jrd_tra* transaction, Ods::InternalArrayDesc* proto_desc)
{
/**************************************
 *
 *      a l l o c _ a r r a y
 *
 **************************************
 *
 * Functional description
 *      Allocate an array block based on a prototype array descriptor.
 *
 **************************************/
	fb_assert(!transaction->tra_outer);

	// Compute size and allocate block

	const USHORT n = MAX(proto_desc->iad_struct_count, proto_desc->iad_dimensions);
	ArrayField* array = FB_NEW_RPT(*transaction->tra_pool, n) ArrayField();

	// Copy prototype descriptor

	memcpy(&array->arr_desc, proto_desc, proto_desc->iad_length);

	// Link into transaction block

	array->arr_next = transaction->tra_arrays;
	transaction->tra_arrays = array;
	array->arr_transaction = transaction;

	// Allocate large block to hold array

	array->arr_data = FB_NEW_POOL(*transaction->tra_pool) UCHAR[array->arr_desc.iad_total_length];
	array->arr_temp_id = ++transaction->tra_next_blob_id;

	return array;
}


blb* blb::allocate_blob(thread_db* tdbb, jrd_tra* transaction)
{
/**************************************
 *
 *      a l l o c a t e _ b l o b
 *
 **************************************
 *
 * Functional description
 *      Create a shiney, new, empty blob.
 *
 **************************************/
	fb_assert(!transaction->tra_outer);

	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();

	// Create a blob large enough to hold a single data page.

	blb* blob = FB_NEW_POOL(*transaction->tra_pool) blb(*transaction->tra_pool, dbb->dbb_page_size);
	blob->blb_attachment = tdbb->getAttachment();
	blob->blb_transaction = transaction;

	// Compute some parameters governing various maximum sizes based on
	// database page size.

	blob->blb_clump_size = dbb->dbb_page_size -
							sizeof(Ods::data_page) -
							sizeof(Ods::data_page::dpg_repeat) -
							sizeof(Ods::blh);
	blob->blb_max_pages = blob->blb_clump_size >> SHIFTLONG;
	blob->blb_pointers = (dbb->dbb_page_size - BLP_SIZE) >> SHIFTLONG;
	// This code is to handle huge number of blob updates done in one transaction.
	// Blob index counter may wrap in this case
	const ULONG sentry = transaction->tra_next_blob_id;
	do {
		++transaction->tra_next_blob_id;
		// CVC: if we completed full cycle and we couldn't insert, we would be here forever.
		// Maybe a new msg for BUGCHECK is necessary? This case is impossible under "normal" operation.
		if (sentry == transaction->tra_next_blob_id)
			BUGCHECK(305); // msg 305 Blobs accounting is inconsistent

		// Do not generate null blob ID
		if (!transaction->tra_next_blob_id)
			++transaction->tra_next_blob_id;
	} while (!transaction->tra_blobs->add(BlobIndex(transaction->tra_next_blob_id, blob)));
	blob->blb_temp_id = transaction->tra_next_blob_id;

	return blob;
}


static ISC_STATUS blob_filter(USHORT action, BlobControl* control)
{
/**************************************
 *
 *      b l o b _ f i l t e r
 *
 **************************************
 *
 * Functional description
 *      Filter of last resort for filtered blob access handled by Y-valve.
 *
 **************************************/

	// Note: Cannot remove this JRD_get_thread_data without API change to blob filter routines

	thread_db* tdbb = JRD_get_thread_data();

	jrd_tra* transaction = reinterpret_cast<jrd_tra*>(control->ctl_internal[1]);
	if (transaction)
	{
		transaction = transaction->getOuter();
	}
	bid* blob_id = reinterpret_cast<bid*>(control->ctl_internal[2]);

#ifdef DEV_BUILD
	if (transaction) {
		BLKCHK(transaction, type_tra);
	}
#endif

	blb* blob = NULL;

	switch (action)
	{
	case isc_blob_filter_open:
		blob = blb::open2(tdbb, transaction, blob_id, 0, 0);
		control->source_handle = blob;
		control->ctl_total_length = blob->blb_length;
		control->ctl_max_segment = blob->getMaxSegment();
		control->ctl_number_segments = blob->getSegmentCount();
		return FB_SUCCESS;

	case isc_blob_filter_get_segment:
		blob = control->source_handle;
		control->ctl_segment_length =
			blob->BLB_get_segment(tdbb, control->ctl_buffer, control->ctl_buffer_length);
		if (blob->blb_flags & BLB_eof) {
			return isc_segstr_eof;
		}
		if (blob->getFragmentSize()) {
			return isc_segment;
		}
		return FB_SUCCESS;

	case isc_blob_filter_create:
		control->source_handle = blb::create2(tdbb, transaction, blob_id, 0, NULL);
		return FB_SUCCESS;

	case isc_blob_filter_put_segment:
		blob = control->source_handle;
		blob->BLB_put_segment(tdbb, control->ctl_buffer, control->ctl_buffer_length);
		return FB_SUCCESS;

	case isc_blob_filter_close:
		control->source_handle->BLB_close(tdbb);
		return FB_SUCCESS;

	case isc_blob_filter_alloc:
	    // pointer to ISC_STATUS!!!
		return (ISC_STATUS) FB_NEW_POOL(*transaction->tra_pool) BlobControl(*transaction->tra_pool);

	case isc_blob_filter_free:
		delete control;
		return FB_SUCCESS;

	case isc_blob_filter_seek:
		fb_assert(false);
		[[fallthrough]];

	default:
		ERR_post(Arg::Gds(isc_uns_ext));
		return FB_SUCCESS;
	}
}


blb* blb::copy_blob(thread_db* tdbb, const bid* source, bid* destination,
					  USHORT bpb_length, const UCHAR* bpb,
					  ULONG destPageSpaceID)
{
/**************************************
 *
 *      c o p y _ b l o b
 *
 **************************************
 *
 * Functional description
 *      Make a copy of an existing blob.
 *
 **************************************/
	SET_TDBB(tdbb);

	Request* request = tdbb->getRequest();
	jrd_tra* transaction = request ? request->req_transaction : tdbb->getTransaction();
	blb* input = open2(tdbb, transaction, source, bpb_length, bpb);
	blb* output = create(tdbb, transaction, destination);
	output->blb_sub_type = input->blb_sub_type;
	if (destPageSpaceID) {
		output->blb_pg_space_id = destPageSpaceID;
	}

	if (input->blb_flags & BLB_stream) {
		output->blb_flags |= BLB_stream;
	}

	HalfStaticArray<UCHAR, 2048> buffer;
	UCHAR* buff = buffer.getBuffer(input->isSegmented() ?
		input->blb_max_segment :
		MIN(input->blb_length, 32768));

	while (true)
	{
		const USHORT length = input->BLB_get_segment(tdbb, buff, buffer.getCapacity());
		if (input->blb_flags & BLB_eof) {
			break;
		}
		output->BLB_put_segment(tdbb, buff, length);
	}

	input->BLB_close(tdbb);
	output->BLB_close(tdbb);

	return output;
}


void blb::delete_blob(thread_db* tdbb, ULONG prior_page)
{
/**************************************
 *
 *      d e l e t e _ b l o b
 *
 **************************************
 *
 * Functional description
 *      Delete all disk storage associated with blob.  This can be used
 *      to either abort a temporary blob or get rid of an unwanted and
 *      unloved permanent blob.  The routine deletes only blob page --
 *      somebody else will have to worry about the blob root.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* const dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	const ULONG pageSpaceID = blb_pg_space_id;

	if (dbb->readOnly())
	{
		const ULONG tempSpaceID = dbb->dbb_page_manager.getTempPageSpaceID(tdbb);

		if (pageSpaceID != tempSpaceID)
		{
			ERR_post(Arg::Gds(isc_read_only_database));
		}
	}

	// Level 0 blobs don't need cleanup

	if (blb_level == 0)
		return;

	const PageNumber prior(pageSpaceID, prior_page);

	// Level 1 blobs just need the root page level released

	vcl::iterator ptr = blb_pages->begin();
	const vcl::iterator end = blb_pages->end();

	if (blb_level == 1)
	{
		for (; ptr < end; ++ptr)
		{
			if (*ptr) {
				PAG_release_page(tdbb, PageNumber(pageSpaceID, *ptr), prior);
			}
		}
		return;
	}

	// Level 2 blobs need a little more work to keep the page precedence
	// in order.  The basic problem is that the pointer page has to be
	// released before the data pages that it points to.  Sigh.

	WIN window(pageSpaceID, -1);
	window.win_flags = WIN_large_scan;
	window.win_scans = 1;

	Array<UCHAR> data(dbb->dbb_page_size);
	UCHAR* const buffer = data.begin();

	for (; ptr < end; ptr++)
	{
		if ( (window.win_page = *ptr) )
		{
			const blob_page* page = (blob_page*) CCH_FETCH(tdbb, &window, LCK_read, pag_blob);
			memcpy(buffer, page, dbb->dbb_page_size);
			CCH_RELEASE_TAIL(tdbb, &window);

			const PageNumber page1(pageSpaceID, *ptr);
			PAG_release_page(tdbb, page1, prior);
			page = (blob_page*) buffer;
			const ULONG* ptr2 = page->blp_page;
			for (const ULONG* const end2 = ptr2 + blb_pointers; ptr2 < end2; ptr2++)
			{
				if (*ptr2) {
					PAG_release_page(tdbb, PageNumber(pageSpaceID, *ptr2), page1);
				}
			}
		}
	}
}


void blb::delete_blob_id(thread_db* tdbb, const bid* blob_id, ULONG prior_page, jrd_rel* relation)
{
/**************************************
 *
 *      d e l e t e _ b l o b _ i d
 *
 **************************************
 *
 * Functional description
 *      Delete an existing blob for purpose of garbage collection.
 *
 **************************************/
	SET_TDBB(tdbb);
	Jrd::Attachment* attachment = tdbb->getAttachment();
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	// If the blob is null, don't bother to delete it.  Reasonable?

	if (blob_id->isEmpty())
		return;

	if (blob_id->bid_internal.bid_relation_id != relation->getId())
		CORRUPT(200);			// msg 200 invalid blob id

	// Fetch blob

	blb* blob = allocate_blob(tdbb, attachment->getSysTransaction());
	blob->blb_pg_space_id = relation->getPages(tdbb)->getPageSpaceId();
	prior_page = DPM_get_blob(tdbb, blob, relation, blob_id->get_permanent_number(), true, prior_page);

	if (!(blob->blb_flags & BLB_damaged))
		blob->delete_blob(tdbb, prior_page);

	blob->destroy(true);
}


static ArrayField* find_array(jrd_tra* transaction, const bid* blob_id)
{
/**************************************
 *
 *      f i n d _ a r r a y
 *
 **************************************
 *
 * Functional description
 *      Find array from temporary blob id.
 *
 **************************************/
	fb_assert(!transaction->tra_outer);
	ArrayField* array = transaction->tra_arrays;

	for (; array; array = array->arr_next)
	{
		if (array->arr_temp_id == blob_id->bid_temp_id()) {
			break;
		}
	}

	return array;
}


static BlobFilter* find_filter(thread_db* tdbb, SSHORT from, SSHORT to)
{
/**************************************
 *
 *      f i n d _ f i l t e r
 *
 **************************************
 *
 * Functional description
 *      Find blob filter.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	BlobFilter* cache = dbb->dbb_blob_filters;
	for (; cache; cache = cache->blf_next)
	{
		if (cache->blf_from == from && cache->blf_to == to)
			return cache;
	}

	cache = BLF_lookup_internal_filter(tdbb, from, to);
	if (!cache) {
		cache = MET_lookup_filter(tdbb, from, to);
	}

	if (cache)
	{
		cache->blf_next = dbb->dbb_blob_filters;
		dbb->dbb_blob_filters = cache;
	}

	return cache;
}


blob_page* blb::get_next_page(thread_db* tdbb, WIN* window)
{
/**************************************
 *
 *      g e t _ n e x t _ p a g e
 *
 **************************************
 *
 * Functional description
 *      Read a blob page and copy it into the blob data area.  Return
 *      the next page. if there's no next page, return NULL.
 *
 **************************************/
	if (blb_level == 0 || blb_sequence > blb_max_sequence)
	{
		blb_space_remaining = 0;
		return NULL;
	}

	SET_TDBB(tdbb);
#ifdef SUPERSERVER_V2
	Database* dbb = tdbb->getDatabase();
	ULONG pages[PREFETCH_MAX_PAGES];
#endif

	const vcl& vector = *blb_pages;

	blob_page* page = 0;
	// Level 1 blobs are much easier -- page number is in vector.
	if (blb_level == 1)
	{
#ifdef SUPERSERVER_V2
		// Perform prefetch of blob level 1 data pages.

		if (!(blb_sequence % dbb->dbb_prefetch_sequence))
		{
			USHORT sequence = blb_sequence;
			USHORT i = 0;
			while (i < dbb->dbb_prefetch_pages && sequence <= blb_max_sequence)
			{
				 pages[i++] = vector[sequence++];
			}

			CCH_PREFETCH(tdbb, pages, i);
		}
#endif
		window->win_page = vector[blb_sequence];
		page = (blob_page*) CCH_FETCH(tdbb, window, LCK_read, pag_blob);
	}
	else
	{
		window->win_page = vector[blb_sequence / blb_pointers];
		page = (blob_page*) CCH_FETCH(tdbb, window, LCK_read, pag_blob);
#ifdef SUPERSERVER_V2
		// Perform prefetch of blob level 2 data pages.

		USHORT sequence = blb_sequence % blb_pointers;
		if (!(sequence % dbb->dbb_prefetch_sequence))
		{
			ULONG abs_sequence = blb_sequence;
			USHORT i = 0;
			while (i < dbb->dbb_prefetch_pages && sequence < blb_pointers &&
				abs_sequence <= blb_max_sequence)
			{
				pages[i++] = page->blp_page[sequence++];
				abs_sequence++;
			}

			CCH_PREFETCH(tdbb, pages, i);
		}
#endif
		page = (blob_page*) CCH_HANDOFF(tdbb, window,
										page->blp_page[blb_sequence % blb_pointers],
										LCK_read, pag_blob);
	}

	if (page->blp_sequence != blb_sequence)
		CORRUPT(201);			// msg 201 cannot find blob page

	blb_sequence++;

	return page;
}


void blb::insert_page(thread_db* tdbb)
{
/**************************************
 *
 *      i n s e r t _ p a g e
 *
 **************************************
 *
 * Functional description
 *      A data page has been formatted.  Allocate a physical page,
 *      move the data page to the buffer, and insert the page number
 *      of the new page into the blob data structure.
 *
 **************************************/
	SET_TDBB(tdbb);
	Database* dbb = tdbb->getDatabase();
	CHECK_DBB(dbb);

	const USHORT length = dbb->dbb_page_size - blb_space_remaining;
	vcl* vector = blb_pages;
	blb_max_sequence = blb_sequence;

	// Allocate a page for the now full blob data page.  Move the page
	// image to the buffer, and release the page.

	const ULONG pageSpaceID = blb_pg_space_id;

	WIN window(pageSpaceID, -1);
	blob_page* page = (blob_page*) DPM_allocate(tdbb, &window);
	const PageNumber page_number = window.win_page;

	if (blb_sequence == 0)
		blb_lead_page = page_number.getPageNum();

	// Page header is partially populated by DPM_allocate. Preserve it.
	memcpy(
		reinterpret_cast<char*>(page) + sizeof(Ods::pag),
		reinterpret_cast<const char*>(getBuffer()) + sizeof(Ods::pag),
		length - sizeof(Ods::pag));
	page->blp_header.pag_type = pag_blob;

	page->blp_sequence = blb_sequence;
	page->blp_lead_page = blb_lead_page;
	page->blp_length = length - BLP_SIZE;
	CCH_RELEASE(tdbb, &window);

	// If the blob is at level 1, there are two cases.  First, and easiest,
	// is that there is still room in the page vector to hold the pointer.
	// The second case is that the vector is full, and the blob must be
	// transformed into a level 2 blob.

	if (blb_level == 1)
	{
		// See if there is room in the page vector.  If so, just update the vector.

		if (blb_sequence < blb_max_pages)
		{
			if (blb_sequence >= vector->count()) {
				vector->resize(blb_sequence + 1);
			}
			(*vector)[blb_sequence] = page_number.getPageNum();
			return;
		}

		// The vector just overflowed.  Sigh.  Transform blob to level 2.

		blb_level = 2;
		page = (blob_page*) DPM_allocate(tdbb, &window);
		page->blp_header.pag_flags = Ods::blp_pointers;
		page->blp_header.pag_type = pag_blob;
		page->blp_lead_page = blb_lead_page;
		page->blp_length = vector->count() << SHIFTLONG;
		memcpy(page->blp_page, vector->memPtr(), page->blp_length);
		vector->resize(1);
		(*vector)[0] = window.win_page.getPageNum();
		CCH_RELEASE(tdbb, &window);
	}

	// The blob must be level 2.  Find the appropriate pointer page (creating
	// it if need be, and stick the pointer in the appropriate slot.

	USHORT l = blb_sequence / blb_pointers;

	if (l < vector->count())
	{
		window.win_page = (*vector)[l];
		window.win_flags = 0;
		page = (blob_page*) CCH_FETCH(tdbb, &window, LCK_write, pag_blob);
	}
	else if (l < blb_pointers)
	{
		page = (blob_page*) DPM_allocate(tdbb, &window);
		page->blp_header.pag_flags = Ods::blp_pointers;
		page->blp_header.pag_type = pag_blob;
		page->blp_lead_page = blb_lead_page;
		vector->resize(l + 1);
		(*vector)[l] = window.win_page.getPageNum();
	}
	else {
		ERR_post(Arg::Gds(isc_imp_exc) << Arg::Gds(isc_blobtoobig));
	}

	CCH_precedence(tdbb, &window, page_number);
	CCH_MARK(tdbb, &window);
	l = blb_sequence % blb_pointers;
	page->blp_page[l] = page_number.getPageNum();
	page->blp_length = (l + 1) << SHIFTLONG;
	CCH_RELEASE(tdbb, &window);
}


static void move_from_string(thread_db* tdbb, const dsc* from_desc, dsc* to_desc,
							 jrd_rel* relation, Record* record, USHORT fieldId)
{
/**************************************
 *
 *      m o v e _ f r o m _ s t r i n g
 *
 **************************************
 *
 * Functional description
 *      Perform an assignment to a blob field.  It's capable of handling
 *      strings (and anything that could be converted to strings) by
 *      doing an internal conversion to blob and then calling blb::move
 *      with that new blob.
 *
 **************************************/
	SET_TDBB (tdbb);

	const auto charSet = INTL_GET_CHARSET(from_desc);
	UCHAR* fromstr = NULL;

	MoveBuffer buffer;
	const int length = MOV_make_string2(tdbb, from_desc, charSet, &fromstr, buffer);
	const auto toCharSet = to_desc->getCharSet();

	if ((charSet == CS_NONE || charSet == CS_BINARY || charSet == toCharSet) &&
		toCharSet != CS_NONE && toCharSet != CS_BINARY)
	{
		if (!INTL_charset_lookup(tdbb, toCharSet)->wellFormed(length, fromstr))
			status_exception::raise(Arg::Gds(isc_malformed_string));
	}

	Request* request = tdbb->getRequest();
	jrd_tra* transaction = request ? request->req_transaction : tdbb->getTransaction();
	transaction = transaction->getOuter();

	UCharBuffer bpb;

	if (!(from_desc->isText() && from_desc->getCharSet() == CS_BINARY))
		BLB_gen_bpb_from_descs(from_desc, to_desc, bpb);

	bid temp_bid;
	temp_bid.clear();
	blb* blob = blb::create2(tdbb, transaction, &temp_bid, bpb.getCount(), bpb.begin());

	if (relation && MetadataCache::isDeclaredLTT(relation->getId()))
		blob->blb_flags |= BLB_dltt;

	dsc blob_desc;

	blob_desc.dsc_scale = to_desc->dsc_scale;	// blob charset
	blob_desc.dsc_flags = (blob_desc.dsc_flags & 0xFF) | (to_desc->dsc_flags & 0xFF00);	// blob collation
	blob_desc.dsc_sub_type = to_desc->dsc_sub_type;
	blob_desc.dsc_dtype = dtype_blob;
	blob_desc.dsc_length = sizeof(ISC_QUAD);
	blob_desc.dsc_address = reinterpret_cast<UCHAR*>(&temp_bid);
	blob->BLB_put_segment(tdbb, fromstr, length);
	blob->BLB_close(tdbb);
	ULONG blob_temp_id = blob->getTempId();
	blb::move(tdbb, &blob_desc, to_desc, relation, record, fieldId);

	// 14-June-2004. Nickolay Samofatov
	// The code below saves a lot of memory when bunches of records are
	// converted to blobs from strings. If blb::move is materialized blob we
	// can discard it without consequences since we know there are no other
	// descriptors using temporary ID of blob we just created. If blob is
	// still temporary we cannot free it as it may now be used inside
	// trigger for updatable view. In theory we could make this decision
	// solely via checking that destination field belongs to updatable
	// view, but direct check that blob is fully materialized should be
	// more future proof.
	// ASF: Blob ID could now be stored in any descriptor of parameters or
	// variables. - 2007-03-24

	if (request)
	{
		if (transaction->tra_blobs->locate(blob_temp_id))
		{
			BlobIndex* current = &transaction->tra_blobs->current();
			if (current->bli_materialized)
			{
				// Delete BLOB from request owned blob list
				Request* blob_request = current->bli_request;
				if (blob_request)
				{
					if (blob_request->req_blobs.locate(blob_temp_id)) {
						blob_request->req_blobs.fastRemove();
					}
					else
					{
						// We should never get here because when bli_request is assigned
						// item should be added to req_blobs array
						fb_assert(false);
					}
				}

				// Free materialized blob handle
				transaction->tra_blobs->fastRemove();
			}
			else
			{
				// But even in bad case when we cannot free blob immediately
				// we may still bind lifetime of blob to current top level request.
				if (!current->bli_request)
				{
					Request* blob_request = request;
					while (blob_request->req_caller)
						blob_request = blob_request->req_caller;

					current->bli_request = blob_request;
					current->bli_request->req_blobs.add(blob_temp_id);
				}
			}
		}
	}
}


static void move_to_string(thread_db* tdbb, dsc* fromDesc, dsc* toDesc)
{
/**************************************
 *
 *      m o v e _ t o _ s t r i n g
 *
 **************************************
 *
 * Functional description
 *      Perform an assignment from a blob to another datatype.
 *
 **************************************/
	SET_TDBB(tdbb);

	fb_assert(DTYPE_IS_BLOB_OR_QUAD(fromDesc->dsc_dtype));
	fb_assert(!DTYPE_IS_BLOB_OR_QUAD(toDesc->dsc_dtype));

	dsc blobAsText;
	blobAsText.dsc_dtype = dtype_text;

	if (DTYPE_IS_TEXT(toDesc->dsc_dtype))
		blobAsText.setTextType(toDesc->getTextType());
	else
		blobAsText.setTextType(ttype_ascii);

	Request* request = tdbb->getRequest();
	jrd_tra* transaction = request ? request->req_transaction : tdbb->getTransaction();
	transaction = transaction->getOuter();

	UCharBuffer bpb;
	BLB_gen_bpb_from_descs(fromDesc, &blobAsText, bpb);

	blb* blob = blb::open2(tdbb, transaction,
		(bid*) fromDesc->dsc_address, bpb.getCount(), bpb.begin());

	const CharSet* fromCharSet = INTL_charset_lookup(tdbb, fromDesc->getCharSet());
	const CharSet* toCharSet = INTL_charset_lookup(tdbb, INTL_GET_CHARSET(&blobAsText));

	HalfStaticArray<UCHAR, BUFFER_SMALL> buffer;
	buffer.getBuffer((blob->blb_length / fromCharSet->minBytesPerChar()) * toCharSet->maxBytesPerChar());
	const ULONG len = blob->BLB_get_data(tdbb, buffer.begin(), buffer.getCapacity(), true);

	if (len > MAX_STR_SIZE)
		ERR_post(Arg::Gds(isc_arith_except) << Arg::Gds(isc_blob_truncation));

	blobAsText.dsc_address = buffer.begin();
	blobAsText.dsc_length = (USHORT) len;

	MOV_move(tdbb, &blobAsText, toDesc);
}


// Release a blob and associated blocks. Among other things, disconnect it from the transaction.
// However, if purge_flag is false, then only release the associated blocks.
void blb::destroy(const bool purge_flag)
{
	// Disconnect blob from transaction block.

	if (purge_flag)
	{
		if (blb_transaction->tra_blobs->locate(blb_temp_id))
		{
			Request* blob_request = blb_transaction->tra_blobs->current().bli_request;

			if (blob_request)
			{
				if (blob_request->req_blobs.locate(blb_temp_id))
					blob_request->req_blobs.fastRemove();
				else
				{
					// We should never get here because when bli_request is assigned
					// item should be added to req_blobs array
					fb_assert(false);
				}
			}

			blb_transaction->tra_blobs->fastRemove();
		}
		else
		{
			// We should never get here because allocate_blob stores each blob object
			// in tra_blobs
			fb_assert(false);
		}

		if (blb_interface)
			blb_interface->clearHandle();
	}

	delete blb_pages;
	blb_pages = NULL;

	if ((blb_flags & BLB_temporary) && blb_temp_size > 0)
	{
		blb_transaction->getBlobSpace()->releaseSpace(blb_temp_offset, blb_temp_size);
	}

	delete this;
}


static void slice_callback(array_slice* arg, ULONG /*count*/, DSC* descriptors)
{
/**************************************
 *
 *      s l i c e _ c a l l b a c k
 *
 **************************************
 *
 * Functional description
 *      Perform slice assignment.
 *
 **************************************/
	thread_db* tdbb = JRD_get_thread_data();

	dsc* array_desc = descriptors;
	dsc* slice_desc = &arg->slice_desc;
	BLOB_PTR* const next = slice_desc->dsc_address + arg->slice_element_length;

	if (next > arg->slice_end)
		ERR_post(Arg::Gds(isc_out_of_bounds));

	if (array_desc->dsc_address < arg->slice_base)
		ERR_error(198);			// msg 198 array subscript computation error

	if (arg->slice_direction == array_slice::slc_writing_array)
	{
		// Storing INTO array
		// FROM slice_desc TO array_desc

		// If storing beyond the high-water mark, ensure elements
		// from the high-water mark to current position are zeroed

		// Since we are only initializing, it makes sense to throw away
		// the constness of arg->slice_high_water.
		const SLONG l = array_desc->dsc_address - arg->slice_high_water;
		if (l > 0)
			memset(const_cast<BLOB_PTR*>(arg->slice_high_water), 0, l);

		// The individual elements of a varying string array may not be aligned
		// correctly.  If they aren't, some RISC machines may break.  In those
		// cases, calculate the actual length and then move the length and text manually.

		if (array_desc->dsc_dtype == dtype_varying &&
			array_desc->dsc_address !=
				FB_ALIGN(array_desc->dsc_address, (MIN(sizeof(USHORT), FB_ALIGNMENT))))
		{
			// Note: cannot remove this JRD_get_thread_data without api change
			// to slice callback routines
			/*thread_db* tdbb = */ JRD_get_thread_data();

			DynamicVaryStr<1024> tmp_buffer;
			const USHORT tmp_len = array_desc->dsc_length;
			const char* p;
			const USHORT len = MOV_make_string(tdbb, slice_desc, array_desc->getTextType(), &p,
											   tmp_buffer.getBuffer(tmp_len), tmp_len);
			memcpy(array_desc->dsc_address, &len, sizeof(USHORT));
			memcpy(array_desc->dsc_address + sizeof(USHORT), p, (int) len);
		}
		else
		{
			MOV_move(tdbb, slice_desc, array_desc);
		}
		const BLOB_PTR* const end = array_desc->dsc_address + array_desc->dsc_length;
		if (end > arg->slice_high_water)
			arg->slice_high_water = end;
	}
	else
	{
		// Fetching FROM array
		// FROM array_desc TO slice_desc

		// If the element is under the high-water mark, fetch it,
		// otherwise just zero it

		if (array_desc->dsc_address < arg->slice_high_water)
		{
			// If a varying string isn't aligned correctly, calculate the actual
			// length and then treat the string as if it had type text.

			if (array_desc->dsc_dtype == dtype_varying &&
				array_desc->dsc_address !=
					FB_ALIGN(array_desc->dsc_address, (MIN(sizeof(USHORT), FB_ALIGNMENT))))
			{
			    // temp_desc will vanish at the end of the block, but it's used
			    // only as a way to transfer blocks of memory.
				dsc temp_desc;
				temp_desc.dsc_dtype = dtype_text;
				temp_desc.dsc_sub_type = array_desc->dsc_sub_type;
				temp_desc.dsc_scale = array_desc->dsc_scale;
				temp_desc.dsc_flags = array_desc->dsc_flags;
				memcpy(&temp_desc.dsc_length, array_desc->dsc_address, sizeof(USHORT));
				temp_desc.dsc_address = array_desc->dsc_address + sizeof(USHORT);
				MOV_move(tdbb, &temp_desc, slice_desc);
			}
			else
				MOV_move(tdbb, array_desc, slice_desc);
			++arg->slice_count;
		}
		else
		{
		    const SLONG l = slice_desc->dsc_length;
			if (l)
				memset(slice_desc->dsc_address, 0, l);
		}
	}

	slice_desc->dsc_address = next;
}


static blb* store_array(thread_db* tdbb, jrd_tra* transaction, bid* blob_id)
{
/**************************************
 *
 *      s t o r e _ a r r a y
 *
 **************************************
 *
 * Functional description
 *      Actually store an array.  Oh boy!
 *
 **************************************/
	SET_TDBB(tdbb);

	// Validate array

	const ArrayField* array = find_array(transaction, blob_id);
	if (!array)
		return NULL;

	// Create blob for array

	blb* blob = blb::create2(tdbb, transaction, blob_id, 0, NULL);
	blob->blb_flags |= BLB_stream;

	// Write out array descriptor

	blob->BLB_put_segment(tdbb, reinterpret_cast<const UCHAR*>(&array->arr_desc),
					array->arr_desc.iad_length);

	// Write out actual array
	constexpr USHORT seg_limit = 32768;
	const BLOB_PTR* p = array->arr_data;
	SLONG length = array->arr_effective_length;
	while (length > seg_limit)
	{
		blob->BLB_put_segment(tdbb, p, seg_limit);
		length -= seg_limit;
		p += seg_limit;
	}

	if (length)
		blob->BLB_put_segment(tdbb, p, (USHORT) length);

	blob->BLB_close(tdbb);

	return blob;
}

void blb::fromPageHeader(const Ods::blh* header)
{
	blb_lead_page = header->blh_lead_page;
	blb_max_sequence = header->blh_max_sequence;
	blb_count = header->blh_count;
	blb_length = header->blh_length;
	blb_max_segment = header->blh_max_segment;
	blb_level = header->blh_level;
	blb_sub_type = header->blh_sub_type;
	blb_charset = CSetId(header->blh_charset);
#ifdef CHECK_BLOB_FIELD_ACCESS_FOR_SELECT
	blb_fld_id = header->blh_fld_id;
#endif
}

void blb::toPageHeader(Ods::blh* header) const
{
	header->blh_lead_page = blb_lead_page;
	header->blh_max_sequence = blb_max_sequence;
	header->blh_count = blb_count;
	header->blh_max_segment = blb_max_segment;
	header->blh_length = blb_length;
	header->blh_level = blb_level;
	header->blh_sub_type = blb_sub_type;
	header->blh_charset = blb_charset;
#ifdef CHECK_BLOB_FIELD_ACCESS_FOR_SELECT
	header->blh_fld_id = blb_fld_id;
#endif
}

// Used by DPM_get_blob
void blb::getFromPage(USHORT length, const UCHAR* data)
{
	if (blb_level == 0)
	{
		blb_space_remaining = length - BLH_SIZE;
		if (length)
			memcpy(getBuffer(), data, length);
	}
	else
	{
		if (!blb_pages)
			blb_pages = vcl::newVector(*blb_transaction->tra_pool, 0);
		fb_assert(length % sizeof(ULONG) == 0);
		blb_pages->resize(length / sizeof(ULONG));
		memcpy(blb_pages->memPtr(), data, length);
	}
}

// Used by DPM_store_blob
void blb::storeToPage(USHORT* length, Firebird::Array<UCHAR>& buffer, const UCHAR** data, void* stack)
{
	if (blb_level == 0)
	{
		*length = blb_clump_size - blb_space_remaining;

		if (!hasBuffer())
		{
			if (blb_temp_size > 0)
			{
				blb_transaction->getBlobSpace()->read(
					blb_temp_offset, buffer.getBuffer(blb_temp_size), blb_temp_size);
				*data = buffer.begin();
			}
			else
			{
				fb_assert(*length == 0);
				*data = NULL;
			}
		}
		else
			*data = getBuffer();

		if (*data)
			*data = (UCHAR*) ((blob_page*) *data)->blp_page;
	}
	else
	{
		// CVC: Sorry, but I couldn't use PageStack in blb.h without bringing several headers,
		// so I resorted to void* for the param declaration.
		PageStack& stack2 = *static_cast<PageStack*>(stack);
		*length = static_cast<USHORT>(blb_pages->count() * sizeof(ULONG));
		*data = (UCHAR*) blb_pages->begin();

		// Figure out precedence pages, if any
		// hvlad: no need to maintain precedence for temporary data
		if (!PageSpace::isTemporary(blb_pg_space_id))
		{
			vcl::const_iterator ptr, end;
			for (ptr = blb_pages->begin(), end = blb_pages->end(); ptr < end; ++ptr)
			{
				stack2.push(PageNumber(blb_pg_space_id, *ptr));
			}
		}
	}
}

void blb::BLB_cancel()
{
	BLB_cancel(JRD_get_thread_data());
}

FB_SIZE_T blb::read(thread_db* tdbb, const FB_UINT64 position, void* buffer, FB_SIZE_T length)
{
	verifyPositionable();
	verifyReadable();
	setSeekPosition(position);

	auto* bytes = static_cast<UCHAR*>(buffer);
	FB_SIZE_T total = 0;
	while (total < length)
	{
		const auto chunk = static_cast<SLONG>(std::min<FB_SIZE_T>(MAX_SLONG, length - total));
		const ULONG count = BLB_get_data(tdbb, bytes + total, chunk, false);
		total += count;
		if (count < static_cast<ULONG>(chunk))
			break;
	}

	return total;
}

void blb::write(thread_db* tdbb, FB_UINT64 position, const void* buffer, const FB_SIZE_T length)
{
	SET_TDBB(tdbb);

	if (position > blb_length)
		position = blb_length;

	const auto* bytes = static_cast<const UCHAR*>(buffer);
	const auto overwritten = overwriteData(tdbb, position, bytes, length);
	blb_seek = position; // Act like BLB_lseek + BLB_put_segment
	blb_flags &= ~BLB_seek;

	if (length > overwritten)
		appendData(tdbb, bytes + overwritten, length - overwritten);
}
