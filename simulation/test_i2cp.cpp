/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "transfer_sim.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/announce_entry.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/http_connection.hpp"
#include "libtorrent/aux_/resolver.hpp"

namespace {
namespace asio = sim::asio;
using lt::error_code;
using lt::aux::i2cp::integer;
using lt::aux::i2cp::read;

struct client
{
	explicit client(asio::io_context& ios)
		: socket(ios)
	{}
	asio::ip::tcp::socket socket;
	std::array<char, 5> header{};
	std::string body;
	std::string dest;
	std::deque<std::string> queue;
	std::string held;
	bool renewed = false;

	void send(int type, std::string const& data)
	{
		queue.push_back(integer(data.size(), 4) + integer(unsigned(type), 1) + data);
		if (queue.size() == 1)
			write();
	}
	void write()
	{
		asio::async_write(socket, asio::buffer(queue.front()), [this](error_code ec, std::size_t) {
			if (ec)
				return;
			queue.pop_front();
			if (!queue.empty())
				write();
		});
	}
};

struct router
{
	explicit router(asio::io_context& context, bool drop)
		: ios(context)
		, acceptor(ios)
		, loss(drop)
	{
		acceptor.open(asio::ip::tcp::v4());
		acceptor.bind({asio::ip::address_v4::any(), 7654});
		acceptor.listen(10);
		accept();
	}

	void accept()
	{
		auto& c = clients.emplace_back(ios);
		acceptor.async_accept(c.socket, [this, &c](error_code ec) {
			if (ec)
				return;
			accept();
			asio::async_read(
				c.socket, asio::buffer(c.header.data(), 1), [this, &c](error_code e, std::size_t) {
					if (e)
						return;
					if (c.header[0] == 'H')
					{
						c.body = "H";
						return sam(c);
					}
					TEST_EQUAL(c.header[0], '*');
					next(c);
				});
		});
	}

	// Both protocols share a test port so only the protocol setting changes.
	void sam(client& c)
	{
		asio::async_read(
			c.socket, asio::buffer(c.header.data(), 1), [this, &c](error_code ec, std::size_t) {
				if (ec)
					return;
				if (c.header[0] != '\n')
				{
					c.body += c.header[0];
					return sam(c);
				}
				if (c.body.find("HELLO VERSION") == 0)
					c.queue.emplace_back("HELLO REPLY RESULT=OK VERSION=3.1\n");
				else if (c.body.find("SESSION CREATE") == 0)
					c.queue.emplace_back("SESSION STATUS RESULT=OK\n");
				else if (c.body == "NAMING LOOKUP NAME=ME")
					c.queue.emplace_back("NAMING REPLY RESULT=OK NAME=ME VALUE=local-dest\n");
				else if (c.body.find("STREAM ACCEPT") == 0)
				{
					++sam_accepts;
					c.queue.emplace_back("STREAM STATUS RESULT=OK\n");
				}
				else
				{
					TEST_ERROR("unexpected SAM request");
					return;
				}
				if (c.queue.size() == 1)
					c.write();
				c.body.clear();
				sam(c);
			});
	}

	void next(client& c)
	{
		asio::async_read(c.socket, asio::buffer(c.header), [this, &c](error_code ec, std::size_t) {
			if (ec)
				return;
			auto const len = read({c.header.data(), 4});
			TEST_CHECK(len <= 65536);
			if (len > 65536)
				return;
			c.body.resize(std::size_t(len));
			asio::async_read(c.socket, asio::buffer(c.body), [this, &c](error_code e, std::size_t) {
				if (e)
					return;
				handle(c);
				next(c);
			});
		});
	}

	std::uint64_t date() const
	{
		return 1722056360000ULL
			+ std::uint64_t(lt::total_milliseconds(lt::aux::steady_clock::now().time_since_epoch()))
			+ skew;
	}

