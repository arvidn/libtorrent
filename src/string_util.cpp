/*

Copyright (c) 2012, 2014-2021, Arvid Norberg
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2017, Andrei Kurushin
Copyright (c) 2017, Pavel Pimenov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/address.hpp"
#include "libtorrent/assert.hpp"

#include <algorithm> // for search
#include <charconv> // for from_chars
#include <utility> // for move

namespace libtorrent::aux {

	std::optional<int> parse_decimal(string_view const str)
	{
		int ret = 0;
		auto const r = std::from_chars(str.data(), str.data() + str.size(), ret);
		if (r.ec != std::errc{})
			return std::nullopt;
		return ret;
	}

	// We need well defined results that don't depend on locale
	std::array<char, 4 + std::numeric_limits<std::int64_t>::digits10>
		to_string(std::int64_t const n)
	{
		std::array<char, 4 + std::numeric_limits<std::int64_t>::digits10> ret;
		char *p = &ret.back();
		*p = '\0';
		// we want "un" to be the absolute value
		// since the absolute of INT64_MIN cannot be represented by a signed
		// int64, we calculate the abs in unsigned space
		std::uint64_t un = n < 0
			? std::numeric_limits<std::uint64_t>::max() - std::uint64_t(n) + 1
			: std::uint64_t(n);
		do {
			*--p = char('0' + un % 10);
			un /= 10;
		} while (un);
		if (n < 0) *--p = '-';
		std::memmove(ret.data(), p, std::size_t(&ret.back() - p + 1));
		return ret;
	}

	bool is_alpha(char c)
	{
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
	}

	bool is_print(char c)
	{
		return c >= 32 && c < 127;
	}

	bool is_space(char c)
	{
		return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
	}

	char to_lower(char const c)
	{
		auto const uc = static_cast<unsigned char>(c);
		unsigned const is_upper = static_cast<unsigned>(uc - 'A') < 26;
		return char(uc | (is_upper << 5));
	}

	bool string_begins_no_case(string_view s1, string_view s2)
	{
		if (s2.size() < s1.size()) return false;
		return std::equal(s1.begin(), s1.end(), s2.begin()
			, [](char const c1, char const c2)
			{ return to_lower(c1) == to_lower(c2); });
	}

	bool string_equal_no_case(string_view s1, string_view s2)
	{
		if (s1.size() != s2.size()) return false;
		return std::equal(s1.begin(), s1.end(), s2.begin()
			, [] (char const c1, char const c2)
			{ return to_lower(c1) == to_lower(c2); });
	}

	int string_compare_no_case(string_view const s1, string_view const s2)
	{
		std::size_t const n = std::min(s1.size(), s2.size());
		for (std::size_t i = 0; i < n; ++i)
		{
			// unsigned, so ordering bytes >= 0x80 doesn't depend on
			// whether char is signed on this platform
			auto const c1 = static_cast<unsigned char>(to_lower(s1[i]));
			auto const c2 = static_cast<unsigned char>(to_lower(s2[i]));
			if (c1 != c2)
				return c1 < c2 ? -1 : 1;
		}
		if (s1.size() != s2.size())
			return s1.size() < s2.size() ? -1 : 1;
		return 0;
	}

	// generate a url-safe random string
	void url_random(span<char> dest)
	{
		// http-accepted characters:
		// excluding ', since some buggy trackers don't support that
		static char const printable[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
			"abcdefghijklmnopqrstuvwxyz-_.!~*()";

		// the random number
		std::generate(dest.begin(), dest.end()
			, []{ return printable[random(sizeof(printable) - 2)]; });
	}

	bool string_ends_with(string_view s1, string_view s2)
	{
		return s1.size() >= s2.size() && std::equal(s2.rbegin(), s2.rend(), s1.rbegin());
	}

	bool string_ends_with_no_case(string_view s1, string_view s2)
	{
		return s1.size() >= s2.size() && string_equal_no_case(s1.substr(s1.size() - s2.size()), s2);
	}

	int search(span<char const> src, span<char const> target)
	{
		TORRENT_ASSERT(!src.empty());
		TORRENT_ASSERT(!target.empty());
		TORRENT_ASSERT(target.size() >= src.size());
		TORRENT_ASSERT(target.size() < std::numeric_limits<int>::max());

		auto const it = std::search(target.begin(), target.end(), src.begin(), src.end());

		// no complete sync
		if (it == target.end()) return -1;
		return static_cast<int>(it - target.begin());
	}

	char* allocate_string_copy(string_view str)
	{
		if (str.empty()) return nullptr;
		auto* tmp = new char[str.size() + 1];
		std::copy(str.data(), str.data() + str.size(), tmp);
		tmp[str.size()] = '\0';
		return tmp;
	}

#if TORRENT_ABI_VERSION == 1 \
	|| !defined TORRENT_DISABLE_LOGGING
	std::string print_listen_interfaces(std::vector<listen_interface_t> const& in)
	{
		std::string ret;
		for (auto const& i : in)
		{
			if (!ret.empty()) ret += ',';

			error_code ec;
			make_address_v6(i.device, ec);
			if (!ec)
			{
				// IPv6 addresses must be wrapped in square brackets
				ret += '[';
				ret += i.device;
				ret += ']';
			}
			else
			{
				ret += i.device;
			}
			ret += ':';
			ret += to_string(i.port).data();
			if (i.ssl) ret += 's';
			if (i.local) ret += 'l';
		}

		return ret;
	}
#endif

	string_view strip_string(string_view in)
	{
		while (!in.empty() && is_space(in.front()))
			in.remove_prefix(1);

		while (!in.empty() && is_space(in.back()))
			in.remove_suffix(1);
		return in;
	}

	// this parses the string that's used as the listen_interfaces setting.
	// it is a comma-separated list of IP or device names with ports. For
	// example: "eth0:6881,eth1:6881" or "127.0.0.1:6881"
	std::vector<listen_interface_t> parse_listen_interfaces(std::string const& in
		, std::vector<std::string>& err)
	{
		std::vector<listen_interface_t> out;

		string_view rest = in;
		while (!rest.empty())
		{
			string_view element;
			std::tie(element, rest) = split_string_quotes(rest, ',');

			element = strip_string(element);
			if (element.size() > 1 && element.front() == '"' && element.back() == '"')
				element = element.substr(1, element.size() - 2);
			if (element.empty()) continue;

			listen_interface_t iface;
			iface.ssl = false;
			iface.local = false;

			string_view port;
			if (element.front() == '[')
			{
				auto const pos = element.find_first_of(']', 0);
				if (pos == string_view::npos
					|| pos+1 >= element.size()
					|| element[pos+1] != ':')
				{
					err.emplace_back(element);
					continue;
				}

				iface.device = strip_string(element.substr(1, pos - 1));

				port = strip_string(element.substr(pos + 2));
			}
			else
			{
				// consume device name
				auto const pos = element.find_first_of(':', 0);
				iface.device = strip_string(element.substr(0, pos));
				if (pos == string_view::npos)
				{
					err.emplace_back(element);
					continue;
				}
				port = strip_string(element.substr(pos + 1));
			}

			// consume port
			std::string port_str;
			for (std::size_t i = 0; i < port.size() && is_digit(port[i]); ++i)
				port_str += port[i];

			if (port_str.empty() || port_str.size() > 5)
			{
				err.emplace_back(element);
				continue;
			}

			auto const port_num = parse_decimal(port_str);
			if (!port_num || *port_num < 0 || *port_num > 65535)
			{
				err.emplace_back(element);
				continue;
			}
			iface.port = *port_num;

			port.remove_prefix(port_str.size());
			port = strip_string(port);

			// consume potential SSL 's'
			for (auto const c : port)
			{
				switch (c)
				{
					case 's': iface.ssl = true; break;
					case 'l': iface.local = true; break;
				}
			}

			TORRENT_ASSERT(iface.port >= 0);
			out.emplace_back(iface);
		}

		return out;
	}

	// this parses the string that's used as the dht_bootstrap setting.
	// it is a comma-separated list of IP or hostnames with ports. For
	// example: "router.bittorrent.com:6881,router.utorrent.com:6881" or "127.0.0.1:6881"
	void parse_comma_separated_string_port(std::string const& in
		, std::vector<std::pair<std::string, int>>& out)
	{
		out.clear();

		std::string::size_type start = 0;
		std::string::size_type end = 0;

		while (start < in.size())
		{
			// skip leading spaces
			while (start < in.size()
				&& is_space(in[start]))
				++start;

			end = in.find_first_of(',', start);
			if (end == std::string::npos) end = in.size();

			std::string::size_type colon = in.find_last_of(':', end);

			if (colon != std::string::npos && colon > start)
			{
				auto const port =
					parse_decimal(strip_string(string_view(in).substr(colon + 1, end - colon - 1)));
				if (!port)
				{
					start = end + 1;
					continue;
				}

				// skip trailing spaces
				std::string::size_type soft_end = colon;
				while (soft_end > start
					&& is_space(in[soft_end - 1]))
					--soft_end;

				// in case this is an IPv6 address, strip off the square brackets
				// to make it more easily parsable into an ip::address
				if (in[start] == '[') ++start;
				if (soft_end > start && in[soft_end-1] == ']') --soft_end;

				out.emplace_back(in.substr(start, soft_end - start), *port);
			}

			start = end + 1;
		}
	}

	void parse_comma_separated_string(std::string const& in, std::vector<std::string>& out)
	{
		out.clear();

		std::string::size_type start = 0;
		std::string::size_type end = 0;

		while (start < in.size())
		{
			// skip leading spaces
			while (start < in.size()
				&& is_space(in[start]))
				++start;

			end = in.find_first_of(',', start);
			if (end == std::string::npos) end = in.size();

			// skip trailing spaces
			std::string::size_type soft_end = end;
			while (soft_end > start
				&& is_space(in[soft_end - 1]))
				--soft_end;

			out.push_back(in.substr(start, soft_end - start));
			start = end + 1;
		}
	}

	std::pair<string_view, string_view> split_string(string_view last, char const sep)
	{
		auto const pos = last.find(sep);
		if (pos == string_view::npos) return {last, {}};
		else return {last.substr(0, pos), last.substr(pos + 1)};
	}

	std::pair<string_view, string_view> split_string_quotes(string_view last, char const sep)
	{
		if (last.empty()) return {{}, {}};

		std::size_t pos = 0;
		if (last[0] == '"' && sep != '"')
		{
			for (auto const c : last.substr(1))
			{
				++pos;
				if (c == '"') break;
			}
		}
		std::size_t found_sep = 0;
		for (char const c : last.substr(pos))
		{
			if (c == sep)
			{
				found_sep = 1;
				break;
			}
			++pos;
		}
		return {last.substr(0, pos), last.substr(pos + found_sep)};
	}

	string_view ltrim(string_view s)
	{
		while (!s.empty() && is_space(s.front()))
			s.remove_prefix(1);
		return s;
	}

	namespace {
		std::string format_host_authority(std::string host, int const port)
		{
			bool const has_port = port > 0;

			if (!host.empty() && host.front() == '[' && host.back() == ']')
			{
				if (has_port)
				{
					host += ":";
					host += to_string(port).data();
				}
				return host;
			}

			if (host.find(':') != std::string::npos)
			{
				host = "[" + host;
				host += ']';
			}

			if (has_port)
			{
				host += ":";
				host += to_string(port).data();
			}
			return host;
		}
	}

	std::string format_host_for_connect(std::string host, unsigned short const port)
	{
		// Handle edge case: if no port specified, return host as-is
		if (port == 0) return host;

		return format_host_authority(std::move(host), port);
	}

	std::string format_host_header(std::string host, int const port, int const default_port)
	{
		return format_host_authority(
			std::move(host), (port <= 0 || port == default_port) ? 0 : port);
	}

#if TORRENT_USE_I2P

	bool is_i2p_url(string_view url)
	{
		error_code ec;
		return is_i2p_hostname(parse_url_view(url, ec).hostname);
	}

	bool is_i2p_hostname(string_view const hostname)
	{
		// an IPv6 literal with a zone ID can be crafted to end in ".i2p", a
		// colon can never appear in an i2p hostname
		return hostname.find(':') == string_view::npos
			&& string_ends_with_no_case(hostname, ".i2p"_sv);
	}

	bool is_valid_i2p_name(string_view const name)
	{
		// the union of the i2p hostname alphabet and the i2p base64 alphabet.
		// Anything else, like whitespace or newlines, could inject arguments or
		// commands into the SAM protocol
		return !name.empty() && std::all_of(name.begin(), name.end(), [](char const c) {
			return is_alpha(c) || is_digit(c) || c == '.' || c == '-' || c == '~' || c == '=';
		});
	}

#endif
}
