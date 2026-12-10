/*

Copyright (c) 2014, 2017, 2020-2021, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "test.hpp" // for EXPORT
#include "libtorrent/address.hpp"

#include <string>

// returns the port the udp tracker is running on. If failure is not empty,
// the tracker responds to announces with an error carrying that message
int EXPORT start_udp_tracker(lt::address iface = lt::address_v4::any(), std::string failure = {});

// the number of udp tracker announces received
int EXPORT num_udp_announces();

void EXPORT stop_udp_tracker();

