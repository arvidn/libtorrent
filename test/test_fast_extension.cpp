/*

Copyright (c) 2007-2009, 2011-2012, 2014-2022, Arvid Norberg
Copyright (c) 2016-2018, 2020, Alden Torres
Copyright (c) 2016, Andrei Kurushin
Copyright (c) 2016, 2018, Steven Siloti
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp"
#include "setup_transfer.hpp"
#include "settings.hpp"
#include "test_utils.hpp"

#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/alloca.hpp" // for use of private TORRENT_ALLOCA
#include "libtorrent/time.hpp"
#include "libtorrent/peer_info.hpp"
#include "libtorrent/bdecode.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/entry.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/session_params.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/aux_/peer_connection.hpp"
#include "libtorrent/aux_/torrent_peer.hpp"
#include "libtorrent/aux_/session_impl.hpp"

#include <array>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <fstream>
#include <cstdarg>
#include <cstdio> // for vsnprintf
#include <limits>
#include <memory>

using namespace lt;
using namespace std::placeholders;
using namespace std::chrono_literals;

namespace {

void log(char const* fmt, ...)
{
	va_list v;
	va_start(v, fmt);

	char buf[1024];
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
	std::vsnprintf(buf, sizeof(buf), fmt, v);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
	va_end(v);

	std::printf("\x1b[1m\x1b[36m%s: %s\x1b[0m\n"
		, time_now_string().c_str(), buf);
}

void print_session_log(lt::session& ses)
{
	print_alerts(ses, "ses", true);
}

int read_message(tcp::socket& s, span<char> buffer)
{
	using namespace lt::aux;
	error_code ec;
	boost::asio::read(s, boost::asio::buffer(buffer.data(), 4)
		, boost::asio::transfer_all(), ec);
	if (ec)
	{
		TEST_ERROR(ec.message());
		return -1;
	}
	char const* ptr = buffer.data();
	int const length = read_int32(ptr);
	if (length > buffer.size())
	{
		log("message size: %d", length);
		TEST_ERROR("message size exceeds max limit");
		return -1;
	}

	boost::asio::read(s, boost::asio::buffer(buffer.data(), std::size_t(length))
		, boost::asio::transfer_all(), ec);
	if (ec)
	{
		TEST_ERROR(ec.message());
		return -1;
	}
	return length;
}

void print_message(span<char const> buffer)
{
	char const* message_name[] = {"choke", "unchoke", "interested", "not_interested"
		, "have", "bitfield", "request", "piece", "cancel", "dht_port", "", "", ""
		, "suggest_piece", "have_all", "have_none", "reject_request", "allowed_fast"};

	std::stringstream message;
	char extra[300];
	extra[0] = 0;
	if (buffer.empty())
	{
		message << "keepalive";
	}
	else
	{
		int const msg = buffer[0];
		if (msg >= 0 && msg < int(sizeof(message_name)/sizeof(message_name[0])))
			message << message_name[msg];
		else if (msg == 20)
			message << "extension msg [" << int(buffer[1]) << "]";
		else
			message << "unknown[" << msg << "]";

		if (msg == 0x6 && buffer.size() == 13)
		{
			peer_request r;
			const char* ptr = buffer.data() + 1;
			r.piece = piece_index_t(aux::read_int32(ptr));
			r.start = aux::read_int32(ptr);
			r.length = aux::read_int32(ptr);
			std::snprintf(extra, sizeof(extra), "p: %d s: %d l: %d"
				, static_cast<int>(r.piece), r.start, r.length);
		}
		else if (msg == 0x11 && buffer.size() == 5)
		{
			const char* ptr = buffer.data() + 1;
			int index = aux::read_int32(ptr);
			std::snprintf(extra, sizeof(extra), "p: %d", index);
		}
		else if (msg == 20 && buffer.size() > 4 && buffer[1] == 0 )
		{
			std::snprintf(extra, sizeof(extra), "%s"
				, print_entry(bdecode(buffer.subspan(2))).c_str());
		}
	}

	log("<== %s %s", message.str().c_str(), extra);
}

piece_index_t read_request_piece(tcp::socket& s, span<char> buffer)
{
	for (;;)
	{
		int const len = read_message(s, buffer);
		if (len == -1)
			return piece_index_t(-1);
		auto const message = buffer.first(len);
		print_message(message);
		if (len != 13 || message[0] != 0x6)
			continue;

		char const* ptr = message.data() + 1;
		return piece_index_t(aux::read_int32(ptr));
	}
}

void send_allow_fast(tcp::socket& s, int piece)
{
	log("==> allow fast: %d", piece);
	using namespace lt::aux;
	char msg[] = "\0\0\0\x05\x11\0\0\0\0";
	char* ptr = msg + 5;
	write_int32(piece, ptr);
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 9)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_suggest_piece(tcp::socket& s, int piece)
{
	log("==> suggest piece: %d", piece);
	using namespace lt::aux;
	char msg[] = "\0\0\0\x05\x0d\0\0\0\0";
	char* ptr = msg + 5;
	write_int32(piece, ptr);
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 9)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_keepalive(tcp::socket& s)
{
	log("==> keepalive");
	char msg[] = "\0\0\0\0";
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 4)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_unchoke(tcp::socket& s)
{
	log("==> unchoke");
	char msg[] = "\0\0\0\x01\x01";
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 5)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_choke(tcp::socket& s)
{
	log("==> choke");
	char msg[] = "\0\0\0\x01\0";
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 5), boost::asio::transfer_all(), ec);
	if (ec)
		TEST_ERROR(ec.message());
}

#ifndef TORRENT_DISABLE_PREDICTIVE_PIECES
void send_interested(tcp::socket& s)
{
	log("==> interested");
	char msg[] = "\0\0\0\x01\x02";
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 5), boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}
#endif

void send_have_all(tcp::socket& s)
{
	log("==> have_all");
	char msg[] = "\0\0\0\x01\x0e"; // have_all
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 5)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_have_none(tcp::socket& s)
{
	log("==> have_none");
	char msg[] = "\0\0\0\x01\x0f"; // have_none
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 5)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_dht_port(tcp::socket& s, int port)
{
	using namespace lt::aux;

	log("==> dht_port");
	char msg[] = "\0\0\0\x03\x09\0\0"; // dht_port
	char* ptr = msg + 5;
	write_uint16(port, ptr);
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 7)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_bitfield(tcp::socket& s, char const* bits)
{
	using namespace lt::aux;

	int num_pieces = int(strlen(bits));
	int packet_size = (num_pieces+7)/8 + 5;
	TORRENT_ALLOCA(msg, char, packet_size);
	std::fill(msg.begin(), msg.end(), '\0');
	char* ptr = msg.data();
	write_int32(packet_size-4, ptr);
	write_int8(5, ptr);
	log("==> bitfield [%s]", bits);
	for (int i = 0; i < num_pieces; ++i)
	{
		ptr[i / 8] |= (bits[i] == '1' ? 1 : 0) << (7 - i % 8);
	}
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg.data(), std::size_t(msg.size()))
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

// i2p peers don't advertise DHT support
void do_handshake(tcp::socket& s,
	info_hash_t const& ih,
	char* buffer,
	char const pid_fill = 'a',
	bool const i2p = false)
{
	char handshake[] = "\x13"
					   "BitTorrent protocol\0\0\0\0\0\x10\0\x04"
					   "                    " // space for info-hash
					   "                    "; // space for peer-id
	log("==> handshake");
	error_code ec;
	std::memcpy(handshake + 28, ih.v1.data(), 20);
	std::memset(handshake + 48, pid_fill, 20);
	boost::asio::write(s, boost::asio::buffer(handshake, sizeof(handshake) - 1)
		, boost::asio::transfer_all(), ec);
	if (ec)
	{
		TEST_ERROR(ec.message());
		return;
	}

	// read handshake
	boost::asio::read(s, boost::asio::buffer(buffer, 68)
		, boost::asio::transfer_all(), ec);
	if (ec)
	{
		TEST_ERROR(ec.message());
		return;
	}
	log("<== handshake");

	TEST_CHECK(buffer[0] == 19);
	TEST_CHECK(std::memcmp(buffer + 1, "BitTorrent protocol", 19) == 0);

	char* extensions = buffer + 20;
	// check for fast extension support
	TEST_CHECK(extensions[7] & 0x4);

	// check for extension protocol support
	bool const lt_extension_protocol = (extensions[5] & 0x10) != 0;
	TEST_CHECK(lt_extension_protocol == true);

	// check for DHT support
	bool const dht_support = (extensions[7] & 0x1) != 0;
#ifndef TORRENT_DISABLE_DHT
	TEST_CHECK(dht_support == !i2p);
#else
	(void)i2p;
	TEST_CHECK(dht_support == false);
#endif

	TEST_CHECK(std::memcmp(buffer + 28, ih.v1.data(), 20) == 0);
}

void send_extension_handshake(tcp::socket& s, entry const& e)
{
	std::vector<char> buf;

	// reserve space for the message header
	// uint32: packet-length
	//  uint8: 20 (extension message)
	//  uint8: 0 (handshake)
	buf.resize(4 + 1 + 1);

	bencode(std::back_inserter(buf), e);

	using namespace lt::aux;

	char* ptr = &buf[0];
	write_uint32(int(buf.size()) - 4, ptr);
	write_uint8(20, ptr);
	write_uint8(0, ptr);

	error_code ec;
	boost::asio::write(s, boost::asio::buffer(&buf[0], buf.size())
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

void send_request(tcp::socket& s, peer_request req)
{
	using namespace lt::aux;

	log("==> request %d (%d,%d)", static_cast<int>(req.piece), req.start, req.length);
	char msg[] = "\0\0\0\x0d\x06            "; // have_none
	char* ptr = msg + 5;
	write_uint32(static_cast<int>(req.piece), ptr);
	write_uint32(req.start, ptr);
	write_uint32(req.length, ptr);
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg, 17)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

entry read_extension_handshake(tcp::socket& s, span<char> recv_buffer)
{
	for (;;)
	{
		int const len = read_message(s, recv_buffer);
		if (len == -1)
		{
			TEST_ERROR("failed to read message");
			return entry();
		}
		recv_buffer = recv_buffer.first(len);
		print_message(recv_buffer);

		if (len < 4) continue;
		int msg = recv_buffer[0];
		if (msg != 20) continue;
		int extmsg = recv_buffer[1];
		if (extmsg != 0) continue;

		return bdecode(recv_buffer.subspan(2));
	}
}

#ifndef TORRENT_DISABLE_EXTENSIONS
void send_ut_metadata_msg(tcp::socket& s, int ut_metadata_msg, int type, int piece)
{
	std::vector<char> buf;

	// reserve space for the message header
	// uint32: packet-length
	//  uint8: 20 (extension message)
	//  uint8: <ut_metadata_msg> (ut_metadata)
	buf.resize(4 + 1 + 1);

	entry e;
	e["msg_type"] = type;
	e["piece"] = piece;
	bencode(std::back_inserter(buf), e);

	using namespace lt::aux;

	char* ptr = &buf[0];
	write_uint32(int(buf.size()) - 4, ptr);
	write_uint8(20, ptr);
	write_uint8(ut_metadata_msg, ptr);

	log("==> ut_metadata [ type: %d piece: %d ]", type, piece);

	error_code ec;
	boost::asio::write(s, boost::asio::buffer(&buf[0], buf.size())
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());
}

entry read_ut_metadata_msg(tcp::socket& s, span<char> recv_buffer)
{
	for (;;)
	{
		int const len = read_message(s, recv_buffer);
		if (len == -1)
		{
			TEST_ERROR("failed to read message");
			return entry();
		}
		auto const buffer = recv_buffer.first(len);
		print_message(buffer);

		if (len < 4) continue;
		int const msg = buffer[0];
		if (msg != 20) continue;
		int const extmsg = buffer[1];
		if (extmsg != 1) continue;

		return bdecode(buffer.subspan(2));
	}
}
#endif // TORRENT_DISABLE_EXTENSIONS

std::shared_ptr<torrent_info const> setup_peer(tcp::socket& s,
	io_context& ioc,
	info_hash_t& ih,
	std::shared_ptr<lt::session>& ses,
	bool incoming = true,
	bool const magnet_link = false,
	bool const dht = false,
	torrent_flags_t const flags = torrent_flags_t{},
	torrent_handle* th = nullptr,
	int const num_pieces = 13,
	int const announce_port = 0)
{
	std::ofstream out_file;
	std::ofstream* file = nullptr;
	if (flags & torrent_flags::seed_mode)
	{
		error_code ec;
		create_directory("tmp1_fast", ec);
		out_file.open(combine_path("tmp1_fast", "temporary").c_str(), std::ios_base::trunc | std::ios_base::binary);
		file = &out_file;
	}
	else
	{
		error_code ec;
		remove(combine_path("tmp1_fast","temporary").c_str(), ec);
		if (ec) log("remove(): %s", ec.message().c_str());
	}

	add_torrent_params p = ::create_torrent(file, "temporary", 16 * 1024, num_pieces);
	out_file.close();
	ih = p.ti->info_hashes();
	auto const ti = p.ti;

	settings_pack sett = settings();
	sett.set_str(settings_pack::listen_interfaces, test_listen_interface());
	sett.set_bool(settings_pack::enable_upnp, false);
	sett.set_bool(settings_pack::enable_natpmp, false);
	sett.set_bool(settings_pack::enable_lsd, false);
	sett.set_bool(settings_pack::enable_dht, dht);
	sett.set_int(settings_pack::in_enc_policy, settings_pack::pe_disabled);
	sett.set_int(settings_pack::out_enc_policy, settings_pack::pe_disabled);
	sett.set_bool(settings_pack::enable_outgoing_utp, false);
	sett.set_bool(settings_pack::enable_incoming_utp, false);
	sett.set_int(settings_pack::announce_port, announce_port);
#if TORRENT_ABI_VERSION == 1
	sett.set_bool(settings_pack::rate_limit_utp, true);
#endif
	ses = std::make_shared<lt::session>(sett);

	p.flags &= ~torrent_flags::paused;
	p.flags &= ~torrent_flags::auto_managed;
	p.flags |= flags;
	if (magnet_link)
	{
		p.info_hashes = ih;
		p.ti.reset();
	}
	p.save_path = "tmp1_fast";

	torrent_handle ret = ses->add_torrent(p);
	if (th) *th = ret;

	// wait for the torrent to be ready. a seed_mode torrent skips the
	// downloading state entirely and goes straight to seeding, so waiting
	// for "downloading" here would always time out for it.
	if (flags & torrent_flags::seed_mode)
		wait_for_seeding(*ses, "ses");
	else if (!magnet_link)
		wait_for_downloading(*ses, "ses");

	if (incoming)
	{
		error_code ec;
		s.connect(ep("127.0.0.1", ses->listen_port()), ec);
		if (ec) TEST_ERROR(ec.message());
	}
	else
	{
		tcp::acceptor l(ioc);
		l.open(tcp::v4());
		l.bind(ep("127.0.0.1", 0));
		l.listen();
		tcp::endpoint addr = l.local_endpoint();

		ret.connect_peer(addr);
		print_session_log(*ses);
		l.accept(s);
	}

	print_session_log(*ses);

	return ti;
}

// polls get_peer_info() until pred() holds for the (single) connected peer,
// or times out. Leaves the last-fetched peer_info in pi either way.
template <typename Fun>
bool wait_for_peer_info(torrent_handle& th, std::vector<peer_info>& pi, Fun pred)
{
	for (int i = 0; i < 50; ++i)
	{
		th.get_peer_info(pi);
		if (pi.size() == 1 && pred(pi[0]))
			return true;
		std::this_thread::sleep_for(100ms);
	}
	return false;
}

#ifndef TORRENT_DISABLE_PREDICTIVE_PIECES
template <typename Fun>
void post_torrent(lt::session& ses, torrent_handle const& th, Fun fun)
{
	auto const tor = th.native_handle();
	post(ses.native_handle()->get_context(), [tor, fun] { fun(*tor); });
}
#endif

bool wait_for_counter(lt::session& ses, char const* name, std::int64_t const value)
{
	for (int i = 0; i < 50; ++i)
	{
		auto const counters = get_counters(ses);
		auto const counter = counters.find(name);
		if (counter != counters.end() && counter->second >= value) return true;
		std::this_thread::sleep_for(lt::milliseconds(100));
	}
	return false;
}


} // anonymous namespace

// the incoming fast extension messages are supposed to be counted by their
// own session stats counters. They used to be added to counters further down
// the list, for outgoing messages
TORRENT_TEST(fast_extension_counters)
{
	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	auto const before = get_counters(*ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	send_have_all(s);
	send_allow_fast(s, 0);
	send_allow_fast(s, 1);
	send_suggest_piece(s, 0);

	// once we get the reject message, we know the messages before it have
	// been handled too
	peer_request req;
	req.piece = 0_piece;
	req.start = 0;
	req.length = 0x4000;
	send_request(s, req);
	for (;;)
	{
		int const len = read_message(s, recv_buffer);
		if (len == -1)
			break;
		if (len == 13 && recv_buffer[0] == 0x10)
			break;
	}

	auto const after = get_counters(*ses);
	auto const diff = [&](char const* name) { return after.at(name) - before.at(name); };

	TEST_EQUAL(diff("ses.num_incoming_have_all"), 1);
	TEST_EQUAL(diff("ses.num_incoming_allowed_fast"), 2);
	TEST_EQUAL(diff("ses.num_incoming_suggest"), 1);
	TEST_EQUAL(diff("ses.num_incoming_request"), 1);

	// we only sent the handshake and a reject
	TEST_EQUAL(diff("ses.num_outgoing_reject"), 1);
	TEST_EQUAL(diff("ses.num_outgoing_piece"), 0);
	TEST_EQUAL(diff("ses.num_outgoing_not_interested"), 0);
	TEST_EQUAL(diff("ses.num_outgoing_have"), 0);
	s.close();
}

// makes sure that pieces that are allowed and then
// rejected aren't requested again
TORRENT_TEST(reject_fast)
{
	std::cout << "\n === test reject ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	std::vector<int> allowed_fast;
	allowed_fast.push_back(0);
	allowed_fast.push_back(1);
	allowed_fast.push_back(2);
	allowed_fast.push_back(3);

	std::for_each(allowed_fast.begin(), allowed_fast.end()
		, std::bind(&send_allow_fast, std::ref(s), _1));
	print_session_log(*ses);

	while (!allowed_fast.empty())
	{
		print_session_log(*ses);
		int const len = read_message(s, recv_buffer);
		if (len == -1) break;
		auto buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);
		int msg = buffer[0];
		if (msg != 0x6) continue;

		using namespace lt::aux;
		char const* ptr = buffer.data() + 1;
		int const piece = read_int32(ptr);

		std::vector<int>::iterator i = std::find(allowed_fast.begin()
			, allowed_fast.end(), piece);
		TEST_CHECK(i != allowed_fast.end());
		if (i != allowed_fast.end())
			allowed_fast.erase(i);
		// send reject request
		recv_buffer[0] = 0x10;
		error_code ec;
		log("==> reject");
		boost::asio::write(s, boost::asio::buffer("\0\0\0\x0d", 4)
			, boost::asio::transfer_all(), ec);
		if (ec)
		{
			TEST_ERROR(ec.message());
			break;
		}
		boost::asio::write(s, boost::asio::buffer(recv_buffer, 13)
			, boost::asio::transfer_all(), ec);
		if (ec)
		{
			TEST_ERROR(ec.message());
			break;
		}
	}
	print_session_log(*ses);
	s.close();
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}

TORRENT_TEST(allowed_fast_survives_metadata)
{
	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	auto const ti = setup_peer(s, ios, ih, ses, true, true, false, torrent_flags_t{}, &th);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);

	piece_index_t const allowed_piece = ti->last_piece();
	std::string bitfield(std::size_t(ti->num_pieces()), '0');
	bitfield[std::size_t(static_cast<int>(allowed_piece))] = '1';
	send_bitfield(s, bitfield.c_str());
	send_allow_fast(s, static_cast<int>(allowed_piece));
	send_choke(s);

	if (!wait_for_counter(*ses, "ses.num_incoming_choke", 1))
	{
		TEST_ERROR("expected choke message");
		s.close();
		return;
	}

	th.set_metadata(ti->info_section());
	wait_for_downloading(*ses, "ses");
	th.piece_priority(allowed_piece, dont_download);
	th.piece_priority(allowed_piece, default_priority);

	if (!wait_for_counter(*ses, "ses.num_outgoing_request", 1))
	{
		TEST_ERROR("expected an allowed-fast request");
		s.close();
		return;
	}

	TEST_EQUAL(read_request_piece(s, recv_buffer), allowed_piece);
	s.close();
}

#if !defined TORRENT_DISABLE_EXTENSIONS && !defined TORRENT_DISABLE_LOGGING
// the allowed-fast set a peer sends us is not allowed to grow without bound.
// Before we have the metadata any piece index is accepted
TORRENT_TEST(allowed_fast_limit)
{
	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, true);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	send_have_all(s);

	entry extensions;
	extensions["m"]["ut_metadata"] = 1;
	send_extension_handshake(s, extensions);
	extensions = read_extension_handshake(s, recv_buffer);
	int const ut_metadata = int(extensions["m"]["ut_metadata"].integer());

	// the first 30 pieces are kept, the rest are ignored
	int const num_ignored = 10;
	for (int i = 0; i < 30 + num_ignored; ++i)
		send_allow_fast(s, i);

	// once we have a response to this, we know all the allowed-fast messages
	// have been handled. Since the torrent doesn't have any metadata, the
	// response is a reject (2). We'll also receive requests (0) for the
	// metadata.
	send_ut_metadata_msg(s, ut_metadata, 0, 0);
	while (read_ut_metadata_msg(s, recv_buffer)["msg_type"].integer() != 2)
		;

	int ignored = 0;
	std::vector<alert*> alerts;
	ses->pop_alerts(&alerts);
	for (alert const* a : alerts)
	{
		auto const* pl = alert_cast<peer_log_alert>(a);
		if (pl && pl->event_type == peer_log_alert::invalid_allowed_fast)
			++ignored;
	}
	TEST_EQUAL(ignored, num_ignored);
	s.close();
}
#endif

TORRENT_TEST(suggested_piece_survives_metadata)
{
	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	auto const ti =
		setup_peer(s, ios, ih, ses, true, true, false, torrent_flags::sequential_download, &th);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);

	piece_index_t const suggested_piece = ti->last_piece();
	std::string bitfield(std::size_t(ti->num_pieces()), '0');
	bitfield[0] = '1';
	bitfield[std::size_t(static_cast<int>(suggested_piece))] = '1';
	send_bitfield(s, bitfield.c_str());
	send_suggest_piece(s, static_cast<int>(suggested_piece));
	send_choke(s);

	if (!wait_for_counter(*ses, "ses.num_incoming_choke", 1))
	{
		TEST_ERROR("expected choke message");
		s.close();
		return;
	}

	th.set_metadata(ti->info_section());
	wait_for_downloading(*ses, "ses");
	send_unchoke(s);

	if (!wait_for_counter(*ses, "ses.num_outgoing_request", 1))
	{
		TEST_ERROR("expected a suggested-piece request");
		s.close();
		return;
	}

	TEST_EQUAL(read_request_piece(s, recv_buffer), suggested_piece);
	s.close();
}

#ifndef TORRENT_DISABLE_PREDICTIVE_PIECES
TORRENT_TEST(reject_predictive_piece_requests)
{
	std::cout << "\n === test reject predictive piece requests ===\n" << std::endl;

	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, false, false, torrent_flags_t{}, &th);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);

	post_torrent(*ses, th, [](aux::torrent& tor) { tor.predicted_have_piece(0_piece, 0ms); });
	get_counters(*ses);

	send_interested(s);
	if (!wait_for_counter(*ses, "ses.num_outgoing_unchoke", 1))
	{
		TEST_ERROR("expected unchoke message");
		s.close();
		return;
	}

	peer_request req;
	req.piece = 0_piece;
	req.start = 0;
	req.length = 0x4000;
	send_request(s, req);
	send_request(s, req);

	if (!wait_for_counter(*ses, "peer.piece_requests", 2))
	{
		TEST_ERROR("expected two piece requests");
		s.close();
		return;
	}

	post_torrent(*ses, th, [](aux::torrent& tor) { tor.piece_failed(0_piece); });
	if (!wait_for_counter(*ses, "peer.piece_rejects", 2))
	{
		TEST_ERROR("expected two rejected requests");
		s.close();
		return;
	}

	auto const counters = get_counters(*ses);
	TEST_EQUAL(counters.at("peer.num_peers_up_requests"), 0);
	s.close();
}

TORRENT_TEST(disconnect_with_pending_requests)
{
	std::cout << "\n === test disconnect with pending requests ===\n" << std::endl;

	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, false, false, torrent_flags_t{}, &th);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);

	post_torrent(*ses, th, [](aux::torrent& tor) { tor.predicted_have_piece(0_piece, 0ms); });
	get_counters(*ses);

	send_interested(s);
	if (!wait_for_counter(*ses, "ses.num_outgoing_unchoke", 1))
	{
		TEST_ERROR("expected unchoke message");
		s.close();
		return;
	}

	peer_request req;
	req.piece = 0_piece;
	req.start = 0;
	req.length = 0x4000;
	send_request(s, req);
	send_request(s, req);

	if (!wait_for_counter(*ses, "peer.piece_requests", 2))
	{
		TEST_ERROR("expected two piece requests");
		s.close();
		return;
	}

	TEST_EQUAL(get_counters(*ses).at("peer.num_peers_up_requests"), 1);

	s.close();
	if (!wait_for_counter(*ses, "peer.disconnected_peers", 1))
	{
		TEST_ERROR("expected peer to disconnect");
		return;
	}

	TEST_EQUAL(get_counters(*ses).at("peer.num_peers_up_requests"), 0);
}
#endif

TORRENT_TEST(invalid_suggest)
{
	std::cout << "\n === test suggest ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	// this is an invalid suggest message. We would not expect to receive a
	// request for that piece index.
	send_suggest_piece(s, -234);
	send_unchoke(s);
	print_session_log(*ses);

	// read_message() below blocks until the response arrives, so there's no
	// need to sleep here first.
	int len = read_message(s, recv_buffer);
	auto buffer = span<char const>(recv_buffer).first(len);
	int idx = -1;
	while (len > 0)
	{
		if (buffer[0] == 6)
		{
			char const* ptr = buffer.data() + 1;
			idx = aux::read_int32(ptr);
			break;
		}
		len = read_message(s, recv_buffer);
		buffer = span<char const>(recv_buffer).first(len);
	}
	TEST_CHECK(idx != -234);
	TEST_CHECK(idx != -1);
	s.close();
}

TORRENT_TEST(reject_suggest)
{
	std::cout << "\n === test suggest ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	std::vector<int> suggested;
	suggested.push_back(0);
	suggested.push_back(1);
	suggested.push_back(2);
	suggested.push_back(3);

	std::for_each(suggested.begin(), suggested.end()
		, std::bind(&send_suggest_piece, std::ref(s), _1));
	print_session_log(*ses);

	send_unchoke(s);
	print_session_log(*ses);

	send_keepalive(s);
	print_session_log(*ses);

	int fail_counter = 100;
	while (!suggested.empty() && fail_counter > 0)
	{
		print_session_log(*ses);
		int const len = read_message(s, recv_buffer);
		if (len == -1) break;
		auto buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);
		int const msg = buffer[0];
		fail_counter--;
		if (msg != 0x6) continue;

		using namespace lt::aux;
		char const* ptr = buffer.data() + 1;
		int const piece = read_int32(ptr);

		std::vector<int>::iterator i = std::find(suggested.begin()
			, suggested.end(), piece);
		TEST_CHECK(i != suggested.end());
		if (i != suggested.end())
			suggested.erase(i);
		// send reject request
		recv_buffer[0] = 0x10;
		error_code ec;
		log("==> reject");
		boost::asio::write(s, boost::asio::buffer("\0\0\0\x0d", 4)
			, boost::asio::transfer_all(), ec);
		if (ec)
		{
			TEST_ERROR(ec.message());
			break;
		}
		boost::asio::write(s, boost::asio::buffer(recv_buffer, 13)
			, boost::asio::transfer_all(), ec);
		if (ec)
		{
			TEST_ERROR(ec.message());
			break;
		}
	}
	print_session_log(*ses);
	TEST_CHECK(fail_counter > 0);

	s.close();
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}

TORRENT_TEST(suggest_order)
{
	std::cout << "\n === test suggest ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	std::vector<int> suggested;
	suggested.push_back(0);
	suggested.push_back(1);
	suggested.push_back(2);
	suggested.push_back(3);

	std::for_each(suggested.begin(), suggested.end()
		, std::bind(&send_suggest_piece, std::ref(s), _1));
	print_session_log(*ses);

	send_unchoke(s);
	print_session_log(*ses);

	int fail_counter = 100;
	while (!suggested.empty() && fail_counter > 0)
	{
		print_session_log(*ses);
		int const len = read_message(s, recv_buffer);
		if (len == -1) break;
		auto const buffer = span<char const>(recv_buffer).first(len);
		print_message({recv_buffer, len});
		int const msg = recv_buffer[0];
		fail_counter--;

		// we're just interested in requests
		if (msg != 0x6) continue;

		using namespace lt::aux;
		char const* ptr = buffer.data() + 1;
		int const piece = read_int32(ptr);

		// make sure we receive the requests inverse order of sending the suggest
		// messages. The last suggest should be the highest priority
		int const expected_piece = suggested.back();
		suggested.pop_back();
		TEST_EQUAL(piece, expected_piece);
	}
	print_session_log(*ses);
	TEST_CHECK(fail_counter > 0);

	s.close();
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}

TORRENT_TEST(multiple_bitfields)
{
	std::cout << "\n === test multiple bitfields ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	std::shared_ptr<torrent_info const> ti = setup_peer(s, ios, ih, ses);
	print_session_log(*ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);

	std::string bitfield;
	bitfield.resize(std::size_t(ti->num_pieces()), '0');
	send_bitfield(s, bitfield.c_str());
	print_session_log(*ses);
	bitfield[0] = '1';
	send_bitfield(s, bitfield.c_str());
	print_session_log(*ses);
	bitfield[1] = '1';
	send_bitfield(s, bitfield.c_str());
	print_session_log(*ses);
	bitfield[2] = '1';
	send_bitfield(s, bitfield.c_str());
	print_session_log(*ses);

	s.close();
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}

TORRENT_TEST(multiple_have_all)
{
	std::cout << "\n === test multiple have_all ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);

	print_session_log(*ses);

	send_have_all(s);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);
	send_have_none(s);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	s.close();
	print_session_log(*ses);
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}

// makes sure that pieces that are lost are not requested
TORRENT_TEST(dont_have)
{
	using namespace lt::aux;

	std::cout << "\n === test dont_have ===\n" << std::endl;

	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, false, false, torrent_flags_t{}, &th);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	std::this_thread::sleep_for(lt::milliseconds(300));
	print_session_log(*ses);

	std::vector<peer_info> pi;
	th.get_peer_info(pi);

	TEST_EQUAL(pi.size(), 1);
	if (pi.size() != 1) return;

	// at this point, the peer should be considered a seed
	TEST_CHECK(pi[0].flags & peer_info::seed);

	int lt_dont_have = 0;
	error_code ec;
	while (lt_dont_have == 0)
	{
		print_session_log(*ses);

		int const len = read_message(s, recv_buffer);
		if (len == -1) break;
		auto const buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);
		if (len == 0) continue;
		int const msg = buffer[0];
		if (msg != 20) continue;
		int const ext_msg = buffer[1];
		if (ext_msg != 0) continue;

		int pos = 0;
		ec.clear();
		bdecode_node e = bdecode(buffer.subspan(2), ec, &pos);
		if (ec)
		{
			log("failed to parse extension handshake: %s at pos %d"
				, ec.message().c_str(), pos);
		}
		TEST_CHECK(!ec);

		log("extension handshake: %s", print_entry(e).c_str());
		bdecode_node m = e.dict_find_dict("m");
		TEST_CHECK(m);
		if (!m) return;
		bdecode_node dont_have = m.dict_find_int("lt_donthave");
		TEST_CHECK(dont_have);
		if (!dont_have) return;

		lt_dont_have = int(dont_have.int_value());
	}
	print_session_log(*ses);

	char* ptr = recv_buffer;
	write_uint32(6, ptr);
	write_uint8(20, ptr);
	write_uint8(lt_dont_have, ptr);
	write_uint32(3, ptr);

	boost::asio::write(s, boost::asio::buffer(recv_buffer, 10)
		, boost::asio::transfer_all(), ec);
	if (ec) TEST_ERROR(ec.message());

	print_session_log(*ses);

	wait_for_peer_info(th, pi, [](peer_info const& p) { return !(p.flags & peer_info::seed); });

	print_session_log(*ses);

	TEST_EQUAL(pi.size(), 1);
	if (pi.size() != 1) return;

	TEST_CHECK(!(pi[0].flags & peer_info::seed));
	TEST_EQUAL(pi[0].pieces.count(), pi[0].pieces.size() - 1);
	TEST_EQUAL(pi[0].pieces[3_piece], false);
	TEST_EQUAL(pi[0].pieces[2_piece], true);
	TEST_EQUAL(pi[0].pieces[1_piece], true);
	TEST_EQUAL(pi[0].pieces[0_piece], true);

	print_session_log(*ses);
}

TORRENT_TEST(extension_handshake)
{
	using namespace lt::aux;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	entry extensions;
	send_extension_handshake(s, extensions);

	extensions = read_extension_handshake(s, recv_buffer);

	std::cout << extensions << '\n';

	// these extensions are built-in
	TEST_CHECK(extensions["m"]["lt_donthave"].integer() != 0);
#ifndef TORRENT_DISABLE_SHARE_MODE
	TEST_CHECK(extensions["m"]["share_mode"].integer() != 0);
#endif
	TEST_CHECK(extensions["m"]["upload_only"].integer() != 0);
	TEST_CHECK(extensions["m"]["ut_holepunch"].integer() != 0);

	// these require extensions to be enabled
#ifndef TORRENT_DISABLE_EXTENSIONS
	TEST_CHECK(extensions["m"]["ut_metadata"].integer() != 0);
	TEST_CHECK(extensions["m"]["ut_pex"].integer() != 0);
#endif
}

#ifndef TORRENT_DISABLE_EXTENSIONS
// TEST metadata extension messages and edge cases

// this tests sending a request for a metadata piece that's too high. This is
// pos
TORRENT_TEST(invalid_metadata_request)
{
	using namespace lt::aux;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_all(s);
	print_session_log(*ses);

	entry extensions;
	extensions["m"]["ut_metadata"] = 1;
	send_extension_handshake(s, extensions);

	extensions = read_extension_handshake(s, recv_buffer);

	int ut_metadata = int(extensions["m"]["ut_metadata"].integer());

	log("ut_metadata: %d", ut_metadata);

	// 0 = request
	// 1 = piece
	// 2 = dont-have
	// first send an invalid request
	send_ut_metadata_msg(s, ut_metadata, 0, 1);

	// then send a valid one. If we get a response to the second one,
	// we assume we were not disconnected because of the invalid one
	send_ut_metadata_msg(s, ut_metadata, 0, 0);

	entry ut_metadata_msg = read_ut_metadata_msg(s, recv_buffer);

	// the first response should be "dont-have"
	TEST_EQUAL(ut_metadata_msg["msg_type"].integer(), 2);
	TEST_EQUAL(ut_metadata_msg["piece"].integer(), 1);

	ut_metadata_msg = read_ut_metadata_msg(s, recv_buffer);

	// the second response should be the payload
	TEST_EQUAL(ut_metadata_msg["msg_type"].integer(), 1);
	TEST_EQUAL(ut_metadata_msg["piece"].integer(), 0);

	print_session_log(*ses);
}

// extension message IDs are a single byte on the wire. A peer announcing an
// ID that doesn't fit used to have it truncated (300 turns into 44), and
// trigger an assert when writing it
TORRENT_TEST(out_of_range_extension_id)
{
	using namespace lt::aux;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_none(s);
	print_session_log(*ses);

	entry extensions;
	extensions["m"]["ut_metadata"] = 300;
	send_extension_handshake(s, extensions);

	extensions = read_extension_handshake(s, recv_buffer);

	int const ut_metadata = int(extensions["m"]["ut_metadata"].integer());

	// request the first metadata piece. Since the ut_metadata ID we announced
	// is invalid, we don't support the extension as far as the other end is
	// concerned. It's expected to disconnect us, without sending a response
	// to some other ID
	send_ut_metadata_msg(s, ut_metadata, 0, 0);

	for (;;)
	{
		error_code ec;
		boost::asio::read(s, boost::asio::buffer(recv_buffer, 4), boost::asio::transfer_all(), ec);
		if (ec)
			break;
		char const* ptr = recv_buffer;
		int const len = read_int32(ptr);
		TEST_CHECK(len <= int(sizeof(recv_buffer)));
		if (len > int(sizeof(recv_buffer)))
			break;
		boost::asio::read(
			s, boost::asio::buffer(recv_buffer, std::size_t(len)), boost::asio::transfer_all(), ec);
		if (ec)
			break;
		auto const buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);

		// the only extension message we expect is the handshake
		if (len >= 2 && buffer[0] == 20)
			TEST_EQUAL(int(buffer[1]), 0);
	}

	print_session_log(*ses);
}

namespace {

// announces the specified listen port in the extension handshake and returns
// the port of the peer, in the peer list, once the handshake has been handled
int announce_listen_port(std::int64_t const listen_port, bool const no_privileged_ports)
{
	info_hash_t ih;
	torrent_handle th;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, false, false, torrent_flags_t{}, &th);

	settings_pack pack;
	pack.set_bool(settings_pack::no_connect_privileged_ports, no_privileged_ports);
	ses->apply_settings(pack);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	send_have_all(s);

	entry extensions;
	extensions["m"]["ut_metadata"] = 1;
	extensions["p"] = listen_port;
	send_extension_handshake(s, extensions);
	extensions = read_extension_handshake(s, recv_buffer);

	// once we have a response to this, we know the extension handshake has
	// been handled
	send_ut_metadata_msg(s, int(extensions["m"]["ut_metadata"].integer()), 0, 0);
	read_ut_metadata_msg(s, recv_buffer);

	auto const tor = th.native_handle();
	std::promise<int> ret;
	post(ses->native_handle()->get_context(), [tor, &ret] {
		ret.set_value(
			tor->begin() == tor->end() ? -1 : int((*tor->begin())->peer_info_struct()->port));
	});
	int const port = ret.get_future().get();
	TEST_CHECK(port == listen_port || port == s.local_endpoint().port());
	return port;
}

} // anonymous namespace

// the listen port a peer announces in its extension handshake replaces the
// port we have for it. A port that doesn't fit in 16 bits used to be
// truncated (65558 turns into 22), and privileged ports were not rejected
TORRENT_TEST(extension_handshake_listen_port)
{
	TEST_EQUAL(announce_listen_port(6881, true), 6881);
	TEST_EQUAL(announce_listen_port(22, false), 22);

	// these are ignored, we keep the port the peer connected from
	TEST_CHECK(announce_listen_port(65558, false) != 22);
	TEST_CHECK(announce_listen_port(0x100000016, false) != 22);
	TEST_CHECK(announce_listen_port(22, true) != 22);
}

TORRENT_TEST(extension_handshake_announce_port)
{
	auto const outgoing_port = [](int const announce_port) {
		info_hash_t ih;
		std::shared_ptr<lt::session> ses;
		io_context ios;
		tcp::socket s(ios);
		setup_peer(
			s, ios, ih, ses, false, false, false, torrent_flags_t{}, nullptr, 13, announce_port);

		char recv_buffer[1000];
		do_handshake(s, ih, recv_buffer);
		entry const extensions = read_extension_handshake(s, recv_buffer);
		int const p = int(extensions["p"].integer());
		int const listen_port = ses->listen_port();
		s.close();
		wait_for_disconnect(*ses, "ses");
		return std::pair<int, int>{p, listen_port};
	};

	{
		auto const [p, listen_port] = outgoing_port(0);
		TEST_EQUAL(p, listen_port);
	}
	{
		auto const [p, listen_port] = outgoing_port(9641);
		TEST_CHECK(listen_port != 9641);
		TEST_EQUAL(p, 9641);
	}
}
#endif // TORRENT_DISABLE_EXTENSIONS


TORRENT_TEST(invalid_request)
{
	std::cout << "\n === test request ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_none(s);

	peer_request req;
	req.piece = 124134235_piece;
	req.start = 0;
	req.length = 0x4000;
	send_request(s, req);
}

// a request with a length of INT_MAX used to overflow when added to the
// start offset. it must be rejected like any other invalid request
TORRENT_TEST(invalid_request_length_overflow)
{
	std::cout << "\n === test request length overflow ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, false, false, torrent_flags::seed_mode);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);
	send_have_none(s);

	peer_request req;
	req.piece = 0_piece;
	req.start = 1;
	req.length = std::numeric_limits<int>::max();
	send_request(s, req);

	bool rejected = false;
	while (!rejected)
	{
		int const len = read_message(s, recv_buffer);
		if (len == -1)
			break;
		auto const buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);
		if (len != 13 || buffer[0] != 0x10)
			continue;

		char const* ptr = buffer.data() + 1;
		TEST_EQUAL(aux::read_int32(ptr), 0);
		TEST_EQUAL(aux::read_int32(ptr), 1);
		TEST_EQUAL(aux::read_int32(ptr), std::numeric_limits<int>::max());
		rejected = true;
	}
	TEST_CHECK(rejected);
}

// an unsolicited PIECE message before we have the metadata must disconnect
// the peer
TORRENT_TEST(piece_before_metadata)
{
	using namespace lt::aux;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, true);

	std::array<char, 1000> recv_buffer;
	do_handshake(s, ih, recv_buffer.data());
	print_session_log(*ses);

	int const block_size = 0x4000;
	std::vector<char> msg(std::size_t(4 + 9 + block_size), 0);
	char* ptr = msg.data();
	write_uint32(9 + block_size, ptr);
	write_uint8(7, ptr); // piece
	write_uint32(0, ptr);
	write_uint32(0, ptr);
	log("==> piece 0 (0,%d)", block_size);
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(msg), boost::asio::transfer_all(), ec);
	if (ec)
		TEST_ERROR(ec.message());

	// drain until the session closes the connection
	for (;;)
	{
		boost::asio::read(
			s, boost::asio::buffer(recv_buffer), boost::asio::transfer_at_least(1), ec);
		if (ec)
			break;
	}
	print_session_log(*ses);
	TEST_EQUAL(ec, boost::asio::error::eof);
}

// in end-game, a block is requested from more than one peer. Once one copy
// arrives, the other requests must be cancelled
TORRENT_TEST(end_game_cancel)
{
	using namespace lt::aux;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s1(ios);
	// a single block, so the second peer can only be asked for it in end-game
	setup_peer(s1, ios, ih, ses, true, false, false, torrent_flags_t{}, nullptr, 1);

	tcp::socket s2(ios);
	error_code ec;
	s2.connect(ep("127.0.0.1", ses->listen_port()), ec);
	if (ec)
		TEST_ERROR(ec.message());

	std::array<char, 1000> recv_buffer;
	do_handshake(s1, ih, recv_buffer.data());
	do_handshake(s2, ih, recv_buffer.data(), 'b');
	print_session_log(*ses);

	send_have_all(s1);
	send_unchoke(s1);
	TEST_EQUAL(read_request_piece(s1, recv_buffer), 0_piece);

	send_have_all(s2);
	send_unchoke(s2);
	TEST_EQUAL(read_request_piece(s2, recv_buffer), 0_piece);

	int const block_size = 0x4000;
	std::vector<char> msg(std::size_t(4 + 9 + block_size), 0);
	char* ptr = msg.data();
	write_uint32(9 + block_size, ptr);
	write_uint8(7, ptr); // piece
	write_uint32(0, ptr);
	write_uint32(0, ptr);
	log("==> piece 0 (0,%d)", block_size);
	boost::asio::write(s1, boost::asio::buffer(msg), boost::asio::transfer_all(), ec);
	if (ec)
		TEST_ERROR(ec.message());

	TEST_CHECK(wait_for_counter(*ses, "ses.num_outgoing_cancel", 1));
	print_session_log(*ses);
}

namespace {

void have_all_test(bool const incoming)
{
	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, incoming, false, false, torrent_flags::seed_mode);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	print_session_log(*ses);

	// expect to receive a have-all (not a bitfield)
	// since we advertised support for FAST extensions
	for (;;)
	{
		int const len = read_message(s, recv_buffer);
		if (len == -1)
		{
			TEST_ERROR("failed to receive have-all despite advertising support for FAST");
			break;
		}
		auto const buffer = span<char const>(recv_buffer).first(len);
		print_message(buffer);
		int const msg = buffer[0];
		if (msg == 0xe) // have-all
		{
			// success!
			break;
		}
		if (msg == 5) // bitfield
		{
			TEST_ERROR("received bitfield from seed despite advertising support for FAST");
			break;
		}
	}
}

} // anonymous namespace

TORRENT_TEST(outgoing_have_all)
{
	std::cout << "\n === test outgoing have-all ===\n" << std::endl;
	have_all_test(false);
}

TORRENT_TEST(incoming_have_all)
{
	std::cout << "\n === test incoming have-all ===\n" << std::endl;
	have_all_test(true);
}

TORRENT_TEST(dht_port_no_support)
{
	std::cout << "\n === test DHT port (without advertising support) ===\n" << std::endl;

	info_hash_t ih;
	std::shared_ptr<lt::session> ses;
	io_context ios;
	tcp::socket s(ios);
	setup_peer(s, ios, ih, ses, true, true, true);

	char recv_buffer[1000];
	do_handshake(s, ih, recv_buffer);
	send_dht_port(s, 6881);
	print_session_log(*ses);

	s.close();
	wait_for_disconnect(*ses, "ses");
	print_session_log(*ses);
}
// TODO: test sending invalid requests (out of bound piece index, offsets and
// sizes)

#if TORRENT_USE_I2P && !defined TORRENT_DISABLE_EXTENSIONS
namespace {

// reads one line of a SAM command, without the newline
std::string read_sam_line(tcp::socket& s)
{
	std::string ret;
	for (;;)
	{
		char c;
		error_code ec;
		boost::asio::read(s, boost::asio::buffer(&c, 1), ec);
		if (ec || c == '\n')
			return ret;
		ret += c;
	}
}

void write_sam_line(tcp::socket& s, std::string const& line)
{
	error_code ec;
	boost::asio::write(s, boost::asio::buffer(line), ec);
	if (ec)
		TEST_ERROR(ec.message());
}

// returns the i2p destination number i, in base64. 384 bytes of keys and an
// empty certificate
std::string i2p_dest(int const i)
{
	std::string ret(516, 'A');
	ret[0] = char('A' + i % 26);
	ret[1] = char('A' + (i / 26) % 26);
	return ret;
}

// the destination hash number i, as it's sent in i2p_pex messages
sha256_hash pex_peer(int const i)
{
	sha256_hash ret{};
	char* ptr = ret.data();
	aux::write_uint32(i, ptr);
	return ret;
}

// plays the role of the SAM bridge and of an i2p peer connected to the session
// through it, to send i2p_pex messages
struct i2p_pex_peer
{
	explicit i2p_pex_peer(int const max_pex_peers)
	{
		settings_pack sett = settings();
		sett.set_str(settings_pack::listen_interfaces, test_listen_interface());
		sett.set_bool(settings_pack::enable_upnp, false);
		sett.set_bool(settings_pack::enable_natpmp, false);
		sett.set_bool(settings_pack::enable_lsd, false);
		sett.set_bool(settings_pack::enable_dht, false);
		sett.set_int(settings_pack::in_enc_policy, settings_pack::pe_disabled);
		sett.set_int(settings_pack::out_enc_policy, settings_pack::pe_disabled);
		sett.set_str(settings_pack::i2p_hostname, "127.0.0.1");
		sett.set_int(settings_pack::i2p_port, sam.local_endpoint().port());
		sett.set_int(settings_pack::max_pex_peers, max_pex_peers);
		ses = std::make_unique<lt::session>(sett);

		error_code ec;
		remove(combine_path("tmp1_fast", "temporary").c_str(), ec);
		add_torrent_params p = ::create_torrent(nullptr);
		info_hash_t const ih = p.ti->info_hashes();
		p.flags &= ~torrent_flags::paused;
		p.flags &= ~torrent_flags::auto_managed;
		p.flags |= torrent_flags::i2p_torrent;
		p.save_path = "tmp1_fast";
		th = ses->add_torrent(p);

		// the first connection is the SAM session
		sam.accept(ctrl);
		TEST_CHECK(read_sam_line(ctrl).substr(0, 5) == "HELLO");
		write_sam_line(ctrl, "HELLO REPLY RESULT=OK VERSION=3.1\n");
		TEST_CHECK(read_sam_line(ctrl).substr(0, 14) == "SESSION CREATE");
		write_sam_line(ctrl, "SESSION STATUS RESULT=OK DESTINATION=" + i2p_dest(0) + "\n");
		TEST_CHECK(read_sam_line(ctrl).substr(0, 13) == "NAMING LOOKUP");
		write_sam_line(ctrl, "NAMING REPLY RESULT=OK NAME=ME VALUE=" + i2p_dest(0) + "\n");

		// the second connection is waiting for an incoming peer. The SAM
		// bridge sends the destination of the peer, from there on it's the
		// peer connection
		sam.accept(s);
		TEST_CHECK(read_sam_line(s).substr(0, 5) == "HELLO");
		write_sam_line(s, "HELLO REPLY RESULT=OK VERSION=3.1\n");
		TEST_CHECK(read_sam_line(s).substr(0, 13) == "STREAM ACCEPT");
		write_sam_line(s, "STREAM STATUS RESULT=OK\n");
		write_sam_line(s, i2p_dest(1) + "\n");

		do_handshake(s, ih, recv_buffer, 'a', true);
		print_session_log(*ses);
		send_have_none(s);

		entry extensions;
		extensions["m"]["ut_metadata"] = 1;
		extensions["m"]["i2p_pex"] = 2;
		send_extension_handshake(s, extensions);
		extensions = read_extension_handshake(s, recv_buffer);
		ut_metadata = int(extensions["m"]["ut_metadata"].integer());
		i2p_pex = int(extensions["m"]["i2p_pex"].integer());
		TEST_CHECK(i2p_pex != 0);
	}

	// sends an i2p_pex message with the destinations pex_peer(i) for the
	// numbers in added and dropped, and waits for it to be handled
	void send_pex(std::vector<int> const& added, std::vector<int> const& dropped)
	{
		std::string a;
		for (int const i : added)
		{
			sha256_hash const h = pex_peer(i);
			a.append(h.data(), h.size());
		}
		std::string d;
		for (int const i : dropped)
		{
			sha256_hash const h = pex_peer(i);
			d.append(h.data(), h.size());
		}
		entry pex;
		pex["added"] = a;
		pex["dropped"] = d;
		std::vector<char> buf(6);
		bencode(std::back_inserter(buf), pex);
		char* ptr = buf.data();
		aux::write_uint32(int(buf.size()) - 4, ptr);
		aux::write_uint8(20, ptr);
		aux::write_uint8(i2p_pex, ptr);
		log("==> i2p_pex [ added: %d dropped: %d ]", int(added.size()), int(dropped.size()));
		error_code ec;
		boost::asio::write(s, boost::asio::buffer(buf), ec);
		if (ec)
			TEST_ERROR(ec.message());

		// request a metadata piece. Once we have the response, we know the
		// pex message has been handled
		send_ut_metadata_msg(s, ut_metadata, 0, 0);
		read_ut_metadata_msg(s, recv_buffer);
		print_session_log(*ses);
	}

	io_context ios;
	tcp::acceptor sam{ios, tcp::endpoint(make_address_v4("127.0.0.1"), 0)};
	tcp::socket ctrl{ios};
	tcp::socket s{ios};
	std::unique_ptr<lt::session> ses;
	torrent_handle th;
	int ut_metadata = 0;
	int i2p_pex = 0;
	char recv_buffer[1000];
};

} // anonymous namespace

// Count peers as soon as the PEX message has been processed. Destination
// lookups are deferred until connection attempts and need no SAM replies.
// The peer list also includes the peer that sent the message.
TORRENT_TEST(i2p_pex_max_peers)
{
	i2p_pex_peer p(3);
	p.send_pex({1, 2, 3, 4, 5}, {});
	TEST_EQUAL(p.th.status().list_peers, 4);
	p.send_pex({6, 7}, {});
	TEST_EQUAL(p.th.status().list_peers, 4);
}

TORRENT_TEST(i2p_pex_duplicates)
{
	i2p_pex_peer p(3);
	p.send_pex({1, 1, 2}, {});
	TEST_EQUAL(p.th.status().list_peers, 3);
	p.send_pex({2, 3, 4}, {});
	TEST_EQUAL(p.th.status().list_peers, 4);
}

TORRENT_TEST(i2p_pex_dropped_frees_slots)
{
	i2p_pex_peer p(2);
	p.send_pex({1, 2}, {});
	TEST_EQUAL(p.th.status().list_peers, 3);
	p.send_pex({3}, {9});
	TEST_EQUAL(p.th.status().list_peers, 3);
	// A drop frees a slot on this connection, not in the torrent peer list.
	p.send_pex({3, 4}, {2, 2});
	TEST_EQUAL(p.th.status().list_peers, 4);
}

#endif // TORRENT_USE_I2P && !defined TORRENT_DISABLE_EXTENSIONS
