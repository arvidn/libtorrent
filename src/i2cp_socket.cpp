/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_socket.hpp"
#include "libtorrent/aux_/byteswap.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/time.hpp"
#include "libtorrent/gzip.hpp"
#include "libtorrent/i2p_stream.hpp" // for i2p_error
#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/crc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"
#include <algorithm>
#include <cstring>
#include <iterator>

namespace libtorrent::aux {
using namespace i2cp;
namespace {
enum message_type : std::uint8_t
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
	host_lookup_message = 38,
	host_reply_message = 39,
	create_lease_set2 = 41
};

enum session_status_t : std::uint8_t
{
	status_destroyed = 0,
	status_created = 1,
	status_updated = 2,
	status_invalid = 3,
	status_refused = 4
};

constexpr std::uint32_t max_frame_size = 65536;
constexpr int frame_header_size = 5;
constexpr int session_id_size = 2;

// LeaseSet2 allows at most 16 tunnels
constexpr int max_leases = 16;
constexpr int lease_entry_size = 44;

// the gzip header, the length fields of a stored block and the gzip trailer
constexpr int gzip_header_size = 15;
constexpr int gzip_trailer_size = 8;

// Leaves room for options and NACKs above the 4 KiB payload limit of a
// streaming packet.
constexpr int max_datagram_size = 8192;

std::uint64_t monotonic_ms()
{
	return std::uint64_t(total_milliseconds(steady_clock::now().time_since_epoch()));
}

void append_bytes(std::vector<char>& out, span<char const> bytes)
{
	out.insert(out.end(), bytes.begin(), bytes.end());
}

// a string with a one byte length prefix
void append_string(std::vector<char>& out, std::string const& str)
{
	TORRENT_ASSERT(str.size() <= 0xff);
	auto ptr = std::back_inserter(out);
	write_uint8(str.size(), ptr);
	append_bytes(out, str);
}

// the io_bytes functions are big endian, gzip isn't
std::uint16_t little_endian(std::uint16_t const v) { return std::uint16_t(v << 8 | v >> 8); }

template <typename OutIt>
void write_gzip_trailer(span<char const> payload, OutIt& ptr)
{
	boost::crc_32_type crc;
	crc.process_bytes(payload.data(), std::size_t(payload.size()));
	write_uint32(swap_byteorder(std::uint32_t(crc.checksum())), ptr);
	write_uint32(swap_byteorder(std::uint32_t(payload.size())), ptr);
}

void append_session_config(
	identity const& keys, options settings, std::uint64_t date, std::vector<char>& out)
{
	settings["i2cp.fastReceive"] = "true";
	settings["i2cp.leaseSetEncType"] = "4";
	settings["i2cp.leaseSetType"] = "3";
	settings["i2cp.messageReliability"] = "none";
	std::size_t mapping_size = 0;
	for (auto const& entry : settings)
		mapping_size += entry.first.size() + entry.second.size() + 4;
	TORRENT_ASSERT(mapping_size <= 0xffff);

	auto const start = std::ptrdiff_t(out.size());
	auto ptr = std::back_inserter(out);
	append_bytes(out, keys.dest());
	write_uint16(mapping_size, ptr);
	for (auto const& entry : settings)
	{
		append_string(out, entry.first);
		out.push_back('=');
		append_string(out, entry.second);
		out.push_back(';');
	}
	write_uint64(date, ptr);
	append_bytes(out, keys.sign(span<char const>(out).subspan(start)));
}

void append_lease_set(identity const& keys, lease_set const& ls, std::vector<char>& out)
{
	std::uint32_t latest = 0;
	for (auto const& l : ls.leases)
		latest = std::max(latest, l.expires);

	auto const start = std::ptrdiff_t(out.size());
	auto ptr = std::back_inserter(out);
	auto const write_key = [&](std::array<char, 32> const& key) {
		// one X25519 key
		write_uint8(1, ptr);
		write_uint16(4, ptr);
		write_uint16(key.size(), ptr);
		append_bytes(out, key);
	};

	// The database entry type is covered by the signature
	write_uint8(3, ptr);
	append_bytes(out, keys.dest());
	write_uint32(ls.published, ptr);
	write_uint16(latest - ls.published, ptr);
	// flags and an empty mapping
	write_uint32(0, ptr);
	write_key(keys.encryption_public_key());
	write_uint8(ls.leases.size(), ptr);
	for (auto const& l : ls.leases)
	{
		append_bytes(out, l.tunnel);
		write_uint32(l.expires, ptr);
	}
	append_bytes(out, keys.sign(span<char const>(out).subspan(start)));
	// the private key is only for the router, it's not published
	write_key(keys.encryption_private_key());
}
}

