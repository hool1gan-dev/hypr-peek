#pragma once

#include <string>

struct lua_State;

namespace peek {

    struct Settings {
        int         revealPx        = 56;
        bool        animate         = true;
        bool        respectReserved = true;
        bool        allMonitors     = false;
        bool        closeOnEscape   = false;
        std::string emptyClick      = "passthrough";
        std::string desktopNamespace = "hypr-desk";
    };

    bool     registerConfigValues(void* handle);
    Settings getSettings();
    void     clearOverrides();
    int      luaConfigure(lua_State* L);

} // namespace peek
