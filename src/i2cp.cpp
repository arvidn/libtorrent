/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp.hpp"
#include "libtorrent/aux_/ed25519.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/gzip.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/crc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

namespace libtorrent::aux::i2cp {
namespace {
unsigned char const* bytes(string_view s)
{
	return reinterpret_cast<unsigned char const*>(s.data());
}

std::string field(string_view s) { return integer(s.size(), 1) + std::string(s); }

std::string hash(string_view destination)
{
	return hasher256(span<char const>{destination.data(), std::ptrdiff_t(destination.size())})
		.final()
		.to_string();
}

std::string little_endian(std::uint32_t value, int size)
{
	auto ret = integer(value, size);
	std::reverse(ret.begin(), ret.end());
	return ret;
}
std::string trailer(string_view payload)
{
	boost::crc_32_type crc;
	crc.process_bytes(payload.data(), payload.size());
	return little_endian(crc.checksum(), 4) + little_endian(std::uint32_t(payload.size()), 4);
}
}

std::string integer(std::uint64_t value, int size)
{
	std::string ret(std::size_t(size), 0);
	while (size > 0)
	{
		ret[std::size_t(--size)] = char(value & 255);
		value >>= 8;
	}
	return ret;
}

std::uint64_t read(string_view data)
{
	std::uint64_t ret = 0;
	for (char const c : data)
		ret = (ret << 8) | std::uint8_t(c);
	return ret;
}

std::string encode_destination(std::string const& dest)
{
	auto ret = base64encode(dest);
	std::replace(ret.begin(), ret.end(), '+', '-');
	std::replace(ret.begin(), ret.end(), '/', '~');
	return ret;
}

bool valid_destination(string_view dest)
{
	// Ed25519 signing keys are right-aligned in the 128 byte signing key field.
	return dest.size() == 391 && dest.substr(384, 5) == string_view("\x05\0\x04\0\x07", 5);
}

identity::identity()
	: destination(384, 0)
	, m_encryption_key(32, 0)
	, m_private_key(32, 0)
{
	char seed[32];
	crypto_random_bytes(seed);
	crypto_random_bytes({destination.data(), 352});
	ed25519_create_keypair(reinterpret_cast<unsigned char*>(destination.data() + 352),
		m_secret.data(),
		reinterpret_cast<unsigned char const*>(seed));
	// The destination certificate retains the legacy encryption type.
	// Only the lease set carries the X25519 encryption key.
	destination.append("\x05\0\x04\0\x07\0\0", 7);

	// ed25519_key_exchange converts the Edwards base point to X25519's u = 9.
	std::array<unsigned char, 32> base;
	base.fill(0x66);
	base[0] = 0x58;
	crypto_random_bytes({m_private_key.data(), 32});
	m_private_key[31] &= 0x7f;
	ed25519_key_exchange(reinterpret_cast<unsigned char*>(m_encryption_key.data()),
		base.data(),
		bytes(m_private_key));
}

std::string identity::sign(string_view data) const
{
	std::string sig(64, 0);
	ed25519_sign(reinterpret_cast<unsigned char*>(sig.data()),
		bytes(data),
		std::ptrdiff_t(data.size()),
		bytes(destination) + 352,
		m_secret.data());
	return sig;
}

std::string identity::session_config(options settings, std::uint64_t now) const
{
	settings["i2cp.fastReceive"] = "true";
	settings["i2cp.leaseSetEncType"] = "4";
	settings["i2cp.leaseSetType"] = "3";
	settings["i2cp.messageReliability"] = "none";
	std::string mapping;
	for (auto const& entry : settings)
		mapping += field(entry.first) + "=" + field(entry.second) + ";";
	auto config = destination + integer(mapping.size(), 2) + mapping + integer(now, 8);
	config += sign(config);
	return config;
}

std::string identity::lease_set(string_view request, std::uint32_t now) const
{
	if (request.size() < 3)
		return {};
	auto const count = std::uint8_t(request[2]);
	// LeaseSet2 allows at most 16 tunnels, each with a 44-byte request entry.
	if (count == 0 || count > 16 || request.size() != 3u + 44u * count)
		return {};
	std::string leases;
	std::uint64_t latest = 0;
	for (request.remove_prefix(3); !request.empty(); request.remove_prefix(44))
	{
		auto const end = read(request.substr(36, 8)) / 1000;
		if (end > 0xffffffff)
			return {};
		latest = std::max(latest, end);
		leases += std::string(request.substr(0, 36)) + integer(end, 4);
	}
	if (latest <= now || latest - now > 65535)
		return {};
	// The database entry type is covered by the signature. The private
	// decryption key follows the signed LeaseSet2 and stays with the router.
	auto const key_header = integer(1, 1) + integer(4, 2) + integer(32, 2);
	auto ls = integer(3, 1) + destination + integer(now, 4) + integer(latest - now, 2)
		+ integer(0, 4) + key_header + m_encryption_key + integer(count, 1) + leases;
	ls += sign(ls);
	return ls + key_header + m_private_key;
}

std::string gzip(string_view payload, int from, int to, int protocol)
{
	if (payload.size() > 65535)
		return {};
	// A single final stored DEFLATE block. I2P uses MTIME and OS for routing.
	return integer(0x1f8b0800, 4) + integer(unsigned(from), 2) + integer(unsigned(to), 2)
		+ integer(0, 1) + integer(unsigned(protocol), 1) + integer(1, 1)
		+ little_endian(std::uint32_t(payload.size()), 2)
		+ little_endian(65535 - std::uint32_t(payload.size()), 2) + std::string(payload)
		+ trailer(payload);
}

bool inflate(string_view message, std::vector<char>& payload)
{
	if (message.size() < 18 || message.size() > 65536 || message[3] != 0)
		return false;
	error_code ec;
	// Leave room for options and NACKs above the 4 KiB payload limit.
	inflate_gzip({message.data(), std::ptrdiff_t(message.size() - 8)}, payload, 8192, ec);
	return !ec && !payload.empty()
		&& trailer({payload.data(), payload.size()}) == message.substr(message.size() - 8);
}

std::string packet::encode(identity const& local, string_view peer) const
{
	std::string missing;
	int bits = flags;
	std::string opts;
	if (delay)
	{
		bits |= delay_included;
		opts += integer(unsigned(delay), 2);
	}
	if (flags & syn)
	{
		bits |= from_included | max_size;
		opts += local.destination + integer(1812, 2);
		if (to == 0)
			missing = hash(peer);
	}
	else
		for (auto const n : nacks)
			missing += integer(n, 4);
	if (flags & (syn | close | reset))
	{
		bits |= signed_packet;
		opts.append(64, 0);
	}
	auto data = integer(unsigned(to), 4) + integer(unsigned(from), 4) + integer(sequence, 4)
		+ integer(ack, 4) + integer(missing.size() / 4, 1) + missing + integer(0, 1)
		+ integer(unsigned(bits), 2) + integer(opts.size(), 2) + opts + payload;
	if (flags & (syn | close | reset))
		data.replace(data.size() - payload.size() - 64, 64, local.sign(data));
	return data;
}

bool packet::decode(string_view data, packet& result, string_view local, string_view peer)
{
	if (data.size() < 22 || data.size() > 8192)
		return false;
	packet p;
	p.to = std::uint32_t(read(data.substr(0, 4)));
	p.from = std::uint32_t(read(data.substr(4, 4)));
	p.sequence = std::uint32_t(read(data.substr(8, 4)));
	p.ack = std::uint32_t(read(data.substr(12, 4)));
	std::size_t const n = std::uint8_t(data[16]) * 4u;
	if (data.size() < 22 + n)
		return false;
	p.flags = int(read(data.substr(18 + n, 2)));
	auto const len = std::size_t(read(data.substr(20 + n, 2)));
	if (len > data.size() - 22 - n || data.size() - 22 - n - len > 4096 || (p.flags & 0xa00))
		return false;
	auto opts = data.substr(22 + n, len);
	if (p.flags & delay_included)
	{
		if (opts.size() < 2)
			return false;
		p.delay = int(read(opts.substr(0, 2)));
		opts.remove_prefix(2);
	}
	if (p.flags & from_included)
	{
		if (!valid_destination(opts.substr(0, 391)))
			return false;
		p.sender = std::string(opts.substr(0, 391));
		if (!peer.empty() && p.sender != peer)
			return false;
		peer = p.sender;
		opts.remove_prefix(391);
	}
	if (p.flags & syn)
	{
		if ((p.flags & (close | reset)) || p.sender.empty() || !p.from || p.sequence != 0)
			return false;
		if (p.to == 0 && (local.empty() || n != 32 || data.substr(17, n) != hash(local)))
			return false;
		if (p.to != 0 && n != 0)
			return false;
	}
	else
		for (std::size_t i = 0; i < n; i += 4)
			p.nacks.push_back(std::uint32_t(read(data.substr(17 + i, 4))));
	if (p.flags & max_size)
	{
		if (opts.size() < 2)
			return false;
		p.mtu = int(read(opts.substr(0, 2)));
		opts.remove_prefix(2);
	}
	if ((p.flags & (syn | close | reset)) && !(p.flags & signed_packet))
		return false;
	if (p.flags & signed_packet)
	{
		if (opts.size() != 64 || !valid_destination(peer))
			return false;
		std::string copy(data);
		copy.replace(std::size_t(opts.data() - data.data()), 64, 64, 0);
		if (!ed25519_verify(
				bytes(opts), bytes(copy), std::ptrdiff_t(copy.size()), bytes(peer) + 352))
			return false;
	}
	else if (!opts.empty())
		return false;
	p.payload = std::string(data.substr(22 + n + len));
	result = std::move(p);
	return true;
}
}
#endif