	void handle(client& c)
	{
		auto const& data = c.body;
		auto const id = integer(1, 2);
		switch (c.header[4])
		{
			case 32:
				c.send(33, integer(date(), 8));
				break;
			case 1: {
				c.dest = data.substr(0, 391);
				auto const now = read(data.substr(data.size() - 72, 8));
				TEST_CHECK(now <= date() && now + 1000 >= date());
				if (refuse)
				{
					c.send(20, id + integer(4, 1));
					break;
				}
				c.send(20, id + integer(1, 1));
				c.send(37, id + integer(1, 1) + std::string(36, 'g') + integer(date() + 600000, 8));
				break;
			}
			case 41: {
				TEST_CHECK(data.substr(3, 391) == c.dest);
				auto const published = read(data.substr(394, 4));
				auto const expected = (date() + (c.renewed ? 120000u : 0u)) / 1000;
				TEST_CHECK(published <= expected && published + 1 >= expected);
				if (c.renewed)
				{
					++renewals;
					break;
				}
				if (skew)
				{
					// Correct the clock again after the first lease set, while the
					// session is live. The next publication must use the new date.
					c.renewed = true;
					c.send(33, integer(date() + 120000, 8));
					c.send(37,
						id + integer(1, 1) + std::string(36, 'h') + integer(date() + 720000, 8));
				}
				++sessions;
				if (c.socket.remote_endpoint().address() == addr("50.0.0.3"))
					tracker = c.dest;
				if (c.socket.remote_endpoint().address() == addr("50.0.0.2"))
					seed = lt::hasher256(c.dest).final();
				break;
			}
			case 38:
				if (data.substr(12) == "pending.i2p" && ++pending == 3)
					c.send(30, integer(0, 1));

				if (data.substr(12) == "tracker.i2p")
				{
					c.send(39, data.substr(0, 6) + integer(0, 1) + tracker);
					break;
				}
				for (auto const& peer : clients)
					if (!peer.dest.empty()
						&& lt::hasher256(peer.dest).final().to_string() == data.substr(11))
						c.send(39, data.substr(0, 6) + integer(0, 1) + peer.dest);
				break;
			case 36: {
				auto const expires = read(data.substr(data.size() - 8));
				auto const expected = date() + (skew ? 120000u : 0u) + 60000;
				// A burst can spend over a second queued on the simulated TCP link.
				TEST_CHECK(expires <= expected && expires + 3000 >= expected);
				++messages;
				if (loss && messages % 13 == 0)
					break;
				auto const msg = id + integer(1, 4) + data.substr(393, data.size() - 405);
				for (auto& peer : clients)
				{
					if (peer.dest != data.substr(2, 391))
						continue;
					if (loss && messages % 17 == 0 && peer.held.empty())
					{
						peer.held = msg;
						continue;
					}
					peer.send(31, msg);
					if (loss && messages % 19 == 0)
						peer.send(31, msg);
					if (!peer.held.empty())
					{
						peer.send(31, peer.held);
						peer.held.clear();
					}
				}
				break;
			}
			case 3:
				++destroyed;
				break;
			default:
				TEST_ERROR("unexpected I2CP message");
		}
	}

