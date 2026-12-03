#include "peek.hpp"
#include "settings.hpp"

#include <hyprland/src/debug/log/Logger.hpp>
#include <hyprland/src/helpers/Color.hpp>
#include <hyprland/src/helpers/memory/Memory.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

#include <format>
#include <stdexcept>
#include <string>

namespace {
    HANDLE         g_handle = nullptr;
    UP<peek::CPeek> g_peek;

    void notify(const std::string& text, const CHyprColor& color, float ms) {
        if (g_handle)
            HyprlandAPI::addNotification(g_handle, text, color, ms);
    }

    int luaToggle(lua_State*) {
        try {
            if (g_peek)
                g_peek->toggle();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] toggle failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] toggle failed: unknown exception");
        }
        return 0;
    }

    int luaOpen(lua_State*) {
        try {
            if (g_peek)
                g_peek->open();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] open failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] open failed: unknown exception");
        }
        return 0;
    }

    int luaClose(lua_State*) {
        try {
            if (g_peek)
                g_peek->close();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] close failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] close failed: unknown exception");
        }
        return 0;
    }

    int luaConfigure(lua_State* L) {
        try {
            return peek::luaConfigure(L);
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] configure failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] configure failed: unknown exception");
        }
        lua_pushnil(L);
        lua_pushstring(L, "peek.configure: internal error");
        return 2;
    }

    IPC::Socket1::SResponse cmdToggle(const IPC::Socket1::SRequest&) {
        try {
            if (g_peek)
                g_peek->toggle();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] hyprctl toggle failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] hyprctl toggle failed: unknown exception");
        }
        return "ok\n";
    }

    IPC::Socket1::SResponse cmdOpen(const IPC::Socket1::SRequest&) {
        try {
            if (g_peek)
                g_peek->open();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] hyprctl open failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] hyprctl open failed: unknown exception");
        }
        return "ok\n";
    }

    IPC::Socket1::SResponse cmdClose(const IPC::Socket1::SRequest&) {
        try {
            if (g_peek)
                g_peek->close();
        } catch (const std::exception& e) {
            LOG(Log::ERR, "[peek] hyprctl close failed: {}", e.what());
        } catch (...) {
            LOG(Log::ERR, "[peek] hyprctl close failed: unknown exception");
        }
        return "ok\n";
    }

    IPC::Socket1::SResponse cmdStatus(const IPC::Socket1::SRequest&) {
        if (!g_peek)
            return "phase=unloaded\n";
        return g_peek->status();
    }

    bool registerCommands(HANDLE handle) {
        bool ok = true;

        const auto add = [&](const char* name, IPC::Socket1::SResponse (*handler)(const IPC::Socket1::SRequest&)) {
            if (!HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = name, .match = IPC::Socket1::COMMAND_MATCH_EXACT, .handler = handler})) {
                LOG(Log::ERR, "[peek] failed to register hyprctl command {}", name);
                ok = false;
            }
        };

        add("peektoggle", cmdToggle);
        add("peekopen", cmdOpen);
        add("peekclose", cmdClose);
        add("peekstatus", cmdStatus);
        return ok;
    }

} // namespace

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    const std::string SERVER_HASH = __hyprland_api_get_hash();
    const std::string CLIENT_HASH = __hyprland_api_get_client_hash();

    if (SERVER_HASH != CLIENT_HASH) {
        g_handle = handle;
        notify(std::format("[peek] ABI mismatch: Hyprland is {}, plugin was built for {}. Rebuild the plugin.", SERVER_HASH, CLIENT_HASH), CHyprColor(1.0, 0.2, 0.2, 1.0), 12000.0);
        g_handle = nullptr;
        throw std::runtime_error(std::format("[peek] ABI mismatch: server {} client {}", SERVER_HASH, CLIENT_HASH));
    }

    g_handle = handle;

    try {
        if (!peek::registerConfigValues(handle))
            throw std::runtime_error("[peek] failed to register config values");

        g_peek = makeUnique<peek::CPeek>();
        if (!g_peek->init(handle))
            throw std::runtime_error("[peek] failed to initialize");

        if (!HyprlandAPI::addLuaFunction(handle, "peek", "toggle", luaToggle))
            throw std::runtime_error("[peek] failed to register hl.plugin.peek.toggle");
        if (!HyprlandAPI::addLuaFunction(handle, "peek", "open", luaOpen))
            throw std::runtime_error("[peek] failed to register hl.plugin.peek.open");
        if (!HyprlandAPI::addLuaFunction(handle, "peek", "close", luaClose))
            throw std::runtime_error("[peek] failed to register hl.plugin.peek.close");
        if (!HyprlandAPI::addLuaFunction(handle, "peek", "configure", luaConfigure))
            throw std::runtime_error("[peek] failed to register hl.plugin.peek.configure");

        if (!registerCommands(handle))
            notify("[peek] some hyprctl commands failed to register", CHyprColor(1.0, 0.6, 0.2, 1.0), 6000.0);

        notify("[peek] loaded", CHyprColor(0.3, 1.0, 0.5, 1.0), 2500.0);
    } catch (...) {
        if (g_peek) {
            g_peek->shutdown();
            g_peek.reset();
        }
        g_handle = nullptr;
        throw;
    }

    return {
        .name        = "peek",
        .description = "Slide windows to the monitor edges and interact with the bare desktop",
        .author      = "hool1gan-dev",
        .version     = "0.1.0",
    };
}

APICALL EXPORT void PLUGIN_EXIT() {
    if (g_peek) {
        g_peek->shutdown();
        g_peek.reset();
    }
    g_handle = nullptr;
}
