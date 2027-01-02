/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#if TORRENT_USE_I2P

#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/aux_/ed25519.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/assert.hpp"
#include <algorithm>

namespace libtorrent::aux::i2cp {
namespace {
constexpr int padding_size = 352;

// A key certificate for an Ed25519 signing key. It retains the legacy
// encryption type, only the lease set carries the X25519 encryption key.
constexpr std::array<char, 7> certificate{{5, 0, 4, 0, 7, 0, 0}};

unsigned char* bytes(char* p) { return reinterpret_cast<unsigned char*>(p); }
unsigned char const* bytes(char const* p) { return reinterpret_cast<unsigned char const*>(p); }

identity::entropy random_entropy()
{
	identity::entropy ret;
	crypto_random_bytes(ret);
	return ret;
}
}

bool valid_destination(span<char const> dest)
{
	// the last two bytes are the encryption type, which isn't used
	return dest.size() == std::ptrdiff_t(destination{}.size())
		&& std::equal(certificate.begin(), certificate.end() - 2, dest.begin() + 384);
}

std::string encode_destination(span<char const> dest)
{
	auto ret = base64encode({dest.data(), std::size_t(dest.size())});
	std::replace(ret.begin(), ret.end(), '+', '-');
	std::replace(ret.begin(), ret.end(), '/', '~');
	return ret;
}

bool verify(signature const& sig, span<char const> data, span<char const> sender)
{
	TORRENT_ASSERT(valid_destination(sender));
	return ed25519_verify(bytes(sig.data()),
			   bytes(data.data()),
			   data.size(),
			   bytes(sender.data()) + padding_size)
		== 1;
}

identity::identity()
	: identity(random_entropy())
{}

identity::identity(entropy const& e)
{
	auto const* const padding = e.data() + 32;
	auto const* const private_key = padding + padding_size;

	std::copy_n(padding, padding_size, m_destination.begin());
	ed25519_create_keypair(
		bytes(m_destination.data()) + padding_size, bytes(m_signing_key.data()), bytes(e.data()));
	std::copy(certificate.begin(), certificate.end(), m_destination.begin() + 384);

	std::copy_n(private_key, m_private_key.size(), m_private_key.begin());
	m_private_key[31] &= 0x7f;
	// ed25519_key_exchange converts the Edwards base point to X25519's u = 9.
	std::array<char, 32> base;
	base.fill(0x66);
	base[0] = 0x58;
	ed25519_key_exchange(
		bytes(m_encryption_key.data()), bytes(base.data()), bytes(m_private_key.data()));
}

signature identity::sign(span<char const> data) const
{
	signature ret;
	ed25519_sign(bytes(ret.data()),
		bytes(data.data()),
		data.size(),
		bytes(m_destination.data()) + padding_size,
		bytes(m_signing_key.data()));
	return ret;
}
}
#endif
