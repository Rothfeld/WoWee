#pragma once

#include <imgui.h>
#include <string>
#include <map>
#include <array>
#include <set>
#include <optional>
#include <vector>
#include <cstdint>
#include <functional>
#include <utility>

union SDL_Event;

namespace wowee::ui {

/**
 * Manages keybinding configuration for in-game actions.
 * Supports loading/saving from config files and runtime rebinding.
 */
class KeybindingManager {
public:
    enum class Action {
        TOGGLE_CHARACTER_SCREEN,
        TOGGLE_INVENTORY,
        TOGGLE_BAGS,
        TOGGLE_SPELLBOOK,
        TOGGLE_TALENTS,
        TOGGLE_QUESTS,
        TOGGLE_MINIMAP,
        TOGGLE_SETTINGS,
        TOGGLE_CHAT,
        TOGGLE_GUILD_ROSTER,
        TOGGLE_DUNGEON_FINDER,
        TOGGLE_WORLD_MAP,
        TOGGLE_NAMEPLATES,
        TOGGLE_ACHIEVEMENTS,
        TOGGLE_SKILLS,
        TOGGLE_PVP,
        TOGGLE_AUTORUN,
        ACTION_COUNT
    };

    static KeybindingManager& getInstance();

    // Addon queries retain their keyboard/mouse meaning, regardless of editor view.
    enum class Device { KeyboardMouse, Controller };
    using Bindings = std::map<std::string, std::array<std::string, 2>>;
    Bindings& bindings() { return bindings_; }
    const Bindings& bindings() const { return bindings_; }
    Bindings& controllerBindings() { return controllerBindings_; }
    const Bindings& controllerBindings() const { return controllerBindings_; }
    Bindings& bindings(Device device) { return device == Device::Controller ? controllerBindings_ : bindings_; }
    const Bindings& bindings(Device device) const { return device == Device::Controller ? controllerBindings_ : bindings_; }
    static Device deviceForKey(const std::string& key);
    static bool isControllerKey(const std::string& key) { return deviceForKey(key) == Device::Controller; }
    bool setBinding(const std::string& key, const std::string& command = "");
    /// Runtime-only override bindings (SetOverrideBinding* / ClearOverrideBindings).
    /// Priority overrides take precedence over non-priority overrides, and both
    /// take precedence over normal bindings. Never persisted to disk.
    bool setOverrideBinding(const std::string& owner, bool isPriority,
                            const std::string& key, const std::string& command = "");
    void clearOverrideBindings(const std::string& owner);
    std::string overrideCommandForKey(const std::string& key) const;
    bool loadBindings(const std::string& path);
    bool loadBindingsWithLegacy(const std::string& path, const std::string& legacyPath);
    bool saveBindings(const std::string& path) const;
    // Exact lookup for editing; runtime resolution prefers the chord, then its base.
    std::string commandForKey(const std::string& key) const;
    std::string resolveBindingKey(const std::string& key) const;
    std::string resolveCommand(const std::string& key) const;
    struct Modifiers {
        bool shift = false;
        bool ctrl = false;
        bool alt = false;
    };
    bool isCommandPressed(const std::string& command, bool repeat = false) const;
    /// Queue-time modifiers captured with the press edge of `command` in this
    /// frame (or empty when not pressed via processInputEvent).
    std::optional<Modifiers> pressedCommandModifiers(const std::string& command) const;
    bool isCommandDown(const std::string& command) const;
    static const char* commandForAction(Action action);
    static std::string keyName(ImGuiKey key);
    static ImGuiKey keyFromName(const std::string& name);
    static std::string keyNameFromSDL(uint32_t key);
    static std::string mouseButtonNameFromSDL(uint8_t button);
    static std::string modifiedKey(std::string key, bool shift, bool ctrl, bool alt);

    // Collect press edges during the pump; sample held state before gameplay.
    void beginInputFrame();
    void processInputEvent(const SDL_Event& event);
    void updateInput();
    // Clear active latched/virtual bindings (e.g. across a cross-map loading
    // screen) while keeping physical key-down state intact so held keys require
    // a fresh release + press edge before re-activating.
    void releaseHeldBindings();
    // Source identifies the physical producer; release the command chosen at down.
    void setVirtualCommand(const std::string& command, const std::string& source, bool down);

    /**
     * Check if an action's keybinding was just pressed.
     * Uses queue-time edges (or ImGui for standalone interface consumers).
     */
    bool isActionPressed(Action action, bool repeat = false);


    /**
     * Reset all keybindings to defaults.
     */
    void resetToDefaults();
    void resetToDefaults(Device device);
    void resetToDefaults(bool controller) { resetToDefaults(controller ? Device::Controller : Device::KeyboardMouse); }

    /**
     * Load keybindings from config file.
     */
    bool loadFromConfigFile(const std::string& filePath);

    /**
     * The expansion's own default keys, the `bind KEY COMMAND` lines of
     * WTF\\DefaultBindings.wtf (2.4.3: I opens Looking For Group, R replies,
     * F1-F5 target self and party, Alt-Z hides the interface). Replaces the
     * built-in keyboard defaults and resets the keyboard bindings to them;
     * saved user bindings are applied afterwards by loadBindings.
     */
    void setKeyboardDefaults(std::vector<std::pair<std::string, std::string>> keyCommands);

