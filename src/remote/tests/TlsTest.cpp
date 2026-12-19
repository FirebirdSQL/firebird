/*
 *	PROGRAM:	Firebird remote protocol
 *	MODULE:		TlsTest.cpp
 *	DESCRIPTION:	Unit tests of the TLS layer under the wire protocol (remote/tls.cpp)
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
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 *
 *  Every test runs a client and a server session in one process over a socketpair, with a small PKI made in
 *  memory at start-up (no files from the source tree, no network): an EC P-256 certificate authority, a server
 *  certificate for "localhost" (serverAuth), a user certificate for "alice" (clientAuth) and a second, untrusted
 *  authority.
 */

#ifndef WIN_NT	// the socketpair harness is POSIX; the TLS code itself is shared with Windows

#include "firebird.h"
#ifdef HAVE_TLS_TESTS	// OpenSSL headers found and not a cross build (the tests link OpenSSL to make certificates)
#include "boost/test/unit_test.hpp"
#include "../remote/tls.h"
#include "../common/config/config.h"
#include "../common/config/config_file.h"

#include <openssl/evp.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <thread>
#include <string>
#include <atomic>
#include <chrono>
#include <vector>
#include <poll.h>
#include <fcntl.h>

using namespace Firebird;

namespace {

// ---- a throw-away PKI ----------------------------------------------------------------------------------------

struct Issued
{
	EVP_PKEY* key = nullptr;
	X509* cert = nullptr;
};

EVP_PKEY* newKey()
{
	return EVP_EC_gen("P-256");
}

void addExt(X509* cert, X509* issuer, int nid, const char* value)
{
	X509V3_CTX ctx;
	X509V3_set_ctx_nodb(&ctx);
	X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
	X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
	BOOST_REQUIRE(ext);
	X509_add_ext(cert, ext, -1);
	X509_EXTENSION_free(ext);
}

// issuer == nullptr: self-signed authority
Issued issue(const char* cn, const Issued* issuer, long serial, const char* eku, const char* san)
{
	Issued r;
	r.key = newKey();
	BOOST_REQUIRE(r.key);
	r.cert = X509_new();
	X509_set_version(r.cert, 2);
	ASN1_INTEGER_set(X509_get_serialNumber(r.cert), serial);
	X509_gmtime_adj(X509_getm_notBefore(r.cert), -3600);
	X509_gmtime_adj(X509_getm_notAfter(r.cert), 86400L);
	X509_set_pubkey(r.cert, r.key);
	X509_NAME* name = X509_get_subject_name(r.cert);
	X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (const unsigned char*) "Tls test", -1, -1, 0);
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*) cn, -1, -1, 0);
	X509* signerCert = issuer ? issuer->cert : r.cert;
	X509_set_issuer_name(r.cert, X509_get_subject_name(signerCert));
	if (!issuer)
	{
		addExt(r.cert, r.cert, NID_basic_constraints, "critical,CA:TRUE");
		addExt(r.cert, r.cert, NID_key_usage, "critical,keyCertSign,cRLSign");
	}
	else
	{
		addExt(r.cert, signerCert, NID_basic_constraints, "critical,CA:FALSE");
		addExt(r.cert, signerCert, NID_key_usage, "critical,digitalSignature");
		addExt(r.cert, signerCert, NID_ext_key_usage, eku);
		if (san)
			addExt(r.cert, signerCert, NID_subject_alt_name, san);
	}
	BOOST_REQUIRE(X509_sign(r.cert, issuer ? issuer->key : r.key, EVP_sha256()) > 0);
	return r;
}

void writeCert(const std::string& path, X509* cert)
{
	FILE* f = fopen(path.c_str(), "w");
	BOOST_REQUIRE(f);
	PEM_write_X509(f, cert);
	fclose(f);
}

void writeKey(const std::string& path, EVP_PKEY* key)
{
	FILE* f = fopen(path.c_str(), "w");
	BOOST_REQUIRE(f);
	PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
	fclose(f);
}

