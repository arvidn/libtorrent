/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "test.hpp"

#if TORRENT_USE_I2P

#include "transfer_sim.hpp"
#include "i2cp_utils.hpp"
#include "libtorrent/i2p_stream.hpp"
#include "libtorrent/announce_entry.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/http_connection.hpp"
#include "libtorrent/aux_/i2cp_session.hpp"
#include "libtorrent/aux_/i2p_transport.hpp"
#include "libtorrent/aux_/resolver.hpp"

namespace {
namespace asio = sim::asio;
using lt::error_code;
using lt::aux::i2cp::destination;
using lt::aux::i2cp::packet;
using bytes = std::vector<char>;
using data_view = lt::span<char const>;

data_view str(lt::string_view s) { return {s.data(), std::ptrdiff_t(s.size())}; }

template <typename T>
T read(data_view data)
{
	TEST_EQUAL(data.size(), int(sizeof(T)));
	char const* ptr = data.data();
	return lt::aux::read_impl(ptr, lt::aux::type<T>());
}

destination to_destination(data_view data)
{
	destination ret{};
	TEST_EQUAL(data.size(), int(ret.size()));
	std::copy(data.begin(), data.end(), ret.begin());
	return ret;
}

struct client
{
	explicit client(asio::io_context& ios)
		: socket(ios)
	{}
	asio::ip::tcp::socket socket;
	std::array<char, 5> header{};
	bytes body;
	std::optional<destination> dest;
	std::deque<bytes> queue;
	bytes held;
	bool renewed = false;

