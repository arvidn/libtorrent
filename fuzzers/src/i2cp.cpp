/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "libtorrent/aux_/i2cp.hpp"
#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
#if TORRENT_USE_I2P
	using namespace lt::aux::i2cp;
	lt::string_view const input(reinterpret_cast<char const*>(data), size);
	packet p;
	std::vector<char> payload;
	packet::decode(input, p, "local", {});
	if (inflate(input, payload))
		packet::decode({payload.data(), payload.size()}, p, "local", {});
#else
	(void)data;
	(void)size;
#endif
	return 0;
}