struct Pki
{
	std::string dir;

	Pki()
	{
		char tmpl[] = "/tmp/tls_test_XXXXXX";
		BOOST_REQUIRE(mkdtemp(tmpl));
		dir = tmpl;
		// the TLS layer looks for its OpenSSL configuration under the Firebird root; common_test has no master
		// interface to ask, so the root is this empty directory: the default OpenSSL library context is used
		Config::setRootDirectoryFromCommandLine(PathName(dir.c_str()));

		Issued ca = issue("Test CA", nullptr, 1, nullptr, nullptr);
		Issued other = issue("Other CA", nullptr, 2, nullptr, nullptr);
		Issued server = issue("localhost", &ca, 10, "serverAuth", "DNS:localhost");
		Issued alice = issue("alice", &ca, 11, "clientAuth", nullptr);
		Issued stranger = issue("alice", &other, 12, "clientAuth", nullptr);

		writeCert(path("ca.pem"), ca.cert);
		writeCert(path("other.pem"), other.cert);
		writeCert(path("server.pem"), server.cert);
		writeKey(path("server.key"), server.key);
		writeCert(path("alice.pem"), alice.cert);		// also the %u = "alice" file
		writeKey(path("alice.key"), alice.key);
		writeCert(path("stranger.pem"), stranger.cert);
		writeKey(path("stranger.key"), stranger.key);

		for (Issued* i : {&ca, &other, &server, &alice, &stranger})
		{
			X509_free(i->cert);
			EVP_PKEY_free(i->key);
		}
	}

	~Pki()
	{
		const std::string cmd = "rm -rf '" + dir + "'";
		if (system(cmd.c_str()) != 0)
			fprintf(stderr, "TlsTest: could not remove %s\n", dir.c_str());
	}

	std::string path(const char* name) const
	{
		return dir + "/" + name;
	}
};

const Pki& pki()
{
	static Pki instance;
	return instance;
}

// ---- configuration from text, as firebird.conf would give it -------------------------------------------------

RefPtr<const Config> makeConfig(const std::string& text)
{
	ConfigFile file(ConfigFile::USE_TEXT, text.c_str());
	return RefPtr<const Config>(FB_NEW Config(file));
}

std::string serverConf(const char* extra = "")
{
	return "Tls = Required\n"
		"TlsCertificateFile = " + pki().path("server.pem") + "\n"
		"TlsKeyFile = " + pki().path("server.key") + "\n" + extra;
}

// ---- one client + one server session over a socketpair -------------------------------------------------------

struct TlsPair
{
	Tls::Session* client = nullptr;
	Tls::Session* server = nullptr;
	string clientErr, serverErr;
	bool clientNotTls = false;
	int fd[2] = {-1, -1};

	TlsPair(const std::string& srvText, const std::string& cliText, const char* verifyName = "localhost",
		const char* user = nullptr)
	{
		BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
		RefPtr<const Config> sc = makeConfig(srvText);
		RefPtr<const Config> cc = makeConfig(cliText);

		std::thread srv([&] { server = Tls::serverStart(fd[1], sc, 10, serverErr); });
		client = Tls::clientStart(fd[0], verifyName, cc, 10, clientErr, clientNotTls, user);
		if (!client)
			shutdown(fd[0], SHUT_RDWR);			// the server must not wait for a client that gave up
		srv.join();
	}

	~TlsPair()
	{
		// as the wire layer ends a connection (inet.cpp): close_notify, then free. A session whose connection ended
		// without close_notify is not resumable (OpenSSL), so SessionResumptionTest depends on this order.
		Tls::notifyClose(client);
		Tls::notifyClose(server);
		Tls::release(client);
		Tls::release(server);
		for (int f : fd)
		{
			if (f >= 0)
				close(f);
		}
	}

	bool connected() const
	{
		return client && server;
	}
};

} // namespace