	void send(std::uint8_t const type, std::initializer_list<data_view> parts)
	{
		auto const data = concat(parts);
		push(concat({big_endian(std::uint32_t(data.size())), big_endian(type), data}));
	}
	void push(bytes data)
	{
		queue.push_back(std::move(data));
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
						c.body = {'H'};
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
					c.body.push_back(c.header[0]);
					return sam(c);
				}
				lt::string_view const request(c.body.data(), c.body.size());
				lt::string_view reply;
				if (request.find("HELLO VERSION") == 0)
					reply = "HELLO REPLY RESULT=OK VERSION=3.1\n";
				else if (request.find("SESSION CREATE") == 0)
					reply = "SESSION STATUS RESULT=OK\n";
				else if (request == "NAMING LOOKUP NAME=ME")
					reply = "NAMING REPLY RESULT=OK NAME=ME VALUE=local-dest\n";
				else if (request.find("STREAM ACCEPT") == 0)
				{
					++sam_accepts;
					reply = "STREAM STATUS RESULT=OK\n";
				}
				else if (request.find("STREAM CONNECT") == 0)
					reply = "STREAM STATUS RESULT=CANT_REACH_PEER\n";
				else
				{
					TEST_ERROR("unexpected SAM request");
					return;
				}
				c.push({reply.begin(), reply.end()});
				c.body.clear();
				sam(c);
			});
	}

	void next(client& c)
	{
		asio::async_read(c.socket, asio::buffer(c.header), [this, &c](error_code ec, std::size_t) {
			if (ec)
				return;
			auto const len = read<std::uint32_t>(data_view(c.header).first(4));
			TEST_CHECK(len <= 65536);
			if (len > 65536)
				return;
			c.body.resize(len);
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
		data_view const data = c.body;
		auto const id = big_endian(std::uint16_t(1));
		switch (c.header[4])
		{
			case 32:
				c.send(33, {big_endian(date())});
				break;
			case 1: {
				c.dest = to_destination(data.first(391));
				auto const now = read<std::uint64_t>(data.last(72).first(8));
				TEST_CHECK(now <= date() && now + 1000 >= date());
				if (refuse)
				{
					c.send(20, {id, {"\x04", 1}});
					break;
				}
				c.send(20, {id, {"\x01", 1}});
				c.send(37, {id, {"\x01", 1}, bytes(36, 'g'), big_endian(date() + 600000)});
				break;
			}
			case 41: {
				TEST_CHECK(data.subspan(3).first(391) == data_view(*c.dest));
				auto const published = read<std::uint32_t>(data.subspan(394).first(4));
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
					c.send(33, {big_endian(date() + 120000)});
					c.send(37, {id, {"\x01", 1}, bytes(36, 'h'), big_endian(date() + 720000)});
				}
				++sessions;
				if (c.socket.remote_endpoint().address() == addr("50.0.0.3"))
					tracker.assign(c.dest->begin(), c.dest->end());
				if (c.socket.remote_endpoint().address() == addr("50.0.0.2"))
					seed = lt::hasher256(*c.dest).final();
				break;
			}
			case 38: {
				auto const request = data.subspan(2).first(4);
				auto const name = data.subspan(12);
				if (name == str("pending.i2p") && ++pending == 3)
					c.send(30, {{"\0", 1}});

				if (name == str("tracker.i2p"))
				{
					c.send(39, {id, request, {"\0", 1}, tracker});
					break;
				}
				for (auto const& peer : clients)
					if (peer.dest
						&& data.subspan(11) == data_view(lt::hasher256(*peer.dest).final()))
						c.send(39, {id, request, {"\0", 1}, *peer.dest});
				break;
			}
			case 36: {
				auto const expires = read<std::uint64_t>(data.last(8));
				auto const expected = date() + (skew ? 120000u : 0u) + 60000;
				// A burst can spend over a second queued on the simulated TCP link.
				TEST_CHECK(expires <= expected && expires + 3000 >= expected);
				++messages;
				if (loss && messages % 13 == 0)
					break;
				if (remote && data.subspan(2).first(391) == data_view(remote_keys.dest()))
				{
					// skip the addressing and the gzip header, and the trailer
					auto const wire = data.subspan(412).first(data.size() - 432);
					auto const p = packet::parse(wire, remote_keys.dest(), *c.dest);
					TEST_CHECK(p);
					if (p)
						remote(c, *p);
					break;
				}
				auto const msg = concat(
					{id, big_endian(std::uint32_t(1)), data.subspan(393).first(data.size() - 405)});
				for (auto& peer : clients)
				{
					if (!peer.dest || data.subspan(2).first(391) != data_view(*peer.dest))
						continue;
					if (loss && messages % 17 == 0 && peer.held.empty())
					{
						peer.held = msg;
						continue;
					}
					peer.send(31, {msg});
					if (loss && messages % 19 == 0)
						peer.send(31, {msg});
					if (!peer.held.empty())
					{
						peer.send(31, {peer.held});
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

	// send a packet from the remote peer
	void send_packet(client& c, packet const& p)
	{
		auto const msg = gzip_message(p.encode(remote_keys, *c.dest));
		c.send(31,
			{big_endian(std::uint16_t(1)),
				big_endian(std::uint32_t(1)),
				big_endian(std::uint32_t(msg.size())),
				msg});
	}

	void disconnect()
	{
		for (auto& c : clients)
			if (c.socket.is_open())
				c.socket.close();
	}

	asio::io_context& ios;
	asio::ip::tcp::acceptor acceptor;
	std::deque<client> clients;
	// A peer implemented by a test, to send what our streams don't. It's called
	// with every packet to the destination of remote_keys.
	lt::aux::i2cp::identity const remote_keys = test_identity(1);
	std::function<void(client&, packet const&)> remote;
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
	bytes tracker;
};

std::shared_ptr<lt::session> make_session(
	asio::io_context& ios, std::string const& ip, test_disk const& disk)
{
	using lt::settings_pack;
	lt::session_params params;
	auto& pack = params.settings;
	pack = settings();
	pack.set_str(settings_pack::i2p_hostname, "60.0.0.1");
	pack.set_int(settings_pack::i2p_port, 7654);
	pack.set_int(settings_pack::i2p_protocol, settings_pack::i2p_i2cp);
	pack.set_str(settings_pack::listen_interfaces, ip + ":6881");
	params.disk_io_constructor = disk;
	return std::make_shared<lt::session>(params, ios);
}

lt::add_torrent_params i2p_torrent()
{
	auto ret = ::create_test_torrent(32768, 10, lt::create_flags_t{});
	ret.save_path = ".";
	ret.flags |= lt::torrent_flags::i2p_torrent;
	ret.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
	return ret;
}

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
	auto downloader = make_session(a, "50.0.0.1", test_disk());
	auto seed = make_session(b, "50.0.0.2", test_disk().set_files(existing_files_mode::full_valid));
	auto const atp = i2p_torrent();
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
		if (restart)
			server.disconnect();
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

// Calls interrupt() in the middle of a transfer and resume() three seconds
// later. The peers have to find each other again.
template <typename Interrupt, typename Resume>
void interrupted_transfer(Interrupt const& interrupt, Resume const& resume)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1")), b(sim, addr("50.0.0.2"));
	router server(r, false);
	auto downloader = make_session(a, "50.0.0.1", test_disk());
	auto seed = make_session(b, "50.0.0.2", test_disk().set_files(existing_files_mode::full_valid));
	downloader->async_add_torrent(i2p_torrent());
	seed->async_add_torrent(i2p_torrent());
	print_alerts(*seed, [](lt::session&, lt::alert const*) {}, 1);

	int pieces = 0;
	asio::high_resolution_timer timer(a);
	print_alerts(
		*downloader,
		[&](lt::session&, lt::alert const* event) {
			if (!lt::alert_cast<lt::piece_finished_alert>(event) || ++pieces != 3)
				return;
			TEST_CHECK(!is_seed(*downloader));
			interrupt(server, *downloader);
			timer.expires_after(lt::seconds(3));
			timer.async_wait([&](error_code const&) {
				TEST_CHECK(!is_seed(*downloader));
				resume(*downloader);
			});
		},
		0);
	auto const connect = [&](error_code) {
		downloader->get_torrents().front().connect_peer(server.seed);
	};
	sim::timer first(sim, lt::seconds(10), connect);
	sim::timer second(sim, lt::seconds(60), connect);
	lt::session_proxy zombies[2];
	sim::timer stop(sim, lt::seconds(200), [&](error_code) {
		TEST_CHECK(is_seed(*downloader));
		zombies[0] = downloader->abort();
		zombies[1] = seed->abort();
		downloader.reset();
		seed.reset();
		server.acceptor.close();
	});
	sim.run();
	TEST_CHECK(pieces >= 10);
}

void set_protocol(lt::session& ses, int const protocol)
{
	lt::settings_pack change;
	change.set_int(lt::settings_pack::i2p_protocol, protocol);
	ses.apply_settings(change);
}
}
TORRENT_TEST(i2cp_transfer) { transfer(false, false); }
TORRENT_TEST(i2cp_loss) { transfer(true, false); }
TORRENT_TEST(i2cp_restart) { transfer(false, true); }
TORRENT_TEST(i2cp_restart_active)
{
	interrupted_transfer(
		[](router& server, lt::session&) { server.disconnect(); }, [](lt::session&) {});
}
TORRENT_TEST(i2cp_switch_active)
{
	interrupted_transfer(
		[](router&, lt::session& ses) { set_protocol(ses, lt::settings_pack::i2p_sam); },
		[](lt::session& ses) { set_protocol(ses, lt::settings_pack::i2p_i2cp); });
}

TORRENT_TEST(i2cp_abort_open)
{
	for (int const ms : {0, 50, 100, 150, 200, 400, 1000})
	{
		sim::default_config cfg;
		sim::simulation sim(cfg);
		asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
		router server(r, false);
		auto session = make_session(a, "50.0.0.1", test_disk());
		lt::session_proxy zombie;
		sim::timer stop(sim, lt::milliseconds(ms), [&](error_code) {
			zombie = session->abort();
			session.reset();
			server.acceptor.close();
		});
		sim.run();
	}
}

// the first packet of the peer may also be the last
TORRENT_TEST(i2cp_short_response)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	auto const response = str("HTTP/1.1 429 Denied\r\n\r\n");
	server.remote = [&](client& c, packet const& p) {
		if (!(p.flags & packet::syn))
			return;
		packet reply;
		reply.flags = packet::syn | packet::close;
		reply.to = p.from;
		reply.from = 77;
		reply.payload = response;
		server.send_packet(c, reply);
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	lt::aux::i2cp_stream peer(
		session, lt::aux::i2cp::encode_destination(server.remote_keys.dest()));
	std::array<char, 100> buffer;
	int calls = 0;
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, [&](error_code e) {
			TEST_CHECK(!e);
			peer.async_read_some(asio::buffer(buffer), [&](error_code e2, std::size_t const n) {
				TEST_CHECK(!e2);
				TEST_CHECK(data_view(buffer).first(std::ptrdiff_t(n)) == response);
				peer.async_read_some(asio::buffer(buffer), [&](error_code e3, std::size_t) {
					TEST_CHECK(e3 == boost::asio::error::eof);
					++calls;
				});
			});
		});
	});
	sim::timer stop(sim, lt::seconds(10), [&](error_code) { session->close(); });
	sim.run();
	TEST_EQUAL(calls, 1);
}

