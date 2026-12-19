/*

Copyright (c) 2021, Dmtry Soloviev
Copyright (c) 2006-2022, Arvid Norberg
Copyright (c) 2016-2017, 2020-2021, Alden Torres
Copyright (c) 2016-2017, Andrei Kurushin
Copyright (c) 2016, Falcosc
Copyright (c) 2016, Steven Siloti
Copyright (c) 2017, Pavel Pimenov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/config.hpp"

#include <functional>
#include <cstdlib>
#include <cstdio> // for snprintf
#include <cinttypes> // for PRId64 et.al.
#include <limits>
#include <tuple>

#include "libtorrent/aux_/web_peer_connection.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/entry.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/alert_types.hpp"
#include "libtorrent/aux_/invariant_check.hpp"
#include "libtorrent/aux_/io_bytes.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/piece_picker.hpp"
#include "libtorrent/peer_info.hpp"
#include "libtorrent/aux_/session_interface.hpp"
#include "libtorrent/aux_/alert_manager.hpp" // for alert_manager
#include "libtorrent/aux_/escape_string.hpp" // for escape_path
#include "libtorrent/aux_/string_util.hpp" // for format_host_header
#include "libtorrent/hex.hpp" // for is_hex
#include "libtorrent/aux_/random.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/piece_block.hpp"
#include "libtorrent/aux_/http_parser.hpp"

namespace libtorrent::aux {

// redirects to URLs longer than this are rejected
constexpr std::size_t max_redirect_url_size = 4096;

constexpr int request_size_overhead = 5000;

// the max number of consecutive redirects we follow from a web seed. It's the
// same limit http_connection uses, for tracker requests
constexpr int max_redirect_depth = 5;

// sanity limit on the size of a single HTTP request (possibly consisting of
// multiple GETs) sent to a web seed
constexpr int max_request_size = 16 * 1024 * 1024;

// approximate size of one GET in a request, excluding the URL and file path.
// Covers the request line and headers
constexpr int get_request_overhead = 200;

// a piece is only worth requesting from a web seed if the payload is at least
// this many times larger than the request for it
constexpr int min_payload_request_ratio = 4;

std::string escape_file_path(file_storage const& storage, file_index_t index);

web_peer_connection::web_peer_connection(peer_connection_args& pack, aux::web_seed_t& web)
	: peer_connection(pack)
	, m_url(web.url)
	, m_web(&web)
	, m_external_auth(web.auth)
	, m_extra_headers(web.extra_headers)
{
	TORRENT_ASSERT(&web.peer_info == pack.peerinfo);
	// when going through a proxy, we don't necessarily have an endpoint here,
	// since the proxy might be resolving the hostname, not us
	TORRENT_ASSERT(web.endpoints.empty() || web.endpoints.front() == pack.endp);

	INVARIANT_CHECK;

	TORRENT_ASSERT(is_outgoing());

	TORRENT_ASSERT(!m_torrent.lock()->is_upload_only());

	// HTTP requests are expensive, keep requesting large contiguous ranges
	// even when there are many partial pieces
	picker_options(piece_picker::ignore_partial_limit);

	// we only want left-over bandwidth
	// TODO: introduce a web-seed default class which has a low download priority

	{
		std::string protocol;
		error_code ec;
		std::tie(protocol, m_basic_auth, m_host, m_port, m_path) =
			parse_url_components(web.url, ec);
		TORRENT_ASSERT(!ec);

		if (m_port == -1 && protocol == "http") m_port = 80;

#if TORRENT_USE_SSL
		if (protocol == "https")
		{
			m_ssl = true;
			if (m_port == -1) m_port = 443;
		}
#endif

		if (!m_basic_auth.empty()) m_basic_auth = base64encode(m_basic_auth);

		m_server_string = aux::sanitize_encoding(m_host);
	}

	if (!m_settings.get_bool(settings_pack::report_web_seed_downloads))
		ignore_stats(true);

	TORRENT_ASSERT(m_ti);

	// if the web server is known not to support keep-alive. request 4MiB
	// but we want to have at least piece size to prevent block based requests
	int const min_size =
		std::max((web.supports_keepalive ? 1 : 4) * 1024 * 1024, m_ti->piece_length());

	// we prefer downloading large chunks from web seeds,
	// but still want to be able to split requests
	int const preferred_size = std::max(min_size, m_settings.get_int(settings_pack::urlseed_max_request_bytes));

	prefer_contiguous_blocks(preferred_size / block_size());

	bool const single_file_request = m_ti->num_files() == 1;

	if (!single_file_request)
	{
		// handle incorrect .torrent files which are multi-file
		// but have web seeds not ending with a slash
		ensure_trailing_slash(m_path);
		ensure_trailing_slash(m_url);
	}
	else
	{
		// handle .torrent files that don't include the filename in the url
		if (m_path.empty()) m_path += '/';
		if (m_path[m_path.size() - 1] == '/')
		{
			m_path += escape_file_path(m_ti->layout(), file_index_t(0));
		}

		if (!m_url.empty() && m_url[m_url.size() - 1] == '/')
		{
			m_url += escape_file_path(m_ti->layout(), file_index_t(0));
		}
	}

	// we want large blocks as well, so
	// we can request more bytes at once
	// this setting will merge adjacent requests
	// into single larger ones
	request_large_blocks(true);

#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::info, peer_log_alert::web_seed, "web_peer_connection %s", m_url.c_str());
#endif
}

int web_peer_connection::timeout() const
{
	// since this is a web seed, change the timeout
	// according to the settings.
	return m_settings.get_int(settings_pack::urlseed_timeout);
}

void web_peer_connection::start()
{
	// avoid calling torrent::set_seed because it calls torrent::check_invariant
	// which fails because the m_num_connecting count is not consistent until
	// after we call peer_connection::start
	m_upload_only = true;
	peer_connection::start();
	// disconnect_if_redundant must be called after start to keep
	// m_num_connecting consistent
	disconnect_if_redundant();
}

void web_peer_connection::add_headers(std::string& request, bool const using_proxy) const
{
	request += "Host: ";
	request += format_host_header(m_host, m_port, m_ssl ? 443 : 80);
	if ((m_first_request || m_settings.get_bool(settings_pack::always_send_user_agent))
		&& !m_settings.get_bool(settings_pack::anonymous_mode))
	{
		request += "\r\nUser-Agent: ";
		request += m_settings.get_str(settings_pack::user_agent);
	}
	if (!m_external_auth.empty())
	{
		request += "\r\nAuthorization: ";
		request += m_external_auth;
	}
	else if (!m_basic_auth.empty())
	{
		request += "\r\nAuthorization: Basic ";
		request += m_basic_auth;
	}
	if (using_proxy && m_settings.get_int(settings_pack::proxy_type) == settings_pack::http_pw)
	{
		request += "\r\nProxy-Authorization: Basic ";
		request += base64encode(m_settings.get_str(settings_pack::proxy_username) + ":"
			+ m_settings.get_str(settings_pack::proxy_password));
	}
	for (auto const& h : m_extra_headers)
	{
		request += "\r\n";
		request += h.first;
		request += ": ";
		request += h.second;
	}
	if (using_proxy)
	{
		request += "\r\nProxy-Connection: keep-alive";
	}
	if (m_first_request || using_proxy)
	{
		request += "\r\nConnection: keep-alive";
	}
}

bool web_peer_connection::in_handshake() const { return m_server_string.empty(); }

void web_peer_connection::on_sent(error_code const& error, std::size_t bytes_transferred)
{
	INVARIANT_CHECK;

	if (error) return;
	sent_bytes(0, int(bytes_transferred));
}

std::string escape_file_path(file_storage const& storage, file_index_t index)
{
	std::string new_path { storage.file_path(index) };
#ifdef TORRENT_WINDOWS
	convert_path_to_posix(new_path);
#endif
	return escape_path(new_path);
}

// the request for a piece has one GET per file it spans, each carrying the
// URL and file path. Pieces whose request would rival the payload in size are
// not worth requesting, clear them from the pieces the web seed is considered
// to have. Files are ordered by offset, so a running total for the current
// piece is enough. Pieces are judged by the nominal piece length so that a
// short last piece is not penalized
void clear_expensive_pieces(
	file_storage const& fs, int const url_size, typed_bitfield<piece_index_t>& have)
{
	std::int64_t const max_request_size_per_piece = fs.piece_length() / min_payload_request_ratio;

	auto const check = [&](piece_index_t const piece, std::int64_t const request_size) {
		if (request_size > max_request_size_per_piece)
			have.clear_bit(piece);
	};

	piece_index_t cur(0);
	std::int64_t request_size = 0;
	for (auto const i : fs.file_range())
	{
		if (fs.pad_file_at(i) || fs.file_size(i) == 0)
			continue;

		auto const range = aux::file_piece_range_inclusive(fs, i);
		piece_index_t const first = range._begin;
		piece_index_t const last = prev(range._end);

		std::int64_t const get_size =
			url_size + get_request_overhead + std::int64_t(fs.file_path(i).size());

		if (first != cur)
		{
			check(cur, request_size);
			cur = first;
			request_size = 0;
		}
		request_size += get_size;

		// pieces strictly inside the file hold a single file. The file also
		// counts towards the piece it ends in
		if (last != first)
		{
			check(cur, request_size);
			cur = last;
			request_size = get_size;
		}
	}
	check(cur, request_size);
}

void web_peer_connection::on_connected()
{
	peer_id pid;
	aux::random_bytes(pid);
	set_pid(pid);

	if (!m_web->have_files.empty() && m_web->have_files.none_set())
	{
		incoming_have_none();
		m_web->interesting = false;
#ifndef TORRENT_DISABLE_LOGGING
		peer_log(peer_log_alert::info, peer_log_alert::web_seed, "have no files, not interesting. %s", m_url.c_str());
#endif
	}
	else
	{
		auto t = associated_torrent().lock();

		// only advertise pieces that are contained within the files we have as
		// indicated by m_web->have_files AND padfiles!
		// it's important to include pieces that may overlap many files, as long
		// as we have all those files, so instead of starting with a clear bitfield
		// and setting the pieces corresponding to files we have, we do it the
		// other way around. Start with assuming we have all files, and clear
		// pieces overlapping with files we *don't* have.
		typed_bitfield<piece_index_t> have;
		file_storage const& fs = m_ti->layout();
		have.resize(fs.num_pieces(), true);
		if (!m_web->have_files.empty())
		{
			for (auto const i : fs.file_range())
			{
				// if we have the file, no need to do anything
				if (m_web->have_files.get_bit(i) || fs.pad_file_at(i))
					continue;

				for (piece_index_t const k : aux::file_piece_range_inclusive(fs, i))
					have.clear_bit(k);
			}
		}
		// requests are built from the original file paths, renames don't
		// affect what is sent to the web seed
		aux::clear_expensive_pieces(t->torrent_file().layout(), int(m_url.size()), have);

		if (have.all_set())
		{
			incoming_have_all();
		}
		else
		{
			t->set_seed(peer_info_struct(), false);
			if (have.none_set())
			{
				incoming_have_none();
				m_web->interesting = false;
#ifndef TORRENT_DISABLE_LOGGING
				peer_log(peer_log_alert::info,
					peer_log_alert::web_seed,
					"have no pieces, not interesting. %s",
					m_url.c_str());
#endif
			}
			else
			{
				incoming_bitfield(have);
			}
		}
	}

	// TODO: 3 this should be an optional<piece_index_t>, piece index -1 should
	// not be allowed
	if (m_web->restart_request.piece != piece_index_t(-1))
	{
		// increase the chances of requesting the block
		// we have partial data for already, to finish it
		incoming_suggest(m_web->restart_request.piece);
	}

	TORRENT_ASSERT(!associated_torrent().expired());

	// it is always possible to request pieces
	incoming_unchoke();

	m_recv_buffer.reset(block_size() + 1024);
}

void web_peer_connection::disconnect(error_code const& ec
	, operation_t op, disconnect_severity_t const error)
{
	if (is_disconnecting()) return;

	if (op == operation_t::sock_write && ec == boost::system::errc::broken_pipe)
	{
#ifndef TORRENT_DISABLE_LOGGING
		// a write operation failed with broken-pipe. This typically happens
		// with HTTP 1.0 servers that close their incoming channel of the TCP
		// stream whenever they're done reading one full request. Instead of
		// us bailing out and failing the entire request just because our
		// write-end was closed, ignore it and keep reading until the read-end
		// also is closed.
		peer_log(peer_log_alert::info, peer_log_alert::web_seed, "CLOSED");
#endif

		// prevent the peer from trying to send anything more
		m_send_buffer.clear();

		// when the web server closed our write-end of the socket (i.e. its
		// read-end), if it's an HTTP 1.0 server. we will stop sending more
		// requests. We'll close the connection once we receive the last bytes,
		// and our read end is closed as well.
		incoming_choke();
		return;
	}

	if (op == operation_t::connect && m_web && !m_web->endpoints.empty())
	{
		// we failed to connect to this IP. remove it so that the next attempt
		// uses the next IP in the list.
		m_web->endpoints.erase(m_web->endpoints.begin());
	}

	if (ec == errors::uninteresting_upload_peer && m_web)
	{
		// if this is an "ephemeral" web seed, it means it was added by receiving
		// an HTTP redirect. If we disconnect because we're not interested in any
		// of its pieces, mark it as uninteresting, to avoid reconnecting to it
		// repeatedly
		if (m_web->ephemeral) m_web->interesting = false;

		// if the web seed is not ephemeral, but we're still not interested. That
		// implies that all files either have failed with 404 or with a
		// redirection to a different web server.
		m_web->retry = std::max(m_web->retry, aux::time_now32()
			+ seconds32(m_settings.get_int(settings_pack::urlseed_wait_retry)));
		TORRENT_ASSERT(m_web->retry > aux::time_now32());
	}

	auto t = associated_torrent().lock();

	if (!m_requests.empty() && !m_file_requests.empty() && !m_piece.empty() && m_web
		&& int(m_piece.size()) < m_requests.front().length)
	{
#ifndef TORRENT_DISABLE_LOGGING
		if (should_log(peer_log_alert::info))
		{
			peer_log(peer_log_alert::info, peer_log_alert::save_restart_data
				, "data: %d req: %d off: %d"
				, int(m_piece.size()), int(m_requests.front().piece)
				, m_requests.front().start);
		}
#endif
		m_web->restart_request = m_requests.front();
		if (!m_web->restart_piece.empty())
		{
			// we're about to replace a different restart piece
			// buffer. So it was wasted download
			if (t) t->add_redundant_bytes(int(m_web->restart_piece.size())
				, aux::waste_reason::piece_closing);
		}
		m_web->restart_piece = std::move(m_piece);

		// we have to do this to not count this data as redundant. The
		// upper layer will call downloading_piece_progress and assume
		// it's all wasted download. Since we're saving it here, it isn't.
		m_requests.clear();
	}

	if (m_web && !m_web->supports_keepalive && error == peer_connection_interface::normal)
	{
		// if the web server doesn't support keepalive and we were
		// disconnected as a graceful EOF, reconnect right away
		if (t) post(get_context()
			, std::bind(&aux::torrent::maybe_connect_web_seeds, t));
	}

	if (error >= failure)
	{
		m_web->retry = std::max(m_web->retry, aux::time_now32()
			+ seconds32(m_settings.get_int(settings_pack::urlseed_wait_retry)));
	}

	peer_connection::disconnect(ec, op, error);
	TORRENT_ASSERT(m_web->resolving == false);
	m_web->peer_info.connection = nullptr;
}

piece_block_progress web_peer_connection::downloading_piece_progress() const
{
	if (m_requests.empty()) return {};

	auto t = associated_torrent().lock();
	TORRENT_ASSERT(t);

	piece_block_progress ret;

	ret.piece_index = m_requests.front().piece;
	ret.bytes_downloaded = int(m_piece.size());
	// this is used to make sure that the block_index stays within
	// bounds. If the entire piece is downloaded, the block_index
	// would otherwise point to one past the end
	int const correction = m_piece.empty() ? 0 : -1;
	auto const& pr = m_requests.front();
	ret.block_index = (pr.start + int(m_piece.size()) + correction) / block_size();
	ret.full_block_bytes =
		std::min(block_size(), t->piece_size_for_req(ret.piece_index) - pr.start);
	return ret;
}

void web_peer_connection::write_request(peer_request const& r)
{
	INVARIANT_CHECK;

	auto t = associated_torrent().lock();
	TORRENT_ASSERT(t);

	TORRENT_ASSERT(m_ti->is_valid());

	torrent_info const& info = *m_ti;
	peer_request req = r;

	std::string request;
	request.reserve(400);

	int size = r.length;
	const int bs = block_size();
	const int piece_size = info.piece_length();
	peer_request pr{};

	piece_index_t cur_piece = r.piece;
	int cur_start = r.start;
	int cur_piece_size = t->piece_size_for_req(cur_piece);

	while (size > 0)
	{
		pr.piece = cur_piece;
		pr.start = cur_start;
		pr.length = std::min(std::min(bs, size), cur_piece_size - pr.start);
		TORRENT_ASSERT(validate_piece_request(pr));
		m_requests.push_back(pr);

		if (m_web->restart_request == pr && m_requests.size() > 1)
		{
			// the restart block is being requested, but queued behind other
			// requests. m_piece belongs to the front of m_requests and req can
			// only be shortened from its first block, so the restart data can't be
			// applied. The block is requested in full, which makes the restart
			// data obsolete
			t->add_redundant_bytes(
				int(m_web->restart_piece.size()), aux::waste_reason::piece_closing);
			m_web->restart_piece.clear();
			m_web->restart_request.piece = piece_index_t(-1);
		}
		else if (m_web->restart_request == pr)
		{
			TORRENT_ASSERT(int(m_piece.size()) == m_received_in_piece);
			TORRENT_ASSERT(m_piece.empty());
			m_piece = std::move(m_web->restart_piece);
			peer_request const& front = m_requests.front();
			TORRENT_ASSERT(front.length > int(m_piece.size()));

#ifndef TORRENT_DISABLE_LOGGING
			peer_log(peer_log_alert::info, peer_log_alert::restart_data,
				"data: %d req: (%d, %d) size: %d"
					, int(m_piece.size()), static_cast<int>(front.piece), front.start
					, front.start + front.length - 1);
#else
			TORRENT_UNUSED(front);
#endif

			req.start += int(m_piece.size());
			req.length -= int(m_piece.size());

			// just to keep the accounting straight for the upper layer.
			// it doesn't know we just re-wrote the request
			incoming_piece_fragment(int(m_piece.size()));
			m_web->restart_request.piece = piece_index_t(-1);

			TORRENT_ASSERT(int(m_piece.size()) == m_received_in_piece);
		}

#if 0
			std::cerr << this << " REQ: p: " << pr.piece << " " << pr.start << std::endl;
#endif
		size -= pr.length;
		cur_start += pr.length;
		if (cur_start >= cur_piece_size)
		{
			cur_start = 0;
			++cur_piece;
			if (size > 0) cur_piece_size = t->piece_size_for_req(cur_piece);
		}
	}

#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::outgoing_message, peer_log_alert::request, "(piece: %d start: %d) - (piece: %d end: %d)"
		, static_cast<int>(r.piece), r.start
		, static_cast<int>(pr.piece), pr.start + pr.length);
#endif

	bool const single_file_request = m_ti->num_files() == 1;
	// SSL connections are tunnelled through the proxy with CONNECT, and when
	// peer connections aren't proxied we're connected to the web server
	// directly. Only a plain http_stream speaks HTTP to the proxy
	bool const using_proxy = std::get_if<http_stream>(&get_socket()) != nullptr;

	// the number of pad files that have been "requested". In case we _only_
	// request padfiles, we can't rely on handling them in the on_receive()
	// callback (because we won't receive anything), instead we have to post a
	// pretend read callback where we can deliver the zeroes for the partfile
	int num_pad_files = 0;

	// TODO: 3 do we really need a special case here? wouldn't the multi-file
	// case handle single file torrents correctly too?
	if (single_file_request)
	{
		file_request_t file_req;
		file_req.file_index = file_index_t(0);
		file_req.start = torrent_byte_offset(req.piece, req.start, info.piece_length());
		file_req.length = req.length;

		request += "GET ";
		// do not encode single file paths, they are
		// assumed to be encoded in the torrent file
		request += using_proxy ? m_url : m_path;
		request += " HTTP/1.1\r\n";
		add_headers(request, using_proxy);
		request += "\r\nRange: bytes=";
		request += to_string(file_req.start).data();
		request += "-";
		request += to_string(file_req.start + file_req.length - 1).data();
		request += "\r\n\r\n";
		m_first_request = false;

		m_file_requests.push_back(file_req);
	}
	else
	{
		// for v2 torrents, req.length is the sum of real-data block sizes which
		// excludes pad bytes. map_block requires a torrent-contiguous byte span,
		// so compute the actual span from req start to end of last block (pr).
		int const map_length = info.v2()
			? int(torrent_byte_offset(pr.piece, pr.start + pr.length, piece_size)
				  - torrent_byte_offset(req.piece, req.start, piece_size))
			: req.length;
		std::vector<file_slice> files = info.layout().map_block(req.piece, req.start
			, map_length);

		for (auto const &f : files)
		{
			file_request_t file_req;
			file_req.file_index = f.file_index;
			file_req.start = f.offset;
			file_req.length = int(f.size);

			if (info.layout().pad_file_at(f.file_index))
			{
				++num_pad_files;
				m_file_requests.push_back(file_req);
				continue;
			}

			request += "GET ";
			if (using_proxy)
			{
				// m_url is already a properly escaped URL
				// with the correct slashes. Don't encode it again
				request += m_url;
			}

			auto redirection = m_web->redirects.find(f.file_index);
			if (redirection != m_web->redirects.end())
			{
				auto const& redirect = redirection->second;
				// in case of http proxy "request" already contains m_url with trailing slash, so let's skip dup slash
				bool const trailing_slash = using_proxy && !redirect.empty() && redirect[0] == '/';
				request.append(redirect, trailing_slash, std::string::npos);
			}
			else
			{
				if (!using_proxy)
				{
					// m_path is already a properly escaped URL
					// with the correct slashes. Don't encode it again
					request += m_path;
				}

				request += escape_file_path(info.layout(), f.file_index);
			}
			request += " HTTP/1.1\r\n";
			add_headers(request, using_proxy);
			request += "\r\nRange: bytes=";
			request += to_string(f.offset).data();
			request += "-";
			request += to_string(f.offset + f.size - 1).data();
			request += "\r\n\r\n";
			m_first_request = false;

#if 0
			std::cerr << this << " SEND-REQUEST: f: " << f.file_index
				<< " s: " << f.offset
				<< " e: " << (f.offset + f.size - 1) << std::endl;
#endif
			// TODO: 3 file_index_t should not allow negative values
			TORRENT_ASSERT(f.file_index >= file_index_t(0));

			m_file_requests.push_back(file_req);

			// each file the request spans adds a GET, with the full URL. A
			// request this web seed can only serve with an unreasonably large
			// number of them is not worth building
			if (request.size() > std::size_t(max_request_size))
			{
#ifndef TORRENT_DISABLE_LOGGING
				peer_log(peer_log_alert::info,
					peer_log_alert::web_seed,
					"request too large: %" PRId64 " bytes, files: %d",
					std::int64_t(request.size()),
					int(m_file_requests.size()));
#endif
				disable(errors::packet_too_large);
				return;
			}
		}
	}

	if (num_pad_files == int(m_file_requests.size()))
	{
		post(get_context(), std::bind(
			&web_peer_connection::on_receive_padfile,
			std::static_pointer_cast<web_peer_connection>(self())));
		return;
	}

#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::outgoing_message, peer_log_alert::request, "%s", request.c_str());
#endif

	send_buffer(request);
}

namespace {

	std::string get_peer_name(aux::http_parser const& p, std::string const& host)
	{
		std::string const& server_version = p.header("server");
		if (!server_version.empty())
			return server_version;
		return host;
	}

	std::tuple<std::int64_t, std::int64_t> get_range(
		aux::http_parser const& parser, error_code& ec)
	{
		std::int64_t range_start;
		std::int64_t range_end;
		if (parser.status_code() == 206)
		{
			std::tie(range_start, range_end) = parser.content_range();
			if (range_start < 0 || range_end < range_start)
			{
				ec = errors::invalid_range;
				range_start = 0;
				range_end = 0;
			}
			else
			{
				// the http range is inclusive
				range_end++;
			}
		}
		else
		{
			range_start = 0;
			range_end = parser.content_length();
			if (range_end < 0)
			{
				range_end = 0;
				ec = errors::no_content_length;
			}
		}
		return std::make_tuple(range_start, range_end);
	}
}

// --------------------------
// RECEIVE DATA
// --------------------------

bool web_peer_connection::received_invalid_data(piece_index_t const index, bool single_peer)
{
	if (!single_peer) return peer_connection::received_invalid_data(index, single_peer);

	// when a web seed fails a hash check, do the following:
	// 1. if the whole piece only overlaps a single file, mark that file as not
	//    have for this peer
	// 2. if the piece overlaps more than one file, mark the piece as not have
	//    for this peer
	// 3. if it's a single file torrent, just ban it right away
	// this handles the case where web seeds may have some files updated but not other

	file_storage const& fs = m_ti->layout();

	// single file torrent
	if (fs.num_files() == 1) return peer_connection::received_invalid_data(index, single_peer);

	std::vector<file_slice> files = fs.map_block(index, 0, fs.piece_size(index));

	if (files.size() == 1)
	{
		// assume the web seed has a different copy of this specific file
		// than what we expect, and pretend not to have it.
		for (piece_index_t const i : file_piece_range_inclusive(fs, files[0].file_index))
			incoming_dont_have(i);
	}
	else
	{
		incoming_dont_have(index);
	}

	peer_connection::received_invalid_data(index, single_peer);

	// if we don't think we have any of the files, allow banning the web seed
	if (num_have_pieces() == 0) return true;

	// don't disconnect, we won't request anything from this file again
	return false;
}

void web_peer_connection::on_receive_padfile()
{
	handle_padfile();
}

void web_peer_connection::handle_error(int const bytes_left)
{
	auto t = associated_torrent().lock();
	TORRENT_ASSERT(t);

	// TODO: 2 just make this peer not have the pieces
	// associated with the file we just requested. Only
	// when it doesn't have any of the file do the following
	// pad files will make it complicated

	// temporarily unavailable, retry later
	t->retry_web_seed(this, m_parser.header_duration("retry-after"));
	if (m_alerts.should_post<url_seed_alert>())
	{
		std::string const error_msg = to_string(m_parser.status_code()).data()
			+ (" " + m_parser.message());
		m_alerts.emplace_alert<url_seed_alert>(t->get_handle(), m_url, error_msg);
	}
	received_bytes(0, bytes_left);
	disconnect(error_code(m_parser.status_code(), http_category()), operation_t::bittorrent, failure);
}

void web_peer_connection::disable(error_code const& ec)
{
	// we should not try this server again.
	m_web->disabled = true;
	bool const ephemeral = m_web->ephemeral;
	aux::web_seed_t* const web = m_web;
	disconnect(ec, operation_t::bittorrent, peer_error);
	if (ephemeral)
	{
		std::shared_ptr<torrent> t = associated_torrent().lock();
		TORRENT_ASSERT(t);
		t->remove_web_seed_conn(web);
	}
	m_web = nullptr;
	TORRENT_ASSERT(is_disconnecting());
}

void web_peer_connection::handle_redirect(int const bytes_left)
{
	// this means we got a redirection request
	// look for the location header
	std::string location = m_parser.header("location");
	received_bytes(0, bytes_left);

	auto t = associated_torrent().lock();
	TORRENT_ASSERT(t);

	if (location.empty())
	{
		disable(errors::missing_location);
		return;
	}

	// every redirect to a new URL adds a web seed to the torrent. Don't follow
	// redirects indefinitely
	if (m_web->redirect_depth >= max_redirect_depth)
	{
		disable(errors::invalid_redirection);
		return;
	}

	location = aux::resolve_redirect_location(m_url, location);

	// work-around for buggy HTTP servers, that fail to encode the redirect URL
	location = maybe_url_encode(location);
	if (location.size() > max_redirect_url_size)
	{
		disable(errors::invalid_redirection);
		return;
	}
#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::info, peer_log_alert::location, "%s", location.c_str());
#endif

	bool const single_file_request = !m_path.empty()
		&& m_path[m_path.size() - 1] != '/';

	// when SSRF mitigation is enabled, a web seed on the internet (is_global())
	// is not allowed to redirect to a server on the local network, so we set
	// the no_local_ips flag
	auto const web_seed_flags = torrent::ephemeral
		| ((m_settings.get_bool(settings_pack::ssrf_mitigation) && aux::is_global(remote().address()))
			? torrent::no_local_ips : web_seed_flag_t{});

	// add the redirected url and remove the current one
	if (!single_file_request)
	{
		if (m_file_requests.empty())
		{
			// the server sent a redirect response without a matching request
			disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
			return;
		}
		file_index_t const file_index = m_file_requests.front().file_index;

		// TODO: 3 this could be made more efficient for the case when we use an
		// HTTP proxy. Then we wouldn't need to add new web seeds to the torrent,
		// we could just make the redirect table contain full URLs.
		error_code ec;
		auto const [redirect_base, redirect_path] = split_url(location, ec);

		if (ec)
		{
			// we should not try this server again.
			disconnect(errors::missing_location, operation_t::bittorrent, failure);
			return;
		}

		// add_web_seed won't add duplicates. If we have already added an entry
		// with this URL, we'll get back the existing entry

		// Don't forward our credentials (the web_seed_entry::auth value, sent
		// as the Authorization header) to a different origin. The redirect
		// target may be a third party server that should not see them. Note
		// that any user-supplied m_extra_headers are still forwarded -- see the
		// warning on web_seed_entry::extra_headers.
		std::string const auth = same_origin(m_url, location) ? m_external_auth : std::string();

		// "ephemeral" flag should be set to avoid "web_seed_t" saving in resume data.
		// E.g. original "web_seed_t" request url points to "http://example1.com/file1" and
		// web server responses with redirect location "http://example2.com/subpath/file2".
		// "handle_redirect" process this location to create new "web_seed_t"
		// with base url=="http://example2.com/" and redirects[0]=="/subpath/file2").
		// If we try to load resume with such "web_seed_t" then "web_peer_connection" will send
		// request with wrong path "http://example2.com/file1" (cause "redirects" map is not serialized in resume)
		web_seed_t* web = t->add_web_seed_redirect(
			redirect_base, auth, m_extra_headers, web_seed_flags, m_web->redirect_depth + 1);
		web->have_files.resize(m_ti->num_files(), false);

		// the new web seed we're adding only has this file for now
		// we may add more files later
		web->redirects[file_index] = redirect_path;
		if (web->have_files.get_bit(file_index) == false)
		{
			web->have_files.set_bit(file_index);

			if (web->peer_info.connection != nullptr)
			{
				auto* pc = static_cast<peer_connection*>(web->peer_info.connection);

				// we just learned that this host has this file, and we're currently
				// connected to it. Make it advertise that it has this file to the
				// bittorrent engine
				file_storage const& fs = m_ti->layout();
				for (piece_index_t const i : aux::file_piece_range_inclusive(fs, file_index))
					pc->incoming_have(i);
			}
			// we just learned about another file this web server has, make sure
			// it's marked interesting to enable connecting to it
			web->interesting = true;
		}

		// we don't have this file on this server. Don't ask for it again
		m_web->have_files.resize(m_ti->num_files(), true);
		if (m_web->have_files[file_index])
		{
			m_web->have_files.clear_bit(file_index);
			m_web->redirected_files.resize(m_ti->num_files(), false);
			m_web->redirected_files.set_bit(file_index);
#ifndef TORRENT_DISABLE_LOGGING
			peer_log(peer_log_alert::info, peer_log_alert::missing_file, "redirection | file: %d"
				, static_cast<int>(file_index));
#endif
		}
		disconnect(errors::redirecting, operation_t::bittorrent, normal);
	}
	else
	{
		// Don't forward our credentials (the web_seed_entry::auth value, sent
		// as the Authorization header) to a different origin. The redirect
		// target may be a third party server that should not see them. Note
		// that any user-supplied m_extra_headers are still forwarded -- see the
		// warning on web_seed_entry::extra_headers.
		std::string const auth = same_origin(m_url, location) ? m_external_auth : std::string();
		t->add_web_seed_redirect(
			location, auth, m_extra_headers, web_seed_flags, m_web->redirect_depth + 1);

		// this web seed doesn't have any files. Don't try to request from it
		// again this session
		m_web->have_files.resize(m_ti->num_files(), false);
		disconnect(errors::redirecting, operation_t::bittorrent, normal);
		m_web = nullptr;
		TORRENT_ASSERT(is_disconnecting());
	}
}

void web_peer_connection::on_receive(error_code const& error
	, std::size_t bytes_transferred)
{
	INVARIANT_CHECK;

	if (error)
	{
		received_bytes(0, int(bytes_transferred));
#ifndef TORRENT_DISABLE_LOGGING
		if (should_log(peer_log_alert::info))
		{
			peer_log(peer_log_alert::info, peer_log_alert::peer_error
				, "web_peer_connection error: %s", error.message().c_str());
		}
#endif
		return;
	}

	TORRENT_ASSERT(!associated_torrent().expired());

	// in case the first file on this series of requests is a padfile
	// we need to handle it right now
	span<char const> recv_buffer = m_recv_buffer.get();
	handle_padfile();
	if (associated_torrent().expired()) return;
	if (is_disconnecting())
		return;

	for (;;)
	{
		int payload;
		int protocol;
		bool header_finished = m_parser.header_finished();
		if (!header_finished)
		{
			bool failed = false;
			std::tie(payload, protocol) = m_parser.incoming(recv_buffer, failed);
			received_bytes(0, protocol);
			TORRENT_ASSERT(int(recv_buffer.size()) >= protocol);

			if (failed)
			{
				received_bytes(0, int(recv_buffer.size()));
#ifndef TORRENT_DISABLE_LOGGING
				if (should_log(peer_log_alert::info))
				{
					peer_log(peer_log_alert::info,
						peer_log_alert::receive_bytes,
						"%.*s",
						int(recv_buffer.size()),
						recv_buffer.data());
				}
#endif
				disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
				return;
			}

			// status code 0 means the parser saw an HTTP request line instead of a
			// response line (e.g. the remote sent garbage that the parser treated as
			// a method name). Treat that as a parse error.
			if (m_parser.status_code() == 0)
			{
				received_bytes(0, int(recv_buffer.size()));
				disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
				return;
			}

			// status code -1 means the parser hasn't seen a complete status line
			// yet. If the buffered bytes don't start with 'H' they can never form
			// a valid HTTP response, so fail early rather than letting the assert
			// below fire.
			if (!recv_buffer.empty() && recv_buffer[0] != 'H')
			{
				received_bytes(0, int(recv_buffer.size()));
				disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
				return;
			}

			TORRENT_ASSERT(recv_buffer.empty() || recv_buffer[0] == 'H');

			// this means the entire status line hasn't been received yet
			if (m_parser.status_code() == -1)
			{
				TORRENT_ASSERT(payload == 0);
				break;
			}

			if (!m_parser.header_finished())
			{
				TORRENT_ASSERT(payload == 0);
				break;
			}

			m_body_start = m_parser.body_start();
			m_received_body = 0;
		}

		// we just completed reading the header
		if (!header_finished)
		{
			++m_num_responses;

			if (m_parser.connection_close())
			{
				incoming_choke();
				if (m_num_responses == 1)
					m_web->supports_keepalive = false;
			}

#ifndef TORRENT_DISABLE_LOGGING
			if (should_log(peer_log_alert::info))
			{
				peer_log(peer_log_alert::info, peer_log_alert::status
					, "%d %s", m_parser.status_code(), m_parser.message().c_str());
				auto const& headers = m_parser.headers();
				for (auto const &i : headers)
					peer_log(peer_log_alert::info, peer_log_alert::status, "   %s: %s", i.first.c_str(), i.second.c_str());
			}
#endif

			// if the status code is not one of the accepted ones, abort
			if (!aux::is_ok_status(m_parser.status_code()))
			{
				if (!m_file_requests.empty())
				{
					file_request_t const& file_req = m_file_requests.front();
					m_web->have_files.resize(m_ti->num_files(), true);
					m_web->have_files.clear_bit(file_req.file_index);

#ifndef TORRENT_DISABLE_LOGGING
					peer_log(peer_log_alert::info, peer_log_alert::missing_file, "http-code: %d | file: %d"
						, m_parser.status_code(), static_cast<int>(file_req.file_index));
#endif

					// a web seed created by a redirect refuses a file it has served
					// before: the redirect was most likely to a signed URL that has
					// expired. The URLs of its other files were handed out the same
					// way, so give all of them back to the web seeds that redirected
					// here, to be redirected to fresh URLs, and remove this one. A
					// file refused from the start is just missing here, and is
					// handled as before. 429 asks us to come back later
					// (Retry-After), it's not an expiry
					int const status = m_parser.status_code();
					if (m_web->ephemeral && status >= 400 && status < 500 && status != 429
						&& file_req.file_index < m_web->served_files.end_index()
						&& m_web->served_files.get_bit(file_req.file_index))
					{
						auto t = associated_torrent().lock();
						TORRENT_ASSERT(t);
						for (auto const& r : m_web->redirects)
							t->restore_redirected_file(r.first);
						received_bytes(0, int(recv_buffer.size()));
						disable(error_code(status, http_category()));
						return;
					}
				}
				handle_error(int(recv_buffer.size()));
				return;
			}

			if (aux::is_redirect(m_parser.status_code()))
			{
				handle_redirect(int(recv_buffer.size()));
				return;
			}

			m_server_string = get_peer_name(m_parser, m_host);

			if (m_web->ephemeral && !m_file_requests.empty())
			{
				m_web->served_files.resize(m_ti->num_files(), false);
				m_web->served_files.set_bit(m_file_requests.front().file_index);
			}

			recv_buffer = recv_buffer.subspan(m_body_start);

			m_body_start = m_parser.body_start();
			m_received_body = 0;
		}

		// we only received the header, no data
		if (recv_buffer.empty()) break;

		// ===================================
		// ======= RESPONSE BYTE RANGE =======
		// ===================================

		// despite the HTTP range being inclusive, range_start and range_end are
		// exclusive to fit better into C++. i.e. range_end points one byte past
		// the end of the payload
		error_code ec;
		auto const [range_start, range_end] = get_range(m_parser, ec);
		if (ec)
		{
			received_bytes(0, int(recv_buffer.size()));
			disable(ec);
			return;
		}

		if (m_file_requests.empty())
		{
			// the server sent a response without a matching request
			received_bytes(0, int(recv_buffer.size()));
			disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
			return;
		}
		file_request_t const& file_req = m_file_requests.front();
		if (range_start != file_req.start
			|| range_end != file_req.start + file_req.length)
		{
			// the byte range in the http response is different what we expected
			received_bytes(0, int(recv_buffer.size()));

#ifndef TORRENT_DISABLE_LOGGING
			if (should_log(peer_log_alert::incoming))
			{
				peer_log(peer_log_alert::incoming, peer_log_alert::invalid_http_response
					, "in=(%d, %" PRId64 "-%" PRId64 ") expected=(%d, %" PRId64 "-%" PRId64 ") ]"
					, static_cast<int>(file_req.file_index), range_start, range_end
					, static_cast<int>(file_req.file_index), file_req.start, file_req.start + file_req.length - 1);
			}
#endif
			disconnect(errors::invalid_range, operation_t::bittorrent, peer_error);
			return;
		}

		if (m_parser.chunked_encoding())
		{

			// =========================
			// === CHUNKED ENCODING  ===
			// =========================

			while (m_chunk_pos >= 0 && !recv_buffer.empty())
			{
				// first deliver any payload we have in the buffer so far, ahead of
				// the next chunk header.
				if (m_chunk_pos > 0)
				{
					int const copy_size = std::min(m_chunk_pos, int(recv_buffer.size()));
					TORRENT_ASSERT(copy_size > 0);

					if (m_received_body + copy_size > file_req.length)
					{
						// the byte range in the http response is different what we expected
						received_bytes(0, int(recv_buffer.size()));

#ifndef TORRENT_DISABLE_LOGGING
						peer_log(peer_log_alert::incoming, peer_log_alert::invalid_http_response
							, "received body: %d request size: %d"
							, m_received_body, file_req.length);
#endif
						disconnect(errors::invalid_range, operation_t::bittorrent, peer_error);
						return;
					}
					incoming_payload(recv_buffer.data(), copy_size);
					if (is_disconnecting())
						return;

					recv_buffer = recv_buffer.subspan(copy_size);
					m_chunk_pos -= copy_size;

					if (recv_buffer.empty()) goto done;
				}

				TORRENT_ASSERT(m_chunk_pos == 0);

				int header_size = 0;
				std::int64_t chunk_size = 0;
				span<char const> chunk_start = recv_buffer.subspan(m_chunk_pos);
				TORRENT_ASSERT(chunk_start[0] == '\r'
					|| aux::is_hex({chunk_start.data(), 1}));
				bool const ret = m_parser.parse_chunk_header(chunk_start, &chunk_size, &header_size);
				if (!ret)
				{
					received_bytes(0, int(chunk_start.size()) - m_partial_chunk_header);
					m_partial_chunk_header = int(chunk_start.size());
					goto done;
				}
#ifndef TORRENT_DISABLE_LOGGING
				peer_log(peer_log_alert::info, peer_log_alert::chunked_encoding
					, "parsed chunk: %" PRId64 " header_size: %d"
					, chunk_size, header_size);
#endif
				received_bytes(0, header_size - m_partial_chunk_header);
				m_partial_chunk_header = 0;

				// parse_chunk_header() reports a malformed chunk header by
				// setting chunk_size to a negative value, and it accepts sizes
				// all the way up to int64 max, which don't fit in m_chunk_pos.
				// http_parser::incoming() guards its own (int64) running total
				// against a similar overflow, but that doesn't protect this
				// (int) m_chunk_pos, so check it here too.
				TORRENT_ASSERT(m_chunk_pos == 0);
				if (chunk_size < 0 || chunk_size > std::numeric_limits<int>::max() - m_chunk_pos)
				{
					received_bytes(0, int(recv_buffer.size()));
					disconnect(errors::http_parse_error, operation_t::bittorrent, peer_error);
					return;
				}

				TORRENT_ASSERT(chunk_size != 0
					|| int(chunk_start.size()) <= header_size || chunk_start[header_size] == 'H');
				TORRENT_ASSERT(m_body_start + m_chunk_pos < INT_MAX);
				m_chunk_pos += int(chunk_size);
				recv_buffer = recv_buffer.subspan(header_size);

				// a chunk size of zero means the request is complete. Make sure the
				// number of payload bytes we've received matches the number we
				// requested. If that's not the case, we got an invalid response.
				if (chunk_size == 0)
				{
					TORRENT_ASSERT_VAL(m_chunk_pos == 0, m_chunk_pos);

#if TORRENT_USE_ASSERTS
					span<char const> chunk = recv_buffer.subspan(m_chunk_pos);
					TORRENT_ASSERT(chunk.size() == 0 || chunk[0] == 'H');
#endif
					m_chunk_pos = -1;

					TORRENT_ASSERT(m_received_body <= file_req.length);
					if (m_received_body != file_req.length)
					{
						// the byte range in the http response is different what we expected
						received_bytes(0, int(recv_buffer.size()));

#ifndef TORRENT_DISABLE_LOGGING
						peer_log(peer_log_alert::incoming, peer_log_alert::invalid_http_response
							, "received body: %d request size: %d"
							, m_received_body, file_req.length);
#endif
						disconnect(errors::invalid_range, operation_t::bittorrent, peer_error);
						return;
					}
					// we just completed an HTTP file request. pop it from m_file_requests
					m_file_requests.pop_front();
					m_parser.reset();
					m_body_start = 0;
					m_received_body = 0;
					m_chunk_pos = 0;
					m_partial_chunk_header = 0;

					// in between each file request, there may be an implicit
					// pad-file request
					handle_padfile();
					if (is_disconnecting())
						return;
					break;
				}

				// if all of the receive buffer was just consumed as chunk
				// header, we're done
				if (recv_buffer.empty()) goto done;
			}
		}
		else
		{
			// this is the simple case, where we don't have chunked encoding
			TORRENT_ASSERT(m_received_body <= file_req.length);
			int const copy_size = std::min(file_req.length - m_received_body
				, int(recv_buffer.size()));
			incoming_payload(recv_buffer.data(), copy_size);
			if (is_disconnecting())
				return;
			recv_buffer = recv_buffer.subspan(copy_size);

			TORRENT_ASSERT(m_received_body <= file_req.length);
			if (m_received_body == file_req.length)
			{
				// we just completed an HTTP file request. pop it from m_file_requests
				m_file_requests.pop_front();
				m_parser.reset();
				m_body_start = 0;
				m_received_body = 0;
				m_chunk_pos = 0;
				m_partial_chunk_header = 0;

				// in between each file request, there may be an implicit
				// pad-file request
				handle_padfile();
				if (is_disconnecting())
					return;
			}
		}

		if (recv_buffer.empty()) break;
	}
done:

	// now, remove all the bytes we've processed from the receive buffer
	m_recv_buffer.cut(int(recv_buffer.data() - m_recv_buffer.get().begin()),
		block_size() + request_size_overhead);
}

void web_peer_connection::incoming_payload(char const* buf, int len)
{
	received_bytes(len, 0);
	m_received_body += len;

	if (is_disconnecting()) return;

#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::incoming_message, peer_log_alert::incoming_payload, "%d bytes", len);
#endif

	// deliver all complete bittorrent requests to the bittorrent engine
	while (len > 0)
	{
		if (m_requests.empty())
		{
			TORRENT_ASSERT(m_piece.empty());
			return;
		}

		TORRENT_ASSERT(!m_requests.empty());
		peer_request const& front_request = m_requests.front();
		int const piece_size = int(m_piece.size());
		int const copy_size = std::min(front_request.length - piece_size, len);

		// m_piece may not hold more than the response to the next BT request
		TORRENT_ASSERT(front_request.length > piece_size);
		TORRENT_ASSERT(int(m_piece.size()) == m_received_in_piece);
		if (front_request.length <= piece_size)
		{
			disconnect(errors::invalid_piece, operation_t::bittorrent, peer_error);
			return;
		}

		// copy_size is the number of bytes we need to add to the end of m_piece
		// to not exceed the size of the next bittorrent request to be delivered.
		// m_piece can only hold the response for a single BT request at a time
		m_piece.resize(piece_size + copy_size);
		std::memcpy(m_piece.data() + piece_size, buf, std::size_t(copy_size));
		len -= copy_size;
		buf += copy_size;

		// keep peer stats up-to-date
		incoming_piece_fragment(copy_size);

		TORRENT_ASSERT(front_request.length >= piece_size);
		maybe_harvest_piece();
		if (is_disconnecting())
			return;
	}
}

void web_peer_connection::incoming_zeroes(int len)
{
#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::incoming_message, peer_log_alert::incoming_zeroes, "%d bytes", len);
#endif

	// deliver all complete bittorrent requests to the bittorrent engine
	while (len > 0)
	{
		TORRENT_ASSERT(!m_requests.empty());
		peer_request const& front_request = m_requests.front();
		int const piece_size = int(m_piece.size());
		int const copy_size = std::min(front_request.length - piece_size, len);

		// m_piece may not hold more than the response to the next BT request
		TORRENT_ASSERT(front_request.length > piece_size);

		// copy_size is the number of bytes we need to add to the end of m_piece
		// to not exceed the size of the next bittorrent request to be delivered.
		// m_piece can only hold the response for a single BT request at a time
		m_piece.resize(piece_size + copy_size, 0);
		len -= copy_size;

		// keep peer stats up-to-date
		incoming_piece_fragment(copy_size);

		maybe_harvest_piece();
	}
}

void web_peer_connection::maybe_harvest_piece()
{
	TORRENT_ASSERT(!m_requests.empty());

	peer_request const& front_request = m_requests.front();
	TORRENT_ASSERT(front_request.length >= int(m_piece.size()));
	if (int(m_piece.size()) != front_request.length) return;

	TORRENT_ASSERT(!associated_torrent().expired());

#ifndef TORRENT_DISABLE_LOGGING
	peer_log(peer_log_alert::incoming_message, peer_log_alert::pop_request
		, "piece: %d start: %d len: %d"
		, static_cast<int>(front_request.piece)
		, front_request.start, front_request.length);
#endif
	// Make a copy of the request and pop it off the queue before calling
	// incoming_piece because that may lead to a call to disconnect()
	// which will clear the request queue and invalidate any references
	// to the request
	peer_request const req = m_requests.front();
	m_requests.pop_front();

	// m_piece must not hold the completed block while incoming_piece() runs,
	// otherwise a disconnect() from within it would save the block as restart
	// data for the next request
	auto const piece = std::move(m_piece);
	m_piece.clear();
	incoming_piece(req, piece.data());
}

void web_peer_connection::get_specific_peer_info(peer_info& p) const
{
	if (is_interesting()) p.flags |= peer_info::interesting;
	if (is_choked()) p.flags |= peer_info::choked;
	if (!is_connecting() && m_server_string.empty()) p.flags |= peer_info::handshake;
	if (is_connecting()) p.flags |= peer_info::connecting;

	p.client = m_server_string;

	p.flags |= peer_info::outgoing_connection;
	p.connection_type = peer_info::web_seed;
}

void web_peer_connection::handle_padfile()
{
	if (m_file_requests.empty()) return;
	if (m_requests.empty()) return;

	auto t = associated_torrent().lock();
	TORRENT_ASSERT(t);
	torrent_info const& info = *m_ti;

	while (!m_file_requests.empty()
		&& info.layout().pad_file_at(m_file_requests.front().file_index))
	{
		// the next file is a pad file. We didn't actually send
		// a request for this since it most likely doesn't exist on
		// the web server anyway. Just pretend that we received a
		// bunch of zeroes here and pop it again
		std::int64_t file_size = m_file_requests.front().length;

		// in theory the pad file can span multiple bocks, hence the loop
		while (file_size > 0)
		{
			TORRENT_ASSERT(!m_requests.empty());
			if (m_requests.empty())
			{
				disconnect(errors::invalid_piece, operation_t::bittorrent, peer_error);
				return;
			}

			peer_request const front_request = m_requests.front();
			TORRENT_ASSERT(int(m_piece.size()) < front_request.length);
			if (int(m_piece.size()) >= front_request.length)
			{
				disconnect(errors::invalid_piece, operation_t::bittorrent, peer_error);
				return;
			}

			int pad_size = int(std::min(file_size
					, front_request.length - std::int64_t(m_piece.size())));
			TORRENT_ASSERT(pad_size > 0);
			file_size -= pad_size;

			incoming_zeroes(pad_size);
			if (is_disconnecting())
				return;

#ifndef TORRENT_DISABLE_LOGGING
			if (should_log(peer_log_alert::info))
			{
				peer_log(peer_log_alert::info, peer_log_alert::handle_padfile
					, "file: %d start: %" PRId64 " len: %d"
					, static_cast<int>(m_file_requests.front().file_index)
					, m_file_requests.front().start
					, m_file_requests.front().length);
			}
#endif
		}

		m_file_requests.pop_front();
	}
}

} // libtorrent namespace
