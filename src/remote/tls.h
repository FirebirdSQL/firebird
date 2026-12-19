/*
 *	PROGRAM:	Remote interface
 *	MODULE:		tls.h
 *	DESCRIPTION:	Native TLS under the wire protocol (Tls = Disabled | Enabled | Required).
 *
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  https://www.firebirdsql.org/en/initial-developer-s-public-license-version-1-0/
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  How it works
 *  ------------
 *  TLS runs between the socket and the existing wire protocol: packet_send() / packet_receive() in inet.cpp call
 *  Tls::send() / Tls::recv() instead of ::send() / ::recv() when the port has a TLS session. Everything above
 *  (XDR, compression, the wire-crypt plugins, authentication) is unchanged.
 *
 *  No protocol change is needed to tell TLS from plain on one port: every wire-protocol connection starts with the
 *  4-byte op_connect (first byte 0x00); every TLS connection starts with a handshake record (first byte 0x16). The
 *  server peeks one byte of a new connection and starts TLS or continues plain, as Tls allows.
 *
 *  OpenSSL 3 is used through its public API only, unmodified; with the OpenSSL FIPS provider configured
 *  (openssl.cnf), every algorithm comes from the validated module.
 *
 *  OpenSSL is not linked: libssl / libcrypto 3 are loaded at run time (ModuleLoader) on the first TLS connection, so
 *  a Firebird without OpenSSL installed starts and serves plain connections, and refuses a TLS connection with the
 *  reason. The OpenSSL headers are optional at build time (HAVE_OPENSSL_SSL_H): without them there is no TLS.
 */

#ifndef REMOTE_TLS_H
#define REMOTE_TLS_H

#include "../common/classes/fb_string.h"

#ifdef WIN_NT
#include <winsock2.h>
#else
typedef int SOCKET;
#endif

namespace Firebird { class Config; }

namespace Tls {

struct Session;		// one TLS connection (opaque)

// The first byte of a new server connection, peeked
enum FirstByte { FIRST_TLS, FIRST_PLAIN, FIRST_NONE };

// Client: TLS handshake on a connected socket. Returns the session, or nullptr with the reason in err.
// verifyName = the host name the server certificate must carry (checked when TlsCaFile is set).
// user = the login being connected: a client TlsCertificateFile / TlsKeyFile containing %u names one certificate per login
// (%u = the login in lower case), so one program that logs in as several users presents each user's own certificate.
// notTls (on failure) = true only when the server never answered TLS (no ServerHello: a server without Tls closes or
// answers in the wire protocol). Every other failure -- a certificate that does not verify, the wrong host name, a
// revoked certificate, a local file that does not load -- leaves it false: Tls = Enabled may fall back to a plain
// connection only in the first case, never in the others (a man in the middle could otherwise force plaintext).
Session* clientStart(SOCKET s, const char* verifyName, const Firebird::Config* conf, unsigned timeoutSec,
	Firebird::string& err, bool& notTls, const char* user = nullptr);

// The login of the connection this thread is opening (INET_analyze sets it before connecting; tls_client reads it)
void setConnectUser(const char* user);
const char* getConnectUser();

// Server: what the client sent first (waits up to timeoutSec for it)
FirstByte peekFirst(SOCKET s, unsigned timeoutSec);

// Server: TLS handshake on an accepted socket whose first byte was 0x16 (blocking; a process / thread per connection)
Session* serverStart(SOCKET s, const Firebird::Config* conf, unsigned timeoutSec, Firebird::string& err);

// Server, non-blocking (the SuperServer listener serves every connection from one thread, so it must never wait for
// one client): peekNow() = the first byte if it has arrived (FIRST_NONE = nothing / closed); serverBegin() = a session
// with no I/O yet; serverStep() = advance the handshake with what has arrived, never waiting.
FirstByte peekNow(SOCKET s);
Session* serverBegin(SOCKET s, const Firebird::Config* conf, Firebird::string& err);
enum Step { STEP_DONE, STEP_WAIT, STEP_FAILED };
Step serverStep(Session* t, Firebird::string& err);

// Like ::recv() / ::send(): > 0 = bytes, 0 = closed by the peer, -1 = error (errno set; EINTR = retry)
int recv(Session* t, void* buffer, int length);
int send(Session* t, const void* buffer, int length);

// Decrypted bytes waiting in the session (the socket may show nothing to read)
bool pending(const Session* t);

// Server, SuperServer listener: may recv() run now without waiting? Called when select() reports the socket
// readable: reads what has arrived without blocking. false = only part of a TLS record is here -- back to select()
// (a client that sends part of a record and stops must not hold up the listener thread and every other connection).
// true = decrypted data, or the end of the connection / an error, which the next recv() reports at once.
bool readable(Session* t);

// The negotiated protocol and cipher, for the log and MON$ ("TLSv1.3 TLS_AES_256_GCM_SHA384")
Firebird::string describe(const Session* t);

// The client certificate that passed verification (the server checks one only when TlsCaFile is set): subject and
// issuer in RFC 2253 form, the serial number in hex, and the subject's Common Name -- the login it stands for
// (TlsCertificateUser = Match). false = none.
bool peerIdentity(const Session* t, Firebird::string& subject, Firebird::string& issuer, Firebird::string& serial,
	Firebird::string& user);

// Threads: one thread may read while another writes (the client sends op_cancel while a reader waits) -- each
// session has a lock; a reader waits for socket data WITHOUT it and decrypts under it.

// disconnect(): sends close_notify (best effort, never waiting: when another thread is inside send() -- a peer that
// stopped reading -- no close_notify is sent, and the socket shutdown() that follows ends that send()); the session
// stays allocated -- another thread may still be in recv()
void notifyClose(Session* t);

// the port's destructor (nobody can use the session any more): frees it without writing to the socket, whose number
// may already belong to a newer connection
void release(Session*& t);

} // namespace Tls

#endif // REMOTE_TLS_H
