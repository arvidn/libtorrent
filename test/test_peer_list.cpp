/*

Copyright (c) 2014-2018, 2020-2021, Arvid Norberg
Copyright (c) 2016, 2018, 2020-2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/peer_list.hpp"
#include "libtorrent/torrent_handle.hpp"
#include "libtorrent/aux_/torrent_peer_allocator.hpp"
#include "libtorrent/peer_connection_interface.hpp"
#include "libtorrent/aux_/stat.hpp"
#include "libtorrent/aux_/ip_voter.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/peer_info.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/socket_io.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/hasher.hpp"

#include "test.hpp"
#include "setup_transfer.hpp"
#include <vector>
#include <array>
#include <memory> // for shared_ptr
#include <cstdarg>
#include <functional>

using namespace lt;
using namespace lt::aux;

namespace {

struct mock_torrent;

struct mock_peer_connection
	: peer_connection_interface
	, std::enable_shared_from_this<mock_peer_connection>
{
	mock_peer_connection(mock_torrent* tor, bool out)
		: m_choked(false)
		, m_outgoing(out)
		, m_tp(nullptr)
		, m_our_id(nullptr)
		, m_disconnect_called(false)
		, m_torrent(*tor)
	{
		aux::random_bytes(m_id);
	}

	mock_peer_connection(mock_torrent* tor, bool out, tcp::endpoint const& remote)
		: mock_peer_connection(tor, out)
	{
		m_remote = remote;
		m_local = ep("127.0.0.1", 8080);
	}

#if TORRENT_USE_I2P
	mock_peer_connection(mock_torrent* tor, bool out, std::vector<char> remote)
		: mock_peer_connection(tor, out)
	{
		m_i2p_destination = std::move(remote);
	}
#endif

	virtual ~mock_peer_connection() = default;

#if !defined TORRENT_DISABLE_LOGGING
	bool should_log(peer_log_alert::direction_t) const noexcept override
	{ return true; }

	void peer_log(peer_log_alert::direction_t, peer_log_alert::event_t
		, char const* fmt, ...) const noexcept override
	{
		va_list v;
		va_start(v, fmt);
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
		std::vprintf(fmt, v);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
		va_end(v);
	}
#endif

	bool was_disconnected() const { return m_disconnect_called; }
	void set_local_ep(tcp::endpoint const& ep) { m_local = ep; }

	aux::stat m_stat;
	bool m_choked;
	bool m_outgoing;
	torrent_peer* m_tp;
	tcp::endpoint m_remote;
	tcp::endpoint m_local;
#if TORRENT_USE_I2P
	std::vector<char> m_i2p_destination;
	sha256_hash m_local_i2p_endpoint;
#endif
	peer_id m_id;
	peer_id m_our_id;
	bool m_disconnect_called;
	bool m_failed = false;
	mock_torrent& m_torrent;
	std::function<void()> m_on_disconnect;

#if TORRENT_USE_I2P
	span<char const> destination() const override { return m_i2p_destination; }
	sha256_hash destination_hash() const override
	{
		return m_i2p_destination.empty() ? sha256_hash{} : hasher256(m_i2p_destination).final();
	}
	sha256_hash const& local_i2p_endpoint() const override { return m_local_i2p_endpoint; }
#endif

	void get_peer_info(peer_info&) const override {}
	tcp::endpoint const& remote() const override { return m_remote; }
	tcp::endpoint local_endpoint() const override { return m_local; }
	void disconnect(error_code const& ec
		, operation_t op, disconnect_severity_t error = peer_connection_interface::normal) override;
	peer_id const& pid() const override { return m_id; }
	peer_id our_pid() const override { return m_our_id; }
	void set_holepunch_mode() override {}
	torrent_peer* peer_info_struct() const override { return m_tp; }
	void set_peer_info(torrent_peer* pi) override { m_tp = pi; }
	bool is_outgoing() const override { return m_outgoing; }
	void add_stat(std::int64_t downloaded, std::int64_t uploaded) override
	{ m_stat.add_stat(downloaded, uploaded); }
	bool fast_reconnect() const override { return true; }
	bool is_choked() const override { return m_choked; }
	bool failed() const override { return m_failed; }
	aux::stat const& statistics() const override { return m_stat; }
};

struct mock_torrent
{
	explicit mock_torrent(torrent_state* st) : m_p(nullptr), m_state(st) {}
	virtual ~mock_torrent() = default;

	bool connect_to_peer(torrent_peer* peerinfo)
	{
		TORRENT_ASSERT(peerinfo->connection == nullptr);
		if (peerinfo->connection) return false;
		auto c = std::make_shared<mock_peer_connection>(this, true, peerinfo->ip());
		c->set_peer_info(peerinfo);
#if TORRENT_USE_I2P
		if (peerinfo->address_type() == peer_address_type::i2p)
		{
			auto const dest = peerinfo->dest();
			c->m_i2p_destination.assign(dest.begin(), dest.end());
		}
#endif

		m_connections.push_back(c);
		m_p->set_connection(peerinfo, c.get());
		return true;
	}

	peer_list* m_p;
	torrent_state* m_state;
	std::vector<std::shared_ptr<mock_peer_connection>> m_connections;
};

void mock_peer_connection::disconnect(error_code const&, operation_t, disconnect_severity_t)
{
	if (m_on_disconnect)
		m_on_disconnect();
	m_torrent.m_p->connection_closed(*this, 0, m_torrent.m_state);
	auto const i = std::find(m_torrent.m_connections.begin(), m_torrent.m_connections.end()
		, std::static_pointer_cast<mock_peer_connection>(shared_from_this()));
	if (i != m_torrent.m_connections.end()) m_torrent.m_connections.erase(i);

	m_tp = nullptr;
	m_disconnect_called = true;
}

bool has_peer(peer_list const& p, tcp::endpoint const& ep)
{
	auto const its = p.find_peers(ep.address());
	return its.first != its.second;
}

torrent_state init_state()
{
	torrent_state st;
	st.is_finished = false;
	st.max_peerlist_size = 1000;
	st.allow_multiple_connections_per_ip = false;
	st.port = 9999;
	return st;
}

torrent_peer* add_peer(peer_list& p, torrent_state& st, tcp::endpoint const& ep)
{
	int cc = p.num_connect_candidates();
	torrent_peer* peer = p.add_peer(ep, {}, {}, &st);
	if (peer)
	{
		TEST_EQUAL(p.num_connect_candidates(), cc + 1);
		TEST_EQUAL(peer->port, ep.port());
	}
	st.erased.clear();
	return peer;
}

#if TORRENT_USE_I2P
// 384 bytes of keys followed by an empty certificate
std::vector<char> i2p_dest(char const c)
{
	return decode_i2p_destination(std::string(512, c) + "AAAA");
}

sha256_hash i2p_hash(char const c) { return hasher256(i2p_dest(c)).final(); }

torrent_peer* add_i2p_peer(peer_list& p, torrent_state& st, std::vector<char> const& destination)
{
	int cc = p.num_connect_candidates();
	torrent_peer* peer = p.add_i2p_peer(destination, {}, {}, &st);
	if (peer)
	{
		TEST_EQUAL(p.num_connect_candidates(), cc + 1);
		TEST_CHECK(peer->dest() == span<char const>(destination));
	}
	st.erased.clear();
	return peer;
}
#endif

void connect_peer(peer_list& p, mock_torrent& t, torrent_state& st)
{
	torrent_peer* tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp);
	if (!tp) return;
	t.connect_to_peer(tp);
	st.erased.clear();
	TEST_CHECK(tp->connection);
}

static torrent_peer_allocator allocator;

} // anonymous namespace

// test multiple peers with the same IP
// when disallowing it
TORRENT_TEST(multiple_ips_disallowed)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;
	TEST_EQUAL(p.num_connect_candidates(), 0);
	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);

	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(peer1, peer2);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	st.erased.clear();
}

// test multiple peers with the same IP
// when allowing it
TORRENT_TEST(multiple_ips_allowed)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = true;
	peer_list p(allocator);
	t.m_p = &p;
	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	TEST_EQUAL(p.num_peers(), 1);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 2);
	TEST_CHECK(peer1 != peer2);
	TEST_EQUAL(p.num_connect_candidates(), 2);
	st.erased.clear();
}

// test adding two peers with the same IP, but different ports, to
// make sure they can be connected at the same time
// with allow_multiple_connections_per_ip enabled
TORRENT_TEST(multiple_ips_allowed2)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = true;
	peer_list p(allocator);
	t.m_p = &p;
	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	st.erased.clear();

	TEST_EQUAL(p.num_peers(), 1);
	torrent_peer* tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp);
	t.connect_to_peer(tp);
	st.erased.clear();

	// we only have one peer, we can't
	// connect another one
	tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp == nullptr);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 2);
	TEST_CHECK(peer1 != peer2);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	st.erased.clear();

	tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp);
	t.connect_to_peer(tp);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	st.erased.clear();
}

// test adding two peers with the same IP, but different ports, to
// make sure they can not be connected at the same time
// with allow_multiple_connections_per_ip disabled
TORRENT_TEST(multiple_ips_disallowed2)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;
	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	TEST_EQUAL(peer1->port, 3000);
	st.erased.clear();

	TEST_EQUAL(p.num_peers(), 1);
	torrent_peer* tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp);
	t.connect_to_peer(tp);
	st.erased.clear();

	// we only have one peer, we can't
	// connect another one
	tp = p.connect_one_peer(0, &st);
	TEST_CHECK(tp == nullptr);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 1);
	// the port of a connected peer is kept
	TEST_EQUAL(peer2->port, 3000);
	TEST_CHECK(peer1 == peer2);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	st.erased.clear();
}

// test that a peer reported once as a plain IPv4 address and once as the
// same address in v4-mapped IPv6 form (::ffff:a.b.c.d) is treated as a
// single peer, not two
TORRENT_TEST(v4_mapped_dedup)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_peers(), 1);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("::ffff:10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(peer1, peer2);
	st.erased.clear();

	// the peer is stored (and reported) in its plain IPv4 form
	TEST_CHECK(peer1->address().is_v4());
	TEST_EQUAL(peer1->address(), addr4("10.0.0.2"));
}

// same as above, but the mapped form is seen first
TORRENT_TEST(v4_mapped_dedup_reverse)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("::ffff:10.0.0.2", 3000), {}, {}, &st);
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_peers(), 1);
	// a v4-mapped address is normalized and stored as a plain IPv4 peer
	TEST_CHECK(peer1->address().is_v4());
	TEST_EQUAL(peer1->address(), addr4("10.0.0.2"));
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.2", 9020), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(peer1, peer2);
	st.erased.clear();
}

// with allow_multiple_connections_per_ip, the mapped and plain forms of
// the same address and port still refer to the same peer
TORRENT_TEST(v4_mapped_dedup_multiple_allowed)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = true;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), {}, {}, &st);
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_peers(), 1);
	st.erased.clear();

	torrent_peer* peer2 = p.add_peer(ep("::ffff:10.0.0.2", 3000), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(peer1, peer2);
	st.erased.clear();

	// a different port is still a distinct peer
	torrent_peer* peer3 = p.add_peer(ep("::ffff:10.0.0.2", 3001), {}, {}, &st);
	TEST_EQUAL(p.num_peers(), 2);
	TEST_CHECK(peer3 != peer1);
	st.erased.clear();
}

// test incoming connection
// and update_peer_port
TORRENT_TEST(update_peer_port)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;
	TEST_EQUAL(p.num_connect_candidates(), 0);
	auto c = std::make_shared<mock_peer_connection>(&t, true, ep("10.0.0.1", 8080));
	p.new_connection(*c, 0, &st);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	st.erased.clear();

	p.update_peer_port(4000, c->peer_info_struct(), peer_info::incoming, &st);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(c->peer_info_struct()->port, 4000);
	st.erased.clear();
}

// test incoming connection
// and update_peer_port, causing collision
TORRENT_TEST(update_peer_port_collide)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = true;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer2 = p.add_peer(ep("10.0.0.1", 4000), {}, {}, &st);
	TEST_CHECK(peer2);

	TEST_EQUAL(p.num_connect_candidates(), 1);
	auto c = std::make_shared<mock_peer_connection>(&t, true, ep("10.0.0.1", 8080));
	p.new_connection(*c, 0, &st);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	// at this point we have two peers, because we think they have different
	// ports
	TEST_EQUAL(p.num_peers(), 2);
	st.erased.clear();

		// this peer will end up having the same port as the existing peer in the list
	p.update_peer_port(4000, c->peer_info_struct(), peer_info::incoming, &st);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	// the expected behavior is to replace that one
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(c->peer_info_struct()->port, 4000);
	st.erased.clear();
}

// pex and DHT may not change a listen port we already hold, any other
// source may
TORRENT_TEST(update_port_by_source)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), peer_info::pex, {}, &st);
	TEST_CHECK(peer1);
	TEST_EQUAL(peer1->port, 3000);

	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 9020), peer_info::pex, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 3000);
	TEST_EQUAL(
		p.add_peer(ep("10.0.0.2", 9020), peer_info::tracker | peer_info::pex, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 3000);
	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 9020), peer_info::dht, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 3000);
	TEST_EQUAL(
		p.add_peer(ep("10.0.0.2", 9020), peer_info::tracker | peer_info::dht, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 3000);

	int port = 4000;
	for (peer_source_flags_t const src :
		{peer_info::tracker, peer_info::lsd, peer_info::resume_data, peer_source_flags_t{}})
	{
		TEST_EQUAL(p.add_peer(ep("10.0.0.2", std::uint16_t(port)), src, {}, &st), peer1);
		TEST_EQUAL(peer1->port, port);
		++port;
	}
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);
}

// no source may change the port of a connected peer, once we know its listen
// port
TORRENT_TEST(connected_peer_port_is_kept)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), peer_info::tracker, {}, &st);
	TEST_CHECK(peer1);
	t.connect_to_peer(peer1);

	for (peer_source_flags_t const src : {peer_info::tracker,
			 peer_info::lsd,
			 peer_info::resume_data,
			 peer_info::pex,
			 peer_info::dht})
	{
		TEST_EQUAL(p.add_peer(ep("10.0.0.2", 9020), src, {}, &st), peer1);
		TEST_EQUAL(peer1->port, 3000);
	}

	// an incoming connection's port is only its source port, until the peer
	// announces its listen port
	auto c = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.3", 8080));
	p.new_connection(*c, 0, &st);
	torrent_peer* peer2 = c->peer_info_struct();
	TEST_CHECK(peer2);
	TEST_EQUAL(p.add_peer(ep("10.0.0.3", 4000), peer_info::tracker, {}, &st), peer2);
	TEST_EQUAL(peer2->port, 4000);

	p.update_peer_port(5000, peer2, peer_info::incoming, &st);
	TEST_EQUAL(peer2->port, 5000);
	TEST_EQUAL(p.add_peer(ep("10.0.0.3", 4000), peer_info::tracker, {}, &st), peer2);
	TEST_EQUAL(peer2->port, 5000);
}

// once the port we hold has failed enough to give up on, pex may replace it
// and the peer gets a fresh start
TORRENT_TEST(pex_updates_port_after_giving_up)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), peer_info::tracker, {}, &st);
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_connect_candidates(), 1);

	p.set_failcount(peer1, st.max_failcount - 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 9020), peer_info::pex, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 3000);
	TEST_EQUAL(int(peer1->failcount), st.max_failcount - 1);

	p.set_failcount(peer1, st.max_failcount);
	TEST_EQUAL(p.num_connect_candidates(), 0);

	// the same port is still not a fresh start
	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 3000), peer_info::pex, {}, &st), peer1);
	TEST_EQUAL(int(peer1->failcount), st.max_failcount);
	TEST_EQUAL(p.num_connect_candidates(), 0);

	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 9020), peer_info::pex, {}, &st), peer1);
	TEST_EQUAL(peer1->port, 9020);
	TEST_EQUAL(int(peer1->failcount), 0);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);
}

// gossip about a peer we already know may only add holepunch support, the
// other flags are learned by connecting to it
TORRENT_TEST(pex_flags_on_known_peer)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = p.add_peer(ep("10.0.0.2", 3000), peer_info::tracker, {}, &st);
	TEST_CHECK(peer1);
	TEST_CHECK(!(peer1->flags & torrent_peer::maybe_upload_only));
	TEST_CHECK(!(peer1->flags & torrent_peer::supports_holepunch));
	TEST_CHECK(!(peer1->flags & torrent_peer::protocol_v2));
	peer1->flags &= ~torrent_peer::supports_utp;

	TEST_EQUAL(p.add_peer(ep("10.0.0.2", 3000),
				   peer_info::pex,
				   pex_seed | pex_utp | pex_holepunch | pex_lt_v2,
				   &st),
		peer1);
	TEST_CHECK(!(peer1->flags & torrent_peer::maybe_upload_only));
	TEST_CHECK(!(peer1->flags & torrent_peer::supports_utp));
	TEST_CHECK(peer1->flags & torrent_peer::supports_holepunch);
	TEST_CHECK(!(peer1->flags & torrent_peer::protocol_v2));

	// a new peer takes all of them
	torrent_peer* peer2 = p.add_peer(
		ep("10.0.0.3", 3000), peer_info::pex, pex_seed | pex_utp | pex_holepunch | pex_lt_v2, &st);
	TEST_CHECK(peer2);
	TEST_CHECK(peer2->flags & torrent_peer::maybe_upload_only);
	TEST_CHECK(peer2->flags & torrent_peer::supports_utp);
	TEST_CHECK(peer2->flags & torrent_peer::supports_holepunch);
	TEST_CHECK(peer2->flags & torrent_peer::protocol_v2);
	TEST_EQUAL(p.num_peers(), 2);
}

// an incoming peer that never advertised its listen port may have it
// filled in by any source
TORRENT_TEST(pex_fills_in_unknown_port)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	auto c = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.1", 8080));
	p.new_connection(*c, 0, &st);
	TEST_EQUAL(p.num_peers(), 1);
	torrent_peer* peer1 = c->peer_info_struct();
	TEST_CHECK(!(peer1->flags & torrent_peer::connectable));
	TEST_EQUAL(peer1->port, 8080);

	TEST_EQUAL(p.add_peer(ep("10.0.0.1", 4000), peer_info::pex, {}, &st), peer1);
	TEST_CHECK(peer1->flags & torrent_peer::connectable);
	TEST_EQUAL(peer1->port, 4000);
	TEST_EQUAL(p.num_peers(), 1);
}

namespace {
std::shared_ptr<mock_peer_connection> shared_from_this(lt::peer_connection_interface* p)
{
	return std::static_pointer_cast<mock_peer_connection>(
		static_cast<mock_peer_connection*>(p)->shared_from_this());
}
} // anonymous namespace

// test ip filter
TORRENT_TEST(ip_filter)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// add peer 1
	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.2", 3000));
	torrent_peer* peer2 = add_peer(p, st, ep("11.0.0.2", 9020));

	TEST_CHECK(peer1 != peer2);

	connect_peer(p, t, st);
	connect_peer(p, t, st);

	auto con1 = shared_from_this(peer1->connection);
	TEST_EQUAL(con1->was_disconnected(), false);
	auto con2 = shared_from_this(peer2->connection);
	TEST_EQUAL(con2->was_disconnected(), false);

	// now, filter one of the IPs and make sure the peer is removed
	ip_filter filter;
	filter.add_rule(addr4("11.0.0.0"), addr4("255.255.255.255"), 1);
	std::vector<address> const banned = p.apply_ip_filter(filter, &st);
	// we just erased a peer, because it was filtered by the ip filter
	TEST_EQUAL(st.erased.size(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(banned.size(), 1);
	TEST_EQUAL(banned[0], addr4("11.0.0.2"));
	TEST_EQUAL(con2->was_disconnected(), true);
	TEST_EQUAL(con1->was_disconnected(), false);
}

// test port filter
TORRENT_TEST(port_filter)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// add peer 1
	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.2", 3000));
	torrent_peer* peer2 = add_peer(p, st, ep("11.0.0.2", 9020));

	TEST_CHECK(peer1 != peer2);

	connect_peer(p, t, st);
	connect_peer(p, t, st);

	auto con1 = shared_from_this(peer1->connection);
	TEST_EQUAL(con1->was_disconnected(), false);
	auto con2 = shared_from_this(peer2->connection);
	TEST_EQUAL(con2->was_disconnected(), false);

	// now, filter one of the IPs and make sure the peer is removed
	port_filter filter;
	filter.add_rule(9000, 10000, 1);
	std::vector<tcp::endpoint> const banned = p.apply_port_filter(filter, &st);
	// we just erased a peer, because it was filtered by the ip filter
	TEST_EQUAL(st.erased.size(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(banned.size(), 1);
	TEST_EQUAL(banned[0], ep("11.0.0.2", 9020));
	TEST_EQUAL(con2->was_disconnected(), true);
	TEST_EQUAL(con1->was_disconnected(), false);
}

// disconnecting a peer re-enters the torrent, which must not see entries that
// were freed but not yet passed to torrent::peers_erased()
TORRENT_TEST(ip_filter_disconnect_before_erase)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	add_peer(p, st, ep("11.0.0.1", 4000));
	torrent_peer* const connected = add_peer(p, st, ep("11.0.0.2", 4000));
	TEST_CHECK(t.connect_to_peer(connected));

	auto const con = shared_from_this(connected->connection);
	int erased_at_disconnect = -1;
	con->m_on_disconnect = [&] { erased_at_disconnect = int(st.erased.size()); };

	ip_filter filter;
	filter.add_rule(addr4("11.0.0.0"), addr4("11.255.255.255"), ip_filter::blocked);
	std::vector<address> const banned = p.apply_ip_filter(filter, &st);

	TEST_EQUAL(erased_at_disconnect, 0);
	TEST_EQUAL(st.erased.size(), 2);
	TEST_EQUAL(p.num_peers(), 0);
	TEST_EQUAL(banned.size(), 1);
}

TORRENT_TEST(port_filter_disconnect_before_erase)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	add_peer(p, st, ep("11.0.0.1", 9010));
	torrent_peer* const connected = add_peer(p, st, ep("11.0.0.2", 9020));
	TEST_CHECK(t.connect_to_peer(connected));

	auto const con = shared_from_this(connected->connection);
	int erased_at_disconnect = -1;
	con->m_on_disconnect = [&] { erased_at_disconnect = int(st.erased.size()); };

	port_filter filter;
	filter.add_rule(9000, 10000, port_filter::blocked);
	std::vector<tcp::endpoint> const banned = p.apply_port_filter(filter, &st);

	TEST_EQUAL(erased_at_disconnect, 0);
	TEST_EQUAL(st.erased.size(), 2);
	TEST_EQUAL(p.num_peers(), 0);
	TEST_EQUAL(banned.size(), 1);
}

// with multiple connections per IP, disconnecting an incoming peer that never
// told us its listen port makes connection_closed() erase its entry. That must
// not happen while the filter holds pointers to the blocked entries
TORRENT_TEST(ip_filter_incoming_multiple_connections_per_ip)
{
	torrent_state st = init_state();
	st.allow_multiple_connections_per_ip = true;
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	auto const c1 = std::make_shared<mock_peer_connection>(&t, false, ep("11.0.0.1", 5000));
	auto const c2 = std::make_shared<mock_peer_connection>(&t, false, ep("11.0.0.2", 5000));
	TEST_CHECK(p.new_connection(*c1, 0, &st));
	TEST_CHECK(p.new_connection(*c2, 0, &st));
	TEST_EQUAL(p.num_peers(), 2);
	st.erased.clear();

	ip_filter filter;
	filter.add_rule(addr4("11.0.0.0"), addr4("11.255.255.255"), ip_filter::blocked);
	std::vector<address> const banned = p.apply_ip_filter(filter, &st);

	TEST_EQUAL(banned.size(), 2);
	TEST_EQUAL(st.erased.size(), 2);
	TEST_EQUAL(p.num_peers(), 0);
	TEST_CHECK(c1->was_disconnected());
	TEST_CHECK(c2->was_disconnected());
}

// test banning peers
TORRENT_TEST(ban_peers)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.1", 4000));

	TEST_EQUAL(p.num_connect_candidates(), 1);
	auto c = std::make_shared<mock_peer_connection>(&t, true, ep("10.0.0.1", 8080));
	p.new_connection(*c, 0, &st);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	st.erased.clear();

	// now, ban the peer
	bool ok = p.ban_peer(c->peer_info_struct());
	TEST_EQUAL(ok, true);
	TEST_EQUAL(bool(peer1->flags & aux::torrent_peer::banned), true);
	// we still have it in the list
	TEST_EQUAL(p.num_peers(), 1);
	// it's just not a connect candidate, nor allowed to receive incoming connections
	TEST_EQUAL(p.num_connect_candidates(), 0);

	p.connection_closed(*c, 0, &st);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	st.erased.clear();

	c = std::make_shared<mock_peer_connection>(&t, true, ep("10.0.0.1", 8080));
	ok = p.new_connection(*c, 0, &st);
	// since it's banned, we should not allow this incoming connection
	TEST_EQUAL(ok, false);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	st.erased.clear();
}

// test erase_peers when we fill up the peer list
TORRENT_TEST(erase_peers)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.max_peerlist_size = 100;
	st.allow_multiple_connections_per_ip = true;
	peer_list p(allocator);
	t.m_p = &p;

	for (int i = 0; i < 100; ++i)
	{
		TEST_EQUAL(st.erased.size(), 0);
		tcp::endpoint ep = rand_tcp_ep();
		torrent_peer* peer = add_peer(p, st, ep);
		TEST_CHECK(peer);
		if (peer == nullptr || st.erased.size() > 0)
		{
			std::printf("unexpected rejection of peer: %s | %d in list. "
				"added peer %p, erased %d peers\n"
				, print_endpoint(ep).c_str(), p.num_peers(), static_cast<void*>(peer)
				, int(st.erased.size()));
		}
	}
	TEST_EQUAL(p.num_peers(), 100);

	// trigger the eviction of one peer
	torrent_peer* peer = p.add_peer(rand_tcp_ep(), {}, {}, &st);
	// we either removed an existing peer, or rejected this one
	// either is valid behavior when the list is full
	TEST_CHECK(st.erased.size() == 1 || peer == nullptr);
}

// test set_ip_filter
TORRENT_TEST(set_ip_filter)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	for (int i = 0; i < 100; ++i)
	{
		p.add_peer(tcp::endpoint(
			address_v4(std::uint32_t((10 << 24) + ((i + 10) << 16))), 353), {}, {}, &st);
		TEST_EQUAL(st.erased.size(), 0);
		st.erased.clear();
	}
	TEST_EQUAL(p.num_peers(), 100);
	TEST_EQUAL(p.num_connect_candidates(), 100);

	// trigger the removal of one peer
	ip_filter filter;
	filter.add_rule(addr4("10.13.0.0"), addr4("10.13.255.255"), ip_filter::blocked);
	p.apply_ip_filter(filter, &st);
	TEST_EQUAL(st.erased.size(), 1);
	TEST_EQUAL(st.erased[0]->address(), addr4("10.13.0.0"));
	TEST_EQUAL(p.num_peers(), 99);
	TEST_EQUAL(p.num_connect_candidates(), 99);
}

// test set_port_filter
TORRENT_TEST(set_port_filter)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	for (int i = 0; i < 100; ++i)
	{
		p.add_peer(tcp::endpoint(
			address_v4(std::uint32_t((10 << 24) + ((i + 10) << 16))), std::uint16_t(i + 10)), {}, {}, &st);
		TEST_EQUAL(st.erased.size(), 0);
		st.erased.clear();
	}
	TEST_EQUAL(p.num_peers(), 100);
	TEST_EQUAL(p.num_connect_candidates(), 100);

	// trigger the removal of one peer
	port_filter filter;
	filter.add_rule(13, 13, port_filter::blocked);
	p.apply_port_filter(filter, &st);
	TEST_EQUAL(st.erased.size(), 1);
	TEST_EQUAL(st.erased[0]->address(), addr4("10.13.0.0"));
	TEST_EQUAL(st.erased[0]->port, 13);
	TEST_EQUAL(p.num_peers(), 99);
	TEST_EQUAL(p.num_connect_candidates(), 99);
}

// test set_max_failcount
TORRENT_TEST(set_max_failcount)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	for (int i = 0; i < 100; ++i)
	{
		torrent_peer* peer = p.add_peer(tcp::endpoint(
			address_v4(std::uint32_t((10 << 24) + ((i + 10) << 16))), std::uint16_t(i + 10)), {}, {}, &st);
		TEST_EQUAL(st.erased.size(), 0);
		st.erased.clear();
		// every other peer has a failcount of 1
		if (i % 2) p.inc_failcount(peer);
	}
	TEST_EQUAL(p.num_peers(), 100);
	TEST_EQUAL(p.num_connect_candidates(), 100);

	// set the max failcount to 1 and observe how half the peers no longer
	// are connect candidates
	st.max_failcount = 1;
	p.set_max_failcount(&st);

	TEST_EQUAL(p.num_connect_candidates(), 50);
	TEST_EQUAL(p.num_peers(), 100);
}

// test set_seed
TORRENT_TEST(set_seed)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	for (int i = 0; i < 100; ++i)
	{
		torrent_peer* peer = p.add_peer(tcp::endpoint(
			address_v4(std::uint32_t((10 << 24) + ((i + 10) << 16))), std::uint16_t(i + 10)), {}, {}, &st);
		TEST_EQUAL(st.erased.size(), 0);
		st.erased.clear();
		// make every other peer a seed
		if (i % 2) p.set_seed(peer, true);
	}
	TEST_EQUAL(p.num_peers(), 100);
	TEST_EQUAL(p.num_connect_candidates(), 100);

	// now, the torrent completes and we're no longer interested in
	// connecting to seeds. Make sure half the peers are no longer
	// considered connect candidates
	st.is_finished = true;

	// this will make the peer_list recalculate the connect candidates
	std::vector<torrent_peer*> peers;
	p.connect_one_peer(1, &st);

	TEST_EQUAL(p.num_connect_candidates(), 50);
	TEST_EQUAL(p.num_peers(), 100);
}

// test set_upload_only
TORRENT_TEST(set_upload_only)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	std::vector<torrent_peer*> upload_only_peers;
	for (int i = 0; i < 100; ++i)
	{
		torrent_peer* peer =
			p.add_peer(tcp::endpoint(address_v4(std::uint32_t((10 << 24) + ((i + 10) << 16))),
						   std::uint16_t(i + 10)),
				{},
				{},
				&st);
		TEST_EQUAL(st.erased.size(), 0);
		st.erased.clear();
		// make every other peer upload_only
		if (i % 2)
		{
			p.set_upload_only(peer, true);
			upload_only_peers.push_back(peer);
		}
	}
	TEST_EQUAL(p.num_peers(), 100);
	TEST_EQUAL(p.num_connect_candidates(), 100);

	// now, the torrent completes and we're no longer interested in
	// connecting to upload_only peers. Make sure half the peers are no
	// longer considered connect candidates
	st.is_finished = true;

	// this will make the peer_list recalculate the connect candidates
	p.connect_one_peer(1, &st);

	TEST_EQUAL(p.num_connect_candidates(), 50);
	TEST_EQUAL(p.num_peers(), 100);

	// per BEP-21, the upload_only flag may toggle back to 0. Verify the
	// persistent bit follows and the peers become connect candidates again.
	for (torrent_peer* peer : upload_only_peers)
		p.set_upload_only(peer, false);

	TEST_EQUAL(p.num_connect_candidates(), 100);
	TEST_EQUAL(p.num_peers(), 100);
}

// test has_peer
TORRENT_TEST(has_peer)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.10.0.1", 10));
	torrent_peer* peer2 = add_peer(p, st, ep("10.10.0.2", 11));

	TEST_EQUAL(p.num_peers(), 2);
	TEST_EQUAL(p.num_connect_candidates(), 2);

	TEST_EQUAL(p.has_peer(peer1), true);
	TEST_EQUAL(p.has_peer(peer2), true);

	ip_filter filter;
	filter.add_rule(addr4("10.10.0.1"), addr4("10.10.0.1"), ip_filter::blocked);
	p.apply_ip_filter(filter, &st);
	TEST_EQUAL(st.erased.size(), 1);
	st.erased.clear();

	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);

	TEST_EQUAL(p.has_peer(peer1), false);
	TEST_EQUAL(p.has_peer(peer2), true);
}

// test connect_candidates torrent_finish
TORRENT_TEST(connect_candidates_finish)
{
	torrent_state st = init_state();

	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.10.0.1", 10));
	TEST_CHECK(peer1);
	p.set_seed(peer1, true);
	torrent_peer* peer2 = add_peer(p, st, ep("10.10.0.2", 11));
	TEST_CHECK(peer2);
	p.set_seed(peer2, true);
	torrent_peer* peer3 = add_peer(p, st, ep("10.10.0.3", 11));
	TEST_CHECK(peer3);
	p.set_seed(peer3, true);
	torrent_peer* peer4 = add_peer(p, st, ep("10.10.0.4", 11));
	TEST_CHECK(peer4);
	torrent_peer* peer5 = add_peer(p, st, ep("10.10.0.5", 11));
	TEST_CHECK(peer5);

	TEST_EQUAL(p.num_peers(), 5);
	TEST_EQUAL(p.num_connect_candidates(), 5);

	st.is_finished = true;
	// we're finished downloading now, only the non-seeds are
	// connect candidates

	// connect to one of them
	connect_peer(p, t, st);

	TEST_EQUAL(p.num_peers(), 5);
	// and there should be one left
	TEST_EQUAL(p.num_connect_candidates(), 1);
}

// test self-connection
TORRENT_TEST(self_connection)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// add and connect peer
	torrent_peer* peer = add_peer(p, st, ep("10.0.0.2", 3000));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->set_local_ep(ep("10.0.0.2", 8080));

	auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 8080));
	con_in->set_local_ep(ep("10.0.0.2", 3000));

	p.new_connection(*con_in, 0, &st);

	// from the peer_list's point of view, this looks like we made one
	// outgoing connection and received an incoming one. Since they share
	// the exact same endpoints (IP ports) but just swapped source and
	// destination, the peer list is supposed to figure out that we connected
	// to ourself and disconnect it
	TEST_EQUAL(con_out->was_disconnected(), true);
	TEST_EQUAL(con_in->was_disconnected(), true);
}

// test double connection (both incoming)
TORRENT_TEST(double_connection)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// we are 10.0.0.1 and the other peer is 10.0.0.2

	// first incoming connection
	auto con1 = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 7528));
	con1->set_local_ep(ep("10.0.0.1", 8080));

	p.new_connection(*con1, 0, &st);

	// the seconds incoming connection
	auto con2 = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 3561));
	con2->set_local_ep(ep("10.0.0.1", 8080));

	p.new_connection(*con2, 0, &st);

	// the second incoming connection should be closed
	TEST_EQUAL(con1->was_disconnected(), false);
	TEST_EQUAL(con2->was_disconnected(), true);
}

// test double connection (we loose)
TORRENT_TEST(double_connection_loose)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// we are 10.0.0.1 and the other peer is 10.0.0.2

	// our outgoing connection
	torrent_peer* peer = add_peer(p, st, ep("10.0.0.2", 3000));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->set_local_ep(ep("10.0.0.1", 3163));

	// and the incoming connection
	auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 3561));
	con_in->set_local_ep(ep("10.0.0.1", 8080));

	p.new_connection(*con_in, 0, &st);

	// the rules are documented in peer_list.cpp
	TEST_EQUAL(con_out->was_disconnected(), true);
	TEST_EQUAL(con_in->was_disconnected(), false);
}

// test double connection with identical ports (random)
TORRENT_TEST(double_connection_random)
{
	int in = 0;
	int out = 0;
	for (int i = 0; i < 30; ++i)
	{
		torrent_state st = init_state();
		mock_torrent t(&st);
		st.allow_multiple_connections_per_ip = false;
		peer_list p(allocator);
		t.m_p = &p;

		// we are 10.0.0.1 and the other peer is 10.0.0.2

		// our outgoing connection
		torrent_peer* peer = add_peer(p, st, ep("10.0.0.2", 3000));
		connect_peer(p, t, st);

		auto con_out = static_cast<mock_peer_connection*>(peer->connection)->shared_from_this();
		con_out->set_local_ep(ep("10.0.0.1", 3000));

		// and the incoming connection
		auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 3000));
		con_in->set_local_ep(ep("10.0.0.1", 3000));

		p.new_connection(*con_in, 0, &st);

		// the rules are documented in peer_list.cpp
		out += con_out->was_disconnected();
		in += con_in->was_disconnected();
	}
	// we should have gone different ways randomly
	TEST_CHECK(out > 0);
	TEST_CHECK(in > 0);
}

// test double connection (we win)
TORRENT_TEST(double_connection_win)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// we are 10.0.0.1 and the other peer is 10.0.0.2

	// our outgoing connection
	torrent_peer* peer = add_peer(p, st, ep("10.0.0.2", 8080));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->set_local_ep(ep("10.0.0.1", 3163));

	//and the incoming connection
	auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.0.2", 3561));
	con_in->set_local_ep(ep("10.0.0.1", 3000));

	p.new_connection(*con_in, 0, &st);

	// the rules are documented in peer_list.cpp
	TEST_EQUAL(con_out->was_disconnected(), false);
	TEST_EQUAL(con_in->was_disconnected(), true);
}

#if TORRENT_USE_I2P
// test i2p self-connection
TORRENT_TEST(self_connection_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// add and connect peer
	torrent_peer* peer = add_i2p_peer(p, st, i2p_dest('c'));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->m_local_i2p_endpoint = i2p_hash('c');

	auto con_in = std::make_shared<mock_peer_connection>(&t, false, i2p_dest('c'));
	con_in->m_local_i2p_endpoint = i2p_hash('c');

	p.new_connection(*con_in, 0, &st);

	// from the peer_list's point of view, this looks like we made one
	// outgoing connection and received an incoming one. Since they share
	// the exact same endpoints (IP ports) but just swapped source and
	// destination, the peer list is supposed to figure out that we connected
	// to ourself and disconnect it
	TEST_EQUAL(con_out->was_disconnected(), true);
	TEST_EQUAL(con_in->was_disconnected(), true);
}

// a peer known only by its destination hash is the same peer as the one
// with the full destination
TORRENT_TEST(i2p_peer_by_hash)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	sha256_hash const h = i2p_hash('b');
	torrent_peer* const peer = p.add_i2p_peer(h, {}, {}, &st);
	TEST_CHECK(peer != nullptr);
	TEST_CHECK(peer->dest().empty());
	TEST_CHECK(peer->destination_hash() == h);
	TEST_EQUAL(p.num_connect_candidates(), 1);
	TEST_CHECK(p.find_i2p_peer(h) == peer);
	TEST_CHECK(p.find_i2p_peer(i2p_hash('c')) == nullptr);

	TEST_CHECK(p.add_i2p_peer(h, {}, {}, &st) == peer);
	std::vector<char> const dest_b = i2p_dest('b');
	TEST_CHECK(p.add_i2p_peer(dest_b, {}, {}, &st) == peer);
	TEST_CHECK(peer->dest() == span<char const>(dest_b));
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(p.num_connect_candidates(), 1);

	// a full destination added first is found by its hash
	torrent_peer* const peer2 = add_i2p_peer(p, st, i2p_dest('c'));
	TEST_CHECK(p.add_i2p_peer(i2p_hash('c'), {}, {}, &st) == peer2);
	TEST_CHECK(peer2->dest() == span<char const>(i2p_dest('c')));
	TEST_EQUAL(p.num_peers(), 2);
}

// while no more i2p lookups can be started, unresolved peers are skipped as
// connect candidates, even when already in the candidate cache
TORRENT_TEST(i2p_skip_unresolved)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	std::vector<char> const dest_b = i2p_dest('b');
	torrent_peer* const resolved = p.add_i2p_peer(dest_b, peer_info::tracker, {}, &st);
	torrent_peer* const unresolved = p.add_i2p_peer(i2p_hash('c'), peer_info::pex, {}, &st);
	TEST_CHECK(resolved != nullptr);
	TEST_CHECK(unresolved != nullptr);
	TEST_EQUAL(p.num_connect_candidates(), 2);

	// the unresolved peer ranks lower, and is left in the candidate cache
	TEST_CHECK(p.connect_one_peer(0, &st) == resolved);

	st.skip_unresolved_i2p = true;
	TEST_CHECK(p.connect_one_peer(0, &st) == resolved);
	TEST_CHECK(p.connect_one_peer(0, &st) == resolved);

	st.skip_unresolved_i2p = false;
	TEST_CHECK(p.connect_one_peer(0, &st) == resolved);
	TEST_CHECK(p.connect_one_peer(0, &st) == unresolved);
}

// i2p peers have no IP address or port, an IP filter must not apply to them
TORRENT_TEST(ip_filter_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	add_i2p_peer(p, st, i2p_dest('b'));
	p.add_i2p_peer(i2p_hash('c'), peer_info::tracker, {}, &st);
	torrent_peer* const blocked = add_peer(p, st, ep("10.0.0.1", 4000));
	torrent_peer* const allowed = add_peer(p, st, ep("11.0.0.1", 4000));
	TEST_CHECK(blocked != nullptr);
	TEST_CHECK(allowed != nullptr);
	TEST_EQUAL(p.num_peers(), 4);
	st.erased.clear();

	// 0.0.0.0 is the address() of i2p peers
	ip_filter filter;
	filter.add_rule(addr4("0.0.0.0"), addr4("0.255.255.255"), ip_filter::blocked);
	filter.add_rule(addr4("10.0.0.0"), addr4("10.255.255.255"), ip_filter::blocked);
	std::vector<address> const banned = p.apply_ip_filter(filter, &st);

	TEST_EQUAL(banned.size(), 0);
	TEST_EQUAL(st.erased.size(), 1);
	TEST_CHECK(st.erased.size() == 1 && st.erased[0] == blocked);
	TEST_EQUAL(p.num_peers(), 3);
	TEST_EQUAL(p.num_connect_candidates(), 3);
	TEST_CHECK(!has_peer(p, ep("10.0.0.1", 4000)));
	TEST_CHECK(has_peer(p, ep("11.0.0.1", 4000)));
	TEST_CHECK(p.find_i2p_peer(i2p_hash('b')) != nullptr);
	TEST_CHECK(p.find_i2p_peer(i2p_hash('c')) != nullptr);
}

TORRENT_TEST(port_filter_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	add_i2p_peer(p, st, i2p_dest('b'));
	p.add_i2p_peer(i2p_hash('c'), peer_info::tracker, {}, &st);
	torrent_peer* const blocked = add_peer(p, st, ep("10.0.0.1", 80));
	torrent_peer* const allowed = add_peer(p, st, ep("11.0.0.1", 4000));
	TEST_CHECK(blocked != nullptr);
	TEST_CHECK(allowed != nullptr);
	TEST_EQUAL(p.num_peers(), 4);
	st.erased.clear();

	// the same rule no_connect_privileged_ports installs
	port_filter filter;
	filter.add_rule(0, 1023, port_filter::blocked);
	std::vector<tcp::endpoint> const banned = p.apply_port_filter(filter, &st);

	TEST_EQUAL(banned.size(), 0);
	TEST_EQUAL(st.erased.size(), 1);
	TEST_CHECK(st.erased.size() == 1 && st.erased[0] == blocked);
	TEST_EQUAL(p.num_peers(), 3);
	TEST_EQUAL(p.num_connect_candidates(), 3);
	TEST_CHECK(!has_peer(p, ep("10.0.0.1", 80)));
	TEST_CHECK(has_peer(p, ep("11.0.0.1", 4000)));
	TEST_CHECK(p.find_i2p_peer(i2p_hash('b')) != nullptr);
	TEST_CHECK(p.find_i2p_peer(i2p_hash('c')) != nullptr);
}

// in mixed mode the list holds both IP and i2p peers. i2p peers sort after
// all IP peers, even though their address() is 0.0.0.0
TORRENT_TEST(mixed_ip_and_i2p_peers)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* const ip_peer = add_peer(p, st, ep("10.0.0.1", 4000));
	torrent_peer* const i2p_peer = add_i2p_peer(p, st, i2p_dest('b'));
	torrent_peer* const unresolved = p.add_i2p_peer(i2p_hash('c'), peer_info::tracker, {}, &st);
	torrent_peer* const ip_peer2 = add_peer(p, st, ep("11.0.0.1", 4000));
	TEST_CHECK(ip_peer != nullptr);
	TEST_CHECK(i2p_peer != nullptr);
	TEST_CHECK(unresolved != nullptr);
	TEST_CHECK(ip_peer2 != nullptr);
	TEST_EQUAL(p.num_peers(), 4);
	TEST_EQUAL(p.num_connect_candidates(), 4);

	TEST_CHECK(has_peer(p, ep("10.0.0.1", 4000)));
	TEST_CHECK(has_peer(p, ep("11.0.0.1", 4000)));
	TEST_CHECK(p.find_i2p_peer(i2p_hash('b')) == i2p_peer);
	TEST_CHECK(p.find_i2p_peer(i2p_hash('c')) == unresolved);
}

// an incoming connection tells us the destination of a peer we only knew by
// its hash
TORRENT_TEST(i2p_incoming_resolves_peer)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* const peer = p.add_i2p_peer(i2p_hash('b'), {}, {}, &st);
	TEST_CHECK(peer != nullptr);
	TEST_CHECK(peer->dest().empty());

	auto const con = std::make_shared<mock_peer_connection>(&t, false, i2p_dest('b'));
	con->m_local_i2p_endpoint = i2p_hash('f');
	TEST_CHECK(p.new_connection(*con, 0, &st));

	TEST_EQUAL(p.num_peers(), 1);
	TEST_CHECK(peer->connection == con.get());
	TEST_CHECK(peer->dest() == span<char const>(i2p_dest('b')));
}

// test double i2p connection (both incoming)
TORRENT_TEST(double_connection_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	// we are "fff..." and the other peer is "bbb..."

	// first incoming connection
	auto con1 = std::make_shared<mock_peer_connection>(&t, false, i2p_dest('b'));
	con1->m_local_i2p_endpoint = i2p_hash('f');

	p.new_connection(*con1, 0, &st);

	// the second incoming connection
	auto con2 = std::make_shared<mock_peer_connection>(&t, false, i2p_dest('b'));
	con2->m_local_i2p_endpoint = i2p_hash('f');

	p.new_connection(*con2, 0, &st);

	// the second incoming connection should be closed
	TEST_EQUAL(con1->was_disconnected(), false);
	TEST_EQUAL(con2->was_disconnected(), true);
}

namespace {
// the destination with the smaller hash keeps its outgoing connection.
// Returns the two test destinations ordered by hash
std::pair<char, char> i2p_by_hash(char const a, char const b)
{
	return i2p_hash(a) < i2p_hash(b) ? std::pair(a, b) : std::pair(b, a);
}
}

// test double connection (we loose)
TORRENT_TEST(double_connection_loose_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	auto const [them, us] = i2p_by_hash('b', 'f');

	// our outgoing connection
	torrent_peer* peer = add_i2p_peer(p, st, i2p_dest(them));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->m_local_i2p_endpoint = i2p_hash(us);

	// and the incoming connection
	auto con_in = std::make_shared<mock_peer_connection>(&t, false, i2p_dest(them));
	con_in->m_local_i2p_endpoint = i2p_hash(us);

	p.new_connection(*con_in, 0, &st);

	TEST_EQUAL(con_out->was_disconnected(), true);
	TEST_EQUAL(con_in->was_disconnected(), false);
}

// test double connection (we win)
TORRENT_TEST(double_connection_win_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	auto const [us, them] = i2p_by_hash('b', 'f');

	// our outgoing connection
	torrent_peer* peer = add_i2p_peer(p, st, i2p_dest(them));
	connect_peer(p, t, st);

	auto con_out = shared_from_this(peer->connection);
	con_out->m_local_i2p_endpoint = i2p_hash(us);

	// and the incoming connection
	auto con_in = std::make_shared<mock_peer_connection>(&t, false, i2p_dest(them));
	con_in->m_local_i2p_endpoint = i2p_hash(us);

	p.new_connection(*con_in, 0, &st);

	TEST_EQUAL(con_out->was_disconnected(), false);
	TEST_EQUAL(con_in->was_disconnected(), true);
}

// we would keep our outgoing connection, but it has already failed
TORRENT_TEST(double_connection_win_failed_i2p)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	auto const [us, them] = i2p_by_hash('b', 'f');

	torrent_peer* peer = add_i2p_peer(p, st, i2p_dest(them));
	connect_peer(p, t, st);

	auto const con_out = shared_from_this(peer->connection);
	con_out->m_local_i2p_endpoint = i2p_hash(us);
	con_out->m_failed = true;

	auto const con_in = std::make_shared<mock_peer_connection>(&t, false, i2p_dest(them));
	con_in->m_local_i2p_endpoint = i2p_hash(us);

	p.new_connection(*con_in, 0, &st);

	TEST_EQUAL(con_out->was_disconnected(), true);
	TEST_EQUAL(con_in->was_disconnected(), false);
}

// both ends must agree on which connection to close
TORRENT_TEST(double_connection_i2p_symmetric)
{
	auto const [a, b] = i2p_by_hash('b', 'f');

	// returns true if the end with destination "local" closes its outgoing
	// connection to "remote"
	auto const closes_outgoing = [](char const local, char const remote) {
		torrent_state st = init_state();
		mock_torrent t(&st);
		peer_list p(allocator);
		t.m_p = &p;

		torrent_peer* peer = add_i2p_peer(p, st, i2p_dest(remote));
		connect_peer(p, t, st);
		auto con_out = shared_from_this(peer->connection);
		con_out->m_local_i2p_endpoint = i2p_hash(local);

		auto con_in = std::make_shared<mock_peer_connection>(&t, false, i2p_dest(remote));
		con_in->m_local_i2p_endpoint = i2p_hash(local);
		p.new_connection(*con_in, 0, &st);
		TEST_CHECK(con_out->was_disconnected() != con_in->was_disconnected());
		return con_out->was_disconnected();
	};

	// a's outgoing connection is b's incoming one. If a keeps its outgoing
	// connection, b must close its outgoing one
	TEST_CHECK(closes_outgoing(a, b) != closes_outgoing(b, a));
}
#endif

#if TORRENT_USE_RTC
// the port filter must judge an rtc peer by its endpoint, not by a port it was
// never given
TORRENT_TEST(port_filter_rtc)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* const rtc = p.add_rtc_peer(ep("10.0.0.1", 6881), peer_info::tracker, {}, &st);
	torrent_peer* const privileged = add_peer(p, st, ep("10.0.0.2", 80));
	TEST_CHECK(rtc != nullptr);
	TEST_CHECK(privileged != nullptr);
	TEST_EQUAL(p.num_peers(), 2);
	st.erased.clear();

	// the same rule no_connect_privileged_ports installs
	port_filter filter;
	filter.add_rule(0, 1023, port_filter::blocked);
	std::vector<tcp::endpoint> const banned = p.apply_port_filter(filter, &st);

	TEST_EQUAL(banned.size(), 0);
	TEST_EQUAL(st.erased.size(), 1);
	TEST_CHECK(st.erased.size() == 1 && st.erased[0] == privileged);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_CHECK(!has_peer(p, ep("10.0.0.2", 80)));
	TEST_CHECK(p.begin() != p.end() && *p.begin() == rtc);
}

// a connected rtc peer on an unprivileged port is not disconnected
TORRENT_TEST(port_filter_rtc_connected)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* const rtc = p.add_rtc_peer(ep("10.0.0.1", 6881), peer_info::tracker, {}, &st);
	TEST_CHECK(rtc != nullptr);
	auto con = std::make_shared<mock_peer_connection>(&t, true, ep("10.0.0.1", 6881));
	p.set_connection(rtc, con.get());
	con->set_peer_info(rtc);
	st.erased.clear();

	port_filter filter;
	filter.add_rule(0, 1023, port_filter::blocked);
	std::vector<tcp::endpoint> const banned = p.apply_port_filter(filter, &st);

	TEST_EQUAL(banned.size(), 0);
	TEST_EQUAL(st.erased.size(), 0);
	TEST_EQUAL(p.num_peers(), 1);
	TEST_EQUAL(con->was_disconnected(), false);
	TEST_CHECK(rtc->connection == con.get());
}
#endif

// test incoming connection when we are at the list size limit
TORRENT_TEST(incoming_size_limit)
{
	torrent_state st = init_state();
	st.max_peerlist_size = 5;
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.1", 8080));
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_peers(), 1);
	torrent_peer* peer2 = add_peer(p, st, ep("10.0.0.2", 8080));
	TEST_CHECK(peer2);
	TEST_EQUAL(p.num_peers(), 2);
	torrent_peer* peer3 = add_peer(p, st, ep("10.0.0.3", 8080));
	TEST_CHECK(peer3);
	TEST_EQUAL(p.num_peers(), 3);
	torrent_peer* peer4 = add_peer(p, st, ep("10.0.0.4", 8080));
	TEST_CHECK(peer4);
	TEST_EQUAL(p.num_peers(), 4);
	torrent_peer* peer5 = add_peer(p, st, ep("10.0.0.5", 8080));
	TEST_CHECK(peer5);
	TEST_EQUAL(p.num_peers(), 5);

	auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("10.0.1.2", 3561));
	con_in->set_local_ep(ep("10.0.2.1", 3000));

	// since we're already at 5 peers in the peer list, this call should
	// erase one of the existing ones.
	p.new_connection(*con_in, 0, &st);

	TEST_EQUAL(con_in->was_disconnected(), false);
	TEST_EQUAL(p.num_peers(), 5);

	// one of the previous ones should have been removed
	TEST_EQUAL(has_peer(p, ep("10.0.0.1", 8080))
		+ has_peer(p, ep("10.0.0.2", 8080))
		+ has_peer(p, ep("10.0.0.3", 8080))
		+ has_peer(p, ep("10.0.0.4", 8080))
		+ has_peer(p, ep("10.0.0.5", 8080))
		, 4);
}

// test new peer when we are at the list size limit
TORRENT_TEST(new_peer_size_limit)
{
	torrent_state st = init_state();
	st.max_peerlist_size = 5;
	mock_torrent t(&st);
	st.allow_multiple_connections_per_ip = false;
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.1", 8080));
	TEST_CHECK(peer1);
	TEST_EQUAL(p.num_peers(), 1);
	torrent_peer* peer2 = add_peer(p, st, ep("10.0.0.2", 8080));
	TEST_CHECK(peer2);
	TEST_EQUAL(p.num_peers(), 2);
	torrent_peer* peer3 = add_peer(p, st, ep("10.0.0.3", 8080));
	TEST_CHECK(peer3);
	TEST_EQUAL(p.num_peers(), 3);
	torrent_peer* peer4 = add_peer(p, st, ep("10.0.0.4", 8080));
	TEST_CHECK(peer4);
	TEST_EQUAL(p.num_peers(), 4);
	torrent_peer* peer5 = add_peer(p, st, ep("10.0.0.5", 8080));
	TEST_CHECK(peer5);
	TEST_EQUAL(p.num_peers(), 5);
	torrent_peer* peer6 = p.add_peer(ep("10.0.0.6", 8080), {}, {}, &st);
	TEST_CHECK(peer6 == nullptr);
	TEST_EQUAL(p.num_peers(), 5);

	// one of the connection should have been removed
	TEST_EQUAL(has_peer(p, ep("10.0.0.1", 8080))
		+ has_peer(p, ep("10.0.0.2", 8080))
		+ has_peer(p, ep("10.0.0.3", 8080))
		+ has_peer(p, ep("10.0.0.4", 8080))
		+ has_peer(p, ep("10.0.0.5", 8080))
		+ has_peer(p, ep("10.0.0.6", 8080))
		, 5);
}

// a flood of addresses spread over one IPv6 /56 must only evict its own
// older entries, never peers from other prefixes
TORRENT_TEST(ipv6_prefix_flood)
{
	torrent_state st = init_state();
	st.max_peerlist_size = 5;
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("2001:db8:1::1", 8080));
	TEST_CHECK(peer1);
	// the /56 adjacent to the flood prefix
	torrent_peer* peer2 = add_peer(p, st, ep("2001:db8:ffff:100::1", 8080));
	TEST_CHECK(peer2);
	torrent_peer* peer3 = add_peer(p, st, ep("10.0.0.1", 8080));
	TEST_CHECK(peer3);
	TEST_EQUAL(p.num_peers(), 3);

	torrent_peer* newest = nullptr;
	torrent_peer* previous = nullptr;
	for (int i = 1; i <= 20; ++i)
	{
		previous = newest;
		// one address per /64 within the /56
		newest = p.add_peer(
			ep(("2001:db8:ffff:" + std::to_string(i) + "::1").c_str(), 8080), {}, {}, &st);
		TEST_CHECK(newest);
		TEST_CHECK(p.num_peers() <= 5);
		st.erased.clear();
	}

	TEST_EQUAL(p.num_peers(), 5);
	TEST_CHECK(has_peer(p, ep("2001:db8:1::1", 8080)));
	TEST_CHECK(has_peer(p, ep("2001:db8:ffff:100::1", 8080)));
	TEST_CHECK(has_peer(p, ep("10.0.0.1", 8080)));
	TEST_EQUAL(int(peer1->duplicate_prefix), 0);
	TEST_EQUAL(int(peer2->duplicate_prefix), 0);
	TEST_EQUAL(int(peer3->duplicate_prefix), 0);

	// only the two newest flood entries survive, and the older of them is
	// the preferred eviction candidate
	TEST_CHECK(has_peer(p, ep("2001:db8:ffff:19::1", 8080)));
	TEST_CHECK(has_peer(p, ep("2001:db8:ffff:20::1", 8080)));
	if (has_peer(p, ep("2001:db8:ffff:19::1", 8080)))
		TEST_EQUAL(int(previous->duplicate_prefix), 1);
	TEST_EQUAL(int(newest->duplicate_prefix), 0);
}

// a connected entry counts newer arrivals in its prefix but is never
// evicted by them
TORRENT_TEST(ipv6_prefix_connected)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("2001:db8::1", 8080));
	TEST_CHECK(peer1);
	connect_peer(p, t, st);
	TEST_CHECK(peer1->connection);

	for (int i = 1; i <= torrent_peer::max_duplicate_prefix + 2; ++i)
	{
		TEST_CHECK(
			p.add_peer(ep(("2001:db8:0:" + std::to_string(i) + "::1").c_str(), 8080), {}, {}, &st));
		TEST_CHECK(p.has_peer(peer1));
		TEST_EQUAL(
			int(peer1->duplicate_prefix), std::min(i, int(torrent_peer::max_duplicate_prefix)));
		st.erased.clear();
	}
	TEST_EQUAL(p.num_peers(), torrent_peer::max_duplicate_prefix + 2);
}

// peers added through incoming connections count against their prefix too
TORRENT_TEST(ipv6_prefix_incoming)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("2001:db8::1", 8080));
	TEST_CHECK(peer1);
	torrent_peer* peer2 = add_peer(p, st, ep("2001:db8:0:1::1", 8080));
	TEST_CHECK(peer2);
	TEST_EQUAL(int(peer1->duplicate_prefix), 1);
	TEST_EQUAL(int(peer2->duplicate_prefix), 0);

	auto con_in = std::make_shared<mock_peer_connection>(&t, false, ep("2001:db8:0:2::1", 3561));
	con_in->set_local_ep(ep("2001:db8:cafe::1", 3000));
	TEST_CHECK(p.new_connection(*con_in, 0, &st));
	TEST_EQUAL(con_in->was_disconnected(), false);
	TEST_EQUAL(p.num_peers(), 3);
	TEST_EQUAL(st.erased.size(), 0);
	TEST_EQUAL(int(peer1->duplicate_prefix), 2);
	TEST_EQUAL(int(peer2->duplicate_prefix), 1);
	torrent_peer const* peer3 = con_in->peer_info_struct();
	TEST_CHECK(peer3);
	if (peer3)
		TEST_EQUAL(int(peer3->duplicate_prefix), 0);
}

// among otherwise equal peers, those without duplicates in their prefix are
// preferred as connect candidates
TORRENT_TEST(ipv6_prefix_connect_candidates)
{
	torrent_state st = init_state();
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	// not local, since local peers are always ranked first
	TEST_CHECK(add_peer(p, st, ep("1.2.3.4", 8080)));
	TEST_CHECK(add_peer(p, st, ep("2001:db8:1::1", 8080)));
	TEST_CHECK(add_peer(p, st, ep("2001:db8:2::1", 8080)));

	// twice as many as the prefix can hold
	int const flood = 2 * (torrent_peer::max_duplicate_prefix + 1);
	for (int i = 1; i <= flood; ++i)
	{
		TEST_CHECK(p.add_peer(
			ep(("2001:db8:ffff:" + std::to_string(i) + "::1").c_str(), 8080), {}, {}, &st));
		st.erased.clear();
	}
	// the flood prefix is capped
	TEST_EQUAL(p.num_peers(), 3 + torrent_peer::max_duplicate_prefix + 1);
	std::array<unsigned char, 7> const flood_prefix{{0x20, 0x01, 0x0d, 0xb8, 0xff, 0xff, 0x00}};

	auto const in_flood = [&flood_prefix](torrent_peer const* tp) {
		return (tp->address_type() == aux::peer_address_type::ipv6)
			&& std::equal(flood_prefix.begin(),
				flood_prefix.end(),
				static_cast<ipv6_peer const*>(tp)->addr.begin());
	};

	// the three legitimate peers are picked before any entry with
	// duplicates. The newest flood entry has none and ranks equal to them
	int legit = 0;
	for (int i = 0; i < 4; ++i)
	{
		torrent_peer* tp = p.connect_one_peer(0, &st);
		TEST_CHECK(tp);
		if (!tp)
			break;
		if (i < 3)
			TEST_EQUAL(int(tp->duplicate_prefix), 0);
		if (!in_flood(tp))
			++legit;
		t.connect_to_peer(tp);
	}
	TEST_EQUAL(legit, 3);
}

// one /56 holds at most max_duplicate_prefix + 1 unconnected entries. The
// oldest is erased by each newer arrival once the cap is reached, so a long
// flood can't take over the list
TORRENT_TEST(ipv6_prefix_cap)
{
	torrent_state st = init_state();
	int const cap = torrent_peer::max_duplicate_prefix + 1;
	// well above what the list ever reaches, so the prefix cap is the only
	// thing limiting it
	st.max_peerlist_size = 2 * cap;
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	int const flood = 4 * cap;
	std::array<char, 64> buf;
	for (int i = 0; i < flood; ++i)
	{
		std::snprintf(buf.data(), buf.size(), "2001:db8:ffff:%x::1", unsigned(i));
		TEST_CHECK(p.add_peer(ep(buf.data(), 8080), {}, {}, &st));
		TEST_EQUAL(p.num_peers(), std::min(i + 1, cap));
		TEST_EQUAL(int(st.erased.size()), i < cap ? 0 : 1);
		st.erased.clear();
	}
	TEST_CHECK(!has_peer(p, ep("2001:db8:ffff:0::1", 8080)));
	for (int i = flood - cap; i < flood; ++i)
	{
		std::snprintf(buf.data(), buf.size(), "2001:db8:ffff:%x::1", unsigned(i));
		TEST_CHECK(has_peer(p, ep(buf.data(), 8080)));
	}

	// a peer in the adjacent /56 is unaffected
	torrent_peer* legit = add_peer(p, st, ep("2001:db8:ffff:100::1", 8080));
	TEST_CHECK(legit);
	TEST_EQUAL(p.num_peers(), cap + 1);
	TEST_EQUAL(int(legit->duplicate_prefix), 0);
	std::snprintf(buf.data(), buf.size(), "2001:db8:ffff:%x::1", unsigned(flood));
	TEST_CHECK(p.add_peer(ep(buf.data(), 8080), {}, {}, &st));
	TEST_EQUAL(p.num_peers(), cap + 1);
	TEST_EQUAL(int(legit->duplicate_prefix), 0);
}

TORRENT_TEST(peer_info_comparison)
{
	peer_address_compare cmp;
	ipv4_peer const ip_low(ep("1.1.1.1", 6888), true, {});
	ipv4_peer const ip_high(ep("100.1.1.1", 6888), true, {});
	TEST_CHECK(cmp(&ip_low, &ip_high));
	TEST_CHECK(!cmp(&ip_high, &ip_low));
	TEST_CHECK(!cmp(&ip_high, &ip_high));
	TEST_CHECK(!cmp(&ip_low, &ip_low));

	TEST_CHECK(!cmp(&ip_low, addr("1.1.1.1")));
	TEST_CHECK(cmp(&ip_low, addr("1.1.1.2")));
	TEST_CHECK(cmp(&ip_low, addr("100.1.1.1")));

	TEST_CHECK(!cmp(addr("1.1.1.1"), &ip_low));
	TEST_CHECK(cmp(addr("1.1.1.0"), &ip_low));
	TEST_CHECK(!cmp( addr("100.1.1.1"), &ip_low));

#if TORRENT_USE_I2P
	i2p_peer const i2p_low(sha256_hash("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"), {}, true, {});
	i2p_peer const i2p_high(sha256_hash("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"), {}, true, {});

	// noremal IPs always sort before i2p addresses
	TEST_CHECK(cmp(&ip_low, &i2p_high));
	TEST_CHECK(cmp(&ip_low, &i2p_low));
	TEST_CHECK(cmp(&ip_high, &i2p_high));
	TEST_CHECK(cmp(&ip_high, &i2p_low));

	// i2p addresses always sort after noremal IPs
	TEST_CHECK(!cmp(&i2p_high, &ip_low));
	TEST_CHECK(!cmp(&i2p_low, &ip_low));
	TEST_CHECK(!cmp(&i2p_high, &ip_high));
	TEST_CHECK(!cmp(&i2p_low, &ip_high));

	// noremal IPs always sort before i2p addresses
	TEST_CHECK(cmp(addr4("1.1.1.1"), &i2p_high));
	TEST_CHECK(cmp(addr4("1.1.1.1"), &i2p_low));
	TEST_CHECK(cmp(addr4("100.1.1.1"), &i2p_high));
	TEST_CHECK(cmp(addr4("100.1.1.1"), &i2p_low));

	// i2p addresses always sort after noremal IPs
	TEST_CHECK(!cmp(&i2p_high, addr4("1.1.1.1")));
	TEST_CHECK(!cmp(&i2p_low, addr4("1.1.1.1")));
	TEST_CHECK(!cmp(&i2p_high, addr4("100.1.1.1")));
	TEST_CHECK(!cmp(&i2p_low, addr4("100.1.1.1")));

	// internal i2p sorting
	TEST_CHECK(cmp(&i2p_low, &i2p_high));
	TEST_CHECK(!cmp(&i2p_high, &i2p_low));
	TEST_CHECK(!cmp(&i2p_high, &i2p_high));
	TEST_CHECK(!cmp(&i2p_low, &i2p_low));

	auto const h = [](char const c) { return sha256_hash(std::string(32, c)); };
	auto const h_aab = sha256_hash(std::string(31, 'a') + "b");
	auto const h_zzy = sha256_hash(std::string(31, 'z') + "y");

	TEST_CHECK(cmp(&i2p_low, h('z')));
	TEST_CHECK(!cmp(&i2p_high, h('a')));
	TEST_CHECK(!cmp(&i2p_high, h('z')));
	TEST_CHECK(!cmp(&i2p_low, h('a')));
	TEST_CHECK(cmp(&i2p_low, h_aab));

	TEST_CHECK(cmp(h('a'), &i2p_high));
	TEST_CHECK(!cmp(h('z'), &i2p_low));
	TEST_CHECK(!cmp(h('z'), &i2p_high));
	TEST_CHECK(cmp(h_zzy, &i2p_high));
	TEST_CHECK(!cmp(h('a'), &i2p_low));
#endif
}

#if TORRENT_USE_I2P
TORRENT_TEST(peer_info_set_i2p_destination)
{
	peer_info p;
	TORRENT_ASSERT(!(p.flags & peer_info::i2p_socket));
	p.set_i2p_destination(sha256_hash("................................"));

	TORRENT_ASSERT(p.i2p_destination() == sha256_hash("................................"));
	TORRENT_ASSERT(p.flags & peer_info::i2p_socket);
}
#endif

TORRENT_TEST(clear_peers)
{
	torrent_state st = init_state();
	st.max_peerlist_size = 5;
	mock_torrent t(&st);
	peer_list p(allocator);
	t.m_p = &p;

	torrent_peer* peer1 = add_peer(p, st, ep("10.0.0.1", 8080));
	TEST_CHECK(peer1);
	p.set_seed(peer1, true);

	torrent_peer* peer2 = add_peer(p, st, ep("10.0.0.2", 8080));
	TEST_CHECK(peer2);

	torrent_peer* peer3 = add_peer(p, st, ep("10.0.0.3", 8080));
	TEST_CHECK(peer3);

	p.connect_one_peer(1, &st);

	TEST_EQUAL(p.num_peers(), 3);
	TEST_EQUAL(p.num_candidate_cache(), 2);
	TEST_EQUAL(p.num_connect_candidates(), 3);
	TEST_EQUAL(p.num_seeds(), 1);

	p.clear();
	TEST_EQUAL(p.num_peers(), 0);
	TEST_EQUAL(p.num_candidate_cache(), 0);
	TEST_EQUAL(p.num_connect_candidates(), 0);
	TEST_EQUAL(p.num_seeds(), 0);
}

// TODO: test erasing peers
// TODO: test update_peer_port with allow_multiple_connections_per_ip and without
// TODO: test add i2p peers
// TODO: test allow_i2p_mixed
// TODO: test insert_peer failing with all error conditions
// TODO: test IPv6
// TODO: test connect_to_peer() failing
// TODO: test connection_closed
// TODO: connect candidates recalculation when incrementing failcount
