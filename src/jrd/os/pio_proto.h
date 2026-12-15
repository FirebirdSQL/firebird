/*
 *	PROGRAM:	JRD Access Method
 *	MODULE:		pio_proto.h
 *	DESCRIPTION:	Prototype header file for unix.cpp, vms.cpp & winnt.cpp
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

#ifndef JRD_PIO_PROTO_H
#define JRD_PIO_PROTO_H

#include "../common/classes/fb_string.h"

namespace Jrd {
	class jrd_file;
	class Database;
	class BufferDesc;
}

namespace Ods {
	struct pag;
}

void	PIO_close(Jrd::jrd_file*);
Jrd::jrd_file*	PIO_create(Jrd::thread_db*, const Firebird::PathName&,
							const bool, const bool);
bool	PIO_expand(const TEXT*, USHORT, TEXT*, FB_SIZE_T);
bool	PIO_reservation_is_supported(const Jrd::jrd_file& file) noexcept;
bool	PIO_extend(Jrd::thread_db* tdbb, Jrd::jrd_file* file, ULONG extPages, USHORT pageSize);
void	PIO_flush(Jrd::thread_db*, Jrd::jrd_file*);
void	PIO_force_write(Jrd::jrd_file*, const bool);
ULONG	PIO_get_number_of_pages(const Jrd::jrd_file*, const USHORT);
bool	PIO_header(Jrd::thread_db*, UCHAR*, unsigned);
ULONG	PIO_init_data(Jrd::thread_db* tdbb, Jrd::jrd_file* file, Jrd::FbStatusVector* status_vector, ULONG startPage, ULONG initPages);
Jrd::jrd_file*	PIO_open(Jrd::thread_db*, const Firebird::PathName&,
						 const Firebird::PathName&);
bool	PIO_read(Jrd::thread_db*, Jrd::jrd_file*, Jrd::BufferDesc*, Ods::pag*, Jrd::FbStatusVector*);

#ifdef SUPERSERVER_V2
bool	PIO_read_ahead(Jrd::thread_db*, SLONG, SCHAR*, SLONG,
				   struct Jrd::phys_io_blk*, Jrd::FbStatusVector*);
bool	PIO_status(Jrd::thread_db*, struct Jrd::phys_io_blk*, Jrd::FbStatusVector*);
#endif

#ifdef SUPPORT_RAW_DEVICES
bool	PIO_on_raw_device(const Firebird::PathName&);
int		PIO_unlink(const Firebird::PathName&);
#else
inline bool PIO_on_raw_device(const Firebird::PathName&)
{
	return false;
}
#endif
bool	PIO_write(Jrd::thread_db*, Jrd::jrd_file*, Jrd::BufferDesc*, Ods::pag*, Jrd::FbStatusVector*);
bool	PIO_file_exists(const Firebird::PathName&);

enum class EXTENSION_STRATEGY
{
	RESERVATION_ONLY,           // Unwritten extents
	RESERVATION_WITH_EXTENSION, // Written extents
};
EXTENSION_STRATEGY PIO_get_extension_strategy(const Jrd::jrd_file& file) noexcept;

#endif // JRD_PIO_PROTO_H

