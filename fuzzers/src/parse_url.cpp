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

	lt::error_code ec;
	lt::aux::url_view const v = lt::aux::parse_url_view(url, ec);

	if (!within(v.protocol, url) || !within(v.auth, url) || !within(v.hostname, url)
		|| !within(v.base, url) || !within(v.path, url) || !within(v.query, url)
		|| !within(v.fragment, url))
		std::abort();

	if (!v.path.empty() && v.path.front() != '/')
		std::abort();

	if (!v.query.empty() && v.query.front() != '?')
		std::abort();

	if (!v.fragment.empty() && v.fragment.front() != '#')
		std::abort();

	// apart from leading whitespace, the parts make up the whole URL
	std::string const parts = std::string(v.base) + std::string(v.path) + std::string(v.query)
		+ std::string(v.fragment);
	if (ec ? !parts.empty() : url.substr(url.size() - parts.size()) != parts)
		std::abort();

	return 0;
}
