/*

Copyright (c) 2023, 2026, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_CF_REF_HPP_INCLUDED
#define TORRENT_CF_REF_HPP_INCLUDED

#ifdef __APPLE__

#include <cstddef>
#include <CoreFoundation/CoreFoundation.h>

namespace libtorrent::aux {

template <typename T>
void CFRefRetain(T h)
{
	CFRetain(h);
}
template <typename T>
void CFRefRelease(T h)
{
	CFRelease(h);
}

// owning handle to a CoreFoundation (or similarly reference counted) object
template <typename T, void (*Retain)(T) = CFRefRetain<T>, void (*Release)(T) = CFRefRelease<T>>
struct CFRef
{
	CFRef() = default;
	explicit CFRef(T h)
		: m_h(h)
	{} // take ownership
	~CFRef() { release(); }

	CFRef(CFRef&& rhs) noexcept
		: m_h(rhs.m_h)
	{
		rhs.m_h = nullptr;
	}
	CFRef& operator=(CFRef&& rhs) & noexcept
	{
		if (m_h == rhs.m_h)
			return *this;
		release();
		m_h = rhs.m_h;
		rhs.m_h = nullptr;
		return *this;
	}

	CFRef(CFRef const& rhs)
		: m_h(rhs.m_h)
	{
		retain();
	}
	CFRef& operator=(CFRef const& rhs) &
	{
		if (m_h == rhs.m_h)
			return *this;
		release();
		m_h = rhs.m_h;
		retain();
		return *this;
	}

	CFRef& operator=(std::nullptr_t) &
	{
		release();
		return *this;
	}

	T get() const { return m_h; }
	explicit operator bool() const { return m_h != nullptr; }

private:
	T m_h = nullptr; // handle

	void retain()
	{
		if (m_h != nullptr)
			Retain(m_h);
	}
	void release()
	{
		if (m_h != nullptr)
			Release(m_h);
		m_h = nullptr;
	}
};

}

#endif // __APPLE__

#endif
