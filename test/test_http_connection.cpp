/*

Copyright (c) 2016, Steven Siloti
Copyright (c) 2007-2010, 2013-2022, Arvid Norberg
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2017-2018, 2020-2021, Alden Torres
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "setup_transfer.hpp"
#include "test_utils.hpp"

#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/socket_io.hpp" // print_endpoint
#include "libtorrent/aux_/http_connection.hpp"
#include "libtorrent/aux_/resolver.hpp"
#include "libtorrent/aux_/storage_utils.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/i2p_stream.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <optional>

using namespace lt;

namespace {

io_context ios;
aux::resolver res(ios);

int connect_handler_called = 0;
int handler_called = 0;
int data_size = 0;
int http_status = 0;
error_code g_error_code;
char data_buffer[4000];

void print_http_header(aux::http_parser const& p)
{
	std::cout << time_now_string() << " < " << p.status_code() << " " << p.message() << std::endl;

	for (auto const& i : p.headers())
	{
		std::cout << time_now_string() << " < " << i.first << ": " << i.second << std::endl;
	}
}

void http_connect_handler_test(aux::http_connection& c)
{
	++connect_handler_called;
	TEST_CHECK(c.socket().is_open());
	error_code ec;
	std::cout << time_now_string() << " connected to: "
		<< aux::print_endpoint(c.socket().remote_endpoint(ec)) << std::endl;
// this is not necessarily true when using a proxy and proxying hostnames
//	TEST_CHECK(c.socket().remote_endpoint(ec).address() == make_address("127.0.0.1", ec));
}

void http_handler_test(error_code const& ec, aux::http_parser const& parser
	, span<char const> data, aux::http_connection&)
{
	++handler_called;
	data_size = int(data.size());
	g_error_code = ec;
	TORRENT_ASSERT(data.empty() || parser.finished());

	if (parser.header_finished())
	{
		http_status = parser.status_code();
		if (http_status == 200)
		{
			TEST_CHECK(span<char>(data_buffer, data.size()) == data);
		}
	}
	print_http_header(parser);
}

void reset_globals()
{
	connect_handler_called = 0;
	handler_called = 0;
	data_size = 0;
	http_status = 0;
	g_error_code = error_code();
}

void run_test(std::string const& url, int size, int status, int connected
	, std::optional<error_code> ec, aux::proxy_settings const& ps
	, std::string const& auth = std::string())
{
	reset_globals();

	std::cout << " ===== TESTING: " << url << " =====" << std::endl;

	std::cout << time_now_string()
		<< " expecting: size: " << size
		<< " status: " << status
		<< " connected: " << connected
		<< " error: " << (ec?ec->message():"no error") << std::endl;

#if TORRENT_USE_SSL
	auto const ssl_ctx = std::make_shared<aux::ssl::context>(aux::ssl::context::tls_client);
	ssl_ctx->set_verify_mode(aux::ssl::context::verify_none);
	ssl_ctx->set_options(aux::ssl::no_legacy_tls_versions);
#endif

	std::shared_ptr<aux::http_connection> h = std::make_shared<aux::http_connection>(ios,
		res,
		&::http_handler_test,
		1024 * 1024,
		&::http_connect_handler_test,
		aux::http_filter_handler(),
		aux::hostname_filter_handler()
#if TORRENT_USE_SSL
			,
		ssl_ctx
#endif
	);
	h->get(url, seconds(5), &ps, 5, "test/user-agent", std::nullopt, aux::resolver_flags{}, auth);
	ios.restart();
	ios.run();

	std::string const n = time_now_string();
	std::cout << n << " connect_handler_called: " << connect_handler_called << std::endl;
	std::cout << n << " handler_called: " << handler_called << std::endl;
	std::cout << n << " status: " << http_status << std::endl;
	std::cout << n << " size: " << data_size << std::endl;
	std::cout << n << " expected-size: " << size << std::endl;
	std::cout << n << " error_code: " << g_error_code.message() << std::endl;
	TEST_CHECK(connect_handler_called == connected);
	TEST_CHECK(handler_called == 1);
	TEST_CHECK(data_size == size || size == -1);
	TEST_CHECK(!ec || g_error_code == *ec);
	TEST_CHECK(http_status == status || status == -1);
}

enum suite_flags_t
{
	flag_chunked_encoding = 1,
	flag_keepalive = 2,
	flag_send_host = 4,
};

void run_suite(std::string const& protocol
	, settings_pack::proxy_type_t proxy_type
	, int flags = flag_keepalive)
{
	aux::random_bytes(data_buffer);
	ofstream("test_file").write(data_buffer, 3216);

	// starting the web server will also generate test_file.gz (from test_file)
	// so it has to happen after we write test_file
	int port = start_web_server(protocol == "https"
		, (flags & flag_chunked_encoding) != 0
		, (flags & flag_keepalive) != 0);

	aux::proxy_settings ps;
	ps.hostname = "127.0.0.1";
	ps.username = "testuser";
	ps.password = "testpass";
	ps.type = proxy_type;

	if (ps.type != settings_pack::none)
		ps.port = aux::numeric_cast<std::uint16_t>(start_proxy(ps.type));
	ps.send_host_in_connect = flags & flag_send_host;

	using err = std::optional<error_code>;

	char url[256];
	std::snprintf(url, sizeof(url), "%s://127.0.0.1:%d/", protocol.c_str(), port);
	std::string url_base(url);

	run_test(url_base + "relative/redirect", 3216, 200, 2, error_code(), ps);
	run_test(url_base + "redirect", 3216, 200, 2, error_code(), ps);
	// the actual error code for an abort caused by too many
	// redirects is a bit unpredictable. under SSL for instance,
	// it will be an ungraceful shutdown
	run_test(url_base + "infinite_redirect", 0, 301, 6, err(), ps);
	run_test(url_base + "test_file", 3216, 200, 1, error_code(), ps);
	run_test(url_base + "test_file.gz", 3216, 200, 1, error_code(), ps);
	run_test(url_base + "non-existing-file", -1, 404, 1, err(), ps);
	run_test(url_base + "password_protected", 3216, 200, 1, error_code(), ps
		, "testuser:testpass");

	// same-origin redirect: the Authorization header must be forwarded so
	// the redirect target (/password_protected) responds with 200
	run_test(url_base + "redirect_auth", 3216, 200, 2, error_code(), ps, "testuser:testpass");

	// cross-origin redirect: the Authorization header must NOT be forwarded
	// to the new origin, so /password_protected responds with 401. Only
	// run this without a proxy -- the redirect target uses "localhost"
	// instead of "127.0.0.1" and our test proxy can't always reach it.
	if (ps.type == settings_pack::none)
	{
		run_test(url_base + "redirect_auth_external", -1, 401, 2, err(), ps, "testuser:testpass");
	}

	// try a very long path
	std::string path;
	for (int i = 0; i < 6000; ++i)
	{
		path += static_cast<char>(i % 26) + 'a';
	}
	run_test(url_base + path, 0, 404, 1, err(), ps);

	// only run the tests to handle NX_DOMAIN if we have a proper internet
	// connection that doesn't inject false DNS responses (like Comcast does)
	hostent* h = gethostbyname("non-existent-domain.se");
	std::printf("gethostbyname(\"non-existent-domain.se\") = %p. h_errno = %d\n"
		, static_cast<void*>(h), h_errno);
	if (h == nullptr && h_errno == HOST_NOT_FOUND)
	{
		// if we have a proxy, we'll be able to connect to it, we will just get an
		// error from the proxy saying it failed to connect to the final target
		if (protocol == "http" && (ps.type == settings_pack::http || ps.type == settings_pack::http_pw))
			run_test(protocol + "://non-existent-domain.se/non-existing-file", -1, -1, 1, err(), ps);
		else
			run_test(protocol + "://non-existent-domain.se/non-existing-file", -1, -1, 0, err(), ps);
	}
	if (ps.type != settings_pack::none)
		stop_proxy(ps.port);
	stop_web_server();
}

} // anonymous namespace

#if TORRENT_USE_SSL
TORRENT_TEST(no_proxy_ssl) { run_suite("https", settings_pack::none); }
TORRENT_TEST(http_ssl) { run_suite("https", settings_pack::http); }
TORRENT_TEST(http_pw_ssl) { run_suite("https", settings_pack::http_pw); }
TORRENT_TEST(socks5_proxy_ssl) { run_suite("https", settings_pack::socks5); }
TORRENT_TEST(socks5_pw_proxy_ssl) { run_suite("https", settings_pack::socks5_pw); }

// Test CONNECT requests with/without Host header for SSL
// When send_host_in_connect=false (default): CONNECT should use IP:port and Host header should contain IP:port
TORRENT_TEST(https_connect_without_host_header) { run_suite("https", settings_pack::http, flag_keepalive); }
// When send_host_in_connect=true: CONNECT should use hostname:port and Host header should contain hostname:port
TORRENT_TEST(https_connect_with_host_header) { run_suite("https", settings_pack::http, flag_keepalive | flag_send_host); }
#endif // TORRENT_USE_SSL

TORRENT_TEST(http_proxy) { run_suite("http", settings_pack::http); }
TORRENT_TEST(http_pwproxy) { run_suite("http", settings_pack::http_pw); }
TORRENT_TEST(socks5_proxy) { run_suite("http", settings_pack::socks5); }
TORRENT_TEST(socks5_pw_proxy) { run_suite("http", settings_pack::socks5_pw); }

// Test CONNECT requests with/without Host header
// When send_host_in_connect=false (default): CONNECT should use IP:port and Host header should contain IP:port
TORRENT_TEST(http_connect_without_host_header) { run_suite("http", settings_pack::http, flag_keepalive); }
// When send_host_in_connect=true: CONNECT should use hostname:port and Host header should contain hostname:port
TORRENT_TEST(http_connect_with_host_header) { run_suite("http", settings_pack::http, flag_keepalive | flag_send_host); }

TORRENT_TEST(no_keepalive)
{
	run_suite("http", settings_pack::none, 0);
}

// the server sends a response without a content-length that exactly fills
// the initial receive buffer, and then closes the connection. The receive
// buffer is grown while waiting for more data, and the parser passed to the
// handler on EOF must refer to the new buffer, not the freed one
TORRENT_TEST(get_body_after_receive_buffer_grows)
{
	tcp::acceptor acceptor(ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0));
	int const port = acceptor.local_endpoint().port();

	std::string response = "HTTP/1.1 200 OK\r\n\r\n";
	std::size_t const header_size = response.size();
	response.resize(4096, 'x');

	tcp::socket server(ios);
	acceptor.async_accept(server, [&](error_code const& ec) {
		if (ec)
			return;
		boost::asio::async_write(
			server, boost::asio::buffer(response), [&](error_code const&, std::size_t) {
				error_code ignore;
				server.shutdown(tcp::socket::shutdown_send, ignore);
			});
	});

	int called = 0;
	auto handler = [&](error_code const& ec,
					   aux::http_parser const& parser,
					   span<char const> data,
					   aux::http_connection&) {
		++called;
		// the error category is compared by address, and the test binary has
		// a different instance of it than the library when it's a DLL
		TEST_EQUAL(ec.value(), int(boost::asio::error::eof));
		TEST_EQUAL(std::string(ec.category().name()), std::string("asio.misc"));
		TEST_CHECK(parser.header_finished());
		span<char const> const body = parser.get_body();
		TEST_EQUAL(body.size(), int(response.size() - header_size));
		TEST_CHECK(body == data);
		TEST_CHECK(std::all_of(body.begin(), body.end(), [](char c) { return c == 'x'; }));
	};

	auto h = std::make_shared<aux::http_connection>(ios,
		res,
		handler,
		1024 * 1024,
		aux::http_connect_handler(),
		aux::http_filter_handler(),
		aux::hostname_filter_handler()
#if TORRENT_USE_SSL
			,
		std::weak_ptr<aux::ssl::context>{}
#endif
	);
	h->get("http://127.0.0.1:" + std::to_string(port) + "/", seconds(5));
	ios.restart();
	ios.run();

	TEST_EQUAL(called, 1);
}

#if TORRENT_USE_I2P
TORRENT_TEST(i2p_http_requires_sam_even_with_http_proxy)
{
	for (auto const proxy_type : {settings_pack::none, settings_pack::http, settings_pack::http_pw})
	{
		aux::proxy_settings ps;
		ps.type = proxy_type;
		ps.hostname = "127.0.0.1";
		ps.port = 1;
		ps.proxy_hostnames = true;
		run_test("http://tracker.i2p/announce", 0, -1, 0, error_code(errors::no_i2p_router), ps);
	}
}

namespace {

// records every command it receives. It accepts the session, answers name
// lookups with lookup_value and drops stream connections
struct mock_sam_bridge
{
	mock_sam_bridge(io_context& ioc, std::string value)
		: lookup_value(std::move(value))
		, m_ios(ioc)
		, m_acceptor(ioc, tcp::endpoint(make_address_v4("127.0.0.1"), 0), false)
	{
		accept();
	}

	int port() const { return m_acceptor.local_endpoint().port(); }

	void close()
	{
		error_code ec;
		m_acceptor.close(ec);
		for (auto& c : m_conns)
			c->sock.close(ec);
	}

	bool received(std::string const& prefix) const
	{
		return std::any_of(commands.begin(), commands.end(), [&](std::string const& c) {
			return c.starts_with(prefix);
		});
	}

	std::string const lookup_value;
	std::vector<std::string> commands;

private:
	struct conn
	{
		explicit conn(io_context& ioc)
			: sock(ioc)
		{}
		tcp::socket sock;
		std::array<char, 2048> buf;
		std::string line;
		std::string out;
	};

	void accept()
	{
		auto c = std::make_shared<conn>(m_ios);
		m_acceptor.async_accept(c->sock, [this, c](error_code const& ec) {
			if (ec)
				return;
			m_conns.push_back(c);
			read(c);
			accept();
		});
	}

	void read(std::shared_ptr<conn> c)
	{
		c->sock.async_read_some(
			boost::asio::buffer(c->buf), [this, c](error_code const& ec, std::size_t const len) {
				if (ec)
					return;
				c->out.clear();
				for (char const ch : span<char const>(c->buf.data(), int(len)))
				{
					if (ch != '\n')
					{
						c->line += ch;
						continue;
					}
					commands.push_back(c->line);
					std::string const cmd = std::move(c->line);
					c->line.clear();
					if (cmd.starts_with("HELLO"))
						c->out += "HELLO REPLY RESULT=OK\n";
					else if (cmd.starts_with("SESSION CREATE"))
						c->out += "SESSION STATUS RESULT=OK\n";
					else if (cmd.starts_with("NAMING LOOKUP NAME=ME"))
						c->out += "NAMING REPLY RESULT=OK NAME=ME VALUE=" + local_dest() + "\n";
					else if (cmd.starts_with("NAMING LOOKUP"))
						c->out += "NAMING REPLY RESULT=OK NAME=x VALUE=" + lookup_value + "\n";
					else
					{
						error_code ignore;
						c->sock.close(ignore);
						return;
					}
				}
				if (c->out.empty())
					return read(c);
				boost::asio::async_write(c->sock,
					boost::asio::buffer(c->out),
					[this, c](error_code const& e, std::size_t) {
						if (!e)
							read(c);
					});
			});
	}

	static std::string local_dest() { return std::string(516, 'A'); }

	io_context& m_ios;
	tcp::acceptor m_acceptor;
	std::vector<std::shared_ptr<conn>> m_conns;
};

error_code run_i2p_tracker_request(mock_sam_bridge& sam, std::string const& host)
{
	i2p_connection i2p(ios);
	i2p.open("127.0.0.1", sam.port(), i2p_session_options{}, [](error_code const&) {});

	int called = 0;
	error_code result;
	auto const h = std::make_shared<aux::http_connection>(
		ios,
		res,
		[&](error_code const& ec,
			aux::http_parser const&,
			span<char const>,
			aux::http_connection&) {
			++called;
			result = ec;
			sam.close();
			error_code ignore;
			i2p.close(ignore);
		},
		1024 * 1024,
		aux::http_connect_handler(),
		aux::http_filter_handler(),
		aux::hostname_filter_handler()
#if TORRENT_USE_SSL
			,
		std::weak_ptr<aux::ssl::context>{}
#endif
	);
	h->get("http://" + host + "/announce",
		seconds(5),
		nullptr,
		5,
		"",
		std::nullopt,
		aux::resolver_flags{},
		"",
		&i2p);
	ios.restart();
	ios.run_for(seconds(10));
	TEST_EQUAL(called, 1);
	return result;
}

}

TORRENT_TEST(i2p_tracker_connects_to_looked_up_destination)
{
	// a valid destination: arbitrary key material and a null certificate
	std::string dest;
	std::string_view const alphabet = "AZaz09-~";
	for (std::size_t i = 0; i < 512; ++i)
		dest += alphabet[i % alphabet.size()];
	dest += "AAAA";

	mock_sam_bridge sam(ios, dest);
	run_i2p_tracker_request(sam, "tracker.i2p");
	TEST_CHECK(sam.received("NAMING LOOKUP NAME=tracker.i2p"));
	TEST_CHECK(std::any_of(sam.commands.begin(), sam.commands.end(), [&](std::string const& c) {
		return c.starts_with("STREAM CONNECT ") && c.ends_with(" DESTINATION=" + dest);
	}));
}

TORRENT_TEST(i2p_tracker_invalid_looked_up_destination)
{
	// the certificate length doesn't match
	mock_sam_bridge sam(ios, std::string(520, 'A'));
	TEST_EQUAL(run_i2p_tracker_request(sam, "tracker.i2p"), error_code(i2p_error::parse_failed));
	TEST_CHECK(sam.received("NAMING LOOKUP NAME=tracker.i2p"));
	TEST_CHECK(!sam.received("STREAM CONNECT"));
}
#endif
