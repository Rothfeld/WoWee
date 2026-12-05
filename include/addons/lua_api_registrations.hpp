// lua_api_registrations.hpp - Forward declarations for per-domain Lua API
// registration functions.  Called from LuaEngine::registerCoreAPI().
// Extracted from lua_engine.cpp as part of §5.1 (Tame LuaEngine).
#pragma once

#include <string>
#include <string_view>
#include <unordered_map>

struct lua_State;

namespace wowee::addons {

void registerUnitLuaAPI(lua_State* L);
void registerSpellLuaAPI(lua_State* L);
void registerInventoryLuaAPI(lua_State* L);
void registerQuestLuaAPI(lua_State* L);
void registerLfgLuaAPI(lua_State* L);
void registerSocketLuaAPI(lua_State* L);
void registerSocialLuaAPI(lua_State* L);
void registerSystemLuaAPI(lua_State* L);

/// Re-apply every CVar restored from disk, now that the services behind them
/// exist. See applyCVarSideEffects.
void applyStoredCVarSideEffects(lua_State* L);

/// Re-apply the sound switches from the cvar store.
///
/// The settings panel owns those switches now, and writing a setting writes
/// the cvar behind it - but nothing was re-reading them, so the switch moved
/// and the sound did not change until something else called SetCVar.
void applySoundCVarSideEffects(lua_State* L);

/// These two switches are off in build 8606 and on in 3.3.5.
inline constexpr const char* guildMemberNotifyDefault(bool tbc) { return tbc ? "0" : "1"; }
inline constexpr const char* showVKeyCastBarDefault(bool tbc) { return tbc ? "0" : "1"; }

/// One CVar's saved value, read straight from the file.
///
/// For the settings that have to be known before the Lua state exists - the
/// shadow map's size is chosen when the per-frame resources are built, which
/// is long before the interface loads. Returns the fallback when the file has
/// no such key, so a fresh install gets the default rather than nothing.
std::string storedCVarValue(std::string_view key, std::string_view fallback);

/// Renderer overrides retain the configured quality preset when empty.
inline std::string storedCVarOverride(std::string_view key) {
    return storedCVarValue(key, "");
}

/// Tell the CVar store that a setting it drives has been changed elsewhere.
///
/// Six settings are driven by a Blizzard control through kClientCVars, and
/// three of those also have a control in this client's own settings window.
/// The store is applied over the settings file at start-up - it is the record
/// of what the player last set - so a change made in this client's window and
/// saved to settings.cfg was undone at the next start by a CVar nobody had
/// touched since.
///
/// Does nothing for a setting no CVar drives, and writes only when the value
/// actually moves: the settings window applies on every frame of a slider drag,
/// and saving the store means writing a file.
void noteClientSettingChanged(const std::string& settingKey, const std::string& value);

/// Put a value in the CVar store and on disk, without the CVAR_UPDATE the
/// interface's own SetCVar announces.
///
/// For the things the player sets by using the interface rather than by
/// setting a setting - the minimap's zoom is the first - which have to be
/// there again on the next start. The store is written on every change for the
/// reason its own file says: a value that survives only a clean exit is not one
/// a player can rely on, and this client is exited every way there is.
void setStoredCVar(const std::string& key, const std::string& value);

/// Clear session-only CVar state (such as TBC town-service minimap tracking)
/// when leaving a character session; preserved across ReloadUI within a session.
void clearSessionCVars();

/// Bring cvars.cfg's rows, keys lower case, to the current format, recorded
/// in the rows as wowee_cvarsversion. Returns whether anything changed. Run on
/// the store as it is loaded; see kCVarStoreVersion.
bool migrateStoredCVarRows(std::unordered_map<std::string, std::string>& rows);
void registerActionLuaAPI(lua_State* L);

/// Whether this client performs a binding command itself, without the
/// interface.
///
/// A key answered by both is answered twice, and most bindings toggle
/// something - so twice means the panel opens and shuts again on one press and
/// the key reads as dead. Consulted before running a binding.
bool clientActsOnBinding(const std::string& command);

/// Whether the modified-click action (`"SELFCAST"`, `"FOCUSCAST"`, ...) holds
/// for the given modifier state, reading `__WoweeModifiedClick` when `L` is
/// live and falling back to `cvars.cfg` (`modifiedclick_<action>`) or the 2.4.3
/// Bindings.xml default (`"ALT"` for SELFCAST, `"NONE"` for FOCUSCAST).
bool isModifiedClickActive(lua_State* L, const std::string& action,
                           bool shift, bool ctrl, bool alt);

} // namespace wowee::addons
