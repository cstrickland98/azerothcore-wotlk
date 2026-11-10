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

#ifndef _SCRIPT_MGR_MACRO_H_
#define _SCRIPT_MGR_MACRO_H_

#include "ScriptMgr.h"

template<typename ScriptName>
inline Optional<bool> IsValidBoolScript(std::function<bool(ScriptName*)> executeHook)
{
    if (ScriptRegistry<ScriptName>::ScriptPointerList.empty())
        return {};

    ScriptRegistry<ScriptName>::CheckColourPassWholeType("IsValidBoolScript");

    for (auto const& [scriptID, script] : ScriptRegistry<ScriptName>::ScriptPointerList)
    {
        if (executeHook(script))
            return true;
    }

    return false;
}

template<typename ScriptName, class T>
inline T* GetReturnAIScript(std::function<T*(ScriptName*)> executeHook)
{
    if (ScriptRegistry<ScriptName>::ScriptPointerList.empty())
        return nullptr;

    ScriptRegistry<ScriptName>::CheckColourPassWholeType("GetReturnAIScript");

    for (auto const& [scriptID, script] : ScriptRegistry<ScriptName>::ScriptPointerList)
    {
        if (T* scriptAI = executeHook(script))
        {
            return scriptAI;
        }
    }

    return nullptr;
}

template<typename ScriptName>
inline void ExecuteScript(std::function<void(ScriptName*)> executeHook)
{
    if (ScriptRegistry<ScriptName>::ScriptPointerList.empty())
        return;

    ScriptRegistry<ScriptName>::CheckColourPassWholeType("ExecuteScript");

    for (auto const& [scriptID, script] : ScriptRegistry<ScriptName>::ScriptPointerList)
    {
        executeHook(script);
    }
}

inline bool ReturnValidBool(Optional<bool> ret, bool need = false)
{
    return ret && *ret ? need : !need;
}

// Each dispatch first checks, in a colour pass, that the hook is certified to run there
// (ScriptRegistry::CheckColourPassHook)
#define CALL_ENABLED_HOOKS(scriptType, hookType, action) \
    if (!ScriptRegistry<scriptType>::EnabledHooks[hookType].empty()) \
    { \
        ScriptRegistry<scriptType>::CheckColourPassHook(static_cast<std::size_t>(hookType), __FUNCTION__); \
        for (auto const& script : ScriptRegistry<scriptType>::EnabledHooks[hookType]) { action; } \
    }

#define CALL_ENABLED_BOOLEAN_HOOKS(scriptType, hookType, action) \
    if (ScriptRegistry<scriptType>::EnabledHooks[hookType].empty()) \
        return true; \
    ScriptRegistry<scriptType>::CheckColourPassHook(static_cast<std::size_t>(hookType), __FUNCTION__); \
    for (auto const& script : ScriptRegistry<scriptType>::EnabledHooks[hookType]) { if (action) return false; } \
    return true;

#define CALL_ENABLED_BOOLEAN_HOOKS_WITH_DEFAULT_FALSE(scriptType, hookType, action) \
    if (ScriptRegistry<scriptType>::EnabledHooks[hookType].empty()) \
        return false; \
    ScriptRegistry<scriptType>::CheckColourPassHook(static_cast<std::size_t>(hookType), __FUNCTION__); \
    for (auto const& script : ScriptRegistry<scriptType>::EnabledHooks[hookType]) { if (action) return true; } \
    return false;

#endif // _SCRIPT_MGR_MACRO_H_
