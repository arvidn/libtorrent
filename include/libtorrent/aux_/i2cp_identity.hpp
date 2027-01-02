/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_I2CP_IDENTITY_HPP
#define TORRENT_I2CP_IDENTITY_HPP

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/export.hpp"
#include "libtorrent/span.hpp"
#include <array>
#include <string>

namespace libtorrent::aux::i2cp {

// A binary destination with an Ed25519 signing key. That's 352 bytes of
// padding, the public key and a key certificate.
using destination = std::array<char, 391>;
using signature = std::array<char, 64>;

// true if dest is a destination with an Ed25519 signing key. No other kind is
// supported
TORRENT_EXTRA_EXPORT bool valid_destination(span<char const> dest);

// the base64 form, with I2P's alphabet
TORRENT_EXTRA_EXPORT std::string encode_destination(span<char const> dest);

// sender must be a valid destination
TORRENT_EXTRA_EXPORT bool verify(
	signature const& sig, span<char const> data, span<char const> sender);

// The keys of a local destination. The signing key signs both the messages to
// the router and the streaming packets to other peers.
struct TORRENT_EXTRA_EXPORT identity
{
	// the signing seed, the padding and the private encryption key
	using entropy = std::array<char, 32 + 352 + 32>;

	// a new random identity
	identity();
	explicit identity(entropy const& e);

	destination const& dest() const { return m_destination; }
	std::array<char, 32> const& encryption_public_key() const { return m_encryption_key; }
	std::array<char, 32> const& encryption_private_key() const { return m_private_key; }

	signature sign(span<char const> data) const;

private:
	destination m_destination;
	std::array<char, 64> m_signing_key;
	std::array<char, 32> m_encryption_key;
	std::array<char, 32> m_private_key;
};
}
#endif

#endif // TORRENT_I2CP_IDENTITY_HPP
