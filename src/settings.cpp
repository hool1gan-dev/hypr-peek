#include "settings.hpp"

#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <hyprland/src/debug/log/Logger.hpp>
#include <hyprland/src/helpers/memory/Memory.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>

namespace peek {
    namespace {

        struct SOverrides {
            std::optional<int>         revealPx;
            std::optional<bool>        animate;
            std::optional<bool>        respectReserved;
            std::optional<bool>        allMonitors;
            std::optional<bool>        closeOnEscape;
            std::optional<std::string> emptyClick;
            std::optional<std::string> desktopNamespace;
            std::optional<bool>        suppressGestures;
            std::optional<std::vector<GestureSpec>> gestureAllow;
        };

        SOverrides g_overrides;

        SP<Config::Values::CIntValue>    g_revealPx;
        SP<Config::Values::CBoolValue>   g_animate;
        SP<Config::Values::CBoolValue>   g_respectReserved;
        SP<Config::Values::CBoolValue>   g_allMonitors;
        SP<Config::Values::CBoolValue>   g_closeOnEscape;
        SP<Config::Values::CStringValue> g_emptyClick;
        SP<Config::Values::CStringValue> g_desktopNamespace;
        SP<Config::Values::CBoolValue>   g_suppressGestures;
        SP<Config::Values::CStringValue> g_gestureAllow;

        std::string trim(std::string s) {
            const auto notSpace = [](unsigned char c) { return !std::isspace(c); };
            s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
            s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
            return s;
        }

        std::string lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        std::string normalizeEmptyClick(std::string s) {
            s = lower(trim(std::move(s)));
            if (s == "close")
                return "close";
            return "passthrough";
        }

        bool parseGestureSpec(std::string text, GestureSpec& out, std::string& err) {
            text = lower(trim(std::move(text)));

            // Accept "4up", "4 up", "4-up", or just "4" (any direction).
            std::string compact;
            compact.reserve(text.size());
            for (const char c : text) {
                if (c == ' ' || c == ':' || c == '-')
                    continue;
                compact.push_back(c);
            }

            std::size_t i = 0;
            while (i < compact.size() && std::isdigit(static_cast<unsigned char>(compact[i])))
                ++i;

            if (i == 0) {
                err = std::format("peek: gesture allow entry '{}' is missing a finger count", text);
                return false;
            }

            int fingers = 0;
            try {
                fingers = std::stoi(compact.substr(0, i));
            } catch (...) {
                err = std::format("peek: invalid gesture finger count in '{}'", text);
                return false;
            }

            if (fingers < 2 || fingers > 9) {
                err = std::format("peek: gesture finger count must be 2-9 in '{}'", text);
                return false;
            }

            std::string direction = compact.substr(i);
            if (direction.empty())
                direction = "any";
            else if (direction == "zoomin")
                direction = "pinchin";
            else if (direction == "zoomout")
                direction = "pinchout";

            if (direction != "any" && direction != "up" && direction != "down" && direction != "left" && direction != "right" && direction != "horizontal" &&
                direction != "vertical" && direction != "pinch" && direction != "pinchin" && direction != "pinchout") {
                err = std::format("peek: unknown gesture direction '{}' in '{}'", direction, text);
                return false;
            }

            out = {.fingers = fingers, .direction = direction};
            return true;
        }

        bool parseGestureList(const std::string& text, std::vector<GestureSpec>& out, std::string& err) {
            out.clear();

            std::string current;
            for (std::size_t i = 0; i <= text.size(); ++i) {
                const char c = i < text.size() ? text[i] : ',';
                if (c != ',' && c != ';') {
                    current.push_back(c);
                    continue;
                }

                if (trim(current).empty()) {
                    current.clear();
                    continue;
                }

                GestureSpec spec;
                if (!parseGestureSpec(current, spec, err))
                    return false;
                out.push_back(spec);
                current.clear();
            }

            return true;
        }

        bool parseGestureTable(lua_State* L, int idx, std::vector<GestureSpec>& out, std::string& err) {
            out.clear();

            if (lua_type(L, idx) == LUA_TSTRING) {
                std::size_t len = 0;
                const char* text = lua_tolstring(L, idx, &len);
                return parseGestureList(text ? std::string{text, len} : std::string{}, out, err);
            }

            if (lua_type(L, idx) != LUA_TTABLE) {
                err = "peek.configure: 'gesture_allow' must be a string or a table of strings";
                return false;
            }

            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                if (lua_type(L, -1) != LUA_TSTRING) {
                    lua_pop(L, 2);
                    err = "peek.configure: 'gesture_allow' entries must be strings";
                    return false;
                }

                std::size_t len = 0;
                const char* text = lua_tolstring(L, -1, &len);
                GestureSpec spec;
                if (!parseGestureSpec(text ? std::string{text, len} : std::string{}, spec, err)) {
                    lua_pop(L, 2);
                    return false;
                }
                out.push_back(spec);
                lua_pop(L, 1);
            }

