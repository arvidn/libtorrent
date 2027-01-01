/*

Copyright (c) 2020-2021, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_RTC_SIGNALING_HPP_INCLUDED
#define TORRENT_RTC_SIGNALING_HPP_INCLUDED

#include "libtorrent/config.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/peer_id.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/aux_/deadline_timer.hpp"
#include "libtorrent/aux_/listen_socket_handle.hpp"
#include "libtorrent/address.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/functional/hash.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <vector>
#include <chrono>
#include <unordered_map>

namespace rtc {
	class PeerConnection;
	class DataChannel;
}

namespace libtorrent {

struct alert_manager;
struct torrent;

namespace aux {

struct rtc_stream_init;
struct session_interface;

// WebTorrent uses a single listen socket, both for tracker connections and
// for the ICE agent of peer connections. Prefers one with internet access
TORRENT_EXTRA_EXPORT listen_socket_handle webtorrent_listen_socket(session_interface const& ses);

// returns the address WebTorrent sockets are bound to, or the unspecified
// address if they are left unbound. They are only bound when the user
// restricted listen_interfaces, binding to one of the sockets the session
// opens for each interface would just make some trackers and peers
// unreachable
TORRENT_EXTRA_EXPORT address webtorrent_bind_address(listen_socket_handle const& ls);

constexpr int RTC_OFFER_ID_LEN = 20;
constexpr std::size_t RTC_MAX_SDP_SIZE = 64 * 1024;
constexpr std::size_t RTC_MAX_MESSAGE_SIZE = 2 * RTC_MAX_SDP_SIZE;

using rtc_offer_id = std::array<char, RTC_OFFER_ID_LEN>;

struct rtc_answer
{
	rtc_offer_id offer_id;
	peer_id pid;
	std::string sdp; // session description in SDP format
};

struct rtc_offer
{
	rtc_offer_id id;
	peer_id pid;
	std::string sdp; // session description in SDP format
	std::function<void(peer_id const& pid, rtc_answer const& answer)> answer_callback;
};

// This class handles client signaling for WebRTC DataChannels
struct TORRENT_EXTRA_EXPORT rtc_signaling final : std::enable_shared_from_this<rtc_signaling>
{
	using offers_handler = std::function<void(error_code const&, std::vector<rtc_offer> const&)>;
	using rtc_stream_handler = std::function<void(rtc_stream_init, sha1_hash const&)>;

	rtc_signaling(io_context& ioc, std::weak_ptr<torrent> t, rtc_stream_handler handler);
	~rtc_signaling();
	rtc_signaling& operator=(rtc_signaling const&) = delete;
	rtc_signaling(rtc_signaling const&) = delete;
	rtc_signaling& operator=(rtc_signaling&&) noexcept = delete;
	rtc_signaling(rtc_signaling&&) noexcept = delete;

	void close();
	// info_hash is the one the offers are exchanged under, the peer
	// handshake must use the same one. It's passed on to the stream handler
	// rather than resolved to a protocol version here, the torrent's info
	// hashes may change when it receives metadata
	void generate_offers(int count, sha1_hash const& info_hash, offers_handler handler);
	void process_offer(rtc_offer const& offer, sha1_hash const& info_hash);
	void process_answer(rtc_answer const& answer);

#ifndef TORRENT_DISABLE_LOGGING
	bool should_log() const;
	void debug_log(const char* fmt, ...) const noexcept TORRENT_FORMAT(2,3);
#endif

private:
	using description_handler = std::function<void(error_code const&, std::string const& description)>;

	struct offer_batch
	{
		offer_batch(int count, offers_handler handler);

		void add(error_code const& ec, rtc_offer offer);
		void abort();
		bool is_complete() const;

	private:
		int m_count;
		offers_handler m_handler;
		std::vector<rtc_offer> m_offers;
	};

	struct connection
	{
		explicit connection(io_context& ioc) : timer(ioc) {}

		std::shared_ptr<rtc::PeerConnection> peer_connection;
		std::shared_ptr<rtc::DataChannel> data_channel;
		std::optional<peer_id> pid;
		sha1_hash info_hash;
		bool incoming = false;

		// set on an outgoing connection until its local offer has been
		// reported to the batch
		std::shared_ptr<offer_batch> batch;

		deadline_timer timer;
	};

	rtc_offer_id generate_offer_id() const;

	connection& create_connection(torrent const& t,
		rtc_offer_id const& offer_id,
		sha1_hash const& info_hash,
		description_handler handler);
	void on_generated_offer(error_code const& ec, rtc_offer offer);
	void on_generated_answer(error_code const& ec, rtc_answer answer, rtc_offer offer);
	void on_data_channel(error_code const& ec, rtc_offer_id offer_id, std::shared_ptr<rtc::DataChannel> dc);

	io_context& m_io_context;
	// signaling outlives the torrent while connection timers and
	// libdatachannel callbacks are pending
	std::weak_ptr<torrent> m_torrent;
	rtc_stream_handler m_rtc_stream_handler;

	std::unordered_map<rtc_offer_id, connection, boost::hash<rtc_offer_id>> m_connections;
	int m_num_incoming_connections = 0;
	std::queue<rtc_offer_id> m_queue;
};

}
}

#endif
