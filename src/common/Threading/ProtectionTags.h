/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef ACORE_PROTECTION_TAGS_H
#define ACORE_PROTECTION_TAGS_H

// How a member of a game object, Map or manager stays safe while a map updates on several threads (colour passes),
// written before its declaration: ACORE_OWNER_ONLY std::vector<Foo*> _foos;
// They compile to nothing. mt-check (MT010) accepts a tagged member and requires a tag, Acore::Synchronized<T> or an
// ACORE_ASSERT_OWNED mutator on a new container or object pointer member. See doc/MapThreading.md.

// Changed only by the grid task that may change the object (Acore::MapThreading::CanChange), or outside colour passes;
// other tasks reach it through Map::RunOnOwner
#define ACORE_OWNER_ONLY
// Changed by other tasks too, each under the owning unit's link lock (Unit::GetLinkLock) while its map runs a colour
// pass; outside one the owner's thread uses it without the lock
#define ACORE_LINK_LOCKED
// Changed only on the world thread, outside map updates (MapMgr::AtTickEnd)
#define ACORE_WORLD_THREAD_ONLY
// Changed only outside colour passes: the serial steps of a map update, the end of a pass, or a map on one thread
#define ACORE_SERIAL_ONLY

#endif
