/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_session.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/i2p_stream.hpp"
#include <cstring>
#include <utility>

namespace libtorrent::aux {
using i2cp::integer;
using i2cp::read;
namespace {
enum message_type : int
{
	create_session = 1,
	destroy_session = 3,
	session_status = 20,
	message_status = 22,
	disconnect = 30,
	message_payload = 31,
	get_date = 32,
	set_date = 33,
	send_message_expires = 36,
	request_variable_lease_set = 37,
	host_lookup = 38,
	host_reply = 39,
	create_lease_set2 = 41
};

std::int64_t now_ms() { return total_milliseconds(steady_clock::now().time_since_epoch()); }
}

// Anchor router dates to elapsed time so local clock changes cannot invalidate
// signed data. Stream and lookup deadlines always use the monotonic clock.
std::uint64_t i2cp_session::date() const { return m_date_offset + std::uint64_t(now_ms()); }

struct i2cp_channel
{
	i2cp_channel(io_context& context, std::uint32_t id, std::string dest)
		: ios(context)
		, state(id, now_ms())
		, local_id(id)
		, destination(std::move(dest))
	{
		if (is_valid_i2p_destination(destination))
		{
			auto const raw = base64decode_i2p(destination);
			peer.assign(raw.begin(), raw.end());
		}
	}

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
			if (size)
				std::memcpy(b.data(), input.data(), size);
			input.erase(0, size);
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
		auto const n = state.write({static_cast<char const*>(b.data()), b.size()});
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
	std::string destination;
	std::string peer;
	int local_port = 0;
	int remote_port = 0;
	bool accepting = false;
	std::int64_t expires = 0;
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
	, m_endpoint(i2cp::encode_destination(m_keys.destination))
{}

void i2cp_session::open(
	std::string const& host, int port, i2p_session_options const& o, open_handler h)
{
	m_open = std::move(h);
	m_options = {{"inbound.quantity", std::to_string(o.m_inbound_quantity)},
		{"outbound.quantity", std::to_string(o.m_outbound_quantity)},
		{"inbound.length", std::to_string(o.m_inbound_length)},
		{"outbound.length", std::to_string(o.m_outbound_length)},
		{"inbound.lengthVariance", std::to_string(o.m_inbound_length_variance)},
		{"outbound.lengthVariance", std::to_string(o.m_outbound_length_variance)}};
	// Tunnel construction can take much longer than a host lookup.
	m_deadline = now_ms() + 90000;
	arm_timer();
	m_resolver.async_resolve(host,
		to_string(port).data(),
		[this, self = shared_from_this()](error_code ec, tcp::resolver::results_type ips) {
			if (m_stopped)
				return;
			if (ec || ips.empty())
				return fail(ec ? ec : error_code(boost::asio::error::host_not_found));
			m_socket.async_connect(ips.begin()->endpoint(), [this, self](error_code e) {
				if (m_stopped)
					return;
				if (e)
					return fail(e);
				m_queue.emplace_back(1, '*');
				write();
				send(get_date,
					"\x06"
					"0.9.65");
				read_header();
			});
		});
}

void i2cp_session::close()
{
	if (m_stopped)
		return;
	// DestroySession is best effort. Never interleave it with a pending write.
	if (!m_id.empty() && m_queue.empty())
	{
		error_code ignored;
		m_socket.non_blocking(true, ignored);
		if (!ignored)
			m_socket.write_some(
				boost::asio::buffer(integer(2, 4) + integer(destroy_session, 1) + m_id), ignored);
	}
	fail(boost::asio::error::operation_aborted);
}

void i2cp_session::fail(error_code ec)
{
	if (m_stopped)
		return;
	m_stopped = true;
	m_ready = false;
	incoming = {};
	m_timer.cancel();
	m_resolver.cancel();
	error_code ignored;
	m_socket.close(ignored);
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

void i2cp_session::send(int type, std::string body)
{
	if (m_stopped)
		return;
	m_queue.push_back(integer(body.size(), 4) + integer(unsigned(type), 1) + body);
	if (m_queue.size() == 1)
		write();
}

void i2cp_session::write()
{
	async_write(m_socket,
		boost::asio::buffer(m_queue.front()),
		[this, self = shared_from_this()](error_code ec, std::size_t) {
			if (m_stopped)
				return;
			if (ec)
				return fail(ec);
			m_queue.pop_front();
			if (!m_queue.empty())
				write();
		});
}

void i2cp_session::read_header()
{
	async_read(m_socket,
		boost::asio::buffer(m_header),
		[this, self = shared_from_this()](error_code ec, std::size_t) {
			if (m_stopped)
				return;
			if (ec)
				return fail(ec);
			auto const size = read({m_header.data(), 4});
			// Reject oversized frames before allocating a router-controlled buffer.
			if (size > 65536)
				return fail(boost::asio::error::message_size);
			m_body.resize(std::size_t(size));
			async_read(
				m_socket, boost::asio::buffer(m_body), [this, self](error_code e, std::size_t) {
					if (m_stopped)
						return;
					if (e)
						return fail(e);
					if (!handle(std::uint8_t(m_header[4]), m_body))
						return fail(i2p_error::parse_failed);
					if (!m_stopped)
						read_header();
				});
		});
}

bool i2cp_session::handle(int type, string_view data)
{
	if (type == disconnect)
	{
		fail(boost::asio::error::connection_reset);
		return true;
	}
	if (type == set_date)
	{
		if (data.size() < 8 || (data.size() > 8 && data.size() != 9u + std::uint8_t(data[8])))
			return false;
		m_date_offset = read(data.substr(0, 8)) - std::uint64_t(now_ms());
		if (m_creating)
			return true;
		m_creating = true;
		send(create_session, m_keys.session_config(m_options, date()));
		return true;
	}
	if (type == session_status)
	{
		if (!m_creating || data.size() != 3)
			return false;
		if (data[2] == 4)
		{
			fail(i2p_error::i2p_error);
			return true;
		}
		if (data[2] == 2)
			return data.substr(0, 2) == m_id;
		if (data[2] != 1 || !m_id.empty())
			return false;
		m_id = std::string(data.substr(0, 2));
		return true;
	}
	if (m_id.empty() || data.size() < 2 || data.substr(0, 2) != m_id)
		return false;
	switch (type)
	{
		case request_variable_lease_set: {
			auto const ls = m_keys.lease_set(data, std::uint32_t(date() / 1000));
			if (ls.empty() || m_queue.size() > 1024)
				return false;
			send(create_lease_set2, m_id + ls);
			if (!m_ready)
			{
				m_ready = true;
				post(m_ios, [self = shared_from_this(), h = std::exchange(m_open, {})] {
					h(self->ready() ? error_code{}
									: error_code(boost::asio::error::operation_aborted));
				});
			}
			break;
		}
		case message_payload:
			if (data.size() < 10 || read(data.substr(6, 4)) != data.size() - 10)
				return false;
			payload(data.substr(10));
			break;
		case host_reply: {
			if (data.size() < 7)
				return false;
			auto const i = m_lookups.find(std::uint32_t(read(data.substr(2, 4))));
			if (i == m_lookups.end())
				break;
			auto const dest = data.substr(7);
			std::string result;
			error_code ec = boost::asio::error::host_not_found;
			if (!data[6] && !i2cp::valid_destination(dest))
				ec = i2p_error::invalid_key;
			else if (!data[6])
			{
				result = i2cp::encode_destination(std::string(dest));
				if (!i->second.hash.empty()
					&& i2p_destination_hash(result).to_string() != i->second.hash)
					result.clear();
			}
			post(m_ios, [h = std::move(i->second.handler), result, ec] {
				if (result.empty())
					h(ec, nullptr);
				else
					h({}, result.c_str());
			});
			m_lookups.erase(i);
			break;
		}
		case message_status:
			return data.size() == 15;
		default:
			return false;
	}
	return true;
}

void i2cp_session::lookup(std::string name, lookup_handler h)
{
	// Bound outstanding callbacks and leave queue space for lease renewals.
	if (!m_ready || name.empty() || name.size() > 255 || !is_valid_i2p_name(name)
		|| m_lookups.size() >= 256 || m_queue.size() > 1024)
	{
		post(m_ios,
			[handler = std::move(h)] { handler(boost::asio::error::host_not_found, nullptr); });
		return;
	}
	auto const hash = parse_b32_i2p(name);
	auto const target =
		hash ? integer(0, 1) + hash->to_string() : integer(1, 1) + integer(name.size(), 1) + name;
	++m_request;
	// Give the router one extra second to deliver its 15 second lookup result.
	m_lookups.emplace(m_request,
		lookup_request{std::move(h), now_ms() + 16000, hash ? hash->to_string() : std::string{}});
	arm_timer();
	send(host_lookup, m_id + integer(m_request, 4) + integer(15000, 4) + target);
}

std::shared_ptr<i2cp_channel> i2cp_session::make_channel(std::string dest)
{
	std::uint32_t id;
	do
	{
		id = random(0x7ffffffe) + 1;
	}
	while (m_channels.count(id));
	return std::make_shared<i2cp_channel>(m_ios, id, std::move(dest));
}

void i2cp_session::payload(string_view data)
{
	// Protocol 6 is streaming. Other I2CP protocols have independent payload formats.
	if (!m_ready || data.size() < 10 || data[9] != 6)
		return;
	std::vector<char> buffer;
	if (!i2cp::inflate(data, buffer) || buffer.size() < 22)
		return;
	string_view const wire(buffer.data(), buffer.size());
	auto const to = std::uint32_t(read(wire.substr(0, 4)));
	auto const i = m_channels.find(to);
	if (to && i == m_channels.end())
		return;
	std::shared_ptr<i2cp_channel> c = to ? i->second : nullptr;
	i2cp::packet p;
	if (!i2cp::packet::decode(
			wire, p, m_keys.destination, c ? string_view(c->peer) : string_view{}))
		return;
	if (!to)
	{
		if (!(p.flags & i2cp::packet::syn) || !incoming)
			return;
		int pending = 0;
		for (auto const& entry : m_channels)
		{
			auto const& other = entry.second;
			if (other->accepting)
				++pending;
			if (other->state.peer_id() == p.from && other->peer == p.sender)
			{
				c = other;
				break;
			}
		}
		if (!c)
		{
			// Bound memory held by peers that never finish the handshake.
			if (pending >= 32)
				return;
			c = make_channel(i2cp::encode_destination(p.sender));
			c->local_port = int(read(data.substr(6, 2)));
			c->remote_port = int(read(data.substr(4, 2)));
			c->accepting = true;
			c->expires = now_ms() + 60000;
			m_channels.emplace(c->local_id, c);
			arm_timer();
		}
	}
	c->state.receive(std::move(p), now_ms());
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
	// A stalled router must exert backpressure on all streams. Leave
	// room for one full window and control traffic.
	if (m_queue.size() < 512)
	{
		for (auto const& p : c.state.poll(now_ms()))
		{
			auto const body = i2cp::gzip(p.encode(m_keys, c.peer), c.local_port, c.remote_port, 6);
			send(send_message_expires,
				m_id + c.peer + integer(body.size(), 4) + body + integer(0, 4)
					+ integer(date() + 60000, 8));
		}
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
	for (auto i = m_channels.begin(); i != m_channels.end();)
	{
		auto& c = *i->second;
		poll(c);
		if (c.error || (c.expires && (now >= c.expires || c.state.finished())))
			i = m_channels.erase(i);
		else
			++i;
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
	m_timer.async_wait([this, self = shared_from_this()](error_code ec) {
		m_timer_armed = false;
		if (!ec && !m_stopped)
			tick();
	});
}

i2cp_stream::i2cp_stream(std::shared_ptr<i2cp_session> session, string_view dest)
	: m_session(std::move(session))
	, m_channel(m_session->make_channel(std::string(dest)))
{}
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
	return m_session->m_socket.local_endpoint(ec);
}
std::size_t i2cp_stream::available() const { return m_channel->state.input.size(); }
bool i2cp_stream::is_open() const
{
	return m_channel && !m_channel->error && !m_channel->expires && m_channel->state.connected();
}

void i2cp_stream::async_connect(tcp::endpoint const&, i2cp_session::open_handler h)
{
	auto& c = *m_channel;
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
	m_channel->expires = now_ms() + 60000;
	m_channel->state.close();
	if (m_channel->state.connected())
		m_session->poll(*m_channel);
	else
		m_channel->error = boost::asio::error::operation_aborted;
}

void i2cp_stream::start_read(boost::asio::mutable_buffer b, handler h)
{
	if (m_channel->reader)
		return post(m_channel->ios,
			[handler = std::move(h)] { handler(boost::asio::error::operation_not_supported, 0); });
	m_channel->reader = std::move(h);
	m_channel->read_buffer = b;
	m_channel->complete(is_open() ? error_code{} : error_code(boost::asio::error::not_connected));
}
void i2cp_stream::start_write(boost::asio::const_buffer b, handler h)
{
	if (m_channel->writer)
		return post(m_channel->ios,
			[handler = std::move(h)] { handler(boost::asio::error::operation_not_supported, 0); });
	m_channel->writer = std::move(h);
	m_channel->write_buffer = b;
	m_channel->complete(is_open() ? error_code{} : error_code(boost::asio::error::not_connected));
	if (is_open())
		m_session->poll(*m_channel);
}
std::size_t i2cp_stream::read_buffer(boost::asio::mutable_buffer b, error_code& ec)
{
	if (!is_open())
	{
		ec = boost::asio::error::not_connected;
		return 0;
	}
	return m_channel->read_some(b, ec);
}
std::size_t i2cp_stream::write_buffer(boost::asio::const_buffer b, error_code& ec)
{
	if (!is_open())
	{
		ec = boost::asio::error::not_connected;
		return 0;
	}
	auto const n = m_channel->write_some(b, ec);
	m_session->poll(*m_channel);
	return n;
}
}
#endif
