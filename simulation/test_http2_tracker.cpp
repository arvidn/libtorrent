// Copyright (c) 2026, libtorrent contributors
// Distributed under the BSD license. See LICENSE.

#include "libtorrent/aux_/http2_tls.hpp"
#include "test.hpp"

#if defined TORRENT_USE_HTTP2 && TORRENT_USE_HTTP2 && TORRENT_HAS_HTTP2_TLS

#include "http2_tracker_server.hpp"
#include "settings.hpp"
#include "socks_server.hpp"
#include "utils.hpp"
#include "simulator/utils.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/session.hpp"

#include <vector>

namespace {
using namespace lt;
using http2_test::tracker_server;

settings_pack tracker_settings()
{
	auto pack = settings();
	pack.set_str(settings_pack::listen_interfaces, "10.0.0.1:6881");
	pack.set_bool(settings_pack::validate_https_trackers, false);
	pack.set_int(settings_pack::stop_tracker_timeout, 1);
	pack.set_int(settings_pack::alert_mask, alert_category::tracker | alert_category::error);
	return pack;
}

struct fixture
{
	explicit fixture(settings_pack pack = tracker_settings(),
		tracker_server::protocol const protocol = tracker_server::protocol::http2)
		: server(tracker, 8080, protocol)
		, ses(std::make_shared<session>(pack, client))
	{
		print_alerts(*ses, [this](session&, alert const* a) {
			if (auto const* reply = alert_cast<tracker_reply_alert>(a))
				replies.push_back(reply->handle.info_hashes().v1);
			if (auto const* scrape = alert_cast<scrape_reply_alert>(a))
			{
				++scrapes;
				complete = scrape->complete;
				incomplete = scrape->incomplete;
			}
			if (auto const* error = alert_cast<tracker_error_alert>(a))
				errors.push_back(error->error);
		});
	}

	sha1_hash add_tracker(std::string url = "https://50.0.0.2:8080/announce", char marker = 1)
	{
		add_torrent_params p;
		sha1_hash hash;
		hash[0] = marker;
		p.info_hashes = info_hash_t(hash);
		p.save_path = ".";
		p.flags &= ~(torrent_flags::auto_managed | torrent_flags::paused);
		p.trackers.push_back(std::move(url));
		ses->async_add_torrent(std::move(p));
		return hash;
	}

	template <typename Check>
	void run(Check check)
	{
		session_proxy zombie;
		sim::timer stop(sim, seconds(5), [&](error_code const&) {
			check();
			zombie = ses->abort();
			ses.reset();
		});
		sim.run();
	}

	struct network_config : sim::default_config
	{
		sim::chrono::high_resolution_clock::duration hostname_lookup(address const& requestor,
			std::string hostname, std::vector<address>& result, error_code& ec) override
		{
			if (hostname == "tracker.test" && requestor == make_address_v4("50.50.50.50"))
			{
				result.push_back(make_address_v4("50.0.0.2"));
				return milliseconds(20);
			}
			return default_config::hostname_lookup(requestor, hostname, result, ec);
		}
	} network;
	sim::simulation sim{network};
	io_context client{sim, make_address_v4("10.0.0.1")};
	io_context tracker{sim, make_address_v4("50.0.0.2")};
	tracker_server server;
	std::shared_ptr<session> ses;
	std::vector<sha1_hash> replies;
	int scrapes = 0;
	int complete = -1;
	int incomplete = -1;
	std::vector<error_code> errors;
};

} // anonymous namespace

