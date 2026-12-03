#pragma once

#include <hyprland/src/helpers/memory/Memory.hpp>

#include <string>

namespace peek {

    class CPeek {
      public:
        CPeek();
        ~CPeek();

        CPeek(const CPeek&)            = delete;
        CPeek& operator=(const CPeek&) = delete;

        bool init(void* handle);
        void shutdown();

        void        toggle();
        void        open();
        void        close();
        std::string status() const;

        // Called after plugin config overrides were cleared, before the Lua config runs.
        void onConfigPreReload();

      private:
        struct SImpl;
        UP<SImpl> m_impl;
    };

} // namespace peek
