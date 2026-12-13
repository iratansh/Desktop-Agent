cmake_minimum_required(VERSION 3.20)
project(desktop_agent LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug)
endif()

# ---- dependencies ----------------------------------------------------------
find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
  include(FetchContent)
  FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
  FetchContent_MakeAvailable(json)
endif()

function(da_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endfunction()

# ---- core: sandbox, staged plan, tools, filesystem ops (no network) --------
add_library(da_core STATIC
  src/sandbox.cpp
  src/plan.cpp
  src/fs_ops.cpp
  src/tools.cpp)
target_include_directories(da_core PUBLIC src)
target_link_libraries(da_core PUBLIC nlohmann_json::nlohmann_json)
da_warnings(da_core)

# ---- llm: HTTP + Vertex AI client + agent loop -----------------------------
add_library(da_llm STATIC
  src/http.cpp
  src/vertex_client.cpp
  src/agent.cpp
  src/config.cpp
  src/app.cpp)
target_link_libraries(da_llm PUBLIC da_core CURL::libcurl)
da_warnings(da_llm)

# ---- executable ------------------------------------------------------------
add_executable(desktop-agent src/main.cpp)
target_link_libraries(desktop-agent PRIVATE da_llm)
da_warnings(desktop-agent)

# ---- tests -----------------------------------------------------------------
enable_testing()
add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE da_llm Threads::Threads)  # http tests use a loopback server
da_warnings(core_tests)
add_test(NAME core_tests COMMAND core_tests)
