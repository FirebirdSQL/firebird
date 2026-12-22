/*
 *	PROGRAM:	Remote interface
 *	MODULE:		tls.cpp
 *	DESCRIPTION:	Native TLS under the wire protocol -- see tls.h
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
 */

#include "firebird.h"
#include "../remote/tls.h"
#include "../common/config/config.h"
#include "../common/classes/locks.h"
#include "../common/classes/GenericMap.h"
#include "../common/classes/init.h"

#ifdef HAVE_OPENSSL_SSL_H	// no OpenSSL headers when built: TLS is refused with the reason, plain connections unchanged
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include "../common/os/mod_loader.h"
#endif
#include "../common/utils_proto.h"

#include <atomic>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#ifndef WIN_NT
#include <unistd.h>
#else
#include <io.h>
#define access _access
#define R_OK 4
#endif

#ifdef WIN_NT
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <poll.h>
#include <fcntl.h>
#endif

using namespace Firebird;

#ifdef HAVE_OPENSSL_SSL_H
// OpenSSL is LOADED AT RUN TIME (libssl / libcrypto 3, through Firebird's module loader, as common/classes/zip.cpp loads
// zlib), never linked: a Firebird without OpenSSL installed starts and serves plain connections; a connection that needs
// TLS is then refused with the reason. The headers give the types, constants and macros; every OpenSSL function this
// file calls (these, found by "nm -u" on the object) is a pointer in OsslApi, and its name is redirected to it below --
// a header macro such as SSL_CTX_set_min_proto_version expands to SSL_CTX_ctrl, which is redirected too.
#define SB_OSSL_FUNCS(F) \
	F(ASN1_INTEGER_to_BN) \
	F(ASN1_STRING_to_UTF8) \
	F(BIO_clear_flags) \
	F(BIO_ctrl) \
	F(BIO_free) \
	F(BIO_get_data) \
	F(BIO_get_init) \
	F(BIO_get_new_index) \
	F(BIO_get_shutdown) \
	F(BIO_meth_new) \
	F(BIO_meth_set_ctrl) \
	F(BIO_meth_set_destroy) \
	F(BIO_meth_set_read_ex) \
	F(BIO_meth_set_write_ex) \
	F(BIO_new) \
	F(BIO_new_file) \
	F(BIO_s_mem) \
	F(BIO_set_data) \
	F(BIO_set_flags) \
	F(BIO_set_init) \
	F(BIO_set_shutdown) \
	F(BIO_test_flags) \
	F(BN_bn2hex) \
	F(BN_free) \
	F(CRYPTO_free) \
	F(ERR_clear_error) \
	F(ERR_error_string_n) \
	F(ERR_get_error) \
	F(OPENSSL_init_ssl) \
	F(OSSL_LIB_CTX_free) \
	F(OSSL_LIB_CTX_load_config) \
	F(OSSL_LIB_CTX_new) \
	F(PEM_read_bio_X509) \
	F(SSL_CIPHER_get_name) \
	F(SSL_CTX_check_private_key) \
	F(SSL_CTX_ctrl) \
	F(SSL_CTX_free) \
	F(SSL_CTX_up_ref) \
	F(SSL_CTX_get_cert_store) \
	F(SSL_CTX_load_verify_locations) \
	F(SSL_CTX_new_ex) \
	F(SSL_CTX_set_cipher_list) \
	F(SSL_CTX_set_ciphersuites) \
	F(SSL_CTX_set_options) \
	F(SSL_CTX_set_verify) \
	F(SSL_CTX_use_PrivateKey_file) \
	F(SSL_CTX_use_certificate_chain_file) \
	F(SSL_accept) \
	F(SSL_connect) \
	F(SSL_ctrl) \
	F(SSL_do_handshake) \
	F(SSL_free) \
	F(SSL_get1_peer_certificate) \
	F(SSL_get_current_cipher) \
	F(SSL_get_error) \
	F(SSL_get_fd) \
	F(SSL_get_server_random) \
	F(SSL_get_verify_result) \
	F(SSL_get_version) \
	F(SSL_new) \
	F(SSL_peek) \
	F(SSL_pending) \
	F(SSL_read) \
	F(SSL_set1_host) \
	F(SSL_set_accept_state) \
	F(SSL_set_bio) \
	F(SSL_set_fd) \
	F(SSL_shutdown) \
	F(SSL_write) \
	F(TLS_client_method) \
	F(TLS_server_method) \
	F(X509_LOOKUP_file) \
	F(X509_NAME_ENTRY_get_data) \
	F(X509_NAME_get_entry) \
	F(X509_NAME_get_index_by_NID) \
	F(X509_NAME_print_ex) \
	F(X509_STORE_add_lookup) \
	F(X509_STORE_set_flags) \
	F(X509_check_purpose) \
	F(X509_free) \
	F(X509_get0_serialNumber) \
	F(X509_get_issuer_name) \
	F(X509_get_subject_name) \
	F(X509_load_crl_file) \
	F(X509_verify_cert_error_string) \
	F(SSL_CTX_sess_set_new_cb) \
	F(SSL_CTX_set_max_early_data) \
	F(SSL_CTX_set_num_tickets) \
	F(SSL_CTX_set_recv_max_early_data) \
	F(SSL_CTX_set_session_id_context) \
	F(SSL_CTX_set_timeout) \
	F(SSL_SESSION_free) \
	F(SSL_SESSION_is_resumable) \
	F(SSL_get_SSL_CTX) \
	F(SSL_get_servername) \
	F(SSL_set_session) \
	F(SSL_session_reused)