// The peer closes the stream again if it didn't get the ACK
TORRENT_TEST(i2cp_repeated_close)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	client* local = nullptr;
	packet reply;
	reply.from = 77;
	int acks = 0;
	server.remote = [&](client& c, packet const& p) {
		local = &c;
		reply.to = p.from;
		if (p.flags & packet::syn)
			reply.flags = packet::syn;
		else if (p.flags & packet::close)
		{
			reply.flags = packet::close;
			reply.sequence = 1;
			reply.ack = p.sequence;
		}
		else
		{
			acks += p.ack == 1;
			return;
		}
		server.send_packet(c, reply);
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	lt::aux::i2cp_stream peer(
		session, lt::aux::i2cp::encode_destination(server.remote_keys.dest()));
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, [&](error_code e) {
			TEST_CHECK(!e);
			peer.close();
		});
	});
	auto const repeat = [&](error_code) { server.send_packet(*local, reply); };
	sim::timer second(sim, lt::seconds(10), repeat);
	sim::timer third(sim, lt::seconds(40), repeat);
	sim::timer check(sim, lt::seconds(41), [&](error_code) { TEST_EQUAL(acks, 3); });
	// the stream is gone at some point
	sim::timer last(sim, lt::seconds(100), repeat);
	sim::timer stop(sim, lt::seconds(110), [&](error_code) { session->close(); });
	sim.run();
	TEST_EQUAL(acks, 3);
}

