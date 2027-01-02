/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_session.hpp"
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/i2p_stream.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace libtorrent::aux {
namespace {
std::int64_t now_ms() { return total_milliseconds(steady_clock::now().time_since_epoch()); }

// the I2CP protocol number of the streaming protocol
constexpr int streaming_protocol = 6;

// If this many messages are waiting for the router, no stream may send. That
// leaves room for a full window and control messages.
constexpr std::size_t send_queue_low = 512;
constexpr std::size_t send_queue_limit = 1024;

// Give the router one extra second to deliver its 15 second lookup result.
constexpr int lookup_timeout = 16000;

// How long an incoming stream may take to be confirmed. That's a round trip, or
// more if packets are lost.
constexpr int accept_timeout = 180000;

// The peer may need to hear again that we received everything.
constexpr int linger_timeout = 60000;

// how long to try to deliver what was written to a stream before closing it
constexpr int flush_timeout = 300000;
// If closed streams hold more than this, drop the ones that closed first.
constexpr std::size_t max_closing_bytes = 16 * 1024 * 1024;
}

struct i2cp_channel
{
	i2cp_channel(io_context& context, std::uint32_t id)
		: ios(context)
		, state(id, now_ms())
		, local_id(id)
	{}

	std::size_t read_some(boost::asio::mutable_buffer b, error_code& ec)
	{
		auto& input = state.input;
		if (error)
			ec = error;
		else if (!b.size())
			ec.clear();
		else if (input.empty() && state.eof())
			ec = boost::asio::error::eof;
		else if (input.empty())
			ec = boost::asio::error::would_block;
		else
		{
			auto const size = std::min(input.size(), b.size());
			std::memcpy(b.data(), input.data().data(), size);
			input.pop_front(size);
			ec.clear();
			return size;
		}
		return 0;
	}

	std::size_t write_some(boost::asio::const_buffer b, error_code& ec)
	{
		if (error)
		{
			ec = error;
			return 0;
		}
		if (!b.size())
		{
			ec.clear();
			return 0;
		}
		auto const n = state.write({static_cast<char const*>(b.data()), std::ptrdiff_t(b.size())});
		if (!n && b.size())
			ec = boost::asio::error::would_block;
		else
			ec.clear();
		return n;
	}

	void complete(error_code ec = {})
	{
		// A moved-from std::function may still contain its target.
		if (connect_handler && (ec || state.connected()))
			post(ios, [h = std::exchange(connect_handler, {}), ec] { h(ec); });
		if (reader)
		{
			error_code e = ec;
			auto const n = e ? 0 : read_some(read_buffer, e);
			if (e != boost::asio::error::would_block)
				post(ios, [h = std::exchange(reader, {}), e, n] { h(e, n); });
		}
		if (writer)
		{
			error_code e = ec;
			auto const n = e ? 0 : write_some(write_buffer, e);
			if (e != boost::asio::error::would_block)
				post(ios, [h = std::exchange(writer, {}), e, n] { h(e, n); });
		}
	}

	io_context& ios;
	i2cp::stream state;
	std::uint32_t local_id;
	// in base64
	std::string destination;
	// The same destination in binary form. It's all zeros if it's not one we
	// can connect to.
	i2cp::destination peer{};
	int local_port = 0;
	int remote_port = 0;
	bool accepting = false;
	std::int64_t expires = 0;
	bool lingering = false;
	error_code error;
	i2cp_session::open_handler connect_handler;
	i2cp_stream::handler reader, writer;
	boost::asio::mutable_buffer read_buffer;
	boost::asio::const_buffer write_buffer;
};

i2cp_session::i2cp_session(io_context& ios)
	: m_ios(ios)
	, m_socket(ios)
	, m_resolver(ios)
	, m_timer(ios)
	, m_endpoint(i2cp::encode_destination(m_keys.dest()))
{}

void i2cp_session::open(
	std::string const& host, int port, i2p_session_options const& o, open_handler h)
{
	m_open = std::move(h);
	i2cp::options settings{{"inbound.quantity", std::to_string(o.m_inbound_quantity)},
		{"outbound.quantity", std::to_string(o.m_outbound_quantity)},
		{"inbound.length", std::to_string(o.m_inbound_length)},
		{"outbound.length", std::to_string(o.m_outbound_length)},
		{"inbound.lengthVariance", std::to_string(o.m_inbound_length_variance)},
		{"outbound.lengthVariance", std::to_string(o.m_outbound_length_variance)}};
	// Tunnel construction can take much longer than a host lookup.
	m_deadline = now_ms() + 90000;
	arm_timer();
	ADD_OUTSTANDING_ASYNC("i2cp_session::on_resolve");
	m_resolver.async_resolve(host,
		to_string(port).data(),
		[this, self = shared_from_this(), opts = std::move(settings)](
			error_code const& ec, tcp::resolver::results_type const& ips) mutable {
			COMPLETE_ASYNC("i2cp_session::on_resolve");
			if (m_stopped)
				return;
			if (ec || ips.empty())
				return fail(ec ? ec : error_code(boost::asio::error::host_not_found));
			connect(ips.begin()->endpoint(), std::move(opts));
		});
}

void i2cp_session::connect(tcp::endpoint const& router, i2cp::options settings)
{
	auto on_open = [this, self = shared_from_this()](error_code const& ec) {
		if (m_stopped)
			return;
		if (ec)
			return fail(ec);
		m_ready = true;
		// the lookups made so far
		for (auto& l : m_lookups)
			l.second.deadline = now_ms() + lookup_timeout;
		if (!m_queue.empty())
			write();
		receive();
		std::exchange(m_open, {})(ec);
	};
	auto on_handshake = [this, self = shared_from_this(), opts = std::move(settings), on_open](
							error_code const& ec) {
		if (m_stopped)
			return;
		if (ec)
			return fail(ec);
		m_socket.async_new_session(m_keys, opts, on_open);
	};
	ADD_OUTSTANDING_ASYNC("i2cp_session::on_connect");
	m_socket.next_layer().async_connect(router,
		[this, self = shared_from_this(), hn = std::move(on_handshake)](
			error_code const& ec) mutable {
			COMPLETE_ASYNC("i2cp_session::on_connect");
			if (m_stopped)
				return;
			if (ec)
				return fail(ec);
			m_socket.async_handshake(std::move(hn));
		});
}

void i2cp_session::close()
{
	if (m_stopped)
		return;
	m_socket.close();
	fail(boost::asio::error::operation_aborted);
}

void i2cp_session::fail(error_code const& ec)
{
	if (m_stopped)
		return;
	m_stopped = true;
	m_ready = false;
	incoming = {};
	m_timer.cancel();
	m_resolver.cancel();
	error_code ignored;
	m_socket.next_layer().close(ignored);
	if (m_open)
		post(m_ios, [h = std::exchange(m_open, {}), ec] { h(ec); });
	for (auto& l : m_lookups)
		post(m_ios, [h = std::move(l.second.handler), ec] { h(ec, nullptr); });
	m_lookups.clear();
	for (auto& c : m_channels)
	{
		c.second->error = ec;
		c.second->complete(ec);
	}
	m_channels.clear();
}

void i2cp_session::send(i2cp::client_message msg)
{
	if (m_stopped)
		return;
	m_queue.push_back(std::move(msg));
	if (m_ready && m_queue.size() == 1)
		write();
}

void i2cp_session::write()
{
	m_socket.async_send_msg(
		m_queue.front(), [this, self = shared_from_this()](error_code const& ec) {
			if (m_stopped)
				return;
			if (ec)
				return fail(ec);
			m_queue.pop_front();
			if (!m_queue.empty())
				write();
		});
}

void i2cp_session::receive()
{
	m_socket.async_receive_msg(
		[this, self = shared_from_this()](error_code const& ec, i2cp::router_message msg) {
			if (m_stopped)
				return;
			if (ec)
				return fail(ec);
			std::visit([this](auto& m) { this->on_message(m); }, msg);
			if (!m_stopped)
				receive();
		});
}

void i2cp_session::on_message(i2cp::lease_request& msg)
{
	if (m_queue.size() > send_queue_limit)
		return fail(boost::asio::error::no_buffer_space);
	send(std::move(msg.new_leases));
}

void i2cp_session::on_message(i2cp::host_reply const& msg)
{
	auto const i = m_lookups.find(msg.request);
	if (i == m_lookups.end())
		return;
	std::string result;
	error_code ec = boost::asio::error::host_not_found;
	if (msg.found)
	{
		auto const& hash = i->second.hash;
		if (!i2cp::valid_destination(msg.dest))
			ec = i2p_error::invalid_key;
		else if (hash.is_all_zeros() || hasher256(msg.dest).final() == hash)
			result = i2cp::encode_destination(msg.dest);
	}
	post(m_ios, [h = std::move(i->second.handler), dest = std::move(result), ec] {
		if (dest.empty())
			h(ec, nullptr);
		else
			h({}, dest.c_str());
	});
	m_lookups.erase(i);
}

void i2cp_session::lookup(std::string name, lookup_handler h)
{
	// Bound outstanding callbacks and leave queue space for lease renewals.
	if (m_stopped || name.empty() || name.size() > 255 || !is_valid_i2p_name(name)
		|| m_lookups.size() >= 256 || m_queue.size() > send_queue_limit)
	{
		post(m_ios,
			[handler = std::move(h)] { handler(boost::asio::error::host_not_found, nullptr); });
		return;
	}
	auto const hash = parse_b32_i2p(name);
	i2cp::host_lookup msg;
	msg.request = ++m_request;
	msg.timeout = 15000;
	if (hash)
		msg.name = *hash;
	else
		msg.name = std::move(name);
	// While the session is being opened, the lookup waits for that.
	m_lookups.emplace(msg.request,
		lookup_request{std::move(h),
			(m_ready ? now_ms() : m_deadline) + lookup_timeout,
			hash.value_or(sha256_hash{})});
	arm_timer();
	send(std::move(msg));
}

std::shared_ptr<i2cp_channel> i2cp_session::make_channel()
{
	std::uint32_t id;
	do
	{
		id = random(0x7ffffffe) + 1;
	}
	while (m_channels.count(id));
	return std::make_shared<i2cp_channel>(m_ios, id);
}

std::shared_ptr<i2cp_channel> i2cp_session::accept_channel(
	i2cp::packet const& syn, i2cp::incoming_datagram const& msg)
{
	int pending = 0;
	for (auto const& entry : m_channels)
	{
		auto const& other = entry.second;
		if (other->accepting)
			++pending;
		// a retransmission
		if (other->state.peer_id() == syn.from && syn.sender == span<char const>(other->peer))
			return other;
	}
	// Bound memory held by peers that never finish the handshake.
	if (pending >= 32)
		return {};
	auto c = make_channel();
	std::copy(syn.sender.begin(), syn.sender.end(), c->peer.begin());
	c->destination = i2cp::encode_destination(c->peer);
	c->local_port = msg.to_port;
	c->remote_port = msg.from_port;
	c->accepting = true;
	c->expires = now_ms() + accept_timeout;
	m_channels.emplace(c->local_id, c);
	arm_timer();
	return c;
}

void i2cp_session::on_message(i2cp::incoming_datagram const& msg)
{
	// the other protocols have their own packet formats
	if (msg.protocol != streaming_protocol || msg.payload.size() < 4)
		return;
	char const* ptr = msg.payload.data();
	auto const to = read_uint32(ptr);
	std::shared_ptr<i2cp_channel> c;
	if (to)
	{
		auto const i = m_channels.find(to);
		if (i == m_channels.end())
			return;
		c = i->second;
	}
	auto const p = i2cp::packet::parse(
		msg.payload, m_keys.dest(), c ? span<char const>(c->peer) : span<char const>{});
	if (!p)
		return;
	if (!c)
	{
		if (!(p->flags & i2cp::packet::syn) || !incoming)
			return;
		c = accept_channel(*p, msg);
		if (!c)
			return;
	}
	c->state.receive(*p, now_ms());
	poll(*c);
	if (c->accepting && c->state.connected() && !c->state.dead())
	{
		c->accepting = false;
		c->expires = 0;
		post(m_ios, [self = shared_from_this(), c] {
			if (self->incoming)
				self->incoming(i2cp_stream(self, c));
		});
	}
}

void i2cp_session::poll(i2cp_channel& c)
{
	if (m_stopped || c.error)
		return;
	// A stalled router must exert backpressure on all streams.
	if (m_queue.size() < send_queue_low)
	{
		c.state.poll(now_ms(), m_packets);
		for (auto const& p : m_packets)
			send(i2cp::outgoing_datagram{c.peer,
				c.local_port,
				c.remote_port,
				streaming_protocol,
				m_socket.date() + 60000,
				p.encode(m_keys, c.peer)});
	}
	if (c.state.dead())
		c.error = boost::asio::error::connection_reset;
	c.complete(c.error);
}

void i2cp_session::tick()
{
	auto const now = now_ms();
	if (!m_ready && now >= m_deadline)
		return fail(boost::asio::error::timed_out);
	for (auto i = m_lookups.begin(); i != m_lookups.end();)
	{
		if (i->second.deadline > now)
		{
			++i;
			continue;
		}
		post(m_ios,
			[h = std::move(i->second.handler)] { h(boost::asio::error::timed_out, nullptr); });
		i = m_lookups.erase(i);
	}
	std::size_t closing = 0;
	auto const drop = [&](auto const i) {
		// the user may still have the channel
		i->second->state = i2cp::stream(i->second->local_id, now);
		return m_channels.erase(i);
	};
	for (auto i = m_channels.begin(); i != m_channels.end();)
	{
		auto& c = *i->second;
		poll(c);
		if (c.expires && !c.lingering && c.state.flushed())
		{
			c.lingering = true;
			c.expires = now + linger_timeout;
		}
		if (c.error || (c.expires && now >= c.expires))
		{
			i = drop(i);
			continue;
		}
		if (c.expires)
			closing += c.state.send_buffer_size();
		++i;
	}
	while (closing > max_closing_bytes)
	{
		auto const age = [](auto const& entry) {
			auto const& c = *entry.second;
			return c.expires && c.state.send_buffer_size()
				? c.expires
				: std::numeric_limits<std::int64_t>::max();
		};
		auto const oldest = std::min_element(m_channels.begin(),
			m_channels.end(),
			[&](auto const& a, auto const& b) { return age(a) < age(b); });
		closing -= oldest->second->state.send_buffer_size();
		drop(oldest);
	}
	if (!m_ready || !m_channels.empty() || !m_lookups.empty())
		arm_timer();
}

void i2cp_session::arm_timer()
{
	// A ready session with no channels or lookups only needs socket reads.
	if (m_timer_armed || m_stopped)
		return;
	m_timer_armed = true;
	// Keep delayed ACKs responsive without a timer per stream.
	m_timer.expires_after(milliseconds(50));
	ADD_OUTSTANDING_ASYNC("i2cp_session::on_tick");
	m_timer.async_wait([this, self = shared_from_this()](error_code ec) {
		COMPLETE_ASYNC("i2cp_session::on_tick");
		m_timer_armed = false;
		if (!ec && !m_stopped)
			tick();
	});
}

i2cp_stream::i2cp_stream(std::shared_ptr<i2cp_session> session, string_view dest)
	: m_session(std::move(session))
	, m_channel(m_session->make_channel())
{
	m_channel->destination = dest;
	try
	{
		auto const peer = base64decode_i2p(dest);
		if (i2cp::valid_destination(peer))
			std::copy(peer.begin(), peer.end(), m_channel->peer.begin());
	}
	catch (system_error const&)
	{
		// async_connect() reports it
	}
}
i2cp_stream::i2cp_stream(
	std::shared_ptr<i2cp_session> session, std::shared_ptr<i2cp_channel> channel)
	: m_session(std::move(session))
	, m_channel(std::move(channel))
{}
i2cp_stream::~i2cp_stream() { close(); }
std::string const& i2cp_stream::destination() const { return m_channel->destination; }
std::string const& i2cp_stream::local_i2p_endpoint() const { return m_session->endpoint(); }
tcp::endpoint i2cp_stream::local_endpoint(error_code& ec) const
{
	return m_session->m_socket.next_layer().local_endpoint(ec);
}
std::size_t i2cp_stream::available() const { return m_channel->state.input.size(); }
std::size_t i2cp_stream::send_buffer_size() const { return m_channel->state.send_buffer_size(); }
bool i2cp_stream::is_open() const
{
	return m_channel && !m_channel->error && !m_channel->expires && m_channel->state.connected();
}

void i2cp_stream::async_connect(tcp::endpoint const&, i2cp_session::open_handler h)
{
	auto& c = *m_channel;
	if (c.connect_handler)
		return post(c.ios,
			[handler = std::move(h)] { handler(boost::asio::error::operation_not_supported); });
	c.connect_handler = std::move(h);
	if (!i2cp::valid_destination(c.peer))
	{
		c.error = i2p_error::invalid_key;
		return c.complete(c.error);
	}
	if (!m_session->ready() || c.expires)
	{
		c.error = boost::asio::error::not_connected;
		return c.complete(c.error);
	}
	m_session->m_channels.emplace(c.local_id, m_channel);
	m_session->arm_timer();
	m_session->poll(c);
}

void i2cp_stream::cancel() { m_channel->complete(boost::asio::error::operation_aborted); }
void i2cp_stream::close()
{
	if (!m_channel || m_channel->expires)
		return;
	cancel();
	m_channel->expires = now_ms() + flush_timeout;
	m_channel->state.close();
	if (m_channel->state.connected())
		m_session->poll(*m_channel);
	else
		m_channel->error = boost::asio::error::operation_aborted;
}

error_code i2cp_stream::status() const
{
	if (is_open())
		return {};
	return m_channel->error ? m_channel->error : error_code(boost::asio::error::not_connected);
}

void i2cp_stream::start_read(boost::asio::mutable_buffer b, handler h)
{
	error_code ec = status();
	if (!ec && m_channel->reader)
		ec = boost::asio::error::operation_not_supported;
	if (ec)
		return post(m_channel->ios, [handler = std::move(h), ec] { handler(ec, 0); });
	m_channel->reader = std::move(h);
	m_channel->read_buffer = b;
	m_channel->complete();
}
void i2cp_stream::start_write(boost::asio::const_buffer b, handler h)
{
	error_code ec = status();
	if (!ec && m_channel->writer)
		ec = boost::asio::error::operation_not_supported;
	if (ec)
		return post(m_channel->ios, [handler = std::move(h), ec] { handler(ec, 0); });
	m_channel->writer = std::move(h);
	m_channel->write_buffer = b;
	m_channel->complete();
	m_session->poll(*m_channel);
}
std::size_t i2cp_stream::read_buffer(boost::asio::mutable_buffer b, error_code& ec)
{
	ec = status();
	return ec ? 0 : m_channel->read_some(b, ec);
}
std::size_t i2cp_stream::write_buffer(boost::asio::const_buffer b, error_code& ec)
{
	ec = status();
	if (ec)
		return 0;
	auto const n = m_channel->write_some(b, ec);
	m_session->poll(*m_channel);
	return n;
}
}
#endif