TORRENT_TEST(http2_tracker_multiplexes_announces)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::max_concurrent_http_announces, 1);
	fixture f(pack);
	auto const first = f.add_tracker("https://50.0.0.2:8080/announce-first");
	sha1_hash second;
	sha1_hash third;
	std::shared_ptr<tracker_server::connection> connection;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		TEST_EQUAL(headers.at(":method"), "GET");
		auto const& path = headers.at(":path");
		if (path.starts_with("/announce-first?"))
		{
			TEST_EQUAL(id, 1);
			TEST_CHECK(!connection);
			connection = peer.shared_from_this();
			peer.set_stream_limit(0);
			return;
		}
		TEST_CHECK(connection.get() == &peer);
		if (path.starts_with("/announce-second?"))
		{
			TEST_EQUAL(id, 3);
			return;
		}
		TEST_CHECK(path.starts_with("/announce-third?"));
		TEST_EQUAL(id, 5);
		peer.respond(id);
	};

	sim::timer add_second(f.sim, seconds(1), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 1);
		TEST_CHECK(f.replies.empty());
		second = f.add_tracker("https://50.0.0.2:8080/announce-second", 2);
	});
	sim::timer reopen(f.sim, milliseconds(1250), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 1);
		if (connection)
		{
			connection->set_stream_limit(2);
			connection->flush();
		}
	});
	sim::timer add_third(f.sim, milliseconds(1750), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 2);
		third = f.add_tracker("https://50.0.0.2:8080/announce-third", 3);
	});
	// The third request must wait for a free slot on the same connection.
	sim::timer finish_second(f.sim, seconds(2), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 2);
		TEST_CHECK(f.replies.empty());
		if (connection)
		{
			connection->respond(3);
			connection->flush();
		}
	});
	sim::timer pause_second(f.sim, seconds(3), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 3);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK((f.replies == std::vector<sha1_hash>{second, third}));
		f.ses->find_torrent(second).pause();
	});
	sim::timer finish_first(f.sim, seconds(4), [&](error_code const&) {
		// A steady-state stopped announce can use the free stream.
		TEST_EQUAL(f.server.stopped_stream, 7);
		if (connection)
		{
			connection->respond(1);
			connection->flush();
		}
	});
	f.run([&] {
		TEST_EQUAL(f.server.requests, 3);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK(!f.replies.empty() && f.replies.back() == first);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_session_pause_preserves_stopped_stream)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::stop_tracker_timeout, 5);
	fixture f(pack);
	f.server.hold_stopped = true;
	std::shared_ptr<tracker_server::connection> connection;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		if (id == 1)
			connection = peer.shared_from_this(); // Keep the root announce in flight.
		else
			peer.respond(id);
	};
	f.add_tracker();
	sha1_hash sibling;
	sim::timer add_sibling(f.sim, milliseconds(500), [&](error_code const&) {
		sibling = f.add_tracker("https://50.0.0.2:8080/announce", 2);
	});
	sim::timer stop_sibling(f.sim, seconds(1), [&](error_code const&) {
		TEST_CHECK(f.replies == std::vector<sha1_hash>{sibling});
		f.ses->find_torrent(sibling).pause();
	});
	sim::timer pause(f.sim, seconds(2), [&](error_code const&) {
		TEST_EQUAL(f.server.stopped_stream, 5);
		f.ses->pause();
	});
	sim::timer finish_stop(f.sim, seconds(3), [&](error_code const&) {
		TEST_CHECK(f.errors == std::vector<error_code>{errors::announce_skipped});
		if (connection)
		{
			connection->respond(5);
			connection->flush();
		}
	});
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK((f.replies == std::vector<sha1_hash>{sibling, sibling}));
		TEST_CHECK(f.errors == std::vector<error_code>{errors::announce_skipped});
	});
}