namespace {

struct OsslApi
{
#define SB_OSSL_DECL(n) decltype(&::n) n = nullptr;
	SB_OSSL_FUNCS(SB_OSSL_DECL)
#undef SB_OSSL_DECL
};
OsslApi ossl;

// The two libraries, loaded once on the first TLS use (never at startup: a program that never uses TLS never loads them)
// and never unloaded (OpenSSL pins itself and advises against unloading; its exit handlers stay valid).
class OsslLib
{
public:
	explicit OsslLib(MemoryPool& p)
		: err(p)
	{
#ifdef WIN_NT
#ifdef _WIN64
		PathName cryptoName("libcrypto-3-x64.dll"), sslName("libssl-3-x64.dll");
#else
		PathName cryptoName("libcrypto-3.dll"), sslName("libssl-3.dll");
#endif
#elif defined(DARWIN)
		PathName cryptoName("libcrypto.3.dylib"), sslName("libssl.3.dylib");
#else
		PathName cryptoName("libcrypto.so.3"), sslName("libssl.so.3");
#endif
		ISC_STATUS_ARRAY st;
#ifdef DARWIN
		// dlopen of a bare name searches the DYLD_* paths and the fallback /usr/local/lib:/usr/lib only (and not even
		// that when DYLD_FALLBACK_LIBRARY_PATH is set); macOS ships no OpenSSL 3, so the package managers' directories
		// are tried too: Homebrew on Apple silicon, Homebrew on Intel (openssl@3 is keg-only: its opt/ directory always
		// holds it, the shared lib/ only when linked), MacPorts. libssl comes from libcrypto's directory.
		static const char* const dirs[] = {"", "/opt/homebrew/opt/openssl@3/lib/", "/opt/homebrew/lib/",
			"/usr/local/opt/openssl@3/lib/", "/usr/local/lib/", "/opt/local/lib/"};
#else
		static const char* const dirs[] = {""};
#endif
		for (const char* dir : dirs)
		{
			PathName cryptoPath(PathName(dir) + cryptoName);
			crypto = ModuleLoader::fixAndLoadModule(st, cryptoPath);		// first: libssl needs it
			if (crypto)
			{
				PathName sslPath(PathName(dir) + sslName);
				ssl = ModuleLoader::fixAndLoadModule(st, sslPath);
				break;
			}
		}
		if (!crypto || !ssl)
		{
			err.printf("Tls: OpenSSL 3 is not installed (%s cannot be loaded)", crypto ? sslName.c_str() : cryptoName.c_str());
			return;
		}
#define SB_OSSL_FIND(n) \
		if (!(ossl.n = (decltype(ossl.n)) sym(st, #n))) \
		{ \
			err.printf("Tls: %s has no %s (OpenSSL 3 is needed)", sslName.c_str(), #n); \
			return; \
		}
		SB_OSSL_FUNCS(SB_OSSL_FIND)
#undef SB_OSSL_FIND
		loaded = true;
	}

	~OsslLib()
	{
		crypto.release();	// kept loaded to the end of the process (see above)
		ssl.release();
	}

	bool loaded = false;
	string err;		// why not, when not loaded

private:
	void* sym(ISC_STATUS* st, const char* name)
	{
		void* p = ssl->findSymbol(st, name);
		return p ? p : crypto->findSymbol(st, name);
	}

	AutoPtr<ModuleLoader::Module> crypto, ssl;
};

InitInstance<OsslLib> osslLib;

} // anonymous namespace

// every OpenSSL function name below means the loaded one
#define ASN1_INTEGER_to_BN ossl.ASN1_INTEGER_to_BN
#define ASN1_STRING_to_UTF8 ossl.ASN1_STRING_to_UTF8
#define BIO_clear_flags ossl.BIO_clear_flags
#define BIO_ctrl ossl.BIO_ctrl
#define BIO_free ossl.BIO_free
#define BIO_get_data ossl.BIO_get_data
#define BIO_get_init ossl.BIO_get_init
#define BIO_get_new_index ossl.BIO_get_new_index
#define BIO_get_shutdown ossl.BIO_get_shutdown
#define BIO_meth_new ossl.BIO_meth_new
#define BIO_meth_set_ctrl ossl.BIO_meth_set_ctrl
#define BIO_meth_set_destroy ossl.BIO_meth_set_destroy
#define BIO_meth_set_read_ex ossl.BIO_meth_set_read_ex
#define BIO_meth_set_write_ex ossl.BIO_meth_set_write_ex
#define BIO_new ossl.BIO_new
#define BIO_new_file ossl.BIO_new_file
#define BIO_s_mem ossl.BIO_s_mem
#define BIO_set_data ossl.BIO_set_data
#define BIO_set_flags ossl.BIO_set_flags
#define BIO_set_init ossl.BIO_set_init
#define BIO_set_shutdown ossl.BIO_set_shutdown
#define BIO_test_flags ossl.BIO_test_flags
#define BN_bn2hex ossl.BN_bn2hex
#define BN_free ossl.BN_free
#define CRYPTO_free ossl.CRYPTO_free
#define ERR_clear_error ossl.ERR_clear_error
#define ERR_error_string_n ossl.ERR_error_string_n
#define ERR_get_error ossl.ERR_get_error
#define OPENSSL_init_ssl ossl.OPENSSL_init_ssl
#define OSSL_LIB_CTX_free ossl.OSSL_LIB_CTX_free
#define OSSL_LIB_CTX_load_config ossl.OSSL_LIB_CTX_load_config
#define OSSL_LIB_CTX_new ossl.OSSL_LIB_CTX_new
#define PEM_read_bio_X509 ossl.PEM_read_bio_X509
#define SSL_CIPHER_get_name ossl.SSL_CIPHER_get_name
#define SSL_CTX_check_private_key ossl.SSL_CTX_check_private_key
#define SSL_CTX_sess_set_new_cb ossl.SSL_CTX_sess_set_new_cb
#define SSL_CTX_set_max_early_data ossl.SSL_CTX_set_max_early_data
#define SSL_CTX_set_num_tickets ossl.SSL_CTX_set_num_tickets
#define SSL_CTX_set_recv_max_early_data ossl.SSL_CTX_set_recv_max_early_data
#define SSL_CTX_set_session_id_context ossl.SSL_CTX_set_session_id_context
#define SSL_CTX_set_timeout ossl.SSL_CTX_set_timeout
#define SSL_SESSION_free ossl.SSL_SESSION_free
#define SSL_SESSION_is_resumable ossl.SSL_SESSION_is_resumable
#define SSL_get_SSL_CTX ossl.SSL_get_SSL_CTX
#define SSL_get_servername ossl.SSL_get_servername
#define SSL_set_session ossl.SSL_set_session
#define SSL_session_reused ossl.SSL_session_reused
#define SSL_CTX_ctrl ossl.SSL_CTX_ctrl
#define SSL_CTX_free ossl.SSL_CTX_free
#define SSL_CTX_up_ref ossl.SSL_CTX_up_ref
#define SSL_CTX_get_cert_store ossl.SSL_CTX_get_cert_store
#define SSL_CTX_load_verify_locations ossl.SSL_CTX_load_verify_locations
#define SSL_CTX_new_ex ossl.SSL_CTX_new_ex
#define SSL_CTX_set_cipher_list ossl.SSL_CTX_set_cipher_list
#define SSL_CTX_set_ciphersuites ossl.SSL_CTX_set_ciphersuites
#define SSL_CTX_set_options ossl.SSL_CTX_set_options
#define SSL_CTX_set_verify ossl.SSL_CTX_set_verify
#define SSL_CTX_use_PrivateKey_file ossl.SSL_CTX_use_PrivateKey_file
#define SSL_CTX_use_certificate_chain_file ossl.SSL_CTX_use_certificate_chain_file
#define SSL_accept ossl.SSL_accept
#define SSL_connect ossl.SSL_connect
#define SSL_ctrl ossl.SSL_ctrl
#define SSL_do_handshake ossl.SSL_do_handshake
#define SSL_free ossl.SSL_free
#define SSL_get1_peer_certificate ossl.SSL_get1_peer_certificate
#define SSL_get_current_cipher ossl.SSL_get_current_cipher
#define SSL_get_error ossl.SSL_get_error
#define SSL_get_fd ossl.SSL_get_fd
#define SSL_get_server_random ossl.SSL_get_server_random
#define SSL_get_verify_result ossl.SSL_get_verify_result
#define SSL_get_version ossl.SSL_get_version
#define SSL_new ossl.SSL_new
#define SSL_peek ossl.SSL_peek
#define SSL_pending ossl.SSL_pending
#define SSL_read ossl.SSL_read
#define SSL_set1_host ossl.SSL_set1_host
#define SSL_set_accept_state ossl.SSL_set_accept_state
#define SSL_set_bio ossl.SSL_set_bio
#define SSL_set_fd ossl.SSL_set_fd		// Windows only (bindSocket); loaded everywhere, part of libssl 3
#define SSL_shutdown ossl.SSL_shutdown
#define SSL_write ossl.SSL_write
#define TLS_client_method ossl.TLS_client_method
#define TLS_server_method ossl.TLS_server_method
#define X509_LOOKUP_file ossl.X509_LOOKUP_file
#define X509_NAME_ENTRY_get_data ossl.X509_NAME_ENTRY_get_data
#define X509_NAME_get_entry ossl.X509_NAME_get_entry
#define X509_NAME_get_index_by_NID ossl.X509_NAME_get_index_by_NID
#define X509_NAME_print_ex ossl.X509_NAME_print_ex
#define X509_STORE_add_lookup ossl.X509_STORE_add_lookup
#define X509_STORE_set_flags ossl.X509_STORE_set_flags
#define X509_check_purpose ossl.X509_check_purpose
#define X509_free ossl.X509_free
#define X509_get0_serialNumber ossl.X509_get0_serialNumber
#define X509_get_issuer_name ossl.X509_get_issuer_name
#define X509_get_subject_name ossl.X509_get_subject_name
#define X509_load_crl_file ossl.X509_load_crl_file
#define X509_verify_cert_error_string ossl.X509_verify_cert_error_string
#endif // HAVE_OPENSSL_SSL_H

namespace Tls {

#ifdef HAVE_OPENSSL_SSL_H
struct Session
{
	SSL* ssl;
	SOCKET sock;
	Mutex lock;			// one OpenSSL call at a time on this connection
	std::atomic<bool> closed;	// close_notify sent (or skipped): set by notifyClose, which may not get the lock
	// what readable() found, for the recv() that follows it on the same (listener) thread: the end of the
	// connection, or the error to report -- recv() returns it at once instead of waiting for bytes that never come
	bool readEof;
	int readErr;
};
#endif

namespace {

const unsigned char TLS_HANDSHAKE_RECORD = 0x16;

#ifdef HAVE_OPENSSL_SSL_H

// One SSL_CTX per (role, certificate, key, CA, client certificate rule, CRL) -- built once, shared by every
// connection with those settings; rebuilt when one of the files changes (a renewed certificate, a new CRL), so a
// revocation takes effect for the next connection without a restart. A replaced context is freed by OpenSSL when its
// last connection ends (SSL_new holds a reference).
Mutex* ctxMutex = nullptr;
GenericMap<Pair<Left<string, SSL_CTX*> > >* ctxCache = nullptr;
GenericMap<Pair<Full<string, string> > >* ctxStamp = nullptr;	// id -> the files' modification times when built -- Full: BOTH strings in the pool (Left builds only the key there; debug builds abort)

// Firebird's OWN OpenSSL library context, from <install>/ssl/firebird-openssl.cnf (the FIPS provider + default_properties
// fips=yes as shipped) -- every SSL_CTX is made in it. The server AND the client are then held to the FIPS module on
// every platform without OPENSSL_CONF: a Windows program that loads fbclient.dll has no system FIPS mode and rarely that
// variable. The host program's own OpenSSL use (its default context) is not touched. No file = the default context, as
// before (on RHEL the platform's FIPS mode applies). A file that does not load fails CLOSED: no TLS context, no
// connection -- never a silent fall back to non-FIPS cryptography.
// Client session resumption: the last resumable session per (TLS context, server name), handed to the next connection
// to that server (TLS 1.3: a ticket, used once; the server sends a new one). A reconnect then skips the certificate
// exchange but still makes a fresh ECDHE key. Emptied whenever a client context is rebuilt (a renewed certificate, a new
// CA bundle or CRL), so a session made under the old settings never skips the new checks. 0-RTT early data: never.
Mutex* sessMutex = nullptr;
GenericMap<Pair<Left<string, SSL_SESSION*> > >* sessCache = nullptr;

void sessKey(string& key, SSL_CTX* ctx, const char* name)
{
	key.printf("%p|%s", (void*) ctx, name);
}

int newClientSession(SSL* ssl, SSL_SESSION* sess)
{
	const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
	if (!name || !*name || !SSL_SESSION_is_resumable(sess))
		return 0;		// not kept: OpenSSL frees it
	string key;
	sessKey(key, SSL_get_SSL_CTX(ssl), name);
	MutexLockGuard guard(*sessMutex, FB_FUNCTION);
	SSL_SESSION** old = sessCache->get(key);
	if (old)
	{
		SSL_SESSION_free(*old);
		*old = sess;
	}
	else
		sessCache->put(key, sess);
	return 1;			// kept: this reference is ours now
}

void purgeClientSessions()
{
	MutexLockGuard guard(*sessMutex, FB_FUNCTION);
	GenericMap<Pair<Left<string, SSL_SESSION*> > >::Accessor acc(sessCache);
	if (acc.getFirst())
	{
		do
			SSL_SESSION_free(acc.current()->second);
		while (acc.getNext());
	}
	sessCache->clear();
}

OSSL_LIB_CTX* libCtx = nullptr;
GlobalPtr<string> libCtxErr;	// a pool string: a plain global Firebird::string fails the stack check of debug builds (AutoStorage)

#ifndef WIN_NT
// The socket under a TLS session, for OpenSSL: like its own socket BIO, but writes never raise SIGPIPE (MSG_NOSIGNAL,
// as the plain wire protocol sends). A peer that has closed then gives the writer EPIPE -- an error it reports -- not
// a signal that ends the process (isql, gbak and other tools have no SIGPIPE handler).
int sockWrite(BIO* b, const char* data, size_t len, size_t* written)
{
	BIO_clear_retry_flags(b);
#ifdef MSG_NOSIGNAL
	const ssize_t n = ::send(BIO_get_fd(b, nullptr), data, len, MSG_NOSIGNAL);
#else
	const ssize_t n = ::send(BIO_get_fd(b, nullptr), data, len, 0);
#endif
	if (n < 0)
	{
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			BIO_set_retry_write(b);
		*written = 0;
		return 0;
	}
	*written = (size_t) n;
	return 1;
}

int sockRead(BIO* b, char* data, size_t len, size_t* readBytes)
{
	BIO_clear_retry_flags(b);
	const ssize_t n = ::recv(BIO_get_fd(b, nullptr), data, len, 0);
	if (n < 0)
	{
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			BIO_set_retry_read(b);
		*readBytes = 0;
		return 0;
	}
	if (n == 0)
		BIO_set_flags(b, BIO_FLAGS_IN_EOF);
	*readBytes = (size_t) n;
	return n > 0 ? 1 : 0;
}

long sockCtrl(BIO* b, int cmd, long num, void* ptr)
{
	switch (cmd)
	{
	case BIO_C_SET_FD:
		BIO_set_data(b, (void*) (intptr_t) *(int*) ptr);
		BIO_set_shutdown(b, (int) num);
		BIO_set_init(b, 1);
		return 1;
	case BIO_C_GET_FD:
		if (!BIO_get_init(b))
			return -1;
		if (ptr)
			*(int*) ptr = (int) (intptr_t) BIO_get_data(b);
		return (long) (intptr_t) BIO_get_data(b);
	case BIO_CTRL_GET_CLOSE:
		return BIO_get_shutdown(b);
	case BIO_CTRL_SET_CLOSE:
		BIO_set_shutdown(b, (int) num);
		return 1;
	case BIO_CTRL_EOF:
		return BIO_test_flags(b, BIO_FLAGS_IN_EOF) ? 1 : 0;
	case BIO_CTRL_DUP:
	case BIO_CTRL_FLUSH:
		return 1;
	default:
		return 0;
	}
}

int sockDestroy(BIO* b)
{
	// the socket belongs to the port (closed by inet.cpp), never to the BIO
	BIO_set_init(b, 0);
	BIO_set_data(b, nullptr);
	return 1;
}

BIO_METHOD* sockMethod = nullptr;	// built once in initOnce

// SSL_set_fd with the BIO above; false = no memory
bool bindSocket(SSL* ssl, SOCKET s)
{
	BIO* bio = BIO_new(sockMethod);
	if (!bio)
		return false;
	int fd = (int) s;
	BIO_ctrl(bio, BIO_C_SET_FD, BIO_NOCLOSE, &fd);
	SSL_set_bio(ssl, bio, bio);		// the SSL owns the BIO now
	return true;
}
#else
bool bindSocket(SSL* ssl, SOCKET s)
{
	return SSL_set_fd(ssl, (int) s) == 1;
}
#endif

void initOnce()
{
	static bool done = false;
	static Mutex initMutex;
	MutexLockGuard guard(initMutex, FB_FUNCTION);
	if (done)
		return;
	if (!osslLib().loaded)
	{
		done = true;	// no OpenSSL: getContext refuses every TLS connection with the reason; nothing else is set up
		return;
	}
	OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr);
#ifndef WIN_NT
	sockMethod = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR, "Firebird socket");
	BIO_meth_set_write_ex(sockMethod, sockWrite);
	BIO_meth_set_read_ex(sockMethod, sockRead);
	BIO_meth_set_ctrl(sockMethod, sockCtrl);
	BIO_meth_set_destroy(sockMethod, sockDestroy);
#endif
	ctxMutex = FB_NEW_POOL(*getDefaultMemoryPool()) Mutex;
	ctxCache = FB_NEW_POOL(*getDefaultMemoryPool()) GenericMap<Pair<Left<string, SSL_CTX*> > >(*getDefaultMemoryPool());
	ctxStamp = FB_NEW_POOL(*getDefaultMemoryPool()) GenericMap<Pair<Full<string, string> > >(*getDefaultMemoryPool());
	sessMutex = FB_NEW_POOL(*getDefaultMemoryPool()) Mutex;
	sessCache = FB_NEW_POOL(*getDefaultMemoryPool()) GenericMap<Pair<Left<string, SSL_SESSION*> > >(*getDefaultMemoryPool());
	const PathName cnf = fb_utils::getPrefix(IConfigManager::DIR_CONF, "ssl/firebird-openssl.cnf");
	if (access(cnf.c_str(), 0) == 0)	// exists (mode 0 = F_OK on POSIX and MSVC); an unreadable file fails closed below
	{
		libCtx = OSSL_LIB_CTX_new();
		if (!libCtx || !OSSL_LIB_CTX_load_config(libCtx, cnf.c_str()))
		{
			libCtxErr->printf("Tls: the OpenSSL configuration %s does not load", cnf.c_str());
			for (unsigned long e; (e = ERR_get_error()) != 0; )
			{
				char buf[256];
				ERR_error_string_n(e, buf, sizeof(buf));
				libCtxErr->append("; ");
				libCtxErr->append(buf);
			}
			if (libCtx)
				OSSL_LIB_CTX_free(libCtx);
			libCtx = nullptr;
		}
	}
	done = true;
}

// Every queued OpenSSL error, oldest first, "; " between; clears the queue
string sslErrors(const char* what)
{
	string s(what);
	unsigned long e;
	char buf[256];
	bool first = true;
	while ((e = ERR_get_error()) != 0)
	{
		ERR_error_string_n(e, buf, sizeof(buf));
		s += first ? ": " : "; ";
		s += buf;
		first = false;
	}
	return s;
}

// the socket error the wire layer reads back (INET_ERRNO: errno; on Windows WSAGetLastError())
int fail(int e)
{
#ifdef WIN_NT
	WSASetLastError(e == EINTR ? WSAEINTR : e == ECONNRESET ? WSAECONNRESET : WSAECONNABORTED);
#endif
	errno = e;
	return -1;
}

// wait until the socket has something to read (or fails); without the session lock
bool waitReadable(SOCKET s)
{
#ifdef WIN_NT
	WSAPOLLFD pf;
	pf.fd = s;
	pf.events = POLLRDNORM;
	pf.revents = 0;
	return WSAPoll(&pf, 1, -1) > 0;
#else
	pollfd pf;
	pf.fd = s;
	pf.events = POLLIN;
	pf.revents = 0;
	int n;
	do {
		n = poll(&pf, 1, -1);
	} while (n < 0 && errno == EINTR);
	return n > 0;
#endif
}

const char* confStr(const char* v)
{
	return (v && *v) ? v : nullptr;
}

// "size.mtime" of a file ("-" when absent): a change means the context is rebuilt
void addStamp(string& stamp, const char* file)
{
	struct stat st;
	string one("-");
	if (file && stat(file, &st) == 0)
		one.printf("%lld.%lld", (long long) st.st_size, (long long) st.st_mtime);
	stamp += one;
	stamp += '|';
}

// a client certificate / key path with %u: the login in lower case put in its place (letters, digits, _ $ - . only --
// a login can never name a file outside the configured folder); false + err when there is no usable login
bool perUserPath(const char* path, const char* user, string& out, string& err)
{
	out = path;
	if (!strstr(path, "%u"))
		return true;
	string login(user ? user : "");
	login.trim();
	login.lower();
	if (login.isEmpty())
	{
		err.printf("Tls: %s names a certificate per login (%%u), but this connection has no user name", path);
		return false;
	}
	for (FB_SIZE_T i = 0; i < login.length(); ++i)
	{
		const char c = login[i];
		if (!(isalnum((unsigned char) c) || c == '_' || c == '$' || c == '-' || c == '.') || (c == '.' && i == 0))
		{
			err.printf("Tls: the login \"%s\" cannot name a certificate file", login.c_str());
			return false;
		}
	}
	FB_SIZE_T pos;
	while ((pos = out.find("%u")) != string::npos)
		out.replace(pos, 2, login);
	return true;
}

// true when the first certificate in the file may authenticate a TLS client (no extended key usage, or clientAuth).
// Read through a BIO, never a FILE*: on Windows a FILE* from this module's C runtime handed to the OpenSSL DLL goes
// through OPENSSL_Uplink, which needs applink.c in the APPLICATION -- fbclient.dll cannot supply it, and every program
// that loaded the client died "no OPENSSL_Applink" on its first client-certificate connection.
bool clientUsable(const char* certFile)
{
	BIO* f = BIO_new_file(certFile, "r");
	if (!f)
		return true;	// the load below names the problem
	X509* x = PEM_read_bio_X509(f, nullptr, nullptr, nullptr);
	BIO_free(f);
	if (!x)
		return true;
	const bool ok = X509_check_purpose(x, X509_PURPOSE_SSL_CLIENT, 0) == 1;
	X509_free(x);
	return ok;
}

// The shared context for this role and these files; nullptr + err when a file is missing or unusable.
// The caller gets its OWN reference (SSL_CTX_up_ref under ctxMutex) and frees it (CtxRef) once SSL_new has taken one:
// another thread that finds a file changed may replace and free the cached context at any moment after the lock.
SSL_CTX* getContext(bool server, const Config* conf, string& err, const char* user = nullptr)
{
	if (!osslLib().loaded)
	{
		err = osslLib().err;
		return nullptr;
	}
	const char* certConf = confStr(conf ? conf->getTlsCertificateFile() : nullptr);
	const char* keyConf = confStr(conf ? conf->getTlsKeyFile() : nullptr);
	string certPath, keyPath;
	if (!server)	// the client: one certificate per login when the path says %u
	{
		if ((certConf && !perUserPath(certConf, user, certPath, err)) || (keyConf && !perUserPath(keyConf, user, keyPath, err)))
			return nullptr;
	}
	else
	{
		certPath = certConf ? certConf : "";
		keyPath = keyConf ? keyConf : "";
	}
	const char* cert = certPath.hasData() ? certPath.c_str() : nullptr;
	const char* key = keyPath.hasData() ? keyPath.c_str() : nullptr;
	const char* ca = confStr(conf ? conf->getTlsCaFile() : nullptr);

	if (server && !cert)
	{
		err = "Tls: TlsCertificateFile is not set -- the server has no certificate to present";
		return nullptr;
	}

	const char* crl = confStr(conf ? conf->getTlsCrlFile() : nullptr);
	const bool needClientCert = server && conf && conf->getTlsClientCertificateRequired();
	const bool allow12 = conf && conf->getTlsAllow12();	// TlsMinVersion = 1.2; default 1.3

	if (needClientCert && !ca)
	{
		err = "Tls: TlsClientCertificate = Required needs TlsCaFile -- the authorities whose client certificates are accepted";
		return nullptr;
	}

	string id;
	id.printf("%c|%s|%s|%s|%c|%s|%c", server ? 'S' : 'C', cert ? cert : "", key ? key : "", ca ? ca : "",
		needClientCert ? 'R' : 'O', crl ? crl : "", allow12 ? '2' : '3');
	string stamp;
	addStamp(stamp, cert);
	addStamp(stamp, key);
	addStamp(stamp, ca);
	addStamp(stamp, crl);

	MutexLockGuard guard(*ctxMutex, FB_FUNCTION);
	SSL_CTX** found = ctxCache->get(id);
	string* builtStamp = ctxStamp->get(id);
	if (found && builtStamp && *builtStamp == stamp)
	{
		SSL_CTX_up_ref(*found);
		return *found;
	}

	if (libCtxErr->hasData())
	{
		err = libCtxErr->c_str();
		return nullptr;
	}
	SSL_CTX* ctx = SSL_CTX_new_ex(libCtx, nullptr, server ? TLS_server_method() : TLS_client_method());
	if (!ctx)
	{
		err = sslErrors("Tls: SSL_CTX_new");
		return nullptr;
	}
	// TLS 1.3 only (TlsMinVersion = 1.2: also TLS 1.2, with the same AES-GCM / ECDHE limits below); no compression; no
	// renegotiation; a peer closing without close_notify = end of data
	SSL_CTX_set_min_proto_version(ctx, allow12 ? TLS1_2_VERSION : TLS1_3_VERSION);
	SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_IGNORE_UNEXPECTED_EOF);
	SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
	// Session resumption, never 0-RTT: early data can be replayed by anyone who recorded it, so neither side accepts or
	// sends any. A resumed handshake still needs ECDHE (OpenSSL's default psk_dhe_ke; SSL_OP_ALLOW_NO_DHE_KEX not set).
	SSL_CTX_set_max_early_data(ctx, 0);
	SSL_CTX_set_recv_max_early_data(ctx, 0);
	if (server)
	{
		// one ticket per handshake, valid 10 minutes: a reconnect skips the certificate exchange; a session made before a
		// certificate was revoked can be resumed for at most that long. The context id lets sessions of connections whose
		// client certificate was verified be resumed (OpenSSL refuses them without one).
		static const unsigned char SID_CTX[] = "fbwire";
		SSL_CTX_set_session_id_context(ctx, SID_CTX, sizeof(SID_CTX) - 1);
		SSL_CTX_set_num_tickets(ctx, 1);
		SSL_CTX_set_timeout(ctx, 600);
	}
	else
	{
		SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
		SSL_CTX_sess_set_new_cb(ctx, newClientSession);
	}
	// approved algorithms only: authenticated encryption (AES-GCM) with
	// ECDHE on the NIST curves P-384 / P-256 -- no CBC, no ChaCha20, no X25519, no static RSA key exchange
	bool ok = SSL_CTX_set_ciphersuites(ctx, "TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256") == 1 &&
		SSL_CTX_set_cipher_list(ctx, "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384") == 1 &&
		SSL_CTX_set1_groups_list(ctx, "P-384:P-256") == 1;
	if (!ok)
		err = sslErrors("Tls: cipher suites / groups");
	// a missing or unreadable file is named plainly (OpenSSL says only "No such file or directory")
	for (const char* f : {cert, key, ca, crl})
	{
		if (ok && f && access(f, R_OK) != 0)
		{
			err.printf("Tls: cannot read %s: %s", f, strerror(errno));
			ok = false;
		}
	}
	// The client presents its certificate only when it may authenticate a client (extended key usage). A server's
	// outgoing connections (EXECUTE STATEMENT ON EXTERNAL, replication) read the server's firebird.conf, whose
	// TlsCertificateFile is usually a server-only certificate: presented, every peer would refuse the handshake.
	// No log line: every program on a server host that reads the server's firebird.conf would write one.
	if (ok && cert && !server && !clientUsable(cert))
		cert = key = nullptr;
	if (ok && cert)
	{
		ok = SSL_CTX_use_certificate_chain_file(ctx, cert) == 1 &&
			SSL_CTX_use_PrivateKey_file(ctx, key ? key : cert, SSL_FILETYPE_PEM) == 1 &&
			SSL_CTX_check_private_key(ctx) == 1;
		if (!ok)
			err = sslErrors("Tls: certificate / key");
	}
	if (ok && ca)
	{
		ok = SSL_CTX_load_verify_locations(ctx, ca, nullptr) == 1;
		if (!ok)
			err = sslErrors("Tls: TlsCaFile");
		else if (needClientCert)	// server: no certificate from these authorities = no connection
			SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
		else	// client: the server must present a certificate from this CA; server: a client certificate is checked when sent
			SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
	}
	if (ok && crl)
	{
		// every certificate in the peer's chain must have a current CRL from its issuer here (fail closed)
		X509_STORE* store = SSL_CTX_get_cert_store(ctx);
		X509_LOOKUP* lookup = store ? X509_STORE_add_lookup(store, X509_LOOKUP_file()) : nullptr;
		ok = lookup && X509_load_crl_file(lookup, crl, X509_FILETYPE_PEM) > 0 &&
			X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL) == 1;
		if (!ok)
			err = sslErrors("Tls: TlsCrlFile");
	}
	if (!ok)
	{
		SSL_CTX_free(ctx);
		return nullptr;
	}
	if (found)
	{
		SSL_CTX_free(*found);		// connections still using it keep it alive until they end
		if (!server)
			purgeClientSessions();	// no session made under the old settings skips the new checks
	}
	ctxCache->put(id, ctx);
	ctxStamp->put(id, stamp);
	SSL_CTX_up_ref(ctx);	// the caller's reference; the cache keeps its own
	return ctx;
}

// the caller's reference from getContext, freed on every way out (SSL_new holds its own)
class CtxRef
{
public:
	explicit CtxRef(SSL_CTX* c)
		: ctx(c)
	{ }
	~CtxRef()
	{
		if (ctx)
			SSL_CTX_free(ctx);
	}
	SSL_CTX* get() const
	{
		return ctx;
	}
private:
	SSL_CTX* ctx;
};

// non-blocking for one OpenSSL call: OpenSSL takes what has arrived and says what it still needs
class NonBlocking
{
public:
	explicit NonBlocking(SOCKET s)
		: sock(s)
	{
#ifdef WIN_NT
		u_long nb = 1;
		ioctlsocket(sock, FIONBIO, &nb);
#else
		flags = fcntl(sock, F_GETFL, 0);
		fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
	}
	~NonBlocking()
	{
#ifdef WIN_NT
		u_long nb = 0;
		ioctlsocket(sock, FIONBIO, &nb);
#else
		fcntl(sock, F_SETFL, flags);
#endif
	}
private:
	SOCKET sock;
#ifndef WIN_NT
	int flags = 0;
#endif
};

// Socket timeouts for the handshake only (the wire protocol does its own waiting); restored afterwards
class HandshakeTimeout
{
public:
	HandshakeTimeout(SOCKET s, unsigned sec)
		: sock(s)
	{
		socklen_t len = sizeof(oldRcv);
		getsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (char*) &oldRcv, &len);
		len = sizeof(oldSnd);
		getsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (char*) &oldSnd, &len);
#ifdef WIN_NT
		DWORD tv = sec * 1000;
#else
		timeval tv;
		tv.tv_sec = sec;
		tv.tv_usec = 0;
#endif
		setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*) &tv, sizeof(tv));
		setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*) &tv, sizeof(tv));
	}
	~HandshakeTimeout()
	{
		setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*) &oldRcv, sizeof(oldRcv));
		setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*) &oldSnd, sizeof(oldSnd));
	}
