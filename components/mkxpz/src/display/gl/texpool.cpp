/*
** texpool.cpp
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

#include "texpool.h"
#include "exception.h"
#include "sharedstate.h"
#include "glstate.h"
#include "boost-hash.h"
#include "debugwriter.h"

#include <list>
#include <utility>
#include <assert.h>
#include <string.h>

typedef std::pair<uint16_t, uint16_t> Size;

static uint32_t byteCount(Size &s)
{
	return s.first * s.second * 4;
}

struct CacheNode
{
	TEXFBO obj;
	std::list<TEXFBO>::iterator prioIter;

	/* Runa patch #67 (RUNA-453): the frame this object was released on. */
	uint32_t frame;

	CacheNode() : frame(0) {}

	bool operator==(const CacheNode &o) const
	{
		return obj == o.obj;
	}
};

typedef std::list<CacheNode> CNodeList;

struct TexPoolPrivate
{
	/* Contains all cached TexFBOs, grouped by size */
	BoostHash<Size, CNodeList> poolHash;

	/* Contains all cached TexFBOs, sorted by release time */
	std::list<TEXFBO> priorityQueue;

	/* Maximal allowed cache memory */
	const uint32_t maxMemSize;

	/* Current amound of memory consumed by the cache */
	uint32_t memSize;

	/* Current amount of TexFBOs cached */
	uint16_t objCount;

	/* Has this pool been disabled? */
	bool disabled;

	/* Runa patch #67 (RUNA-453): current frame, bumped by nextFrame(). */
	uint32_t curFrame;

	TexPoolPrivate(uint32_t maxMemSize)
	    : maxMemSize(maxMemSize),
	      memSize(0),
	      objCount(0),
	      disabled(false),
	      curFrame(0)
	{}
};

TexPool::TexPool(uint32_t maxMemSize)
{
	p = new TexPoolPrivate(maxMemSize);
}

TexPool::~TexPool()
{
	std::list<TEXFBO>::iterator iter;

	for (iter = p->priorityQueue.begin();
	     iter != p->priorityQueue.end();
	     ++iter)
	{
		TEXFBO obj = *iter;
		TEXFBO::fini(obj);
		--p->objCount;
	}

	assert(p->objCount == 0);

	delete p;
}

TEXFBO TexPool::request(int width, int height)
{
	CacheNode cnode;
	Size size(width, height);

	/* See if we can statisfy request from cache */
	CNodeList &bucket = p->poolHash[size];

	/* Runa patch #67 (RUNA-453). The bucket is LIFO -- upstream takes
	 * back(), which is the MOST RECENTLY released texture. That is the worst
	 * possible choice when a caller's idiom is "load, blit, dispose" in a
	 * loop over same-sized images: every iteration gets the very texture the
	 * previous blit is still sourcing from, and uploads over it.
	 *
	 * One game's Summary screen does exactly that -- pbDrawImagePositions
	 * loads each 64x28 move-type badge, blits it into the overlay and disposes
	 * it immediately -- and every badge came out showing the LAST icon loaded.
	 * Proven not to be a data or path fault: a probe logged four distinct paths
	 * loading four distinct, correct images (RUNA-452), so the divergence is
	 * purely this recycling.
	 *
	 * Note the pool never DELETES, so GL's "a deleted object stays alive until
	 * commands referencing it complete" guarantee never applies here: the same
	 * live texture object is reused and overwritten.
	 *
	 * So skip any texture released during the current frame and fall through to
	 * allocating a fresh one. Costs one extra texture per distinct size per
	 * frame in that pattern (four 7KB textures for the case above) and nothing
	 * at all for the normal case, where the pool is drawn from on a later
	 * frame than the release. */
	if (!bucket.empty())
	{
		CNodeList::iterator iter = bucket.end();
		bool found = false;

		while (iter != bucket.begin())
		{
			--iter;

			if (iter->frame != p->curFrame)
			{
				found = true;
				break;
			}
		}

		if (found)
		{
			cnode = *iter;
			bucket.erase(iter);

			p->priorityQueue.erase(cnode.prioIter);

			p->memSize -= byteCount(size);
			--p->objCount;

//			Debug() << "TexPool: <?+> (" << width << height << ")";

			return cnode.obj;
		}
	}

	int maxSize = glState.caps.maxTexSize;
	if (width > maxSize || height > maxSize)
		throw Exception(Exception::MKXPError,
		                "Texture dimensions [%d, %d] exceed hardware capabilities",
		                width, height);

	/* Nope, create it instead */
	TEXFBO::init(cnode.obj);
	TEXFBO::allocEmpty(cnode.obj, width, height);
	TEXFBO::linkFBO(cnode.obj);

//	Debug() << "TexPool: <?-> (" << width << height << ")";

	return cnode.obj;
}

void TexPool::release(TEXFBO &obj)
{
	if (obj.tex == TEX::ID(0) || obj.fbo == FBO::ID(0))
	{
		TEXFBO::fini(obj);
		return;
	}

	if (p->disabled)
	{
		/* If we're disabled, delete without caching */
//		Debug() << "TexPool: <!#> (" << obj.width << obj.height << ")";
		TEXFBO::fini(obj);
		return;
	}

	Size size(obj.width, obj.height);

	uint32_t newMemSize = p->memSize + byteCount(size);

	/* If caching this object would spill over the allowed memory budget,
	 * delete least used objects until we're good again */
	while (newMemSize > p->maxMemSize)
	{
		if (p->objCount == 0)
			break;

//		Debug() << "TexPool: <!~> Size:" << p->memSize;

		/* Retrieve object with lowest priority for deletion */
		CacheNode last;
		last.obj = p->priorityQueue.back();
		Size removedSize(last.obj.width, last.obj.height);

		CNodeList &bucket = p->poolHash[removedSize];

		std::list<CacheNode>::iterator toRemove =
		        std::find(bucket.begin(), bucket.end(), last);
		assert(toRemove != bucket.end());
		bucket.erase(toRemove);

		p->priorityQueue.pop_back();

		TEXFBO::fini(last.obj);

		newMemSize -= byteCount(removedSize);
		--p->objCount;

//		Debug() << "TexPool: <!-> (" << last.obj.width << last.obj.height << ")";
	}

	p->memSize = newMemSize;

	/* Runa patch #87 (RUNA-807): a lores bitmap's TEXFBO carries
	 * `selfHires`, a pointer into its companion Bitmap, which is deleted
	 * with it. Kept here, the next Bitmap(w, h) of this size inherited the
	 * dangling pointer: since patch #84 such a bitmap has no companion of its
	 * own to overwrite it, so ensureHires' first copy read it as the source
	 * scale and lost what was drawn before the first text (one game's
	 * item popup bar and icon, from the second popup on). A pooled texture
	 * belongs to no bitmap. TEXFBO equality is tex+fbo only, so the queue
	 * and bucket lookups below are unaffected. */
	TEXFBO pooled = obj;
	pooled.selfHires = nullptr;

	/* Retain object */
	p->priorityQueue.push_front(pooled);
	CacheNode cnode;
	cnode.obj = pooled;
	cnode.prioIter = p->priorityQueue.begin();
	/* Runa patch #67 (RUNA-453) */
	cnode.frame = p->curFrame;
	CNodeList &bucket = p->poolHash[size];
	bucket.push_back(cnode);

	++p->objCount;

//	Debug() << "TexPool: <!+> (" << obj.width << obj.height << ") Current size:" << p->memSize;
}

void TexPool::disable()
{
	p->disabled = true;
}

/* Runa patch #67 (RUNA-453) */
void TexPool::nextFrame()
{
	++p->curFrame;
}