	asio::io_context& ios;
	asio::ip::tcp::acceptor acceptor;
	std::deque<client> clients;
	bool loss;
	bool refuse = false;
	int pending = 0;
	int sam_accepts = 0;
	int destroyed = 0;
	std::uint64_t skew = 0;
	int messages = 0;
	int sessions = 0;
	int renewals = 0;
	lt::sha256_hash seed;
	std::string tracker;
};

void transfer(bool loss, bool restart)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1")), b(sim, addr("50.0.0.2"));
	router server(r, loss);
	// Exercise both forms of HostLookup. The tracker has a name and
	// returns the seed as a compact SHA-256 destination hash.
	bool const use_tracker = !loss && !restart;
	asio::io_context t(sim, addr("50.0.0.3"));
	auto tracker = std::make_shared<lt::aux::i2cp_session>(t);
	int accepted = 0;
	if (use_tracker)
	{
		server.skew = 3600000;
		tracker->incoming = [&](lt::aux::i2cp_stream socket) {
			++accepted;
			auto s = std::make_shared<lt::aux::i2cp_stream>(std::move(socket));
			auto req = std::make_shared<std::array<char, 4096>>();
			s->async_read_some(asio::buffer(*req), [&, s, req](error_code ec, std::size_t len) {
				if (ec)
					return;
				TEST_CHECK(lt::string_view(req->data(), len).find("GET /announce?") == 0);
				auto const body = "d8:intervali1800e5:peers32:" + server.seed.to_string() + "e";
				auto reply = std::make_shared<std::string>(
					sim::send_response(200, "OK", int(body.size())) + body);
				s->async_write_some(
					asio::buffer(*reply), [s, reply](error_code e, std::size_t size) {
						TEST_CHECK(!e);
						TEST_EQUAL(size, reply->size());
						s->close();
					});
			});
		};
		tracker->open("60.0.0.1", 7654, {}, [](error_code ec) { TEST_CHECK(!ec); });
	}
	lt::session_params params;
	auto& pack = params.settings;
	pack = settings();
	using lt::settings_pack;
	pack.set_str(settings_pack::i2p_hostname, "60.0.0.1");
	pack.set_int(settings_pack::i2p_port, 7654);
	pack.set_int(settings_pack::i2p_protocol, settings_pack::i2p_i2cp);
	pack.set_str(settings_pack::listen_interfaces, "50.0.0.1:6881");
	params.disk_io_constructor = test_disk();
	auto downloader = std::make_shared<lt::session>(params, a);
	pack.set_str(settings_pack::listen_interfaces, "50.0.0.2:6881");
	params.disk_io_constructor = test_disk().set_files(existing_files_mode::full_valid);
	auto seed = std::make_shared<lt::session>(params, b);
	auto atp = ::create_test_torrent(32768, 10, lt::create_flags_t{});
	atp.save_path = ".";
	atp.flags |= lt::torrent_flags::i2p_torrent;
	atp.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
	downloader->async_add_torrent(atp);
	seed->async_add_torrent(atp);
	print_alerts(*downloader, [](lt::session&, lt::alert const*) {}, 0);
	bool incoming = false;
	print_alerts(
		*seed,
		[&](lt::session&, lt::alert const* event) {
			if (auto const* alert = lt::alert_cast<lt::incoming_connection_alert>(event))
				incoming |= alert->socket_type == lt::socket_type_t::i2p;
		},
		1);
	lt::session_proxy zombies[2];
	sim::timer reset(sim, lt::seconds(3), [&](error_code) {
		if (!restart)
			return;
		for (auto& c : server.clients)
			if (c.socket.is_open())
				c.socket.close();
	});
	sim::timer connect(sim, lt::seconds(10), [&](error_code) {
		TEST_EQUAL(server.sessions, restart ? 4 : (use_tracker ? 3 : 2));
		TEST_EQUAL(server.renewals, use_tracker ? 3 : 0);
		TEST_CHECK(!server.seed.is_all_zeros());
		auto const torrents = downloader->get_torrents();
		if (torrents.empty())
			return;
		if (use_tracker)
			torrents.front().add_tracker(lt::announce_entry("http://tracker.i2p/announce"));
		else
			torrents.front().connect_peer(server.seed);
	});
	sim::timer stop(sim, lt::seconds(150), [&](error_code) {
		TEST_CHECK(server.messages > 100);
		if (use_tracker)
			TEST_CHECK(accepted > 0);
		TEST_CHECK(incoming);
		TEST_CHECK(is_seed(*downloader));
		zombies[0] = downloader->abort();
		zombies[1] = seed->abort();
		downloader.reset();
		seed.reset();
		tracker->close();
		server.acceptor.close();
	});
	sim.run();
}
}
TORRENT_TEST(i2cp_transfer) { transfer(false, false); }
TORRENT_TEST(i2cp_loss) { transfer(true, false); }
TORRENT_TEST(i2cp_restart) { transfer(false, true); }
TORRENT_TEST(i2cp_refused)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	server.refuse = true;
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	int calls = 0;
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(ec == lt::i2p_error::i2p_error);
		++calls;
	});
	sim.run();
	TEST_EQUAL(calls, 1);
	TEST_CHECK(session->stopped());
	TEST_EQUAL(server.sessions, 0);
}

TORRENT_TEST(i2cp_disconnect)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	std::array<int, 3> calls{};
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		for (auto& count : calls)
			session->lookup("pending.i2p", [&count](error_code e, char const* dest) {
				TEST_CHECK(e == boost::asio::error::connection_reset);
				TEST_CHECK(!dest);
				++count;
			});
	});
	sim.run();
	for (auto count : calls)
		TEST_EQUAL(count, 1);
	TEST_EQUAL(server.pending, 3);
	TEST_CHECK(session->stopped());
}