private:
	SOCKET sock;
#ifdef WIN_NT
	DWORD oldRcv = 0, oldSnd = 0;
#else
	timeval oldRcv = {0, 0}, oldSnd = {0, 0};
#endif
};

Session* finish(SSL* ssl, int rc, const char* what, string& err)
{
	if (rc == 1)
	{
		Session* t = FB_NEW_POOL(*getDefaultMemoryPool()) Session;
		t->ssl = ssl;
		t->sock = (SOCKET) SSL_get_fd(ssl);
		t->closed = false;
		t->readEof = false;
		t->readErr = 0;
		return t;
	}
	const long verify = SSL_get_verify_result(ssl);
	err = sslErrors(what);
	if (err.find("unsupported protocol") != string::npos || err.find("protocol version") != string::npos)
		err += "; the peer does not offer the TLS version TlsMinVersion requires (1.3 by default; 1.2 allows TLS 1.2)";
	if (verify != X509_V_OK)
	{
		err += "; certificate: ";
		err += X509_verify_cert_error_string(verify);
	}
	SSL_free(ssl);
	return nullptr;
}

#endif // HAVE_OPENSSL_SSL_H

} // anonymous namespace

namespace
{
	thread_local string* connectUser = nullptr;
}

void setConnectUser(const char* user)
{
	if (!connectUser)
		connectUser = FB_NEW_POOL(*getDefaultMemoryPool()) string(*getDefaultMemoryPool());
	*connectUser = user ? user : "";
}

