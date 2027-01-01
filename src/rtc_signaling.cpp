/*

Copyright (c) 2020-2021, Alden Torres
Copyright (c) 2020-2021, Arvid Norberg
Copyright (c) 2020-2021, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_RTC

#include "libtorrent/alert.hpp"
#include "libtorrent/aux_/alert_manager.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/aux_/rtc_signaling.hpp"
#include "libtorrent/aux_/rtc_stream.hpp"
#include "libtorrent/aux_/session_interface.hpp"
#include "libtorrent/aux_/ip_helpers.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <rtc/rtc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <cstdarg>
#include <utility>
#include <sstream>
#include <mutex>

// Enable this to pass libdatachannel log to the last created session
#define DEBUG_RTC 0

namespace libtorrent {
namespace aux {

namespace errc = boost::system::errc;

namespace {

template <class T> std::weak_ptr<T> make_weak_ptr(std::shared_ptr<T> ptr) { return ptr; }

#if DEBUG_RTC
class rtc_log_appender
{
public:
	// write() is called from libdatachannel's background threads; the lock
	// is held for its whole body (not just the m_ses read) so unset_session()
	// can't clear the pointer out from under an in-flight write(), which
	// would otherwise race with the session being destroyed right after
	// keyed on the signaling object, the torrent (and its session) may
	// already be gone when it's destroyed
	void set_session(aux::session_interface* ses, void const* owner)
	{
		std::lock_guard<std::mutex> l(m_mutex);
		m_ses = ses;
		m_owner = owner;
	}

	void unset_session(void const* owner)
	{
		std::lock_guard<std::mutex> l(m_mutex);
		if (m_owner == owner)
			m_ses = nullptr;
	}

	void write(rtc::LogLevel level, rtc::string message)
	{
		std::lock_guard<std::mutex> l(m_mutex);
		if (!m_ses) return;

		auto &alerts = m_ses->alerts();
		if (!alerts.should_post<log_alert>()) return;

		using ::operator<<;
		std::ostringstream ss;
		ss << "libdatachannel: ";
		ss << level  << " " << message;
		alerts.emplace_alert<log_alert>(ss.str().c_str());
	}

private:
	std::mutex m_mutex;
	aux::session_interface* m_ses = nullptr;
	void const* m_owner = nullptr;
};

static rtc_log_appender appender;
#endif

}

listen_socket_handle webtorrent_listen_socket(session_interface const& ses)
{
	// explicit listen_interfaces IPs are only marked local by the "l"
	// suffix, but loopback and link-local addresses never reach the internet
	auto const local = [](listen_socket_handle const& s) {
		address const addr = s.get_local_endpoint().address();
		return s.is_local_network() || is_loopback(addr) || is_link_local(addr);
	};

	// RTC is disabled for SSL torrents
	listen_socket_handle ret;
	ses.for_each_listen_socket([&](listen_socket_handle const& s) {
		if (s.is_ssl())
			return;
		if (!ret || (local(ret) && !local(s)))
			ret = s;
	});
	return ret;
}

address webtorrent_bind_address(listen_socket_handle const& ls)
{
	if (!ls || ls.expanded_from_unspecified())
		return {};
	return ls.get_local_endpoint().address();
}

rtc_signaling::rtc_signaling(io_context& ioc, std::weak_ptr<torrent> t, rtc_stream_handler handler)
	: m_io_context(ioc)
	, m_torrent(std::move(t))
	, m_rtc_stream_handler(std::move(handler))
{
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling created");
#endif

	static std::once_flag flag;
#if DEBUG_RTC
	std::call_once(flag, [this]() {
		if (auto const t = m_torrent.lock())
			appender.set_session(&t->session(), this);

		using namespace std::placeholders;
		rtc::InitLogger(rtc::LogLevel::Debug
				, std::bind(&rtc_log_appender::write, &appender, _1, _2));
	});
#else
	std::call_once(flag, []() {
		rtc::InitLogger(rtc::LogLevel::None, nullptr);
	});
#endif
}

rtc_signaling::~rtc_signaling()
{
	// not close(), the offer handlers may refer to objects already destroyed
	m_connections.clear();

#if DEBUG_RTC
	appender.unset_session(this);
#endif
}

void rtc_signaling::close()
{
	// collected first since the handlers may re-enter
	std::vector<std::shared_ptr<offer_batch>> batches;
	for (auto& c : m_connections)
	{
		if (c.second.batch)
			batches.push_back(std::move(c.second.batch));
	}
	m_connections.clear();
	m_num_incoming_connections = 0;

	for (auto const& b : batches)
		b->abort();
}

rtc_offer_id rtc_signaling::generate_offer_id() const
{
	rtc_offer_id id;
	aux::random_bytes({id.data(), int(id.size())});
	return id;
}

void rtc_signaling::generate_offers(int count, sha1_hash const& info_hash, offers_handler handler)
{
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling generating %d offers", count);
#endif
	auto const t = m_torrent.lock();
	if (!t)
	{
		handler(boost::asio::error::operation_aborted, {});
		return;
	}
	if (!webtorrent_listen_socket(t->session()))
	{
		handler(errc::make_error_code(errc::address_not_available), {});
		return;
	}
	auto const batch = std::make_shared<offer_batch>(count, std::move(handler));
	while (count--)
	{
		rtc_offer_id offer_id = generate_offer_id();
		peer_id const pid = t->pid();

		auto& conn = create_connection(*t,
			offer_id,
			info_hash,
			[weak_this = weak_from_this(), offer_id, pid](error_code const& ec, std::string sdp) {
				auto self = weak_this.lock();
				if (!self)
					return;

				auto& io_context = self->m_io_context;
				rtc_offer offer{std::move(offer_id), std::move(pid), std::move(sdp), {}};
				post(io_context,
					std::bind(
						&rtc_signaling::on_generated_offer, std::move(self), ec, std::move(offer)));
			});

		conn.batch = batch;

		std::shared_ptr<rtc::DataChannel> dc;
		try
		{
			// this starts ICE gathering, which throws if the bind address is
			// no longer available
			dc = conn.peer_connection->createDataChannel("webtorrent");
		}
		catch (std::exception const& e)
		{
			TORRENT_UNUSED(e);
#ifndef TORRENT_DISABLE_LOGGING
			debug_log("*** Failed to create RTC data channel: %s", e.what());
#endif
			m_connections.erase(offer_id);
			batch->add(errc::make_error_code(errc::address_not_available), {});
			continue;
		}
		dc->onOpen([weak_this = weak_from_this(), offer_id, weak_dc = make_weak_ptr(dc)]()
		{
			// Warning: this is called from another thread
			auto self = weak_this.lock();
			auto dc_ = weak_dc.lock();
			if (!self || !dc_) return;

			auto& io_context = self->m_io_context;
			post(io_context, std::bind(&rtc_signaling::on_data_channel
				, std::move(self)
				, error_code{}
				, std::move(offer_id)
				, std::move(dc_)
			));
		});

		// We need to maintain the DataChannel alive
		conn.data_channel = std::move(dc);
	}
}

void rtc_signaling::process_offer(rtc_offer const& offer, sha1_hash const& info_hash)
{
	auto const t = m_torrent.lock();
	if (!t)
		return;

	if (m_connections.find(offer.id) != m_connections.end())
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling ignored duplicate offer");
#endif
		// It seems the offer is from ourselves, ignore...
		return;
	}

	int const max_offers = std::max(t->settings().get_int(settings_pack::max_webtorrent_offers), 0);
	if (m_num_incoming_connections >= max_offers)
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling rejected offer: connection limit reached");
#endif
		return;
	}

	if (!webtorrent_listen_socket(t->session()))
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling rejected offer: no listen socket");
#endif
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling processing remote offer");
#endif
	auto& conn = create_connection(*t,
		offer.id,
		info_hash,
		[weak_this = weak_from_this(), offer](error_code const& ec, std::string sdp) {
			auto self = weak_this.lock();
			if (!self)
				return;

			rtc_answer answer{offer.id, offer.pid, std::move(sdp)};
			auto& io_context = self->m_io_context;
			post(io_context,
				std::bind(&rtc_signaling::on_generated_answer,
					std::move(self),
					ec,
					std::move(answer),
					std::move(offer)));
		});

	conn.pid = offer.pid;
	conn.incoming = true;
	++m_num_incoming_connections;

	try
	{
		conn.peer_connection->setRemoteDescription({offer.sdp, "offer"});
	}
	catch (std::exception const& e)
	{
		TORRENT_UNUSED(e);
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** Failed to set remote RTC offer: %s", e.what());
#endif
		auto const it = m_connections.find(offer.id);
		if (it != m_connections.end())
		{
			TORRENT_ASSERT(it->second.incoming);
			--m_num_incoming_connections;
			m_connections.erase(it);
		}
	}
}

void rtc_signaling::process_answer(rtc_answer const& answer)
{
	auto it = m_connections.find(answer.offer_id);
	if (it == m_connections.end())
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling ignored answer for unknown offer");
#endif
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling processing remote answer");
#endif

	connection& conn = it->second;
	if (conn.pid)
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** Local RTC offer already got an answer");
#endif
		return;
	}

	conn.pid = answer.pid;

	try
	{
		conn.peer_connection->setRemoteDescription({answer.sdp, "answer"});
	}
	catch (std::exception const& e)
	{
		TORRENT_UNUSED(e);
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** Failed to set remote RTC answer: %s", e.what());
#endif
		m_connections.erase(it);
	}
}

rtc_signaling::connection& rtc_signaling::create_connection(torrent const& t,
	rtc_offer_id const& offer_id,
	sha1_hash const& info_hash,
	description_handler handler)
{
	if (auto it = m_connections.find(offer_id); it != m_connections.end())
		return it->second;

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling creating connection");
#endif

	rtc::Configuration config;
	std::string stun_server = t.settings().get_str(settings_pack::webtorrent_stun_server);
	if (!stun_server.empty())
		config.iceServers.emplace_back(std::move(stun_server));

	// an unbound ICE agent advertises, and sends STUN requests from, every
	// interface, including the ones the user excluded from listen_interfaces.
	// Connections are only created with a listen socket, otherwise losing
	// the listen address (e.g. a VPN going down) would leave the agent unbound
	address const bind_addr = webtorrent_bind_address(webtorrent_listen_socket(t.session()));
	if (!bind_addr.is_unspecified())
		config.bindAddress = bind_addr.to_string();

	auto pc = std::make_shared<rtc::PeerConnection>(config);
	pc->onStateChange([weak_this = weak_from_this(), weak_pc = make_weak_ptr(pc), offer_id, handler]
		(rtc::PeerConnection::State state)
	{
		// Warning: this is called from another thread
		auto self = weak_this.lock();
		auto pc_ = weak_pc.lock();
		if (!self || !pc_) return;

		if (state == rtc::PeerConnection::State::Failed)
		{
			error_code const ec = boost::asio::error::connection_refused;
			auto& io_context = self->m_io_context;

			if(pc_->gatheringState() != rtc::PeerConnection::GatheringState::Complete)
				post(io_context, std::bind(std::move(handler), ec, ""));

			post(io_context, std::bind(&rtc_signaling::on_data_channel
				, std::move(self)
				, ec
				, std::move(offer_id)
				, nullptr
			));
		}
	});

	pc->onGatheringStateChange(
		[weak_this = weak_from_this(), weak_pc = make_weak_ptr(pc), handler_ = std::move(handler)](
			rtc::PeerConnection::GatheringState state) {
			// Warning: this is called from another thread
			auto self = weak_this.lock();
			auto pc_ = weak_pc.lock();
			if (!self || !pc_)
				return;

			if (state == rtc::PeerConnection::GatheringState::Complete)
			{
				auto& io_context = self->m_io_context;
				auto description = *pc_->localDescription();
				post(io_context, std::bind(std::move(handler_), error_code{}, description));
			}
		});

	pc->onDataChannel([weak_this = weak_from_this(), offer_id]
		(std::shared_ptr<rtc::DataChannel> dc)
	{
		// Warning: this is called from another thread
		auto self = weak_this.lock();
		if (!self) return;

		auto& io_context = self->m_io_context;
		post(io_context, std::bind(&rtc_signaling::on_data_channel
			, std::move(self)
			, error_code{}
			, offer_id
			, dc
		));
	});

	int const connection_timeout =
		t.settings().get_int(settings_pack::webtorrent_connection_timeout);
	time_duration const timeout = seconds(std::max(connection_timeout, 1));
	connection conn(m_io_context);
	conn.peer_connection = std::move(pc);
	conn.info_hash = info_hash;
	conn.timer.expires_after(timeout);
	conn.timer.async_wait(std::bind(&rtc_signaling::on_data_channel
		, shared_from_this()
		, boost::asio::error::timed_out
		, offer_id
		, nullptr
	));

	auto it = m_connections.emplace(offer_id, std::move(conn)).first;
	return it->second;
}

void rtc_signaling::on_generated_offer(error_code const& ec, rtc_offer offer)
{
	// the connection failed, timed out or was closed and its batch has
	// already been told
	auto const it = m_connections.find(offer.id);
	if (it == m_connections.end() || !it->second.batch)
		return;

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling generated offer");
#endif
	auto const batch = std::move(it->second.batch);
	batch->add(ec, std::move(offer));
}

void rtc_signaling::on_generated_answer(error_code const& ec, rtc_answer answer, rtc_offer offer)
{
	if (ec)
	{
		// Ignore
		return;
	}
	if (m_connections.find(answer.offer_id) == m_connections.end())
		return;
	auto const t = m_torrent.lock();
	if (!t)
		return;
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling generated answer");
#endif
	TORRENT_ASSERT(offer.answer_callback);
	offer.answer_callback(t->pid(), answer);
}

void rtc_signaling::on_data_channel(error_code const& ec
		, rtc_offer_id offer_id
		, std::shared_ptr<rtc::DataChannel> dc)
{
	auto it = m_connections.find(offer_id);
	if (it == m_connections.end())
		return;

	if (it->second.incoming)
	{
		TORRENT_ASSERT(m_num_incoming_connections > 0);
		--m_num_incoming_connections;
	}

	connection conn = std::move(it->second);
	m_connections.erase(it);

	// the local offer was never generated, e.g. ICE gathering outlasted the
	// connection timeout. Without this the batch would never complete
	if (conn.batch)
		conn.batch->add(ec ? ec : error_code(boost::asio::error::connection_aborted), {});

	if (ec)
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC negotiation failed");
#endif
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC data channel open");
#endif

	TORRENT_ASSERT(dc);
	m_rtc_stream_handler(rtc_stream_init{conn.peer_connection, dc}, conn.info_hash);
}

rtc_signaling::offer_batch::offer_batch(int count, rtc_signaling::offers_handler handler)
	: m_count(count)
	, m_handler(std::move(handler))
{
	if (m_count == 0) m_handler(error_code{}, {});
}

void rtc_signaling::offer_batch::add(error_code const& ec, rtc_offer offer)
{
	if (!ec) m_offers.push_back(std::move(offer));
	else --m_count;

	// a partially failed batch still carries usable offers
	if (is_complete())
		m_handler(m_offers.empty() ? ec : error_code(), m_offers);
}

void rtc_signaling::offer_batch::abort()
{
	if (is_complete())
		return;
	m_offers.clear();
	m_count = 0;
	m_handler(boost::asio::error::operation_aborted, {});
}

bool rtc_signaling::offer_batch::is_complete() const
{
	return int(m_offers.size()) == m_count;
}

#ifndef TORRENT_DISABLE_LOGGING
bool rtc_signaling::should_log() const
{
	auto const t = m_torrent.lock();
	return t && t->alerts().should_post<torrent_log_alert>();
}

TORRENT_FORMAT(2,3)
void rtc_signaling::debug_log(char const* fmt, ...) const noexcept try
{
	auto const t = m_torrent.lock();
	if (!t || !t->alerts().should_post<torrent_log_alert>())
		return;

	va_list v;
	va_start(v, fmt);
	t->alerts().emplace_alert<torrent_log_alert>(t->get_handle(), fmt, v);
	va_end(v);
}
catch (std::exception const&) {}
#endif

}
}

#endif