// It takes the peer more than a minute to confirm an incoming stream
TORRENT_TEST(i2cp_slow_accept)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	packet reply;
	reply.from = 77;
	server.remote = [&](client&, packet const& p) { reply.to = p.from; };

	int accepted = 0;
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	session->incoming = [&](lt::aux::i2cp_stream) { ++accepted; };
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) { TEST_CHECK(!ec); });
	sim::timer syn(sim, lt::seconds(5), [&](error_code) {
		packet p;
		p.from = reply.from;
		p.flags = packet::syn | packet::no_ack;
		server.send_packet(server.clients.front(), p);
	});
	sim::timer ack(sim, lt::seconds(75), [&](error_code) {
		TEST_CHECK(reply.to != 0);
		TEST_EQUAL(accepted, 0);
		server.send_packet(server.clients.front(), reply);
	});
	sim::timer stop(sim, lt::seconds(80), [&](error_code) { session->close(); });
	sim.run();
	TEST_EQUAL(accepted, 1);
}

// What was written before closing the stream is still delivered, even if that
// takes longer than a minute.
TORRENT_TEST(i2cp_close_pending)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	bool online = true;
	bool closed = false;
	int late_packets = 0;
	std::map<std::uint32_t, std::ptrdiff_t> received;
	server.remote = [&](client& c, packet const& p) {
		if (closed)
			++late_packets;
		if (!online)
			return;
		packet reply;
		reply.to = p.from;
		reply.from = 77;
		if (p.flags & packet::syn)
			reply.flags = packet::syn;
		received[p.sequence] = p.payload.size();
		closed |= (p.flags & packet::close) != 0;
		reply.ack = received.rbegin()->first;
		for (std::uint32_t i = 0; i < reply.ack; ++i)
			if (!received.count(i))
				reply.nacks.push_back(i);
		server.send_packet(c, reply);
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	lt::aux::i2cp_stream peer(
		session, lt::aux::i2cp::encode_destination(server.remote_keys.dest()));
	bytes const data(50000, 'x');
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, [&](error_code e) {
			TEST_CHECK(!e);
			online = false;
			TEST_EQUAL(peer.write_some(asio::buffer(data), e), data.size());
			TEST_CHECK(!e);
			peer.close();
		});
	});
	sim::timer resume(sim, lt::seconds(65), [&](error_code) { online = true; });
	sim::timer stop(sim, lt::seconds(400), [&](error_code) { session->close(); });
	sim.run();
	TEST_CHECK(closed);
	std::ptrdiff_t size = 0;
	for (auto const& p : received)
		size += p.second;
	TEST_EQUAL(size, std::ptrdiff_t(data.size()));
	// and then it's gone, it doesn't send a keepalive every minute
	TEST_CHECK(late_packets <= 1);
}