const char* getConnectUser()
{
	return connectUser ? connectUser->c_str() : "";
}

#ifdef HAVE_OPENSSL_SSL_H
Session* clientStart(SOCKET s, const char* verifyName, const Config* conf, unsigned timeoutSec, string& err, bool& notTls,
	const char* user)
{
	notTls = false;		// a local failure (no OpenSSL, a file that does not load) is never a reason to go plain
	initOnce();
	const CtxRef ref(getContext(false, conf, err, user));
	SSL_CTX* const ctx = ref.get();
	if (!ctx)
		return nullptr;
	SSL* ssl = SSL_new(ctx);
	if (!ssl || !bindSocket(ssl, s))
	{
		err = sslErrors("Tls: SSL_new");
		if (ssl)
			SSL_free(ssl);
		return nullptr;
	}
	if (verifyName && *verifyName)
	{
		SSL_set_tlsext_host_name(ssl, verifyName);				// SNI
		if (confStr(conf ? conf->getTlsCaFile() : nullptr))
			SSL_set1_host(ssl, verifyName);						// the certificate must name this host
		// resume the last session with this server, if any: used once (TLS 1.3 tickets are single-use by advice)
		string key;
		sessKey(key, ctx, verifyName);
		MutexLockGuard sguard(*sessMutex, FB_FUNCTION);
		SSL_SESSION** sess = sessCache->get(key);
		if (sess)
		{
			SSL_set_session(ssl, *sess);		// takes its own reference
			SSL_SESSION_free(*sess);
			sessCache->remove(key);
		}
	}
	HandshakeTimeout guard(s, timeoutSec ? timeoutSec : 30);
	const int rc = SSL_connect(ssl);
	if (rc != 1)
	{
		// the server random is set from its ServerHello: all zero = the server never answered TLS
		unsigned char serverRandom[32] = {0};
		const size_t n = SSL_get_server_random(ssl, serverRandom, sizeof(serverRandom));
		notTls = true;
		for (size_t i = 0; i < n; ++i)
		{
			if (serverRandom[i])
			{
				notTls = false;
				break;
			}
		}
	}
	return finish(ssl, rc, "Tls: handshake with the server failed", err);
}

