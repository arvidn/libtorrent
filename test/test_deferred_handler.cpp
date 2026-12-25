/*

Copyright (c) 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/deferred_handler.hpp"
#include "libtorrent/io_context.hpp"
#include "test.hpp"

#include <memory>

namespace {

struct allocating_handler
{
	using allocator_type = std::allocator<char>;
	allocator_type get_allocator() const noexcept { return {}; }

	void operator()() const { ++*calls; }

	int* calls = nullptr;
};

}

TORRENT_TEST(deferred_handler_coalesce)
{
	lt::io_context ios;
	lt::aux::deferred_handler d;
	int calls = 0;

	d.post_deferred(ios, [&] { ++calls; });
	d.post_deferred(ios, [&] { calls += 100; });
	TEST_EQUAL(calls, 0);

	ios.run();
	TEST_EQUAL(calls, 1);
}

TORRENT_TEST(deferred_handler_post_after_run)
{
	lt::io_context ios;
	lt::aux::deferred_handler d;
	int calls = 0;

	d.post_deferred(ios, [&] { ++calls; });
	ios.run();
	TEST_EQUAL(calls, 1);

	ios.restart();
	d.post_deferred(ios, [&] { ++calls; });
	ios.run();
	TEST_EQUAL(calls, 2);
}

TORRENT_TEST(deferred_handler_post_from_handler)
{
	lt::io_context ios;
	lt::aux::deferred_handler d;
	int calls = 0;

	d.post_deferred(ios, [&] {
		++calls;
		d.post_deferred(ios, [&] { ++calls; });
	});
	ios.run();
	TEST_EQUAL(calls, 2);
}

TORRENT_TEST(deferred_handler_allocating_handler)
{
	lt::io_context ios;
	lt::aux::deferred_handler d;
	int calls = 0;

	d.post_deferred(ios, allocating_handler{&calls});
	d.post_deferred(ios, allocating_handler{&calls});
	ios.run();
	TEST_EQUAL(calls, 1);

	ios.restart();
	d.post_deferred(ios, allocating_handler{&calls});
	ios.run();
	TEST_EQUAL(calls, 2);
}

TORRENT_TEST(deferred_handler_allocating_handler_lvalue)
{
	lt::io_context ios;
	lt::aux::deferred_handler d;
	int calls = 0;

	allocating_handler h{&calls};
	d.post_deferred(ios, h);
	ios.run();
	TEST_EQUAL(calls, 1);

	ios.restart();
	allocating_handler const ch{&calls};
	d.post_deferred(ios, ch);
	ios.run();
	TEST_EQUAL(calls, 2);
}
