/*

Copyright (c) 2018, Steven Siloti
Copyright (c) 2013-2021, Arvid Norberg
Copyright (c) 2016, 2018-2019, 2021, Alden Torres
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <filesystem>
#include "libtorrent/session.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/session_status.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/hex.hpp" // for to_hex
#include "libtorrent/time.hpp"
#include "libtorrent/aux_/ssl.hpp"

#include "test.hpp"
#include "test_utils.hpp"
#include "setup_transfer.hpp"
#include "settings.hpp"

#ifdef TORRENT_SSL_PEERS

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/asio/connect.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <functional>
#include <tuple>
#include <fstream>
#include <sstream>
#include <iostream>

#ifdef TORRENT_UTP_LOG_ENABLE
#include "libtorrent/aux_/utp_stream.hpp"
#endif
#include <libtorrent/extensions/ut_metadata.hpp>

using namespace std::placeholders;
using namespace lt;
namespace filesystem = std::filesystem;
using std::ignore;

#ifdef TORRENT_USE_OPENSSL
TORRENT_TEST(encrypted_trust_certificate)
{
	// the root certificate of an SSL torrent is not trusted. If it claims to be
	// encrypted, it must be rejected, without OpenSSL prompting for a pass
	// phrase on the terminal (or stdin)
	string_view const pem = "-----BEGIN CERTIFICATE-----\n"
							"Proc-Type: 4,ENCRYPTED\n"
							"DEK-Info: AES-256-CBC,000102030405060708090A0B0C0D0E0F\n"
							"\n"
							"AAAA\n"
							"-----END CERTIFICATE-----\n"_sv;

	aux::ssl::context ctx(aux::ssl::context::tls);
	error_code ec;
	aux::ssl::set_trust_certificate(ctx.native_handle(), pem, ec);
	TEST_CHECK(ec);
	// the asio category is a function-local static in a header, which isn't
	// unique across DLL boundaries
	TEST_CHECK(string_view(ec.category().name()) == aux::ssl::error::get_ssl_category().name());
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wused-but-marked-unused"
#endif
#ifndef TORRENT_USE_WOLFSSL
	// wolfSSL pushes the generic return code of the password callback after
	// the specific error, so the last error doesn't identify the cause
	TEST_EQUAL(ERR_GET_REASON(static_cast<unsigned long>(ec.value())), PEM_R_BAD_PASSWORD_READ);
#endif
#ifdef __clang__
#pragma clang diagnostic pop
#endif
}
#endif

namespace {

struct test_config_t
{
	char const* name;
	bool use_ssl_ports;
	bool seed_has_cert;
	bool downloader_has_cert;
	bool downloader_has_ssl_listen_port;
	bool expected_to_complete;
	int peer_errors;
	int ssl_disconnects;
};

test_config_t const test_config[] =
{
	// name                                                              sslport sd-cert dl-cert dl-port expect peer-error ssl-disconn
	{"nobody has a cert (connect to regular port)",                      false,  false,  false,  true,   false, 0, 1},
	{"nobody has a cert (connect to ssl port)",                          true,   false,  false,  true,   false, 1, 1},
	{"seed has a cert, but not downloader (connect to regular port)",    false,  true,   false,  true,   false, 0, 1},
	{"seed has a cert, but not downloader (connect to ssl port)",        true,   true,   false,  true,   false, 1, 1},
	{"downloader has a cert, but not seed (connect to regular port)",    false,  false,  true,   true,   false, 0, 1},
	{"downloader has a cert, but not seed (connect to ssl port)",        true,   false,  true,   true,   false, 1, 1},
	{"both downloader and seed has a cert (connect to regular port)",    false,  true,   true,   true,   false, 0, 1},
	{"both downloader and seed has a cert (connect to ssl port)",        true,   true,   true,   true,   true,  0, 0},
	// there is a disconnect (or failed connection attempt), that's not a peer
	// error though, so both counters stay 0
	{"both downloader and seed has a cert (downloader has no SSL port)", true,   true,   true,   false,  false, 0, 0},
};

int peer_disconnects = 0;
int peer_errors = 0;
int ssl_peer_disconnects = 0;

bool on_alert(alert const* a)
{
	if (peer_disconnected_alert const* e = alert_cast<peer_disconnected_alert>(a))
	{
		++peer_disconnects;
		if (aux::ssl::error::is_ssl_error(e->error))
			++ssl_peer_disconnects;

		std::printf("--- peer_errors: %d ssl_disconnects: %d\n"
			, peer_errors, ssl_peer_disconnects);
	}

	if (peer_error_alert const* e = alert_cast<peer_error_alert>(a))
	{
		++peer_disconnects;
		++peer_errors;

		if (aux::ssl::error::is_ssl_error(e->error))
			++ssl_peer_disconnects;

		std::printf("--- peer_errors: %d ssl_disconnects: %d\n"
			, peer_errors, ssl_peer_disconnects);
	}
	return false;
}

void test_ssl(int const test_idx, bool const use_utp)
{
	// these are declared before the session objects
	// so that they are destructed last. This enables
	// the sessions to destruct in parallel
	session_proxy p1;
	session_proxy p2;

#ifdef TORRENT_UTP_LOG_ENABLE
	lt::aux::set_utp_stream_logging(use_utp);
#endif

	test_config_t const& test = test_config[test_idx];

	std::printf("\n%s TEST: %s Protocol: %s\n\n", time_now_string().c_str()
		, test.name, use_utp ? "uTP": "TCP");

	// in case the previous run was terminated
	error_code ec;
	filesystem::remove_all("tmp1_ssl");
	filesystem::remove_all("tmp2_ssl");

	int port = 1024 + std::rand() % 50000;
	settings_pack sett = settings();
	sett.set_int(settings_pack::max_retry_port_bind, 100);

	char listen_iface[100];
	std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%ds", port);
	sett.set_str(settings_pack::listen_interfaces, listen_iface);
	sett.set_bool(settings_pack::enable_incoming_utp, use_utp);
	sett.set_bool(settings_pack::enable_outgoing_utp, use_utp);
	sett.set_bool(settings_pack::enable_incoming_tcp, !use_utp);
	sett.set_bool(settings_pack::enable_outgoing_tcp, !use_utp);
	sett.set_bool(settings_pack::enable_dht, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);
	// if a peer fails once, don't try it again
	sett.set_int(settings_pack::max_failcount, 1);

	lt::session ses1(session_params{sett, {}});

	// this +20 is here to use a different port as ses1
	port += 20;

	// the +20 below is the port we use for non-SSL connections
	if (test.downloader_has_ssl_listen_port)
		std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%d,0.0.0.0:%ds", port + 20, port);
	else
		std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%d", port + 20);

	sett.set_str(settings_pack::listen_interfaces, listen_iface);

	lt::session ses2(session_params{sett, {}});

	wait_for_listen(ses1, "ses1");
	wait_for_listen(ses2, "ses2");

	torrent_handle tor1;
	torrent_handle tor2;

	create_directory("tmp1_ssl", ec);
	std::ofstream file("tmp1_ssl/temporary");
	add_torrent_params addp = ::create_torrent(&file, "temporary"
		, 16 * 1024, 13, false, {}, combine_path("..", combine_path("ssl", "root_ca_cert.pem")));
	file.close();

	addp.save_path = "tmp1_ssl";
	addp.flags &= ~torrent_flags::paused;
	addp.flags &= ~torrent_flags::auto_managed;

	peer_disconnects = 0;
	ssl_peer_disconnects = 0;
	peer_errors = 0;

	std::tie(tor1, tor2, ignore) =
		setup_transfer(&ses1, &ses2, nullptr, {}, "_ssl", 16 * 1024, &addp);

	if (test.seed_has_cert)
	{
		tor1.set_ssl_certificate(
			combine_path("..", combine_path("ssl", "peer_certificate.pem"))
			, combine_path("..", combine_path("ssl", "peer_private_key.pem"))
			, combine_path("..", combine_path("ssl", "dhparams.pem"))
			, "test");
	}

	if (test.downloader_has_cert)
	{
		tor2.set_ssl_certificate(
			combine_path("..", combine_path("ssl", "peer_certificate.pem"))
			, combine_path("..", combine_path("ssl", "peer_private_key.pem"))
			, combine_path("..", combine_path("ssl", "dhparams.pem"))
			, "test");
	}

	// make sure they've taken effect
	if (test.downloader_has_cert || test.seed_has_cert)
	{
		// this will cause a round-trip to the main thread, and make sure the
		// previous async. calls have completed
		ses1.listen_port();
		ses2.listen_port();
	}

	wait_for_alert(ses1, torrent_finished_alert::alert_type, "ses1");
	wait_for_downloading(ses2, "ses2");

	// connect the peers after setting the certificates
	if (test.use_ssl_ports == false) port += 20;
	std::printf("\n\n%s: ses1: connecting peer port: %d\n\n\n"
		, time_now_string().c_str(), port);
	tor1.connect_peer(tcp::endpoint(make_address("127.0.0.1", ec)
		, std::uint16_t(port)));

	const int timeout = 40;
	for (int i = 0; i < timeout; ++i)
	{
		print_alerts(ses1, "ses1", true, true, &on_alert);
		print_alerts(ses2, "ses2", true, true, &on_alert);

		torrent_status st1 = tor1.status();
		torrent_status st2 = tor2.status();

		if (i % 10 == 0)
		{
			std::cout << time_now_string() << " "
				<< "\033[32m" << int(float(st1.download_payload_rate) / 1000.f) << "kB/s "
				<< "\033[33m" << int(float(st1.upload_payload_rate) / 1000.f) << "kB/s "
				<< "\033[0m" << int(st1.progress * 100) << "% "
				<< st1.num_peers
				<< ": "
				<< "\033[32m" << int(float(st2.download_payload_rate) / 1000.f) << "kB/s "
				<< "\033[31m" << int(float(st2.upload_payload_rate) / 1000.f) << "kB/s "
				<< "\033[0m" << int(st2.progress * 100) << "% "
				<< st2.num_peers
				<< " cc: " << st2.connect_candidates
				<< std::endl;
		}

		if (st2.is_finished) break;

		if (peer_disconnects >= 2)
		{
			std::printf("too many disconnects (%d), breaking\n", peer_disconnects);
			break;
		}

		if (st2.state != torrent_status::downloading)
		{
			static char const* state_str[] =
				{"checking (q)", "checking", "dl metadata"
				, "downloading", "finished", "seeding", "allocating", "checking (r)"};
			std::cout << "st2 state: " << state_str[st2.state] << std::endl;
		}

		TEST_CHECK(st1.state == torrent_status::seeding
			|| st1.state == torrent_status::checking_files);
		TEST_CHECK(st2.state == torrent_status::downloading
			|| st2.state == torrent_status::checking_resume_data);

		std::this_thread::sleep_for(lt::milliseconds(100));
	}

	std::printf("peer_errors: %d expected_errors: %d\n"
		, peer_errors, test.peer_errors);

	std::printf("ssl_disconnects: %d  expected: %d\n", ssl_peer_disconnects, test.ssl_disconnects);
	if (!use_utp)
	{
		TEST_EQUAL(ssl_peer_disconnects > 0, test.ssl_disconnects > 0);
		TEST_EQUAL(peer_errors > 0, test.peer_errors > 0);
	}

	std::string const now = time_now_string();
	std::printf("%s: EXPECT: %s\n", now.c_str(), test.expected_to_complete ? "SUCCESS" : "FAILURE");
	std::printf("%s: RESULT: %s\n", now.c_str(), tor2.status().is_seeding ? "SUCCESS" : "FAILURE");
	TEST_EQUAL(tor2.status().is_seeding, test.expected_to_complete);

	// this allows shutting down the sessions in parallel
	p1 = ses1.abort();
	p2 = ses2.abort();
}

struct attack_t
{
	// flags controlling the connection attempt
	std::uint32_t flags;
	// whether or not we expect to be able to connect
	bool expect;
};

enum attack_flags_t
{
	valid_certificate = 1,
	invalid_certificate = 2,
	valid_sni_hash = 4,
	invalid_sni_hash = 8,
	valid_bittorrent_hash = 16,
	// signed by the root CA, CN doesn't match, a SAN DNS entry matches the
	// torrent name
	san_certificate = 32,
	// signed by the root CA, neither CN nor SAN DNS entry match
	san_mismatch_certificate = 64,
	// signed by the root CA, no SAN and CN doesn't match
	cn_mismatch_certificate = 128,
	// signed by the root CA, CN doesn't match, SAN DNS entry is "*"
	san_wildcard_certificate = 256,
	// signed by the root CA, SAN DNS entry doesn't match, CN is "*"
	san_mismatch_cn_match_certificate = 512,
};

attack_t const attacks[] = {
	// positive test
	{valid_certificate | valid_sni_hash | valid_bittorrent_hash, true},

	// SNI
	{valid_certificate | invalid_sni_hash | valid_bittorrent_hash, false},
	{valid_certificate | valid_bittorrent_hash, false},

	// certificate
	{valid_sni_hash | valid_bittorrent_hash, false},
	{invalid_certificate | valid_sni_hash | valid_bittorrent_hash, false},
	{san_certificate | valid_sni_hash | valid_bittorrent_hash, true},
	{san_mismatch_certificate | valid_sni_hash | valid_bittorrent_hash, false},
	{cn_mismatch_certificate | valid_sni_hash | valid_bittorrent_hash, false},
	{san_wildcard_certificate | valid_sni_hash | valid_bittorrent_hash, true},
	{san_mismatch_cn_match_certificate | valid_sni_hash | valid_bittorrent_hash, true},

	// bittorrent hash
	{valid_certificate | valid_sni_hash, false},
};

const int num_attacks = sizeof(attacks)/sizeof(attacks[0]);

bool try_connect(lt::session& ses1, int port
	, std::shared_ptr<torrent_info const> const& t, std::uint32_t flags)
{
	using aux::ssl::context;

	std::printf("\nMALICIOUS PEER TEST: ");
	if (flags & invalid_certificate) std::printf("invalid-certificate ");
	else if (flags & valid_certificate) std::printf("valid-certificate ");
	else if (flags & san_certificate)
		std::printf("SAN-certificate ");
	else if (flags & san_mismatch_certificate)
		std::printf("SAN-mismatch-certificate ");
	else if (flags & cn_mismatch_certificate)
		std::printf("CN-mismatch-certificate ");
	else if (flags & san_wildcard_certificate)
		std::printf("SAN-wildcard-certificate ");
	else if (flags & san_mismatch_cn_match_certificate)
		std::printf("SAN-mismatch-CN-match-certificate ");
	else std::printf("no-certificate ");

	if (flags & invalid_sni_hash) std::printf("invalid-SNI-hash ");
	else if (flags & valid_sni_hash) std::printf("valid-SNI-hash ");
	else std::printf("no-SNI-hash ");

	if (flags & valid_bittorrent_hash) std::printf("valid-bittorrent-hash ");
	else std::printf("invalid-bittorrent-hash ");

	std::printf(" port: %d\n", port);

	error_code ec;
	boost::asio::io_context ios;

	// create the SSL context for this torrent. We need to
	// inject the root certificate, and no other, to
	// verify other peers against
	context ctx(context::tls);

	ctx.set_options(context::default_workarounds
		| context::no_sslv2
		| context::no_sslv3
		| context::single_dh_use);

	// we're a malicious peer, we don't have any interest
	// in verifying peers
	ctx.set_verify_mode(context::verify_none, ec);
	if (ec)
	{
		std::printf("Failed to set SSL verify mode: %s\n"
			, ec.message().c_str());
		TEST_CHECK(!ec);
		return false;
	}

	std::string certificate = combine_path("..", combine_path("ssl", "peer_certificate.pem"));
	std::string private_key = combine_path("..", combine_path("ssl", "peer_private_key.pem"));
	std::string dh_params = combine_path("..", combine_path("ssl", "dhparams.pem"));

	if (flags & invalid_certificate)
	{
		certificate = combine_path("..", combine_path("ssl", "invalid_peer_certificate.pem"));
		private_key = combine_path("..", combine_path("ssl", "invalid_peer_private_key.pem"));
	}
	else if (flags & san_certificate)
		certificate = combine_path("..", combine_path("ssl", "san_certificate.pem"));
	else if (flags & san_mismatch_certificate)
		certificate = combine_path("..", combine_path("ssl", "san_mismatch_certificate.pem"));
	else if (flags & cn_mismatch_certificate)
		certificate = combine_path("..", combine_path("ssl", "cn_mismatch_certificate.pem"));
	else if (flags & san_wildcard_certificate)
		certificate = combine_path("..", combine_path("ssl", "san_wildcard_certificate.pem"));
	else if (flags & san_mismatch_cn_match_certificate)
		certificate =
			combine_path("..", combine_path("ssl", "san_mismatch_cn_match_certificate.pem"));

	if (flags
		& (valid_certificate | invalid_certificate | san_certificate | san_mismatch_certificate
			| cn_mismatch_certificate | san_wildcard_certificate
			| san_mismatch_cn_match_certificate))
	{
		std::printf("set_password_callback\n");
		ctx.set_password_callback(
			[](std::size_t, context::password_purpose) { return "test"; }
			, ec);
		if (ec)
		{
			std::printf("Failed to set certificate passphrase: %s\n"
				, ec.message().c_str());
			TEST_CHECK(!ec);
			return false;
		}
		std::printf("use_certificate_file \"%s\"\n", certificate.c_str());
		ctx.use_certificate_file(certificate, context::pem, ec);
		if (ec)
		{
			std::printf("Failed to set certificate file: %s\n"
				, ec.message().c_str());
			TEST_CHECK(!ec);
			return false;
		}
		std::printf("use_private_key_file \"%s\"\n", private_key.c_str());
		ctx.use_private_key_file(private_key, context::pem, ec);
		if (ec)
		{
			std::printf("Failed to set private key: %s\n"
				, ec.message().c_str());
			TEST_CHECK(!ec);
			return false;
		}
		std::printf("use_tmp_dh_file \"%s\"\n", dh_params.c_str());
		ctx.use_tmp_dh_file(dh_params, ec);
		if (ec)
		{
			std::printf("Failed to set DH params: %s\n"
				, ec.message().c_str());
			TEST_CHECK(!ec);
			return false;
		}
	}

	aux::ssl::stream<tcp::socket> ssl_sock(ios, ctx);

	std::printf("connecting 127.0.0.1:%d\n", port);
	ssl_sock.lowest_layer().connect(tcp::endpoint(
		make_address_v4("127.0.0.1"), std::uint16_t(port)), ec);
	print_alerts(ses1, "ses1", true, true, &on_alert);

	if (ec)
	{
		std::printf("Failed to connect: %s\n"
			, ec.message().c_str());
		TEST_CHECK(!ec);
		return false;
	}

	if (flags & valid_sni_hash)
	{
		std::string name = aux::to_hex(t->info_hashes().v1);
		std::printf("SNI: %s\n", name.c_str());
		aux::ssl::set_host_name(aux::ssl::get_handle(ssl_sock), name, ec);
		TEST_CHECK(!ec);
	}
	else if (flags & invalid_sni_hash)
	{
		char const hex_alphabet[] = "0123456789abcdef";
		std::string name;
		name.reserve(40);
		for (int i = 0; i < 40; ++i)
			name += hex_alphabet[std::rand() % 16];

		std::printf("SNI: %s\n", name.c_str());
		aux::ssl::set_host_name(aux::ssl::get_handle(ssl_sock), name, ec);
		TEST_CHECK(!ec);
	}

	std::printf("SSL handshake\n");
	ssl_sock.handshake(aux::ssl::stream_base::client, ec);

	print_alerts(ses1, "ses1", true, true, &on_alert);
	if (ec)
	{
		std::printf("Failed SSL handshake: %s\n"
			, ec.message().c_str());
		return false;
	}

	char handshake[] = "\x13" "BitTorrent protocol\0\0\0\0\0\0\0\x04"
		"                    " // space for info-hash
		"aaaaaaaaaaaaaaaaaaaa" // peer-id
		"\0\0\0\x01\x02"; // interested

	// fill in the info-hash
	if (flags & valid_bittorrent_hash)
	{
		std::memcpy(handshake + 28, &t->info_hashes().v1[0], 20);
	}
	else
	{
		// TODO: also test using a hash that refers to a valid torrent
		// but that differs from the SNI hash
		std::generate(handshake + 28, handshake + 48, [](){ return char(std::rand()); } );
	}

	// fill in the peer-id
	std::generate(handshake + 48, handshake + 68, [](){ return char(std::rand()); } );

	std::printf("bittorrent handshake\n");
	boost::asio::write(ssl_sock, boost::asio::buffer(handshake, (sizeof(handshake) - 1)), ec);
	print_alerts(ses1, "ses1", true, true, &on_alert);
	if (ec)
	{
		std::printf("failed to write bittorrent handshake: %s\n"
			, ec.message().c_str());
		return false;
	}

	char buf[68];
	std::printf("read bittorrent handshake\n");
	boost::asio::read(ssl_sock, boost::asio::buffer(buf, sizeof(buf)), ec);
	print_alerts(ses1, "ses1", true, true, &on_alert);
	if (ec)
	{
		std::printf("failed to read bittorrent handshake: %s\n"
			, ec.message().c_str());
		return false;
	}

	if (memcmp(buf, "\x13" "BitTorrent protocol", 20) != 0)
	{
		std::printf("invalid bittorrent handshake\n");
		return false;
	}

	if (memcmp(buf + 28, t->info_hashes().v1.data(), 20) != 0)
	{
		std::printf("invalid info-hash in bittorrent handshake\n");
		return false;
	}

	std::printf("successfully connected over SSL and shook hand over bittorrent\n");

	return true;
}

void test_malicious_peer()
{
	error_code ec;
	filesystem::remove_all("tmp3_ssl");

	// set up session
	int port = 1024 + std::rand() % 50000;
	settings_pack sett = settings();
	sett.set_int(settings_pack::max_retry_port_bind, 100);

	char listen_iface[100];
	std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%ds", port);
	sett.set_str(settings_pack::listen_interfaces, listen_iface);
	sett.set_bool(settings_pack::enable_dht, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);

	lt::session ses1(session_params{sett, {}});
	wait_for_listen(ses1, "ses1");

	// create torrent
	create_directory("tmp3_ssl", ec);
	std::ofstream file("tmp3_ssl/temporary");
	add_torrent_params addp = ::create_torrent(&file, "temporary"
		, 16 * 1024, 13, false, {}, combine_path("..", combine_path("ssl", "root_ca_cert.pem")));
	file.close();

	TEST_CHECK(!addp.ti->ssl_cert().empty());

	addp.save_path = "tmp3_ssl";
	addp.flags &= ~torrent_flags::paused;
	addp.flags &= ~torrent_flags::auto_managed;

	torrent_handle tor1 = ses1.add_torrent(addp, ec);

	tor1.set_ssl_certificate(
		combine_path("..", combine_path("ssl", "peer_certificate.pem"))
		, combine_path("..", combine_path("ssl", "peer_private_key.pem"))
		, combine_path("..", combine_path("ssl", "dhparams.pem"))
		, "test");

	alert const* a = wait_for_alert(ses1
		, torrent_finished_alert::alert_type, "ses1");
	TEST_CHECK(a);
	if (a)
	{
		TEST_EQUAL(a->type(), torrent_finished_alert::alert_type);
	}

	for (int i = 0; i < num_attacks; ++i)
	{
		bool const success = try_connect(ses1, port, addp.ti, attacks[i].flags);
		TEST_EQUAL(success, attacks[i].expect);
	}
}


// reads a fixture certificate from test/ssl/
std::string read_test_ssl_file(std::string const& name)
{
	std::string const path = combine_path("..", combine_path("ssl", name));
	std::ifstream f(path);
	std::stringstream buf;
	buf << f.rdbuf();
	return buf.str();
}

void test_ssl_magnet(bool const seed_has_cert)
{
	error_code ec;
	filesystem::remove_all("tmp4_ssl");
	filesystem::remove_all("tmp5_ssl");

	// set up session
	int port = 1024 + rand() % 50000;
	settings_pack sett = settings();
	sett.set_int(settings_pack::max_retry_port_bind, 100);

	char listen_iface[100];
	std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%ds", port);
	sett.set_str(settings_pack::listen_interfaces, listen_iface);
	sett.set_bool(settings_pack::enable_dht, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);

	lt::session ses2(session_params{sett, {}});
	ses2.add_extension(&lt::create_ut_metadata_plugin);

	port += 20;
	std::snprintf(listen_iface, sizeof(listen_iface), "0.0.0.0:%ds", port);
	sett.set_str(settings_pack::listen_interfaces, listen_iface);

	lt::session ses1(session_params{sett, {}});
	ses1.add_extension(&lt::create_ut_metadata_plugin);

	wait_for_listen(ses1, "ses1");
	wait_for_listen(ses2, "ses2");

	// create torrent
	create_directory("tmp4_ssl", ec);
	std::ofstream file("tmp4_ssl/temporary");
	add_torrent_params addp = ::create_torrent(&file, "temporary"
		, 16 * 1024, 13, false, {}, combine_path("..", combine_path("ssl", "root_ca_cert.pem")));
	file.close();

	TEST_CHECK(!addp.ti->ssl_cert().empty());

	addp.save_path = "tmp4_ssl";
	addp.flags &= ~torrent_flags::paused;
	addp.flags &= ~torrent_flags::auto_managed;

	torrent_handle tor1 = ses1.add_torrent(addp, ec);

	if (seed_has_cert)
	{
		tor1.set_ssl_certificate(
			combine_path("..", combine_path("ssl", "peer_certificate.pem"))
			, combine_path("..", combine_path("ssl", "peer_private_key.pem"))
			, combine_path("..", combine_path("ssl", "dhparams.pem"))
			, "test");
	}

	alert const* a = wait_for_alert(ses1
		, torrent_finished_alert::alert_type, "ses1");
	TEST_CHECK(a);
	if (a)
	{
		TEST_EQUAL(a->type(), torrent_finished_alert::alert_type);
	}

	// create a new session with add torrent params using the root_certificate
	create_directory("tmp5_ssl", ec);
	add_torrent_params addp2;
	addp2.save_path = "tmp5_ssl";
	addp2.info_hashes = addp.ti->info_hashes();
	addp2.flags &= ~torrent_flags::paused;
	addp2.flags &= ~torrent_flags::auto_managed;

	addp2.root_certificate = read_test_ssl_file("root_ca_cert.pem");

	torrent_handle tor2 = ses2.add_torrent(addp2, ec);

	tor2.set_ssl_certificate(
		combine_path("..", combine_path("ssl", "peer_certificate.pem"))
		, combine_path("..", combine_path("ssl", "peer_private_key.pem"))
		, combine_path("..", combine_path("ssl", "dhparams.pem"))
		, "test");

	// make sure they've taken effect
	// this will cause a round-trip to the main thread, and make sure the
	// previous async. calls have completed
	ses1.listen_port();
	ses2.listen_port();

	// connect the peers after setting the certificates
	std::printf("\n\n%s: ses2: connecting peer port: %d\n\n\n"
		, time_now_string().c_str(), port);
	tor2.connect_peer(tcp::endpoint(make_address("127.0.0.1", ec)
		, std::uint16_t(port)));

	if (!seed_has_cert) {
		// The downloader has a certificate, but the seed doesn't. Downloader should
		// fail, as they expect an SSL torrent but the seed doesn't have a certificate
		alert const* a2 = wait_for_alert(ses2
			, peer_disconnected_alert::alert_type, "ses2");
		TEST_CHECK(a2);
		if (a2)
		{
			TEST_EQUAL(a2->type(), peer_disconnected_alert::alert_type);
		}
	}
	else
	{
		alert const* a2 = wait_for_alert(ses2
			, torrent_finished_alert::alert_type, "ses2");
		TEST_CHECK(a2);
		if (a2)
		{
			TEST_EQUAL(a2->type(), torrent_finished_alert::alert_type);
		}
	}
}

// the fixture .pem files are "openssl x509 -text" dumps: a human-readable
// description of the certificate precedes the actual PEM block. Returns just
// the PEM block, a differently-formatted (but equivalent) encoding of the
// same certificate.
std::string strip_pem_preamble(std::string const& pem)
{
	auto const pos = pem.find("-----BEGIN CERTIFICATE-----");
	TEST_CHECK(pos != std::string::npos);
	return pem.substr(pos);
}

// mirrors what torrent::init_ssl() does: set up a throwaway trust store just
// to get at the fingerprint set_trust_certificate() computes as a side effect
sha256_hash fingerprint_cert(std::string const& pem)
{
	aux::ssl::context ctx(aux::ssl::context::tls);
	error_code ec;
	sha256_hash const fp = aux::ssl::set_trust_certificate(ctx.native_handle(), pem, ec);
	if (ec)
	{
		std::printf("set_trust_certificate() failed: %s (pem size: %d)\n",
			ec.message().c_str(),
			int(pem.size()));
		TEST_CHECK(!ec);
	}
	return fp;
}

// a magnet link learns that it's an SSL torrent from the metadata. A peer that
// connected over plain TCP before then was never authenticated and must be
// disconnected
void test_plain_peer_before_metadata()
{
	settings_pack sett = settings();
	sett.set_str(settings_pack::listen_interfaces, test_listen_interface());
	sett.set_bool(settings_pack::enable_dht, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);
	sett.set_bool(settings_pack::enable_incoming_utp, false);
	sett.set_bool(settings_pack::enable_outgoing_utp, false);
	sett.set_int(settings_pack::in_enc_policy, settings_pack::pe_disabled);
	sett.set_int(settings_pack::out_enc_policy, settings_pack::pe_disabled);
	lt::session ses(session_params{sett, {}});
	wait_for_listen(ses, "ses");

	add_torrent_params const addp = ::create_torrent(nullptr,
		"temporary",
		16 * 1024,
		13,
		false,
		{},
		combine_path("..", combine_path("ssl", "root_ca_cert.pem")));
	TEST_CHECK(!addp.ti->ssl_cert().empty());

	add_torrent_params magnet;
	magnet.save_path = "tmp6_ssl";
	magnet.info_hashes = addp.ti->info_hashes();
	magnet.flags &= ~torrent_flags::paused;
	magnet.flags &= ~torrent_flags::auto_managed;
	torrent_handle const th = ses.add_torrent(magnet);

	boost::asio::io_context ios;
	tcp::socket s(ios);
	error_code ec;
	s.connect(ep("127.0.0.1", ses.listen_port()), ec);
	TEST_CHECK(!ec);

	char handshake[] = "\x13"
					   "BitTorrent protocol\0\0\0\0\0\0\0\0"
					   "                    " // space for info-hash
					   "                    "; // space for peer-id
	std::memcpy(handshake + 28, magnet.info_hashes.v1.data(), 20);
	std::memset(handshake + 48, 'a', 20);
	boost::asio::write(s, boost::asio::buffer(handshake, sizeof(handshake) - 1), ec);
	TEST_CHECK(!ec);

	// receiving the handshake means the peer is attached to the torrent
	std::array<char, 68> response;
	boost::asio::read(s, boost::asio::buffer(response), ec);
	TEST_CHECK(!ec);

	th.set_metadata(addp.ti->info_section());

	alert const* a = wait_for_alert(ses, peer_disconnected_alert::alert_type, "ses");
	TEST_CHECK(a);
	if (auto const* pd = alert_cast<peer_disconnected_alert>(a))
		TEST_EQUAL(pd->error, error_code(errors::requires_ssl_connection));
}

} // anonymous namespace

TORRENT_TEST(ssl_cert_fingerprint)
{
	std::string const cert_a = read_test_ssl_file("root_ca_cert.pem");
	std::string const cert_b = read_test_ssl_file("server.pem");

	// deterministic: the same certificate fingerprints the same way twice
	TEST_CHECK(fingerprint_cert(cert_a) == fingerprint_cert(cert_a));

	// PEM formatting (here, a human-readable text dump preceding the actual
	// PEM block) does not affect the fingerprint, since it's derived from
	// the parsed certificate's DER encoding, not the raw PEM text
	TEST_CHECK(fingerprint_cert(cert_a) == fingerprint_cert(strip_pem_preamble(cert_a)));

	// different certificates fingerprint differently
	TEST_CHECK(fingerprint_cert(cert_a) != fingerprint_cert(cert_b));

	// invalid input is reported as an error, with an all-zero fingerprint,
	// not a crash or a bogus hash
	aux::ssl::context ctx(aux::ssl::context::tls);
	error_code ec;
	sha256_hash const fp =
		aux::ssl::set_trust_certificate(ctx.native_handle(), "not a certificate", ec);
	TEST_CHECK(ec);
	TEST_CHECK(fp.is_all_zeros());
}

TORRENT_TEST(plain_peer_before_metadata) { test_plain_peer_before_metadata(); }

TORRENT_TEST(malicious_peer)
{
	test_malicious_peer();
}

TORRENT_TEST(ssl_magnet_both_certs) { test_ssl_magnet(true); }
TORRENT_TEST(ssl_magnet_no_seed_cert) { test_ssl_magnet(false); }

TORRENT_TEST(utp_config0) { test_ssl(0, true); }
TORRENT_TEST(utp_config1) { test_ssl(1, true); }
TORRENT_TEST(utp_config2) { test_ssl(2, true); }
TORRENT_TEST(utp_config3) { test_ssl(3, true); }
TORRENT_TEST(utp_config4) { test_ssl(4, true); }
TORRENT_TEST(utp_config5) { test_ssl(5, true); }
TORRENT_TEST(utp_config6) { test_ssl(6, true); }
TORRENT_TEST(utp_config7) { test_ssl(7, true); }
TORRENT_TEST(utp_config8) { test_ssl(8, true); }

TORRENT_TEST(tcp_config0) { test_ssl(0, false); }
TORRENT_TEST(tcp_config1) { test_ssl(1, false); }
TORRENT_TEST(tcp_config2) { test_ssl(2, false); }
TORRENT_TEST(tcp_config3) { test_ssl(3, false); }
TORRENT_TEST(tcp_config4) { test_ssl(4, false); }
TORRENT_TEST(tcp_config5) { test_ssl(5, false); }
TORRENT_TEST(tcp_config6) { test_ssl(6, false); }
TORRENT_TEST(tcp_config7) { test_ssl(7, false); }
TORRENT_TEST(tcp_config8) { test_ssl(8, false); }
#else
TORRENT_TEST(disabled) {}
#endif // TORRENT_SSL_PEERS