BOOST_AUTO_TEST_SUITE(RemoteSuite)
BOOST_AUTO_TEST_SUITE(TlsSuite)

// the server tells a TLS client from a plain one by the first byte
BOOST_AUTO_TEST_CASE(FirstByteTest)
{
	int fd[2];
	BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);

	const unsigned char clientHello = 0x16;
	BOOST_REQUIRE(write(fd[0], &clientHello, 1) == 1);
	BOOST_CHECK_EQUAL(Tls::peekFirst(fd[1], 2), Tls::FIRST_TLS);
	BOOST_CHECK_EQUAL(Tls::peekFirst(fd[1], 2), Tls::FIRST_TLS);	// a peek consumes nothing

	unsigned char b;
	BOOST_REQUIRE(read(fd[1], &b, 1) == 1);
	const unsigned char opConnect[4] = {0, 0, 0, 1};
	BOOST_REQUIRE(write(fd[0], opConnect, sizeof(opConnect)) == sizeof(opConnect));
	BOOST_CHECK_EQUAL(Tls::peekFirst(fd[1], 2), Tls::FIRST_PLAIN);

	unsigned char buf[4];
	BOOST_REQUIRE(read(fd[1], buf, sizeof(buf)) == sizeof(buf));
	close(fd[0]);
	BOOST_CHECK_EQUAL(Tls::peekFirst(fd[1], 2), Tls::FIRST_NONE);	// peer gone
	close(fd[1]);
}

// handshake, then data both ways
BOOST_AUTO_TEST_CASE(HandshakeAndDataTest)
{
	TlsPair p(serverConf(), "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n");
	BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());

	const char ping[] = "op_connect";
	BOOST_REQUIRE_EQUAL(Tls::send(p.client, ping, sizeof(ping)), (int) sizeof(ping));
	char buf[64] = {0};
	BOOST_REQUIRE_EQUAL(Tls::recv(p.server, buf, sizeof(buf)), (int) sizeof(ping));
	BOOST_CHECK_EQUAL(buf, ping);
	BOOST_CHECK(!Tls::pending(p.server));

	const char pong[] = "op_accept";
	BOOST_REQUIRE_EQUAL(Tls::send(p.server, pong, sizeof(pong)), (int) sizeof(pong));
	memset(buf, 0, sizeof(buf));
	BOOST_REQUIRE_EQUAL(Tls::recv(p.client, buf, sizeof(buf)), (int) sizeof(pong));
	BOOST_CHECK_EQUAL(buf, pong);

	BOOST_CHECK(!Tls::describe(p.client).isEmpty());				// protocol + cipher, for the logs
	string subject, issuer, serial, user;
	BOOST_CHECK(!Tls::peerIdentity(p.server, subject, issuer, serial, user));	// no client certificate
}

// a client with TlsCaFile verifies the server's certificate and its host name
BOOST_AUTO_TEST_CASE(ServerVerificationTest)
{
	{
		TlsPair p(serverConf(), "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n", "otherhost");
		BOOST_CHECK(!p.client);
		BOOST_CHECK(!p.clientErr.isEmpty());
	}
	{
		TlsPair p(serverConf(), "Tls = Required\nTlsCaFile = " + pki().path("other.pem") + "\n");
		BOOST_CHECK(!p.client);
		BOOST_CHECK(!p.clientErr.isEmpty());
	}
	{
		// without TlsCaFile the connection is encrypted, the server is not verified
		TlsPair p(serverConf(), "Tls = Required\n", "otherhost");
		BOOST_CHECK(p.connected());
	}
}