i2cp_socket::i2cp_socket(io_context& ios)
	: m_socket(ios)
{}

std::uint64_t i2cp_socket::date() const { return m_date_offset + monotonic_ms(); }

void i2cp_socket::async_handshake(handler h)
{
	TORRENT_ASSERT(m_state == state_t::handshake);
	m_send_buffer.assign(1 + frame_header_size, 0);
	// selects the I2CP protocol
	m_send_buffer[0] = '*';
	append_string(m_send_buffer, "0.9.65");
	char* ptr = m_send_buffer.data() + 1;
	write_uint32(m_send_buffer.size() - 1 - frame_header_size, ptr);
	write_uint8(get_date, ptr);

	async_write_frame({{boost::asio::buffer(m_send_buffer)}},
		[this, hn = std::move(h)](error_code const& ec) mutable {
			if (ec)
				return hn(ec);
			async_read_frame([this, hn2 = std::move(hn)](error_code e) {
				if (!e)
					parse(e);
				hn2(e);
			});
		});
}

void i2cp_socket::async_new_session(identity const& keys, options const& settings, handler h)
{
	TORRENT_ASSERT(m_state == state_t::synchronized);
	m_state = state_t::creating;
	m_keys = &keys;
	m_send_buffer.assign(frame_header_size, 0);
	m_send_buffer.back() = create_session;
	append_session_config(keys, settings, date(), m_send_buffer);
	async_write_frame(finish_frame(), [this, hn = std::move(h)](error_code const& ec) mutable {
		if (ec)
			return hn(ec);
		await_leases(std::move(hn));
	});
}

void i2cp_socket::await_leases(handler h)
{
	async_receive_msg(
		[this, hn = std::move(h)](error_code const& ec, router_message const& msg) mutable {
			if (ec)
				return hn(ec);
			if (auto const* request = std::get_if<lease_request>(&msg))
				return async_send_msg(request->new_leases, std::move(hn));
			await_leases(std::move(hn));
		});
}

void i2cp_socket::close()
{
	error_code ec;
	if (m_state == state_t::created && !m_writing)
	{
		std::array<char, frame_header_size + session_id_size> msg;
		char* ptr = msg.data();
		write_uint32(session_id_size, ptr);
		write_uint8(destroy_session, ptr);
		std::copy(m_session_id.begin(), m_session_id.end(), ptr);
		m_socket.non_blocking(true, ec);
		if (!ec)
			m_socket.write_some(boost::asio::buffer(msg), ec);
	}
	// windows resets a connection that is closed with a read outstanding, and
	// the router may then never see the message
	m_socket.cancel(ec);
	m_socket.close(ec);
}

void i2cp_socket::allocate_frame(error_code& ec)
{
	char const* ptr = m_frame_header.data();
	std::uint32_t const size = read_uint32(ptr);
	if (size > max_frame_size)
		ec = boost::asio::error::message_size;
	else
		m_receive_buffer.resize(size);
}