            return true;
        }

        void applyOverrides(Settings& s) {
            if (g_overrides.revealPx)
                s.revealPx = *g_overrides.revealPx;
            if (g_overrides.animate)
                s.animate = *g_overrides.animate;
            if (g_overrides.respectReserved)
                s.respectReserved = *g_overrides.respectReserved;
            if (g_overrides.allMonitors)
                s.allMonitors = *g_overrides.allMonitors;
            if (g_overrides.closeOnEscape)
                s.closeOnEscape = *g_overrides.closeOnEscape;
            if (g_overrides.emptyClick)
                s.emptyClick = *g_overrides.emptyClick;
            if (g_overrides.desktopNamespace)
                s.desktopNamespace = *g_overrides.desktopNamespace;
            if (g_overrides.suppressGestures)
                s.suppressGestures = *g_overrides.suppressGestures;
            if (g_overrides.gestureAllow)
                s.gestureAllow = *g_overrides.gestureAllow;
        }

        bool readBool(lua_State* L, int idx, bool& out, std::string& err, const std::string& key) {
            const int type = lua_type(L, idx);
            if (type == LUA_TBOOLEAN) {
                out = lua_toboolean(L, idx) != 0;
                return true;
            }
            if (type == LUA_TNUMBER && lua_isinteger(L, idx)) {
                out = lua_tointeger(L, idx) != 0;
                return true;
            }
            err = std::format("peek.configure: '{}' must be a boolean", key);
            return false;
        }

