/*
** boost-hash.h
**
** This file is part of mkxp.
**
** Copyright (C) 2013 - 2021 Amaryllis Kulla <ancurio@mapleshrine.eu>
**
** mkxp is free software: you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation, either version 2 of the License, or
** (at your option) any later version.
**
** mkxp is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef BOOSTHASH_H
#define BOOSTHASH_H


// Runa: M3 (XP perf audit 2026-07-23) -- see patch #36 in build-mkxpz.sh
// for why this is now unordered_map/unordered_set despite the original
// comment above (kept for history: "unordered can't handle pair
// apparently" -- true only of std::hash itself, not a real limitation
// once RunaPairHash below supplies pair support).
#include <unordered_map>
#include <unordered_set>
#include <functional>

#include <utility>

/* Wrappers around the boost unordered template classes,
 * exposing an interface similar to Qt's QHash/QSet */

// Runa: generic hasher covering both plain hashable keys (delegates to
// std::hash<T>) and std::pair<A, B> keys (a boost::hash_combine-style
// mix of each element's own hash) -- a template we own, not a
// std::hash<std::pair<...>> partial specialization, to avoid the
// reserved-namespace issue of specializing a standard library template
// for non-user-defined type arguments.
template<typename T>
struct RunaPairHash
{
	inline size_t operator()(const T &v) const noexcept
	{
		return std::hash<T>{}(v);
	}
};

template<typename A, typename B>
struct RunaPairHash<std::pair<A, B> >
{
	inline size_t operator()(const std::pair<A, B> &p) const noexcept
	{
		size_t h1 = RunaPairHash<A>{}(p.first);
		size_t h2 = RunaPairHash<B>{}(p.second);
		return h1 ^ (h2 + 0x9e3779b9u + (h1 << 6) + (h1 >> 2));
	}
};

template<typename K, typename V>
class BoostHash
{
private:
    std::unordered_map<K, V, RunaPairHash<K> > p = {};

public:
	typedef typename std::unordered_map<K, V, RunaPairHash<K> >::const_iterator const_iterator;

	inline bool contains(const K &key) const
	{
		const_iterator iter = p.find(key);

		return (iter != p.cend());
	}

	inline void insert(const K &key, const V &value)
	{
        p[key] = value;
        //p.insert(std::pair<K, V>(key, value));
	}

	inline void remove(const K &key)
	{
		p.erase(key);
	}

	inline const V value(const K &key) const
	{
		const_iterator iter = p.find(key);

		if (iter == p.cend())
			return V();

		return iter->second;
	}

	/* Runa: single-lookup accessor -- see patch #32 in build-mkxpz.sh.
	 * Returns a pointer into the map's own storage (nullptr if absent)
	 * instead of the two separate contains()+operator[] lookups a
	 * caller would otherwise need, and unlike value() above, never
	 * returns a dangling pointer into a destroyed temporary. */
	inline const V *find_ptr(const K &key) const
	{
		const_iterator iter = p.find(key);

		if (iter == p.cend())
			return 0;

		return &iter->second;
	}

	inline const V value(const K &key, const V &defaultValue) const
	{
		const_iterator iter = p.find(key);

		if (iter == p.cend())
			return defaultValue;

		return iter->second;
	}

	inline V &operator[](const K &key)
	{
		return p[key];
	}

	inline const_iterator cbegin() const
	{
		return p.cbegin();
	}

	inline const_iterator cend() const
	{
		return p.cend();
	}
    
    inline void clear()
    {
        p.clear();
    }
};

template<typename K>
class BoostSet
{
private:
	std::unordered_set<K, RunaPairHash<K> > p;

public:
	typedef typename std::unordered_set<K, RunaPairHash<K> >::const_iterator const_iterator;

	inline bool contains(const K &key)
	{
		const_iterator iter = p.find(key);

		return (iter != p.cend());
	}

	inline void insert(const K &key)
	{
		p.insert(key);
	}

	inline void remove(const K &key)
	{
		p.erase(key);
	}

	inline const_iterator cbegin() const
	{
		return p.cbegin();
	}

	inline const_iterator cend() const
	{
		return p.cend();
	}
};

#endif // BOOSTHASH_H
