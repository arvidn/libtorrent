/*

Copyright (c) 2013-2020, 2022, Arvid Norberg
Copyright (c) 2015, Mikhail Titov
Copyright (c) 2016, 2018, 2020, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2016, Steven Siloti
Copyright (c) 2017, Pavel Pimenov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/hex.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/aux_/string_ptr.hpp"
#include <array>
#include <iostream>
#include <cstring> // for strcmp
#include "libtorrent/aux_/escape_string.hpp" // for trim

using namespace lt;
using namespace lt::aux;

TORRENT_TEST(maybe_url_encode)
{
	// test maybe_url_encode
	TEST_EQUAL(maybe_url_encode("http://test:test@abc.com/abc<>abc"), "http://test:test@abc.com/abc%3c%3eabc");
	TEST_EQUAL(maybe_url_encode("http://abc.com/foo bar"), "http://abc.com/foo%20bar");
	TEST_EQUAL(maybe_url_encode("http://abc.com:80/foo bar"), "http://abc.com:80/foo%20bar");
	TEST_EQUAL(maybe_url_encode("http://abc.com:8080/foo bar"), "http://abc.com:8080/foo%20bar");
	TEST_EQUAL(maybe_url_encode("http://[::1]:80/foo bar"), "http://[::1]:80/foo%20bar");
	TEST_EQUAL(maybe_url_encode("http://abc.com/foo#bar"), "http://abc.com/foo%23bar");
	TEST_EQUAL(maybe_url_encode("abc"), "abc");
	TEST_EQUAL(maybe_url_encode("http://abc.com/abc"), "http://abc.com/abc");
}

TORRENT_TEST(hex)
{
	static char const str[] = "0123456789012345678901234567890123456789";
	std::array<char, 20> bin;
	TEST_CHECK(aux::from_hex({str, 40}, bin.data()));
	std::array<char, 41> hex;
	hex.back() = 'x';
	aux::to_hex(bin, hex.data());
	TEST_CHECK(hex.back() == 'x');
	hex.back() = '\0';
	TEST_CHECK(std::strcmp(hex.data(), str) == 0);

	TEST_CHECK(aux::to_hex({"\x55\x73",2}) == "5573");
	TEST_CHECK(aux::to_hex({"\xaB\xd0",2}) == "abd0");

	// an odd number of digits leaves the last one unpaired. The buffer is
	// sized exactly, so there is no terminator to stop the loop early
	char odd[39];
	std::memset(odd, '0', sizeof(odd));
	char odd_bin[(sizeof(odd) + 1) / 2];
	TEST_CHECK(!aux::from_hex(odd, odd_bin));

	static char const hex_chars[] = "0123456789abcdefABCDEF";

	for (int i = 1; i < 255; ++i)
	{
		bool const hex_loop = std::strchr(hex_chars, i) != nullptr;
		char const c = char(i);
		TEST_EQUAL(aux::is_hex(c), hex_loop);
	}

	TEST_EQUAL(aux::hex_to_int('0'), 0);
	TEST_EQUAL(aux::hex_to_int('7'), 7);
	TEST_EQUAL(aux::hex_to_int('a'), 10);
	TEST_EQUAL(aux::hex_to_int('f'), 15);
	TEST_EQUAL(aux::hex_to_int('b'), 11);
	TEST_EQUAL(aux::hex_to_int('t'), -1);
	TEST_EQUAL(aux::hex_to_int('g'), -1);
}

TORRENT_TEST(is_space)
{
	TEST_CHECK(!is_space('C'));
	TEST_CHECK(!is_space('\b'));
	TEST_CHECK(!is_space('8'));
	TEST_CHECK(!is_space('='));
	TEST_CHECK(is_space(' '));
	TEST_CHECK(is_space('\t'));
	TEST_CHECK(is_space('\n'));
	TEST_CHECK(is_space('\r'));
	TEST_CHECK(is_space('\f'));
	TEST_CHECK(is_space('\v'));
}

TORRENT_TEST(to_lower)
{
	TEST_CHECK(to_lower('C') == 'c');
	TEST_CHECK(to_lower('c') == 'c');
	TEST_CHECK(to_lower('-') == '-');
	TEST_CHECK(to_lower('&') == '&');
}

TORRENT_TEST(string_equal_no_case)
{
	TEST_CHECK(string_equal_no_case("foobar", "FoobAR"));
	TEST_CHECK(string_equal_no_case("foobar", "foobar"));
	TEST_CHECK(!string_equal_no_case("foobar", "foobar "));
	TEST_CHECK(!string_equal_no_case("foobar", "F00"));
	TEST_CHECK(!string_equal_no_case("foobar", "foo"));
	TEST_CHECK(!string_equal_no_case("foo", "foobar"));

	TEST_CHECK(string_begins_no_case("foobar", "FoobAR --"));
	TEST_CHECK(string_begins_no_case("foo", "foobar"));
	TEST_CHECK(!string_begins_no_case("foobar", "F00"));
	TEST_CHECK(!string_begins_no_case("foobar", "foo"));

	TEST_CHECK(string_ends_with("foobar", "bar"));
	TEST_CHECK(string_ends_with("name.txt", ".txt"));
	TEST_CHECK(string_ends_with("name.a.b", ".a.b"));
	TEST_CHECK(!string_ends_with("-- FoobAR", "foobar"));
	TEST_CHECK(!string_ends_with("foobar", "F00"));
	TEST_CHECK(!string_ends_with("foobar", "foo"));
	TEST_CHECK(!string_ends_with("foo", "foobar"));

	TEST_CHECK(string_ends_with_no_case("foobar", "bar"));
	TEST_CHECK(string_ends_with_no_case("name.I2P", ".i2p"));
	TEST_CHECK(string_ends_with_no_case("name.i2p", ".I2p"));
	TEST_CHECK(string_ends_with_no_case("foobar", ""));
	TEST_CHECK(string_ends_with_no_case("", ""));
	TEST_CHECK(!string_ends_with_no_case("foobar", "foo"));
	TEST_CHECK(!string_ends_with_no_case("bar", "foobar"));
	TEST_CHECK(!string_ends_with_no_case("name.i2q", ".i2p"));
}

TORRENT_TEST(string_compare_no_case)
{
	TEST_EQUAL(string_compare_no_case("foobar", "FOOBAR"), 0);
	TEST_EQUAL(string_compare_no_case("AbC", "aBc"), 0);
	TEST_EQUAL(string_compare_no_case("", ""), 0);

	TEST_CHECK(string_compare_no_case("abc", "abd") < 0);
	TEST_CHECK(string_compare_no_case("abd", "abc") > 0);
	TEST_CHECK(string_compare_no_case("Abc", "abd") < 0);

	// a shorter string that's a prefix of the longer one sorts first
	TEST_CHECK(string_compare_no_case("abc", "abcd") < 0);
	TEST_CHECK(string_compare_no_case("abcd", "abc") > 0);
	TEST_CHECK(string_compare_no_case("", "a") < 0);
	TEST_CHECK(string_compare_no_case("a", "") > 0);

	// bytes >= 0x80 must sort by their unsigned value, regardless of
	// whether char is signed on this platform (0x7f < 0xff, not the
	// reverse a signed comparison of the raw char values would give)
	TEST_CHECK(string_compare_no_case("\x7f", "\xff") < 0);
	TEST_CHECK(string_compare_no_case("\xff", "\x7f") > 0);
	TEST_CHECK(string_compare_no_case("\x80", "\x81") < 0);
	TEST_CHECK(string_compare_no_case("\xfe", "\xff") < 0);
	TEST_EQUAL(string_compare_no_case("\xff", "\xff"), 0);
}

TORRENT_TEST(to_string)
{
	TEST_CHECK(to_string(345).data() == std::string("345"));
	TEST_CHECK(to_string(-345).data() == std::string("-345"));
	TEST_CHECK(to_string(std::numeric_limits<std::int64_t>::max()).data() == std::string("9223372036854775807"));
	TEST_CHECK(to_string(std::numeric_limits<std::int64_t>::min()).data() == std::string("-9223372036854775808"));

	TEST_CHECK(to_string(0).data() == std::string("0"));
	TEST_CHECK(to_string(10).data() == std::string("10"));
	TEST_CHECK(to_string(100).data() == std::string("100"));
	TEST_CHECK(to_string(1000).data() == std::string("1000"));
	TEST_CHECK(to_string(10000).data() == std::string("10000"));
	TEST_CHECK(to_string(100000).data() == std::string("100000"));
	TEST_CHECK(to_string(1000000).data() == std::string("1000000"));
	TEST_CHECK(to_string(10000000).data() == std::string("10000000"));
	TEST_CHECK(to_string(100000000).data() == std::string("100000000"));
	TEST_CHECK(to_string(1000000000).data() == std::string("1000000000"));
	TEST_CHECK(to_string(10000000000).data() == std::string("10000000000"));
	TEST_CHECK(to_string(100000000000).data() == std::string("100000000000"));
	TEST_CHECK(to_string(1000000000000).data() == std::string("1000000000000"));
	TEST_CHECK(to_string(10000000000000).data() == std::string("10000000000000"));
	TEST_CHECK(to_string(100000000000000).data() == std::string("100000000000000"));
	TEST_CHECK(to_string(1000000000000000).data() == std::string("1000000000000000"));

	TEST_CHECK(to_string(9).data() == std::string("9"));
	TEST_CHECK(to_string(99).data() == std::string("99"));
	TEST_CHECK(to_string(999).data() == std::string("999"));
	TEST_CHECK(to_string(9999).data() == std::string("9999"));
	TEST_CHECK(to_string(99999).data() == std::string("99999"));
	TEST_CHECK(to_string(999999).data() == std::string("999999"));
	TEST_CHECK(to_string(9999999).data() == std::string("9999999"));
	TEST_CHECK(to_string(99999999).data() == std::string("99999999"));
	TEST_CHECK(to_string(999999999).data() == std::string("999999999"));
	TEST_CHECK(to_string(9999999999).data() == std::string("9999999999"));
	TEST_CHECK(to_string(99999999999).data() == std::string("99999999999"));
	TEST_CHECK(to_string(999999999999).data() == std::string("999999999999"));
	TEST_CHECK(to_string(9999999999999).data() == std::string("9999999999999"));
	TEST_CHECK(to_string(99999999999999).data() == std::string("99999999999999"));
	TEST_CHECK(to_string(999999999999999).data() == std::string("999999999999999"));
	TEST_CHECK(to_string(9999999999999999).data() == std::string("9999999999999999"));
	TEST_CHECK(to_string(99999999999999999).data() == std::string("99999999999999999"));
	TEST_CHECK(to_string(999999999999999999).data() == std::string("999999999999999999"));

	TEST_CHECK(to_string(-10).data() == std::string("-10"));
	TEST_CHECK(to_string(-100).data() == std::string("-100"));
	TEST_CHECK(to_string(-1000).data() == std::string("-1000"));
	TEST_CHECK(to_string(-10000).data() == std::string("-10000"));
	TEST_CHECK(to_string(-100000).data() == std::string("-100000"));
	TEST_CHECK(to_string(-1000000).data() == std::string("-1000000"));
	TEST_CHECK(to_string(-10000000).data() == std::string("-10000000"));
	TEST_CHECK(to_string(-100000000).data() == std::string("-100000000"));
	TEST_CHECK(to_string(-1000000000).data() == std::string("-1000000000"));
	TEST_CHECK(to_string(-10000000000).data() == std::string("-10000000000"));
	TEST_CHECK(to_string(-100000000000).data() == std::string("-100000000000"));
	TEST_CHECK(to_string(-1000000000000).data() == std::string("-1000000000000"));
	TEST_CHECK(to_string(-10000000000000).data() == std::string("-10000000000000"));
	TEST_CHECK(to_string(-100000000000000).data() == std::string("-100000000000000"));
	TEST_CHECK(to_string(-1000000000000000).data() == std::string("-1000000000000000"));

	TEST_CHECK(to_string(-9).data() == std::string("-9"));
	TEST_CHECK(to_string(-99).data() == std::string("-99"));
	TEST_CHECK(to_string(-999).data() == std::string("-999"));
	TEST_CHECK(to_string(-9999).data() == std::string("-9999"));
	TEST_CHECK(to_string(-99999).data() == std::string("-99999"));
	TEST_CHECK(to_string(-999999).data() == std::string("-999999"));
	TEST_CHECK(to_string(-9999999).data() == std::string("-9999999"));
	TEST_CHECK(to_string(-99999999).data() == std::string("-99999999"));
	TEST_CHECK(to_string(-999999999).data() == std::string("-999999999"));
	TEST_CHECK(to_string(-9999999999).data() == std::string("-9999999999"));
	TEST_CHECK(to_string(-99999999999).data() == std::string("-99999999999"));
	TEST_CHECK(to_string(-999999999999).data() == std::string("-999999999999"));
	TEST_CHECK(to_string(-9999999999999).data() == std::string("-9999999999999"));
	TEST_CHECK(to_string(-99999999999999).data() == std::string("-99999999999999"));
	TEST_CHECK(to_string(-999999999999999).data() == std::string("-999999999999999"));
	TEST_CHECK(to_string(-9999999999999999).data() == std::string("-9999999999999999"));
	TEST_CHECK(to_string(-99999999999999999).data() == std::string("-99999999999999999"));
	TEST_CHECK(to_string(-999999999999999999).data() == std::string("-999999999999999999"));
}

TORRENT_TEST(parse_decimal)
{
	TEST_EQUAL(parse_decimal("0").value(), 0);
	TEST_EQUAL(parse_decimal("80").value(), 80);
	TEST_EQUAL(parse_decimal("65535").value(), 65535);
	TEST_EQUAL(parse_decimal("2147483647").value(), 2147483647);

	// a negative number parses successfully, and is distinguishable from a
	// parse failure
	TEST_EQUAL(parse_decimal("-4").value(), -4);
	TEST_EQUAL(parse_decimal("-1").value(), -1);

	// only the leading digits are parsed
	TEST_EQUAL(parse_decimal("200 OK").value(), 200);
	TEST_EQUAL(parse_decimal("80/announce").value(), 80);

	// not a number
	TEST_CHECK(!parse_decimal(""));
	TEST_CHECK(!parse_decimal("abc"));
	TEST_CHECK(!parse_decimal(" 80"));

	// out of range. These must not wrap into the valid range
	TEST_CHECK(!parse_decimal("2147483648"));
	TEST_CHECK(!parse_decimal("4294967376"));
	TEST_CHECK(!parse_decimal("4294967496 Forbidden"));
	TEST_CHECK(!parse_decimal("99999999999999999999"));
}

#if TORRENT_USE_I2P
namespace {

template <size_t N>
std::vector<char> to_vec(char const (&str)[N])
{
	return std::vector<char>(&str[0], &str[N - 1]);
}
}
#endif

TORRENT_TEST(base64)
{
	// base64 test vectors from http://www.faqs.org/rfcs/rfc4648.html
	TEST_CHECK(base64encode("") == "");
	TEST_CHECK(base64encode("f") == "Zg==");
	TEST_CHECK(base64encode("fo") == "Zm8=");
	TEST_CHECK(base64encode("foo") == "Zm9v");
	TEST_CHECK(base64encode("foob") == "Zm9vYg==");
	TEST_CHECK(base64encode("fooba") == "Zm9vYmE=");
	TEST_CHECK(base64encode("foobar") == "Zm9vYmFy");
#if TORRENT_USE_I2P
	TEST_CHECK(base64decode_i2p("") == to_vec(""));
	TEST_CHECK(base64decode_i2p("Zg==") == to_vec("f"));
	TEST_CHECK(base64decode_i2p("Zm8=") == to_vec("fo"));
	TEST_CHECK(base64decode_i2p("Zm9v") == to_vec("foo"));
	TEST_CHECK(base64decode_i2p("Zm9vYg==") == to_vec("foob"));
	TEST_CHECK(base64decode_i2p("Zm9vYmE=") == to_vec("fooba"));
	TEST_CHECK(base64decode_i2p("Zm9vYmFy") == to_vec("foobar"));

	// the two characters that differ from the standard alphabet
	TEST_CHECK(base64decode_i2p("-~8=") == to_vec("\xfb\xff"));
	TEST_THROW(base64decode_i2p("+~8="));
	TEST_THROW(base64decode_i2p("-/8="));

	// invalid characters
	TEST_THROW(base64decode_i2p("Zm v"));
	TEST_THROW(base64decode_i2p("Zm9\n"));
	TEST_THROW(base64decode_i2p("Zm9.Zm9v"));
	TEST_THROW(base64decode_i2p("Zm9v\0\0\0\0"_sv));

	// non-canonical padding
	TEST_THROW(base64decode_i2p("Zg"));
	TEST_THROW(base64decode_i2p("Zg="));
	TEST_THROW(base64decode_i2p("Zg==="));
	TEST_THROW(base64decode_i2p("Zm8"));
	TEST_THROW(base64decode_i2p("Zm8=="));
	TEST_THROW(base64decode_i2p("Zm9v="));
	TEST_THROW(base64decode_i2p("Zm9v===="));
	TEST_THROW(base64decode_i2p("Z==="));
	TEST_THROW(base64decode_i2p("===="));
	TEST_THROW(base64decode_i2p("Zg==Zm9v"));
	TEST_NOTHROW(base64decode_i2p("Zm9vZg=="));
	TEST_THROW(base64decode_i2p("Zg==Zm9vYmFy"));

	// non-zero bits in the last sextet, not belonging to any byte
	TEST_THROW(base64decode_i2p("Zh=="));
	TEST_THROW(base64decode_i2p("Zm9="));
	TEST_CHECK(base64decode_i2p("Zm8=") == to_vec("fo"));

	std::vector<char> test;
	for (int i = 0; i < 256; ++i)
		test.push_back(char(i));
	TEST_CHECK(base64decode_i2p(base64encode_i2p(test)) == test);

	// in an otherwise valid encoding of 1 or 2 bytes, the sextet straddling
	// the end of the data is the only degree of freedom. Every alternative
	// whose unused low bits are non-zero must be rejected, so that encodings
	// map 1:1 to byte strings
	string_view const alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-~";
	for (int i = 0; i < 256; ++i)
	{
		std::string encoded = base64encode_i2p(std::vector<char>{char(i)});
		for (int v = 0; v < 64; ++v)
		{
			encoded[1] = alphabet[std::size_t(v)];
			if ((v & 0xf) == 0)
				TEST_EQUAL(base64encode_i2p(base64decode_i2p(encoded)), encoded);
			else
				TEST_THROW(base64decode_i2p(encoded));
		}
	}
	for (int i = 0; i < 65536; i += 251)
	{
		std::string encoded = base64encode_i2p(std::vector<char>{char(i >> 8), char(i & 0xff)});
		for (int v = 0; v < 64; ++v)
		{
			encoded[2] = alphabet[std::size_t(v)];
			if ((v & 0x3) == 0)
				TEST_EQUAL(base64encode_i2p(base64decode_i2p(encoded)), encoded);
			else
				TEST_THROW(base64decode_i2p(encoded));
		}
	}
#endif
}

#if TORRENT_USE_I2P
namespace {
bool is_valid_i2p_destination(string_view const dest)
{
	return !decode_i2p_destination(dest).empty();
}
}

TORRENT_TEST(i2p_destination)
{
	// 384 bytes of keys and an empty certificate
	std::string const keys(512, 'A');
	std::string const dest = keys + "AAAA";
	TEST_CHECK(is_valid_i2p_destination(dest));
	TEST_CHECK(is_valid_i2p_destination(std::string(508, 'A') + "~-~-AAAA"));
	// certificate with a 1 byte payload
	TEST_CHECK(is_valid_i2p_destination(keys + "AAABAA=="));
	TEST_CHECK(!is_valid_i2p_destination(keys + "AAAB"));
	TEST_CHECK(!is_valid_i2p_destination(dest + "AA=="));
	TEST_CHECK(!is_valid_i2p_destination(dest.substr(1)));
	TEST_CHECK(!is_valid_i2p_destination(keys));
	TEST_CHECK(!is_valid_i2p_destination("Zm9v"));
	TEST_CHECK(!is_valid_i2p_destination(""));
	TEST_CHECK(!is_valid_i2p_destination(keys + "Zm+v"));
	TEST_CHECK(!is_valid_i2p_destination(keys + "Zm/v"));
	TEST_CHECK(!is_valid_i2p_destination("1.2.3.4"));
	TEST_CHECK(!is_valid_i2p_destination(keys + "AAABAA==A"));
	TEST_CHECK(!is_valid_i2p_destination(dest + "=\nfoo"));
	TEST_CHECK(!is_valid_i2p_destination(keys + "AAABAA= ="));

	TEST_CHECK(decode_i2p_destination(dest) == std::vector<char>(387, 0));
	TEST_CHECK(decode_i2p_destination(keys + "AAABAA==").size() == 388);
	TEST_CHECK(decode_i2p_destination(keys + "AAAB").empty());
	TEST_CHECK(decode_i2p_destination("1.2.3.4").empty());

	// well formed, but larger than any defined key type allows
	std::vector<char> big(1025, 0);
	big[385] = char((1025 - 387) >> 8);
	big[386] = char((1025 - 387) & 0xff);
	TEST_CHECK(decode_i2p_destination(base64encode_i2p(big)).empty());
	big.resize(1024);
	big[385] = char((1024 - 387) >> 8);
	big[386] = char((1024 - 387) & 0xff);
	TEST_CHECK(decode_i2p_destination(base64encode_i2p(big)) == big);
}

TORRENT_TEST(base64encode_i2p)
{
	TEST_EQUAL(base64encode_i2p(""_sv), "");
	TEST_EQUAL(base64encode_i2p("foobar"_sv), "Zm9vYmFy");
	TEST_EQUAL(base64encode_i2p("\xfb\xff"_sv), "-~8=");

	std::vector<char> test;
	for (int i = 0; i < 255; ++i)
		test.push_back(char(i));
	TEST_CHECK(base64decode_i2p(base64encode_i2p(test)) == test);

	std::string const dest = std::string(508, 'A') + "~-~-AAAA";
	TEST_EQUAL(base64encode_i2p(decode_i2p_destination(dest)), dest);
}

TORRENT_TEST(parse_b32_i2p)
{
	sha256_hash h;
	for (int i = 0; i < int(h.size()); ++i)
		h[i] = std::uint8_t(i * 7 + 1);
	std::string const label = base32encode_i2p(h);
	TEST_EQUAL(label.size(), 52);

	TEST_CHECK(parse_b32_i2p(label + ".b32.i2p") == h);

	std::string upper = label + ".B32.I2P";
	for (char& c : upper)
		if (c >= 'a' && c <= 'z')
			c = char(c - 'a' + 'A');
	TEST_CHECK(parse_b32_i2p(upper) == h);

	TEST_CHECK(!parse_b32_i2p(label));
	TEST_CHECK(!parse_b32_i2p(label + ".i2p"));
	TEST_CHECK(!parse_b32_i2p(label + ".b32.i2p.com"));
	TEST_CHECK(!parse_b32_i2p(label.substr(1) + ".b32.i2p"));
	TEST_CHECK(!parse_b32_i2p(label + "a.b32.i2p"));
	TEST_CHECK(!parse_b32_i2p("example.i2p"));
	TEST_CHECK(!parse_b32_i2p(".b32.i2p"));
	TEST_CHECK(!parse_b32_i2p(""));
	// encrypted leaseset addresses are longer and don't encode the hash
	TEST_CHECK(!parse_b32_i2p(std::string(56, 'a') + ".b32.i2p"));

	std::string bad = label + ".b32.i2p";
	bad[10] = '0';
	TEST_CHECK(!parse_b32_i2p(bad));

	// alternative spellings decode to the same hash
	std::string alias = label + ".b32.i2p";
	alias[0] = 'i';
	auto const expected = parse_b32_i2p(alias);
	TEST_CHECK(expected);
	alias[0] = '1';
	TEST_CHECK(parse_b32_i2p(alias) == expected);

	// the last character carries 4 padding bits
	std::string trailing = base32encode_i2p(sha256_hash()) + ".b32.i2p";
	TEST_EQUAL(trailing[51], 'a');
	trailing[51] = 'b';
	TEST_CHECK(parse_b32_i2p(trailing) == sha256_hash());
}
#endif

TORRENT_TEST(base32)
{
	// base32 test vectors from http://www.faqs.org/rfcs/rfc4648.html

#if TORRENT_USE_I2P
	// i2p uses lower case and no padding
	TEST_CHECK(base32encode_i2p(""_sv) == "");
	TEST_CHECK(base32encode_i2p("f"_sv) == "my");
	TEST_CHECK(base32encode_i2p("fo"_sv) == "mzxq");
	TEST_CHECK(base32encode_i2p("foo"_sv) == "mzxw6");
	TEST_CHECK(base32encode_i2p("foob"_sv) == "mzxw6yq");
	TEST_CHECK(base32encode_i2p("fooba"_sv) == "mzxw6ytb");
	TEST_CHECK(base32encode_i2p("foobar"_sv) == "mzxw6ytboi");

	std::string test;
	for (int i = 0; i < 256; ++i)
		test += char(i);

	TEST_CHECK(base32decode(base32encode_i2p(test)) == test);
#endif // TORRENT_USE_I2P

	TEST_CHECK(base32decode("") == "");
	TEST_CHECK(base32decode("MY======") == "f");
	TEST_CHECK(base32decode("MZXQ====") == "fo");
	TEST_CHECK(base32decode("MZXW6===") == "foo");
	TEST_CHECK(base32decode("MZXW6YQ=") == "foob");
	TEST_CHECK(base32decode("MZXW6YTB") == "fooba");
	TEST_CHECK(base32decode("MZXW6YTBOI======") == "foobar");

	TEST_CHECK(base32decode("MY") == "f");
	TEST_CHECK(base32decode("MZXW6YQ") == "foob");
	TEST_CHECK(base32decode("MZXW6YTBOI") == "foobar");
	TEST_CHECK(base32decode("mZXw6yTBO1======") == "foobar");

	// make sure invalid encoding returns the empty string
	TEST_CHECK(base32decode("mZXw6yTBO1{#&*()=") == "");

	// bytes with the high bit set (e.g. from a percent-encoded magnet link)
	// are not valid base32 and decode to the empty string
	TEST_CHECK(base32decode("MZXW6YT\x80") == "");
	TEST_CHECK(base32decode(std::string("MZXW\xffYTBO")) == "");
}

TORRENT_TEST(escape_string)
{
	// escape_string
	char const* test_string = "!@#$%^&*()-_=+/,. %?";
	TEST_EQUAL(escape_string(test_string)
		, "!%40%23%24%25%5e%26*()-_%3d%2b%2f%2c.%20%25%3f");

	// escape_path
	TEST_EQUAL(escape_path(test_string)
		, "!%40%23%24%25%5e%26*()-_%3d%2b/%2c.%20%25%3f");

	error_code ec;
	TEST_CHECK(unescape_string(escape_path(test_string), ec) == test_string);
	TEST_CHECK(!ec);
	if (ec) std::printf("%s\n", ec.message().c_str());

	// need_encoding
	char const* test_string2 = "!@$&()-_/,.%?";
	TEST_CHECK(need_encoding(test_string, int(strlen(test_string))) == true);
	TEST_CHECK(need_encoding(test_string2, int(strlen(test_string2))) == false);
	TEST_CHECK(need_encoding("\n", 1) == true);

	// maybe_url_encode
	TEST_EQUAL(maybe_url_encode("http://bla.com/\n"), "http://bla.com/%0a");
	TEST_EQUAL(maybe_url_encode("http://bla.com/foo%20bar"), "http://bla.com/foo%20bar");
	TEST_EQUAL(maybe_url_encode("http://bla.com/foo%20bar?k=v&k2=v2")
		, "http://bla.com/foo%20bar?k=v&k2=v2");
	TEST_EQUAL(maybe_url_encode("?&"), "?&");

	// unescape_string
	TEST_CHECK(unescape_string(escape_string(test_string), ec)
		== test_string);
	std::cout << unescape_string(escape_string(test_string), ec) << std::endl;
	// prematurely terminated string
	unescape_string("%", ec);
	TEST_CHECK(ec == error_code(errors::invalid_escaped_string));
	unescape_string("%0", ec);
	TEST_CHECK(ec == error_code(errors::invalid_escaped_string));

	// invalid hex character
	unescape_string("%GE", ec);
	TEST_CHECK(ec == error_code(errors::invalid_escaped_string));
	unescape_string("%eg", ec);
	TEST_CHECK(ec == error_code(errors::invalid_escaped_string));
	ec.clear();

	TEST_CHECK(unescape_string("123+abc", ec) == "123 abc");
}

TORRENT_TEST(read_until)
{
	char const* test_string1 = "abcdesdf sdgf";
	char const* tmp1 = test_string1;
	TEST_CHECK(read_until(tmp1, 'd', test_string1 + strlen(test_string1)) == "abc");

	tmp1 = test_string1;
	TEST_CHECK(read_until(tmp1, '[', test_string1 + strlen(test_string1))
		== "abcdesdf sdgf");
}

TORRENT_TEST(path)
{
	std::string path = "a\\b\\c";
	convert_path_to_posix(path);
	TEST_EQUAL(path, "a/b/c");
}

namespace {

void test_parse_interface(char const* input
	, std::vector<listen_interface_t> const expected
	, std::vector<std::string> const expected_e
	, string_view const output)
{
	std::printf("parse interface: %s\n", input);
	std::vector<std::string> err;
	auto const list = parse_listen_interfaces(input, err);
	TEST_EQUAL(list.size(), expected.size());
	TEST_CHECK(list == expected);
	TEST_CHECK(err == expected_e);
#if TORRENT_ABI_VERSION == 1 \
	|| !defined TORRENT_DISABLE_LOGGING
	TEST_EQUAL(print_listen_interfaces(list), output);
	std::cout << "RESULT: " << print_listen_interfaces(list) << '\n';
#endif
	TORRENT_UNUSED(output);
	for (auto const& e : err)
		std::cout << "ERR: \"" << e << "\"\n";
}

} // anonymous namespace

TORRENT_TEST(parse_list)
{
	std::vector<std::string> list;
	parse_comma_separated_string("  a,b, c, d ,e \t,foobar\n\r,[::1]", list);
	TEST_CHECK((list == std::vector<std::string>{"a", "b", "c", "d", "e", "foobar", "[::1]"}));
}

TORRENT_TEST(parse_interface)
{
	test_parse_interface("  a:4,b:35, c : 1000s, d: 351 ,e \t:42,foobar:1337s\n\r,[2001::1]:6881"
		, {{"a", 4, false, false}, {"b", 35, false, false}
		, {"c", 1000, true, false}
		, {"d", 351, false, false}
		, {"e", 42, false, false}
		, {"foobar", 1337, true, false}
		, {"2001::1", 6881, false, false}}
		, {}
		, "a:4,b:35,c:1000s,d:351,e:42,foobar:1337s,[2001::1]:6881");

	// IPv6 address
	test_parse_interface("[2001:ffff::1]:6882s"
		, {{"2001:ffff::1", 6882, true, false}}
		, {}
		, "[2001:ffff::1]:6882s");

	// IPv4 address
	test_parse_interface("127.0.0.1:6882"
		, {{"127.0.0.1", 6882, false, false}}
		, {}
		, "127.0.0.1:6882");

	// maximum padding
	test_parse_interface("  nic\r\n:\t 12\r s "
		, {{"nic", 12, true, false}}
		, {}
		, "nic:12s");

	// negative tests
	test_parse_interface("nic:99999999999999999999999", {}, {"nic:99999999999999999999999"}, "");
	test_parse_interface("nic:  -3", {}, {"nic:  -3"}, "");
	test_parse_interface("nic:  ", {}, {"nic:"}, "");
	test_parse_interface("nic :", {}, {"nic :"}, "");
	test_parse_interface("nic ", {}, {"nic"}, "");
	test_parse_interface("nic s", {}, {"nic s"}, "");

	// parse interface with port 0
	test_parse_interface("127.0.0.1:0", {{"127.0.0.1", 0, false, false}}
		, {}, "127.0.0.1:0");

	// SSL flag
	test_parse_interface("127.0.0.1:1234s", {{"127.0.0.1", 1234, true, false}}
		, {}, "127.0.0.1:1234s");
	// local flag
	test_parse_interface("127.0.0.1:1234l", {{"127.0.0.1", 1234, false, true}}
		, {}, "127.0.0.1:1234l");

	// both
	test_parse_interface("127.0.0.1:1234ls", {{"127.0.0.1", 1234, true, true}}
		, {}, "127.0.0.1:1234sl");

	// IPv6 error
	test_parse_interface("[aaaa::1", {}, {"[aaaa::1"}, "");
	test_parse_interface("[aaaa::1]", {}, {"[aaaa::1]"}, "");
	test_parse_interface("[aaaa::1]:", {}, {"[aaaa::1]:"}, "");
	test_parse_interface("[aaaa::1]:s", {}, {"[aaaa::1]:s"}, "");
	test_parse_interface("[aaaa::1] :6881", {}, {"[aaaa::1] :6881"}, "");
	test_parse_interface("[aaaa::1]:6881", {{"aaaa::1", 6881, false, false}}, {}, "[aaaa::1]:6881");

	// unterminated [
	test_parse_interface("[aaaa::1,foobar:0", {{"foobar", 0, false, false}}, {"[aaaa::1"}, "foobar:0");

	// multiple errors
	test_parse_interface("foo:,bar", {}, {"foo:", "bar"}, "");

	// quoted elements
	test_parse_interface("\"abc,.\",bar", {}, {"abc,.", "bar"}, "");

	// silent error
	test_parse_interface("\"", {}, {"\""}, "");

	// multiple errors and one correct
	test_parse_interface("foo,bar,0.0.0.0:6881", {{"0.0.0.0", 6881, false, false}}, {"foo", "bar"}, "0.0.0.0:6881");
}

TORRENT_TEST(split_string_quotes)
{
	TEST_CHECK(split_string_quotes("a b"_sv, ' ') == std::make_pair("a"_sv, "b"_sv));
	TEST_CHECK(split_string_quotes("\"a b\" c"_sv, ' ') == std::make_pair("\"a b\""_sv, "c"_sv));
	TEST_CHECK(split_string_quotes("\"a b\"foobar c"_sv, ' ') == std::make_pair("\"a b\"foobar"_sv, "c"_sv));
	TEST_CHECK(split_string_quotes("a\nb foobar"_sv, ' ') == std::make_pair("a\nb"_sv, "foobar"_sv));
	TEST_CHECK(split_string_quotes("a b\"foo\"bar"_sv, '"') == std::make_pair("a b"_sv, "foo\"bar"_sv));
	TEST_CHECK(split_string_quotes("a"_sv, ' ') == std::make_pair("a"_sv, ""_sv));
	TEST_CHECK(split_string_quotes("\"a b"_sv, ' ') == std::make_pair("\"a b"_sv, ""_sv));
	TEST_CHECK(split_string_quotes(""_sv, ' ') == std::make_pair(""_sv, ""_sv));
}

TORRENT_TEST(split_string)
{
	TEST_CHECK(split_string("a b"_sv, ' ') == std::make_pair("a"_sv, "b"_sv));
	TEST_CHECK(split_string("\"a b\" c"_sv, ' ') == std::make_pair("\"a"_sv, "b\" c"_sv));
	TEST_CHECK(split_string("\"a b\"foobar c"_sv, ' ') == std::make_pair("\"a"_sv, "b\"foobar c"_sv));
	TEST_CHECK(split_string("a\nb foobar"_sv, ' ') == std::make_pair("a\nb"_sv, "foobar"_sv));
	TEST_CHECK(split_string("a b\"foo\"bar"_sv, '"') == std::make_pair("a b"_sv, "foo\"bar"_sv));
	TEST_CHECK(split_string("a"_sv, ' ') == std::make_pair("a"_sv, ""_sv));
	TEST_CHECK(split_string("\"a b"_sv, ' ') == std::make_pair("\"a"_sv, "b"_sv));
	TEST_CHECK(split_string(""_sv, ' ') == std::make_pair(""_sv, ""_sv));
}

TORRENT_TEST(convert_from_native)
{
	TEST_EQUAL(std::string("foobar"), convert_from_native("foobar"));
	TEST_EQUAL(
		convert_from_native("foobar"), convert_from_native("foo") + convert_from_native("bar"));
}

TORRENT_TEST(trim)
{
	TEST_EQUAL(trim(""), "");
	TEST_EQUAL(trim("\t "), "");
	TEST_EQUAL(trim(" a"), "a");
	TEST_EQUAL(trim(" a "), "a");
	TEST_EQUAL(trim("\t \na \t\r"), "a");
	TEST_EQUAL(trim(" \t \ta"), "a");
	TEST_EQUAL(trim("a "), "a");
	TEST_EQUAL(trim("a \t"), "a");
	TEST_EQUAL(trim("a \t\n \tb"), "a \t\n \tb");
}

#if TORRENT_USE_I2P
TORRENT_TEST(i2p_hostname)
{
	TEST_CHECK(is_i2p_hostname("a.i2p"));
	TEST_CHECK(is_i2p_hostname("A.I2P"));
	TEST_CHECK(is_i2p_hostname("abc.b32.i2p"));
	TEST_CHECK(!is_i2p_hostname("a.i2q"));
	TEST_CHECK(!is_i2p_hostname("i2p"));
	TEST_CHECK(!is_i2p_hostname(""));
	TEST_CHECK(!is_i2p_hostname("fe80::1%eth0.i2p"));
	TEST_CHECK(!is_i2p_hostname("::1%25eth0.i2p"));
	TEST_CHECK(!is_i2p_hostname("::.i2p"));
}

TORRENT_TEST(i2p_url)
{
	TEST_CHECK(is_i2p_url("http://a.i2p/a"));
	TEST_CHECK(is_i2p_url("http://a.I2P/a"));
	TEST_CHECK(is_i2p_url("HTTP://A.I2p/a"));
	TEST_CHECK(!is_i2p_url("http://a.I2Q/a"));
	TEST_CHECK(!is_i2p_url("http://c.i3p"));
	TEST_CHECK(!is_i2p_url("http://i2p/foo bar"));
	TEST_CHECK(!is_i2p_url("http://[::ffff:1.2.3.4%.i2p]/a"));
	TEST_CHECK(!is_i2p_url("http://[fe80::1%eth0.i2p]/a"));
	TEST_CHECK(!is_i2p_url("http://[::1%25eth0.i2p]:8080/a"));
	TEST_CHECK(!is_i2p_url("http://[::.i2p]/a"));
	TEST_CHECK(is_i2p_url("http://user:pass@a.i2p:8080/a"));
}

TORRENT_TEST(valid_i2p_name)
{
	TEST_CHECK(is_valid_i2p_name("ME"));
	TEST_CHECK(is_valid_i2p_name("forum.i2p"));
	TEST_CHECK(is_valid_i2p_name("my-site.i2p"));
	TEST_CHECK(is_valid_i2p_name("ukeu3k5oycgaauneqgtnvselmt4yemvoilkln7jpvamvfx7dnkdq.b32.i2p"));
	TEST_CHECK(is_valid_i2p_name("AAAA~-AAAA=="));

	TEST_CHECK(!is_valid_i2p_name(""));
	TEST_CHECK(!is_valid_i2p_name("fe80::1%eth0.i2p"));
	TEST_CHECK(!is_valid_i2p_name("a.i2p\nSTREAM ACCEPT ID=foo"));
	TEST_CHECK(!is_valid_i2p_name("a.i2p FROM_PORT=1"));
	TEST_CHECK(!is_valid_i2p_name("a.i2p\r"));
	TEST_CHECK(!is_valid_i2p_name(string_view("a\0b.i2p", 7)));
	TEST_CHECK(!is_valid_i2p_name("a/b.i2p"));
}
#endif

TORRENT_TEST(string_ptr_zero_termination)
{
	char str[] = {'f', 'o', 'o', 'b', 'a', 'r'};
	aux::string_ptr p(string_view(str, sizeof(str)));

	// make sure it's zero-terminated now
	TEST_CHECK(strlen(*p) == 6);
	TEST_CHECK((*p)[6] == '\0');
	TEST_CHECK(*p == string_view("foobar"));
}

TORRENT_TEST(string_ptr_move_construct)
{
	aux::string_ptr p1("test");
	TEST_CHECK(*p1 == string_view("test"));

	aux::string_ptr p2(std::move(p1));

	TEST_CHECK(*p2 == string_view("test"));

	// moved-from state is empty
	TEST_CHECK(*p1 == nullptr);
}

TORRENT_TEST(string_ptr_move_assign)
{
	aux::string_ptr p1("test");
	TEST_CHECK(*p1 == string_view("test"));

	aux::string_ptr p2("foobar");

	p1 = std::move(p2);

	TEST_CHECK(*p1 == string_view("foobar"));

	// moved-from state is empty
	TEST_CHECK(*p2 == nullptr);
}

TORRENT_TEST(strip_string)
{
	TEST_EQUAL(strip_string("   ab"), "ab");
	TEST_EQUAL(strip_string("   ab    "), "ab");
	TEST_EQUAL(strip_string("       "), "");
	TEST_EQUAL(strip_string(""), "");
	TEST_EQUAL(strip_string("a     b"), "a     b");
	TEST_EQUAL(strip_string("   a     b   "), "a     b");
	TEST_EQUAL(strip_string(" \t \t ab\t\t\t"), "ab");
}

TORRENT_TEST(format_host_for_connect)
{
	// Test port 0 edge case - should return host unchanged
	TEST_EQUAL(format_host_for_connect("example.com", 0), "example.com");
	TEST_EQUAL(format_host_for_connect("192.168.1.1", 0), "192.168.1.1");
	TEST_EQUAL(format_host_for_connect("2001:db8::1", 0), "2001:db8::1");
	TEST_EQUAL(format_host_for_connect("[2001:db8::1]", 0), "[2001:db8::1]");
	TEST_EQUAL(format_host_for_connect("", 0), "");

	// Test regular hostname (no colons)
	TEST_EQUAL(format_host_for_connect("example.com", 80), "example.com:80");
	TEST_EQUAL(format_host_for_connect("localhost", 8080), "localhost:8080");
	TEST_EQUAL(format_host_for_connect("test-host", 443), "test-host:443");
	TEST_EQUAL(format_host_for_connect("host.domain.tld", 9999), "host.domain.tld:9999");

	// Test IPv4 addresses
	TEST_EQUAL(format_host_for_connect("127.0.0.1", 80), "127.0.0.1:80");
	TEST_EQUAL(format_host_for_connect("192.168.1.1", 8080), "192.168.1.1:8080");
	TEST_EQUAL(format_host_for_connect("10.0.0.1", 443), "10.0.0.1:443");
	TEST_EQUAL(format_host_for_connect("255.255.255.255", 65535), "255.255.255.255:65535");

	// Test IPv6 addresses (unbracketed) - should get bracketed
	TEST_EQUAL(format_host_for_connect("2001:db8::1", 80), "[2001:db8::1]:80");
	TEST_EQUAL(format_host_for_connect("::1", 8080), "[::1]:8080");
	TEST_EQUAL(format_host_for_connect("fe80::1%eth0", 443), "[fe80::1%eth0]:443");
	TEST_EQUAL(format_host_for_connect("2001:0db8:85a3:0000:0000:8a2e:0370:7334", 9999), "[2001:0db8:85a3:0000:0000:8a2e:0370:7334]:9999");

	// Test already bracketed IPv6 addresses - should just append port
	TEST_EQUAL(format_host_for_connect("[2001:db8::1]", 80), "[2001:db8::1]:80");
	TEST_EQUAL(format_host_for_connect("[::1]", 8080), "[::1]:8080");
	TEST_EQUAL(format_host_for_connect("[fe80::1%eth0]", 443), "[fe80::1%eth0]:443");
	TEST_EQUAL(format_host_for_connect("[2001:0db8:85a3:0000:0000:8a2e:0370:7334]", 9999), "[2001:0db8:85a3:0000:0000:8a2e:0370:7334]:9999");

	// Test edge cases with empty and malformed inputs
	TEST_EQUAL(format_host_for_connect("", 80), ":80");
	TEST_EQUAL(format_host_for_connect(":", 80), "[:]:80"); // Single colon treated as IPv6
	TEST_EQUAL(format_host_for_connect("::", 80), "[::]:80"); // IPv6 all zeros

	// Test port edge cases
	TEST_EQUAL(format_host_for_connect("example.com", 1), "example.com:1");
	TEST_EQUAL(format_host_for_connect("example.com", 65535), "example.com:65535");

	// Test IPv6 with interface identifier
	TEST_EQUAL(format_host_for_connect("fe80::1234:5678:90ab:cdef%eth0", 22), "[fe80::1234:5678:90ab:cdef%eth0]:22");
	TEST_EQUAL(format_host_for_connect("[fe80::1234:5678:90ab:cdef%eth0]", 22), "[fe80::1234:5678:90ab:cdef%eth0]:22");

	// Test IPv6 compressed forms
	TEST_EQUAL(format_host_for_connect("2001:db8::", 80), "[2001:db8::]:80");
	TEST_EQUAL(format_host_for_connect("::ffff:192.0.2.1", 80), "[::ffff:192.0.2.1]:80");

	// Test unusual but valid hostnames that might contain special characters
	TEST_EQUAL(format_host_for_connect("test_host", 80), "test_host:80");
	TEST_EQUAL(format_host_for_connect("123", 80), "123:80");
}

TORRENT_TEST(format_host_header)
{
	TEST_EQUAL(format_host_header("example.com", 80, 80), "example.com");
	TEST_EQUAL(format_host_header("example.com", 8080, 80), "example.com:8080");
	TEST_EQUAL(format_host_header("example.com", 70000, 80), "example.com:70000");
	TEST_EQUAL(format_host_header("example.com", 0, 80), "example.com");
	TEST_EQUAL(format_host_header("example.com", -1, 80), "example.com");

	TEST_EQUAL(format_host_header("127.0.0.1", 80, 80), "127.0.0.1");
	TEST_EQUAL(format_host_header("127.0.0.1", 8080, 80), "127.0.0.1:8080");

	TEST_EQUAL(format_host_header("2001:db8::1", 443, 443), "[2001:db8::1]");
	TEST_EQUAL(format_host_header("2001:db8::1", 8443, 443), "[2001:db8::1]:8443");
	TEST_EQUAL(format_host_header("[2001:db8::1]", 443, 443), "[2001:db8::1]");
	TEST_EQUAL(format_host_header("[2001:db8::1]", 8443, 443), "[2001:db8::1]:8443");
}
