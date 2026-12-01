/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/


#include <algorithm>
#include <iterator> // for next()
#include <limits>
#include <string>
#include <utility> // for swap()

#include "libtorrent/aux_/tracker_list.hpp"
#include "libtorrent/announce_entry.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/invariant_check.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/scope_end.hpp"
#if TORRENT_USE_RTC
#include "libtorrent/aux_/tracker_manager.hpp" // for is_websocket_tracker_url
#endif

namespace libtorrent::aux {

namespace {

// the scheme and hostname are case-insensitive, lower-casing them lets
// trackers be matched and compared with plain string comparisons. Returns
// the hostname range, which is empty if the URL couldn't be parsed.
std::pair<std::size_t, std::size_t> normalize_url(std::string& url)
{
	error_code ec;
	url_view const v = parse_url_view(url, ec);
	auto const lower = [&](string_view const part) {
		if (part.empty())
			return;
		auto const begin = std::size_t(part.data() - url.data());
		for (std::size_t i = begin; i < begin + part.size(); ++i)
			url[i] = to_lower(url[i]);
	};
	lower(v.protocol);
	lower(v.hostname);
	if (ec || v.hostname.empty())
		return {0, 0};
	auto const begin = std::size_t(v.hostname.data() - url.data());
	return {begin, begin + v.hostname.size()};
}

void normalize_url(aux::announce_entry& ae)
{
	auto const [begin, end] = normalize_url(ae.url);
	if (end > std::numeric_limits<std::uint16_t>::max())
		return;
	ae.host_begin = std::uint16_t(begin);
	ae.host_end = std::uint16_t(end);
}

}

aux::announce_entry* tracker_list::find_tracker(std::string const& url)
{
	INVARIANT_CHECK;

	auto i = m_url_index.find(url);
	if (i == m_url_index.end())
	{
		// a URL that didn't come from this list may differ in case
		std::string normalized = url;
		normalize_url(normalized);
		if (normalized == url)
			return nullptr;
		i = m_url_index.find(normalized);
		if (i == m_url_index.end())
			return nullptr;
	}
	TORRENT_ASSERT(m_storage.is_from(i->second));
	return i->second;
}

aux::announce_entry const* tracker_list::find(int const idx) const
{
	TORRENT_ASSERT(idx >= 0);
	TORRENT_ASSERT(std::size_t(idx) < m_trackers.size());
	auto i = m_trackers.begin();
	std::advance(i, idx);
	return &*i;
}

aux::announce_entry* tracker_list::find(int const idx)
{
	TORRENT_ASSERT(idx >= 0);
	TORRENT_ASSERT(std::size_t(idx) < m_trackers.size());
	auto i = m_trackers.begin();
	std::advance(i, idx);
	return &*i;
}

void tracker_list::deprioritize_tracker(aux::announce_entry* ae)
{
	TORRENT_ASSERT(!m_in_select);
	INVARIANT_CHECK;

	TORRENT_ASSERT(m_storage.is_from(ae));
	auto iter = m_trackers.iterator_to(*ae);
	iter = m_trackers.erase(iter);

	for (; iter != m_trackers.end()
		&& ae->tier == iter->tier; ++iter);

	m_trackers.insert(iter, *ae);
}

void tracker_list::dont_try_again(aux::announce_entry* ae)
{
	ae->fail_limit = 1;
}

bool tracker_list::add_tracker(announce_entry const& ae)
{
	TORRENT_ASSERT(!m_in_select);
	INVARIANT_CHECK;

	if (ae.url.empty()) return false;
	auto* k = find_tracker(ae.url);
	if (k)
	{
		k->source |= ae.source;
		return false;
	}

	auto* new_ae = m_storage.construct(ae);
	normalize_url(*new_ae);
	if (m_trackers.empty())
	{
		m_trackers.push_back(*new_ae);
		// TODO: if this throws, new_ae needs to be freed
		m_url_index.insert(std::make_pair(string_view(new_ae->url), new_ae));
		m_listen_socket_version = 0;
		return true;
	}

	auto iter = m_trackers.end();
	while (iter != m_trackers.begin() && std::prev(iter)->tier > new_ae->tier)
		--iter;

	m_trackers.insert(iter, *new_ae);
	// TODO: if this throws, new_ae needs to be freed
	m_url_index.insert(std::make_pair(string_view(new_ae->url), new_ae));
	m_listen_socket_version = 0;

	if (new_ae->source == 0) new_ae->source = lt::announce_entry::source_client;
	return true;
}

void tracker_list::prioritize_udp_trackers()
{
	TORRENT_ASSERT(!m_in_select);
	INVARIANT_CHECK;

	auto const is_udp = [](aux::announce_entry const& ae) {
		return string_view(ae.url).starts_with("udp://");
	};

	// trackers are only reordered within their tier, so the search for a
	// matching http tracker is limited to the start of the current tier
	auto tier_begin = m_trackers.begin();
	for (auto i = m_trackers.begin(), end(m_trackers.end()); i != end; ++i)
	{
		if (i->tier != tier_begin->tier)
			tier_begin = i;
		if (!is_udp(*i))
			continue;
		// now, look for trackers with the same hostname
		// that is has higher priority than this one
		// if we find one, swap with the udp-tracker
		string_view const udp_hostname = i->hostname();
		if (udp_hostname.empty())
			continue;
		for (auto j = tier_begin; j != i; ++j)
		{
			if (is_udp(*j))
				continue;
			if (j->hostname() != udp_hostname)
				continue;
			auto const next = std::next(i);
			m_trackers.splice(j, m_trackers, i);
			m_trackers.splice(next, m_trackers, j);
			if (tier_begin == j)
				tier_begin = i;
			// the http tracker now occupies the slot the udp tracker was
			// taken from, resume the scan after it
			i = j;
			break;
		}
	}
}

void tracker_list::record_working(aux::announce_entry const* ae)
{
	m_last_working_tracker = const_cast<aux::announce_entry*>(ae);
	TORRENT_ASSERT(m_storage.is_from(m_last_working_tracker));
}

void tracker_list::replace(std::vector<lt::announce_entry> const& aes)
{
	TORRENT_ASSERT(!m_in_select);
	INVARIANT_CHECK;

	m_trackers.clear();
	m_url_index.clear();

	m_storage.~object_pool<aux::announce_entry>();
	new (&m_storage) boost::object_pool<aux::announce_entry>();

	for (auto const& ae : aes)
	{
		if (ae.url.empty()) continue;
		aux::announce_entry* new_ae = m_storage.construct(ae);
		normalize_url(*new_ae);
		auto const [iter, added] = m_url_index.insert(std::make_pair(string_view(new_ae->url), new_ae));
		if (!added)
		{
			// if we already have an entry with this URL, skip it
			// but merge the source bits
			m_storage.destroy(new_ae);
			iter->second->source |= ae.source;
			continue;
		}
		m_trackers.push_back(*new_ae);
	}

	// make sure the trackers are correctly ordered by tier
	m_trackers.sort([](aux::announce_entry const& lhs, aux::announce_entry const& rhs)
	{ return lhs.tier < rhs.tier; });

	m_last_working_tracker = nullptr;
	m_listen_socket_version = 0;
	m_scrape_max = {};
}

namespace {

// returns true if any endpoint was removed
bool refresh_tracker_endpoints(std::uint32_t const ver,
	span<aux::listen_socket_handle const> const sockets,
	bool const complete_sent,
	aux::announce_entry& ae)
{
	if (ver == ae.listen_socket_version)
		return false;
	ae.listen_socket_version = ver;

	// endpoints that failed may be reachable with the new set of listen
	// sockets, give them one more chance
	for (auto& aep : ae.endpoints)
		aep.enabled = true;

#if TORRENT_USE_I2P
	if (ae.i2p)
	{
		if (ae.endpoints.size() > 1)
		{
			ae.endpoints.erase(ae.endpoints.begin() + 1, ae.endpoints.end());
			return true;
		}
		if (ae.endpoints.empty())
			ae.endpoints.emplace_back(aux::listen_socket_handle(), complete_sent);
		return false;
	}
#endif

	// keep the endpoints of sockets that still exist at the front, in socket
	// order, and drop the rest
	std::size_t valid_endpoints = 0;
	for (auto const& s : sockets)
	{
		auto const i = std::find_if(ae.endpoints.begin() + std::ptrdiff_t(valid_endpoints),
			ae.endpoints.end(),
			[&](aux::announce_endpoint const& aep) { return aep.socket == s; });
		if (i == ae.endpoints.end())
		{
			ae.endpoints.emplace_back(s, complete_sent);
			std::swap(ae.endpoints[valid_endpoints], ae.endpoints.back());
		}
		else if (i != ae.endpoints.begin() + std::ptrdiff_t(valid_endpoints))
		{
			std::swap(ae.endpoints[valid_endpoints], *i);
		}
		++valid_endpoints;
	}

#if TORRENT_USE_RTC
	// WebSocket trackers ignore the endpoint anyway
	if (aux::is_websocket_tracker_url(ae.url))
		valid_endpoints = std::min(valid_endpoints, std::size_t(1));
#endif

	TORRENT_ASSERT(valid_endpoints <= ae.endpoints.size());
	if (valid_endpoints == ae.endpoints.size())
		return false;
	ae.endpoints.erase(ae.endpoints.begin() + std::ptrdiff_t(valid_endpoints), ae.endpoints.end());
	return true;
}

}

void tracker_list::refresh_endpoints(std::uint32_t const listen_socket_version,
	span<aux::listen_socket_handle const> const sockets,
	bool const complete_sent)
{
	if (listen_socket_version == m_listen_socket_version)
		return;
	bool removed = false;
	for (auto& ae : m_trackers)
		removed |= refresh_tracker_endpoints(listen_socket_version, sockets, complete_sent, ae);
	m_listen_socket_version = listen_socket_version;
	if (removed)
		m_scrape_max = compute_scrape_max();
}

void tracker_list::set_scrape(aux::announce_infohash& a, scrape_counts const& s)
{
	INVARIANT_CHECK;

	// a lower value can only lower the maximum if this slot held it
	bool rescan = false;
	auto const update = [&](int& field, int& max, int const value) {
		if (value < 0)
			return;
		if (value >= max)
			max = value;
		else if (field == max)
			rescan = true;
		field = value;
	};
	update(a.scrape_complete, m_scrape_max.complete, s.complete);
	update(a.scrape_incomplete, m_scrape_max.incomplete, s.incomplete);
	update(a.scrape_downloaded, m_scrape_max.downloaded, s.downloaded);

	if (rescan)
		m_scrape_max = compute_scrape_max();
}

scrape_counts tracker_list::compute_scrape_max() const
{
	scrape_counts ret;
	for (auto const& t : m_trackers)
	{
		for (auto const& aep : t.endpoints)
		{
			for (auto const& a : aep.info_hashes)
			{
				ret.complete = std::max(ret.complete, a.scrape_complete);
				ret.incomplete = std::max(ret.incomplete, a.scrape_incomplete);
				ret.downloaded = std::max(ret.downloaded, a.scrape_downloaded);
			}
		}
	}
	return ret;
}

tracker_list::lane_state& tracker_list::find_lane(aux::listen_socket_handle const& s)
{
	auto const i = std::find_if(
		m_lanes.begin(), m_lanes.end(), [&](lane_state const& l) { return l.socket == s; });
	if (i != m_lanes.end())
		return *i;
	return m_lanes.emplace_back(s);
}

time_point32 tracker_list::select_announces(time_point32 const now,
	announce_flags_t const flags,
	std::function<bool(aux::announce_entry const&)> const& supported,
	std::function<void(announce_slot const&)> const& send)
{
	time_point32 deadline = time_point32::max();
#if TORRENT_USE_ASSERTS
	TORRENT_ASSERT(!m_in_select);
	m_in_select = true;
	auto const guard = aux::scope_end([this] { m_in_select = false; });
#endif
	m_lanes.clear();

	for (auto& ae : m_trackers)
	{
		if (!supported(ae))
			continue;

		for (auto& aep : ae.endpoints)
		{
			// the lane must exist even if this endpoint is disabled, or
			// all_lanes_done() could end the walk before reaching a tracker
			// that works for this socket
			lane_state& lane = find_lane(aep.socket);
			if (!aep.enabled)
				continue;

			for (protocol_version const v : all_versions)
			{
				if (!(flags & announce_flags::version(v)))
					continue;

				auto& st = lane.state[v];
				if (st.done)
					continue;

				if (int(ae.tier) != st.tier)
				{
					if (st.tier_has_working && !(flags & announce_flags::all_tiers))
					{
						st.done = true;
						continue;
					}
					st.tier = ae.tier;
					st.tier_has_working = false;
				}
				else if (st.tier_has_working && !(flags & announce_flags::all_trackers))
				{
					continue;
				}

				auto& a = aep.info_hashes[v];
				if (ae.fail_limit != 0 && a.fails >= ae.fail_limit)
					continue;
				if ((flags & announce_flags::stopping) && !a.start_sent)
					continue;

				time_point32 const due = a.due_time(bool(flags & announce_flags::seed));
				// the slack matches can_announce()
				if (!a.updating && now + seconds32(1) >= due)
					send(announce_slot{ae, aep, v, a});
				if (!a.updating)
					deadline = std::min(deadline, due);

				if (a.is_working())
				{
					st.tier_has_working = true;
					if (!(flags & (announce_flags::all_tiers | announce_flags::all_trackers)))
						st.done = true;
				}
			}
		}

		if (all_lanes_done(flags))
			break;
	}
	return deadline;
}

bool tracker_list::all_lanes_done(announce_flags_t const flags) const
{
	if (m_lanes.empty())
		return false;
	return std::all_of(m_lanes.begin(), m_lanes.end(), [&](lane_state const& l) {
		for (protocol_version const v : all_versions)
			if ((flags & announce_flags::version(v)) && !l.state[v].done)
				return false;
		return true;
	});
}

void tracker_list::completed(time_point32 const now)
{
	INVARIANT_CHECK;
	for (auto& t : m_trackers)
	{
		for (auto& aep : t.endpoints)
		{
			if (!aep.enabled) continue;
			for (auto& a : aep.info_hashes)
			{
				if (a.complete_sent) continue;
				a.next_announce = now;
				a.min_announce = now;
			}
		}
	}
}

void tracker_list::set_complete_sent()
{
	INVARIANT_CHECK;
	for (auto& t : m_trackers)
	{
		for (auto& aep : t.endpoints)
		{
			for (auto& a : aep.info_hashes)
				a.complete_sent = true;
		}
	}
}

void tracker_list::reset()
{
	INVARIANT_CHECK;
	for (auto& t : m_trackers) t.reset();
}

void tracker_list::stop_announcing(time_point32 const now)
{
	INVARIANT_CHECK;

	for (auto& t : m_trackers)
	{
		for (auto& aep : t.endpoints)
		{
			for (auto& a : aep.info_hashes)
			{
				a.next_announce = now;
				a.min_announce = now;
			}
		}
	}
}

std::string tracker_list::last_working_url() const
{
	if (m_last_working_tracker == nullptr) return {};
	return m_last_working_tracker->url;
}

aux::announce_entry* tracker_list::last_working()
{
	return m_last_working_tracker;
}

aux::announce_entry* tracker_list::first()
{
	if (m_trackers.empty()) return nullptr;
	return &*m_trackers.begin();
}

bool tracker_list::any_verified() const
{
	return std::any_of(m_trackers.begin(), m_trackers.end()
		, [](aux::announce_entry const& t) { return t.verified; });
}

#if TORRENT_USE_INVARIANT_CHECKS
void tracker_list::check_invariant() const
{
	m_trackers.check();
	for (auto const& ae : m_trackers)
	{
		TORRENT_ASSERT(m_storage.is_from(const_cast<aux::announce_entry*>(&ae)));
		auto i = m_url_index.find(ae.url);
		TORRENT_ASSERT(i != m_url_index.end());
		TORRENT_ASSERT(i->second == &ae);
		TORRENT_ASSERT(ae.host_begin <= ae.host_end);
		TORRENT_ASSERT(ae.host_end <= ae.url.size());
	}

	// the announce logic relies on the list being ordered by tier
	TORRENT_ASSERT(std::is_sorted(m_trackers.begin(),
		m_trackers.end(),
		[](aux::announce_entry const& lhs, aux::announce_entry const& rhs) {
			return lhs.tier < rhs.tier;
		}));

	TORRENT_ASSERT(m_url_index.size() == m_trackers.size());
	TORRENT_ASSERT(m_scrape_max == compute_scrape_max());
	TORRENT_ASSERT(m_last_working_tracker == nullptr || m_storage.is_from(m_last_working_tracker));
}
#endif

}
