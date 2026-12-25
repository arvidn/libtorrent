/*

Copyright (c) 2003-2022, Arvid Norberg
Copyright (c) 2004, Magnus Jonsson
Copyright (c) 2009, Daniel Wallin
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2018, Steven Siloti
Copyright (c) 2020-2021, Paul-Louis Ageneau
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <functional>

#include "libtorrent/aux_/peer_connection.hpp"
#include "libtorrent/aux_/web_peer_connection.hpp"
#include "libtorrent/aux_/peer_list.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/socket_type.hpp"
#include "libtorrent/aux_/invariant_check.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/aux_/session_interface.hpp"
#include "libtorrent/peer_info.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/extensions.hpp"
#include "libtorrent/ip_filter.hpp"
#include "libtorrent/aux_/torrent_peer_allocator.hpp"
#include "libtorrent/aux_/ip_voter.hpp" // for external_ip
#include "libtorrent/aux_/ip_helpers.hpp" // for is_v6
#include "libtorrent/aux_/escape_string.hpp" // for base64encode_i2p
#include "libtorrent/hex.hpp" // for to_hex
#include "libtorrent/hasher.hpp" // for hasher256

#if TORRENT_USE_ASSERTS
#include "libtorrent/aux_/socket_io.hpp" // for print_endpoint
#endif

#ifndef TORRENT_DISABLE_LOGGING
#include "libtorrent/aux_/socket_io.hpp" // for print_endpoint
#endif

using namespace std::placeholders;

namespace {

	using namespace libtorrent;

	struct match_peer_endpoint
	{
		match_peer_endpoint(address const& addr, std::uint16_t port)
			: m_addr(addr), m_port(port)
		{}

		bool operator()(aux::torrent_peer const* p) const
		{
			TORRENT_ASSERT(p->in_use);
			return p->address() == m_addr && p->port == m_port;
		}

		address const& m_addr;
		std::uint16_t m_port;
	};

	// this returns true if lhs is a better erase candidate than rhs
	bool compare_peer_erase(aux::torrent_peer const& lhs, aux::torrent_peer const& rhs)
	{
		TORRENT_ASSERT(lhs.connection == nullptr);
		TORRENT_ASSERT(rhs.connection == nullptr);

		// primarily, prefer getting rid of peers we've already tried and failed
		if (lhs.failcount != rhs.failcount)
			return lhs.failcount > rhs.failcount;

		if (lhs.duplicate_prefix != rhs.duplicate_prefix)
			return lhs.duplicate_prefix > rhs.duplicate_prefix;

		bool const lhs_resume_data_source = lhs.peer_source() == peer_info::resume_data;
		bool const rhs_resume_data_source = rhs.peer_source() == peer_info::resume_data;

		// prefer to drop peers whose only source is resume data
		if (lhs_resume_data_source != rhs_resume_data_source)
			return int(lhs_resume_data_source) > int(rhs_resume_data_source);

		bool const lhs_connectable = bool(lhs.flags & aux::torrent_peer::connectable);
		bool const rhs_connectable = bool(rhs.flags & aux::torrent_peer::connectable);
		if (lhs_connectable != rhs_connectable)
			return int(lhs_connectable) < int(rhs_connectable);

		// prefer to drop peers that have a history of sending us
		// corrupt data
		return lhs.hashfails > rhs.hashfails;
	}

	// this returns true if lhs is a better connect candidate than rhs
	bool compare_peer(aux::torrent_peer const* lhs, aux::torrent_peer const* rhs
		, aux::external_ip const& external, int const external_port, bool const finished)
	{
		// prefer peers with lower failcount
		if (lhs->failcount != rhs->failcount)
			return lhs->failcount < rhs->failcount;

		// Local peers should always be tried first
		bool const lhs_local = aux::is_local(lhs->address());
		bool const rhs_local = aux::is_local(rhs->address());
		if (lhs_local != rhs_local) return int(lhs_local) > int(rhs_local);

		if (lhs->duplicate_prefix != rhs->duplicate_prefix)
			return lhs->duplicate_prefix < rhs->duplicate_prefix;

		if (lhs->last_connected != rhs->last_connected)
			return lhs->last_connected < rhs->last_connected;

		if (finished && ((lhs->flags ^ rhs->flags) & aux::torrent_peer::maybe_upload_only))
		{
			// if we're finished, de-prioritze peers we think may be seeds
			// since being upload-only doesn't necessarily mean it's a good peer
			// to be connected to as a downloader, we don't prioritize the
			// inverse when we're not finished
			return bool(rhs->flags & aux::torrent_peer::maybe_upload_only);
		}

		int const lhs_rank = aux::source_rank(lhs->peer_source());
		int const rhs_rank = aux::source_rank(rhs->peer_source());
		if (lhs_rank != rhs_rank) return lhs_rank > rhs_rank;

		std::uint32_t const lhs_peer_rank = lhs->rank(external, external_port);
		std::uint32_t const rhs_peer_rank = rhs->rank(external, external_port);
		return lhs_peer_rank > rhs_peer_rank;
	}

	// whether o is in the same /56 as p
	bool same_prefix(aux::torrent_peer const& p, aux::torrent_peer const& o)
	{
		TORRENT_ASSERT(p.address_type() == aux::peer_address_type::ipv6);
		if (o.address_type() != aux::peer_address_type::ipv6)
			return false;
		auto const& a = static_cast<aux::ipv6_peer const&>(p).addr;
		auto const& b = static_cast<aux::ipv6_peer const&>(o).addr;
		return std::equal(a.begin(), a.begin() + 7, b.begin());
	}

	bool deferred_i2p_peer(aux::torrent_peer const& p, aux::torrent_state const& state)
	{
#if TORRENT_USE_I2P
		return state.skip_unresolved_i2p && p.address_type() == aux::peer_address_type::i2p
			&& p.dest().empty();
#else
		TORRENT_UNUSED(p);
		TORRENT_UNUSED(state);
		return false;
#endif
	}

} // anonymous namespace

namespace libtorrent::aux {

	peer_list::peer_list(torrent_peer_allocator_interface& alloc)
		: m_locked_peer(nullptr)
		, m_peer_allocator(alloc)
		, m_num_seeds(0)
		, m_finished(0)
	{
		thread_started();
	}

	void peer_list::clear()
	{
		for (auto* p : m_peers)
			m_peer_allocator.free_peer_entry(p);
		m_peers.clear();
		m_candidate_cache.clear();
		m_num_connect_candidates = 0;
		m_num_seeds = 0;
	}

	peer_list::~peer_list()
	{
		for (auto* p : m_peers)
			m_peer_allocator.free_peer_entry(p);
	}

	void peer_list::set_max_failcount(torrent_state* state)
	{
		INVARIANT_CHECK;
		if (state->max_failcount == m_max_failcount) return;

		recalculate_connect_candidates(state);
	}

	// disconnects and removes all peers that are now filtered fills in 'erased'
	// with torrent_peer pointers that were removed from the peer list. Any
	// references to these peers must be cleared immediately after this call
	// returns. For instance, in the piece picker.
	std::vector<address> peer_list::apply_ip_filter(ip_filter const& filter, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		std::vector<address> banned;
		std::vector<torrent_peer*> blocked;
		for (torrent_peer* const p : m_peers)
		{
			if (p == m_locked_peer)
				continue;
#if TORRENT_USE_I2P
			if (p->address_type() == peer_address_type::i2p)
				continue;
#endif
			if ((filter.access(p->address()) & ip_filter::blocked) == 0)
				continue;
			if (p->connection)
				banned.push_back(p->connection->remote().address());
			blocked.push_back(p);
		}
		disconnect_and_erase(blocked, errors::banned_by_ip_filter, state);
		return banned;
	}

	void peer_list::clear_peer_prio()
	{
		INVARIANT_CHECK;
		for (auto& p : m_peers)
			p->peer_rank = 0;
	}

	// disconnects and removes all peers that are now filtered
	// fills in 'erased' with torrent_peer pointers that were removed
	// from the peer list. Any references to these peers must be cleared
	// immediately after this call returns. For instance, in the piece picker.
	std::vector<tcp::endpoint> peer_list::apply_port_filter(
		port_filter const& filter, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		std::vector<tcp::endpoint> banned;
		std::vector<torrent_peer*> blocked;
		for (torrent_peer* const p : m_peers)
		{
			if (p == m_locked_peer)
				continue;
#if TORRENT_USE_I2P
			if (p->address_type() == peer_address_type::i2p)
				continue;
#endif
#if TORRENT_USE_RTC
			// we never initiate connections to rtc peers, and the remote port
			// of a WebRTC connection is not a service port the filter protects
			if (p->address_type() == peer_address_type::rtc)
				continue;
#endif
			if ((filter.access(p->port) & port_filter::blocked) == 0)
				continue;
			if (p->connection)
				banned.push_back(p->connection->remote());
			blocked.push_back(p);
		}
		disconnect_and_erase(blocked, errors::banned_by_port_filter, state);
		return banned;
	}

	void peer_list::disconnect_and_erase(
		span<torrent_peer* const> const peers, error_code const& ec, torrent_state* state)
	{
		// disconnect all of them before erasing any entry. Disconnecting
		// re-enters torrent::remove_peer(), which must not run while the piece
		// picker still refers to entries we've already freed. Each entry is
		// locked while it's disconnected, to keep connection_closed() from
		// erasing it, since we hold pointers to them
		TORRENT_ASSERT(m_locked_peer == nullptr);
		for (torrent_peer* const p : peers)
		{
			if (p->connection == nullptr)
				continue;
			m_locked_peer = p;
			p->connection->disconnect(ec, operation_t::bittorrent);
			m_locked_peer = nullptr;
		}

		for (torrent_peer* const p : peers)
		{
			TORRENT_ASSERT(
				p->connection == nullptr || p->connection->peer_info_struct() == nullptr);
			erase_peer(p, state);
		}
	}

	void peer_list::erase_peer(torrent_peer* p, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		TORRENT_ASSERT(p->in_use);
		TORRENT_ASSERT(m_locked_peer != p);

		auto const range = std::equal_range(m_peers.begin(), m_peers.end(), p, peer_address_compare{});
		auto const iter = std::find(range.first, range.second, p);
		if (iter == range.second) return;
		erase_peer(iter, state);
	}

	// any peer that is erased from m_peers will be
	// erased through this function. This way we can make
	// sure that any references to the peer are removed
	// as well, such as in the piece picker.
	void peer_list::erase_peer(iterator i, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;
		TORRENT_ASSERT(i != m_peers.end());
		TORRENT_ASSERT(m_locked_peer != *i);

		state->erased.push_back(*i);
		if ((*i)->flags & torrent_peer::seed)
		{
			TORRENT_ASSERT(m_num_seeds > 0);
			--m_num_seeds;
		}
		if (is_connect_candidate(**i))
			update_connect_candidates(-1);
		TORRENT_ASSERT(m_num_connect_candidates < int(m_peers.size()));
		if (m_round_robin > i - m_peers.begin()) --m_round_robin;
		if (m_round_robin >= int(m_peers.size())) m_round_robin = 0;

		// if this peer is in the connect candidate
		// cache, erase it from there as well
		auto const ci = std::find(m_candidate_cache.begin(), m_candidate_cache.end(), *i);
		if (ci != m_candidate_cache.end()) m_candidate_cache.erase(ci);

		m_peer_allocator.free_peer_entry(*i);
		m_peers.erase(i);
	}

	bool peer_list::should_erase_immediately(torrent_peer const& p) const
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(p.in_use);
		if (&p == m_locked_peer) return false;
		return p.peer_source() == peer_info::resume_data;
	}

	bool peer_list::is_erase_candidate(torrent_peer const& pe) const
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(pe.in_use);
		if (&pe == m_locked_peer) return false;
		if (pe.connection) return false;
		// otherwise a flood of untried entries would be immune to eviction
		if (pe.duplicate_prefix)
			return true;
		if (is_connect_candidate(pe)) return false;

		return (pe.failcount > 0)
			|| (pe.peer_source() == peer_info::resume_data);
	}

	bool peer_list::is_force_erase_candidate(torrent_peer const& pe) const
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(pe.in_use);
		if (&pe == m_locked_peer) return false;
		return pe.connection == nullptr;
	}

	void peer_list::erase_peers(torrent_state* state, erase_peer_flags_t const flags)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		int max_peerlist_size = state->max_peerlist_size;

		if (max_peerlist_size == 0 || m_peers.empty()) return;

		int erase_candidate = -1;
		int force_erase_candidate = -1;

		if (bool(m_finished) != state->is_finished)
			recalculate_connect_candidates(state);

		int round_robin = aux::numeric_cast<int>(random(std::uint32_t(m_peers.size() - 1)));

		int low_watermark = max_peerlist_size * 95 / 100;
		if (low_watermark == max_peerlist_size) --low_watermark;

		for (int iterations = std::min(int(m_peers.size()), 300);
			iterations > 0; --iterations)
		{
			if (int(m_peers.size()) < low_watermark)
				break;

			if (round_robin == int(m_peers.size())) round_robin = 0;

			torrent_peer& pe = *m_peers[round_robin];
			TORRENT_ASSERT(pe.in_use);
			int const current = round_robin;

			if (is_erase_candidate(pe)
				&& (erase_candidate == -1
					|| !compare_peer_erase(*m_peers[erase_candidate], pe)))
			{
				if (should_erase_immediately(pe))
				{
					if (erase_candidate > current) --erase_candidate;
					if (force_erase_candidate > current) --force_erase_candidate;
					TORRENT_ASSERT(current >= 0 && current < int(m_peers.size()));
					erase_peer(m_peers.begin() + current, state);
					continue;
				}
				else
				{
					erase_candidate = current;
				}
			}
			if (is_force_erase_candidate(pe)
				&& (force_erase_candidate == -1
					|| !compare_peer_erase(*m_peers[force_erase_candidate], pe)))
			{
				force_erase_candidate = current;
			}

			++round_robin;
		}

		if (erase_candidate > -1)
		{
			TORRENT_ASSERT(erase_candidate >= 0 && erase_candidate < int(m_peers.size()));
			erase_peer(m_peers.begin() + erase_candidate, state);
		}
		else if ((flags & force_erase) && force_erase_candidate > -1)
		{
			TORRENT_ASSERT(force_erase_candidate >= 0 && force_erase_candidate < int(m_peers.size()));
			erase_peer(m_peers.begin() + force_erase_candidate, state);
		}
	}

	// returns true if the peer was actually banned
	bool peer_list::ban_peer(torrent_peer* p)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		TORRENT_ASSERT(p->in_use);

		if (is_connect_candidate(*p))
			update_connect_candidates(-1);

		p->flags |= torrent_peer::banned;
		TORRENT_ASSERT(!is_connect_candidate(*p));
		return true;
	}

	void peer_list::set_connection(torrent_peer* p, peer_connection_interface* c)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		TORRENT_ASSERT(p->in_use);
		TORRENT_ASSERT(c);

		const bool was_conn_cand = is_connect_candidate(*p);
		p->connection = c;
		// now that we're connected, no need to assume the peer is a seed
		// anymore. We'll soon know.
		p->flags &= ~torrent_peer::maybe_upload_only;
		if (was_conn_cand) update_connect_candidates(-1);
	}

	void peer_list::inc_failcount(torrent_peer* p)
	{
		INVARIANT_CHECK;
		// failcount is a 5 bit value
		if (p->failcount == 31) return;

		bool const was_conn_cand = is_connect_candidate(*p);
		++p->failcount;
		if (was_conn_cand && !is_connect_candidate(*p))
			update_connect_candidates(-1);
	}

	void peer_list::set_failcount(torrent_peer* p, int const f)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		TORRENT_ASSERT(p->in_use);
		bool const was_conn_cand = is_connect_candidate(*p);
		p->failcount = aux::numeric_cast<std::uint32_t>(f);
		if (was_conn_cand != is_connect_candidate(*p))
		{
			update_connect_candidates(was_conn_cand ? -1 : 1);
		}
	}

	bool peer_list::is_connect_candidate(torrent_peer const& p) const
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(p.in_use);
		if (p.connection || p.flags & (torrent_peer::banned | torrent_peer::web_seed)
			|| !(p.flags & torrent_peer::connectable)
			|| (p.flags & (torrent_peer::seed | torrent_peer::upload_only) && m_finished)
			|| int(p.failcount) >= m_max_failcount)
			return false;

#if TORRENT_USE_RTC
		// unsolicited connections over RTC  is not possible
		if (p.address_type() == peer_address_type::rtc)
			return false;
#endif

		return true;
	}

	void peer_list::find_connect_candidates(std::vector<torrent_peer*>& peers
		, int session_time, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		const int candidate_count = 10;
		peers.reserve(candidate_count);

		int erase_candidate = -1;

		if (bool(m_finished) != state->is_finished)
			recalculate_connect_candidates(state);

		aux::external_ip const& external = state->ip;
		int external_port = state->port;

		if (m_round_robin >= int(m_peers.size())) m_round_robin = 0;

		int max_peerlist_size = state->max_peerlist_size;

		// TODO: 2 it would be nice if there was a way to iterate over these
		// torrent_peer objects in the order they are allocated in the pool
		// instead. It would probably be more efficient
		for (int iterations = std::min(int(m_peers.size()), 300); iterations > 0; --iterations)
		{
			++state->loop_counter;

			if (m_round_robin >= int(m_peers.size())) m_round_robin = 0;

			torrent_peer& pe = *m_peers[m_round_robin];
			TORRENT_ASSERT(pe.in_use);
			int current = m_round_robin;

			// if the number of peers is growing large
			// we need to start weeding.

			if (int(m_peers.size()) >= max_peerlist_size * 0.95
				&& max_peerlist_size > 0)
			{
				if (is_erase_candidate(pe)
					&& (erase_candidate == -1
						|| !compare_peer_erase(*m_peers[erase_candidate], pe)))
				{
					if (should_erase_immediately(pe))
					{
						if (erase_candidate > current) --erase_candidate;
						erase_peer(m_peers.begin() + current, state);
						continue;
					}
					else
					{
						erase_candidate = current;
					}
				}
			}

			++m_round_robin;

			if (!is_connect_candidate(pe)) continue;
			if (deferred_i2p_peer(pe, *state))
				continue;

			if (pe.last_connected
				&& session_time - pe.last_connected <
				(int(pe.failcount) + 1) * state->min_reconnect_time)
				continue;

			// compare peer returns true if lhs is better than rhs. In this
			// case, it returns true if the current candidate is better than
			// pe, which is the peer m_round_robin points to. If it is, just
			// keep looking.
			if (peers.size() == candidate_count
				&& compare_peer(peers.back(), &pe, external, external_port, m_finished)) continue;

			if (peers.size() >= candidate_count)
				peers.resize(candidate_count - 1);

			// insert this candidate sorted into peers
			auto const i = std::lower_bound(peers.begin(), peers.end()
				, &pe, std::bind(&compare_peer, _1, _2, std::cref(external), external_port, bool(m_finished)));

			peers.insert(i, &pe);
		}

		if (erase_candidate > -1)
		{
			erase_peer(m_peers.begin() + erase_candidate, state);
		}
	}

	bool peer_list::new_connection(peer_connection_interface& c, int session_time
		, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
//		TORRENT_ASSERT(!c.is_outgoing());

		INVARIANT_CHECK;

		iterator iter;
		torrent_peer* i = nullptr;

#if TORRENT_USE_I2P
		span<char const> const i2p_dest = c.destination();
#else
		span<char const> const i2p_dest;
#endif

		bool found = false;
		// this check doesn't support i2p peers
		if (state->allow_multiple_connections_per_ip && i2p_dest.empty())
		{
			auto const& remote = c.remote();
			auto const addr = remote.address();
			auto const range = find_peers(addr);
			iter = std::find_if(range.first, range.second, match_peer_endpoint(addr, remote.port()));

			if (iter != range.second)
			{
				TORRENT_ASSERT((*iter)->in_use);
				found = true;
			}
		}
		else
		{
#if TORRENT_USE_I2P
			if (!i2p_dest.empty())
			{
				sha256_hash const dest_hash = c.destination_hash();
				iter = std::lower_bound(
					m_peers.begin(), m_peers.end(), dest_hash, peer_address_compare());

				if (iter != m_peers.end() && (*iter)->address_type() == peer_address_type::i2p
					&& (*iter)->destination_hash() == dest_hash)
				{
					TORRENT_ASSERT((*iter)->in_use);
					found = true;
				}
			}
			else
#endif
			{
				iter = std::lower_bound(
					m_peers.begin(), m_peers.end()
					, c.remote().address(), peer_address_compare()
					);

				if (iter != m_peers.end() && (*iter)->address() == c.remote().address())
				{
					TORRENT_ASSERT((*iter)->in_use);
					found = true;
				}
			}
		}

		// make sure the iterator we got is properly sorted relative
		// to the connection's address
//		TORRENT_ASSERT(m_peers.empty()
//			|| (iter == m_peers.end() && (*(iter-1))->address() < c.remote().address())
//			|| (iter != m_peers.end() && c.remote().address() < (*iter)->address())
//			|| (iter != m_peers.end() && iter != m_peers.begin() && (*(iter-1))->address() < c.remote().address()));

		if (found)
		{
			i = *iter;
			TORRENT_ASSERT(i->in_use);
#if TORRENT_USE_I2P
			if (!i2p_dest.empty() && i->dest().empty())
				set_i2p_destination(i, i2p_dest);
#endif
			TORRENT_ASSERT(i->connection != &c);
			TORRENT_ASSERT(i->address() == c.remote().address());

#ifndef TORRENT_DISABLE_LOGGING
			if (i->connection != nullptr && c.should_log(peer_log_alert::info))
			{
#if TORRENT_USE_I2P
				if (!i2p_dest.empty())
				{
					c.peer_log(peer_log_alert::info,
						peer_log_alert::duplicate_peer,
						"destination: \"%s\"",
						base64encode_i2p(i2p_dest).c_str());
				}
				else
#endif
				{
					c.peer_log(peer_log_alert::info, peer_log_alert::duplicate_peer, "this: \"%s\" that: \"%s\""
						, print_address(c.remote().address()).c_str()
						, print_address(i->address()).c_str());
				}
			}
#endif
			if (i->flags & torrent_peer::banned)
			{
				c.disconnect(errors::peer_banned, operation_t::bittorrent);
				return false;
			}

			if (i->connection != nullptr)
			{
				bool self_connection = false;
#if TORRENT_USE_I2P
				if (!i2p_dest.empty())
				{
					self_connection = c.local_i2p_endpoint() == c.destination_hash();
				}
				else
#endif
				{
					self_connection = i->connection->remote() == c.local_endpoint()
					|| i->connection->local_endpoint() == c.remote();
				}

				if (self_connection)
				{
					c.disconnect(errors::self_connection, operation_t::bittorrent, peer_connection_interface::failure);
					TORRENT_ASSERT(i->connection->peer_info_struct() == i);
					i->connection->disconnect(errors::self_connection, operation_t::bittorrent, peer_connection_interface::failure);
					TORRENT_ASSERT(i->connection == nullptr);
					return false;
				}

				TORRENT_ASSERT(i->connection != &c);
				// the new connection is a local (outgoing) connection
				// or the current one is already connected
				if (i->connection->is_outgoing() == c.is_outgoing())
				{
					// if the other end connected to us both times, just drop
					// the second one. Or if we made both connections.
					c.disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
					return false;
				}
				else if (i->connection->failed())
				{
					// the existing connection is going away, keep the new one
					TORRENT_ASSERT(m_locked_peer == nullptr);
					m_locked_peer = i;
					i->connection->disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
					m_locked_peer = nullptr;
				}
#if TORRENT_USE_I2P
				else if (!i2p_dest.empty())
				{
					// duplicate connection resolution for i2p connections is
					// simple. The end with the smaller destination hash keeps its
					// outgoing connection. Both ends compute the same hashes, so
					// they agree on which connection to close

					sha256_hash const& our_hash = c.local_i2p_endpoint();
					sha256_hash const other_hash = c.destination_hash();

					bool const disconnect1 = c.is_outgoing() == (other_hash < our_hash);

#ifndef TORRENT_DISABLE_LOGGING
					if (c.should_log(peer_log_alert::info))
					{
						std::string const our_hex = aux::to_hex(our_hash);
						std::string const other_hex = aux::to_hex(other_hash);
						c.peer_log(peer_log_alert::info,
							peer_log_alert::duplicate_peer_resolution,
							"our: %s other: %s disconnecting: %s",
							our_hex.c_str(),
							other_hex.c_str(),
							disconnect1 ? "yes" : "no");
						i->connection->peer_log(peer_log_alert::info,
							peer_log_alert::duplicate_peer_resolution,
							"our: %s other: %s disconnecting: %s",
							our_hex.c_str(),
							other_hex.c_str(),
							disconnect1 ? "no" : "yes");
					}
#endif

					if (disconnect1)
					{
						c.disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
						return false;
					}
					TORRENT_ASSERT(m_locked_peer == nullptr);
					m_locked_peer = i;
					i->connection->disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
					m_locked_peer = nullptr;
				}
#endif
				else
				{
					// at this point, we need to disconnect either
					// i->connection or c. In order for both this client
					// and the client on the other end to decide to
					// disconnect the same one, we need a consistent rule to
					// select which one.

					bool const outgoing1 = c.is_outgoing();

					// for this, we compare our ports and whoever has the lower port
					// should be the one keeping its outgoing connection. Since
					// outgoing ports are selected at random by the OS, we need to
					// be careful to only look at the target end of a connection for
					// the endpoint.

					int const our_port = outgoing1 ? i->connection->local_endpoint().port() : c.local_endpoint().port();
					int const other_port = outgoing1 ? c.remote().port() : i->connection->remote().port();

					// decide which peer connection to disconnect
					// if the ports are equal, pick on at random
					bool const disconnect1 = ((our_port < other_port) && !outgoing1)
						|| ((our_port > other_port) && outgoing1)
						|| ((our_port == other_port) && random(1));

#ifndef TORRENT_DISABLE_LOGGING
					if (c.should_log(peer_log_alert::info))
					{
						c.peer_log(peer_log_alert::info, peer_log_alert::duplicate_peer_resolution
							, "our: %d other: %d disconnecting: %s"
							, our_port, other_port, disconnect1 ? "yes" : "no");
						i->connection->peer_log(peer_log_alert::info, peer_log_alert::duplicate_peer_resolution
							, "our: %d other: %d disconnecting: %s"
							, our_port, other_port, disconnect1 ? "no" : "yes");
					}
#endif

					if (disconnect1)
					{
						c.disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
						return false;
					}
					TORRENT_ASSERT(m_locked_peer == nullptr);
					m_locked_peer = i;
					i->connection->disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
					m_locked_peer = nullptr;
				}
			}

			if (is_connect_candidate(*i))
				update_connect_candidates(-1);
		}
		else
		{
			// we don't have any info about this peer.
			// add a new entry

			if (state->max_peerlist_size
				&& int(m_peers.size()) >= state->max_peerlist_size)
			{
				// this may invalidate our iterator!
				erase_peers(state, force_erase);
				if (int(m_peers.size()) >= state->max_peerlist_size)
				{
					c.disconnect(errors::too_many_connections, operation_t::bittorrent);
					return false;
				}
				// restore it
				iter = std::lower_bound(
					m_peers.begin(), m_peers.end()
					, c.remote().address(), peer_address_compare()
				);
			}

#if TORRENT_USE_I2P
			if (!i2p_dest.empty())
			{
				i = add_i2p_peer(i2p_dest, peer_info::incoming, {}, state);
				if (i == nullptr)
					return false;
				// we're about to attach the new connection to this torrent_peer
				if (is_connect_candidate(*i))
					update_connect_candidates(-1);
			}
			else
#endif
			{
				bool const is_v6 = lt::aux::is_v6(c.remote());
				torrent_peer* p = m_peer_allocator.allocate_peer_entry(
					is_v6 ? torrent_peer_allocator_interface::ipv6_peer_type
					: torrent_peer_allocator_interface::ipv4_peer_type);
				if (p == nullptr) return false;

				if (is_v6)
					p = new (p) ipv6_peer(c.remote(), false, {});
				else
					p = new (p) ipv4_peer(c.remote(), false, {});

				iter = m_peers.insert(iter, p);

				if (m_round_robin >= iter - m_peers.begin())
					++m_round_robin;

				i = p;
				i->source = static_cast<std::uint8_t>(peer_info::incoming);
				mark_duplicate_prefix(iter, state);
			}
		}

		TORRENT_ASSERT(i);
		c.set_peer_info(i);
		TORRENT_ASSERT(i->connection == nullptr);
		c.add_stat(std::int64_t(i->prev_amount_download) * 1024, std::int64_t(i->prev_amount_upload) * 1024);

		i->prev_amount_download = 0;
		i->prev_amount_upload = 0;
		i->connection = &c;
		TORRENT_ASSERT(i->connection);
		if (!c.fast_reconnect())
			i->last_connected = std::uint16_t(session_time);

		// this cannot be a connect candidate anymore, since i->connection is set
		TORRENT_ASSERT(!is_connect_candidate(*i));
		TORRENT_ASSERT(has_connection(&c));
		return true;
	}

	bool peer_list::update_peer_port(int const port, torrent_peer* p
		, peer_source_flags_t const src, torrent_state* state)
	{
		TORRENT_ASSERT(p != nullptr);
		TORRENT_ASSERT(p->connection);
		TORRENT_ASSERT(p->in_use);
		TORRENT_ASSERT(is_single_thread());

		INVARIANT_CHECK;

#if TORRENT_USE_I2P
		if (p->address_type() == peer_address_type::i2p)
			return true;
#endif

		if (p->port == port) return true;

		if (state->allow_multiple_connections_per_ip)
		{
			auto const addr = p->address();
			auto const range = find_peers(addr);
			auto const i = std::find_if(range.first, range.second
				, match_peer_endpoint(addr, std::uint16_t(port)));
			if (i != range.second)
			{
				torrent_peer& pp = **i;
				TORRENT_ASSERT(pp.in_use);
				if (pp.connection)
				{
					bool const was_conn_cand = is_connect_candidate(pp);
					// if we already have an entry with this
					// new endpoint, disconnect this one
					pp.flags |= torrent_peer::connectable;
					pp.source |= static_cast<std::uint8_t>(src);
					if (!was_conn_cand && is_connect_candidate(pp))
						update_connect_candidates(1);
					// calling disconnect() on a peer, may actually end
					// up "garbage collecting" its torrent_peer entry
					// as well, if it's considered useless (which this specific)
					// case will, since it was an incoming peer that just disconnected
					// and we allow multiple connections per IP. Because of that,
					// we need to make sure we don't let it do that, locking i
					TORRENT_ASSERT(m_locked_peer == nullptr);
					m_locked_peer = p;
					p->connection->disconnect(errors::duplicate_peer_id, operation_t::bittorrent);
					m_locked_peer = nullptr;
					erase_peer(p, state);
					return false;
				}
				erase_peer(i, state);
			}
		}
#if TORRENT_USE_ASSERTS
		else
		{
			std::pair<iterator, iterator> range = find_peers(p->address());
			TORRENT_ASSERT(std::distance(range.first, range.second) == 1);
		}
#endif

		bool const was_conn_cand = is_connect_candidate(*p);
		p->port = std::uint16_t(port);
		p->source |= static_cast<std::uint8_t>(src);
		p->flags |= torrent_peer::connectable;

		if (was_conn_cand != is_connect_candidate(*p))
			update_connect_candidates(was_conn_cand ? -1 : 1);
		return true;
	}

	// it's important that we don't dereference
	// p here, since it is allowed to be a dangling
	// pointer. see smart_ban.cpp
	bool peer_list::has_peer(torrent_peer const* p) const
	{
		TORRENT_ASSERT(is_single_thread());
		// find p in m_peers
		return std::find(m_peers.begin(), m_peers.end(), p) != m_peers.end();
	}

	void peer_list::set_seed(torrent_peer* p, bool s)
	{
		TORRENT_ASSERT(is_single_thread());
		if (p == nullptr) return;
		TORRENT_ASSERT(p->in_use);
		if (bool(p->flags & torrent_peer::seed) == s)
			return;
		bool const was_conn_cand = is_connect_candidate(*p);
		p->flags.set(torrent_peer::seed, s);
		if (was_conn_cand && !is_connect_candidate(*p))
			update_connect_candidates(-1);

		if (p->flags & torrent_peer::web_seed)
			return;
		if (s)
		{
			TORRENT_ASSERT(m_num_seeds < int(m_peers.size()));
			++m_num_seeds;
		}
		else
		{
			TORRENT_ASSERT(m_num_seeds > 0);
			--m_num_seeds;
		}
	}

	void peer_list::set_upload_only(torrent_peer* p, bool s)
	{
		TORRENT_ASSERT(is_single_thread());
		if (p == nullptr) return;
		TORRENT_ASSERT(p->in_use);
		if (bool(p->flags & torrent_peer::upload_only) == s)
			return;
		bool const was_conn_cand = is_connect_candidate(*p);
		p->flags.set(torrent_peer::upload_only, s);
		bool const is_conn_cand = is_connect_candidate(*p);
		if (was_conn_cand && !is_conn_cand)
			update_connect_candidates(-1);
		else if (!was_conn_cand && is_conn_cand)
			update_connect_candidates(1);
		// unlike set_seed, do NOT touch m_num_seeds: a BEP-21 upload_only
		// peer is not necessarily a full seed (partial seeds qualify too).
	}

	// this is an internal function
	bool peer_list::insert_peer(torrent_peer* p, iterator iter
		, pex_flags_t const flags
		, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(p);
		TORRENT_ASSERT(p->in_use);

		int const max_peerlist_size = state->max_peerlist_size;

		if (max_peerlist_size
			&& int(m_peers.size()) >= max_peerlist_size)
		{
			if (p->peer_source() == peer_info::resume_data) return false;

			erase_peers(state);
			if (int(m_peers.size()) >= max_peerlist_size)
				return false;

				// since some peers were removed, we need to
				// update the iterator to make it valid again
#if TORRENT_USE_I2P
			if (p->address_type() == peer_address_type::i2p)
			{
				iter = std::lower_bound(
					m_peers.begin(), m_peers.end(), p->destination_hash(), peer_address_compare());
			}
			else
#endif
			iter = std::lower_bound(
				m_peers.begin(), m_peers.end()
				, p->address(), peer_address_compare());
		}

		// once p is in the list, nothing may throw, since the caller frees p
		// on failure. mark_duplicate_prefix records erased entries in
		// state->erased, so make room for the whole run up front
		if (p->address_type() == peer_address_type::ipv6)
		{
			auto const [first, last] = prefix_run(iter, *p);
			state->erased.reserve(state->erased.size() + std::size_t(last - first));
		}

		iter = m_peers.insert(iter, p);

		if (m_round_robin >= iter - m_peers.begin())
			++m_round_robin;

#if !defined TORRENT_DISABLE_ENCRYPTION
		if (flags & pex_encryption)
			p->flags |= torrent_peer::pe_support;
#endif
		if (flags & pex_seed)
			p->flags |= torrent_peer::maybe_upload_only;
		if (flags & pex_utp)
			p->flags |= torrent_peer::supports_utp;
		if (flags & pex_holepunch)
			p->flags |= torrent_peer::supports_holepunch;
		if (flags & pex_lt_v2)
			p->flags |= torrent_peer::protocol_v2;
		if (is_connect_candidate(*p))
			update_connect_candidates(1);

		// erasing runs the invariant check, so the connect candidate count
		// must be settled first
		mark_duplicate_prefix(iter, state);

		return true;
	}

	// a /56 is shared by unrelated subscribers, so older entries in it are
	// kept but count the newer arrivals in their prefix. Once that count
	// saturates the entry is replaced by the newest, which bounds how much of
	// the list one prefix can hold
	void peer_list::mark_duplicate_prefix(iterator const new_peer, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(new_peer != m_peers.end());
		torrent_peer const& p = **new_peer;
		if (p.address_type() != peer_address_type::ipv6)
			return;

		auto [i, end] = prefix_run(new_peer, p);
		while (i < end)
		{
			torrent_peer* const o = m_peers[i];
			if (o == &p)
			{
				++i;
				continue;
			}
			if (o->duplicate_prefix < torrent_peer::max_duplicate_prefix)
			{
				++o->duplicate_prefix;
			}
			else if (o->connection == nullptr && o != m_locked_peer)
			{
				erase_peer(m_peers.begin() + i, state);
				--end;
				continue;
			}
			++i;
		}
	}

	// m_peers is sorted by address, so the entries sharing p's /56 form a
	// contiguous run around pos, returned as [first, last) indices
	std::pair<int, int> peer_list::prefix_run(iterator const pos, torrent_peer const& p) const
	{
		TORRENT_ASSERT(p.address_type() == peer_address_type::ipv6);
		int first = int(pos - m_peers.begin());
		while (first > 0 && same_prefix(p, *m_peers[first - 1]))
			--first;
		int last = int(pos - m_peers.begin());
		while (last < int(m_peers.size()) && same_prefix(p, *m_peers[last]))
			++last;
		return {first, last};
	}

	void peer_list::update_peer(torrent_peer* p, peer_source_flags_t const src
		, pex_flags_t const flags, tcp::endpoint const& remote)
	{
		TORRENT_ASSERT(is_single_thread());

#if TORRENT_USE_RTC
		if (p->address_type() == peer_address_type::rtc)
		{
			// This method must not be used for rtc peers
			TORRENT_ASSERT_FAIL();
			return;
		}
#endif

		bool const was_conn_cand = is_connect_candidate(*p);

		TORRENT_ASSERT(p->in_use);
		TORRENT_ASSERT(p->address() == remote.address());

		// pex and DHT are sources where a third party names the port, so they
		// must not overwrite a listen port we already hold, since any peer or
		// DHT node could otherwise poison the port of every peer in the
		// swarm. Once we have given up on the port we hold there is nothing
		// left to poison, so any source may replace it. While connected, only
		// the peer itself (via its extension handshake) may change the port,
		// other sources are applied once the connection is gone
		bool const gave_up = int(p->failcount) >= m_max_failcount;
		bool const untrusted = bool(src & (peer_info::pex | peer_info::dht));
		bool const confirmed = p->connection && (p->flags & torrent_peer::connectable);
		if (!confirmed && (!(p->flags & torrent_peer::connectable) || !untrusted || gave_up))
		{
			// the failures were against the old port
			if (gave_up && p->port != remote.port())
				p->failcount = 0;
			p->port = remote.port();
			p->flags |= torrent_peer::connectable;
		}
		p->source |= static_cast<std::uint8_t>(src);

		// if this peer has failed before, decrease the
		// counter to allow it another try, since somebody
		// else is apparently able to connect to it
		// only trust this if it comes from the tracker
		if (p->failcount > 0 && src == peer_info::tracker)
			--p->failcount;

		// the seed, uTP and v2 flags are learned from connecting to the peer,
		// so gossip is only honored when the peer is first added. Holepunch
		// support is only ever gossiped, and a false claim just costs a
		// rendezvous message to the peer that made it
		if (flags & pex_holepunch)
			p->flags |= torrent_peer::supports_holepunch;

		if (was_conn_cand != is_connect_candidate(*p))
		{
			update_connect_candidates(was_conn_cand ? -1 : 1);
		}
	}

	void peer_list::update_connect_candidates(int delta)
	{
		TORRENT_ASSERT(is_single_thread());
		if (delta == 0) return;
		m_num_connect_candidates += delta;
		if (delta < 0)
		{
			TORRENT_ASSERT(m_num_connect_candidates >= 0);
			if (m_num_connect_candidates < 0) m_num_connect_candidates = 0;
		}
	}

#if TORRENT_USE_I2P
	torrent_peer* peer_list::add_i2p_peer(span<char const> const destination,
		peer_source_flags_t const src,
		pex_flags_t const flags,
		torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());

		TORRENT_ASSERT(!destination.empty());

		torrent_peer* const p = add_i2p_peer(hasher256(destination).final(), src, flags, state);
		if (p != nullptr && p->dest().empty())
			set_i2p_destination(p, destination);
		return p;
	}

	torrent_peer* peer_list::add_i2p_peer(sha256_hash const& dest_hash,
		peer_source_flags_t const src,
		pex_flags_t const flags,
		torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		auto iter =
			std::lower_bound(m_peers.begin(), m_peers.end(), dest_hash, peer_address_compare());

		if (iter != m_peers.end() && (*iter)->destination_hash() == dest_hash)
		{
			update_peer(*iter, src, flags, tcp::endpoint());
			return *iter;
		}

		// we don't have any info about this peer.
		// add a new entry
		torrent_peer* p = m_peer_allocator.allocate_peer_entry(
			torrent_peer_allocator_interface::i2p_peer_type);
		if (p == nullptr) return nullptr;
		p = new (p) i2p_peer(dest_hash, {}, true, src);

		if (!insert_peer(p, iter, flags, state))
		{
			m_peer_allocator.free_peer_entry(p);
			return nullptr;
		}
		return p;
	}

	torrent_peer* peer_list::find_i2p_peer(sha256_hash const& dest_hash) const
	{
		TORRENT_ASSERT(is_single_thread());
		auto const iter =
			std::lower_bound(m_peers.begin(), m_peers.end(), dest_hash, peer_address_compare());
		if (iter != m_peers.end() && (*iter)->destination_hash() == dest_hash)
			return *iter;
		return nullptr;
	}

	void peer_list::set_i2p_destination(torrent_peer* p, span<char const> const dest)
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(p->address_type() == peer_address_type::i2p);
		TORRENT_ASSERT(hasher256(dest).final() == p->destination_hash());
		static_cast<i2p_peer*>(p)->set_destination(dest);
	}
#endif // TORRENT_USE_I2P

#if TORRENT_USE_RTC
	torrent_peer* peer_list::add_rtc_peer(tcp::endpoint const& remote
		, peer_source_flags_t const src, pex_flags_t const flags
		, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		auto const iter = std::lower_bound(
			m_peers.begin(), m_peers.end(), remote.address(), peer_address_compare());

		if (!state->allow_multiple_connections_per_ip
				&& iter != m_peers.end() && (*iter)->address() == remote.address())
		{
			// the peer exists
			torrent_peer* p = *iter;
			if (p->address_type() != peer_address_type::rtc)
				return nullptr; // prefer the non-rtc peer

			if (p->connection)
				return nullptr; // the peer is already connected

			// update and return it
			p->port = remote.port();
			return p;
		}

		torrent_peer* p = m_peer_allocator.allocate_peer_entry(
				torrent_peer_allocator_interface::rtc_peer_type);
		if (p == nullptr) return nullptr;
		p = new (p) rtc_peer(remote, src);

		if (!insert_peer(p, iter, flags, state))
		{
			m_peer_allocator.free_peer_entry(p);
			return nullptr;
		}
		return p;
    }
#endif // TORRENT_USE_RTC

	// if this returns non-nullptr, the torrent need to post status update
	torrent_peer* peer_list::add_peer(tcp::endpoint const& remote
		, peer_source_flags_t const src, pex_flags_t const flags
		, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		// normalize v4-mapped IPv6 addresses (::ffff:a.b.c.d) to their IPv4
		// form, so a peer announced in both forms is treated as a single
		// entry, rather than two.
		tcp::endpoint const ep(aux::normalize_address(remote.address()), remote.port());
		auto const remote_address = ep.address();

		// just ignore the obviously invalid entries
		if (remote_address == address() || ep.port() == 0 || ep.port() == 1)
			return nullptr;

		// don't allow link-local IPv6 addresses since they
		// can't be used like normal addresses, they require an interface
		// and will just cause connect() to fail with EINVAL
		if (remote_address.is_v6() && remote_address.to_v6().is_link_local())
			return nullptr;

		iterator iter;
		torrent_peer* p = nullptr;

		bool found = false;
		if (state->allow_multiple_connections_per_ip)
		{
			auto const range = find_peers(remote_address);
			iter = std::find_if(
				range.first, range.second, match_peer_endpoint(remote_address, ep.port()));
			if (iter != range.second) found = true;
		}
		else
		{
			iter = std::lower_bound(m_peers.begin(), m_peers.end()
				, remote_address, peer_address_compare());

			if (iter != m_peers.end() && (*iter)->address() == remote_address) found = true;
		}

		if (!found)
		{
			// we don't have any info about this peer.
			// add a new entry

			bool const is_v6 = remote_address.is_v6();
			p = m_peer_allocator.allocate_peer_entry(
				is_v6 ? torrent_peer_allocator_interface::ipv6_peer_type
				: torrent_peer_allocator_interface::ipv4_peer_type);
			if (p == nullptr) return nullptr;

			if (is_v6)
				p = new (p) ipv6_peer(ep, true, src);
			else
				p = new (p) ipv4_peer(ep, true, src);

			try
			{
				if (!insert_peer(p, iter, flags, state))
				{
					m_peer_allocator.free_peer_entry(p);
					return nullptr;
				}
			}
			catch (std::exception const&)
			{
				m_peer_allocator.free_peer_entry(p);
				return nullptr;
			}
			state->first_time_seen = true;
		}
		else
		{
			p = *iter;
			TORRENT_ASSERT(p->in_use);
			update_peer(p, src, flags, ep);
			state->first_time_seen = false;
		}

		return p;
	}

	torrent_peer* peer_list::connect_one_peer(int session_time, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		if (bool(m_finished) != state->is_finished)
			recalculate_connect_candidates(state);

		// clear out any peers from the cache that no longer
		// are connection candidates
		for (auto i = m_candidate_cache.begin(); i != m_candidate_cache.end();)
		{
			if (!is_connect_candidate(**i) || deferred_i2p_peer(**i, *state))
				i = m_candidate_cache.erase(i);
			else
				++i;
		}

		if (m_candidate_cache.empty())
		{
			find_connect_candidates(m_candidate_cache, session_time, state);
			if (m_candidate_cache.empty()) return nullptr;
		}

		torrent_peer* p = m_candidate_cache.front();
		m_candidate_cache.erase(m_candidate_cache.begin());

		TORRENT_ASSERT(p->in_use);
		TORRENT_ASSERT(!(p->flags & torrent_peer::banned));
		TORRENT_ASSERT(!p->connection);
		TORRENT_ASSERT(p->flags & torrent_peer::connectable);
#if TORRENT_USE_RTC
		TORRENT_ASSERT(p->address_type() != peer_address_type::rtc);
#endif

		// this should hold because find_connect_candidates should have done this
		TORRENT_ASSERT(bool(m_finished) == state->is_finished);

		// if we're finished, p must not be a seed. We shouldn't be connecting to
		// seeds in that case
		TORRENT_ASSERT(m_finished == 0 || !(p->flags & torrent_peer::seed));

		TORRENT_ASSERT(is_connect_candidate(*p));
		return p;
	}

	// this is called whenever a peer connection is closed
	void peer_list::connection_closed(const peer_connection_interface& c
		, int session_time, torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		torrent_peer* p = c.peer_info_struct();

		// if we couldn't find the connection in our list, just ignore it.
		if (p == nullptr) return;

		TORRENT_ASSERT(p->in_use);

#if TORRENT_USE_INVARIANT_CHECKS
		// web seeds are special, they're not connected via the peer list
		// so they're not kept in m_peers
		TORRENT_ASSERT((p->flags & torrent_peer::web_seed)
			|| std::any_of(m_peers.begin(), m_peers.end(), [&c](torrent_peer const* tp) {
				   TORRENT_ASSERT(tp->in_use);
				   return tp->connection == &c;
			   }));
#endif

		TORRENT_ASSERT(p->connection == &c);
		TORRENT_ASSERT(!is_connect_candidate(*p));

		p->connection = nullptr;

		// if fast reconnect is true, we won't
		// update the timestamp, and it will remain
		// the time when we initiated the connection.
		if (!c.fast_reconnect())
			p->last_connected = std::uint16_t(session_time);

		if (c.failed())
		{
			// failcount is a 5 bit value
			if (p->failcount < 31) ++p->failcount;
		}

		if (is_connect_candidate(*p))
			update_connect_candidates(1);

		// if we're already a seed, it's not as important
		// to keep all the possibly stale peers
		// if we're not a seed, but we have too many peers
		// start weeding the ones we only know from resume
		// data first
		// at this point it may be tempting to erase peers
		// from the peer list, but keep in mind that we might
		// have gotten to this point through new_connection, just
		// disconnecting an old peer, relying on this torrent_peer
		// to still exist when we get back there, to assign the new
		// peer connection pointer to it. The peer list must
		// be left intact.

		// if we allow multiple connections per IP, and this peer
		// was incoming and it never advertised its listen
		// port, we don't really know which peer it was. In order
		// to avoid adding one entry for every single connection
		// the peer makes to us, don't save this entry
		if (state->allow_multiple_connections_per_ip && !(p->flags & torrent_peer::connectable)
			&& p != m_locked_peer)
		{
			erase_peer(p, state);
		}
	}

	void peer_list::recalculate_connect_candidates(torrent_state* state)
	{
		TORRENT_ASSERT(is_single_thread());

		m_num_connect_candidates = 0;
		m_finished = state->is_finished;
		m_max_failcount = state->max_failcount;

		m_num_connect_candidates += static_cast<int>(std::count_if(m_peers.begin(), m_peers.end()
			, [this](torrent_peer const* p) { return this->is_connect_candidate(*p); } ));

#if TORRENT_USE_INVARIANT_CHECKS
		// the invariant is not likely to be upheld at the entry of this function
		// but it is likely to have been restored by the end of it
		check_invariant();
#endif
	}

#if TORRENT_USE_ASSERTS
	bool peer_list::has_connection(const peer_connection_interface* c)
	{
		TORRENT_ASSERT(is_single_thread());
		INVARIANT_CHECK;

		TORRENT_ASSERT(c);

		auto const iter = std::lower_bound(m_peers.begin(), m_peers.end()
			, c->remote().address(), peer_address_compare());

		// every i2p peer has the address 0.0.0.0, so only the connection
		// pointer identifies them
		if (iter != m_peers.end()
#if TORRENT_USE_I2P
			&& (*iter)->address_type() != peer_address_type::i2p
#endif
			&& (*iter)->address() == c->remote().address())
			return true;

		return std::any_of(m_peers.begin(), m_peers.end()
			, [c](torrent_peer const* p)
			{
				TORRENT_ASSERT(p->in_use);
				if (p->connection == c)
					return true;
#if TORRENT_USE_I2P
				if (p->address_type() == peer_address_type::i2p)
					return false;
#endif
				return p->ip() == c->remote() && p->flags & torrent_peer::connectable;
			});
	}
#endif

#if TORRENT_USE_INVARIANT_CHECKS
	void peer_list::check_invariant() const
	{
		TORRENT_ASSERT(is_single_thread());
		TORRENT_ASSERT(m_num_connect_candidates >= 0);
		TORRENT_ASSERT(m_num_connect_candidates <= int(m_peers.size()));

#ifdef TORRENT_EXPENSIVE_INVARIANT_CHECKS
		int connect_candidates = 0;

		const_iterator prev = m_peers.end();
		for (const_iterator i = m_peers.begin(); i != m_peers.end(); ++i)
		{
			if (prev != m_peers.end()) ++prev;
			if (i == m_peers.begin() + 1) prev = m_peers.begin();
			if (prev != m_peers.end())
			{
				TORRENT_ASSERT(!peer_address_compare()(*i, *prev));
			}
			torrent_peer const& p = **i;
			TORRENT_ASSERT(p.in_use);
			if (is_connect_candidate(p)) ++connect_candidates;
			if (!p.connection)
			{
				continue;
			}
			TORRENT_ASSERT(p.connection->peer_info_struct() == nullptr
				|| p.connection->peer_info_struct() == &p);
		}

		TORRENT_ASSERT(m_num_connect_candidates == connect_candidates);
#endif // TORRENT_EXPENSIVE_INVARIANT_CHECKS

	}
#endif

}
