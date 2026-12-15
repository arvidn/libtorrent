/*

Copyright (c) 2012, 2014-2021, Arvid Norberg
Copyright (c) 2016, 2020, Alden Torres
Copyright (c) 2016, Steven Siloti
Copyright (c) 2017, Pavel Pimenov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_STRING_UTIL_HPP_INCLUDED
#define TORRENT_STRING_UTIL_HPP_INCLUDED

#include "libtorrent/config.hpp"
#include "libtorrent/string_view.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/error_code.hpp"

#include <vector>
#include <string>
#include <cstdint>
#include <limits>
#include <optional>
#include <array> // for std::array

namespace libtorrent::aux {

	TORRENT_EXTRA_EXPORT bool is_alpha(char c);

	TORRENT_EXTRA_EXPORT
		std::array<char, 4 + std::numeric_limits<std::int64_t>::digits10>
		to_string(std::int64_t n);

	inline bool is_digit(char c)
	{ return c >= '0' && c <= '9'; }
	inline void ensure_trailing_slash(std::string& url)
	{
		if (url.empty() || url[url.size() - 1] != '/')
			url += '/';
	}

	TORRENT_EXTRA_EXPORT string_view strip_string(string_view in);

	// parses the leading decimal digits of the string and returns the value.
	// Returns an empty optional if the string doesn't start with a number, or
	// if the number doesn't fit in an int. std::atoi() is undefined for
	// out-of-range values, and in practice truncates them into the valid range,
	// which defeats any range check made on the result. Unlike atoi(), a
	// successful parse of a negative number is distinguishable from a failure.
	TORRENT_EXTRA_EXPORT std::optional<int> parse_decimal(string_view str);

	TORRENT_EXTRA_EXPORT bool is_print(char c);
	TORRENT_EXTRA_EXPORT bool is_space(char c);
	TORRENT_EXTRA_EXPORT char to_lower(char c);

	TORRENT_EXTRA_EXPORT bool string_begins_no_case(string_view s1, string_view s2);
	TORRENT_EXTRA_EXPORT bool string_equal_no_case(string_view s1, string_view s2);

	// case-insensitive, byte-wise ordering: -1, 0 or 1 for s1 < s2, s1 ==
	// s2 or s1 > s2. Compares directly against the given string_views, so
	// callers doing this in a hot loop don't need to allocate a
	// lowercased copy of either one first.
	TORRENT_EXTRA_EXPORT int string_compare_no_case(string_view s1, string_view s2);

	TORRENT_EXTRA_EXPORT void url_random(span<char> dest);

	TORRENT_EXTRA_EXPORT bool string_ends_with(string_view s1, string_view s2);
	TORRENT_EXTRA_EXPORT bool string_ends_with_no_case(string_view s1, string_view s2);

	// Returns offset at which src matches target.
	// If no sync found, return -1
	TORRENT_EXTRA_EXPORT int search(span<char const> src, span<char const> target);

	struct listen_interface_t
	{
		std::string device;
		int port;
		bool ssl;
		bool local;
		friend bool operator==(listen_interface_t const& lhs, listen_interface_t const& rhs)
		{
			return lhs.device == rhs.device
				&& lhs.port == rhs.port
				&& lhs.ssl == rhs.ssl
				&& lhs.local == rhs.local;
		}
	};

	// this parses the string that's used as the listen_interfaces setting.
	// it is a comma-separated list of IP or device names with ports. For
	// example: "eth0:6881,eth1:6881" or "127.0.0.1:6881"
	TORRENT_EXTRA_EXPORT std::vector<listen_interface_t> parse_listen_interfaces(
		std::string const& in, std::vector<std::string>& errors);

#if TORRENT_ABI_VERSION == 1 \
	|| !defined TORRENT_DISABLE_LOGGING
	TORRENT_EXTRA_EXPORT std::string print_listen_interfaces(
		std::vector<listen_interface_t> const& in);
#endif

	// this parses the string that's used as the listen_interfaces setting.
	// it is a comma-separated list of IP or device names with ports. For
	// example: "eth0:6881,eth1:6881" or "127.0.0.1:6881"
	TORRENT_EXTRA_EXPORT void parse_comma_separated_string_port(
		std::string const& in, std::vector<std::pair<std::string, int>>& out);

	// this parses the string that's used as the outgoing_interfaces setting.
	// it is a comma separated list of IPs and device names. For example:
	// "eth0, eth1, 127.0.0.1"
	TORRENT_EXTRA_EXPORT void parse_comma_separated_string(
		std::string const& in, std::vector<std::string>& out);

	// strdup is not part of the C standard. Some systems
	// don't have it and it won't be available when building
	// in strict ANSI mode
	TORRENT_EXTRA_EXPORT char* allocate_string_copy(string_view str);

	// searches for separator ('sep') in the string 'last'.
	// if found, returns the string_view representing the range from the start of
	// `last` up to (but not including) the separator. The second return value is
	// the remainder of the string, starting one character after the separator.
	// if no separator is found, the whole string is returned and the second
	// return value is an empty string_view.
	TORRENT_EXTRA_EXPORT std::pair<string_view, string_view> split_string(string_view last, char sep);

	// same as split_string, but if one sub-string starts with a double quote
	// (") separators are ignored until the end double-quote. Unless if the
	// separator itself is a double quote.
	TORRENT_EXTRA_EXPORT std::pair<string_view, string_view> split_string_quotes(
		string_view last, char sep);

	// removes whitespaces at the beginning of the string_view
	TORRENT_EXTRA_EXPORT string_view ltrim(string_view s);

	// Format a hostname with port for HTTP CONNECT request per RFC 9110 Section 9.3.6.
	// The authority component must be in the form "host:port" where IPv6 literals
	// are enclosed in square brackets as defined in RFC 3986 Section 3.2.2.
	// Assumes host parameter contains no port suffix.
	// Rules:
	// - if port == 0, return host unchanged
	// - if host is already bracketed IPv6: [addr], append ":port"
	// - if host contains colons (IPv6), bracket and append ":port" -> [host]:port
	// - otherwise append ":port" for regular hostnames/IPv4
	TORRENT_EXTRA_EXPORT std::string format_host_for_connect(std::string host, unsigned short port);

	// Format a hostname for an HTTP Host header. IPv6 literals are bracketed,
	// and the port is omitted when it is not positive or matches the default.
	TORRENT_EXTRA_EXPORT std::string format_host_header(
		std::string host, int port, int default_port);

#if TORRENT_USE_I2P

	// i2p hostnames are at most 67 characters, this leaves room for b32 and
	// b33 addresses
	constexpr std::size_t max_i2p_name_len = 255;

	// typical destinations are around 520 base64 characters, key certificates
	// may make them larger
	constexpr std::size_t max_i2p_destination_len = 4096;

	TORRENT_EXTRA_EXPORT bool is_i2p_url(string_view url);
	TORRENT_EXTRA_EXPORT bool is_i2p_hostname(string_view hostname);

	// returns true if name only contains characters valid in an i2p hostname
	// or an i2p base64 destination, and is safe to embed in a SAM command
	TORRENT_EXTRA_EXPORT bool is_valid_i2p_name(string_view name);

#endif
}

#endif