// It takes the peer almost five minutes to receive the last packet. It still
// gets a minute to close its end, and to do so again if the ACK is lost.
TORRENT_TEST(i2cp_linger)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	client* local = nullptr;
	packet reply;
	reply.from = 77;
	bool busy = true;
	int acks = 0;
	server.remote = [&](client& c, packet const& p) {
		local = &c;
		reply.to = p.from;
		reply.flags = (p.flags & packet::syn) ? packet::syn : packet::delay_included;
		reply.delay = 61000;
		if (busy)
			server.send_packet(c, reply);
		else
			acks += p.ack == 1;
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	lt::aux::i2cp_stream peer(
		session, lt::aux::i2cp::encode_destination(server.remote_keys.dest()));
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, [&](error_code e) {
			TEST_CHECK(!e);
			peer.close();
		});
	});
	auto const close = [&](error_code) {
		busy = false;
		reply.flags = packet::close;
		reply.sequence = 1;
		reply.ack = 1;
		server.send_packet(*local, reply);
	};
	sim::timer first(sim, lt::seconds(295), close);
	sim::timer second(sim, lt::seconds(350), close);
	sim::timer check(sim, lt::seconds(351), [&](error_code) { TEST_EQUAL(acks, 2); });
	// the stream is gone at some point
	sim::timer last(sim, lt::seconds(370), close);
	sim::timer stop(sim, lt::seconds(380), [&](error_code) { session->close(); });
	sim.run();
	TEST_EQUAL(acks, 2);
}

// When the network goes away, closed streams don't keep an unlimited amount of
// data for later, not even if the user still has the stream object. Streams that
// failed don't count.
TORRENT_TEST(i2cp_close_many)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	client* local = nullptr;
	std::vector<std::uint32_t> ids;
	auto const send = [&](std::uint32_t const to, int const flags) {
		packet p;
		p.to = to;
		p.from = 77;
		p.flags = flags;
		p.sequence = flags == packet::close;
		server.send_packet(*local, p);
	};
	server.remote = [&](client& c, packet const& p) {
		local = &c;
		if (!(p.flags & packet::syn))
			return;
		ids.push_back(p.from);
		send(p.from, packet::syn);
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	std::vector<std::unique_ptr<lt::aux::i2cp_stream>> peers;
	bytes const data(128 * 1024, 'x');
	std::array<char, 1> buffer;
	std::size_t const limit = 16 * 1024 * 1024;
	asio::high_resolution_timer soon(a);
	auto const close = [&](std::size_t const first, std::size_t const last) {
		for (auto i = first; i < last; ++i)
			peers[i]->close();
	};
	auto const memory = [&](std::size_t const first, std::size_t const last) {
		std::size_t ret = 0;
		for (auto i = first; i < last; ++i)
			ret += peers[i]->send_buffer_size();
		return ret;
	};
	std::function<void()> const connect = [&] {
		peers.push_back(std::make_unique<lt::aux::i2cp_stream>(
			session, lt::aux::i2cp::encode_destination(server.remote_keys.dest())));
		peers.back()->async_connect({}, [&](error_code e) {
			TEST_CHECK(!e);
			TEST_EQUAL(peers.back()->write_some(asio::buffer(data), e), data.size());
			// a few seconds before the next hundred
			if (peers.size() == 200)
				close(0, 100);
			if (peers.size() < 300)
				return connect();
			close(100, 200);
			// all of the excess is freed at once
			soon.expires_after(lt::milliseconds(100));
			soon.async_wait([&](error_code) { TEST_CHECK(memory(0, 200) <= limit); });
			// closes the others
			peers.back()->async_read_some(
				asio::buffer(buffer), [&](error_code, std::size_t) { close(200, 300); });
		});
	};
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		connect();
	});
	sim::timer fail(sim, lt::seconds(90), [&](error_code) {
		TEST_EQUAL(peers.size(), 300);
		TEST_CHECK(memory(0, 200) > limit - 2 * data.size());
		TEST_CHECK(memory(0, 200) <= limit);
		// the ones that closed first are dropped first
		TEST_CHECK(memory(100, 200) >= 100 * data.size());
		for (std::size_t i = 0; i < 200; ++i)
			send(ids[i], packet::reset);
		send(ids.back(), packet::close);
	});
	sim::timer check(sim, lt::seconds(91), [&](error_code) {
		TEST_EQUAL(memory(0, 200), 0);
		TEST_CHECK(memory(200, 300) >= 100 * data.size());
		session->close();
	});
	sim.run();
}