std::optional<router_message> i2cp_socket::parse(error_code& ec)
{
	span<char const> const body = m_receive_buffer;
	char const* ptr = body.data();
	switch (std::uint8_t(m_frame_header[4]))
	{
		case disconnect:
			ec = boost::asio::error::connection_reset;
			return {};
		case set_date: {
			// the date is followed by an optional version string
			if (body.size() < 8 || (body.size() > 8 && body.size() != 9 + std::uint8_t(body[8])))
				break;
			auto const new_date = read_uint64(ptr);
			if (new_date / 1000 > 0xffffffff)
				break;
			m_date_offset = new_date - monotonic_ms();
			if (m_state == state_t::handshake)
				m_state = state_t::synchronized;
			return {};
		}
		case session_status: {
			if (m_state < state_t::creating || body.size() != session_id_size + 1)
				break;
			auto const status = std::uint8_t(body[session_id_size]);
			if (status == status_refused || status == status_invalid)
			{
				ec = i2p_error::i2p_error;
				return {};
			}
			if (status == status_destroyed)
			{
				ec = boost::asio::error::connection_reset;
				return {};
			}
			if (status == status_created && m_state == state_t::creating)
			{
				std::copy_n(ptr, session_id_size, m_session_id.begin());
				m_state = state_t::created;
				return {};
			}
			if (status == status_updated && m_state == state_t::created
				&& std::equal(m_session_id.begin(), m_session_id.end(), ptr))
				return {};
			break;
		}
		default:
			return parse_session_message(ec);
	}
	ec = i2p_error::parse_failed;
	return {};
}

// the messages that start with a session ID
std::optional<router_message> i2cp_socket::parse_session_message(error_code& ec)
{
	span<char const> body = m_receive_buffer;
	if (m_state != state_t::created || body.size() < session_id_size
		|| !std::equal(m_session_id.begin(), m_session_id.end(), body.begin()))
	{
		ec = i2p_error::parse_failed;
		return {};
	}
	body = body.subspan(session_id_size);
	char const* ptr = body.data();
	switch (std::uint8_t(m_frame_header[4]))
	{
		case request_variable_lease_set:
			return parse_lease_request(body, ec);
		case message_payload:
			// the message ID and the size of the message
			if (body.size() < 8)
				break;
			ptr += 4;
			if (read_uint32(ptr) != std::uint32_t(body.size() - 8))
				break;
			return parse_datagram(body.subspan(8));
		case host_reply_message: {
			if (body.size() < 5)
				break;
			host_reply ret;
			ret.request = read_uint32(ptr);
			ret.found = read_uint8(ptr) == 0;
			ret.dest = body.subspan(5);
			return ret;
		}
		case message_status:
			if (body.size() != 13)
				break;
			return {};
		default:
			break;
	}
	ec = i2p_error::parse_failed;
	return {};
}

std::optional<router_message> i2cp_socket::parse_lease_request(
	span<char const> const body, error_code& ec)
{
	ec = i2p_error::parse_failed;
	if (body.empty())
		return {};
	char const* ptr = body.data();
	int const count = read_uint8(ptr);
	if (count == 0 || count > max_leases || body.size() != 1 + count * lease_entry_size)
		return {};

	lease_request ret;
	// routers ignore a lease set that isn't newer than the previous one
	ret.new_leases.published = std::max(std::uint32_t(date() / 1000), m_published + 1);
	ret.new_leases.leases.resize(std::size_t(count));
	std::uint64_t latest = 0;
	for (auto& l : ret.new_leases.leases)
	{
		std::copy_n(ptr, l.tunnel.size(), l.tunnel.begin());
		ptr += l.tunnel.size();
		std::uint64_t const expires = read_uint64(ptr) / 1000;
		if (expires > 0xffffffff)
			return {};
		l.expires = std::uint32_t(expires);
		// std::max() here crashes the MSVC 2026 compiler in release builds
		if (expires > latest)
			latest = expires;
	}
	// the lease set has a 16 bit field for the time until it expires
	if (latest <= ret.new_leases.published || latest - ret.new_leases.published > 0xffff)
		return {};
	m_published = ret.new_leases.published;
	ec.clear();
	return ret;
}