#endif

FirstByte peekFirst(SOCKET s, unsigned timeoutSec)
{
#ifdef WIN_NT
	WSAPOLLFD pf;
	pf.fd = s;
	pf.events = POLLRDNORM;
	pf.revents = 0;
	const int n = WSAPoll(&pf, 1, (timeoutSec ? timeoutSec : 30) * 1000);
#else
	pollfd pf;
	pf.fd = s;
	pf.events = POLLIN;
	pf.revents = 0;
	int n;
	do {
		n = poll(&pf, 1, (timeoutSec ? timeoutSec : 30) * 1000);
	} while (n < 0 && errno == EINTR);
#endif
	if (n <= 0)
		return FIRST_NONE;
	unsigned char b = 0;
	int r;
	do {
		r = ::recv(s, (char*) &b, 1, MSG_PEEK);
	} while (r < 0 && errno == EINTR);
	if (r != 1)
		return FIRST_NONE;
	return b == TLS_HANDSHAKE_RECORD ? FIRST_TLS : FIRST_PLAIN;
}

#ifdef HAVE_OPENSSL_SSL_H
Session* serverStart(SOCKET s, const Config* conf, unsigned timeoutSec, string& err)
{
	initOnce();
	const CtxRef ref(getContext(true, conf, err));
	SSL_CTX* const ctx = ref.get();
	if (!ctx)
		return nullptr;
	SSL* ssl = SSL_new(ctx);
	if (!ssl || !bindSocket(ssl, s))
	{
		err = sslErrors("Tls: SSL_new");
		if (ssl)
			SSL_free(ssl);
		return nullptr;
	}
	HandshakeTimeout guard(s, timeoutSec ? timeoutSec : 30);
	return finish(ssl, SSL_accept(ssl), "Tls: handshake with the client failed", err);
}

