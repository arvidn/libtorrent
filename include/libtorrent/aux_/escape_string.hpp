/*

Copyright (c) 2004-2005, 2007, 2009, 2012-2018, 2020, Arvid Norberg
Copyright (c) 2015, Mikhail Titov
Copyright (c) 2016, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_ESCAPE_STRING_HPP_INCLUDED
#define TORRENT_ESCAPE_STRING_HPP_INCLUDED

#include <string>
#include "libtorrent/config.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/string_view.hpp"
#include "libtorrent/flags.hpp"
#if TORRENT_USE_I2P
#include <vector>
#include <optional>
#include "libtorrent/span.hpp"
#include "libtorrent/sha1_hash.hpp"
#endif

namespace libtorrent {

	TORRENT_EXTRA_EXPORT std::string unescape_string(string_view s, error_code& ec);
	// replaces all disallowed URL characters by their %-encoding
	TORRENT_EXTRA_EXPORT std::string escape_string(string_view str);
	// same as escape_string but does not encode '/'
	TORRENT_EXTRA_EXPORT std::string escape_path(string_view str);
	// if the url does not appear to be encoded, and it contains illegal url characters
	// it will be encoded
	TORRENT_EXTRA_EXPORT std::string maybe_url_encode(string_view url);

	TORRENT_EXTRA_EXPORT string_view trim(string_view);
	TORRENT_EXTRA_EXPORT string_view::size_type find(string_view haystack
		, string_view needle, string_view::size_type pos);

	// returns true if the given string (not 0-terminated) contains
	// characters that would need to be escaped if used in a URL
	TORRENT_EXTRA_EXPORT bool need_encoding(char const* str, int len);

	// encodes a string using the base64 scheme
	TORRENT_EXTRA_EXPORT std::string base64encode(std::string const& s);
#if TORRENT_USE_I2P
	// encodes a string using the base32 scheme
	TORRENT_EXTRA_EXPORT std::string base32encode_i2p(span<char const> s);
	// decodes the i2p base64 alphabet, where '-' and '~' replace '+' and '/'.
	// Only the canonical, padded encoding is accepted. Any other input throws
	// system_error with errors::invalid_escaped_string
	TORRENT_EXTRA_EXPORT std::vector<char> base64decode_i2p(string_view s);
	TORRENT_EXTRA_EXPORT bool is_valid_i2p_destination(string_view dest);
	// the sha256 of the decoded destination, i.e. the identity of the
	// b32.i2p address. dest must be a valid destination
	TORRENT_EXTRA_EXPORT sha256_hash i2p_destination_hash(string_view dest);
	// if hostname is a <52 base32 characters>.b32.i2p address, returns the
	// destination hash it encodes
	TORRENT_EXTRA_EXPORT std::optional<sha256_hash> parse_b32_i2p(string_view hostname);
#endif
	TORRENT_EXTRA_EXPORT std::string base32decode(string_view s);

	// replaces \ with /
	TORRENT_EXTRA_EXPORT void convert_path_to_posix(std::string& path);

	TORRENT_EXTRA_EXPORT std::string read_until(char const*& str, char delim
		, char const* end);

#if defined TORRENT_WINDOWS
	TORRENT_EXTRA_EXPORT std::wstring convert_to_wstring(std::string const& s);
	TORRENT_EXTRA_EXPORT std::string convert_from_wstring(std::wstring const& s);
#endif

#if TORRENT_NATIVE_UTF8
	inline std::string const& convert_from_native(std::string const& s) { return s; }
#else
	TORRENT_EXTRA_EXPORT std::string convert_from_native(std::string const& s);
#endif
}

#endif // TORRENT_ESCAPE_STRING_HPP_INCLUDED
