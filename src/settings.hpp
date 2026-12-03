#pragma once

#include <string>
#include <vector>

struct lua_State;

namespace peek {

    struct GestureSpec {
        int         fingers   = 0;
        std::string direction = "any";
    };

    struct Settings {
        int         revealPx        = 56;
        bool        animate         = true;
        bool        respectReserved = true;
        bool        allMonitors     = false;
        bool        closeOnEscape   = false;
        std::string emptyClick      = "passthrough";
        std::string desktopNamespace = "hypr-desk";
        bool        suppressGestures = false;
        std::vector<GestureSpec> gestureAllow;
    };

    bool     registerConfigValues(void* handle);
    Settings getSettings();
    void     clearOverrides();
    int      luaConfigure(lua_State* L);

} // namespace peek
