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
#include "libtorrent/aux_/resolver_interface.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <rtc/rtc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <cstdarg>
#include <utility>
#include <sstream>
#include <mutex>
#include <atomic>

// Enable this to pass libdatachannel log to the last created session
#define DEBUG_RTC 0

namespace libtorrent {
namespace aux {

namespace errc = boost::system::errc;

namespace {

template <class T> std::weak_ptr<T> make_weak_ptr(std::shared_ptr<T> ptr) { return ptr; }

using ice_resolution_handler =
	std::function<void(error_code const&, std::vector<rtc::IceServer> const&)>;

void async_resolve_ice_server(resolver_interface& resolver,
	rtc::IceServer server,
	resolver_flags flags,
	ice_resolution_handler handler)
{
	std::string const hostname = server.hostname;
	resolver.async_resolve(hostname,
		flags,
		[ice_server = std::move(server), completion = std::move(handler)](
			error_code const& ec, std::vector<address> const& addresses) {
			if (ec || addresses.empty())
			{
				completion(ec, {});
				return;
			}

			std::vector<rtc::IceServer> resolved_servers;
			resolved_servers.reserve(addresses.size());
			for (auto const& addr : addresses)
			{
				std::string const host = addr.to_string();
				if (ice_server.type == rtc::IceServer::Type::Stun)
					resolved_servers.emplace_back(host, ice_server.port);
				else
					resolved_servers.emplace_back(host,
						ice_server.port,
						ice_server.username,
						ice_server.password,
						ice_server.relayType);
			}
			completion(ec, resolved_servers);
		});
}

#if DEBUG_RTC
class rtc_log_appender
{
public:
	// write() is called from libdatachannel's background threads; the lock
	// is held for its whole body (not just the m_ses read) so unset_session()
	// can't clear the pointer out from under an in-flight write(), which
	// would otherwise race with the session being destroyed right after
	void set_session(aux::session_interface* ses)
	{
		std::lock_guard<std::mutex> l(m_mutex);
		m_ses = ses;
	}

