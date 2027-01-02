/*

Copyright (c) 2026, Angel Leon
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "libtorrent/aux_/i2cp_identity.hpp"
#include "libtorrent/aux_/i2cp_streaming.hpp"
#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
#if TORRENT_USE_I2P
	using namespace lt::aux::i2cp;
	static identity const local(identity::entropy{});

	lt::span<char const> input(reinterpret_cast<char const*>(data), std::ptrdiff_t(size));
	packet::parse(input, local.dest(), {});

	// a sequence of packets for an established stream, each with a length
	// prefix. They are not signed.
	stream s(1, 0);
	std::vector<packet> out;
	s.poll(0, out);
	packet syn;
	syn.to = 1;
	syn.from = 2;
	syn.flags = packet::syn;
	s.receive(syn, 1);
	stream::tick now = 1;
	while (input.size() >= 3 && !s.dead())
	{
		std::ptrdiff_t const len = std::uint8_t(input[0]) | std::uint8_t(input[1]) << 8;
		now += std::uint8_t(input[2]) * 100;
		input = input.subspan(3);
		auto const wire = input.first(std::min(len, input.size()));
		input = input.subspan(wire.size());
		if (auto const p = packet::parse(wire, local.dest(), local.dest()))
			s.receive(*p, now);
		s.write(wire);
		s.input.pop_front(s.input.size() / 2);
		s.poll(now, out);
		for (auto const& p : out)
			p.encode(local, local.dest());
	}
#else
	(void)data;
	(void)size;
#endif
	return 0;
}
