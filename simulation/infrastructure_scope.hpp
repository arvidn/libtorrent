/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef INFRASTRUCTURE_SCOPE_HPP_INCLUDED
#define INFRASTRUCTURE_SCOPE_HPP_INCLUDED

// marks allocations as made by the simulated environment (servers, proxies,
// bridges) rather than the code under test. Tests injecting allocation
// failures exempt them, so every injected failure exercises libtorrent.
// Server handlers hold one for their whole duration, which also covers the
// libsimulator calls they make
struct infrastructure_scope
{
	infrastructure_scope() noexcept { ++m_depth; }
	~infrastructure_scope() { --m_depth; }
	infrastructure_scope(infrastructure_scope const&) = delete;
	infrastructure_scope& operator=(infrastructure_scope const&) = delete;

	static bool active() noexcept { return m_depth > 0; }

private:
	// disk I/O threads allocate concurrently with the simulation thread, and
	// must not observe its scope
	static inline thread_local int m_depth = 0;
};

#endif
