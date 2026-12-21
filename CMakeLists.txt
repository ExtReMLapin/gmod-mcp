cmake_minimum_required(VERSION 3.24)
project(gmod_mcp VERSION 0.3.11 LANGUAGES CXX)
if(WIN32)
  enable_language(RC)  # version resources (gmod_mcp_version_resource)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Static CRT everywhere (module and dependencies): no redistributable to install.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Only 64-bit targets are supported")
endif()
if(WIN32)
  set(MCP_PLATFORM win64)
elseif(APPLE)
  set(MCP_PLATFORM osx64)
else()
  set(MCP_PLATFORM linux64)
endif()

# Windows version resource: right-click > Properties > Details shows the gmod-mcp version of the DLL and of the bridge.
function(gmod_mcp_version_resource target filename description filetype)
  if(WIN32)
    set(RC_NAME ${target})
    set(RC_FILENAME ${filename})
    set(RC_DESCRIPTION "${description}")
    set(RC_FILETYPE ${filetype})
    set(rc ${CMAKE_BINARY_DIR}/generated/${target}_version.rc)
    configure_file(${CMAKE_SOURCE_DIR}/cmake/version.rc.in ${rc} @ONLY)
    # A library of its own, so the target's C++ compile options (/W4 /EHsc...) never reach rc.exe.
    add_library(${target}-version OBJECT ${rc})
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:${target}-version>)
  endif()
endfunction()

# --- Dependencies: downloaded automatically at configure time, pinned versions verified by SHA-256 ---
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# cpp-httplib (MIT) - header only: nonexistent SOURCE_SUBDIR so that its CMakeLists is not included.
FetchContent_Declare(httplib
  URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.65.0.tar.gz
  URL_HASH SHA256=6fda8f23ff811a751c2b6e694fe2f1aa1625df53a317110329ef57a18f9fa5fb
  SOURCE_SUBDIR _header_only_)

# nlohmann/json (MIT).
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa)

