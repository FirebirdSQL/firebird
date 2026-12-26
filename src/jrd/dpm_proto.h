/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		dpm_proto.h
 *	DESCRIPTION:	Prototype header file for dpm.cpp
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
 */

#ifndef JRD_DPM_PROTO_H
#define JRD_DPM_PROTO_H

#include "../jrd/RecordNumber.h"
#include "../jrd/sbm.h"
#include "../jrd/vio_proto.h"
#include "../jrd/Resources.h"

// fwd. decl.
namespace Jrd
{
	class blb;
	class jrd_rel;
	struct record_param;
	class Record;
	class jrd_tra;
	struct win;

	// Store allocation policy types.  Parameter to DPM_store()
	// I don't see it stored, but since the first constant was 1, I'm using the same values in the enum.
	enum RecordStorageType
	{
		DPM_primary = 1,	// New primary record
		DPM_secondary,		// Chained version of primary record
		DPM_other			// Independent (or don't care) record
	};
}

namespace Ods
{
	struct pag;
	struct data_page;
}

Ods::pag* DPM_allocate(Jrd::thread_db*, Jrd::win*);
void	DPM_backout(Jrd::thread_db*, Jrd::record_param*);
void	DPM_backout_mark(Jrd::thread_db*, Jrd::record_param*, const Jrd::jrd_tra*);
double	DPM_cardinality(Jrd::thread_db*, Jrd::jrd_rel*, const Jrd::Format*);
bool	DPM_chain(Jrd::thread_db*, Jrd::record_param*, Jrd::record_param*);
void	DPM_create_relation(Jrd::thread_db*, Jrd::jrd_rel*);
ULONG	DPM_data_pages(Jrd::thread_db*, Jrd::jrd_rel*);
void	DPM_delete(Jrd::thread_db*, Jrd::record_param*, ULONG);
void	DPM_delete_relation(Jrd::thread_db*, Jrd::RelationPermanent*, Jrd::RelationPages*);
USHORT	DPM_reserve_pages(Jrd::thread_db*, Jrd::jrd_rel*, Jrd::win*);
bool	DPM_fetch(Jrd::thread_db*, Jrd::record_param*, USHORT);
bool	DPM_fetch_back(Jrd::thread_db*, Jrd::record_param*, USHORT, SSHORT);
void	DPM_fetch_fragment(Jrd::thread_db*, Jrd::record_param*, USHORT);
SINT64	DPM_gen_id(Jrd::thread_db*, SLONG, bool, SINT64);
bool	DPM_get(Jrd::thread_db*, Jrd::record_param*, SSHORT);
ULONG	DPM_get_blob(Jrd::thread_db*, Jrd::blb*, Jrd::jrd_rel*, RecordNumber, bool, ULONG);
void	DPM_mark_relation(Jrd::thread_db*, Jrd::jrd_rel*);
bool	DPM_next(Jrd::thread_db*, Jrd::record_param*, USHORT, Jrd::FindNextRecordScope);
void	DPM_pages(Jrd::thread_db*, MetaId, int, ULONG, const Jrd::PageNumber&);
#ifdef SUPERSERVER_V2
SLONG	DPM_prefetch_bitmap(Jrd::thread_db*, Jrd::jrd_rel*, Jrd::PageBitmap*, SLONG);
#endif
ULONG	DPM_pointer_pages(Jrd::thread_db*, Jrd::jrd_rel*);
void	DPM_scan_pages(Jrd::thread_db*, SCHAR pagType = 0, bool release = true);
void	DPM_scan_pages(Jrd::thread_db*, Jrd::RelationPermanent*, Jrd::RelationPages*,
	bool scanMarkers = true);
void	DPM_store(Jrd::thread_db*, Jrd::record_param*, Jrd::PageStack&, const Jrd::RecordStorageType type);
RecordNumber DPM_store_blob(Jrd::thread_db*, Jrd::blb*, Jrd::jrd_rel*, Jrd::Record*);
void	DPM_rewrite_header(Jrd::thread_db*, Jrd::record_param*);
void	DPM_scan_marker(Jrd::thread_db*, MetaId, bool release = false);
bool	DPM_moved_out(Jrd::thread_db*, MetaId, ULONG, TraNumber);
void	DPM_update(Jrd::thread_db*, Jrd::record_param*, Jrd::PageStack*, const Jrd::jrd_tra*);

void DPM_create_relation_pages(Jrd::thread_db*, Jrd::RelationPermanent*, Jrd::RelationPages*);
void DPM_delete_relation_pages(Jrd::thread_db*, Jrd::RelationPermanent*, Jrd::RelationPages*);

void DPM_copy_data(Jrd::thread_db* tdbb, Jrd::RelationPermanent*,
				   Jrd::RelationPages* orgPages, Jrd::RelationPages* newPages);

#endif // JRD_DPM_PROTO_H
