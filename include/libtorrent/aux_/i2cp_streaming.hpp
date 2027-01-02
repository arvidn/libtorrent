/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_STREAMING_HPP
#define TORRENT_I2CP_STREAMING_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/span.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

// The I2P streaming protocol. It provides reliable byte streams on top of the
// datagrams of an I2CP session. Nothing in here depends on sockets or on the
// clock.
namespace libtorrent::aux::i2cp {

// i2pd uses 60000 and values near 65535, Java uses 61000
constexpr int min_choke_delay = 60000;

struct TORRENT_EXTRA_EXPORT packet
{
	enum : int
	{
		syn = 1,
		close = 2,
		reset = 4,
		signed_packet = 8,
		from_included = 32,
		delay_included = 64,
		max_size = 128,
		no_ack = 1024
	};
	std::uint32_t to = 0;
	std::uint32_t from = 0;
	std::uint32_t sequence = 0;
	std::uint32_t ack = 0;
	std::vector<std::uint32_t> nacks;
	int flags = 0;
	// Only used with the delay_included flag. The number of milliseconds an ACK
	// for this packet may take, or a request to stop sending, if it's
	// min_choke_delay or more.
	int delay = 0;
	int mtu = 0;
	// The packet does not own these. In a parsed packet, they refer to the
	// buffer it was parsed from. sender is empty or a valid destination.
	span<char const> sender;
	span<char const> payload;

	std::vector<char> encode(identity const& local, destination const& peer) const;

	// ``peer`` is the destination of the remote end of the stream. It's empty
	// when that's not known yet, for the first packet of an incoming stream.
	static std::optional<packet> parse(
		span<char const> data, destination const& local, span<char const> peer);
};

// a contiguous FIFO buffer
struct TORRENT_EXTRA_EXPORT byte_queue
{
	byte_queue() = default;
	byte_queue(byte_queue&&) = default;
	// This swaps, because the debug mode of libstdc++ still reports the old
	// capacity after moving into a vector.
	byte_queue& operator=(byte_queue&& rhs) noexcept;
	std::size_t size() const { return m_buffer.size() - m_consumed; }
	bool empty() const { return size() == 0; }
	std::size_t capacity() const { return m_buffer.capacity(); }
	span<char const> data() const;
	void append(span<char const> bytes);
	void pop_front(std::size_t bytes);

private:
	std::vector<char> m_buffer;
	// the number of bytes at the front of m_buffer that aren't used anymore
	std::size_t m_consumed = 0;
};

// The state of one stream. All times are in milliseconds, of a monotonic clock.
struct TORRENT_EXTRA_EXPORT stream
{
	using tick = std::int64_t;
	stream(std::uint32_t id, tick now);
	void receive(packet const& p, tick now);
	// Replaces the content of ``out`` with the packets to send now. Their
	// payload refers to this stream and is valid until the next change to
	// this stream.
	void poll(tick now, std::vector<packet>& out);
	std::size_t write(span<char const> data);
	// what has been written is still sent, but nothing more is received
	void close();
	bool connected() const { return m_peer && !m_flight.count(0) && m_next > 0; }
	// closed, and the peer has received everything
	bool flushed() const { return m_sent_close && m_flight.empty(); }
	// the memory held for data the peer hasn't acknowledged
	std::size_t send_buffer_size() const { return m_output.capacity(); }
	bool dead() const { return m_dead; }
	bool eof() const { return m_eof; }
	std::uint32_t peer_id() const { return m_peer; }

	// received bytes, for the user of the stream to consume
	byte_queue input;

private:
	// A packet that hasn't been acknowledged. Each retry gets fresh ACK fields.
	struct sent
	{
		int flags = 0;
		// the payload, in the stream of bytes we send
		std::int64_t offset = 0;
		std::ptrdiff_t size = 0;
		tick time = 0;
		tick timeout = 0;
		int tries = 1;
		bool missing = false;
		// timed out, but not sent again yet
		bool lost = false;
	};
	// a packet received ahead of a missing one
	struct early
	{
		std::vector<char> data;
		bool close;
	};
	packet make_packet(std::uint32_t seq, sent const& item) const;
	tick base_timeout() const;
	tick max_timeout() const;
	tick backoff(sent const& item) const;
	tick timeout(sent const& item) const
	{
		return std::max(item.timeout ? item.timeout : m_timeout, backoff(item));
	}
	void acknowledge(packet const& p, tick now);
	void deliver(span<char const> data, bool close);
	std::map<std::uint32_t, sent> m_flight;
	std::map<std::uint32_t, early> m_early;
	span<char const> unsent() const;

	// Bytes stay in here until they are acknowledged. m_output_start is the
	// offset of the first one, m_output_sent of the first unsent one.
	byte_queue m_output;
	std::int64_t m_output_start = 0;
	std::int64_t m_output_sent = 0;
	std::uint32_t m_id;
	std::uint32_t m_peer = 0;
	std::uint32_t m_next = 0;
	std::uint32_t m_expected = 0;
	std::uint32_t m_recovery = 0;
	// The standard streaming MTU leaves room for I2P tunnel overhead.
	std::ptrdiff_t m_mtu = 1812;
	// Start with a small burst. Cap growth well below the 255 NACK wire limit.
	static constexpr int max_window = 128;
	double m_window = 6;
	double m_threshold = max_window;
	double m_peak = max_window;
	tick m_shrunk = 0;
	tick m_rtt = 0;
	tick m_variance = 0;
	// when the last packet that gave us a measurement was sent
	tick m_sampled = 0;
	// Allow for tunnel setup before we have a round trip measurement.
	static constexpr tick initial_timeout = 7000;
	tick m_timeout = initial_timeout;
	tick m_received;
	// the last time a packet was acknowledged
	tick m_progress = 0;
	tick m_sent;
	tick m_ack = 0;
	// If the peer asked us to stop sending, the time to try one packet. It may
	// have asked us to resume in a packet that was lost.
	tick m_choked = 0;
	// m_next when we were choked
	std::uint32_t m_choke_end = 0;
	int m_pending = 0;
	// During silence only probe the front of the window. Once an ACK
	// advances, refill the rest without waiting for each packet to time out.
	bool m_probe = false;
	bool m_closing = false;
	bool m_sent_close = false;
	bool m_eof = false;
	bool m_dead = false;
	bool m_full = false;
	// the delay to include in packets, or -1 for none
	int m_delay = -1;
	// Once the peer has been choked, it takes an explicit delay to unchoke it.
	// Not mentioning one leaves a Java peer choked. Do so until this time.
	tick m_unchoke_end = 0;
};
}
#endif

#endif // TORRENT_I2CP_STREAMING_HPP
