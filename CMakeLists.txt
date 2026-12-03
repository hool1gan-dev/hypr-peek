cmake_minimum_required(VERSION 3.19)
project(peek VERSION "0.1.1" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_definitions(WLR_USE_UNSTABLE)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fPIC -fno-gnu-unique)

find_package(PkgConfig REQUIRED)
pkg_check_modules(HYPR_DEPS REQUIRED hyprland)
# Hyprland 0.57 links Lua 5.5. Prefer the same ABI so lua_State callbacks stay compatible.
pkg_search_module(LUA REQUIRED lua55 lua5.5 lua-55 lua-5.5 lua lua5.4 lua-5.4 lua54 luajit)

add_library(peek SHARED
  src/main.cpp
  src/peek.cpp
  src/settings.cpp
  src/slots.cpp
)
set_target_properties(peek PROPERTIES PREFIX "" OUTPUT_NAME "peek")

target_include_directories(peek PRIVATE ${HYPR_DEPS_INCLUDE_DIRS} ${LUA_INCLUDE_DIRS} src)
foreach(inc ${HYPR_DEPS_INCLUDE_DIRS})
  if(EXISTS "${inc}/hyprland/src")
    target_include_directories(peek PRIVATE "${inc}/hyprland/src")
  endif()
endforeach()

target_link_directories(peek PRIVATE ${HYPR_DEPS_LIBRARY_DIRS} ${LUA_LIBRARY_DIRS})
target_link_libraries(peek PRIVATE ${HYPR_DEPS_LIBRARIES} ${LUA_LIBRARIES})
