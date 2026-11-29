/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_TRACKER_LIST_HPP_INCLUDED
#define TORRENT_TRACKER_LIST_HPP_INCLUDED

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "libtorrent/aux_/announce_entry.hpp"
#include "libtorrent/announce_entry.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/aux_/array.hpp"
#include "libtorrent/aux_/invariant_check.hpp"
#include "libtorrent/aux_/listen_socket_handle.hpp"
#include "libtorrent/flags.hpp"
#include "libtorrent/info_hash.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/time.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/intrusive/list.hpp>
#include <boost/pool/object_pool.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"


namespace libtorrent::aux {

using announce_flags_t = flags::bitfield_flag<std::uint8_t, struct announce_flags_tag>;

namespace announce_flags {

constexpr announce_flags_t all_tiers = 0_bit;
constexpr announce_flags_t all_trackers = 1_bit;
constexpr announce_flags_t seed = 2_bit;

// there's no point in sending event=stopped to a tracker that never got
// event=started
constexpr announce_flags_t stopping = 3_bit;

// the info hash versions the torrent has
constexpr announce_flags_t v1 = 4_bit;
constexpr announce_flags_t v2 = 5_bit;

constexpr announce_flags_t version(protocol_version const v)
{
	return v == protocol_version::V1 ? v1 : v2;
}
}

struct announce_slot
{
	aux::announce_entry& tracker;
	aux::announce_endpoint& endpoint;
	protocol_version version;
	aux::announce_infohash& state;
};

struct TORRENT_EXTRA_EXPORT tracker_list
{
	using trackers_t = boost::intrusive::list<aux::announce_entry
		, boost::intrusive::member_hook<aux::announce_entry
			, boost::intrusive::list_member_hook<>
			, &aux::announce_entry::list_hook>
		>;
	using iterator = typename trackers_t::iterator;
	using const_iterator = typename trackers_t::const_iterator;

	aux::announce_entry* find_tracker(std::string const& url);

	// returns true if the tracker was added, and false if it was already
	// in the tracker list (in which case the source was added to the
	// entry in the list)
	bool add_tracker(announce_entry const& ae);

	void prioritize_udp_trackers();

	void deprioritize_tracker(aux::announce_entry* ae);
	void dont_try_again(aux::announce_entry* ae);

	bool empty() const { return m_trackers.empty(); }
	std::size_t size() const { return m_trackers.size(); }

	std::string last_working_url() const;
	aux::announce_entry* last_working();
	aux::announce_entry* first();

	void record_working(aux::announce_entry const* ae);

	void replace(std::vector<lt::announce_entry> const& aes);

	void completed(time_point32 now);

	void set_complete_sent();

	void reset();

	void stop_announcing(time_point32 now);

	bool any_verified() const;

	bool endpoints_stale(std::uint32_t const listen_socket_version) const
	{
		return listen_socket_version != m_listen_socket_version;
	}

	// make every tracker have one endpoint per socket in ``sockets``
	void refresh_endpoints(std::uint32_t listen_socket_version,
		span<aux::listen_socket_handle const> sockets,
		bool complete_sent);

	// Walks the trackers in tier order, independently for each listen socket
	// and info hash version in ``flags``, and calls ``send`` with every
	// announce_slot selected according to ``flags`` that is due at ``now``. ``supported`` filters out
	// trackers that can't be used. Returns the earliest time a selected slot
	// that isn't currently updating becomes due, or max() if there is none.
	// When ``send`` doesn't announce, slots due now make the return value <=
	// ``now``.
	template <typename Supported, typename Send>
	time_point32 select_announces(
		time_point32 now, announce_flags_t flags, Supported&& supported, Send&& send);

	// TODO: make these iterators const
	iterator begin() { return m_trackers.begin(); }
	iterator end() { return m_trackers.end(); }

	const_iterator begin() const { return m_trackers.begin(); }
	const_iterator end() const { return m_trackers.end(); }

	aux::announce_entry const* find(int const idx) const;
	aux::announce_entry* find(int const idx);

private:
	struct lane_state
	{
		explicit lane_state(aux::listen_socket_handle s)
			: socket(std::move(s))
		{}

		struct protocol_state
		{
			int tier = -1;
			bool tier_has_working = false;
			bool done = false;
		};

		aux::listen_socket_handle socket;
		aux::array<protocol_state, num_protocols, protocol_version> state;
	};

	lane_state& find_lane(aux::listen_socket_handle const& s);
	bool all_lanes_done(announce_flags_t flags) const;

#if TORRENT_USE_INVARIANT_CHECKS
	friend struct libtorrent::invariant_access;
	void check_invariant() const;
#endif

	boost::object_pool<aux::announce_entry> m_storage;
	trackers_t m_trackers;
	std::unordered_map<string_view, aux::announce_entry*> m_url_index;

	// the index to the last tracker that worked
	aux::announce_entry* m_last_working_tracker = nullptr;

	// scratch space for select_announces(), kept to avoid an allocation per
	// call
	std::vector<lane_state> m_lanes;

	// the listen socket version every tracker's endpoints were last refreshed
	// against. 0 means some tracker may not have been refreshed yet.
	std::uint32_t m_listen_socket_version = 0;
};

template <typename Supported, typename Send>
time_point32 tracker_list::select_announces(
	time_point32 const now, announce_flags_t const flags, Supported&& supported, Send&& send)
{
	time_point32 deadline = time_point32::max();
	m_lanes.clear();

	for (auto& ae : m_trackers)
	{
		if (!supported(std::as_const(ae)))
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
}
#endif

