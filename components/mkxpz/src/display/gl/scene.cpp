/*
** scene.cpp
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

#include "scene.h"
#include "sharedstate.h"

Scene::Scene()
{}

Scene::~Scene()
{
	/* Ensure elements don't unlink from a destructed Scene */
	IntruListLink<SceneElement> *iter;

	for (iter = elements.begin(); iter != elements.end(); iter = iter->next)
	{
		iter->data->scene = 0;
	}
}

void Scene::insert(SceneElement &element)
{
	IntruListLink<SceneElement> *iter;

	for (iter = elements.begin(); iter != elements.end(); iter = iter->next)
	{
		SceneElement *e = iter->data;

		if (element < *e)
		{
			elements.insertBefore(element.link, *iter);
			return;
		}
	}

	elements.append(element.link);
}

void Scene::insertAfter(SceneElement &element, SceneElement &after)
{
	IntruListLink<SceneElement> *iter;

	for (iter = &after.link; iter != elements.end(); iter = iter->next)
	{
		SceneElement *e = iter->data;

		if (element < *e)
		{
			elements.insertBefore(element.link, *iter);
			return;
		}
	}

	elements.append(element.link);
}

/* Runa: H1 part 2 (xp-performance-audit-2026-07-23.md) -- swaps two
 * adjacent list nodes in place (O(1), no allocation, doesn't touch
 * IntruList::size since node count is unchanged). Precondition: `a`
 * immediately precedes `b` (a.next == &b, b.prev == &a). Result: `b`
 * immediately precedes `a`. */
static void swapAdjacent(IntruListLink<SceneElement> &a, IntruListLink<SceneElement> &b)
{
	IntruListLink<SceneElement> *before = a.prev;
	IntruListLink<SceneElement> *after = b.next;

	before->next = &b;
	b.prev = before;
	b.next = &a;
	a.prev = &b;
	a.next = after;
	after->prev = &a;
}

void Scene::reinsert(SceneElement &element)
{
	/* Runa: H1 part 2 (xp-performance-audit-2026-07-23.md) -- localized
	 * bidirectional walk instead of remove()-then-insert()'s O(n)
	 * rescan from the list head. Only `element`'s own sort key just
	 * changed (Z or spriteY) -- every other pair in the list is still
	 * correctly ordered relative to each other -- so there's exactly
	 * one misplaced element, and walking outward from its current spot,
	 * swapping past out-of-order neighbors, reaches the correct
	 * position in O(1) amortized steps for the common case (a Y/Z
	 * change of a few pixels/frame that doesn't cross another
	 * element's sort key), falling back toward O(n) only when the
	 * position genuinely changes a lot in one step. Produces the exact
	 * same final order as remove()+insert() since operator< is a
	 * strict total order (ties broken by creationStamp, which never
	 * changes), so the fully-sorted result for a given set of keys is
	 * unique. */
	IntruListLink<SceneElement> &link = element.link;

	while (link.prev != elements.end() && element < *link.prev->data)
		swapAdjacent(*link.prev, link);

	while (link.next != elements.end() && *link.next->data < element)
		swapAdjacent(link, *link.next);
}

void Scene::notifyGeometryChange()
{
	IntruListLink<SceneElement> *iter;

	for (iter = elements.begin(); iter != elements.end(); iter = iter->next)
	{
		iter->data->onGeometryChange(geometry);
	}
}

void Scene::composite()
{
	IntruListLink<SceneElement> *iter;

	for (iter = elements.begin(); iter != elements.end(); iter = iter->next)
	{
		SceneElement *e = iter->data;

		/* Runa: P3 (XP runtime audit 2026-07-23) -- skip elements whose
		 * own bounds don't overlap their scene's viewport, instead of
		 * paying draw()'s per-call overhead (and, for types with no
		 * internal early-out, its full GL work) for every instantiated
		 * element regardless of visible count -- see patch #44 in
		 * build-mkxpz.sh.
		 *
		 * Runa: disabled for RGSS3/VX Ace (Super Danganronpa Another 2
		 * investigation -- black title background / black CGs, full-screen
		 * Sprite/Sprite_Picture content never drawn despite valid Bitmap).
		 * This hook (patch #44) and Sprite's own check (patch #47) were
		 * only ever validated against XP-engine Essentials games
		 * (three of them); patch #47 itself already had one over-culling
		 * bug caught in code review before shipping, and no RGSS3 title had
		 * exercised this path before. Falling back to the pre-patch-#44
		 * "always visible" behavior for RGSS3 trades a bounded, small perf
		 * regression (VX Ace maps are typically less sprite-dense than the
		 * XP overworld maps this was tuned for) for correctness until the
		 * exact edge case is confirmed and fixed forward. */
		if (e->visible && (rgssVer == 3 || e->isVisibleInViewport()))
			e->draw();
	}
}


SceneElement::SceneElement(Scene &scene, int z, int spriteY)
    : link(this),
      creationStamp(shState->genTimeStamp()),
      z(z),
      visible(true),
      scene(&scene),
      spriteY(spriteY)
{
	scene.insert(*this);
}

SceneElement::~SceneElement()
{
	unlink();
}

void SceneElement::setScene(Scene &scene)
{
	unlink();

	this->scene = &scene;

	scene.insert(*this);

	onGeometryChange(scene.getGeometry());
}

int SceneElement::getZ() const
{
	aboutToAccess();

	return z;
}

void SceneElement::setZ(int value)
{
	aboutToAccess();

	if (z == value)
		return;

	z = value;
	scene->reinsert(*this);
}

bool SceneElement::getVisible() const
{
	aboutToAccess();

	return visible;
}

void SceneElement::setVisible(bool value)
{
	aboutToAccess();

	visible = value;
}

bool SceneElement::operator<(const SceneElement &o) const
{
	/* Element draw order is decided by their Z value.
	 * If two Z values are equal, the later created object
	 * has priority */

	if (z <= o.z)
	{
		if (z == o.z)
		{
			if (rgssVer >= 2)
			{
				/* RGSS2: If two sprites' Z values collide,
				 * their Y coordinates decide draw order. Only
				 * on equal Y does the creation time take effect */
				if (spriteY != o.spriteY)
					return (spriteY < o.spriteY);
			}

			return (creationStamp < o.creationStamp);
		}

		return true;
	}

	return false;
}

void SceneElement::setSpriteY(int value)
{
	/* Runa: skip the reinsert if spriteY is unchanged -- see patch #29
	 * in build-mkxpz.sh for why. Mirrors the identical guard setZ
	 * already has just above; without it, every sprite whose Y
	 * genuinely changes every frame (the standard RGSS2+ Y-based
	 * depth-sort idiom) pays a full O(n) scene-graph reinsert per
	 * frame even on the (common) redundant-call case. */
	if (spriteY == value)
		return;

	spriteY = value;
	scene->reinsert(*this);
}

void SceneElement::unlink()
{
	if (scene)
		scene->elements.remove(link);
}