	void unset_session(aux::session_interface* ses)
	{
		std::lock_guard<std::mutex> l(m_mutex);
		if (m_ses == ses)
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
};

static rtc_log_appender appender;
#endif

}

rtc_signaling::rtc_signaling(io_context& ioc, torrent* t, rtc_stream_handler handler)
	: m_io_context(ioc)
	, m_torrent(t)
	, m_rtc_stream_handler(std::move(handler))
{
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling created");
#endif

	static std::once_flag flag;
#if DEBUG_RTC
	std::call_once(flag, [this]() {
		appender.set_session(&m_torrent->session());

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
	appender.unset_session(&m_torrent->session());
#endif
}

alert_manager& rtc_signaling::alerts() const
{
	return m_torrent->alerts();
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

void rtc_signaling::generate_offers(int count, offers_handler handler)
{
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling generating %d offers", count);
#endif
	auto const batch = std::make_shared<offer_batch>(count, std::move(handler));
	while (count--)
	{
		rtc_offer_id offer_id = generate_offer_id();
		peer_id pid = m_torrent->pid();

		auto& created_connection = create_connection(
			offer_id,
			[weak_this = weak_from_this(), offer_id, pid](error_code const& ec, std::string sdp) {
				auto self = weak_this.lock();
				if (!self)
					return;

				auto& io_context = self->m_io_context;
				rtc_offer offer{std::move(offer_id), std::move(pid), std::move(sdp), {}};
				post(io_context,
					std::bind(
						&rtc_signaling::on_generated_offer, std::move(self), ec, std::move(offer)));
			},
			[weak_this = weak_from_this(), offer_id](connection& conn) {
				auto self = weak_this.lock();
				if (!self)
					return;
				auto dc = conn.peer_connection->createDataChannel("webtorrent");
				dc->onOpen([weak_this, offer_id, weak_dc = make_weak_ptr(dc)]() {
					// Warning: this is called from another thread
					auto channel_signaling = weak_this.lock();
					auto dc_ = weak_dc.lock();
					if (!channel_signaling || !dc_)
						return;

					auto& io_context = channel_signaling->m_io_context;
					post(io_context,
						std::bind(&rtc_signaling::on_data_channel,
							std::move(channel_signaling),
							error_code{},
							std::move(offer_id),
							std::move(dc_)));
				});

				conn.data_channel = std::move(dc);
			});
		created_connection.batch = batch;
	}
}

void rtc_signaling::process_offer(rtc_offer const& offer)
{
	if (m_connections.find(offer.id) != m_connections.end())
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling ignored duplicate offer");
#endif
		// It seems the offer is from ourselves, ignore...
		return;
	}

	int const max_offers =
		std::max(m_torrent->settings().get_int(settings_pack::max_webtorrent_offers), 0);
	if (m_num_incoming_connections >= max_offers)
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** RTC signaling rejected offer: connection limit reached");
#endif
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling processing remote offer");
#endif
	// Reserve the incoming slot before create_connection() can invoke ready_handler.
	++m_num_incoming_connections;
	try
	{
		create_connection(
			offer.id,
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
			},
			[weak_this = weak_from_this(), offer](connection& conn) {
				auto self = weak_this.lock();
				if (!self)
					return;
				conn.pid = offer.pid;
				conn.incoming = true;

				try
				{
					conn.peer_connection->setRemoteDescription({offer.sdp, "offer"});
				}
				catch (std::exception const& e)
				{
					TORRENT_UNUSED(e);
#ifndef TORRENT_DISABLE_LOGGING
					self->debug_log("*** Failed to set remote RTC offer: %s", e.what());
#endif
					post(self->m_io_context, [weak_this, offer_id = offer.id]() {
						auto signaling = weak_this.lock();
						if (!signaling)
							return;
						auto const it = signaling->m_connections.find(offer_id);
						if (it == signaling->m_connections.end())
							return;
						if (it->second.incoming)
						{
							TORRENT_ASSERT(signaling->m_num_incoming_connections > 0);
							--signaling->m_num_incoming_connections;
						}
						signaling->m_connections.erase(it);
					});
				}
			});
	}
	catch (...)
	{
		auto const it = m_connections.find(offer.id);
		if (it != m_connections.end())
			m_connections.erase(it);
		TORRENT_ASSERT(m_num_incoming_connections > 0);
		--m_num_incoming_connections;
		throw;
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

rtc_signaling::connection& rtc_signaling::create_connection(rtc_offer_id const& offer_id,
	description_handler handler,
	std::function<void(connection&)> ready_handler)
{
	if (auto it = m_connections.find(offer_id); it != m_connections.end())
		return it->second;

#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling creating connection");
#endif

	connection conn(m_io_context);
	auto it = m_connections.emplace(offer_id, std::move(conn)).first;

	auto initialize = std::make_shared<std::function<void(std::vector<rtc::IceServer>)>>(
		[weak_this = weak_from_this(),
			offer_id,
			description_cb = std::move(handler),
			ready_cb = std::move(ready_handler)](std::vector<rtc::IceServer> stun_servers) mutable {
			auto signaling = weak_this.lock();
			if (!signaling)
				return;
			auto const iter = signaling->m_connections.find(offer_id);
			if (iter == signaling->m_connections.end())
				return;

			rtc::Configuration config;
			for (auto& server : stun_servers)
				config.iceServers.emplace_back(std::move(server));

			auto pc = std::make_shared<rtc::PeerConnection>(config);
			auto description_completed = std::make_shared<std::atomic_bool>(false);
			auto description_cb_ptr =
				std::make_shared<description_handler>(std::move(description_cb));
			pc->onStateChange([weak_this,
								  weak_pc = make_weak_ptr(pc),
								  offer_id,
								  state_handler = description_cb_ptr,
								  description_completed](rtc::PeerConnection::State state) {
				// Warning: this is called from another thread
				auto connection_signaling = weak_this.lock();
				auto pc_ = weak_pc.lock();
				if (!connection_signaling || !pc_)
					return;

				if (state == rtc::PeerConnection::State::Failed)
				{
					error_code const ec = boost::asio::error::connection_refused;
					auto& io_context = connection_signaling->m_io_context;

					if (pc_->gatheringState() != rtc::PeerConnection::GatheringState::Complete
						&& !description_completed->exchange(true))
						post(io_context, std::bind(*state_handler, ec, ""));

					post(io_context,
						std::bind(&rtc_signaling::on_data_channel,
							std::move(connection_signaling),
							ec,
							std::move(offer_id),
							nullptr));
				}
			});

			pc->onGatheringStateChange([weak_this,
										   weak_pc = make_weak_ptr(pc),
										   description_handler = description_cb_ptr,
										   description_completed](
										   rtc::PeerConnection::GatheringState state) {
				// Warning: this is called from another thread
				auto connection_signaling = weak_this.lock();
				auto pc_ = weak_pc.lock();
				if (!connection_signaling || !pc_)
					return;

				if (state == rtc::PeerConnection::GatheringState::Complete
					&& !description_completed->exchange(true))
				{
					auto& io_context = connection_signaling->m_io_context;
					auto description = pc_->localDescription();
					if (!description)
					{
						error_code const ec =
							boost::system::errc::make_error_code(boost::system::errc::io_error);
						post(io_context, std::bind(*description_handler, ec, std::string{}));
						return;
					}
					post(io_context, std::bind(*description_handler, error_code{}, *description));
				}
			});

			pc->onDataChannel([weak_this, offer_id](std::shared_ptr<rtc::DataChannel> dc) {
				// Warning: this is called from another thread
				auto connection_signaling = weak_this.lock();
				if (!connection_signaling)
					return;

				auto& io_context = connection_signaling->m_io_context;
				post(io_context,
					std::bind(&rtc_signaling::on_data_channel,
						std::move(connection_signaling),
						error_code{},
						offer_id,
						dc));
			});

			auto current = signaling->m_connections.find(offer_id);
			if (current == signaling->m_connections.end())
				return;
			current->second.peer_connection = std::move(pc);

			int const connection_timeout = signaling->m_torrent->settings().get_int(
				settings_pack::webtorrent_connection_timeout);
			time_duration const timeout = seconds(std::max(connection_timeout, 1));
			current->second.timer.expires_after(timeout);
			current->second.timer.async_wait([weak_this, offer_id](error_code const& ec) {
				if (ec)
					return;
				auto self = weak_this.lock();
				if (!self)
					return;
				self->on_data_channel(boost::asio::error::timed_out, offer_id, nullptr);
			});

			ready_cb(current->second);
		});

	std::string const ice_server_url =
		m_torrent->settings().get_str(settings_pack::webtorrent_stun_server);
	if (ice_server_url.empty())
	{
		(*initialize)({});
		return it->second;
	}

	// Let libdatachannel parse both STUN and TURN URLs. Resolve the parsed
	// hostname through the session resolver before constructing the ICE
	// configuration, so each peer connection reuses the session DNS cache.
	try
	{
		rtc::IceServer server(ice_server_url);
		async_resolve_ice_server(m_torrent->session().get_resolver(),
			std::move(server),
			resolver_interface::abort_on_shutdown,
			[weak_this = weak_from_this(), initialize_connection = initialize](
				error_code const& ec, std::vector<rtc::IceServer> const& resolved_servers) {
				auto signaling = weak_this.lock();
				if (!signaling)
					return;

				post(signaling->m_io_context,
					[weak_this, initialize_connection, ec, resolved_servers]() mutable {
						auto resolver_signaling = weak_this.lock();
						if (!resolver_signaling)
							return;
						if (ec || resolved_servers.empty())
						{
							(*initialize_connection)({});
							return;
						}
						(*initialize_connection)(resolved_servers);
					});
			});
	}
	catch (std::exception const&)
	{
#ifndef TORRENT_DISABLE_LOGGING
		debug_log("*** Ignoring invalid WebTorrent ICE server URI");
#endif
		(*initialize)({});
	}

	return it->second;
}

void rtc_signaling::on_generated_offer(error_code const& ec, rtc_offer offer)
{
	// the connection failed, timed out or was closed and its batch has
	// already been told. After close() m_torrent may be destroyed too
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
#ifndef TORRENT_DISABLE_LOGGING
	debug_log("*** RTC signaling generated answer");
#endif
	TORRENT_ASSERT(offer.answer_callback);
	offer.answer_callback(m_torrent->pid(), answer);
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
	m_rtc_stream_handler(rtc_stream_init{conn.peer_connection, dc});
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
	return alerts().should_post<torrent_log_alert>();
}

TORRENT_FORMAT(2,3)
void rtc_signaling::debug_log(char const* fmt, ...) const noexcept try
{
	if (!alerts().should_post<torrent_log_alert>()) return;

	va_list v;
	va_start(v, fmt);
	alerts().emplace_alert<torrent_log_alert>(m_torrent->get_handle(), fmt, v);
	va_end(v);
}
catch (std::exception const&) {}
#endif

}
}

#endif
