/*

Copyright (c) 2007-2010, 2012-2013, 2015-2022, Arvid Norberg
Copyright (c) 2015, Mike Tzou
Copyright (c) 2016-2018, 2020-2021, Alden Torres
Copyright (c) 2018, d-komarov
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/upnp.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/aux_/socket_io.hpp" // print_endpoint
#include "libtorrent/aux_/http_parser.hpp"
#include "broadcast_socket.hpp"
#include "test.hpp"
#include "setup_transfer.hpp"
#include "libtorrent/aux_/path.hpp"
#include <algorithm>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>

using namespace lt;
using namespace std::string_literals;
using namespace std::chrono_literals;

using lt::portmap_protocol;

namespace {

std::unique_ptr<broadcast_socket> sock;
int g_port = 0;
std::string g_local_address;

#ifndef TORRENT_DISABLE_LOGGING
std::vector<std::string> g_log;

bool log_contains(char const* needle)
{
	return std::any_of(g_log.begin(), g_log.end(), [&](std::string const& l) {
		return l.find(needle) != std::string::npos;
	});
}
#endif

char const* soap_add_response[] = {
	"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
	"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
	"<s:Body><u:AddPortMapping xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:1\">"
	"</u:AddPortMapping></s:Body></s:Envelope>",
	"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
	"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
	"<s:Body><u:AddPortMapping xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:2\">"
	"</u:AddPortMapping></s:Body></s:Envelope>"};

char const* soap_delete_response[] = {
	"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
	"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
	"<s:Body><u:DeletePortMapping xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:1\">"
	"</u:DeletePortMapping></s:Body></s:Envelope>",
	"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
	"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
	"<s:Body><u:DeletePortMapping xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:2\">"
	"</u:DeletePortMapping></s:Body></s:Envelope>"};

void incoming_msearch(udp::endpoint const& from, span<char const> buffer)
{
	aux::http_parser p;
	bool error = false;
	p.incoming(buffer, error);
	if (error || !p.header_finished())
	{
		std::cout << "*** malformed HTTP from "
			<< aux::print_endpoint(from) << std::endl;
		return;
	}

	if (p.method() != "m-search") return;

	std::cout << "< incoming m-search from " << from << std::endl;

	char const msg[] = "HTTP/1.1 200 OK\r\n"
					   "ST:upnp:rootdevice\r\n"
					   "USN:uuid:000f-66d6-7296000099dc::upnp:rootdevice\r\n"
					   "Location: http://%s:%d/upnp.xml\r\n"
					   "Server: Custom/1.0 UPnP/1.0 Proc/Ver\r\n"
					   "EXT:\r\n"
					   "Cache-Control:max-age=180\r\n"
					   "DATE: Fri, 02 Jan 1970 08:10:38 GMT\r\n\r\n";

	TORRENT_ASSERT(g_port != 0);
	TORRENT_ASSERT(!g_local_address.empty());
	char buf[sizeof(msg) + 64];
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
	int const len = std::snprintf(buf, sizeof(buf), msg, g_local_address.c_str(), g_port);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
	error_code ec;
	sock->send_to(buf, len, from, ec);

	std::cout << "> sending response to " << aux::print_endpoint(from) << std::endl;

	if (ec) std::cout << "*** error sending " << ec.message() << std::endl;
}

struct callback_info
{
	port_mapping_t mapping;
	int port;
	error_code ec;
	bool operator==(callback_info const& e)
	{ return mapping == e.mapping && port == e.port && !ec == !e.ec; }
};

std::list<callback_info> callbacks;

	struct upnp_callback final : aux::portmap_callback
	{
		void on_port_mapping(port_mapping_t const mapping
			, address const& ip, int port
			, portmap_protocol const protocol, error_code const& err
			, portmap_transport, aux::listen_socket_handle const&) override
		{
			callback_info info = {mapping, port, err};
			callbacks.push_back(info);
			std::cout << "mapping: " << static_cast<int>(mapping)
				<< ", port: " << port << ", IP: " << ip
				<< ", proto: " << static_cast<int>(protocol)
				<< ", error: \"" << err.message() << "\"\n";
		}
	#ifndef TORRENT_DISABLE_LOGGING
		bool should_log_portmap(portmap_transport) const override
		{
			return true;
		}

		void log_portmap(portmap_transport, char const* msg
			, aux::listen_socket_handle const&) const override
		{
			std::cout << "UPnP: " << msg << std::endl;
			g_log.emplace_back(msg);
			//TODO: store the log and verify that some key messages are there
		}
	#endif
	};

aux::ip_interface pick_upnp_interface()
{
	lt::io_context ios;
	error_code ec;
	auto const routes = aux::enum_routes(ios, ec);
	if (ec)
	{
		std::cerr << "failed to enumerate routes: " << ec.message() << '\n';
		TEST_CHECK(false);
		return {};
	}
	auto const ifs = aux::enum_net_interfaces(ios, ec);
	if (ec)
	{
		std::cerr << "failed to enumerate network interfaces: " << ec.message() << '\n';
		TEST_CHECK(false);
		return {};
	}
	int idx = 0;
	for (auto const& face : ifs)
	{
		if (!face.interface_address.is_v4()) continue;
		std::cout << " - " << idx
			<< ' ' << face.interface_address.to_string()
			<< ' ' << int(static_cast<std::uint8_t>(face.state))
			<< ' ' << static_cast<std::uint32_t>(face.flags)
			<< ' ' << face.name << '\n';
		++idx;
	}

	std::printf("%-17s%-17s%s\n", "destination", "network", "interface");
	for (auto const& r : routes)
	{
		if (!r.destination.is_v4()) continue;
		std::printf("%-17s%-17s%s\n"
			, r.destination.to_string().c_str()
			, r.netmask.to_string().c_str()
			, r.name);
	}

	auto const iface = std::find_if(ifs.begin(), ifs.end(), [&](aux::ip_interface const& face)
		{
			if (!face.interface_address.is_v4()) return false;
			if (!(face.flags & aux::if_flags::up)) return false;
			if (!(face.flags & aux::if_flags::multicast)) return false;
			if (face.state != aux::if_state::up && face.state != aux::if_state::unknown) return false;

			auto const route = std::find_if(routes.begin(), routes.end(), [&](aux::ip_route const& r)
			{
				if (!r.destination.is_v4()) return false;
				if (string_view(face.name) != r.name) return false;
				return aux::match_addr_mask(make_address_v4("239.255.255.250")
					, r.destination.to_v4()
					, r.netmask);
			});
			if (route == routes.end()) return false;
			return true;
		});

	if (iface == ifs.end())
	{
		std::cerr << "could not find an IPv4 interface to run UPnP test over!\n";
		TEST_CHECK(false);
		return {};
	}
	std::cout << "starting upnp on: " << iface->interface_address.to_string() << ' ' << iface->name << '\n';
	return *iface;
}

void run_upnp_test(char const* root_filename, char const* control_name, int igd_version)
{
	// advertise the fake device on a real interface, not loopback: upnp.cpp's
	// SSRF check rejects loopback/link-local/multicast hosts. web_server.py
	// binds INADDR_ANY, so it answers on that address too.
	auto const ipf = pick_upnp_interface();
	g_local_address = ipf.interface_address.to_string();

	g_port = start_web_server();

	std::vector<char> buf;
	error_code ec;
	load_file(root_filename, buf, ec);
	buf.push_back(0);

	FILE* xml_file = fopen("upnp.xml", "w+");
	if (xml_file == nullptr)
	{
		std::printf("failed to open file 'upnp.xml': %s\n", strerror(errno));
		TEST_CHECK(false);
		stop_web_server();
		return;
	}
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
	std::fprintf(xml_file, &buf[0], g_local_address.c_str(), g_port);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
	fclose(xml_file);

	std::ofstream xml(control_name, std::ios::trunc);
	xml.write(soap_add_response[igd_version-1], sizeof(soap_add_response[igd_version-1])-1);
	xml.close();

	sock = std::make_unique<broadcast_socket>(uep("239.255.255.250", 1900));

	lt::io_context ios;
	aux::session_settings sett;

	sock->open(&incoming_msearch, ios, ec);

	upnp_callback cb;
	auto upnp_handler = std::make_shared<upnp>(ios, sett, cb
		, ipf.interface_address.to_v4(), ipf.netmask.to_v4(), ipf.name, aux::listen_socket_handle());
	upnp_handler->start();

	for (int i = 0; i < 20; ++i)
	{
		ios.restart();
		ios.run_for(lt::milliseconds(100));
		if (!upnp_handler->router_model().empty()) break;
	}

	std::cout << "router: " << upnp_handler->router_model() << std::endl;
	TEST_CHECK(!upnp_handler->router_model().empty());

	// the internal-client endpoint becomes the source address upnp.cpp binds
	// the outgoing AddPortMapping connection to (see bind_info_t in
	// upnp::create_port_mapping); it must be reachable from the control URL's
	// host, which is now a real interface address rather than loopback.
	auto const mapping1 = upnp_handler->add_mapping(
		portmap_protocol::tcp, 500, tcp::endpoint(ipf.interface_address.to_v4(), 500), "");
	auto const mapping2 = upnp_handler->add_mapping(
		portmap_protocol::udp, 501, tcp::endpoint(ipf.interface_address.to_v4(), 501), "");

	for (int i = 0; i < 40; ++i)
	{
		ios.restart();
		ios.run_for(lt::milliseconds(100));
		if (callbacks.size() >= 2) break;
	}

	callback_info expected1 = {mapping1, 500, error_code()};
	callback_info expected2 = {mapping2, 501, error_code()};
	TEST_EQUAL(std::count(callbacks.begin(), callbacks.end(), expected1), 1);
	TEST_EQUAL(std::count(callbacks.begin(), callbacks.end(), expected2), 1);

	xml.open(control_name, std::ios::trunc);
	xml.write(soap_delete_response[igd_version-1], sizeof(soap_delete_response[igd_version-1])-1);
	xml.close();

	upnp_handler->close();
	sock->close();

	for (int i = 0; i < 40; ++i)
	{
		ios.restart();
		ios.run_for(lt::milliseconds(100));
		if (callbacks.size() >= 4) break;
	}

	// there should have been two DeleteMapping calls
	TEST_EQUAL(callbacks.size(), 4);

	stop_web_server();

	callbacks.clear();

	sock.reset();
}

#ifndef TORRENT_DISABLE_LOGGING
// a null location_host or control_host means the interface address. A real
// IGD on the network may answer our search too, so no mappings are added and
// only log lines naming the fake device are checked.
void run_rejected_device_test(char const* location_host,
	char const* location_path,
	char const* control_host,
	std::string (*expected_log)())
{
	auto const ipf = pick_upnp_interface();
	g_local_address = ipf.interface_address.to_string();
	g_log.clear();

	g_port = start_web_server();

	std::vector<char> buf;
	error_code ec;
	load_file(combine_path("..", "root1.xml"), buf, ec);
	buf.push_back(0);

	FILE* xml_file = fopen("upnp.xml", "w+");
	TEST_CHECK(xml_file != nullptr);
	if (xml_file == nullptr)
	{
		stop_web_server();
		return;
	}
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
	std::fprintf(xml_file, &buf[0], control_host ? control_host : g_local_address.c_str(), g_port);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
	fclose(xml_file);

	lt::io_context ios;
	aux::session_settings sett;

	upnp_callback cb;
	auto upnp_handler = std::make_shared<upnp>(ios,
		sett,
		cb,
		ipf.interface_address.to_v4(),
		ipf.netmask.to_v4(),
		ipf.name,
		aux::listen_socket_handle());
	upnp_handler->start();

	std::string const reply = "HTTP/1.1 200 OK\r\n"
							  "ST:upnp:rootdevice\r\n"
							  "USN:uuid:000f-66d6-7296000099dc::upnp:rootdevice\r\n"
							  "Location: http://"s
		+ (location_host ? location_host : g_local_address) + ":" + std::to_string(g_port)
		+ location_path + "\r\n\r\n";

	udp::socket attacker(ios);
	attacker.open(udp::v4(), ec);
	TEST_CHECK(!ec);
	attacker.send_to(boost::asio::buffer(reply), udp::endpoint(ipf.interface_address, 1900), 0, ec);
	TEST_CHECK(!ec);

	std::string const expected = expected_log();
	for (int i = 0; i < 30; ++i)
	{
		ios.restart();
		ios.run_for(100ms);
		if (log_contains(expected.c_str()))
			break;
	}
	TEST_CHECK(log_contains(expected.c_str()));

	upnp_handler->close();
	attacker.close();
	ios.restart();
	ios.run_for(100ms);

	stop_web_server();
}
#endif

} // anonymous namespace

TORRENT_TEST(upnp_wipconn)
{
	run_upnp_test(combine_path("..", "root1.xml").c_str(), "wipconn", 1);
}

TORRENT_TEST(upnp_wanipconnection)
{
	run_upnp_test(combine_path("..", "root2.xml").c_str(), "WANIPConnection", 1);
}

TORRENT_TEST(upnp_wanipconnection2)
{
	run_upnp_test(combine_path("..", "root3.xml").c_str(), "WANIPConnection", 2);
}

#ifndef TORRENT_DISABLE_LOGGING
TORRENT_TEST(upnp_location_hostname)
{
	run_rejected_device_test(
		"localhost", "/upnp.xml", nullptr, [] { return "with invalid address: localhost"s; });
	TEST_CHECK(!log_contains("connecting to: http://localhost"));
}

// an IPv4-mapped IPv6 literal reaches the IPv4 address it embeds, so this is
// the loopback address spelled as IPv6
TORRENT_TEST(upnp_location_v4_mapped_loopback)
{
	run_rejected_device_test("[::ffff:127.0.0.1]", "/upnp.xml", nullptr, [] {
		return "with invalid address: ::ffff:127.0.0.1"s;
	});
	TEST_CHECK(!log_contains("connecting to: http://[::ffff:127.0.0.1]"));
}

TORRENT_TEST(upnp_control_url_hostname)
{
	run_rejected_device_test(nullptr, "/upnp.xml", "localhost", [] {
		return "ignoring control URL 'http://localhost:" + std::to_string(g_port) + "/wipconn'";
	});
}

TORRENT_TEST(upnp_description_redirect)
{
	run_rejected_device_test(nullptr, "/redirect_upnp", nullptr, [] {
		return "error while fetching control url from: http://" + g_local_address + ":"
			+ std::to_string(g_port) + "/redirect_upnp";
	});
}
#endif

TORRENT_TEST(upnp_max_mappings)
{
	lt::io_context ios;

	// pick an appropriate interface to run this test on
	auto const ipf = pick_upnp_interface();
	aux::session_settings sett;

	upnp_callback cb;
	auto upnp_handler = std::make_shared<upnp>(ios, sett, cb
		, ipf.interface_address.to_v4(), ipf.netmask.to_v4(), ipf.name, aux::listen_socket_handle());

	for (int i = 0; i < 50; ++i)
	{
		auto const mapping = upnp_handler->add_mapping(portmap_protocol::tcp
			, 500 + i, ep("127.0.0.1", 500 + i), "");

		TEST_CHECK(mapping != port_mapping_t{-1});
	}

	auto const mapping =
		upnp_handler->add_mapping(portmap_protocol::tcp, 550, ep("127.0.0.1", 550), "");
	TEST_EQUAL(mapping, port_mapping_t{-1});

	// The precondition assert fires for the negative mapping in assert builds.
#if !TORRENT_USE_ASSERTS
	upnp_handler->delete_mapping(mapping);
#endif
	upnp_handler->delete_mapping(port_mapping_t{100});
}

TORRENT_TEST(upnp_content_type)
{
	TEST_CHECK(aux::is_upnp_xml_content_type("text/xml"));
	TEST_CHECK(aux::is_upnp_xml_content_type("Text/XML"));
	TEST_CHECK(aux::is_upnp_xml_content_type(" text/xml; charset=\"utf-8\""));
	TEST_CHECK(aux::is_upnp_xml_content_type("application/soap+xml; charset=utf-8"));
	TEST_CHECK(aux::is_upnp_xml_content_type("application/xml"));
	TEST_CHECK(aux::is_upnp_xml_content_type("text/soap+xml"));

	TEST_CHECK(!aux::is_upnp_xml_content_type("text/html;charset=utf-8"));
	TEST_CHECK(!aux::is_upnp_xml_content_type("x-text/xml"));
	TEST_CHECK(!aux::is_upnp_xml_content_type("application/json"));
}