#endif

FirstByte peekNow(SOCKET s)
{
	unsigned char b = 0;
	int r;
#ifdef WIN_NT
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	r = ::recv(s, (char*) &b, 1, MSG_PEEK);
	nb = 0;
	ioctlsocket(s, FIONBIO, &nb);
#else
	do {
		r = ::recv(s, (char*) &b, 1, MSG_PEEK | MSG_DONTWAIT);
	} while (r < 0 && errno == EINTR);
#endif
	if (r != 1)
		return FIRST_NONE;
	return b == TLS_HANDSHAKE_RECORD ? FIRST_TLS : FIRST_PLAIN;
}

#ifdef HAVE_OPENSSL_SSL_H
Session* serverBegin(SOCKET s, const Config* conf, string& err)
{
	initOnce();
	const CtxRef ref(getContext(true, conf, err));
	SSL_CTX* const ctx = ref.get();
	if (!ctx)
		return nullptr;
	SSL* ssl = SSL_new(ctx);
	if (!ssl || !bindSocket(ssl, s))
	{
		err = sslErrors("Tls: SSL_new");
		if (ssl)
			SSL_free(ssl);
		return nullptr;
	}
	SSL_set_accept_state(ssl);
	Session* t = FB_NEW_POOL(*getDefaultMemoryPool()) Session;
	t->ssl = ssl;
	t->sock = s;
	t->closed = false;
	t->readEof = false;
	t->readErr = 0;
	return t;
}

