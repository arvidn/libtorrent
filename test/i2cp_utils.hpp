/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TEST_I2CP_UTILS_HPP
#define TEST_I2CP_UTILS_HPP

#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/hex.hpp"
#include "libtorrent/span.hpp"

#include "libtorrent/aux_/disable_warnings_push.hpp"
#include <boost/crc.hpp>
#include "libtorrent/aux_/disable_warnings_pop.hpp"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>

// an identity with fixed keys. The n-th one is not the same as the others.
inline lt::aux::i2cp::identity test_identity(unsigned n)
{
	lt::aux::i2cp::identity::entropy e;
	n *= unsigned(e.size());
	for (auto& c : e)
		c = char(n++ * 7 + 3);
	return lt::aux::i2cp::identity(e);
}

template <typename T>
std::vector<char> big_endian(T const value)
{
	std::vector<char> ret;
	auto ptr = std::back_inserter(ret);
	lt::aux::write_impl<T>(value, ptr);
	return ret;
}

inline std::vector<char> concat(std::initializer_list<lt::span<char const>> parts)
{
	std::vector<char> ret;
	for (auto const& p : parts)
		ret.insert(ret.end(), p.begin(), p.end());
	return ret;
}

// the payload of a datagram, from port 123 to port 456
inline std::vector<char> gzip_message(lt::span<char const> payload)
{
	boost::crc_32_type crc;
	crc.process_bytes(payload.data(), std::size_t(payload.size()));
	auto const little_endian = [](auto const v) {
		auto ret = big_endian(v);
		std::reverse(ret.begin(), ret.end());
		return ret;
	};
	auto const size = std::uint16_t(payload.size());
	return concat({big_endian(std::uint32_t(0x1f8b0800)),
		big_endian(std::uint16_t(123)),
		big_endian(std::uint16_t(456)),
		big_endian(std::uint8_t(0)),
		big_endian(std::uint8_t(6)),
		big_endian(std::uint8_t(1)),
		little_endian(size),
		little_endian(std::uint16_t(~size)),
		payload,
		little_endian(std::uint32_t(crc.checksum())),
		little_endian(std::uint32_t(size))});
}

inline std::string sha256(lt::span<char const> data)
{
	return lt::aux::to_hex(lt::hasher256(data).final());
}

#endif