TORRENT_TEST(i2cp_idle)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	session->open("60.0.0.1", 7654, {}, [](error_code ec) { TEST_CHECK(!ec); });
	int calls = 0;
	sim::timer wake(sim, lt::seconds(120), [&](error_code) {
		session->lookup("silent.i2p", [&](error_code ec, char const*) {
			TEST_CHECK(ec == boost::asio::error::timed_out);
			++calls;
		});
	});
	sim::timer stop(sim, lt::seconds(140), [&](error_code) { session->close(); });
	// Continuous polling would dispatch over 2400 callbacks before the lookup alone.
	TEST_CHECK(sim.run() < 1000);
	TEST_EQUAL(calls, 1);
}

TORRENT_TEST(i2cp_invalid_key)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	server.tracker = std::string(387, 0); // Legacy DSA destination.
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	auto ecdsa = lt::aux::i2cp::identity{}.destination;
	ecdsa[388] = 1;
	lt::aux::i2cp_stream peer(session, lt::aux::i2cp::encode_destination(ecdsa));
	int calls = 0;
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, [&](error_code e) {
			TEST_CHECK(e == lt::i2p_error::invalid_key);
			++calls;
		});
		session->lookup("tracker.i2p", [&](error_code e, char const* dest) {
			TEST_CHECK(e == lt::i2p_error::invalid_key);
			TEST_CHECK(!dest);
			++calls;
			session->close();
		});
	});
	sim.run();
	TEST_EQUAL(calls, 2);
}

TORRENT_TEST(i2cp_tracker_invalid_key)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	lt::i2p_connection bridge(a);
	lt::aux::resolver resolver(a);
	int calls = 0;
	auto http = std::make_shared<lt::aux::http_connection>(
		a,
		resolver,
		[&](error_code ec,
			lt::aux::http_parser const&,
			lt::span<char const>,
			lt::aux::http_connection&) {
			TEST_CHECK(ec == lt::i2p_error::invalid_key);
			++calls;
		},
		4096,
		lt::aux::http_connect_handler{},
		lt::aux::http_filter_handler{},
		lt::aux::hostname_filter_handler{}
#if TORRENT_USE_SSL
		,
		std::weak_ptr<lt::aux::ssl::context>{}
#endif
	);
	bridge.open_i2cp("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		auto const dest = lt::aux::i2cp::encode_destination(std::string(387, 0));
		http->get("http://" + dest + ".i2p/announce",
			lt::seconds(2),
			nullptr,
			0,
			{},
			{},
			{},
			{},
			&bridge);
	});
	sim::timer stop(sim, lt::seconds(10), [&](error_code) {
		error_code ignored;
		bridge.close(ignored);
	});
	sim.run();
	TEST_EQUAL(calls, 1);
	TEST_EQUAL(server.messages, 0);
}

TORRENT_TEST(i2cp_switch)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	using lt::settings_pack;
	lt::session_params params;
	params.settings = settings();
	params.settings.set_str(settings_pack::i2p_hostname, "60.0.0.1");
	params.settings.set_int(settings_pack::i2p_port, 7654);
	params.settings.set_str(settings_pack::listen_interfaces, "50.0.0.1:6881");
	params.disk_io_constructor = test_disk();
	auto session = std::make_shared<lt::session>(params, a);
	lt::session_proxy zombie;
	settings_pack change;
	sim::timer direct(sim, lt::seconds(3), [&](error_code) {
		TEST_EQUAL(server.sam_accepts, 1);
		change.set_int(settings_pack::i2p_protocol, settings_pack::i2p_i2cp);
		session->apply_settings(change);
	});
	sim::timer bridge(sim, lt::seconds(6), [&](error_code) {
		TEST_EQUAL(server.sessions, 1);
		change.set_int(settings_pack::i2p_protocol, settings_pack::i2p_sam);
		session->apply_settings(change);
	});
	sim::timer stop(sim, lt::seconds(9), [&](error_code) {
		TEST_EQUAL(server.sam_accepts, 2);
		TEST_EQUAL(server.destroyed, 1);
		zombie = session->abort();
		session.reset();
		server.acceptor.close();
	});
	sim.run();
}
#endif
