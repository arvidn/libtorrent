/*

Copyright (c) 2016, Steven Siloti
Copyright (c) 2003-2005, 2007-2009, 2011-2012, 2014-2021, Arvid Norberg
Copyright (c) 2004, Magnus Jonsson
Copyright (c) 2009, Daniel Wallin
Copyright (c) 2015, Mikhail Titov
Copyright (c) 2016-2017, 2020-2021, Alden Torres
Copyright (c) 2020, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_POLICY_HPP_INCLUDED
#define TORRENT_POLICY_HPP_INCLUDED

#include <algorithm>
#include <utility>

#include "libtorrent/fwd.hpp"
#include "libtorrent/aux_/string_util.hpp" // for allocate_string_copy
#include "libtorrent/aux_/request_blocks.hpp" // for source_rank

#include "libtorrent/aux_/torrent_peer.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/aux_/invariant_check.hpp"
#include "libtorrent/aux_/ip_voter.hpp"
#include "libtorrent/config.hpp"
#include "libtorrent/aux_/debug.hpp"
#include "libtorrent/peer_connection_interface.hpp"
#include "libtorrent/aux_/deque.hpp"
#include "libtorrent/peer_info.hpp" // for peer_source_flags_t
#include "libtorrent/string_view.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/pex_flags.hpp"

namespace libtorrent::aux {

	struct torrent_peer_allocator_interface;

	// this object is used to communicate torrent state and
	// some configuration to the peer_list object. This make
	// the peer_list type not depend on the torrent type directly.
	struct torrent_state
	{
		bool is_finished = false;
		bool allow_multiple_connections_per_ip = false;

		// this is set by peer_list::add_peer to either true or false
		// true means the peer we just added was new, false means
		// we already knew about the peer
		bool first_time_seen = false;

		int max_peerlist_size = 1000;
		int min_reconnect_time = 60;

		// the number of iterations over the peer list for this operation
		int loop_counter = 0;

		// these are used only by find_connect_candidates in order
		// to implement peer ranking. See:
		// http://blog.libtorrent.org/2012/12/swarm-connectivity/
		aux::external_ip ip;
		int port = 0;

		// the number of times a peer must fail before it's no longer considered
		// a connect candidate
		int max_failcount = 3;

#if TORRENT_USE_I2P
		// set when the torrent can't start any more i2p destination lookups.
		// Peers whose destination hasn't been resolved are then skipped as
		// connect candidates
		bool skip_unresolved_i2p = false;
#endif

		// if any peer were removed during this call, they are returned in
		// this vector. They have been freed, so the caller must make sure there
		// are no references to them anywhere, see torrent::peers_erased()
		std::vector<torrent_peer*> erased;
	};

	struct erase_peer_flags_tag;
	using erase_peer_flags_t = flags::bitfield_flag<std::uint8_t, erase_peer_flags_tag>;

	struct TORRENT_EXTRA_EXPORT peer_list : single_threaded
	{
		explicit peer_list(torrent_peer_allocator_interface& alloc);
		~peer_list();

		void clear();

		// not copyable
		peer_list(peer_list const&) = delete;
		peer_list& operator=(peer_list const&) = delete;

		using peers_t = aux::deque<torrent_peer*>;
		using iterator = peers_t::iterator;
		using const_iterator = peers_t::const_iterator;

		// These functions may erase entries from the peer list. The protocol
		// for calling them is:
		//
		// * pass a torrent_state freshly built by torrent::get_peer_list_state()
		// * erased entries are freed and returned in state->erased. Pass them to
		//   torrent::peers_erased(), regardless of the return value, to clear
		//   the pointers the piece picker and smart_ban hold to them
		// * don't use any torrent_peer pointer obtained before the call, other
		//   than the one returned, it may have been erased. This includes the
		//   torrent_peer passed to update_peer_port() when it returns false, and
		//   the one belonging to the connection passed to connection_closed()
		// * new_connection(), update_peer_port(), apply_ip_filter() and
		//   apply_port_filter() may disconnect other peer connections. That
		//   re-enters torrent::remove_peer() before they return, so don't hold
		//   iterators into the torrent's connections or into this peer list
		//   across the call
#if TORRENT_USE_I2P
		// destination is the binary destination and must be valid
		torrent_peer* add_i2p_peer(span<char const> destination,
			peer_source_flags_t src,
			pex_flags_t flags,
			torrent_state* state);

		// adds a peer only known by the hash of its destination. Its
		// destination has to be resolved before connecting to it
		torrent_peer* add_i2p_peer(sha256_hash const& dest_hash,
			peer_source_flags_t src,
			pex_flags_t flags,
			torrent_state* state);

		torrent_peer* find_i2p_peer(sha256_hash const& dest_hash) const;

		// dest must be a valid binary destination whose hash is p's destination
		// hash
		void set_i2p_destination(torrent_peer* p, span<char const> dest);
#endif
#if TORRENT_USE_RTC
		torrent_peer* add_rtc_peer(tcp::endpoint const& remote,
			peer_source_flags_t src,
			pex_flags_t flags,
			torrent_state* state);
#endif
		// this is called once for every torrent_peer we get from
		// the tracker, pex, lsd or dht.
		torrent_peer* add_peer(tcp::endpoint const& remote
			, peer_source_flags_t, pex_flags_t, torrent_state*);
		// false means duplicate connection, p's connection has been
		// disconnected and p has been erased
		bool update_peer_port(
			int port, torrent_peer* p, peer_source_flags_t src, torrent_state* state);
		// called when an incoming connection is accepted
		// false means the connection was refused or failed
		bool new_connection(peer_connection_interface& c, int session_time, torrent_state* state);
		// the given connection was just closed
		void connection_closed(const peer_connection_interface& c
			, int session_time, torrent_state* state);
		// these return the endpoints of the connections they disconnected
		std::vector<address> apply_ip_filter(ip_filter const& filter, torrent_state* state);
		std::vector<tcp::endpoint> apply_port_filter(
			port_filter const& filter, torrent_state* state);
		torrent_peer* connect_one_peer(int session_time, torrent_state* state);
		void erase_peer(torrent_peer* p, torrent_state* state);
		void erase_peer(iterator i, torrent_state* state);

		bool ban_peer(torrent_peer* p);
		void set_connection(torrent_peer* p, peer_connection_interface* c);
		void set_failcount(torrent_peer* p, int f);
		void inc_failcount(torrent_peer* p);

		void set_seed(torrent_peer* p, bool s);
		void set_upload_only(torrent_peer* p, bool s);

		// this clears all cached peer priorities. It's called when
		// our external IP changes
		void clear_peer_prio();

#if TORRENT_USE_ASSERTS
		bool has_connection(const peer_connection_interface* p);
#endif
#if TORRENT_USE_INVARIANT_CHECKS
		void check_invariant() const;
#endif

		int num_peers() const { return int(m_peers.size()); }
		int num_candidate_cache() const { return int(m_candidate_cache.size()); }

		iterator begin() { return m_peers.begin(); }
		iterator end() { return m_peers.end(); }
		const_iterator begin() const { return m_peers.begin(); }
		const_iterator end() const { return m_peers.end(); }

		std::pair<iterator, iterator> find_peers(address const& a)
		{
#if TORRENT_USE_I2P
			if (a == address())
				return std::pair<iterator, iterator>(m_peers.end(), m_peers.end());
#endif
			return std::equal_range(
				m_peers.begin(), m_peers.end(), a, peer_address_compare());
		}

		std::pair<const_iterator, const_iterator> find_peers(address const& a) const
		{
			return std::equal_range(
				m_peers.begin(), m_peers.end(), a, peer_address_compare());
		}

		bool has_peer(torrent_peer const* p) const;

		int num_seeds() const { return int(m_num_seeds); }
		int num_connect_candidates() const { return m_num_connect_candidates; }

		void set_max_failcount(torrent_state* st);

	private:

		void recalculate_connect_candidates(torrent_state* state);

		void update_connect_candidates(int delta);

		void update_peer(torrent_peer* p, peer_source_flags_t src
			, pex_flags_t flags, tcp::endpoint const& remote);
		bool insert_peer(torrent_peer* p, iterator iter
			, pex_flags_t flags, torrent_state* state);

		void mark_duplicate_prefix(iterator new_peer, torrent_state* state);
		std::pair<int, int> prefix_run(iterator pos, torrent_peer const& p) const;

		void find_connect_candidates(std::vector<torrent_peer*>& peers
			, int session_time, torrent_state* state);

		bool is_connect_candidate(torrent_peer const& p) const;
		bool is_erase_candidate(torrent_peer const& p) const;
		bool is_force_erase_candidate(torrent_peer const& pe) const;
		bool should_erase_immediately(torrent_peer const& p) const;

		void disconnect_and_erase(
			span<torrent_peer* const> peers, error_code const& ec, torrent_state* state);

		static inline constexpr erase_peer_flags_t force_erase = 1_bit;
		void erase_peers(torrent_state* state, erase_peer_flags_t flags = {});

		peers_t m_peers;

		// this should be nullptr for the most part. It's set
		// to point to a valid torrent_peer object if that
		// object needs to be kept alive. If we ever feel
		// like removing a torrent_peer from m_peers, we
		// first check if the peer matches this one, and
		// if so, don't delete it.
		torrent_peer* m_locked_peer;

		// the peer allocator, as stored from the constructor
		// this must be available in the destructor to free all peers
		torrent_peer_allocator_interface& m_peer_allocator;

		// the number of seeds in the torrent_peer list
		std::uint32_t m_num_seeds:31;

		// this was the state of the torrent the
		// last time we recalculated the number of
		// connect candidates. Since seeds (or upload
		// only) peers are not connect candidates
		// when we're finished, the set depends on
		// this state. Every time m_torrent->is_finished()
		// is different from this state, we need to
		// recalculate the connect candidates.
		std::uint32_t m_finished:1;

		// since the torrent_peer list can grow too large
		// to scan all of it, start at this index
		int m_round_robin = 0;

		// a list of good connect candidates
		std::vector<torrent_peer*> m_candidate_cache;

		// The number of peers in our torrent_peer list
		// that are connect candidates. i.e. they're
		// not already connected and they have not
		// yet reached their max try count and they
		// have the connectable state (we have a listen
		// port for them).
		int m_num_connect_candidates = 0;

		// if a peer has failed this many times or more, we don't consider
		// it a connect candidate anymore.
		int m_max_failcount = 3;
	};

}

#endif // TORRENT_POLICY_HPP_INCLUDED