TORRENT_TEST(http2_tracker_scrape)
{
	fixture f;
	auto const hash = f.add_tracker();
	std::shared_ptr<tracker_server::connection> connection;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		TEST_CHECK(id > 0);
		auto const& path = headers.at(":path");
		if (path.starts_with("/announce?"))
		{
			connection = peer.shared_from_this();
			return;
		}
		TEST_CHECK(connection.get() == &peer);
		TEST_CHECK(path.starts_with("/scrape?"));
		peer.respond(id,
			"d5:filesd20:" + std::string(hash.data(), hash.size())
				+ "d8:completei17e10:incompletei23eeee");
	};

	sim::timer scrape(f.sim, seconds(1), [&](error_code const&) {
		f.ses->find_torrent(hash).scrape_tracker();
	});
	sim::timer finish_announce(f.sim, seconds(2), [&](error_code const&) {
		TEST_EQUAL(f.scrapes, 1);
		TEST_CHECK(f.replies.empty());
		if (connection)
		{
			connection->respond(1);
			connection->flush();
		}
	});
	f.run([&] {
		TEST_EQUAL(f.server.requests, 2);
		TEST_CHECK(f.replies == std::vector<sha1_hash>{hash});
		TEST_EQUAL(f.scrapes, 1);
		TEST_EQUAL(f.complete, 17);
		TEST_EQUAL(f.incomplete, 23);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_idle_timeout)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::http2_tracker_idle_timeout, 1);
	fixture f(pack);
	std::vector<sha1_hash> expected{f.add_tracker()};
	std::vector<std::int32_t> streams;
	std::weak_ptr<tracker_server::connection> first_socket;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		if (streams.empty())
			first_socket = peer.weak_from_this();
		streams.push_back(id);
		peer.respond(id);
	};

	sim::timer reuse(f.sim, milliseconds(500), [&](error_code const&) {
		TEST_CHECK(f.replies == expected);
		expected.push_back(f.add_tracker("https://50.0.0.2:8080/announce", 2));
	});
	sim::timer refresh(f.sim, milliseconds(1250), [&](error_code const&) {
		TEST_CHECK(f.replies == expected);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK(!first_socket.expired());
		expected.push_back(f.add_tracker("https://50.0.0.2:8080/announce", 3));
	});
	sim::timer reconnect(f.sim, seconds(3), [&](error_code const&) {
		TEST_CHECK(f.replies == expected);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK(first_socket.expired());
		expected.push_back(f.add_tracker("https://50.0.0.2:8080/announce", 4));
	});
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 2);
		TEST_CHECK((streams == std::vector<std::int32_t>{1, 3, 5, 1}));
		TEST_CHECK(f.replies == expected);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_idle_socket_yields_to_waiting_tracker)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::http2_tracker_idle_timeout, 60);
	pack.set_int(settings_pack::max_concurrent_http_announces, 1);
	fixture f(pack);
	tracker_server other(f.tracker, 8081);
	auto const first = f.add_tracker();
	sha1_hash second;
	std::weak_ptr<tracker_server::connection> first_socket;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		first_socket = peer.weak_from_this();
		peer.respond(id);
	};
	sim::timer add_other(f.sim, seconds(1), [&](error_code const&) {
		TEST_CHECK(f.replies == std::vector<sha1_hash>{first});
		TEST_CHECK(!first_socket.expired());
		second = f.add_tracker("https://50.0.0.2:8081/announce", 2);
	});
	f.run([&] {
		TEST_CHECK(first_socket.expired());
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(other.accepted, 1);
		TEST_EQUAL(other.requests, 1);
		TEST_CHECK((f.replies == std::vector<sha1_hash>{first, second}));
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_alpn_http1_fallback)
{
	fixture f(tracker_settings(), tracker_server::protocol::http1);
	f.add_tracker();
	f.server.on_request = [](auto& peer, std::int32_t const id, auto const& headers) {
		TEST_EQUAL(id, 0);
		TEST_CHECK(headers.at(":path").starts_with("/announce?"));
		peer.respond(id);
	};
	f.run([&] {
		TEST_EQUAL(f.server.requests, 1);
		TEST_EQUAL(f.server.http1_selected, 1);
		TEST_EQUAL(f.replies.size(), 1);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_proxy_resolves_hostname)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::http2_tracker_idle_timeout, 10);
	fixture f(pack);
	io_context proxy(f.sim, make_address_v4("50.50.50.50"));
	sim::socks_server socks(proxy, 5555, 5);
	set_proxy(*f.ses, settings_pack::socks5);
	auto const first = f.add_tracker("https://tracker.test:8080/announce");
	sim::timer reuse(f.sim, seconds(2), [&](error_code const&) {
		TEST_CHECK(f.replies == std::vector<sha1_hash>{first});
		f.add_tracker("https://tracker.test:8080/announce", 2);
	});
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(f.replies.size(), 2);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_invalid_reply)
{
	fixture f;
	f.add_tracker();
	f.server.on_request = [](auto& peer, std::int32_t const id, auto const&) {
		TEST_EQUAL(id, 1);
		peer.respond(id, "le"); // A list is valid bencode but an invalid tracker reply.
	};
	f.run([&] {
		TEST_EQUAL(f.server.requests, 1);
		TEST_CHECK(f.replies.empty());
		TEST_EQUAL(f.errors.size(), 1);
		if (!f.errors.empty())
			TEST_EQUAL(f.errors[0], error_code(errors::invalid_tracker_response));
	});
}

TORRENT_TEST(http2_tracker_stream_timeout_preserves_sibling)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::tracker_completion_timeout, 2);
	fixture f(pack);
	f.add_tracker("https://50.0.0.2:8080/announce-stalled");
	sha1_hash sibling;
	std::shared_ptr<tracker_server::connection> connection;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		if (headers.at(":path").starts_with("/announce-stalled?"))
		{
			TEST_EQUAL(id, 1);
			connection = peer.shared_from_this();
			return;
		}
		TEST_CHECK(headers.at(":path").starts_with("/announce-sibling?"));
		TEST_EQUAL(id, 3);
		TEST_CHECK(connection.get() == &peer);
	};
	sim::timer add_sibling(f.sim, seconds(1), [&](error_code const&) {
		sibling = f.add_tracker("https://50.0.0.2:8080/announce-sibling", 2);
	});
	// Release the sibling after the first stream's deadline and before its own.
	sim::timer reply(f.sim, milliseconds(2500), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(f.errors.size(), 1);
		TEST_CHECK(f.replies.empty());
		if (connection && f.server.requests == 2 && f.server.accepted == 1)
		{
			connection->respond(3);
			connection->flush();
		}
	});
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK(f.replies == std::vector<sha1_hash>{sibling});
		TEST_EQUAL(f.errors.size(), 1);
		if (!f.errors.empty())
			TEST_EQUAL(f.errors[0], error_code(errors::timed_out));
	});
}