// TlsClientCertificate = Required: no certificate, or one from an untrusted authority, is refused
BOOST_AUTO_TEST_CASE(ClientCertificateRequiredTest)
{
	const std::string srv = serverConf(("TlsCaFile = " + pki().path("ca.pem") +
		"\nTlsClientCertificate = Required\n").c_str());
	const std::string cliBase = "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n";
	{
		TlsPair p(srv, cliBase);
		BOOST_CHECK(!p.connected());
	}
	{
		TlsPair p(srv, cliBase + "TlsCertificateFile = " + pki().path("stranger.pem") +
			"\nTlsKeyFile = " + pki().path("stranger.key") + "\n");
		BOOST_CHECK(!p.connected());
	}
	{
		TlsPair p(srv, cliBase + "TlsCertificateFile = " + pki().path("alice.pem") +
			"\nTlsKeyFile = " + pki().path("alice.key") + "\n");
		BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());
		string subject, issuer, serial, user;
		BOOST_REQUIRE(Tls::peerIdentity(p.server, subject, issuer, serial, user));
		BOOST_CHECK_EQUAL(user.c_str(), "alice");
		BOOST_CHECK(subject.find("CN=alice") != string::npos);
		BOOST_CHECK(issuer.find("CN=Test CA") != string::npos);
		BOOST_CHECK(!serial.isEmpty());
	}
}

// %u in a client TlsCertificateFile / TlsKeyFile is the login in lower case
BOOST_AUTO_TEST_CASE(PerLoginCertificateTest)
{
	const std::string srv = serverConf(("TlsCaFile = " + pki().path("ca.pem") +
		"\nTlsClientCertificate = Required\n").c_str());
	const std::string cli = "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") +
		"\nTlsCertificateFile = " + pki().dir + "/%u.pem\nTlsKeyFile = " + pki().dir + "/%u.key\n";

	TlsPair p(srv, cli, "localhost", "ALICE");
	BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());
	string subject, issuer, serial, user;
	BOOST_REQUIRE(Tls::peerIdentity(p.server, subject, issuer, serial, user));
	BOOST_CHECK_EQUAL(user.c_str(), "alice");
}

// a client never presents a certificate that may not authenticate a client (a server reading its own firebird.conf
// for EXECUTE STATEMENT ON EXTERNAL): the connection works, without a client certificate
BOOST_AUTO_TEST_CASE(ServerOnlyCertificateNotPresentedTest)
{
	const std::string srv = serverConf(("TlsCaFile = " + pki().path("ca.pem") + "\n").c_str());
	TlsPair p(srv, serverConf(("TlsCaFile = " + pki().path("ca.pem") + "\n").c_str()));
	BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());
	string subject, issuer, serial, user;
	BOOST_CHECK(!Tls::peerIdentity(p.server, subject, issuer, serial, user));
}

// TlsMinVersion: TLS 1.3 by default; a TLS 1.2-only client is refused unless the server allows 1.2 (then AES-GCM only)
BOOST_AUTO_TEST_CASE(MinVersionTest)
{
	{
		TlsPair p(serverConf(), "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n");
		BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());
		BOOST_CHECK_MESSAGE(Tls::describe(p.client).find("TLSv1.3") == 0, Tls::describe(p.client).c_str());
	}
	for (const bool allow12 : {false, true})
	{
		int fd[2];
		BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
		RefPtr<const Config> sc = makeConfig(serverConf(allow12 ? "TlsMinVersion = 1.2\n" : ""));
		Tls::Session* server = nullptr;
		string serverErr;
		std::thread srv([&] { server = Tls::serverStart(fd[1], sc, 10, serverErr); });

		SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());		// a client that speaks TLS 1.2 only
		SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION);
		SSL* ssl = SSL_new(ctx);
		SSL_set_fd(ssl, fd[0]);
		const bool ok = SSL_connect(ssl) == 1;
		if (!ok)
			shutdown(fd[0], SHUT_RDWR);
		srv.join();

		BOOST_CHECK_EQUAL(ok, allow12);
		BOOST_CHECK_EQUAL(server != nullptr, allow12);
		if (allow12 && ok)
		{
			BOOST_CHECK_EQUAL(std::string(SSL_get_version(ssl)), "TLSv1.2");
			BOOST_CHECK(std::string(SSL_get_cipher_name(ssl)).find("GCM") != std::string::npos);
		}
		if (!allow12)
			BOOST_CHECK_MESSAGE(serverErr.find("TlsMinVersion") != string::npos, serverErr.c_str());
		SSL_free(ssl);
		SSL_CTX_free(ctx);
		Tls::release(server);
		close(fd[0]);
		close(fd[1]);
	}
}