Step serverStep(Session* t, string& err)
{
	MutexLockGuard guard(t->lock, FB_FUNCTION);
	int rc, e;
	{
		const NonBlocking nb(t->sock);
		ERR_clear_error();
		rc = SSL_do_handshake(t->ssl);
		e = rc == 1 ? SSL_ERROR_NONE : SSL_get_error(t->ssl, rc);
	}
	if (rc == 1)
		return STEP_DONE;
	if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
		return STEP_WAIT;
	const long verify = SSL_get_verify_result(t->ssl);
	err = sslErrors("Tls: handshake with the client failed");
	if (verify != X509_V_OK)
	{
		err += "; certificate: ";
		err += X509_verify_cert_error_string(verify);
	}
	return STEP_FAILED;
}

int recv(Session* t, void* buffer, int length)
{
	// what readable() found on this (listener) thread: reported at once -- after a fatal error the socket may never
	// become readable again
	if (t->readErr)
		return fail(t->readErr);
	if (t->readEof)
		return 0;
	// the wire layer waits with select() before reading, so the socket is normally readable already; when not, wait
	// here WITHOUT the lock so another thread's send (op_cancel) is not held up
	if (!pending(t) && !waitReadable(t->sock))
		return fail(ECONNRESET);

	MutexLockGuard guard(t->lock, FB_FUNCTION);
	if (t->closed)
		return 0;
	ERR_clear_error();
	const int n = SSL_read(t->ssl, buffer, length);
	if (n > 0)
		return n;
	switch (SSL_get_error(t->ssl, n))
	{
	case SSL_ERROR_ZERO_RETURN:
		return 0;
	case SSL_ERROR_WANT_READ:
	case SSL_ERROR_WANT_WRITE:
		return fail(EINTR);			// e.g. a TLS 1.3 session ticket and no data yet: the caller's loop reads again
	case SSL_ERROR_SYSCALL:
		return fail(errno ? errno : ECONNRESET);
	default:
		return fail(EPROTO);
	}
}