TORRENT_TEST(http2_tracker_timeout_starts_when_stream_opens)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::tracker_completion_timeout, 2);
	fixture f(pack);
	f.server.max_streams = 1;
	std::unique_ptr<sim::timer> reply;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		reply = std::make_unique<sim::timer>(f.sim, milliseconds(1150),
			[connection = peer.shared_from_this(), id](error_code const&) {
				connection->respond(id);
				connection->flush();
			});
	};
	for (char i = 1; i <= 3; ++i)
		f.add_tracker("https://50.0.0.2:8080/announce", i);
	f.run([&] {
		TEST_EQUAL(f.server.requests, 3);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(f.replies.size(), 3);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_goaway_requeues_unsent)
{
	fixture f;
	f.server.max_streams = 1;
	std::shared_ptr<tracker_server::connection> retiring;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		if (f.server.requests == 1)
			retiring = peer.shared_from_this();
		else
		{
			TEST_CHECK(retiring.get() != &peer);
			peer.respond(id);
		}
	};
	for (char i = 1; i <= 3; ++i)
		f.add_tracker("https://50.0.0.2:8080/announce", i);
	sim::timer drain(f.sim, seconds(1), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 1);
		if (retiring)
		{
			retiring->goaway(1);
			retiring->respond(1);
			retiring->flush();
		}
	});
	f.run([&] {
		// the queued requests move to a new connection
		TEST_EQUAL(f.server.requests, 3);
		TEST_EQUAL(f.server.accepted, 2);
		TEST_EQUAL(f.replies.size(), 3);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_zero_stream_limit_times_out)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::tracker_completion_timeout, 1);
	fixture f(pack);
	f.server.max_streams = 0;
	f.add_tracker();
	f.run([&] {
		TEST_EQUAL(f.server.requests, 0);
		TEST_CHECK(f.replies.empty());
		TEST_CHECK(f.errors == std::vector<error_code>{errors::timed_out});
	});
}