// a reconnect to the same server resumes the session (no certificate exchange, fresh ECDHE); a session is used once;
// no early data either way
BOOST_AUTO_TEST_CASE(SessionResumptionTest)
{
	const char* host = "resume.localhost";		// a server name no other test uses: no session from earlier tests
	auto exchange = [](TlsPair& p)
	{
		// the client receives the server's ticket with the first data it reads (TLS 1.3 sends it after the handshake)
		const char pong[] = "op_accept";
		BOOST_REQUIRE_EQUAL(Tls::send(p.server, pong, sizeof(pong)), (int) sizeof(pong));
		char buf[64] = {0};
		int n;
		while ((n = Tls::recv(p.client, buf, sizeof(buf))) < 0 && errno == EINTR)
			;
		BOOST_REQUIRE_EQUAL(n, (int) sizeof(pong));
	};
	std::string first, second, third;
	{
		// the certificate names "localhost" only, so this server name needs a client without name checking
		TlsPair p(serverConf(), "Tls = Required\n", host);
		BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());
		first = Tls::describe(p.client).c_str();
		exchange(p);
	}
	{
		TlsPair p(serverConf(), "Tls = Required\n", host);
		BOOST_REQUIRE(p.connected());
		second = Tls::describe(p.client).c_str();
		BOOST_CHECK(Tls::describe(p.server).find("resumed") != string::npos);
	}
	{
		TlsPair p(serverConf(), "Tls = Required\n", host);	// the ticket was used and no new one was read
		BOOST_REQUIRE(p.connected());
		third = Tls::describe(p.client).c_str();
	}
	BOOST_CHECK_MESSAGE(first.find("resumed") == std::string::npos, first);
	BOOST_CHECK_MESSAGE(second.find("resumed") != std::string::npos, second);
	BOOST_CHECK_MESSAGE(third.find("resumed") == std::string::npos, third);
}

// Tls = Enabled may go plain only when the server never answered TLS (review of PR #9442): clientStart says which
BOOST_AUTO_TEST_CASE(FallbackOnlyWithoutTlsTest)
{
	const std::string enabled = "Tls = Enabled\n";
	{
		// a server without Tls reads the ClientHello as a wire-protocol packet, answers op_reject and closes
		int fd[2];
		BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
		std::thread old([&] {
			unsigned char buf[512];
			if (read(fd[1], buf, sizeof(buf)) > 0)
			{
				const unsigned char opReject[4] = {0, 0, 0, 3};
				if (write(fd[1], opReject, sizeof(opReject)) != sizeof(opReject))
					fprintf(stderr, "TlsTest: write failed\n");
			}
			close(fd[1]);
		});
		string err;
		bool notTls = false;
		RefPtr<const Config> cc = makeConfig(enabled);
		Tls::Session* t = Tls::clientStart(fd[0], "localhost", cc, 10, err, notTls);
		old.join();
		BOOST_CHECK(!t);
		BOOST_CHECK_MESSAGE(notTls, "a peer that never answered TLS: " << err.c_str());
		close(fd[0]);
	}
	{
		// the server answers TLS but its certificate does not verify: an error, never plain
		TlsPair p(serverConf(), enabled + "TlsCaFile = " + pki().path("other.pem") + "\n");
		BOOST_CHECK(!p.client);
		BOOST_CHECK(!p.clientNotTls);
	}
	{
		// the wrong host name: an error, never plain
		TlsPair p(serverConf(), enabled + "TlsCaFile = " + pki().path("ca.pem") + "\n", "otherhost");
		BOOST_CHECK(!p.client);
		BOOST_CHECK(!p.clientNotTls);
	}
	{
		// a local file that does not load: an error, never plain
		TlsPair p(serverConf(), enabled + "TlsCaFile = " + pki().path("no-such-file.pem") + "\n");
		BOOST_CHECK(!p.client);
		BOOST_CHECK(!p.clientNotTls);
	}
}