TORRENT_TEST(i2cp_stream_errors)
{
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
	router server(r, false);
	server.remote = [&](client& c, packet const& p) {
		packet reply;
		reply.to = p.from;
		reply.from = 77;
		reply.flags = (p.flags & packet::syn) ? packet::syn : packet::reset;
		server.send_packet(c, reply);
	};

	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	lt::aux::i2cp_stream peer(
		session, lt::aux::i2cp::encode_destination(server.remote_keys.dest()));
	std::array<char, 1> buffer;
	int calls = 0;
	auto const expect = [&](error_code const& expected) {
		return [&calls, expected](error_code const& ec, std::size_t = 0) {
			TEST_EQUAL(ec, expected);
			++calls;
		};
	};
	session->open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		peer.async_connect({}, expect({}));
		// none of these affect the one in progress
		peer.async_connect({}, expect(boost::asio::error::operation_not_supported));
		peer.async_read_some(asio::buffer(buffer), expect(boost::asio::error::not_connected));
		peer.async_write_some(asio::buffer(buffer), expect(boost::asio::error::not_connected));
	});
	sim::timer reset(sim, lt::seconds(5), [&](error_code) {
		TEST_EQUAL(calls, 4);
		// the ACK of the SYN made the peer reset the stream
		peer.async_read_some(asio::buffer(buffer), expect(boost::asio::error::connection_reset));
		peer.async_write_some(asio::buffer(buffer), expect(boost::asio::error::connection_reset));
		error_code ec;
		peer.read_some(asio::buffer(buffer), ec);
		TEST_CHECK(ec == boost::asio::error::connection_reset);
		peer.write_some(asio::buffer(buffer), ec);
		TEST_CHECK(ec == boost::asio::error::connection_reset);
	});
	sim::timer stop(sim, lt::seconds(10), [&](error_code) { session->close(); });
	sim.run();
	TEST_EQUAL(calls, 6);
}

// lookups wait for the session, building tunnels may take a while
TORRENT_TEST(i2cp_early_lookup)
{
	for (bool const refuse : {false, true})
	{
		sim::default_config cfg;
		sim::simulation sim(cfg);
		asio::io_context r(sim, addr("60.0.0.1")), a(sim, addr("50.0.0.1"));
		router server(r, false);
		server.refuse = refuse;
		auto const dest = test_identity(1).dest();
		server.tracker.assign(dest.begin(), dest.end());
		auto session = std::make_shared<lt::aux::i2cp_session>(a);
		int calls = 0;
		session->open("60.0.0.1", 7654, {}, [&](error_code ec) { TEST_EQUAL(bool(ec), refuse); });
		session->lookup("tracker.i2p", [&](error_code ec, char const* result) {
			TEST_EQUAL(bool(ec), refuse);
			TEST_EQUAL(result != nullptr, !refuse);
			++calls;
		});
		sim::timer stop(sim, lt::seconds(10), [&](error_code) { session->close(); });
		sim.run();
		TEST_EQUAL(calls, 1);
	}
}
TORRENT_TEST(i2cp_cancel)
{
	lt::settings_pack settings;
	TEST_EQUAL(settings.get_int(lt::settings_pack::i2p_protocol), int(lt::settings_pack::i2p_sam));
	sim::default_config cfg;
	sim::simulation sim(cfg);
	asio::io_context a(sim, addr("50.0.0.1"));
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	int calls = 0;
	{
		lt::aux::i2cp_stream socket(session, session->endpoint());
		socket.async_connect({}, [&](error_code ec) {
			TEST_CHECK(ec == boost::asio::error::not_connected);
			++calls;
		});
		auto moved = std::move(socket);
		moved.cancel();
		moved.close();
		TEST_EQUAL(calls, 0);
	}
	sim.run();
	TEST_EQUAL(calls, 1);
}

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
	server.tracker = bytes(387, 0); // Legacy DSA destination.
	auto session = std::make_shared<lt::aux::i2cp_session>(a);
	auto ecdsa = lt::aux::i2cp::identity{}.dest();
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
	lt::aux::i2cp_transport bridge(a);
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
	bridge.open("60.0.0.1", 7654, {}, [&](error_code ec) {
		TEST_CHECK(!ec);
		auto const dest = lt::aux::i2cp::encode_destination(bytes(387, 0));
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
	sim::timer stop(sim, lt::seconds(10), [&](error_code) { bridge.close(); });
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
#else
TORRENT_TEST(dummy) {}
#endif