TORRENT_TEST(http2_tracker_goaway_falls_back_to_http1)
{
	fixture f;
	f.server.on_request = [](auto& peer, std::int32_t const id, auto const&) {
		// refuse everything over HTTP/2
		if (id != 0) peer.goaway(0);
		else peer.respond(id);
	};
	f.add_tracker();
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 2);
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(f.replies.size(), 1);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_refused_stream_retried_on_same_connection)
{
	fixture f;
	std::vector<std::int32_t> streams;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		streams.push_back(id);
		if (streams.size() == 1) peer.refuse(id);
		else peer.respond(id);
	};
	f.add_tracker();
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK((streams == std::vector<std::int32_t>{1, 3}));
		TEST_EQUAL(f.replies.size(), 1);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_unsupported_content_encoding)
{
	fixture f;
	f.server.content_encoding = "br";
	f.add_tracker();
	f.run([&] {
		TEST_EQUAL(f.server.requests, 1);
		TEST_CHECK(f.replies.empty());
		TEST_CHECK(f.errors == std::vector<error_code>{errors::http_parse_error});
	});
}

TORRENT_TEST(http2_tracker_idle_timeout_change_applies_to_idle_connection)
{
	fixture f; // the default idle timeout is longer than the test
	std::weak_ptr<tracker_server::connection> socket;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		socket = peer.weak_from_this();
		peer.respond(id);
	};
	f.add_tracker();
	sim::timer shorten(f.sim, seconds(1), [&](error_code const&) {
		TEST_EQUAL(f.replies.size(), 1);
		TEST_CHECK(!socket.expired());
		settings_pack pack;
		pack.set_int(settings_pack::http2_tracker_idle_timeout, 2);
		f.ses->apply_settings(pack);
	});
	sim::timer check(f.sim, seconds(4), [&](error_code const&) {
		// idle since about 0.1s, so closed at about 2.1s
		TEST_CHECK(socket.expired());
		TEST_EQUAL(f.server.goaways_received, 1);
	});
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_redirect_strips_cross_origin_auth)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::max_concurrent_http_announces, 1);
	fixture f(pack);
	tracker_server target(f.tracker, 8081);
	tracker_server sibling_target(f.tracker, 8082);
	auto const redirected = f.add_tracker("https://alice:secret@50.0.0.2:8080/announce");
	sha1_hash sibling;
	std::shared_ptr<tracker_server::connection> origin;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		auto const& path = headers.at(":path");
		if (path.starts_with("/announce?"))
		{
			TEST_EQUAL(id, 1);
			auto const auth = headers.find("authorization");
			TEST_CHECK(auth != headers.end());
			if (auth != headers.end())
				TEST_EQUAL(auth->second, "Basic YWxpY2U6c2VjcmV0");
			origin = peer.shared_from_this();
			return;
		}
		TEST_CHECK(path.starts_with("/announce-sibling?"));
		TEST_EQUAL(id, 3);
		TEST_CHECK(origin.get() == &peer);
		TEST_CHECK(!headers.count("authorization"));
		if (origin && origin.get() == &peer)
			peer.respond(1, {}, 302, "https://50.0.0.2:8081/announce-final");
	};
	target.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		TEST_EQUAL(id, 0); // redirects are followed over HTTP/1.1
		TEST_CHECK(f.replies.empty());
		TEST_EQUAL(headers.at(":path"), "/announce-final");
		TEST_CHECK(!headers.count("authorization"));
		peer.respond(id);
	};
	sibling_target.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		TEST_CHECK(f.replies == std::vector<sha1_hash>{redirected});
		peer.respond(id);
	};
	sim::timer add_sibling(f.sim, seconds(1), [&](error_code const&) {
		sibling = f.add_tracker("https://50.0.0.2:8080/announce-sibling", 2);
	});
	sim::timer finish_sibling(f.sim, seconds(2), [&](error_code const&) {
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(f.server.accepted, 1);
		// the redirect waits for the connection slot the sibling's stream holds
		TEST_EQUAL(target.accepted, 0);
		TEST_CHECK(f.replies.empty());
		if (origin && f.server.requests == 2 && f.server.accepted == 1)
		{
			origin->respond(3, {}, 302, "https://50.0.0.2:8082/announce-other");
			origin->flush();
		}
	});
	f.run([&] {
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(target.requests, 1);
		TEST_EQUAL(sibling_target.requests, 1);
		TEST_CHECK((f.replies == std::vector<sha1_hash>{redirected, sibling}));
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_redirects_wait_for_connection_slot)
{
	auto pack = tracker_settings();
	pack.set_int(settings_pack::max_concurrent_http_announces, 1);
	fixture f(pack);
	tracker_server target(f.tracker, 8081);
	f.server.on_request = [](auto& peer, std::int32_t const id, auto const&) {
		peer.respond(id, {}, 302, "https://50.0.0.2:8081/announce");
	};
	int open = 0;
	int max_open = 0;
	std::vector<std::unique_ptr<sim::timer>> replies;
	target.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		TEST_EQUAL(id, 0);
		max_open = std::max(max_open, ++open);
		replies.push_back(std::make_unique<sim::timer>(f.sim, milliseconds(500),
			[&, connection = peer.shared_from_this(), id](error_code const&) {
				--open;
				connection->respond(id);
			}));
	};
	f.add_tracker("https://50.0.0.2:8080/announce", 1);
	f.add_tracker("https://50.0.0.2:8080/announce", 2);
	f.run([&] {
		// both streams share one connection, then each redirect waits for the slot
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(f.server.requests, 2);
		TEST_EQUAL(target.requests, 2);
		TEST_EQUAL(max_open, 1);
		TEST_EQUAL(f.replies.size(), 2);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_same_origin_redirect_uses_connection)
{
	fixture f;
	std::vector<std::int32_t> streams;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const& headers) {
		streams.push_back(id);
		// the credentials from the original URL are kept for the same origin
		auto const auth = headers.find("authorization");
		TEST_CHECK(auth != headers.end() && auth->second == "Basic YWxpY2U6c2VjcmV0");
		if (headers.at(":path").starts_with("/announce?"))
			peer.respond(id, {}, 302, "/announce-moved?redirected=1");
		else
		{
			TEST_EQUAL(headers.at(":path"), "/announce-moved?redirected=1");
			peer.respond(id);
		}
	};
	f.add_tracker("https://alice:secret@50.0.0.2:8080/announce");
	f.run([&] {
		TEST_EQUAL(f.server.accepted, 1);
		TEST_CHECK((streams == std::vector<std::int32_t>{1, 3}));
		TEST_EQUAL(f.replies.size(), 1);
		TEST_CHECK(f.errors.empty());
	});
}

TORRENT_TEST(http2_tracker_same_origin_redirect_limit)
{
	fixture f;
	f.server.on_request = [&](auto& peer, std::int32_t const id, auto const&) {
		peer.respond(id, {}, 302, "/announce-loop");
	};
	f.add_tracker();
	f.run([&] {
		// the request and five redirects
		TEST_EQUAL(f.server.accepted, 1);
		TEST_EQUAL(f.server.requests, 6);
		TEST_CHECK(f.replies.empty());
		TEST_CHECK(f.errors == std::vector<error_code>{error_code(302, http_category())});
	});
}

#endif // TORRENT_USE_HTTP2
