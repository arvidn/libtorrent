/*

Copyright (c) 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_TRACKER_LIST_HPP_INCLUDED
#define TORRENT_TRACKER_LIST_HPP_INCLUDED

#include <cstddef>
#include <cstdint>
#include <functional>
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

// the unit of announcing: one tracker, from one local endpoint (listen
// socket), for one info hash version. Each slot has its own announce timing
// and failure state.
struct announce_slot
{
	aux::announce_entry& tracker;
	aux::announce_endpoint& endpoint;
	protocol_version version;
	aux::announce_infohash& state;
};

// -1 means unknown
struct scrape_counts
{
	int complete = -1;
	int incomplete = -1;
	int downloaded = -1;
	bool operator==(scrape_counts const&) const = default;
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

	// url must be normalized with normalize_url()
	aux::announce_entry* find_tracker(std::string const& url);

	// a malicious torrent with thousands of trackers can monopolize the
	// session's announce slots and stall the network thread on fail-over
	static constexpr std::size_t max_trackers = 500;

	// returns true if the tracker was added, and false if it was already
	// in the tracker list (in which case the source was added to the
	// entry in the list) or if the list is full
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

	void stop_announcing(time_point32 now, bool send_stop);

	bool any_verified() const;

	bool endpoints_stale(std::uint32_t listen_socket_version) const
	{
		return listen_socket_version != m_listen_socket_version;
	}

	// force every tracker's endpoints to be rebuilt by the next
	// refresh_endpoints(), even if the listen socket version hasn't changed
	void invalidate_endpoints();

	// make every tracker have one endpoint per socket in ``sockets``
	void refresh_endpoints(std::uint32_t listen_socket_version,
		span<aux::listen_socket_handle const> sockets,
		bool complete_sent);

	// Walks the trackers in tier order, independently for each lane (see
	// lane_state), and calls ``send`` with every announce_slot selected
	// according to ``flags`` that is due at ``now``. ``supported`` filters
	// out trackers that can't be used. Returns the earliest time a selected
	// slot that isn't currently updating becomes due, or max() if there is
	// none. When ``send`` doesn't announce, slots due now make the return
	// value <= ``now``.
	time_point32 select_announces(time_point32 now,
		announce_flags_t flags,
		std::function<bool(aux::announce_entry const&)> const& supported,
		std::function<void(announce_slot const&)> const& send);

	// sets the scrape fields of ``a``, which must belong to a tracker in this
	// list. Negative fields in ``s`` are ignored.
	void set_scrape(aux::announce_infohash& a, scrape_counts const& s);

	// the largest value of each scrape field across all slots
	scrape_counts const& scrape_max() const { return m_scrape_max; }

	// TODO: make these iterators const
	iterator begin() { return m_trackers.begin(); }
	iterator end() { return m_trackers.end(); }

	const_iterator begin() const { return m_trackers.begin(); }
	const_iterator end() const { return m_trackers.end(); }

	aux::announce_entry const* find(int const idx) const;
	aux::announce_entry* find(int const idx);

private:
	// a lane is one (listen socket, info hash version) pair. Tracker selection
	// runs independently per lane, so each socket and version gets announced
	// through its own working tracker. A slot belongs to the lane of its
	// endpoint's socket and its version.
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

	scrape_counts compute_scrape_max() const;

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

	// maintained incrementally, since recomputing it on every tracker
	// response is quadratic in the number of trackers per announce round
	scrape_counts m_scrape_max;

	// scratch space for select_announces(), kept to avoid an allocation per
	// call
	std::vector<lane_state> m_lanes;

	// the listen socket version every tracker's endpoints were last refreshed
	// against. 0 means some tracker may not have been refreshed yet.
	std::uint32_t m_listen_socket_version = 0;

#if TORRENT_USE_ASSERTS
	// select_announces() is not re-entrant, ``send`` must not end up calling
	// back into it, or mutate the tracker list
	bool m_in_select = false;
#endif
};
}
#endif
