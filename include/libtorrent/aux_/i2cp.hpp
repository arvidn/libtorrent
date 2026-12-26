/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_HPP
#define TORRENT_I2CP_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/string_view.hpp"
#include "libtorrent/aux_/export.hpp"
#include <array>
#include <map>
#include <vector>
#include <cstdint>
#include <string>

namespace libtorrent::aux::i2cp {
using options = std::map<std::string, std::string>;

// One destination signs both the router session and its streaming handshakes.
struct TORRENT_EXTRA_EXPORT identity
{
	identity();
	std::string sign(string_view data) const;
	std::string session_config(options settings, std::uint64_t now) const;
	std::string lease_set(string_view request, std::uint32_t now) const;

	std::string destination;

private:
	std::array<unsigned char, 64> m_secret;
	std::string m_encryption_key;
	std::string m_private_key;
};

TORRENT_EXTRA_EXPORT std::string encode_destination(std::string const& dest);
TORRENT_EXTRA_EXPORT bool valid_destination(string_view dest);
TORRENT_EXTRA_EXPORT std::string integer(std::uint64_t value, int bytes);
TORRENT_EXTRA_EXPORT std::uint64_t read(string_view bytes);
TORRENT_EXTRA_EXPORT std::string gzip(string_view payload, int from, int to, int protocol);
TORRENT_EXTRA_EXPORT bool inflate(string_view message, std::vector<char>& payload);

// Keep streaming fields separate from the gzip envelope and its I2CP ports.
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
	int delay = 0;
	int mtu = 0;
	std::string sender;
	std::string payload;

	std::string encode(identity const& local, string_view peer) const;
	static bool decode(string_view data, packet& result, string_view local, string_view peer);
};
}
#endif

#endif // TORRENT_I2CP_HPP
