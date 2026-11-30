/*

Copyright (c) 2020-2021, Arvid Norberg
Copyright (c) 2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/parse_url.hpp"

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <string>

namespace {

bool within(lt::string_view const part, lt::string_view const url)
{
	if (part.empty())
		return true;
	return !std::less<char const*>{}(part.data(), url.data())
		&& !std::less<char const*>{}(url.data() + url.size(), part.data() + part.size());
}

}

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, size_t size)
{
	// the fuzzer's buffer has no NUL terminator or spare capacity, so ASan
	// catches any read past the end of the url
	lt::string_view const url(reinterpret_cast<char const*>(data), size);

	lt::error_code view_ec;
	lt::aux::url_view const v = lt::aux::parse_url_view(url, view_ec);

	if (!within(v.protocol, url) || !within(v.auth, url) || !within(v.hostname, url)
		|| !within(v.path, url))
		std::abort();

	lt::error_code ec;
	auto const [protocol, auth, hostname, port, path] = lt::aux::parse_url_components(url, ec);

	std::string expected_path(v.path);
	if (expected_path.empty() || expected_path.front() == '?' || expected_path.front() == '#')
		expected_path.insert(expected_path.begin(), '/');

	if (ec != view_ec || protocol != v.protocol || auth != v.auth || hostname != v.hostname
		|| port != v.port || path != expected_path)
		std::abort();

	return 0;
}
