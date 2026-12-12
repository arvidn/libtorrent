/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_SYSTEM_ROOT_CERTS_HPP_INCLUDED
#define TORRENT_SYSTEM_ROOT_CERTS_HPP_INCLUDED

#include "libtorrent/config.hpp"

#if TORRENT_USE_SSL && !defined TORRENT_BUILD_SIMULATOR

#include "libtorrent/aux_/ssl.hpp"

namespace libtorrent::aux {

struct alert_manager;

// loads the operating system's trusted root certificates into the context's
// verification store, and posts a ca_cert_alert for each one
void load_system_root_certs(ssl::context& ssl_context, alert_manager& alerts);

}

#endif
#endif