    /**
     * Get all actions for iteration.
     */
    static constexpr int getActionCount() { return static_cast<int>(Action::ACTION_COUNT); }

private:
    KeybindingManager();

    Bindings bindings_;
    Bindings controllerBindings_;
    struct OverrideBinding {
        std::string owner;
        bool priority = false;
        std::string key;
        std::string command;
    };
    std::vector<OverrideBinding> overrideBindings_;
    std::set<std::string> migratedPaths_;
    std::optional<std::vector<std::pair<std::string, std::string>>> dataKeyboardDefaults_;
    std::array<bool, ImGuiKey_NamedKey_COUNT> down_{};
    // Base physical key -> command, latched at down, unaffected by later edits/modifiers.
    std::map<std::string, std::string> heldBindings_;
    std::set<std::pair<std::string, std::string>> pressedBindings_;
    std::map<std::pair<std::string, std::string>, Modifiers> pressedBindingMods_;
    bool nativeInput_ = false;
    bool inputFocused_ = true;
    std::map<std::string, std::set<std::string>> virtualCommands_;
    std::set<std::string> virtualCommandPressed_;
    std::pair<std::string, std::string> resolve(const std::string& key, bool fallback) const;
    bool keyActive(const std::string& key, bool pressed, bool repeat = false) const;
    void initializeDefaults(Device device);
};

/// Lua that runs a command's body from the loaded FrameXML's Bindings.xml
/// (__WoweeBindingScripts), the way the original runs a bound key. Errors
/// when the interface has no such binding, so a missing one is reported
/// rather than doing nothing.
inline std::string bindingScriptLua(const std::string& command) {
    return "local f = __WoweeBindingScripts and __WoweeBindingScripts[\"" + command + "\"]\n"
           "if not f then error(\"FrameXML has no binding " + command + "\") end\n"
           "f(\"down\")";
}

/**
 * Is someone typing into the interface that ImGui does not draw?
 *
 * There are two interfaces in this client and only one of them is ImGui, so
 * the io.WantTextInput that everything here used to ask is blind to a chat box
 * FrameXML draws. It answers false for the whole time someone is typing into
 * one, and the keys then do double duty: into the box, and into whatever the
 * key otherwise does. Typing "/logout" opened the quest log on the l and the
 * social panel on the o, and walked the character on the o's neighbours.
 *
 * Asked from several places - bindings, the camera, the sheathe key - so the
 * answer lives here once rather than at each of them.
 */
bool interfaceTakingTypedInput();

/// How to answer the question above. Set once, while the interface is built.
void setTypedInputProbe(std::function<bool()> probe);
/// Whether the focused edit box lets this key through to the bindings while
/// it has the keyboard: the arrow keys of a box in alt-arrow mode (XML
/// ignoreArrows="true" or SetAltArrowKeyMode) while Alt is not held (2.4.3's
/// chat box is one:
/// ChatFrameEditBox:GetAltArrowKeyMode() is 1, so the arrows turn and move
/// the character while chat is open and Alt+arrows move the caret).
bool interfaceReleasesTypedKey(const std::string& key, bool alt);
void setTypedInputReleaseProbe(std::function<bool(const std::string&, bool)> probe);

/**
 * Whether the interface's focused edit box has already taken this key, this
 * iteration.
 *
 * The guard above is not enough for three of them, because the pump's handling
 * of the key *changes what that guard reports*. The pump hands a focused box
 * every keystroke and stops there - and for these three, taking the key is
 * what lets go of the box. The per-frame poll then runs later in the same
 * iteration, asks whether the interface is taking typed input, and is told no,
 * truthfully, by the box that let go on this very press:
 *
 *  - **Escape** closes the box. The Escape chain then ran on top and put the
 *    game menu up behind the box the player had just dismissed.
 *  - **Enter** sends the line and ends in `ChatEdit_OnEscapePressed`, which
 *    hides the box. Enter is also this client's open-chat key, so sending a
 *    message reopened the box on the same press.
 *  - **Tab** is handed to the box's own handler, which is where the interface
 *    moves between fields - and the target key is Tab.
 *
 * A flag rather than a consumed key, because ImGui's IsKeyPressed does not
 * consume: both sites see the same press whatever either does with it.
 */
bool interfaceConsumedKey(ImGuiKey key);

/// Called by the pump, before it dispatches - after, the box no longer admits
/// to having taken anything.
void noteInterfaceConsumedKey(ImGuiKey key);

/// Cleared at the top of each event pump, so a flag only ever describes the
/// iteration it was set in.
void clearInterfaceConsumedKeys();

/// The '/' that opened the chat box, which must not also be typed into it.
///
/// Pressing slash opens the box with a slash already in it, and SDL sends the
/// same press again as text. Whether that text lands depends on whether it
/// arrives before or after the box takes focus - before, it is dispatched as a
/// frame character and dropped; after, it is inserted, and the player who typed
/// one slash gets two. Which of the two happens is a matter of when SDL chooses
/// to deliver it, so it cannot be reasoned about, only accounted for.
///
/// Set when the key opens the box; the next matching text event within a couple
/// of pumps is swallowed and the mark cleared.
void noteChatOpenedBySlash();

/// Whether this text event is that echo. Consumes the mark when it is.
bool consumeChatSlashEcho(const char* text);

/// Ages the mark by one pump, so a slash typed later is not eaten.
void ageChatSlashEcho();

}  // namespace wowee::ui