namespace {

// client <-> relay <-> server: the test decides which bytes reach the server
struct RelayPair
{
	int cli[2] = {-1, -1};		// cli[0] = the client's socket, cli[1] = the relay's end
	int srv[2] = {-1, -1};		// srv[0] = the relay's end, srv[1] = the server's socket
	Tls::Session* client = nullptr;
	Tls::Session* server = nullptr;
	string clientErr, serverErr;

	RelayPair()
	{
		BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, cli) == 0);
		BOOST_REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, srv) == 0);
		RefPtr<const Config> sc = makeConfig(serverConf());
		RefPtr<const Config> cc = makeConfig("Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n");

		std::atomic<bool> stop(false);
		std::thread relay([&] {			// both ways, until the handshake is over
			while (!stop)
			{
				pollfd pf[2] = {{cli[1], POLLIN, 0}, {srv[0], POLLIN, 0}};
				if (poll(pf, 2, 20) <= 0)
					continue;
				for (int i = 0; i < 2; ++i)
				{
					if (!(pf[i].revents & POLLIN))
						continue;
					char buf[16384];
					const ssize_t n = read(pf[i].fd, buf, sizeof(buf));
					if (n > 0 && write(i ? cli[1] : srv[0], buf, n) != n)
						fprintf(stderr, "TlsTest: relay write failed\n");
				}
			}
		});
		std::thread s([&] { server = Tls::serverStart(srv[1], sc, 10, serverErr); });
		bool notTls;
		client = Tls::clientStart(cli[0], "localhost", cc, 10, clientErr, notTls);
		s.join();
		// TLS 1.3: the server's session ticket follows the handshake; let it through before the relay stops
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		stop = true;
		relay.join();
	}

	~RelayPair()
	{
		Tls::release(client);
		Tls::release(server);
		for (int f : {cli[0], cli[1], srv[0], srv[1]})
			close(f);
	}

	// what the client has sent since, as raw TLS records
	std::vector<char> drainClient()
	{
		std::vector<char> out;
		for (;;)
		{
			pollfd pf = {cli[1], POLLIN, 0};
			if (poll(&pf, 1, 200) <= 0)
				return out;
			char buf[16384];
			const ssize_t n = read(cli[1], buf, sizeof(buf));
			if (n <= 0)
				return out;
			out.insert(out.end(), buf, buf + n);
		}
	}
};

// true when f returns within ms milliseconds
template <typename F>
bool within(int ms, F f)
{
	const auto start = std::chrono::steady_clock::now();
	f();
	return std::chrono::steady_clock::now() - start < std::chrono::milliseconds(ms);
}

} // namespace

