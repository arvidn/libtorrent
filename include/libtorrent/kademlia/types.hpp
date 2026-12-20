/*

Copyright (c) 2016, Alden Torres
Copyright (c) 2016-2017, 2019-2020, 2022, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef LIBTORRENT_TYPES_HPP
#define LIBTORRENT_TYPES_HPP

#include <cstdint>
#include <algorithm>
#include <array>

namespace libtorrent {
namespace dht {

// the max size of the bencoded form of a DHT item's value, including
// framing, such as the length prefix of a string (BEP 44). Nodes reject
// items larger than this.
constexpr int max_item_size = 1000;

// the max size of the salt of a mutable DHT item (BEP 44)
constexpr int max_salt_size = 64;

struct public_key
{
	public_key() = default;
	explicit public_key(char const* b) { std::copy(b, b + len, bytes.begin()); }
	bool operator==(public_key const& rhs) const { return bytes == rhs.bytes; }
	static constexpr int len = 32;
	std::array<char, len> bytes{};
};

	struct secret_key
	{
		secret_key() = default;
		explicit secret_key(char const* b)
		{ std::copy(b, b + len, bytes.begin()); }
		bool operator==(secret_key const& rhs) const
		{ return bytes == rhs.bytes; }
		static constexpr int len = 64;
		std::array<char, len> bytes{};
	};

	struct signature
	{
		signature() = default;
		explicit signature(char const* b)
		{ std::copy(b, b + len, bytes.begin()); }
		bool operator==(signature const& rhs) const
		{ return bytes == rhs.bytes; }
		static constexpr int len = 64;
		std::array<char, len> bytes{};
	};

	struct sequence_number
	{
		sequence_number() = default;
		explicit sequence_number(std::int64_t v) : value(v) {}
		sequence_number(sequence_number const& sqn) = default;
		bool operator<(sequence_number rhs) const
		{ return value < rhs.value; }
		bool operator>(sequence_number rhs) const
		{ return value > rhs.value; }
		sequence_number& operator=(sequence_number rhs) &
		{ value = rhs.value; return *this; }
		bool operator<=(sequence_number rhs) const
		{ return value <= rhs.value; }
		bool operator==(sequence_number const& rhs) const
		{ return value == rhs.value; }
		sequence_number& operator++()
		{ ++value; return *this; }
		std::int64_t value = 0;
	};

} // namespace dht
} // namespace libtorrent

#endif // LIBTORRENT_TYPES_HPP