int send(Session* t, const void* buffer, int length)
{
	MutexLockGuard guard(t->lock, FB_FUNCTION);
	if (t->closed)
		return fail(EPIPE);
	ERR_clear_error();
	const int n = SSL_write(t->ssl, buffer, length);	// without partial writes: all of it or an error
	if (n > 0)
		return n;
	switch (SSL_get_error(t->ssl, n))
	{
	case SSL_ERROR_WANT_READ:
	case SSL_ERROR_WANT_WRITE:
		return fail(EINTR);
	case SSL_ERROR_SYSCALL:
		return fail(errno ? errno : EPIPE);
	default:
		return fail(EPROTO);
	}
}

bool pending(const Session* t)
{
	// SSL_pending only reads the record buffer: no lock needed for a hint (the reader re-checks under the lock)
	return t && SSL_pending(t->ssl) > 0;
}

bool readable(Session* t)
{
	if (!t || SSL_pending(t->ssl) > 0)
		return true;
	MutexLockGuard guard(t->lock, FB_FUNCTION);
	if (t->closed || t->readEof || t->readErr)
		return true;
	unsigned char b;
	int n, e;
	{
		const NonBlocking nb(t->sock);
		ERR_clear_error();
		n = SSL_peek(t->ssl, &b, 1);	// decrypts a whole record if one is here; consumes no data
		e = n > 0 ? SSL_ERROR_NONE : SSL_get_error(t->ssl, n);
	}
	if (n > 0)
		return true;
	switch (e)
	{
	case SSL_ERROR_WANT_READ:
	case SSL_ERROR_WANT_WRITE:
		ERR_clear_error();
		return false;				// part of a record: the rest wakes select() again
	case SSL_ERROR_ZERO_RETURN:
		t->readEof = true;
		return true;
	case SSL_ERROR_SYSCALL:
		t->readErr = errno ? errno : ECONNRESET;
		return true;
	default:
		t->readErr = EPROTO;
		return true;
	}
}

string describe(const Session* t)
{
	string s;
	if (t)
		s.printf("%s %s%s", SSL_get_version(t->ssl), SSL_get_cipher_name(t->ssl), SSL_session_reused(t->ssl) ? " resumed" : "");
	return s;
}

bool peerIdentity(const Session* t, string& subject, string& issuer, string& serial, string& user)
{
	subject = issuer = serial = user = "";
	if (!t)
		return false;
	// only a certificate that passed verification against TlsCaFile (the server asks for one only then)
	X509* cert = SSL_get1_peer_certificate(t->ssl);
	if (!cert)
		return false;
	if (SSL_get_verify_result(t->ssl) != X509_V_OK)
	{
		X509_free(cert);
		return false;
	}

	auto nameText = [](const X509_NAME* name, string& out)
	{
		BIO* bio = BIO_new(BIO_s_mem());
		if (!bio)
			return;
		// RFC 2253 ("CN=alice,O=Site"), UTF-8 kept as is
		X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253 & ~ASN1_STRFLGS_ESC_MSB);
		char* data = nullptr;
		const long n = BIO_get_mem_data(bio, &data);
		if (n > 0)
			out.assign(data, n);
		BIO_free(bio);
	};
	nameText(X509_get_subject_name(cert), subject);
	nameText(X509_get_issuer_name(cert), issuer);

	BIGNUM* bn = ASN1_INTEGER_to_BN(X509_get0_serialNumber(cert), nullptr);
	if (bn)
	{
		char* hex = BN_bn2hex(bn);
		if (hex)
		{
			serial = hex;
			OPENSSL_free(hex);
		}
		BN_free(bn);
	}

	// the login a certificate stands for: its subject's (last) Common Name
	const X509_NAME* sn = X509_get_subject_name(cert);
	const int i = X509_NAME_get_index_by_NID(sn, NID_commonName, -1);
	int last = i;
	for (int j = i; j >= 0; j = X509_NAME_get_index_by_NID(sn, NID_commonName, j))
		last = j;
	if (last >= 0)
	{
		unsigned char* utf8 = nullptr;
		const int n = ASN1_STRING_to_UTF8(&utf8, X509_NAME_ENTRY_get_data(X509_NAME_get_entry(sn, last)));
		if (n > 0)
			user.assign((const char*) utf8, n);
		if (utf8)
			OPENSSL_free(utf8);
	}

	X509_free(cert);
	return true;
}

void notifyClose(Session* t)
{
	if (!t || t->closed.exchange(true))
		return;
	// never wait: a thread inside send() holds the lock while a peer that stopped reading leaves it blocked. Then no
	// close_notify -- the caller's shutdown() of the socket ends that send() (as it did before TLS)
	if (!t->lock.tryEnter(FB_FUNCTION))
		return;
	{
		const NonBlocking nb(t->sock);
		SSL_shutdown(t->ssl);		// close_notify if the socket takes it now, not waiting for the peer's
	}
	t->lock.leave();
}

void release(Session*& t)
{
	if (!t)
		return;
	SSL_free(t->ssl);			// no write: the socket is closed already
	delete t;
	t = nullptr;
}

#else // built without the OpenSSL headers: no session is ever made, so the rest is never reached with one

namespace
{
	const char* const NO_TLS = "Tls: this Firebird was built without OpenSSL; TLS is not available";
}

Session* clientStart(SOCKET, const char*, const Config*, unsigned, string& err, bool& notTls, const char*)
{
	notTls = false;
	err = NO_TLS;
	return nullptr;
}

Session* serverStart(SOCKET, const Config*, unsigned, string& err)
{
	err = NO_TLS;
	return nullptr;
}

Session* serverBegin(SOCKET, const Config*, string& err)
{
	err = NO_TLS;
	return nullptr;
}

Step serverStep(Session*, string& err)
{
	err = NO_TLS;
	return STEP_FAILED;
}

int recv(Session*, void*, int)
{
	errno = ENOTCONN;
	return -1;
}

int send(Session*, const void*, int)
{
	errno = ENOTCONN;
	return -1;
}

bool pending(const Session*)
{
	return false;
}

bool readable(Session*)
{
	return true;
}

string describe(const Session*)
{
	return string();
}

bool peerIdentity(const Session*, string&, string&, string&, string&)
{
	return false;
}

void notifyClose(Session*)
{
}

void release(Session*& t)
{
	t = nullptr;
}

#endif // HAVE_OPENSSL_SSL_H

} // namespace Tls
