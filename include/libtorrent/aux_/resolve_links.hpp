/*

Copyright (c) 2015-2020, 2022, Arvid Norberg
Copyright (c) 2016, 2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_RESOLVE_LINKS_HPP
#define TORRENT_RESOLVE_LINKS_HPP

#include <vector>
#include <utility>
#include <unordered_map>
#include <array>
#include <algorithm>
#include <bit>
#include <memory>
#include <string>

#include "libtorrent/aux_/export.hpp"
#include "libtorrent/aux_/vector.hpp"
#include "libtorrent/units.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/fwd.hpp"
#include "libtorrent/aux_/siphash.hpp"

namespace libtorrent::aux {

#ifndef TORRENT_DISABLE_MUTABLE_TORRENTS
// returns true if every piece overlapping file ``f`` contains only bytes
// of that file and pad files
TORRENT_EXTRA_EXPORT bool piece_aligned(file_storage const& fs, file_index_t f);

// this class is used for mutable torrents, to discover identical files
// in other torrents.
struct TORRENT_EXTRA_EXPORT resolve_links
{
	// trust_domain is this torrent's trust domain (see
	// torrent::trust_domain()), an all-zero hash for torrents that
	// aren't SSL torrents. The caller is responsible for not
	// constructing a resolve_links, and not calling match(), for a
	// torrent for which torrent::resolve_links_disabled() is true.
	explicit resolve_links(std::shared_ptr<torrent_info const> ti,
		bool enforce_trust_domain = true,
		sha256_hash const& trust_domain = sha256_hash());

	// check to see if any files are shared with this torrent.
	// trust_domain is ti's owning torrent's trust domain, following the
	// same convention as the constructor's.
	void match(torrent_info const& ti,
		filenames const& fs,
		std::string const& save_path,
		sha256_hash const& trust_domain = sha256_hash());

	aux::vector<std::string, file_index_t> const& get_links() const& { return m_links; }

	aux::vector<std::string, file_index_t> get_links() && { return std::move(m_links); }

private:
	void match_v1(torrent_info const& ti, filenames const& fs, std::string const& save_path);
	void match_v2(filenames const& fs, std::string const& save_path);

	// this is the torrent we're trying to find files for.
	std::shared_ptr<torrent_info const> m_torrent_file;

	// each file in m_torrent_file has an entry in this vector. Any file
	// that also exists somewhere else, is filled in with the corresponding
	// torrent_info object and file index
	aux::vector<std::string, file_index_t> m_links;

	// torrent authors choose the file sizes and roots, so the hashes must be
	// keyed to prevent them from crafting collisions
	siphash_key m_hash_key = random_siphash_key();

	struct size_hash
	{
		siphash_key key;
		std::size_t operator()(std::int64_t const k) const
		{
			auto const buf = std::bit_cast<std::array<char, sizeof(k)>>(k);
			return std::size_t(siphash24(key, buf));
		}
	};

	// maps file size to file index, in m_torrent_file
	std::unordered_multimap<std::int64_t, file_index_t, size_hash> m_file_sizes{
		0, size_hash{m_hash_key}};

	struct root_size_hash
	{
		siphash_key key;
		std::size_t operator()(std::pair<sha256_hash, std::int64_t> const& k) const
		{
			auto const size = std::bit_cast<std::array<char, sizeof(k.second)>>(k.second);
			std::array<char, sha256_hash::size() + sizeof(k.second)> buf;
			auto const out =
				std::copy(k.first.data(), k.first.data() + sha256_hash::size(), buf.begin());
			std::copy(size.begin(), size.end(), out);
			return std::size_t(siphash24(key, buf));
		}
	};

	// maps file root hash and size to file index, in m_torrent_file
	std::unordered_multimap<std::pair<sha256_hash, std::int64_t>, file_index_t, root_size_hash>
		m_file_roots{0, root_size_hash{m_hash_key}};

	// when true, match() refuses to link files across a trust-domain
	// boundary. Set from settings_pack::enforce_torrent_trust_domain
	// by the caller.
	bool m_enforce_trust_domain = true;

	// this torrent's trust domain (see the constructor's documentation)
	sha256_hash m_trust_domain;
};
#endif // TORRENT_DISABLE_MUTABLE_TORRENTS

}

#endif