        bool readInt(lua_State* L, int idx, int& out, std::string& err, const std::string& key) {
            if (lua_type(L, idx) != LUA_TNUMBER) {
                err = std::format("peek.configure: '{}' must be an integer", key);
                return false;
            }
            int         isNum = 0;
            lua_Integer value = lua_tointegerx(L, idx, &isNum);
            if (!isNum) {
                err = std::format("peek.configure: '{}' must be an integer", key);
                return false;
            }
            if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
                err = std::format("peek.configure: '{}' is out of range", key);
                return false;
            }
            out = static_cast<int>(value);
            return true;
        }

        bool readString(lua_State* L, int idx, std::string& out, std::string& err, const std::string& key) {
            if (lua_type(L, idx) != LUA_TSTRING) {
                err = std::format("peek.configure: '{}' must be a string", key);
                return false;
            }
            std::size_t len = 0;
            const char* value = lua_tolstring(L, idx, &len);
            out               = value ? std::string{value, len} : std::string{};
            return true;
        }

        std::string applyOne(lua_State* L, int idx, const std::string& key, SOverrides& next) {
            std::string err;

            if (key == "reveal_px") {
                int value = 0;
                if (!readInt(L, idx, value, err, key))
                    return err;
                if (value < 1 || value > 1024)
                    return "peek.configure: 'reveal_px' must be between 1 and 1024";
                next.revealPx = value;
                return {};
            }
            if (key == "animate") {
                bool value = true;
                if (!readBool(L, idx, value, err, key))
                    return err;
                next.animate = value;
                return {};
            }
            if (key == "respect_reserved") {
                bool value = true;
                if (!readBool(L, idx, value, err, key))
                    return err;
                next.respectReserved = value;
                return {};
            }
            if (key == "all_monitors") {
                bool value = false;
                if (!readBool(L, idx, value, err, key))
                    return err;
                next.allMonitors = value;
                return {};
            }
            if (key == "close_on_escape") {
                bool value = false;
                if (!readBool(L, idx, value, err, key))
                    return err;
                next.closeOnEscape = value;
                return {};
            }
            if (key == "empty_click") {
                std::string value;
                if (!readString(L, idx, value, err, key))
                    return err;
                const auto normalized = lower(trim(value));
                if (normalized != "passthrough" && normalized != "close")
                    return "peek.configure: 'empty_click' must be \"passthrough\" or \"close\"";
                next.emptyClick = normalized;
                return {};
            }
            if (key == "desktop_namespace") {
                std::string value;
                if (!readString(L, idx, value, err, key))
                    return err;
                next.desktopNamespace = trim(value);
                return {};
            }
            if (key == "suppress_gestures") {
                bool value = false;
                if (!readBool(L, idx, value, err, key))
                    return err;
                next.suppressGestures = value;
                return {};
            }
            if (key == "gesture_allow") {
                std::vector<GestureSpec> value;
                if (!parseGestureTable(L, idx, value, err))
                    return err;
                next.gestureAllow = std::move(value);
                return {};
            }
            return std::format("peek.configure: unknown key '{}'", key);
        }

    } // namespace

    bool registerConfigValues(void* handle) {
        bool ok = true;

        const auto add = [&](const auto& value) {
            if (!HyprlandAPI::addConfigValueV2(handle, value)) {
                LOG(Log::ERR, "[peek] failed to register config value {}", value->name());
                ok = false;
            }
        };

        g_revealPx        = makeShared<Config::Values::CIntValue>("plugin:peek:reveal_px", "visible strip depth in px", Config::INTEGER{56});
        g_animate         = makeShared<Config::Values::CBoolValue>("plugin:peek:animate", "animate peek open/close", true);
        g_respectReserved = makeShared<Config::Values::CBoolValue>("plugin:peek:respect_reserved", "keep strips clear of reserved areas", true);
        g_allMonitors     = makeShared<Config::Values::CBoolValue>("plugin:peek:all_monitors", "peek every monitor instead of the one under the cursor", false);
        g_closeOnEscape   = makeShared<Config::Values::CBoolValue>("plugin:peek:close_on_escape", "close peek on Escape when no layer has keyboard focus", false);
        g_emptyClick      = makeShared<Config::Values::CStringValue>("plugin:peek:empty_click", "passthrough or close", "passthrough");
        g_desktopNamespace = makeShared<Config::Values::CStringValue>("plugin:peek:desktop_namespace", "layer namespace of the desktop app", "hypr-desk");
        g_suppressGestures = makeShared<Config::Values::CBoolValue>("plugin:peek:suppress_gestures", "block trackpad gestures while Peek is open except the allowlist", false);
        g_gestureAllow = makeShared<Config::Values::CStringValue>("plugin:peek:gesture_allow", "comma-separated gesture allowlist, e.g. 4up or 4up,4down", "");

        add(g_revealPx);
        add(g_animate);
        add(g_respectReserved);
        add(g_allMonitors);
        add(g_closeOnEscape);
        add(g_emptyClick);
        add(g_desktopNamespace);
        add(g_suppressGestures);
        add(g_gestureAllow);

        return ok;
    }

    Settings getSettings() {
        Settings s;

        if (g_revealPx)
            s.revealPx = static_cast<int>(g_revealPx->value());
        if (g_animate)
            s.animate = g_animate->value();
        if (g_respectReserved)
            s.respectReserved = g_respectReserved->value();
        if (g_allMonitors)
            s.allMonitors = g_allMonitors->value();
        if (g_closeOnEscape)
            s.closeOnEscape = g_closeOnEscape->value();
        if (g_emptyClick)
            s.emptyClick = normalizeEmptyClick(g_emptyClick->value());
        if (g_desktopNamespace)
            s.desktopNamespace = trim(g_desktopNamespace->value());
        if (g_suppressGestures)
            s.suppressGestures = g_suppressGestures->value();
        if (g_gestureAllow) {
            std::vector<GestureSpec> specs;
            std::string              err;
            if (parseGestureList(g_gestureAllow->value(), specs, err))
                s.gestureAllow = std::move(specs);
        }

        applyOverrides(s);

        s.revealPx   = std::clamp(s.revealPx, 1, 1024);
        s.emptyClick = normalizeEmptyClick(s.emptyClick);
        if (s.desktopNamespace.empty())
            s.desktopNamespace = "hypr-desk";

        return s;
    }

    void clearOverrides() {
        g_overrides = SOverrides{};
    }

    int luaConfigure(lua_State* L) {
        if (lua_type(L, 1) != LUA_TTABLE) {
            lua_pushnil(L);
            lua_pushstring(L, "peek.configure: expected a table");
            return 2;
        }

        SOverrides next = g_overrides;
        std::string error;

        lua_pushnil(L);
        while (lua_next(L, 1) != 0) {
            if (lua_type(L, -2) != LUA_TSTRING) {
                if (error.empty())
                    error = "peek.configure: keys must be strings";
                lua_pop(L, 1);
                continue;
            }

            const std::string key = lua_tostring(L, -2);
            const std::string err = applyOne(L, lua_gettop(L), key, next);
            if (!err.empty() && error.empty())
                error = err;

            lua_pop(L, 1);
        }

        if (!error.empty()) {
            LOG(Log::ERR, "[peek] {}", error);
            lua_pushnil(L);
            lua_pushstring(L, error.c_str());
            return 2;
        }

        g_overrides = std::move(next);
        lua_pushboolean(L, 1);
        return 1;
    }

} // namespace peek