# json-schema-validator (MIT) - validation of MCP tool inputs.
set(JSON_VALIDATOR_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(JSON_VALIDATOR_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(JSON_VALIDATOR_INSTALL OFF CACHE BOOL "" FORCE)
set(JSON_VALIDATOR_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(json_schema_validator
  URL https://github.com/pboettch/json-schema-validator/archive/refs/tags/2.4.1.tar.gz
  URL_HASH SHA256=0c8bf7ba59bd50e312d82da4bab1d49cf3e2211cfbd659472f9c90505d2a4e4c)

# garrysmod_common (BSD-3-Clause) - only the LuaShared.h header is used.
FetchContent_Declare(garrysmod_common
  URL https://github.com/danielga/garrysmod_common/archive/f77a18d86f780a59ea30e4237016b05b790d4b70.tar.gz
  URL_HASH SHA256=ec74b1b2c29f8b9159e917f9d0c6239cd2334680c232270dcd16e109383cf2ef
  SOURCE_SUBDIR _header_only_)

FetchContent_MakeAvailable(httplib nlohmann_json json_schema_validator garrysmod_common)

set(PLATFORM_SOURCES src/platform/platform_win.cpp src/platform/platform_posix.cpp)
# One version for the module and the bridge (the bridge reports a module of another version).
add_compile_definitions(GMOD_MCP_VERSION="${PROJECT_VERSION}")

  # Embedded Lua runtime: each src/lua/*.lua file becomes a byte array in embedded_lua.h.
  file(GLOB LUA_RUNTIME_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/lua/*.lua)
  set(EMBED_OUT ${CMAKE_BINARY_DIR}/generated/embedded_lua.h)
  add_custom_command(
    OUTPUT ${EMBED_OUT}
    COMMAND ${CMAKE_COMMAND} -DOUT=${EMBED_OUT} -DSRC_DIR=${CMAKE_SOURCE_DIR}/src/lua -P ${CMAKE_SOURCE_DIR}/cmake/embed_lua.cmake
    DEPENDS ${LUA_RUNTIME_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed_lua.cmake
    COMMENT "Embedding the Lua runtime")
  # One target owns the generated header: four targets use it, and with the output listed in each of them a parallel build
  # (Visual Studio, --parallel) ran the rule in several projects at once and two of them wrote the file together
  # ("Permission denied", CI run 44802275839). The users depend on this target instead and do not list the header.
  add_custom_target(mcpagent-embed-lua DEPENDS ${EMBED_OUT})
  file(GLOB CORE_SOURCES CONFIGURE_DEPENDS src/*.cpp)
  # The module's code is compiled once, with the module's flags, and linked into the module, the snapshot generator, the core
  # tests and the conformance host (each of them compiled all of it again before: four times the work for the same objects).
  add_library(mcpagent-core OBJECT ${CORE_SOURCES} ${PLATFORM_SOURCES})
  add_dependencies(mcpagent-core mcpagent-embed-lua)
  target_include_directories(mcpagent-core PRIVATE src ${CMAKE_BINARY_DIR}/generated ${httplib_SOURCE_DIR} ${garrysmod_common_SOURCE_DIR}/include)
  target_link_libraries(mcpagent-core PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator)
  if(MSVC)
    target_compile_options(mcpagent-core PRIVATE /W4 /utf-8 /EHsc /permissive- /wd4100 /wd4996)
    target_compile_definitions(mcpagent-core PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  else()
    target_compile_options(mcpagent-core PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fvisibility=hidden)
  endif()

  add_library(mcpagent SHARED $<TARGET_OBJECTS:mcpagent-core>)
  target_link_libraries(mcpagent PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator)

set_target_properties(mcpagent PROPERTIES
  PREFIX ""
  OUTPUT_NAME "gmsv_mcpagent_${MCP_PLATFORM}"
  SUFFIX ".dll")
gmod_mcp_version_resource(mcpagent "gmsv_mcpagent_${MCP_PLATFORM}.dll" "gmod-mcp: MCP server inside Garry's Mod (native module)" VFT_DLL)

if(MSVC)
  target_link_libraries(mcpagent PRIVATE ws2_32 bcrypt)
else()
  # The game process has its own libstdc++: keep the module's statically linked C++ runtime private (not exported, and
  # bound to itself), otherwise its exception unwinding calls the game's personality routine and aborts.
  target_link_libraries(mcpagent PRIVATE dl pthread -static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,-Bsymbolic)
endif()

# --- Offline snapshot: tools, prompts, resources and instructions built from the module's sources without the game,
# embedded into the bridge (served while the game has never answered). The generator is a build tool, not shipped.
add_executable(gmod-mcp-snapshot src/snapshot/snapshot_main.cpp $<TARGET_OBJECTS:mcpagent-core>)
add_dependencies(gmod-mcp-snapshot mcpagent-embed-lua)
target_include_directories(gmod-mcp-snapshot PRIVATE src ${CMAKE_BINARY_DIR}/generated ${httplib_SOURCE_DIR} ${garrysmod_common_SOURCE_DIR}/include)
target_link_libraries(gmod-mcp-snapshot PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator)
if(MSVC)
  target_compile_options(gmod-mcp-snapshot PRIVATE /utf-8 /EHsc /permissive- /wd4100 /wd4996)
  target_compile_definitions(gmod-mcp-snapshot PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(gmod-mcp-snapshot PRIVATE ws2_32 bcrypt iphlpapi user32)
else()
  target_link_libraries(gmod-mcp-snapshot PRIVATE dl pthread)
endif()
set(SNAPSHOT_JSON ${CMAKE_BINARY_DIR}/generated/bridge_snapshot.json)
set(SNAPSHOT_H ${CMAKE_BINARY_DIR}/generated/bridge_snapshot.h)
add_custom_command(
  OUTPUT ${SNAPSHOT_H}
  COMMAND gmod-mcp-snapshot ${SNAPSHOT_JSON}
  COMMAND ${CMAKE_COMMAND} -DIN=${SNAPSHOT_JSON} -DOUT=${SNAPSHOT_H} -DNAME=bridge_snapshot -P ${CMAKE_SOURCE_DIR}/cmake/embed_file.cmake
  DEPENDS gmod-mcp-snapshot ${CMAKE_SOURCE_DIR}/cmake/embed_file.cmake
  COMMENT "Building the bridge's offline snapshot")

# --- gmod-mcp-bridge: stdio MCP server started by the MCP client, relays to the module (works while the game is closed) ---
add_executable(gmod-mcp-bridge src/bridge/bridge.cpp src/crashinfo.cpp src/lowmem.cpp src/gamedir.cpp src/util.cpp src/lua_mount_path.cpp src/argcheck.cpp src/modcheck.cpp src/srcds.cpp src/launch_opts.cpp src/early_lua.cpp src/cmdline.cpp src/next_call.cpp src/mdmp.cpp ${PLATFORM_SOURCES} ${SNAPSHOT_H}
  src/bridge/fp7137.cpp  # FP7137: the launch/map_load lock, see docs/FP7137.md
  src/bridge/module_sync.cpp)  # --update-modules
target_include_directories(gmod-mcp-bridge PRIVATE src ${httplib_SOURCE_DIR} ${CMAKE_BINARY_DIR}/generated)
gmod_mcp_version_resource(gmod-mcp-bridge "gmod-mcp-bridge.exe" "gmod-mcp bridge: stdio MCP server that relays to Garry's Mod" VFT_APP)
target_link_libraries(gmod-mcp-bridge PRIVATE nlohmann_json::nlohmann_json)
if(MSVC)
  target_compile_options(gmod-mcp-bridge PRIVATE /W4 /utf-8 /EHsc /permissive- /wd4100 /wd4996)
  target_compile_definitions(gmod-mcp-bridge PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(gmod-mcp-bridge PRIVATE ws2_32 bcrypt iphlpapi user32 advapi32 rstrtmgr)
else()
  target_compile_options(gmod-mcp-bridge PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(gmod-mcp-bridge PRIVATE pthread -static-libstdc++ -static-libgcc)
endif()

# --- Native unit tests (no game): run by the CI ---
add_executable(gmod-mcp-unittests tests/native/test_crashguard.cpp tests/native/test_ljdump.cpp tests/native/test_platform.cpp tests/native/unittests_main.cpp src/crashguard.cpp src/ljdump.cpp ${PLATFORM_SOURCES}
  tests/native/test_fp7137.cpp src/bridge/fp7137.cpp
  tests/native/test_mdmp.cpp src/mdmp.cpp  # FP7137: its tests and the code they test; mdmp: the minidump reader
  tests/native/test_uiinput.cpp src/uiinput.cpp  # ui_click / ui_key: the pure part
  tests/native/test_modcheck.cpp src/modcheck.cpp  # Issue #13: module installed vs shipped
  tests/native/test_srcds.cpp src/srcds.cpp  # Issue #47: dedicated servers started by instances_launch
  tests/native/test_module_sync.cpp src/bridge/module_sync.cpp  # --update-modules
  tests/native/test_enginejpeg.cpp src/enginejpeg.cpp  # screenshot through the engine's jpeg command: the pure part and the capture sequence
  tests/native/test_imagecap.cpp src/imagecap.cpp src/jpegcodec.cpp src/util.cpp  # image size cap, PNG decode/scale/encode (Issues #17, #11); util: base64
  tests/native/test_benchmode.cpp src/benchmode_shape.cpp
  tests/native/test_activity.cpp src/activity.cpp)  # Issue #46: dedicated server benchmark mode slot check
target_include_directories(gmod-mcp-unittests PRIVATE src ${httplib_SOURCE_DIR})
if(NOT WIN32)
  # A shared object without SONAME that the platform test loads by full path (see tests/native/test_platform.cpp).
  add_library(gmod-mcp-testlib SHARED tests/native/testlib.cpp)
  set_target_properties(gmod-mcp-testlib PROPERTIES NO_SONAME ON PREFIX "" OUTPUT_NAME gmcp_testlib)
  add_dependencies(gmod-mcp-unittests gmod-mcp-testlib)
endif()
target_link_libraries(gmod-mcp-unittests PRIVATE nlohmann_json::nlohmann_json)  # FP7137: fp7137.h includes nlohmann/json
if(MSVC)
  target_compile_options(gmod-mcp-unittests PRIVATE /W4 /utf-8 /EHsc /permissive- /wd4100 /wd4996)
  target_compile_definitions(gmod-mcp-unittests PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(gmod-mcp-unittests PRIVATE ws2_32 bcrypt iphlpapi user32 rstrtmgr)
else()
  target_compile_options(gmod-mcp-unittests PRIVATE -Wall -Wextra -Wno-unused-parameter)
  target_link_libraries(gmod-mcp-unittests PRIVATE dl pthread)
endif()
# Stand-in for the game in the bridge tests (a client in which gmod-mcp never loads).
add_executable(gmod-mcp-fakegame tests/native/fake_game.cpp)

# Module helpers that need no game (links the module's sources like the snapshot generator).
add_executable(gmod-mcp-coretests tests/native/test_core.cpp tests/native/test_slotcheck.cpp tests/native/test_early_lua.cpp $<TARGET_OBJECTS:mcpagent-core>)
add_dependencies(gmod-mcp-coretests mcpagent-embed-lua)
target_include_directories(gmod-mcp-coretests PRIVATE src ${CMAKE_BINARY_DIR}/generated ${httplib_SOURCE_DIR} ${garrysmod_common_SOURCE_DIR}/include)
target_link_libraries(gmod-mcp-coretests PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator)
target_compile_definitions(gmod-mcp-coretests PRIVATE GMOD_MCP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")  # tests/schema/results.json
if(MSVC)
  target_compile_options(gmod-mcp-coretests PRIVATE /utf-8 /EHsc /permissive- /wd4100 /wd4996)
  target_compile_definitions(gmod-mcp-coretests PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(gmod-mcp-coretests PRIVATE ws2_32 bcrypt iphlpapi user32)
else()
  target_link_libraries(gmod-mcp-coretests PRIVATE dl pthread)
endif()

# --- Conformance host: the module's real MCP/HTTP server (CORE_SOURCES, the DLL's code) without the game, plus the
# fixtures of the official MCP conformance suite and a token-adding loopback relay (tests/conformance/). Test-only: the
# fixtures live in this executable and nowhere else (never in the DLL, the bridge or a release package).
add_executable(gmod-mcp-conformance-host
  tests/conformance/conformance_host.cpp tests/conformance/fixtures.cpp tests/conformance/relay.cpp
  $<TARGET_OBJECTS:mcpagent-core>)
add_dependencies(gmod-mcp-conformance-host mcpagent-embed-lua)
target_include_directories(gmod-mcp-conformance-host PRIVATE src tests/conformance ${CMAKE_BINARY_DIR}/generated ${httplib_SOURCE_DIR} ${garrysmod_common_SOURCE_DIR}/include)
target_link_libraries(gmod-mcp-conformance-host PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator)
if(MSVC)
  target_compile_options(gmod-mcp-conformance-host PRIVATE /utf-8 /EHsc /permissive- /wd4100 /wd4996)
  target_compile_definitions(gmod-mcp-conformance-host PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
  target_link_libraries(gmod-mcp-conformance-host PRIVATE ws2_32 bcrypt iphlpapi user32)
else()
  target_link_libraries(gmod-mcp-conformance-host PRIVATE dl pthread)
endif()