// Datagrams come from other peers, an invalid one is ignored.
std::optional<router_message> i2cp_socket::parse_datagram(span<char const> const message)
{
	// a gzip stream without optional header fields
	if (message.size() < 18 || message[3] != 0)
		return {};
	auto const trailer = message.last(gzip_trailer_size);
	error_code ec;
	inflate_gzip(message.first(message.size() - trailer.size()), m_datagram, max_datagram_size, ec);
	if (ec || m_datagram.empty())
		return {};
	std::array<char, gzip_trailer_size> expected;
	char* out = expected.data();
	write_gzip_trailer(m_datagram, out);
	if (!std::equal(expected.begin(), expected.end(), trailer.begin()))
		return {};

	incoming_datagram ret;
	// I2P puts the ports in the time field and the protocol in the OS field
	char const* ptr = message.data() + 4;
	ret.from_port = read_uint16(ptr);
	ret.to_port = read_uint16(ptr);
	ptr += 1;
	ret.protocol = read_uint8(ptr);
	ret.payload = m_datagram;
	return ret;
}

void i2cp_socket::begin_message(std::uint8_t const type)
{
	m_send_buffer.assign(frame_header_size, 0);
	m_send_buffer.back() = char(type);
	append_bytes(m_send_buffer, m_session_id);
}

i2cp_socket::frame_buffers i2cp_socket::finish_frame(
	span<char const> const payload, int const trailer_size)
{
	char* ptr = m_send_buffer.data();
	write_uint32(m_send_buffer.size() - frame_header_size + std::size_t(payload.size()), ptr);
	auto const header_size = m_send_buffer.size() - std::size_t(trailer_size);
	return {{boost::asio::buffer(m_send_buffer.data(), header_size),
		boost::asio::buffer(payload.data(), std::size_t(payload.size())),
		boost::asio::buffer(m_send_buffer.data() + header_size, std::size_t(trailer_size))}};
}

i2cp_socket::frame_buffers i2cp_socket::encode(outgoing_datagram const& msg)
{
	TORRENT_ASSERT(msg.payload.size() <= 0xffff);
	auto const size = std::uint16_t(msg.payload.size());
	begin_message(send_message_expires);
	append_bytes(m_send_buffer, msg.to);
	auto ptr = std::back_inserter(m_send_buffer);
	write_uint32(gzip_header_size + size + gzip_trailer_size, ptr);

	// A gzip stream with a single, stored, block. I2P puts the ports in the
	// time field and the protocol in the OS field.
	write_uint32(0x1f8b0800u, ptr);
	write_uint16(msg.from_port, ptr);
	write_uint16(msg.to_port, ptr);
	write_uint8(0, ptr);
	write_uint8(msg.protocol, ptr);
	write_uint8(1, ptr);
	write_uint16(little_endian(size), ptr);
	write_uint16(little_endian(std::uint16_t(~size)), ptr);

	write_gzip_trailer(msg.payload, ptr);
	// the nonce, which asks for no status message
	write_uint32(0, ptr);
	write_uint64(msg.expires, ptr);
	return finish_frame(msg.payload, gzip_trailer_size + 12);
}

i2cp_socket::frame_buffers i2cp_socket::encode(host_lookup const& msg)
{
	begin_message(host_lookup_message);
	auto ptr = std::back_inserter(m_send_buffer);
	write_uint32(msg.request, ptr);
	write_uint32(msg.timeout, ptr);
	if (auto const* hash = std::get_if<sha256_hash>(&msg.name))
	{
		write_uint8(0, ptr);
		append_bytes(m_send_buffer, *hash);
	}
	else
	{
		write_uint8(1, ptr);
		append_string(m_send_buffer, std::get<std::string>(msg.name));
	}
	return finish_frame();
}

i2cp_socket::frame_buffers i2cp_socket::encode(lease_set const& msg)
{
	begin_message(create_lease_set2);
	append_lease_set(*m_keys, msg, m_send_buffer);
	return finish_frame();
}
}
#endif