// SuperServer listener: part of a TLS record must not hold the thread (review of PR #9442)
BOOST_AUTO_TEST_CASE(PartialRecordTest)
{
	RelayPair p;
	BOOST_REQUIRE_MESSAGE(p.client && p.server, "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());

	const char data[] = "op_attach";
	BOOST_REQUIRE_EQUAL(Tls::send(p.client, data, sizeof(data)), (int) sizeof(data));
	const std::vector<char> record = p.drainClient();
	BOOST_REQUIRE(record.size() > 10);

	// the record header and a few bytes: the server socket is readable, the record is not whole
	BOOST_REQUIRE_EQUAL(write(p.srv[0], record.data(), 8), 8);
	bool ready = true;
	BOOST_CHECK(within(1000, [&] { ready = Tls::readable(p.server); }));
	BOOST_CHECK(!ready);

	// the rest: now recv() delivers it
	const ssize_t rest = (ssize_t) record.size() - 8;
	BOOST_REQUIRE_EQUAL(write(p.srv[0], record.data() + 8, rest), rest);
	BOOST_CHECK(Tls::readable(p.server));
	char buf[64] = {0};
	BOOST_REQUIRE_EQUAL(Tls::recv(p.server, buf, sizeof(buf)), (int) sizeof(data));
	BOOST_CHECK_EQUAL(buf, data);
}

// a broken record: readable() says so at once and recv() reports the error without waiting for more bytes
BOOST_AUTO_TEST_CASE(BrokenRecordTest)
{
	RelayPair p;
	BOOST_REQUIRE_MESSAGE(p.client && p.server, "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());

	// an application-data record of 32 bytes that do not decrypt
	unsigned char bad[5 + 32] = {0x17, 0x03, 0x03, 0x00, 0x20};
	for (unsigned i = 5; i < sizeof(bad); ++i)
		bad[i] = (unsigned char) i;
	BOOST_REQUIRE_EQUAL(write(p.srv[0], bad, sizeof(bad)), (ssize_t) sizeof(bad));
	BOOST_CHECK(Tls::readable(p.server));
	char buf[64];
	int n = 0;
	BOOST_CHECK(within(1000, [&] { n = Tls::recv(p.server, buf, sizeof(buf)); }));
	BOOST_CHECK_EQUAL(n, -1);
}

// disconnect() while another thread is stuck in send() (a peer that stopped reading): notifyClose returns at once,
// and the socket shutdown that follows it ends the send (review of PR #9442)
BOOST_AUTO_TEST_CASE(CloseWhileSendingTest)
{
	TlsPair p(serverConf(), "Tls = Required\nTlsCaFile = " + pki().path("ca.pem") + "\n");
	BOOST_REQUIRE_MESSAGE(p.connected(), "client: " << p.clientErr.c_str() << " server: " << p.serverErr.c_str());

	std::vector<char> big(8 * 1024 * 1024, 'x');		// far more than the socket buffers: the server never reads
	int sent = 0;
	std::thread sender([&] { sent = Tls::send(p.client, big.data(), (int) big.size()); });
	std::this_thread::sleep_for(std::chrono::milliseconds(300));

	BOOST_CHECK(within(1000, [&] { Tls::notifyClose(p.client); }));
	shutdown(p.fd[0], SHUT_RDWR);
	sender.join();
	BOOST_CHECK_EQUAL(sent, -1);
}

// a mistyped Tls setting is the strictest value, never the default (review of PR #9442)
BOOST_AUTO_TEST_CASE(InvalidValuesFailClosedTest)
{
	RefPtr<const Config> bad = makeConfig("Tls = Requird\nTlsClientCertificate = Optinal\n"
		"TlsCertificateUser = Anny\nTlsMinVersion = 1.0\n");
	BOOST_CHECK_EQUAL(bad->getTls(), TLS_REQUIRED);
	BOOST_CHECK(bad->getTlsClientCertificateRequired());
	BOOST_CHECK(bad->getTlsCertificateUserMatch());
	BOOST_CHECK(!bad->getTlsAllow12());

	RefPtr<const Config> good = makeConfig("Tls = enabled\nTlsClientCertificate = optional\n"
		"TlsCertificateUser = any\nTlsMinVersion = 1.2\n");
	BOOST_CHECK_EQUAL(good->getTls(), TLS_ENABLED);
	BOOST_CHECK(!good->getTlsClientCertificateRequired());
	BOOST_CHECK(!good->getTlsCertificateUserMatch());
	BOOST_CHECK(good->getTlsAllow12());
}

BOOST_AUTO_TEST_SUITE_END()	// TlsSuite
BOOST_AUTO_TEST_SUITE_END()	// RemoteSuite

#endif // HAVE_TLS_TESTS
#endif // WIN_NT
