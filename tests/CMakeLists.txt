# Unit test infrastructure using Catch2 v3 (amalgamated)

# Catch2 amalgamated as a library target
add_library(catch2_main STATIC
    ${CMAKE_SOURCE_DIR}/extern/catch2/catch_amalgamated.cpp
)
target_include_directories(catch2_main PUBLIC
    ${CMAKE_SOURCE_DIR}/extern/catch2
)
# Catch2 v3 needs C++17 minimum
target_compile_features(catch2_main PUBLIC cxx_std_17)

# ── ASAN / UBSan propagation ────────────────────────────────
# Collect all test target names so we can apply sanitizer flags at the end.
set(ALL_TEST_TARGETS "")

# Helper: register a test target for ASAN/UBSan if enabled.
# Also links Winsock on Windows: several tests pull in networking sources
# (auth, socket code) whose symbols live in ws2_32 there rather than libc.
# Linking it for every test keeps a new test from breaking the Windows build.
macro(register_test_target _target)
    # A global property, not a list variable. This macro is called both at file
    # scope and from inside wowee_add_test, which is a function -- and
    # list(APPEND) inside a function writes to that function's scope and is
    # discarded on return. Every test registered through wowee_add_test was
    # therefore missing from the list: 79 of ~144 targets were in it, and the
    # sanitizer loop that walks it silently skipped the rest.
    set_property(GLOBAL APPEND PROPERTY WOWEE_ALL_TEST_TARGETS ${_target})
    if(WIN32)
        target_link_libraries(${_target} PRIVATE ws2_32)
    endif()
    if(WOWEE_ENABLE_ASAN AND NOT MSVC)
        target_compile_options(${_target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${_target} PRIVATE -fsanitize=address,undefined)
    endif()
endmacro()

# Shared source files used across multiple tests: see wowee_test_common below,
# defined once TEST_INCLUDE_DIRS exists.

# Include directories matching the main target
# GLM, resolved the three ways find_package can present it.
#
# It is not vendored: it comes from find_package(glm QUIET), and its include
# path arrives with the imported target rather than through any directory this
# file lists. Three shapes exist in the wild - GLM 1.0 exposes the headers as
# glm::glm-header-only and may build glm::glm as a real library beside it, and
# some distributions provide neither target, only GLM_INCLUDE_DIRS. A target
# that asks for glm::glm alone gets nothing in the third case and fails on
# glm/glm.hpp.
#
# Linux has a system copy under /usr/include and compiles either way, so this
# only ever shows up somewhere else - which is what makes it easy to leave
# broken. The main target and the editor have walked all three branches since
# they were written; this is the same ladder, once, for the tests.
function(wowee_test_link_glm target)
    if(TARGET glm::glm-header-only)
        target_link_libraries(${target} PRIVATE glm::glm-header-only)
    elseif(TARGET glm::glm)
        target_link_libraries(${target} PRIVATE glm::glm)
    elseif(glm_FOUND)
        target_include_directories(${target} PRIVATE ${GLM_INCLUDE_DIRS})
    endif()
endfunction()

set(TEST_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)
set(TEST_SYSTEM_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/extern
)

# Shared sources every test may opt into, compiled once.
#
# These used to be a plain source list spliced into each test's add_executable,
# which meant one object file per test that asked for it: logger.cpp alone was
# compiled 112 times in a clean build. An OBJECT library builds it once and the
# generator expression below splices the same object into each executable, so
# every existing ${TEST_COMMON_SOURCES} call site keeps working untouched.
#
# It stays a source-list-shaped variable rather than a link library on purpose.
# The opt-in property the wowee_add_test comment relies on - that a test which
# does not ask for the logger fails to link if its subject starts using one -
# only survives while omitting the variable omits the symbols.
add_library(wowee_test_common OBJECT
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(wowee_test_common PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(wowee_test_common SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_features(wowee_test_common PRIVATE cxx_std_20)
set(TEST_COMMON_SOURCES $<TARGET_OBJECTS:wowee_test_common>)

# Helper: a test executable with the scaffolding every one of them wants.
#
# Each test was registered by hand in nine lines of which six never varied:
# the two include-directory calls, catch2_main, glm, add_test and
# register_test_target. Copying one block to make the next is how a test came
# to link sources it did not need and how another came to miss its own.
#
# Sources are passed in full and nothing is added: several tests deliberately
# do not link TEST_COMMON_SOURCES, because a pure-domain header that starts
# using the logger should fail to link in its standalone test rather than
# quietly work. Adding it for everyone would remove that.
#
# The ctest name is the target with "test_" stripped, which is what every block
# already wrote by hand.
#
#   wowee_add_test(test_foo SOURCES test_foo.cpp ${TEST_COMMON_SOURCES})
#
# Tests that also need SDL3, OpenSSL or Vulkan keep their own block: the link
# set is the interesting part of those.
function(wowee_add_test target)
    cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
    add_executable(${target} ${ARG_SOURCES})
    target_include_directories(${target} PRIVATE ${TEST_INCLUDE_DIRS})
    target_include_directories(${target} SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_link_libraries(${target} PRIVATE catch2_main)
    wowee_test_link_glm(${target})
    string(REGEX REPLACE "^test_" "" _name ${target})
    add_test(NAME ${_name} COMMAND ${target})
    register_test_target(${target})
endfunction()

# The packet layer, and what a test of it links.
#
# Sixteen tests named these thirteen sources and these five libraries one by
# one - the parsers pull in the rest of the layer through their shared base, so
# a test of any one packet needs all of it. Copying a neighbouring block to
# make a new one is how the guild roster test came to name the character-list
# test's sources, and it is the whole reason both of them are written out at
# all.
set(TEST_PACKET_SOURCES
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/game/character.cpp
    ${CMAKE_SOURCE_DIR}/src/game/expansion_profile.cpp
    ${CMAKE_SOURCE_DIR}/src/game/opcode_table.cpp
    ${CMAKE_SOURCE_DIR}/src/game/packet_parsers_classic.cpp
    ${CMAKE_SOURCE_DIR}/src/game/packet_parsers_tbc.cpp
    ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_economy.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_entity.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_social.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_world.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)

# A test of the packet layer: its own source, the common set, the layer, and
# the libraries the layer drags in.
function(wowee_add_packet_test target)
    cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
    add_executable(${target} ${target}.cpp ${TEST_COMMON_SOURCES}
                             ${TEST_PACKET_SOURCES} ${ARG_SOURCES})
    target_include_directories(${target} PRIVATE ${TEST_INCLUDE_DIRS})
    target_include_directories(${target} SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_link_libraries(${target} PRIVATE catch2_main ZLIB::ZLIB
                                            OpenSSL::SSL OpenSSL::Crypto)
    wowee_test_link_glm(${target})
    string(REGEX REPLACE "^test_" "" _name ${target})
    add_test(NAME ${_name} COMMAND ${target})
    register_test_target(${target})
endfunction()



# What a vendor sell asks for. Header-only arithmetic, no game state.
wowee_add_test(test_sell_count
    SOURCES test_sell_count.cpp)

# WorldStateAlwaysUpFrame lines from WorldStateUI.dbc rows. Header-only.
wowee_add_test(test_world_state_ui
    SOURCES test_world_state_ui.cpp)

# Group loot roll and item chat lines from GlobalStrings. Header-only.
# WOWEE_TBC_GLOBALSTRINGS=<extracted tbc>/interface/framexml/globalstrings.lua
# also checks every pattern against the client's file.
wowee_add_test(test_loot_chat
    SOURCES test_loot_chat.cpp)

# Which action bar spell IsCurrentAction reports. Header-only, no game state.
wowee_add_test(test_current_action
    SOURCES test_current_action.cpp)

wowee_add_test(test_macro_store
    SOURCES test_macro_store.cpp ${CMAKE_SOURCE_DIR}/src/game/macro_store.cpp)

# Stock-style hill climbing regression test. Run directly with:
#   cmake --build build --target test_hill_climbing && ctest --test-dir build -R hill_climbing
wowee_add_test(test_hill_climbing
    SOURCES test_movement_limits.cpp)

# ── test_spell_description_eval ─────────────────────────────
# The expression language spell descriptions are written in. Sinister Strike's
# tooltip read "percent>% of your normal weapon damage" because nothing read
# SpellDescriptionVariables.dbc and the formatter had no branch for "$<".
wowee_add_test(test_spell_description_eval
    SOURCES test_spell_description_eval.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spell_description_eval.cpp)

# ── test_spell_description_format ───────────────────────────
# Spell.dbc description tokens as the 2.4.3 client substitutes them, checked
# against native tooltip text ("by 0.5 sec", not "by 0 seconds").
wowee_add_test(test_spell_description_format
    SOURCES test_spell_description_format.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spell_description_format.cpp)

# ── test_asset_inventory ────────────────────────────────────
# What is installed and whether it can be used. The client used to start with
# nothing extracted and fail far from the cause, never saying there were no
# assets or where it had looked. Cheap on purpose: the extraction manifest is
# thirty megabytes and nothing here parses it.
wowee_add_test(test_asset_inventory
    SOURCES test_asset_inventory.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/asset_inventory.cpp)

# ── test_data_paths ─────────────────────────────────────────
# Where the assets go, which the client and the asset manager have to agree on
# and did not: one looked in a macOS-only place, the other wrote beside the
# terminal's working directory. Also what counts as installed, since the
# manifest is written last and a folder without one is a run that stopped.
wowee_add_test(test_data_paths
    SOURCES test_data_paths.cpp)

# ── test_log_privacy ────────────────────────────────────────
# The home directory, and with it the account name, written as ~ in the log.
wowee_add_test(test_log_privacy
    SOURCES test_log_privacy.cpp)

# ── test_asset_profiles ─────────────────────────────────────
# The asset sets on offer. Pinned because the upgrades used to be written per
# base and so were only ever offered on Wrath, and because the plan's ordering
# is load-bearing: an upscale before the models arrive sharpens nothing.
wowee_add_test(test_asset_profiles
    SOURCES test_asset_profiles.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/profiles.cpp)
target_include_directories(test_asset_profiles PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)

# ── test_asset_pack ─────────────────────────────────────────
# A pack is a file people send each other, so its reader is handed archives
# nobody here wrote. The round trip is checked, and so is the refusal: a zip
# entry names where its own contents land, and "../.." is a name.
wowee_add_test(test_asset_pack
    SOURCES test_asset_pack.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/pack.cpp)
target_include_directories(test_asset_pack PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)
target_link_libraries(test_asset_pack PRIVATE ZLIB::ZLIB)

# ── test_model_import ───────────────────────────────────────
# The pass that brings a later client's models into this one's format. It once
# matched the name inside a model against the name of the file it would replace
# and converted nothing at all, so the path matching is pinned here along with
# every refusal - a model written without its skin or its textures is worse than
# the one it replaced.
wowee_add_test(test_model_import
    SOURCES test_model_import.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/model_import.cpp)
target_include_directories(test_model_import PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)

# ── test_cli_catalog_paths ──────────────────────────────────
# Working a catalog's base name back out of a path the user typed. Pure header
# in tools/editor, so the test reaches into that directory for it.
add_executable(test_cli_catalog_paths test_cli_catalog_paths.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_cli_catalog_paths PRIVATE
    ${TEST_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tools/editor)
target_include_directories(test_cli_catalog_paths SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cli_catalog_paths PRIVATE catch2_main)
add_test(NAME cli_catalog_paths COMMAND test_cli_catalog_paths)
register_test_target(test_cli_catalog_paths)

# ── test_shared_rules ───────────────────────────────────────
# The rules this codebase collapsed out of many copies into one. A rule with a
# single home is a rule one mistake breaks everywhere, so the cases that were
# actually wrong in one of the copies are pinned here.
# Pure rules only - the item texture paths and the settings vocabulary are
# header-only, and skinPathForM2 comes from m2_loader, which knows nothing about
# where bytes come from.
wowee_add_test(test_shared_rules
    SOURCES test_shared_rules.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_loader_relog ─────────────────────────────────
# Relogging after logout/disconnect must not run cross-map cleanup and wipe
# newly queued initial GameObject/player/creature spawns.
wowee_add_test(test_world_loader_relog
    SOURCES test_world_loader_relog.cpp)

# ── test_geoset_rules ────────────────────────────────────────
# Choosing a geoset when the model lacks the one asked for, plus player
# equipment geoset parity against shipped TBC ItemDisplayInfo.dbc and race M2s.
wowee_add_test(test_geoset_rules
    SOURCES test_geoset_rules.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_item_texture_regions ───────────────────────────────
# Which skin-atlas regions a worn item paints per InventoryType, against the
# shipped TBC ItemDisplayInfo.dbc leftover mannequin columns.
wowee_add_test(test_item_texture_regions
    SOURCES test_item_texture_regions.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_framexml ───────────────────────────────────────────
add_executable(test_framexml
    test_framexml.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
)
target_include_directories(test_framexml PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_framexml SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_framexml PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_framexml PRIVATE catch2_main)
add_test(NAME framexml COMMAND test_framexml)
register_test_target(test_framexml)

# ── test_framexml_takeover ──────────────────────────────────
# Which interface draws what in the configuration a run actually gets. The
# transition's state is "FrameXML draws all of it", and that rested on a list
# of forty-nine names and a grouping rule agreeing about fifty-two elements,
# in a file where either can be edited alone. An element falling out is not an
# error - this client just draws its own version again.
add_executable(test_framexml_takeover
    test_framexml_takeover.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_takeover.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_framexml_takeover PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_framexml_takeover SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_framexml_takeover PRIVATE catch2_main)
add_test(NAME framexml_takeover COMMAND test_framexml_takeover)
register_test_target(test_framexml_takeover)

# ── test_lua_handler_globals ────────────────────────────────
# The pre-3.0 handler globals, which are a pure function of the Lua stack and
# so need no game, window or interface - while the fault they prevent is the
# largest one this client can have: `this` nil on the first line of every
# OnLoad in a 1.12 interface, so every frame it declares reaches the screen at
# once and none of them where it belongs.
add_executable(test_lua_handler_globals
    test_lua_handler_globals.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_handler_globals.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_lua_handler_globals PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_handler_globals SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_handler_globals PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_handler_globals)
add_test(NAME lua_handler_globals COMMAND test_lua_handler_globals)
register_test_target(test_lua_handler_globals)

# ── test_expansion_api_surface ──────────────────────────────
# Functions the expansion's own client lacks read nil there (2.4.3 measured).
add_executable(test_expansion_api_surface
    test_expansion_api_surface.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/expansion_api_surface.cpp
)
target_include_directories(test_expansion_api_surface PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_expansion_api_surface SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_expansion_api_surface PRIVATE catch2_main lua51)
target_compile_definitions(test_expansion_api_surface PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
wowee_test_link_glm(test_expansion_api_surface)
add_test(NAME expansion_api_surface COMMAND test_expansion_api_surface)
register_test_target(test_expansion_api_surface)

# ── test_lua_generic_for ────────────────────────────────────
# `for k, v in t do` over a plain table - the Lua 5.0 form 1.12's FrameXML is
# written in. It raised on the vendored 5.1, and raising while a file is read
# takes the whole file with it: six of FrameXML's died on this one construct,
# the player, target and party frames among them.
add_executable(test_lua_generic_for
    test_lua_generic_for.cpp
)
target_include_directories(test_lua_generic_for PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_generic_for SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_generic_for PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_generic_for)
add_test(NAME lua_generic_for COMMAND test_lua_generic_for)
register_test_target(test_lua_generic_for)

# ── test_lua_bit_lib ────────────────────────────────────────
# WoW's bit library, which this client supplies in Lua. FrameXML builds its
# combat log masks with five-argument bit.bor calls.
add_executable(test_lua_bit_lib
    test_lua_bit_lib.cpp
)
target_include_directories(test_lua_bit_lib PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_bit_lib SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_bit_lib PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_bit_lib)
add_test(NAME lua_bit_lib COMMAND test_lua_bit_lib)
register_test_target(test_lua_bit_lib)

# ── test_lua_arg_coercion ───────────────────────────────────
# The lenient numeric argument, which is a pure function of the Lua stack and
# so needs no game, window or interface - while the fault it prevents is
# invisible at every other level: a raise inside a click handler is swallowed,
# so an auction search that never sent looked exactly like one that found
# nothing.
add_executable(test_lua_arg_coercion
    test_lua_arg_coercion.cpp
)
target_include_directories(test_lua_arg_coercion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_arg_coercion SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_arg_coercion PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_arg_coercion)
add_test(NAME lua_arg_coercion COMMAND test_lua_arg_coercion)
register_test_target(test_lua_arg_coercion)

# ── framexml_emit ────────────────────────────────────────────
# Not a test: a one-file dump of what the emitter produces, for answering
# questions about emitted Lua without starting the client.
add_executable(framexml_emit
    ${CMAKE_SOURCE_DIR}/tools/framexml_emit.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
)
target_include_directories(framexml_emit PRIVATE ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_include_directories(framexml_emit SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(framexml_emit PRIVATE lua51)

# ── test_settings_schema_consistency ─────────────────────────
# Three readers build controls out of the schema and none can notice a row that
# contradicts itself. A dropdown whose range says three entries while its
# labels name two offers two and writes indices the labels cannot name.
add_executable(test_settings_schema_consistency
    test_settings_schema_consistency.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_settings_schema_consistency PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_schema_consistency SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_settings_schema_consistency PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_settings_schema_consistency PRIVATE catch2_main)
add_test(NAME settings_schema_consistency COMMAND test_settings_schema_consistency)
register_test_target(test_settings_schema_consistency)

# ── test_settings_panel_layout ───────────────────────────────
# The options panels are generated from the schema by Lua, and nothing else
# checks the arithmetic between them. A control laid out past the bottom of a
# panel registers, refreshes and answers correctly - it is just not on screen.
add_executable(test_settings_panel_layout
    test_settings_panel_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_settings_panel_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_panel_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_settings_panel_layout PRIVATE catch2_main)
add_test(NAME settings_panel_layout COMMAND test_settings_panel_layout)
register_test_target(test_settings_panel_layout)

# ── test_addon_lua_snippets ──────────────────────────────────
# The Lua this client injects into the interface lives as C++ string literals,
# which nothing compiles until the client runs - and a syntax error there is a
# false from executeString and a line in a warning-only log. This asks Lua
# whether they parse.
add_executable(test_addon_lua_snippets
    test_addon_lua_snippets.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_addon_lua_snippets PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_addon_lua_snippets SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_addon_lua_snippets PRIVATE catch2_main lua51)
add_test(NAME addon_lua_snippets COMMAND test_addon_lua_snippets)
register_test_target(test_addon_lua_snippets)

# ── framexml_compiles ───────────────────────────────────────
# Not a unit test: it emits every real FrameXML file and asks Lua itself
# whether the result compiles. The unit tests above check cases someone
# thought of; this checks all 126, and a file that will not compile is lost
# whole rather than degraded. Skipped when the game data is not present.
add_executable(framexml_compile_check
    ${CMAKE_SOURCE_DIR}/tools/framexml_compile_check.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
)
target_include_directories(framexml_compile_check PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(framexml_compile_check SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(framexml_compile_check PRIVATE lua51)
set(WOWEE_TEST_INTERFACE_DIR "${CMAKE_SOURCE_DIR}/Data/interface" CACHE PATH
    "Extracted interface directory containing framexml and addons for XML compile checks")
add_test(NAME framexml_compiles COMMAND framexml_compile_check
         "${WOWEE_TEST_INTERFACE_DIR}/framexml")
set_tests_properties(framexml_compiles PROPERTIES SKIP_RETURN_CODE 77)

# The Blizzard addons go through the same emitter and were never checked by it.
# Their XML is where the load-on-demand panels come from - a file that will not
# compile takes its whole panel with it, and only when someone opens it.
add_test(NAME addon_xml_compiles COMMAND framexml_compile_check
         "${WOWEE_TEST_INTERFACE_DIR}/addons")
set_tests_properties(addon_xml_compiles PROPERTIES SKIP_RETURN_CODE 77)

# ── test_taxi_map_projection ────────────────────────────────
# The order of the coordinate conversions behind a flight map marker. Silent
# when wrong - every marker still lands somewhere, just not where it belongs.
wowee_add_test(test_taxi_map_projection
    SOURCES test_taxi_map_projection.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp)

# -- test_sidedisc6_m2_wood_particles --------------------------
# Suspended indoor GameObject MFOG resolution (Ironforge FORGELAVAA/B, Molten Core
# LavaSteam/LavaParticleSplash), M2 ribbon M2Blend 0..6 + interior/outdoor fog, and
# shipped TBC barrel/lava/ribbon asset invariants.
add_executable(test_sidedisc6_m2_wood_particles
    test_sidedisc6_m2_wood_particles.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_sidedisc6_m2_wood_particles PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_sidedisc6_m2_wood_particles SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_sidedisc6_m2_wood_particles PRIVATE catch2_main)
wowee_test_link_glm(test_sidedisc6_m2_wood_particles)
add_test(NAME sidedisc6_m2_wood_particles COMMAND test_sidedisc6_m2_wood_particles)
register_test_target(test_sidedisc6_m2_wood_particles)

# ── test_inventory_slots ─────────────────────────────────────────
# Where the bank, its bags and the keyring sit. A wrong slot here moves an
# item somewhere real that nobody asked for, so the numbers are pinned.
add_executable(test_inventory_slots test_inventory_slots.cpp)
target_include_directories(test_inventory_slots PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_inventory_slots SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_inventory_slots PRIVATE catch2_main)
add_test(NAME inventory_slots COMMAND test_inventory_slots)
register_test_target(test_inventory_slots)

# ── test_jit_write ───────────────────────────────────────────────
# Writing to a MAP_JIT mapping, which Apple Silicon refuses until the thread
# asks. The Warden module image is mmap'd that way and then zeroed, and the
# zeroing raised SIGBUS - a crash with no bad pointer in it, found by fuzzing
# the loader with bytes a server could send.
add_executable(test_jit_write test_jit_write.cpp)
target_include_directories(test_jit_write PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_jit_write SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_jit_write PRIVATE catch2_main)
add_test(NAME jit_write COMMAND test_jit_write)
register_test_target(test_jit_write)

# ── test_warden_reloc ────────────────────────────────────────────
# Where a Warden relocation entry is allowed to point. The module comes from
# the server, so both of these decide where an attacker-supplied number may be
# written; one of them let a four-byte write land at image + 0xFFFFFFFF.
add_executable(test_warden_reloc test_warden_reloc.cpp)
target_include_directories(test_warden_reloc PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_reloc SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_reloc PRIVATE catch2_main)
add_test(NAME warden_reloc COMMAND test_warden_reloc)
register_test_target(test_warden_reloc)

# ── test_warden_cr_file ──────────────────────────────────────
add_executable(test_warden_cr_file test_warden_cr_file.cpp)
target_include_directories(test_warden_cr_file PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_cr_file SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_cr_file PRIVATE catch2_main OpenSSL::Crypto)
add_test(NAME warden_cr_file COMMAND test_warden_cr_file)
register_test_target(test_warden_cr_file)

# ── test_warden_crypto ───────────────────────────────────────
add_executable(test_warden_crypto
    test_warden_crypto.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_warden_crypto PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_crypto SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_crypto PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME warden_crypto COMMAND test_warden_crypto)
register_test_target(test_warden_crypto)

# ── test_warden_file_build ───────────────────────────────────
add_executable(test_warden_file_build
    test_warden_file_build.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_memory.cpp
)
target_include_directories(test_warden_file_build PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_file_build SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_file_build PRIVATE catch2_main OpenSSL::Crypto)
add_test(NAME warden_file_build COMMAND test_warden_file_build)
register_test_target(test_warden_file_build)

# ── test_warden_check_grader ─────────────────────────────────
# AzerothCore's own check list put to the check responder and graded by its own
# rules: a wrong answer is a ban on a live server, so it has to fail here first.
# The memory checks need the build 12340 WoW.exe named in WOWEE_TEST_WOW_EXE.
# Classic fixtures use WOWEE_TEST_CLASSIC_WOW_EXE (5875); TBC fixtures use
# WOWEE_TEST_TBC_WOW_EXE (8606). Missing executables skip those cases.
add_executable(test_warden_check_grader
    test_warden_check_grader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_check_responder.cpp
    ${CMAKE_SOURCE_DIR}/src/game/warden_memory.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_warden_check_grader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_check_grader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_check_grader PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME warden_check_grader COMMAND test_warden_check_grader)
register_test_target(test_warden_check_grader)

# ── sweep_guard ──────────────────────────────────────────────────
# The fast interface sweeps, run as a test so they stop depending on someone
# remembering. Each fault they catch raises nothing, logs nothing and fails no
# other test: a panel drawn twice, a binding answering short, a manifest entry
# resolving to no file, bootstrap Lua replacing the binding beneath it. Under
# three seconds for all of them; the slower reports stay manual.
if(Python3_Interpreter_FOUND)
    add_test(NAME sweep_guard
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/sweep_guard.py)
    if(WOWEE_BUILD_FRAMEXML_RUN)
        set_property(TEST sweep_guard APPEND PROPERTY ENVIRONMENT
            "WOWEE_FRAMEXML_RUN=$<TARGET_FILE:framexml_run>")
    endif()
endif()

if(Python3_Interpreter_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME appimage_tools
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_appimage_tools.py)
endif()

# ── unicorn_stub_compiles ────────────────────────────────────────
# Unicorn is optional and every build here has it, so the stub branch the
# Warden emulator falls back to compiles in no configuration anyone runs. It
# rotted that way: issue #115 was a stub defining a method the header does
# not declare, found by someone building without Unicorn and invisible to us.
# Parses the two translation units with the define removed. A second or two.
if(Python3_Interpreter_FOUND)
    add_test(NAME unicorn_stub_compiles
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/unicorn_stub_check.py
                     ${CMAKE_BINARY_DIR})
endif()

# ── upscale_mip_colour ──────────────────────────────────────────
# Pillow's resize weights colour by alpha, so an RGBA resize returns black
# wherever a sheet is transparent. That silently emptied every mip level below
# the base of 727 upscaled sidecars; it showed up only once an opaque M2 batch
# stopped keying its alpha away, as black holes through Silverpine's trunks at
# any distance. One line wide and invisible until someone walks a chain by
# hand. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME upscale_mip_colour
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/upscale_mip_check.py)
endif()

# ── android_data_profiles ───────────────────────────────────────
# The profiles in tools/android decide what an 18 GB extraction is cut down to
# for a phone. A pattern that stops matching drops files silently and only says
# so on a device. It has happened once already: * crossed a separator and a
# trailing /** was compared literally, so one exclusion matched nothing at all.
# Needs no extraction, so it runs here rather than by hand. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME android_data_profiles
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/android/test_data_profiles.py)
endif()

# ── shader_fallback ──────────────────────────────────────────────
# The .spv files are what a build without glslc runs, and the iOS bundle
# copies them into the app rather than compiling them - so a .spv missing
# from the repository is a shader missing from the device. .gitignore ignores
# *.spv, because the rest of the tree has compiled SPIR-V as build output, and
# the exception for assets/shaders used to be a list of two files. Eight
# shaders added later were ignored silently: a fresh clone had no grass, no
# Hi-Z pyramid and no world map overlay, and the client said so only in a log
# line. Needs no glslc, so it runs here rather than by hand. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME shader_fallback
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/shader_fallback_check.py)
endif()

# ── test_chat_types ─────────────────────────────────────────────
# A chat type is a byte off the wire and the event name is built from it, so a
# value missing from the enum is a line of chat that never appears - no error,
# no log. The whole run between LOOT and the battleground block was absent once.
wowee_add_test(test_chat_types
    SOURCES test_chat_types.cpp)

# ── test_chat_window_background ─────────────────────────────────
# The chat panel is a white image the interface tints, so the colour this client
# saves is the whole of what it looks like - and it saved white at full alpha,
# which covers the chat with the text lost in it. Fixing the default left every
# install that had already written that white unfixed, and it came back as a
# report after the fix had shipped.
wowee_add_test(test_chat_window_background
    SOURCES test_chat_window_background.cpp)

# ── test_text_tokens ────────────────────────────────────────
# The $-token rule 2.4.3 applies to gossip, greetings, quest text and pages, as
# measured on native. Pure: the substitution takes the facts it needs about the
# reader rather than a client. The logger is linked for the one-time warning
# about $d/$e, whose source is not known.
add_executable(test_text_tokens test_text_tokens.cpp ${CMAKE_SOURCE_DIR}/src/game/text_tokens.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_text_tokens PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_tokens SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_text_tokens PRIVATE catch2_main)
add_test(NAME text_tokens COMMAND test_text_tokens)
register_test_target(test_text_tokens)

# ── test_reputation_standing ────────────────────────────────
# Header-only and constexpr, so this needs nothing linked: the point is that the
# thresholds have one home now and stay put.
add_executable(test_reputation_standing test_reputation_standing.cpp)
target_include_directories(test_reputation_standing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_reputation_standing SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_reputation_standing PRIVATE catch2_main)
add_test(NAME reputation_standing COMMAND test_reputation_standing)
register_test_target(test_reputation_standing)

# ── test_stored_cvars ───────────────────────────────────────
# Header-only: when a stored CVar is answered from memory and when from the file.
add_executable(test_stored_cvars test_stored_cvars.cpp)
target_include_directories(test_stored_cvars PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_stored_cvars SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_stored_cvars PRIVATE catch2_main)
add_test(NAME stored_cvars COMMAND test_stored_cvars)
register_test_target(test_stored_cvars)

# ── test_widget_tree ────────────────────────────────────────
add_executable(test_widget_tree
    test_widget_tree.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/widget_tree.cpp
)
target_include_directories(test_widget_tree PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_widget_tree SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_widget_tree PRIVATE catch2_main)
add_test(NAME widget_tree COMMAND test_widget_tree)
register_test_target(test_widget_tree)

# ── test_autocast_shine ─────────────────────────────────────
add_executable(test_autocast_shine
    test_autocast_shine.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/autocast_shine.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(test_autocast_shine PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_autocast_shine SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_autocast_shine PRIVATE catch2_main)
wowee_test_link_glm(test_autocast_shine)
add_test(NAME autocast_shine COMMAND test_autocast_shine)
set_tests_properties(autocast_shine PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_autocast_shine)

# ── test_text_edit ──────────────────────────────────────────
wowee_add_test(test_text_edit SOURCES
    test_text_edit.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/text_edit.cpp
)

# ── test_escape_action ──────────────────────────────────────
add_executable(test_escape_action
    test_escape_action.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/escape_action.cpp
)
target_include_directories(test_escape_action PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_escape_action SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_escape_action PRIVATE catch2_main)
add_test(NAME escape_action COMMAND test_escape_action)
register_test_target(test_escape_action)

# ── test_placement_rotation ─────────────────────────────────
wowee_add_test(test_placement_rotation
    SOURCES test_placement_rotation.cpp)

# ── test_water_mask ─────────────────────────────────────────
add_executable(test_water_mask
    test_water_mask.cpp
)
target_include_directories(test_water_mask PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_water_mask SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_water_mask PRIVATE catch2_main)
add_test(NAME water_mask COMMAND test_water_mask)
register_test_target(test_water_mask)

# ── test_wmo_liquid ─────────────────────────────────────────
add_executable(test_wmo_liquid
    test_wmo_liquid.cpp
)
target_include_directories(test_wmo_liquid PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_wmo_liquid SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_wmo_liquid PRIVATE catch2_main)
add_test(NAME wmo_liquid COMMAND test_wmo_liquid)
register_test_target(test_wmo_liquid)

# ── test_wmo_doodad_rooms ───────────────────────────────────
add_executable(test_wmo_doodad_rooms
    test_wmo_doodad_rooms.cpp
)
target_include_directories(test_wmo_doodad_rooms PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_wmo_doodad_rooms SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_wmo_doodad_rooms PRIVATE catch2_main)
add_test(NAME wmo_doodad_rooms COMMAND test_wmo_doodad_rooms)
register_test_target(test_wmo_doodad_rooms)

# ── test_wmo_doodad_sets ────────────────────────────────────
add_executable(test_wmo_doodad_sets
    test_wmo_doodad_sets.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(test_wmo_doodad_sets PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_wmo_doodad_sets SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_wmo_doodad_sets PRIVATE catch2_main)
wowee_test_link_glm(test_wmo_doodad_sets)
add_test(NAME wmo_doodad_sets COMMAND test_wmo_doodad_sets)
register_test_target(test_wmo_doodad_sets)

# ── test_zone_pvp ───────────────────────────────────────────
add_executable(test_zone_pvp
    test_zone_pvp.cpp
)
target_include_directories(test_zone_pvp PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_zone_pvp SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_zone_pvp PRIVATE catch2_main)
add_test(NAME zone_pvp COMMAND test_zone_pvp)
register_test_target(test_zone_pvp)

# ── test_wmo_portal_visibility ──────────────────────────────
add_executable(test_wmo_portal_visibility
    test_wmo_portal_visibility.cpp
    ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp
)
target_include_directories(test_wmo_portal_visibility PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_wmo_portal_visibility SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_wmo_portal_visibility PRIVATE catch2_main)
wowee_test_link_glm(test_wmo_portal_visibility)
add_test(NAME wmo_portal_visibility COMMAND test_wmo_portal_visibility)
register_test_target(test_wmo_portal_visibility)

# ── test_addon_globals ──────────────────────────────────────
add_executable(test_addon_globals
    test_addon_globals.cpp
)
target_include_directories(test_addon_globals PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_addon_globals SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_addon_globals PRIVATE catch2_main)
add_test(NAME addon_globals COMMAND test_addon_globals)
register_test_target(test_addon_globals)

# ── test_monster_move_facing ─────────────────────────────────
# SMSG_MONSTER_MOVE's move-type byte and the facing after it, which three
# expansion parsers used to read for themselves. A wrong length here misreads
# every field that follows.
wowee_add_test(test_monster_move_facing
    SOURCES test_monster_move_facing.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp)

wowee_add_packet_test(test_tbc_spline_facing
    SOURCES ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

wowee_add_packet_test(test_tbc_entities_movement_packets
    SOURCES ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

# ── test_packet ──────────────────────────────────────────────
add_executable(test_packet
    test_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_packet PRIVATE catch2_main)
add_test(NAME packet COMMAND test_packet)
register_test_target(test_packet)

# ── test_bit_packet ──────────────────────────────────────────
add_executable(test_bit_packet
    test_bit_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_bit_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_bit_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_bit_packet PRIVATE catch2_main)
add_test(NAME bit_packet COMMAND test_bit_packet)
register_test_target(test_bit_packet)

# ── test_srp ─────────────────────────────────────────────────
add_executable(test_srp
    test_srp.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/auth/srp.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_srp PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_srp SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_srp PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME srp COMMAND test_srp)
register_test_target(test_srp)

# ── test_m2_ribbon_tracks ────────────────────────────────────
# A ribbon emitter's alpha and visibility tracks, whose keys are fixed16 and
# bytes rather than floats. Real-asset coverage; skips when unextracted.
add_executable(test_m2_ribbon_tracks
    test_m2_ribbon_tracks.cpp
    test_m2_particle_layout.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
)
target_include_directories(test_m2_ribbon_tracks PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_ribbon_tracks SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_m2_ribbon_tracks PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_m2_ribbon_tracks PRIVATE catch2_main)
wowee_test_link_glm(test_m2_ribbon_tracks)
add_test(NAME m2_ribbon_tracks COMMAND test_m2_ribbon_tracks)
register_test_target(test_m2_ribbon_tracks)

# ── test_shapeshift_forms ────────────────────────────────────
# The stance bar's three questions, which used to be three different lists.
wowee_add_test(test_shapeshift_forms
    SOURCES test_shapeshift_forms.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/shapeshift_forms.cpp)

# ── test_shapeshift_auto_unshift ─────────────────────────────
wowee_add_test(test_shapeshift_auto_unshift
    SOURCES test_shapeshift_auto_unshift.cpp)

# ── test_tile_size_agreement ─────────────────────────────────
# The ADT tile size, which three headers each declared and two files spelled
# with two fewer decimals. Pins the value against its own arithmetic.
wowee_add_test(test_tile_size_agreement
    SOURCES test_tile_size_agreement.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)

# ── test_chunk_surface ───────────────────────────────────────
# Where a point inside a terrain chunk sits in the world. The clutter and
# doodad scatterers each had their own copy, including the crossed axes.
wowee_add_test(test_chunk_surface
    SOURCES test_chunk_surface.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)
target_compile_definitions(test_chunk_surface PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# ── test_spline_body ─────────────────────────────────────────
# The body of SMSG_MONSTER_MOVE, whose head two parsers shared and neither
# covered. Checked against AzerothCore's own WriteCommonMonsterMovePart.
wowee_add_test(test_spline_body
    SOURCES test_spline_body.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_spline ──────────────────────────────────────────────
wowee_add_test(test_spline
    SOURCES test_spline.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_transport_path_repo ─────────────────────────────────
wowee_add_test(test_transport_path_repo
    SOURCES test_transport_path_repo.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/transport_path_repository.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp)

# ── test_opcode_table ────────────────────────────────────────
add_executable(test_opcode_table
    test_opcode_table.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/opcode_table.cpp
)
target_include_directories(test_opcode_table PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_opcode_table SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_opcode_table PRIVATE catch2_main)
add_test(NAME opcode_table COMMAND test_opcode_table)
register_test_target(test_opcode_table)

# ── test_equipment_set_packets ───────────────────────────────
# Every guid in the equipment-set family is packed and all twenty were read and
# written as fixed eight-byte values - plus an ignore mask that the server does
# not send at all. Saving a set could never have worked.
add_executable(test_equipment_set_packets
    test_equipment_set_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_equipment_set_packets PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_equipment_set_packets SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_equipment_set_packets PRIVATE catch2_main)
add_test(NAME equipment_set_packets COMMAND test_equipment_set_packets)
register_test_target(test_equipment_set_packets)

# ── test_auction_sort_packet ─────────────────────────────────
# The sort block on CMSG_AUCTION_LIST_ITEMS was a hardcoded zero, and the
# browse tab re-queries rather than sorting locally, so its column headers did
# nothing at all. Two orderings have to agree and they run opposite ways.
wowee_add_test(test_auction_sort_packet
    SOURCES test_auction_sort_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_achievement_criteria ────────────────────────────────
# The criteria progress record. Its counter is a packed guid and was read as a
# fixed uint64, which put every field behind it out of place - and in the login
# message, where records repeat until a sentinel, took the whole list with it.
add_executable(test_achievement_criteria
    test_achievement_criteria.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_achievement_criteria PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_achievement_criteria SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_achievement_criteria PRIVATE catch2_main)
add_test(NAME achievement_criteria COMMAND test_achievement_criteria)
register_test_target(test_achievement_criteria)

# ── test_taxi_packets ────────────────────────────────────────
# The multi-hop flight request. A field the server does not read was being
# written between the guid and the node count, so the count was read as a node
# and every route longer than one hop was refused.
wowee_add_packet_test(test_taxi_packets)

# ── test_use_item_packet ─────────────────────────────────────
wowee_add_packet_test(test_use_item_packet)

# ── test_normal_map ────────────────────────────────────────────────────
# The normal-map pass the character and WMO renderers used to duplicate. Both
# copies lived inside a renderer class and needed a Vulkan context to reach, so
# this is its first test.
wowee_add_test(test_normal_map
    SOURCES test_normal_map.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/rendering/normal_map.cpp)

# ── test_session_replay ──────────────────────────────────────
# A session's records read back, and the walk of a replay through a saved
# window: merged frames before it, its pose, the hold, single frames after.
wowee_add_test(test_session_replay
    SOURCES test_session_replay.cpp
            ${CMAKE_SOURCE_DIR}/src/core/session_replay.cpp
            ${TEST_COMMON_SOURCES})
target_link_libraries(test_session_replay PRIVATE SDL3::SDL3)

# ── test_spatial_grid ────────────────────────────────────────
# The uniform grid the M2 and WMO renderers narrow collision queries with. Both
# had their own copy, private to a renderer and unreachable without a Vulkan
# context, so this is its first test.
wowee_add_test(test_spatial_grid
    SOURCES test_spatial_grid.cpp
            ${TEST_COMMON_SOURCES})

# ── test_cata_movement ─────────────────────────────────────────────────
# The 109 Cataclysm movement layouts derived from a 4.3.4 core, and the reader
# that executes them. Runs from the source dir for the derived JSON.
add_executable(test_cata_movement
    test_cata_movement.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/cata_movement.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)
target_include_directories(test_cata_movement PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_cata_movement SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cata_movement PRIVATE catch2_main)
wowee_test_link_glm(test_cata_movement)
add_test(NAME cata_movement COMMAND test_cata_movement
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
register_test_target(test_cata_movement)

# ── test_base_fallback ─────────────────────────────────────────────────
# Whether one client's asset tree may answer for another's missing files.
add_executable(test_base_fallback
    test_base_fallback.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_base_fallback PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_base_fallback SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_base_fallback PRIVATE catch2_main)
add_test(NAME base_fallback COMMAND test_base_fallback)
register_test_target(test_base_fallback)

# ── test_override_add ──────────────────────────────────────────────────
# A pack may add files, not only replace them. An addition has no manifest
# entry to resolve against, and resolution used to stop there.
add_executable(test_override_add
    test_override_add.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp)
target_include_directories(test_override_add PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_override_add SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_override_add PRIVATE catch2_main)
wowee_test_link_glm(test_override_add)
add_test(NAME override_add COMMAND test_override_add)
register_test_target(test_override_add)

# ── test_asset_manifest_load ───────────────────────────────────────────
# The 32 MB asset manifest, pinned so a change to how it is read cannot change
# what it read. Skips when Data/manifest.json is not in the checkout.
add_executable(test_asset_manifest_load
    test_asset_manifest_load.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp)
target_include_directories(test_asset_manifest_load PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_asset_manifest_load SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_asset_manifest_load PRIVATE catch2_main)
wowee_test_link_glm(test_asset_manifest_load)
add_test(NAME asset_manifest_load COMMAND test_asset_manifest_load
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
register_test_target(test_asset_manifest_load)

# ── test_macro_text ──────────────────────────────────────────
# Reading a macro body. The action bar and the chat panel each had their own
# copy of the line walk, neither with a test.
wowee_add_test(test_macro_text
    SOURCES test_macro_text.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/ui/macro_text.cpp)

# ── test_water_surface_grid ──────────────────────────────────
# Projecting a world position onto a water surface's grid, which
# water_renderer.cpp did in four places and never tested.
wowee_add_test(test_water_surface_grid
    SOURCES test_water_surface_grid.cpp
            ${TEST_COMMON_SOURCES})
target_compile_definitions(test_water_surface_grid PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# ── test_dxt_block ───────────────────────────────────────────
# The colour half of a DXT block, decoded three times in blp_loader.cpp and
# never tested; the BLP tests stop at header validation.
wowee_add_test(test_dxt_block
    SOURCES test_dxt_block.cpp
            ${TEST_COMMON_SOURCES})

# ── test_vertex_layouts ──────────────────────────────────────
# The WMO and terrain vertex layouts against the shaders that read them. Each
# layout was stated three or four times, once with the stride and every offset
# as a literal; the shader source is the outside oracle.
add_executable(test_vertex_layouts
    test_vertex_layouts.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_vertex_layouts PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_vertex_layouts SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_vertex_layouts PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_vertex_layouts PRIVATE catch2_main)
wowee_test_link_glm(test_vertex_layouts)
add_test(NAME vertex_layouts COMMAND test_vertex_layouts)
register_test_target(test_vertex_layouts)

# ── test_movement_flags ──────────────────────────────────────
# What the movement flag word means. Two handlers spelled these out against
# their own copy of the flags; they now both ask MovementInfo. Header-only, so
# no sources beyond the common set.
wowee_add_test(test_movement_flags
    SOURCES test_movement_flags.cpp
            ${TEST_COMMON_SOURCES})

# ── test_attacker_state_layout ─────────────────────────────────────────
# SMSG_ATTACKERSTATEUPDATE for classic and TBC, pinned before the shared head
# was factored out. Same link set as the other two layout tests.
wowee_add_packet_test(test_attacker_state_layout)

# ── test_spell_damage_log_layout ───────────────────────────────────────
# SMSG_SPELLNONMELEEDAMAGELOG before WotLK, pinned before the Classic and TBC
# readers were merged. The expansions differ by one field - overkill - and
# reading it where it is absent shifts everything after it by four bytes.
wowee_add_packet_test(test_spell_damage_log_layout)

# ── test_prewotlk_build_packets ────────────────────────────────────────
# The three client packets Classic and TBC build identically, pinned before
# the builders were merged. Each is a WotLK packet minus a leading packed GUID
# or a trailing uint32, and sending the extra bytes fails silently.
wowee_add_packet_test(test_prewotlk_build_packets)

# ── test_item_query_layout ─────────────────────────────────────────────
# SMSG_ITEM_QUERY_SINGLE_RESPONSE for classic and TBC, pinned before the two
# readers were merged. Same link set as test_char_enum_layout.
wowee_add_packet_test(test_item_query_layout)

# ── test_guild_bank_list ───────────────────────────────────────────────
# SMSG_GUILD_BANK_LIST, whose tab-name block is optional and was gated on the
# wrong condition - so a tab query that answered with the names attached had
# every field after them read a block early, and the vault drew empty.
wowee_add_packet_test(test_guild_bank_list)

# ── test_guild_event_money ─────────────────────────────────────────────
# SMSG_GUILD_EVENT past type 13: the guild bank's events, and the balance they
# carry as sixteen hex digits. They used to reach guild chat verbatim.
wowee_add_packet_test(test_guild_event_money)

# ── test_gameobject_query_layout ───────────────────────────────────────
# SMSG_GAMEOBJECT_QUERY_RESPONSE, parsed three times, differing only in how
# many strings sit before the twenty-four data fields.
wowee_add_packet_test(test_gameobject_query_layout)

# ── test_guild_roster_layout ───────────────────────────────────────────
# SMSG_GUILD_ROSTER, parsed by three separate functions with no coverage at
# all. Same link set as test_char_enum_layout, and for the same reason.
wowee_add_packet_test(test_guild_roster_layout)

# ── test_char_enum_layout ──────────────────────────────────────────────
# SMSG_CHAR_ENUM, parsed by three separate functions with no coverage at all.
# Links the same set test_taxi_packets does: the classic and TBC parsers pull
# in the rest of the packet layer through their shared base.
wowee_add_packet_test(test_char_enum_layout)

# ── test_loot_response_packet ─────────────────────────────────────────
# The quest-item section is WotLK's, and whether the parser looks for it comes
# from this client's configured expansion rather than from the realm. A
# mismatch used to lose the whole response - regular items included - so a
# chest opened and no window came up.
wowee_add_packet_test(test_loot_response_packet)

# ── test_battlefield_status_packet ─────────────────────────────────────
# SMSG_BATTLEFIELD_STATUS, whose header was read two bytes short.
wowee_add_packet_test(test_battlefield_status_packet)

# ── test_tbc_monster_chat ──────────────────────────────────────────────
# TBC 2.4.3 SMSG_MESSAGECHAT wire layout for monster/raid-boss chat types.
wowee_add_packet_test(test_tbc_monster_chat)

# ── test_lfg_join_packet ─────────────────────────────────────
# Every field of CMSG_LFG_JOIN, which was wrong in every field and silent.
wowee_add_packet_test(test_lfg_join_packet)

# ── test_learn_talent_packet ─────────────────────────────────
# The rank field counts from zero on the wire and from one everywhere else.
wowee_add_packet_test(test_learn_talent_packet)

# ── test_item_query_sockets ─────────────────────────────────
# The socket block of the item query, which the layout sweep cannot reach.
wowee_add_packet_test(test_item_query_sockets)

# ── test_item_stat_names ────────────────────────────────────
# Which of the two stat-name tables answers for the five primaries. A random
# suffix rolls raw ITEM_MOD types and was reading the table that names only the
# extras, so every animal suffix listed no stats at all.
wowee_add_test(test_item_stat_names SOURCES test_item_stat_names.cpp)

# ── test_mail_packets ───────────────────────────────────────
wowee_add_packet_test(test_mail_packets)
target_compile_definitions(test_mail_packets PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# ── test_raid_target_packets ────────────────────────────────
wowee_add_packet_test(test_raid_target_packets)

# ── test_entity ──────────────────────────────────────────────
wowee_add_test(test_entity
    SOURCES test_entity.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/entity.cpp
            ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

# ── test_dbc_loader ──────────────────────────────────────────
add_executable(test_dbc_loader
    test_dbc_loader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
)
target_include_directories(test_dbc_loader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_loader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dbc_loader PRIVATE catch2_main)
add_test(NAME dbc_loader COMMAND test_dbc_loader)
register_test_target(test_dbc_loader)

# ── test_m2_structs ──────────────────────────────────────────
wowee_add_test(test_m2_structs
    SOURCES test_m2_structs.cpp
            ../src/rendering/m2_model_classifier.cpp)

wowee_add_test(test_character_material_policy
    SOURCES test_character_material_policy.cpp)
target_compile_definitions(test_character_material_policy PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Optional regression using locally extracted Bloodsurge assets.
wowee_add_test(test_weapon_material_assets
    SOURCES test_weapon_material_assets.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp)
set_tests_properties(weapon_material_assets PROPERTIES SKIP_RETURN_CODE 4)

# ── test_breath_attachment ───────────────────────────────────
# Authored data behind placing SpellVisualKit BreathEffect on attachment 17.
wowee_add_test(test_breath_attachment
    SOURCES test_breath_attachment.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
set_tests_properties(breath_attachment PROPERTIES SKIP_RETURN_CODE 4)

# ── test_broken_weapon_visibility ────────────────────────────
# The local player's weapons the original stops drawing when they break.
wowee_add_test(test_broken_weapon_visibility
    SOURCES test_broken_weapon_visibility.cpp)

# ── test_footfall_events ─────────────────────────────────────
# Per-foot footfall events that place footprints.
wowee_add_test(test_footfall_events
    SOURCES test_footfall_events.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
set_tests_properties(footfall_events PROPERTIES SKIP_RETURN_CODE 4)

# ── test_creature_sound_index ────────────────────────────────
# CreatureSoundData / FootstepTerrainLookup resolution against TBC tables.
wowee_add_test(test_creature_sound_index
    SOURCES test_creature_sound_index.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp)
set_tests_properties(creature_sound_index PROPERTIES SKIP_RETURN_CODE 4)

# ── test_audio_shard_e_m2events_loops ────────────────────────
# TBC 2.4.3 Audio Parity Shard E: M2 audio event tags ($SND, $DTH, $FSD, $TRD,
# $CSD, $SCD, $SMG, $SMD, $GO0..5, $GC0..3, $DSL, $DSO), DeathThudLookups.dbc,
# Material.dbc armor foley, drowning loop (3353/5736), and CreatureSoundData col 24 loops
add_executable(test_audio_shard_e_m2events_loops
    test_audio_shard_e_m2events_loops.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
)
target_include_directories(test_audio_shard_e_m2events_loops PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_audio_shard_e_m2events_loops SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_audio_shard_e_m2events_loops PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_audio_shard_e_m2events_loops PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_audio_shard_e_m2events_loops PRIVATE m)
endif()
wowee_test_link_glm(test_audio_shard_e_m2events_loops)
add_test(NAME audio_shard_e_m2events_loops COMMAND test_audio_shard_e_m2events_loops)
set_tests_properties(audio_shard_e_m2events_loops PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_audio_shard_e_m2events_loops)

# ── test_ready_stance_data ───────────────────────────────────
# AnimationData fallback and Bear.m2 sequences behind the melee idle.
wowee_add_test(test_ready_stance_data
    SOURCES test_ready_stance_data.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
set_tests_properties(ready_stance_data PROPERTIES SKIP_RETURN_CODE 4)

# ── test_char_section_regions ────────────────────────────────
# CharSections body regions by section/column vs the old file-name rule.
wowee_add_test(test_char_section_regions
    SOURCES test_char_section_regions.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/char_sections.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
set_tests_properties(char_section_regions PROPERTIES SKIP_RETURN_CODE 4)

# ── pick_mask (tool) ─────────────────────────────────────────
# Headless screen mask of WoWee's unit pick rule for a display and camera,
# built with the tests because it needs the same few pipeline sources.
add_executable(pick_mask
    ${CMAKE_SOURCE_DIR}/tools/pick_mask/pick_mask.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/rendering/unit_pick.cpp)
target_include_directories(pick_mask PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(pick_mask SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
wowee_test_link_glm(pick_mask)

# ── test_unit_pick ───────────────────────────────────────────
wowee_add_test(test_unit_pick
    SOURCES test_unit_pick.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/unit_pick.cpp)
set_tests_properties(unit_pick PROPERTIES SKIP_RETURN_CODE 4)

# ── test_m2_color_alpha ──────────────────────────────────────
# Loads the peasant lumberjack carry models (WotLK v264 + vanilla v256) and
# pins the M2 color-alpha track parsing that hides the duplicate wood bundle.
add_executable(test_m2_color_alpha
    test_m2_color_alpha.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_m2_color_alpha PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_color_alpha SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_m2_color_alpha PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_m2_color_alpha PRIVATE catch2_main)
wowee_test_link_glm(test_m2_color_alpha)
add_test(NAME m2_color_alpha COMMAND test_m2_color_alpha)
register_test_target(test_m2_color_alpha)

# ── test_m2_footstep_events ──────────────────────────────────
# Loads real WotLK v264 + vanilla v256 models and pins the $FSD footfall
# event parsing that syncs footstep audio to foot-strike keyframes.
add_executable(test_m2_footstep_events
    test_m2_footstep_events.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_m2_footstep_events PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_footstep_events SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_m2_footstep_events PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_m2_footstep_events PRIVATE catch2_main)
wowee_test_link_glm(test_m2_footstep_events)
add_test(NAME m2_footstep_events COMMAND test_m2_footstep_events)
register_test_target(test_m2_footstep_events)

# ── test_spell_launch_origin ─────────────────────────────────
add_executable(test_spell_launch_origin
    test_spell_launch_origin.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_spell_launch_origin PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_launch_origin SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_launch_origin PRIVATE catch2_main)
wowee_test_link_glm(test_spell_launch_origin)
add_test(NAME spell_launch_origin COMMAND test_spell_launch_origin)
register_test_target(test_spell_launch_origin)

# ── test_blp_loader ──────────────────────────────────────────
add_executable(test_blp_loader
    test_blp_loader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_loader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_loader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_blp_loader PRIVATE catch2_main)
add_test(NAME blp_loader COMMAND test_blp_loader)
register_test_target(test_blp_loader)

# ── test_dds_sidecar ─────────────────────────────────────────
# The block-compressed override the upscale pass writes. A DDS header read
# wrongly is not an error - it is a texture at the wrong size, or a mip chain
# that runs off the end of the file.
add_executable(test_dds_sidecar
    test_dds_sidecar.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
)
target_include_directories(test_dds_sidecar PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dds_sidecar SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dds_sidecar PRIVATE catch2_main)
add_test(NAME dds_sidecar COMMAND test_dds_sidecar)
register_test_target(test_dds_sidecar)

# ── test_blp_alpha_scan ──────────────────────────────────────
# M2 textures were decoded to RGBA8 so something could walk every fourth byte
# and learn whether the texture had any transparency. The block scan that
# replaced it has to answer the same, on real files rather than on the cases
# someone thought to write down.
add_executable(test_blp_alpha_scan
    test_blp_alpha_scan.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_alpha_scan PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_alpha_scan SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_blp_alpha_scan PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_blp_alpha_scan PRIVATE catch2_main)
add_test(NAME blp_alpha_scan COMMAND test_blp_alpha_scan)
register_test_target(test_blp_alpha_scan)

# ── test_blp_alpha_silhouette ────────────────────────────────
# A batch marked opaque does not read its texture's alpha, and M2 atlases carry
# alpha belonging to other layers. Keying on it put a hole in the middle of
# every Silverpine trunk, so the scan that tells a real silhouette from a
# leftover has to hold on both populations.
add_executable(test_blp_alpha_silhouette
    test_blp_alpha_silhouette.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_alpha_silhouette PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_alpha_silhouette SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_blp_alpha_silhouette PRIVATE WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_blp_alpha_silhouette PRIVATE catch2_main)
add_test(NAME blp_alpha_silhouette COMMAND test_blp_alpha_silhouette)
register_test_target(test_blp_alpha_silhouette)

# ── test_unit_size ───────────────────────────────────────────
# Build 8606 selection circle radius and model picking rules.
wowee_add_test(test_unit_size
    SOURCES test_unit_size.cpp)

# ── test_rider_pose ──────────────────────────────────────────
# Mounted units: rider seat poses, mount scale, create-block Flying splines.
wowee_add_test(test_rider_pose
    SOURCES test_rider_pose.cpp)

# ── test_upper_body_split ────────────────────────────────────
# Upper-body action split over locomotion (M2 SpineLow + AnimationData BodyFlags).
wowee_add_test(test_upper_body_split
    SOURCES test_upper_body_split.cpp)

# ── test_frustum ─────────────────────────────────────────────
wowee_add_test(test_frustum
    SOURCES test_frustum.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_rt_bvh ──────────────────────────────────────────────
# The hierarchy the software ray tracer walks, against a brute-force scan.
wowee_add_test(test_rt_bvh
    SOURCES test_rt_bvh.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/rt_bvh.cpp)

# ── test_recording_size ──────────────────────────────────────
# Header-only: the size a screen recording is encoded at.
wowee_add_test(test_recording_size
    SOURCES test_recording_size.cpp)

# ── test_volumetric_fog_math ─────────────────────────────────
# Header-only: where the fog volume's cells are, against where the shaders
# look for them.
wowee_add_test(test_volumetric_fog_math
    SOURCES test_volumetric_fog_math.cpp)

# ── test_weather_mist_math ───────────────────────────────────
# Header-only: soft-particle depth fade for weather mist quads against terrain.
wowee_add_test(test_weather_mist_math
    SOURCES test_weather_mist_math.cpp)

# ── test_packed_time ─────────────────────────────────────────
# Header-only domain logic: the one uint32 that carries a whole date, which
# four separate readers in this tree got wrong in four different ways.
add_executable(test_packed_time
    test_packed_time.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_packed_time PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_packed_time SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_packed_time PRIVATE catch2_main)
add_test(NAME packed_time COMMAND test_packed_time)
register_test_target(test_packed_time)

# ── test_m2_sequence_variation ───────────────────────────────
add_executable(test_m2_sequence_variation
    test_m2_sequence_variation.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
)
target_include_directories(test_m2_sequence_variation PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_sequence_variation SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_sequence_variation PRIVATE catch2_main)
wowee_test_link_glm(test_m2_sequence_variation)
add_test(NAME m2_sequence_variation COMMAND test_m2_sequence_variation)
register_test_target(test_m2_sequence_variation)

# ── test_animation_ids ───────────────────────────────────────
add_executable(test_animation_ids
    test_animation_ids.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/animation_ids.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
)
target_include_directories(test_animation_ids PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_animation_ids SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_animation_ids PRIVATE catch2_main)
add_test(NAME animation_ids COMMAND test_animation_ids)
wowee_test_link_glm(test_animation_ids)
register_test_target(test_animation_ids)

# ── test_locomotion_fsm ──────────────────────────────────────
add_executable(test_locomotion_fsm
    test_locomotion_fsm.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/locomotion_fsm.cpp
)
target_include_directories(test_locomotion_fsm PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_locomotion_fsm SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_locomotion_fsm PRIVATE catch2_main)
add_test(NAME locomotion_fsm COMMAND test_locomotion_fsm)
register_test_target(test_locomotion_fsm)

# ── test_possess_locomotion ──────────────────────────────────
add_executable(test_possess_locomotion
    test_possess_locomotion.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/locomotion_fsm.cpp
)
target_include_directories(test_possess_locomotion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_possess_locomotion SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_possess_locomotion PRIVATE catch2_main)
add_test(NAME possess_locomotion COMMAND test_possess_locomotion)
register_test_target(test_possess_locomotion)

# ── test_chat_filters ────────────────────────────────────────
add_executable(test_chat_filters
    test_chat_filters.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_chat_filters PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_filters SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_chat_filters PRIVATE catch2_main)
add_test(NAME chat_filters COMMAND test_chat_filters)
register_test_target(test_chat_filters)

# ── test_nameplate_stacking ──────────────────────────────────
add_executable(test_nameplate_stacking
    test_nameplate_stacking.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_nameplate_stacking PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_nameplate_stacking SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_nameplate_stacking PRIVATE catch2_main)
add_test(NAME nameplate_stacking COMMAND test_nameplate_stacking)
register_test_target(test_nameplate_stacking)

# ── test_combat_text_filter ──────────────────────────────────
add_executable(test_combat_text_filter
    test_combat_text_filter.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_combat_text_filter PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_combat_text_filter SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_combat_text_filter PRIVATE catch2_main)
add_test(NAME combat_text_filter COMMAND test_combat_text_filter)
register_test_target(test_combat_text_filter)

# ── test_combat_log_event ────────────────────────────────────
add_executable(test_combat_log_event
    test_combat_log_event.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_combat_log_event PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_combat_log_event SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_combat_log_event PRIVATE catch2_main)
add_test(NAME combat_log_event COMMAND test_combat_log_event)
register_test_target(test_combat_log_event)

# ── test_classic_combat_chat ─────────────────────────────────
add_executable(test_classic_combat_chat
    test_classic_combat_chat.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_classic_combat_chat PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_classic_combat_chat SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_classic_combat_chat PRIVATE catch2_main)
add_test(NAME classic_combat_chat COMMAND test_classic_combat_chat)
register_test_target(test_classic_combat_chat)

# ── test_damage_meter ────────────────────────────────────────
add_executable(test_damage_meter
    test_damage_meter.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_damage_meter PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_damage_meter SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_damage_meter PRIVATE catch2_main)
add_test(NAME damage_meter COMMAND test_damage_meter)
register_test_target(test_damage_meter)

# ── test_floating_combat_text ─────────────────────────────────
add_executable(test_floating_combat_text
    test_floating_combat_text.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_floating_combat_text PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_floating_combat_text SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_floating_combat_text PRIVATE catch2_main)
add_test(NAME floating_combat_text COMMAND test_floating_combat_text)
register_test_target(test_floating_combat_text)

# ── test_combat_fsm ──────────────────────────────────────────
add_executable(test_combat_fsm
    test_combat_fsm.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/combat_fsm.cpp
)
target_include_directories(test_combat_fsm PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_combat_fsm SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_combat_fsm PRIVATE catch2_main)
add_test(NAME combat_fsm COMMAND test_combat_fsm)
wowee_test_link_glm(test_combat_fsm)
register_test_target(test_combat_fsm)

# ── test_spell_cast_anim_policy ──────────────────────────────
add_executable(test_spell_cast_anim_policy
    test_spell_cast_anim_policy.cpp
)
target_include_directories(test_spell_cast_anim_policy PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_cast_anim_policy SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_cast_anim_policy PRIVATE catch2_main)
add_test(NAME spell_cast_anim_policy COMMAND test_spell_cast_anim_policy)
wowee_test_link_glm(test_spell_cast_anim_policy)
register_test_target(test_spell_cast_anim_policy)

# ── test_auto_repeat_stun_policy ─────────────────────────────
add_executable(test_auto_repeat_stun_policy
    test_auto_repeat_stun_policy.cpp
)
target_include_directories(test_auto_repeat_stun_policy PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_auto_repeat_stun_policy SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_auto_repeat_stun_policy PRIVATE catch2_main)
add_test(NAME auto_repeat_stun_policy COMMAND test_auto_repeat_stun_policy)
register_test_target(test_auto_repeat_stun_policy)

# ── test_activity_fsm ────────────────────────────────────────
add_executable(test_activity_fsm
    test_activity_fsm.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/activity_fsm.cpp
)
target_include_directories(test_activity_fsm PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_activity_fsm SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_activity_fsm PRIVATE catch2_main)
add_test(NAME activity_fsm COMMAND test_activity_fsm)
register_test_target(test_activity_fsm)

# NPC animator tests removed - NpcAnimator replaced by generic CharacterAnimator

# ── test_anim_capability ─────────────────────────────────────
# Header-only struct tests - no source files needed
add_executable(test_anim_capability
    test_anim_capability.cpp
)
target_include_directories(test_anim_capability PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_anim_capability SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_anim_capability PRIVATE catch2_main)
add_test(NAME anim_capability COMMAND test_anim_capability)
register_test_target(test_anim_capability)

# ── test_indoor_shadows ──────────────────────────────────────
wowee_add_test(test_indoor_shadows
    SOURCES test_indoor_shadows.cpp)

# ── test_tile_zone ──────────────────────────────────────────────
wowee_add_test(test_tile_zone
    SOURCES test_tile_zone.cpp)

# ── test_transport_components ────────────────────────────────
wowee_add_test(test_transport_components
    SOURCES test_transport_components.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/transport_clock_sync.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_animator.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

# ── test_world_map ────────────────────────────────────────────
wowee_add_test(test_world_map
    SOURCES test_world_map.cpp)

# ── test_world_map_coordinate_projection ──────────────────────
wowee_add_test(test_world_map_coordinate_projection
    SOURCES test_world_map_coordinate_projection.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp)

# ── test_world_map_map_resolver ───────────────────────────────
wowee_add_test(test_world_map_map_resolver
    SOURCES test_world_map_map_resolver.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/map_resolver.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_map_view_state_machine ─────────────────────────
wowee_add_test(test_world_map_view_state_machine
    SOURCES test_world_map_view_state_machine.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/view_state_machine.cpp)

# ── test_world_map_exploration_state ──────────────────────────
wowee_add_test(test_world_map_exploration_state
    SOURCES test_world_map_exploration_state.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/exploration_state.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp)

# ── test_world_map_navigator ──────────────────────────────────
wowee_add_test(test_world_map_navigator
    SOURCES test_world_map_navigator.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/map_navigator.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_map_zone_metadata ──────────────────────────────
wowee_add_test(test_world_map_zone_metadata
    SOURCES test_world_map_zone_metadata.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/zone_metadata.cpp)

# ── test_text_wrap ───────────────────────────────────────────
add_executable(test_text_wrap
    test_text_wrap.cpp
)
target_include_directories(test_text_wrap PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_wrap SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_text_wrap PRIVATE catch2_main)
add_test(NAME text_wrap COMMAND test_text_wrap)
register_test_target(test_text_wrap)

# ── test_edit_caret ──────────────────────────────────────────
add_executable(test_edit_caret
    test_edit_caret.cpp
)
target_include_directories(test_edit_caret PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_edit_caret SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_edit_caret PRIVATE catch2_main)
add_test(NAME edit_caret COMMAND test_edit_caret)
register_test_target(test_edit_caret)

# ── test_native_text_metrics ─────────────────────────────────
# GetStringWidth and line breaks as the original 2.4.3 client measures them,
# checked against numbers read off that client.
add_executable(test_native_text_metrics
    test_native_text_metrics.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/native_text_metrics.cpp
)
target_include_directories(test_native_text_metrics PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_native_text_metrics SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_native_text_metrics PRIVATE catch2_main)
add_test(NAME native_text_metrics COMMAND test_native_text_metrics)
register_test_target(test_native_text_metrics)

# ── test_chat_bubble_layout ──────────────────────────────────
# Speech bubble text colors, font pixel height, wrap width, and 9-slice/tail
# dimensions against TBC 2.4.3 (build 8606).
add_executable(test_chat_bubble_layout
    test_chat_bubble_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/native_text_metrics.cpp
)
target_include_directories(test_chat_bubble_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_bubble_layout SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_chat_bubble_layout PRIVATE catch2_main)
wowee_test_link_glm(test_chat_bubble_layout)
add_test(NAME chat_bubble_layout COMMAND test_chat_bubble_layout)
register_test_target(test_chat_bubble_layout)

# ── test_native_glyph_raster ─────────────────────────────────
# Interface glyph baseline, placement, 4-bit coverage and the FreeType 2.1.10
# rasterizer, as the original 2.4.3 client draws glyphs.
add_executable(test_native_glyph_raster
    test_native_glyph_raster.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/native_glyph_face.cpp
)
target_include_directories(test_native_glyph_raster PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_native_glyph_raster SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_native_glyph_raster PRIVATE catch2_main wowee_ft2110_grays)
add_test(NAME native_glyph_raster COMMAND test_native_glyph_raster)
register_test_target(test_native_glyph_raster)

# ── test_text_markup ─────────────────────────────────────────
add_executable(test_text_markup
    test_text_markup.cpp
)
target_include_directories(test_text_markup PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_markup SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_text_markup PRIVATE catch2_main)
add_test(NAME text_markup COMMAND test_text_markup)
register_test_target(test_text_markup)

# ── test_screen_vignette ─────────────────────────────────────
add_executable(test_screen_vignette
    test_screen_vignette.cpp
)
target_include_directories(test_screen_vignette PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_screen_vignette SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_screen_vignette PRIVATE catch2_main)
add_test(NAME screen_vignette COMMAND test_screen_vignette)
register_test_target(test_screen_vignette)

# ── test_simple_html ─────────────────────────────────────────
add_executable(test_simple_html
    test_simple_html.cpp
)
target_include_directories(test_simple_html PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_simple_html SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_simple_html PRIVATE catch2_main)
add_test(NAME simple_html COMMAND test_simple_html)
register_test_target(test_simple_html)

# ── test_link_hit ────────────────────────────────────────────
add_executable(test_link_hit
    test_link_hit.cpp
)
target_include_directories(test_link_hit PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_link_hit SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_link_hit PRIVATE catch2_main)
add_test(NAME link_hit COMMAND test_link_hit)
register_test_target(test_link_hit)

# ── test_minimap_projection ──────────────────────────────────
add_executable(test_minimap_projection
    test_minimap_projection.cpp
)
target_include_directories(test_minimap_projection PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_minimap_projection SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_minimap_projection PRIVATE catch2_main)
wowee_test_link_glm(test_minimap_projection)
add_test(NAME minimap_projection COMMAND test_minimap_projection)
register_test_target(test_minimap_projection)
register_test_target(test_text_wrap)

# ── test_chat_markup_parser ──────────────────────────────────
add_executable(test_chat_markup_parser
    test_chat_markup_parser.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/chat/chat_markup_parser.cpp
)
target_include_directories(test_chat_markup_parser PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_markup_parser SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_chat_markup_parser PRIVATE catch2_main)
add_test(NAME chat_markup_parser COMMAND test_chat_markup_parser)
register_test_target(test_chat_markup_parser)

# ── test_font_em_scale ───────────────────────────────────────
# The head/hhea read that makes a font height mean an em, as FrameXML means it,
# rather than the ascender-to-descender span ImGui fits into it. Absolute byte
# offsets into a file this client did not write, so they are pinned.
add_executable(test_font_em_scale
    test_font_em_scale.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/interface_fonts.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/native_text_metrics.cpp
)
target_include_directories(test_font_em_scale PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_font_em_scale SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_font_em_scale PRIVATE catch2_main imgui)
add_test(NAME font_em_scale COMMAND test_font_em_scale)
register_test_target(test_font_em_scale)

# ── test_quest_text ──────────────────────────────────────────
# Which of a quest's five strings holds the line a finished quest shows. The
# pick used to be "whichever is longer", which answered a different question.
wowee_add_test(test_quest_text SOURCES test_quest_text.cpp)

# ── test_interface_text_lines ────────────────────────────────
# How many lines a label takes, measured on demand rather than read off the
# last frame. The quest tracker sizes every row from that answer, and a stale
# zero drew each wrapped objective over the row beneath it.
add_executable(test_interface_text_lines
    test_interface_text_lines.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/interface_fonts.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/native_text_metrics.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/widget_tree.cpp
)
target_include_directories(test_interface_text_lines PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_interface_text_lines SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_interface_text_lines PRIVATE catch2_main imgui)
add_test(NAME interface_text_lines COMMAND test_interface_text_lines)
register_test_target(test_interface_text_lines)

# ── test_npc_flags ───────────────────────────────────────────
# UNIT_NPC_FLAGS bit by bit. A wrong one is invisible - the mask just always
# answers no - and NPC_FLAG_VENDOR was 0x04, a bit nothing sets, so no merchant
# ever read as one.
wowee_add_test(test_npc_flags SOURCES test_npc_flags.cpp)

# ── test_memory_pressure ─────────────────────────────────────
# The terrain back-off levels: severe must be a subset of pressure.
wowee_add_test(test_memory_pressure SOURCES test_memory_pressure.cpp)

# ── test_death_release ───────────────────────────────────────
# The automatic-release timer latched at death from PLAYER_FIELD_BYTES and
# reported by GetReleaseTimeRemaining; -1 picks the no-countdown popup text.
wowee_add_test(test_death_release SOURCES test_death_release.cpp)

# ── test_object_name_tooltip ─────────────────────────────────
# Floating label, default tooltip or none, from a generic object's template.
wowee_add_test(test_object_name_tooltip SOURCES test_object_name_tooltip.cpp)

# ── test_character_emitters ──────────────────────────────────
# Emitter-only model copy and fade rules for creature/player/weapon emitters.
wowee_add_test(test_character_emitters SOURCES test_character_emitters.cpp)

# ── test_unit_fade ───────────────────────────────────────────
# Corpse fade-out opacity ahead of removal.
wowee_add_test(test_unit_fade SOURCES test_unit_fade.cpp)

# -- test_unit_shadow -------------------------------------------
# TBC 2.4.3 ground blob shadow height D3DTOP_ADD fade and unit opacity scaling.
wowee_add_test(test_unit_shadow SOURCES test_unit_shadow.cpp)

# ── test_guild_charter_tabard ────────────────────────────────
# TBC 2.4.3 petition/charter wire layouts, tabard emblem compositing, and guild update fields.
wowee_add_packet_test(test_guild_charter_tabard
    SOURCES ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp)
set_tests_properties(guild_charter_tabard PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# ── test_summon_title ────────────────────────────────────────
# Companion / minion subtitle choice under summoned units.
wowee_add_test(test_summon_title SOURCES test_summon_title.cpp)

# ── test_scene_pick ──────────────────────────────────────────
# Which of ScenePick's answers a caller wants. closestGuid and resolve()
# disagree exactly where a wide object stands beside an NPC, which is where the
# vendor cursor was asking the wrong one.
wowee_add_test(test_scene_pick
    SOURCES test_scene_pick.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_plural_escape ───────────────────────────────────────
# WoW's |4singular:plural; escape, which nothing resolved - so the logout
# prompt read "5 |4Second:Seconds; until logout" and seventy-four other
# strings did the same.
add_executable(test_plural_escape
    test_plural_escape.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/plural_escape.cpp
)
target_include_directories(test_plural_escape PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_plural_escape SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_plural_escape PRIVATE catch2_main)
add_test(NAME plural_escape COMMAND test_plural_escape)
register_test_target(test_plural_escape)

# ── test_macro_evaluator ─────────────────────────────────────
add_executable(test_macro_evaluator
    test_macro_evaluator.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/chat/macro_evaluator.cpp
)
target_include_directories(test_macro_evaluator PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_macro_evaluator SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_macro_evaluator PRIVATE catch2_main)
add_test(NAME macro_evaluator COMMAND test_macro_evaluator)
register_test_target(test_macro_evaluator)


# ── test_gm_commands ─────────────────────────────────────────
add_executable(test_gm_commands
    test_gm_commands.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_gm_commands PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_gm_commands SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_gm_commands PRIVATE catch2_main)
add_test(NAME gm_commands COMMAND test_gm_commands)
register_test_target(test_gm_commands)

# ── test_open_formats ────────────────────────────────────────
wowee_add_test(test_open_formats
    SOURCES test_open_formats.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_terrain_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_open_format_emitter ─────────────────────────────────
# Locks in the asset_extract → wowee open-format conversion path.
add_executable(test_open_format_emitter
    test_open_format_emitter.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_extract/open_format_emitter.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_model.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_open_format_emitter PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
)
target_include_directories(test_open_format_emitter SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_open_format_emitter PRIVATE catch2_main)
wowee_test_link_glm(test_open_format_emitter)
add_test(NAME open_format_emitter COMMAND test_open_format_emitter)
register_test_target(test_open_format_emitter)

# ── test_frame_pacer ─────────────────────────────────────────
# Frame timing at 144Hz, where a millisecond is a seventh of the budget.
wowee_add_test(test_frame_pacer
    SOURCES test_frame_pacer.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_pacer.cpp
            ${TEST_COMMON_SOURCES})
if(WIN32)
    # Same winmm the client links, for the same two timer calls.
    target_link_libraries(test_frame_pacer PRIVATE winmm)
endif()

# ── test_draw_schedule ───────────────────────────────────────
# Which ticks of the main loop draw: the count, a host's request, the world.
wowee_add_test(test_draw_schedule
    SOURCES test_draw_schedule.cpp
            ${CMAKE_SOURCE_DIR}/src/core/draw_schedule.cpp
            ${TEST_COMMON_SOURCES})

# ── test_update_check ────────────────────────────────────────
# Version ordering for the update notice. No network: the ordering is the
# part that decides whether anybody is told anything.
add_executable(test_update_check
    test_update_check.cpp
    ${CMAKE_SOURCE_DIR}/src/core/update_check.cpp
    ${CMAKE_SOURCE_DIR}/src/core/https_get.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config_paths.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_update_check PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/generated   # version.hpp, written by wowee_version
)
if(TARGET wowee_version)
    add_dependencies(test_update_check wowee_version)
endif()
target_include_directories(test_update_check SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_update_check PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
if(WIN32)
    # https_get.cpp reads the Windows root certificate store.
    target_link_libraries(test_update_check PRIVATE crypt32)
endif()
wowee_test_link_glm(test_update_check)
add_test(NAME update_check COMMAND test_update_check)
register_test_target(test_update_check)

# ── test_realm_patches ───────────────────────────────────────
# What a realm may name and where its archives may land. No network: the
# naming and the parsing are the part that decides whether a manifest can
# reach outside the directory its realm was given.
add_executable(test_realm_patches
    test_realm_patches.cpp
    ${CMAKE_SOURCE_DIR}/src/core/realm_patches.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_realm_patches PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
)
target_include_directories(test_realm_patches SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_realm_patches PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_glm(test_realm_patches)
add_test(NAME realm_patches COMMAND test_realm_patches)
register_test_target(test_realm_patches)

# ── test_extract_progress ────────────────────────────────────
# Extraction is the long stage of a build, and the only one that can say how
# far through it is. Needs StormLib: it builds a real archive to extract.
if(STORMLIB_LIBRARY AND STORMLIB_INCLUDE_DIR)
    add_executable(test_extract_progress
        test_extract_progress.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/extractor.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/path_mapper.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/manifest_writer.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/open_format_emitter.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_model.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp
        ${TEST_COMMON_SOURCES}
    )
    target_include_directories(test_extract_progress PRIVATE
        ${TEST_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}
        ${STORMLIB_INCLUDE_DIR}
    )
    target_include_directories(test_extract_progress SYSTEM PRIVATE
        ${TEST_SYSTEM_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/extern/nlohmann
    )
    target_link_libraries(test_extract_progress PRIVATE catch2_main)
    wowee_test_link_glm(test_extract_progress)
    wowee_link_stormlib(test_extract_progress)
    # The one test that can skip its whole body: on Linux the archive it
    # writes to set itself up aborts inside Ubuntu's StormLib, so the case
    # SKIPs. Catch2 then exits 4 for "no tests ran" and ctest called that a
    # failure. Only this test needs the flag, and only this test gets it -
    # elsewhere an empty run is a test that lost its cases, which should fail.
    add_test(NAME extract_progress
             COMMAND test_extract_progress --allow-running-no-tests)
    register_test_target(test_extract_progress)
endif()

# ── test_camera ──────────────────────────────────────────────
wowee_add_test(test_camera
    SOURCES test_camera.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/camera.cpp
            ${TEST_COMMON_SOURCES})
if(TARGET Vulkan::Vulkan)
    target_link_libraries(test_camera PRIVATE Vulkan::Vulkan)
endif()

# ── test_install_probe ───────────────────────────────────────
# Which folder the archives are in, given whatever somebody pointed at. Links
# the probe alone: it is deliberately free of the extractor and the MPQ
# library, because the question is about directories.
add_executable(test_install_probe
    test_install_probe.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_manager/install_probe.cpp)
target_include_directories(test_install_probe PRIVATE ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)
target_include_directories(test_install_probe SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_install_probe PRIVATE catch2_main)
add_test(NAME install_probe COMMAND test_install_probe)
register_test_target(test_install_probe)

# ── test_gamepad ─────────────────────────────────────────────
# The stick arithmetic and the binding table. The table sits in its own file
# for exactly this reason: what applies it drives the camera and ImGui, and
# none of that is needed to ask whether a button has been bound twice.
add_executable(test_gamepad
    test_gamepad.cpp
    ${CMAKE_SOURCE_DIR}/src/core/gamepad.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/gamepad_bindings.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_gamepad PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_gamepad SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_gamepad PRIVATE catch2_main SDL3::SDL3)
wowee_test_link_glm(test_gamepad)
add_test(NAME gamepad COMMAND test_gamepad)
register_test_target(test_gamepad)

# ── test_camera_pivot ────────────────────────────────────────
# Header-only: the pivot arithmetic is a static member, so this needs SDL3's
# headers (camera_controller.hpp includes them) but none of its symbols.
add_executable(test_camera_pivot test_camera_pivot.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_camera_pivot PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_camera_pivot SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_camera_pivot PRIVATE catch2_main SDL3::SDL3)
wowee_test_link_glm(test_camera_pivot)
add_test(NAME camera_pivot COMMAND test_camera_pivot)
register_test_target(test_camera_pivot)

# ── test_gltf_terrain_bin ────────────────────────────────────
# The BIN chunk of a terrain .glb, packed byte for byte by two exporters.
# Checked against the glTF 2.0 layout rather than against the old code.
add_executable(test_gltf_terrain_bin
    test_gltf_terrain_bin.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_gltf_terrain_bin PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_gltf_terrain_bin SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_gltf_terrain_bin PRIVATE catch2_main)
wowee_test_link_glm(test_gltf_terrain_bin)
add_test(NAME gltf_terrain_bin COMMAND test_gltf_terrain_bin)
register_test_target(test_gltf_terrain_bin)

# ── test_editor_units (SQL escape, quest validation, …) ─────
add_executable(test_editor_units
    test_editor_units.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/sql_exporter.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/npc_spawner.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/quest_editor.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/content_pack.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/editor_brush.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/object_placer.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_editor_units PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_editor_units SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_editor_units PRIVATE catch2_main)
# npc_spawner.hpp pulls in <glm/glm.hpp>; link it when available so the
# test target builds on hosts where glm is system-installed (Homebrew etc).
wowee_test_link_glm(test_editor_units)
add_test(NAME editor_units COMMAND test_editor_units)
register_test_target(test_editor_units)

# ── test_expansion_profile ──────────────────────────────────
add_executable(test_expansion_profile
    test_expansion_profile.cpp
    ${CMAKE_SOURCE_DIR}/src/game/expansion_profile.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_expansion_profile PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_expansion_profile SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_expansion_profile PRIVATE catch2_main)
add_test(NAME expansion_profile COMMAND test_expansion_profile)
register_test_target(test_expansion_profile)

# ── test_buff_bar_layout ────────────────────────────────────
# Header-only layout arithmetic - no ImGui needed.
add_executable(test_buff_bar_layout
    test_buff_bar_layout.cpp
)
target_include_directories(test_buff_bar_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_buff_bar_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_buff_bar_layout PRIVATE catch2_main)
add_test(NAME buff_bar_layout COMMAND test_buff_bar_layout)
register_test_target(test_buff_bar_layout)

# ── test_dbc_layouts ────────────────────────────────────────
# Reads the layout files shipped in Data/expansions, so it needs the source dir.
add_executable(test_dbc_layouts
    test_dbc_layouts.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
)
target_include_directories(test_dbc_layouts PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_layouts SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_dbc_layouts PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_dbc_layouts PRIVATE catch2_main)
add_test(NAME dbc_layouts COMMAND test_dbc_layouts)
register_test_target(test_dbc_layouts)

# ── test_update_field_table ─────────────────────────────────
add_executable(test_update_field_table
    test_update_field_table.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp
)
target_include_directories(test_update_field_table PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_update_field_table SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_update_field_table PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_update_field_table PRIVATE catch2_main)
add_test(NAME update_field_table COMMAND test_update_field_table)
register_test_target(test_update_field_table)

# ── test_pet_action ─────────────────────────────────────────
add_executable(test_pet_action
    test_pet_action.cpp
)
target_include_directories(test_pet_action PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_pet_action SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_pet_action PRIVATE catch2_main)
add_test(NAME pet_action COMMAND test_pet_action)
register_test_target(test_pet_action)

# ── test_spell_classification ───────────────────────────────
add_executable(test_spell_classification
    test_spell_classification.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_spell_classification PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_classification SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_classification PRIVATE catch2_main)
add_test(NAME spell_classification COMMAND test_spell_classification)
register_test_target(test_spell_classification)

# ── test_realm_list ─────────────────────────────────────────
add_executable(test_realm_list
    test_realm_list.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_opcodes.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
)
target_include_directories(test_realm_list PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_realm_list SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_realm_list PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME realm_list COMMAND test_realm_list)
register_test_target(test_realm_list)

# ── test_quest_query_layout ─────────────────────────────────
# Where the strings start in the quest query response. Pure arithmetic against
# a body built the way the server writes it: reading from the wrong offset does
# not fail, it hands back the next string along and shifts everything after it.
add_executable(test_quest_query_layout test_quest_query_layout.cpp)
target_include_directories(test_quest_query_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_quest_query_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_quest_query_layout PRIVATE catch2_main)
add_test(NAME quest_query_layout COMMAND test_quest_query_layout)
register_test_target(test_quest_query_layout)

# ── test_quest_rewards ──────────────────────────────────────
wowee_add_packet_test(test_quest_rewards)

# ── test_inventory_sort ─────────────────────────────────────
add_executable(test_inventory_sort
    test_inventory_sort.cpp
    ${CMAKE_SOURCE_DIR}/src/game/inventory.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_inventory_sort PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_inventory_sort SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_inventory_sort PRIVATE catch2_main)
add_test(NAME inventory_sort COMMAND test_inventory_sort)
register_test_target(test_inventory_sort)

# ── test_quest_progress ─────────────────────────────────────
add_executable(test_quest_progress
    test_quest_progress.cpp
)
target_include_directories(test_quest_progress PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_quest_progress SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_quest_progress PRIVATE catch2_main)
add_test(NAME quest_progress COMMAND test_quest_progress)
register_test_target(test_quest_progress)

# ── ASAN / UBSan for test targets ────────────────────────────
if(WOWEE_ENABLE_ASAN AND NOT MSVC)
    foreach(_t IN LISTS ALL_TEST_TARGETS)
        target_compile_options(${_t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${_t} PRIVATE -fsanitize=address,undefined)
    endforeach()
    # catch2_main must also be compiled with the same flags
    target_compile_options(catch2_main PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(catch2_main PRIVATE -fsanitize=address,undefined)
    # ...and so must wowee_test_common, for the same reason: its objects are
    # linked straight into the sanitized test executables, and mixing
    # instrumented and uninstrumented objects is how ASAN starts reporting
    # nonsense.
    target_compile_options(wowee_test_common PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    message(STATUS "Test targets: ASAN + UBSan ENABLED")
endif()

# ── test_m2_draw_mode ────────────────────────────────────────
# Header-only and pure: a model's draw mode and the height it reports to the
# vertex shader.
wowee_add_test(test_m2_draw_mode
    SOURCES test_m2_draw_mode.cpp)

# ── test_m2_classifier_foliage ───────────────────────────────
# The name classifier's remaining flags (fires, forges, effects, portals,
# ground detail). Plants and banners keep their authored animation.
wowee_add_test(test_m2_classifier_foliage
    SOURCES test_m2_classifier_foliage.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_terrain_slope_limit ────────────────────────────────
# The 50 degree limit as it applies to the ground. It governed WMO and M2
# floors; the terrain query answers a height and no normal, so it was never
# applied there and any mountain could be walked straight up.
wowee_add_test(test_terrain_slope_limit
    SOURCES test_terrain_slope_limit.cpp)

# ── test_pinned_lru_cache ───────────────────────────────────
# The terrain tileset texture cache's rule: pinned entries stay, the least
# recently used unpinned ones go first, and only what is cached is counted.
# Header-only, so it needs no Vulkan.
wowee_add_test(test_pinned_lru_cache
    SOURCES test_pinned_lru_cache.cpp)

# ── test_descriptor_pool_chain ──────────────────────────────
# Terrain material descriptor pools: a set comes from an existing pool while
# one can serve, a pool is added only when none can. Header-only, no Vulkan.
wowee_add_test(test_descriptor_pool_chain
    SOURCES test_descriptor_pool_chain.cpp)

# ── test_work_settled_trigger ───────────────────────────────
# When freed heap pages go back to the system: once per burst of terrain
# streaming, after it has been over for the settle time. Header-only.
wowee_add_test(test_work_settled_trigger
    SOURCES test_work_settled_trigger.cpp)

# ── test_particle_density_floor ─────────────────────────────
# Particle density against the floor that holds a flame together. Applying
# the setting after the floor instead of before it takes every candle in the
# world out at the lowest setting.
wowee_add_test(test_particle_density_floor
    SOURCES test_particle_density_floor.cpp)

# ── test_m2_star_layer ──────────────────────────────────────
# Which batch of a sky model is its stars. The clouds, planets and nebulae
# of the same dome sit in the same directory, one texture holds both stars
# and clouds, and a floor doodad in Ulduar is named for stars without being
# a sky - so suppressing the wrong one deletes the sky instead of its stars.
wowee_add_test(test_m2_star_layer
    SOURCES test_m2_star_layer.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_calendar_packet ────────────────────────────────────
add_executable(test_calendar_packet
    test_calendar_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/game/calendar_data.cpp
)
target_include_directories(test_calendar_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_calendar_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_calendar_packet PRIVATE catch2_main ZLIB::ZLIB
                                                 OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_glm(test_calendar_packet)
add_test(NAME calendar_packet COMMAND test_calendar_packet)
register_test_target(test_calendar_packet)

# ── test_calendar_month ─────────────────────────────────────
add_executable(test_calendar_month test_calendar_month.cpp)
target_include_directories(test_calendar_month PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_calendar_month SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_calendar_month PRIVATE catch2_main)
add_test(NAME calendar_month COMMAND test_calendar_month)
register_test_target(test_calendar_month)

# ── test_catalog_entry_key ───────────────────────────────────
# Which field of a catalog entry is its id. Four commands guessed it from the
# field's name and disagreed; the format table now declares it. The oracle is
# each format's own --info handler, so the test reads the editor sources.
add_executable(test_catalog_entry_key
    test_catalog_entry_key.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/cli_format_table.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_catalog_entry_key PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_catalog_entry_key SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_compile_definitions(test_catalog_entry_key PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_catalog_entry_key PRIVATE catch2_main)
add_test(NAME catalog_entry_key COMMAND test_catalog_entry_key)
register_test_target(test_catalog_entry_key)

# ── test_catalog_subprocess ──────────────────────────────────
# How the catalog searches reach a file: they re-invoke this executable with
# the format's --info flag. Four commands carried the same four steps. The
# oracle for the quoting is POSIX sh, which the test runs.
add_executable(test_catalog_subprocess
    test_catalog_subprocess.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_catalog_subprocess PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_catalog_subprocess SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_catalog_subprocess PRIVATE catch2_main)
add_test(NAME catalog_subprocess COMMAND test_catalog_subprocess)
register_test_target(test_catalog_subprocess)

# ── test_cli_paths ───────────────────────────────────────────
# Finding the files of one format under a directory. Eleven commands walked
# the tree themselves for .wom alone. The oracle is a tree the test writes.
add_executable(test_cli_paths
    test_cli_paths.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_cli_paths PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_cli_paths SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_cli_paths PRIVATE catch2_main)
add_test(NAME cli_paths COMMAND test_cli_paths)
register_test_target(test_cli_paths)

# ── test_obj_parse ───────────────────────────────────────────
# Reading a Wavefront OBJ, which two importers each implemented. The oracle
# is the OBJ format: 1-based indices, negative indices relative to the pool
# as it stands, and three independently indexed pools.
add_executable(test_obj_parse
    test_obj_parse.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_obj_parse PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_obj_parse SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_obj_parse PRIVATE catch2_main)
wowee_test_link_glm(test_obj_parse)
add_test(NAME obj_parse COMMAND test_obj_parse)
register_test_target(test_obj_parse)

# ── test_model_bounds ────────────────────────────────────────
# The box and radius a .wom carries. Eighteen places computed them three
# different ways. The oracle is what the field means: M2Loader sets it from
# the M2 header's boundingRadius, measured from the model origin.
wowee_add_test(test_model_bounds
    SOURCES test_model_bounds.cpp
            ${TEST_COMMON_SOURCES})

# ── test_format_lookup ───────────────────────────────────────
# Finding a format by extension, which three commands each implemented.
# --fix-magic renames on the answer. The oracle is the table itself: every
# row's extension has to find that row.
add_executable(test_format_lookup
    test_format_lookup.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/cli_format_table.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_format_lookup PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_format_lookup SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_format_lookup PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_format_lookup PRIVATE catch2_main)
add_test(NAME format_lookup COMMAND test_format_lookup)
register_test_target(test_format_lookup)

# ── test_wmo_material_class ──────────────────────────────────
# Which WMO materials are glass. The oracle is the shipped WMO data: the
# MOMT flags the artist set, not the texture's file name.
add_executable(test_wmo_material_class
    test_wmo_material_class.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_wmo_material_class PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_wmo_material_class SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_wmo_material_class PRIVATE catch2_main)
wowee_test_link_glm(test_wmo_material_class)
add_test(NAME wmo_material_class COMMAND test_wmo_material_class)
register_test_target(test_wmo_material_class)

# ── test_asset_token_name ────────────────────────────────────
# Which part of an asset path a token check may read. A directory name
# poisons every token under it: Item/TextureComponents/LegLowerTexture
# spells "glow", so every leg and boot texture was being colour-keyed.
wowee_add_test(test_asset_token_name
    SOURCES test_asset_token_name.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_pom_quality_one_scale ──────────────────────────────
# Parallax quality is one scale and everywhere it is offered has to agree.
# The login screen offered two entries of a three entry setting and wrote the
# wrong index for the two it did offer, so its "High" asked for Medium.
add_executable(test_pom_quality_one_scale
    test_pom_quality_one_scale.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_pom_quality_one_scale PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_pom_quality_one_scale SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_pom_quality_one_scale PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_pom_quality_one_scale PRIVATE catch2_main)
add_test(NAME pom_quality_one_scale COMMAND test_pom_quality_one_scale)
register_test_target(test_pom_quality_one_scale)

# ── test_settings_apply_on_load ──────────────────────────────
# A graphics setting read from the config file has to reach something.
# Loading only filled the panel's pending fields, so a view distance chosen
# at the login screen was shown on the slider and never applied.
add_executable(test_settings_apply_on_load
    test_settings_apply_on_load.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_settings_apply_on_load PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_apply_on_load SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_settings_apply_on_load PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_settings_apply_on_load PRIVATE catch2_main)
add_test(NAME settings_apply_on_load COMMAND test_settings_apply_on_load)
register_test_target(test_settings_apply_on_load)

# ── test_light_coords ────────────────────────────────────────
# Where Light.dbc says a light volume is. The scale was 1.0 against a file
# storing thirty-sixths of a yard on mirrored, swapped, corner-origin axes,
# so no volume matched anywhere and every zone fell back to default light.
wowee_add_test(test_light_coords
    SOURCES test_light_coords.cpp
            ${TEST_COMMON_SOURCES})

# ── test_swim_wall ─────────────────────────────────────────────────────
# The shoreline rule a swimmer meets. Header-only, so it links nothing: a
# heightmap is a lambda here.
wowee_add_test(test_swim_wall SOURCES test_swim_wall.cpp)

# ── test_light_bands ─────────────────────────────────────────
# Which LightParams row and channel a light band belongs to, and where its
# fields are. The block mapping was off by one in both terms and the field
# indices by one, so 12024 of 15300 colour bands read as empty.
add_executable(test_light_bands
    test_light_bands.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_light_bands PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_light_bands SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_light_bands PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_light_bands PRIVATE catch2_main)
wowee_test_link_glm(test_light_bands)
add_test(NAME light_bands COMMAND test_light_bands)
register_test_target(test_light_bands)

# ── test_light_headroom ──────────────────────────────────────
# Keeping ambient + diffuse inside 1.0. 82% of the client's LightParams
# rows exceed it at noon, and per-channel clipping shifts hue: Mulgore's
# grass went searing yellow, Teldrassil's canopies magenta.
wowee_add_test(test_light_headroom
    SOURCES test_light_headroom.cpp
            ${TEST_COMMON_SOURCES})

# ── test_m2_view_distance ────────────────────────────────────
# How far one M2 instance draws. Three separate widenings - a size factor,
# an animation factor and the game object floor - each pushed past the view
# distance the player asked for, so trees and mailboxes hung in the air
# beyond where the terrain and the WMOs stop.
add_executable(test_m2_view_distance
    test_m2_view_distance.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_view_distance PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_view_distance SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_view_distance PRIVATE catch2_main)
add_test(NAME m2_view_distance COMMAND test_m2_view_distance)
register_test_target(test_m2_view_distance)

# ── test_light_volume_order ──────────────────────────────────
# Which of two overlapping light volumes is blended first. Equal weights
# are the ordinary case, not a coincidence, and an unstable sort decided
# them differently every time the list changed - so the sky model flipped
# frame to frame while walking.
add_executable(test_light_volume_order
    test_light_volume_order.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_light_volume_order PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_light_volume_order SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_light_volume_order PRIVATE catch2_main)
add_test(NAME light_volume_order COMMAND test_light_volume_order)
register_test_target(test_light_volume_order)

# ── test_m2_blend_mode ───────────────────────────────────────
# Whether an M2 batch is alpha tested. Additive batches were forced onto
# the cutout pipeline when their texture had no alpha, which drew every
# glow card as a flat opaque disc.
add_executable(test_m2_blend_mode
    test_m2_blend_mode.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_blend_mode PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_blend_mode SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_blend_mode PRIVATE catch2_main)
add_test(NAME m2_blend_mode COMMAND test_m2_blend_mode)
register_test_target(test_m2_blend_mode)

# ── test_slime_corpse_ground ─────────────────────────────────
add_executable(test_slime_corpse_ground
    test_slime_corpse_ground.cpp
)
target_include_directories(test_slime_corpse_ground PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_slime_corpse_ground SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/extern
)
target_link_libraries(test_slime_corpse_ground PRIVATE catch2_main)
wowee_test_link_glm(test_slime_corpse_ground)
add_test(NAME slime_corpse_ground COMMAND test_slime_corpse_ground)
register_test_target(test_slime_corpse_ground)

# ── test_m2_transparent_sort ─────────────────────────────────
add_executable(test_m2_transparent_sort
    test_m2_transparent_sort.cpp
)
target_include_directories(test_m2_transparent_sort PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_transparent_sort SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/extern
)
target_link_libraries(test_m2_transparent_sort PRIVATE catch2_main)
add_test(NAME m2_transparent_sort COMMAND test_m2_transparent_sort)
register_test_target(test_m2_transparent_sort)

# -- test_m2_particle_priority_order --------------------------
add_executable(test_m2_particle_priority_order
    test_m2_particle_priority_order.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
)
target_include_directories(test_m2_particle_priority_order PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_particle_priority_order SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_m2_particle_priority_order PRIVATE catch2_main)
wowee_test_link_glm(test_m2_particle_priority_order)
add_test(NAME m2_particle_priority_order COMMAND test_m2_particle_priority_order)
register_test_target(test_m2_particle_priority_order)

# ── test_m2_ground_detail_material ───────────────────────────
# TBC 2.4.3 ground-effect detail doodad UV clamping, mip-0 sampling, and
# disjoint two-pass core cutout + soft fringe alpha partitioning.
add_executable(test_m2_ground_detail_material
    test_m2_ground_detail_material.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp)
target_include_directories(test_m2_ground_detail_material PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_ground_detail_material SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_ground_detail_material PRIVATE catch2_main)
wowee_test_link_glm(test_m2_ground_detail_material)
add_test(NAME m2_ground_detail_material COMMAND test_m2_ground_detail_material)
register_test_target(test_m2_ground_detail_material)

# ── test_chain_effect ────────────────────────────────────────
# SpellChainEffects beam rules: texture repeats and scroll, Combo strands,
# noise radius, as measured against build 8606.
add_executable(test_chain_effect
    test_chain_effect.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_chain_effect PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chain_effect SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_chain_effect PRIVATE catch2_main)
wowee_test_link_glm(test_chain_effect)
add_test(NAME chain_effect COMMAND test_chain_effect)
register_test_target(test_chain_effect)

# ── test_missile_homing ──────────────────────────────────────
# Homing spell/ranged missile pursuit math: lateral curve, tangent orientation,
# closing/fleeing arrival timing, despawn fallback, and edge cases.
add_executable(test_missile_homing
    test_missile_homing.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_missile_homing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_missile_homing SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_missile_homing PRIVATE catch2_main)
wowee_test_link_glm(test_missile_homing)
add_test(NAME missile_homing COMMAND test_missile_homing)
register_test_target(test_missile_homing)

# ── test_m2_glow_card ────────────────────────────────────────
# What the renderer does with a glow-card batch. Three decisions the two
# render passes each made for themselves, in expressions identical down to
# the constants; a batch is skipped by one pass and drawn by the other, so
# drift there draws the card twice or never.
add_executable(test_m2_glow_card
    test_m2_glow_card.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_glow_card PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_glow_card SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_glow_card PRIVATE catch2_main)
add_test(NAME m2_glow_card COMMAND test_m2_glow_card)
register_test_target(test_m2_glow_card)

# ── test_m2_color_track ──────────────────────────────────────
# Where an M2 colour track's first key is. WotLK nests an array per
# sequence; vanilla points straight at the values. Reading one as the other
# gives a plausible colour rather than a failure.
add_executable(test_m2_color_track
    test_m2_color_track.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_color_track PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_color_track SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_color_track PRIVATE catch2_main)
add_test(NAME m2_color_track COMMAND test_m2_color_track)
register_test_target(test_m2_color_track)

# ── test_dbc_layout_columns ──────────────────────────────────
# Every column a layout names has to exist in the file it describes. A DBC
# asked for a field past the end answers zero for every row, forever, which
# is how the light bands read as empty for as long as they did.
add_executable(test_dbc_layout_columns
    test_dbc_layout_columns.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_dbc_layout_columns PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_layout_columns SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_dbc_layout_columns PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_dbc_layout_columns PRIVATE catch2_main)
add_test(NAME dbc_layout_columns COMMAND test_dbc_layout_columns)
register_test_target(test_dbc_layout_columns)

# ── test_update_field_indices ────────────────────────────────
# Update field slot numbers against AzerothCore's UpdateFields.h. Reading
# the wrong slot returns a neighbouring field, usually zero for a guid, so
# the feature looks unsent rather than misread.
add_executable(test_update_field_indices
    test_update_field_indices.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_update_field_indices PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_update_field_indices SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_update_field_indices PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_update_field_indices PRIVATE catch2_main)
add_test(NAME update_field_indices COMMAND test_update_field_indices)
register_test_target(test_update_field_indices)

# ── test_opcode_tables ───────────────────────────────────────
# Opcode numbers and the structure around them. All 1306 WotLK numbers were
# checked against AzerothCore's Opcodes.h and agreed; this holds them there
# and pins the _extends inheritance the smaller tables rely on.
add_executable(test_opcode_tables
    test_opcode_tables.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_opcode_tables PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_opcode_tables SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_opcode_tables PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_opcode_tables PRIVATE catch2_main)
add_test(NAME opcode_tables COMMAND test_opcode_tables)
register_test_target(test_opcode_tables)

# ── test_movement_flag_bits ──────────────────────────────────
# Movement flag bits against AzerothCore's UnitDefines.h. FEATHER_FALL and
# WATER_WALK sat on PENDING_STOP and PENDING_STRAFE_STOP, so the client
# asserted a pending stop in every packet while those states were active.
wowee_add_test(test_movement_flag_bits
    SOURCES test_movement_flag_bits.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spell_icon_columns ──────────────────────────────────
# Which columns of SpellIcon.dbc hold the id and the path, against the shipped
# file. Five places carried their own copy of these two numbers, and a wrong
# column answers empty for every row rather than failing.
add_executable(test_spell_icon_columns
    test_spell_icon_columns.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_spell_icon_columns PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_icon_columns SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_spell_icon_columns PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_spell_icon_columns PRIVATE catch2_main)
wowee_test_link_glm(test_spell_icon_columns)
add_test(NAME spell_icon_columns COMMAND test_spell_icon_columns)
register_test_target(test_spell_icon_columns)

# ── test_json_table_scan ─────────────────────────────────────
# The scanner both expansion table loaders now share. The value parser is the
# point: stoul on "0x12" in base ten answers 0 without raising, and 0 is a
# real opcode and a real update field index.
wowee_add_test(test_json_table_scan
    SOURCES test_json_table_scan.cpp
            ${TEST_COMMON_SOURCES})

# ── test_auction_slot_filter ─────────────────────────────────
# The auction house's equipment-slot filter. FrameXML numbers the rows it is
# given from one, so the number that comes back is a position in the subset
# offered for that class rather than in the whole slot table.
wowee_add_test(test_auction_slot_filter
    SOURCES test_auction_slot_filter.cpp
            ${TEST_COMMON_SOURCES})

# ── test_auction_sell_slot ───────────────────────────────────
# The Auctions tab's sell slot: the items 2.4.3 refuses there, and what a click
# does with the cursor and with the item the slot holds.
wowee_add_test(test_auction_sell_slot
    SOURCES test_auction_sell_slot.cpp)

# ── test_binding_file ────────────────────────────────────────
# The saved key bindings file the key binding panel writes and every start
# reads back.
wowee_add_test(test_binding_file
    SOURCES test_binding_file.cpp)

# Production manager and its authoritative controller defaults, without Lua.
wowee_add_test(test_binding_commands
    SOURCES test_binding_commands.cpp
        ${CMAKE_SOURCE_DIR}/src/ui/keybinding_manager.cpp
        ${CMAKE_SOURCE_DIR}/src/core/session_replay.cpp
        ${CMAKE_SOURCE_DIR}/src/ui/gamepad_bindings.cpp
        ${TEST_COMMON_SOURCES})
target_compile_features(test_binding_commands PRIVATE cxx_std_20)
target_link_libraries(test_binding_commands PRIVATE imgui SDL3::SDL3)

# ── test_tab_target ──────────────────────────────────────────
# Which units Tab and TargetNearestEnemy may pick: hostile and neutral alike,
# but not friendly units, critters, or units the server marks unselectable,
# unattackable or immune to players.
wowee_add_test(test_tab_target
    SOURCES test_tab_target.cpp)

# ── test_player_model_path ───────────────────────────────────
# Which body a character wears. Gender alone does not answer it: a nonbinary
# character picks one, and the preview, the world spawn and the skin textures
# each read that choice differently.
wowee_add_test(test_player_model_path
    SOURCES test_player_model_path.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/character.cpp)

# ── test_equipment_hash ──────────────────────────────────────
# The fingerprint a cache redraws on when the outfit changes. Two copies
# existed, each deciding for itself which fields change how an item looks.
wowee_add_test(test_equipment_hash
    SOURCES test_equipment_hash.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/character.cpp)

# ── test_quest_giver_status ──────────────────────────────────
# DIALOG_STATUS_* and the mark it draws. Five of the eleven values had no name,
# and a value with no name drew nothing at all.
wowee_add_test(test_quest_giver_status
    SOURCES test_quest_giver_status.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_geometry ──────────────────────────────────
# The ray, box and focus tests every collision query is built from, plus 3D
# beveled-box stair/wall/pedestal stepping and shipped Sunwell WMO stairs.
wowee_add_test(test_collision_geometry
    SOURCES test_collision_geometry.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_body_mover ──────────────────────────────────────────
# The on-foot body mover: walls slid along, steps, ledges, steep faces, falls.
wowee_add_test(test_body_mover
    SOURCES test_body_mover.cpp
            ${TEST_COMMON_SOURCES})

# ── test_entity_floor_arbitration ────────────────────────────
# Grounded-unit vertical placement across terrain, WMO and M2 doodad floors.
wowee_add_test(test_entity_floor_arbitration
    SOURCES test_entity_floor_arbitration.cpp
            ${TEST_COMMON_SOURCES})

# ── test_race_gender_suffix ──────────────────────────────────
# The two-letter race code per-race models are suffixed with. Written out twice
# - the helmet resolver and the shoulder attachment - and a wrong suffix reads
# as "no per-race cut" rather than as an error.
wowee_add_test(test_race_gender_suffix
    SOURCES test_race_gender_suffix.cpp
            ${TEST_COMMON_SOURCES})

# ── test_melee_anim_chains ───────────────────────────────────
# The attack animation fallback chains, which were written out twice - in the
# controller that plays them and in the probe that reports what a model can do.
wowee_add_test(test_melee_anim_chains
    SOURCES test_melee_anim_chains.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sample_pick ─────────────────────────────────────────
# Which of a sound bank's samples to play. Three banks wrote out the same
# loop, and its one rule - choose among the loaded ones - is a one-character
# difference from silence.
wowee_add_test(test_sample_pick
    SOURCES test_sample_pick.cpp
            ${TEST_COMMON_SOURCES})

# ── test_footstep_paths ──────────────────────────────────────
# The names the footstep sounds are stored under. Six families, none derivable
# from another, and a name that stops matching the archive is silent.
wowee_add_test(test_footstep_paths
    SOURCES test_footstep_paths.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sun_direction ───────────────────────────────────────
# The sky mirrored a sun below the horizon back up into it, and the lens flare
# is the only thing that asks where the sun is - so the mirror invented one for
# it to draw around at night.
wowee_add_test(test_sun_direction
    SOURCES test_sun_direction.cpp
            ${TEST_COMMON_SOURCES})

wowee_add_test(test_night_sky
    SOURCES test_night_sky.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${TEST_COMMON_SOURCES})

wowee_add_test(test_sidedisc2_sky_fog_water_amb
    SOURCES test_sidedisc2_sky_fog_water_amb.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${TEST_COMMON_SOURCES})

wowee_add_test(test_sidedisc5_chapel_skybox_clouds
    SOURCES test_sidedisc5_chapel_skybox_clouds.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

wowee_add_test(test_sidedisc6_sun_wmo_outofgroup
    SOURCES test_sidedisc6_sun_wmo_outofgroup.cpp
            ${TEST_COMMON_SOURCES})

# ── test_placement_transform ─────────────────────────────────
# The model matrix a doodad or a building placement becomes. Nothing on flat
# ground can tell the six composition orders apart, so this checks four real
# placements that carry pitch or roll against the world-space bounding boxes
# their own MODF records hold.
wowee_add_test(test_placement_transform
    SOURCES test_placement_transform.cpp
            ${TEST_COMMON_SOURCES})

# ── test_wmo_group_path ──────────────────────────────────────
# The names a WMO's group file might carry. Five loaders tried different
# numbers of them, so a building spelled ".WMO" loaded its interior on some
# paths and silently did not on others.
wowee_add_test(test_wmo_group_path
    SOURCES test_wmo_group_path.cpp
            ${TEST_COMMON_SOURCES})

# ── test_env_flag ────────────────────────────────────────────
# Reading a boolean out of an environment variable. Five files had their own
# copy and two rules: one read "off" as enabled because it tested only the
# first character.
wowee_add_test(test_env_flag
    SOURCES test_env_flag.cpp
            ${TEST_COMMON_SOURCES})

# ── test_inventory_count ─────────────────────────────────────
# How many of an item the bags hold. Counted in five places with two rules:
# the Lua bindings read an occupied slot with a zero stack as one item and the
# client's own counters read it as none, so a reagent could be in the bags and
# absent from the crafting check at the same time.
wowee_add_test(test_inventory_count
    SOURCES test_inventory_count.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/inventory.cpp)

# ── test_gather_spells ───────────────────────────────────────
# The mining and herbalism rank ids, which were written out four times across
# two files. A list that gains a rank in one copy and not the others leaves the
# player unable to gather with that rank, silently.
wowee_add_test(test_gather_spells
    SOURCES test_gather_spells.cpp
            ${TEST_COMMON_SOURCES})

# ── test_group_list_parse ────────────────────────────────────
# SMSG_GROUP_LIST built as the server writes it and read back, in both its
# shapes. The dungeon finder shape was read a byte long - a seventh field that
# is never sent - so every member of every finder group came out shifted and
# the member count was three bytes of the real count plus a letter of a name.
wowee_add_packet_test(test_group_list_parse)

# ── test_party_wire_codes ────────────────────────────────────
# Party operation and result codes against AzerothCore. PARTY_OP_SWAP is 4
# and SWAP was declared 3, which is not an operation at all, so the field
# could never be recognised as a swap.
wowee_add_test(test_party_wire_codes
    SOURCES test_party_wire_codes.cpp
            ${TEST_COMMON_SOURCES})

# ── test_raid_roster_order ───────────────────────────────────
# raid1..raidN: the others in SMSG_GROUP_LIST order, the player last, as
# build 8606 numbers them. Indexing the member list alone left the player out.
wowee_add_test(test_raid_roster_order
    SOURCES test_raid_roster_order.cpp
            ${TEST_COMMON_SOURCES})

# ── test_stationery ──────────────────────────────────────────
# The letterhead a letter is written on. Answering nil for it drew the mail
# body's dark brown font on an empty black frame.
wowee_add_test(test_stationery
    SOURCES test_stationery.cpp
            ${TEST_COMMON_SOURCES})

# ── test_polygon_triangulate ─────────────────────────────────
# Ear clipping for quest blob outlines, which are regularly concave. The
# check is that the triangles cover the ring's own area and no more.
wowee_add_test(test_polygon_triangulate
    SOURCES test_polygon_triangulate.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/polygon_triangulate.cpp
            ${TEST_COMMON_SOURCES})

# ── test_raid_mark_names ─────────────────────────────────────
# The eight raid marker names, which /mark matches lowercase and the minimap
# prints capitalised. They were written out three times; the words the
# command accepts are now derived, so they are pinned here.
wowee_add_test(test_raid_mark_names
    SOURCES test_raid_mark_names.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spell_mod_ops ───────────────────────────────────────
# Spell modifier op numbers against AzerothCore's SpellDefines.h. Ops 0-19
# were right; from 20 the list was the Cataclysm one on a 3.3.5 head, so op
# 22 was named for dispel resistance where the server means a periodic.
wowee_add_test(test_spell_mod_ops
    SOURCES test_spell_mod_ops.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spell_cooldowns ─────────────────────────────────────
# Cross-rank and shared-category spell cooldown tracking (SpellCooldownState).
wowee_add_test(test_spell_cooldowns
    SOURCES test_spell_cooldowns.cpp
            ${TEST_COMMON_SOURCES})

# ── test_adt_truncation ──────────────────────────────────────
# What the ADT parser does with a file that lies about its own sizes. The
# chunk readers took a bare pointer and a length as separate arguments and
# trusted every caller's arithmetic; one of those sums wrapped, turning a
# four-byte MCAL into a memcpy length of 1.8e19. Malformed input only -- run
# under --asan, where an overrun fails rather than passing unnoticed.
wowee_add_test(test_adt_truncation
    SOURCES test_adt_truncation.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)

# ── test_ocean_water ─────────────────────────────────────────
# TBC ocean MCLQ tile visibility (0x80 fatigue flag vs 0x0F empty sentinel)
# and Map 530 Expansion01 North Sea tile coverage.
wowee_add_test(test_ocean_water
    SOURCES test_ocean_water.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)

# ── test_water_contacts_sync ─────────────────────────────────
# Per-frame UBO ring synchronization for WaterRenderer::updateContacts,
# updateWake, updateReflectionUBO, and DrawSchedule undrawn ticks.
if(NOT ANDROID)
    add_executable(test_water_contacts_sync
        test_water_contacts_sync.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>"
    )
    target_include_directories(test_water_contacts_sync PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_water_contacts_sync SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_water_contacts_sync PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_compile_features(test_water_contacts_sync PRIVATE cxx_std_20)
    target_link_libraries(test_water_contacts_sync PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_water_contacts_sync)
    target_link_directories(test_water_contacts_sync PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_water_contacts_sync PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_water_contacts_sync wowee)
    add_test(NAME water_contacts_sync COMMAND test_water_contacts_sync)
    register_test_target(test_water_contacts_sync)
endif()

# ── test_blp_truncation ──────────────────────────────────────
# What the BLP loader does with a texture that lies about its own sizes. The
# decompressors derived how much source to read from width and height and
# bounded only the destination, so a 4096x4096 DXT1 header with an eight-byte
# mip level read two megabytes out of an eight-byte buffer. Malformed input
# only -- run under --asan, where the overrun fails rather than passing.
wowee_add_test(test_blp_truncation
    SOURCES test_blp_truncation.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp)

# ── test_grass_blade_layout ────────────────────────────
# The C++ and GLSL views of a grass blade have to agree byte for byte, and a
# disagreement is silent: it compiles, passes validation, and renders the wrong
# thing. Header-only on purpose -- grass_blade.hpp needs nothing but glm, so
# this stays a fast test rather than one that drags in a Vulkan context.
wowee_add_test(test_grass_blade_layout
    SOURCES test_grass_blade_layout.cpp)

# ── test_adt_alpha ─────────────────────────────────────
# MCAL alpha maps, and the row and column at the end of a four-bit one that are
# not data. Left alone they put a hard line between every pair of chunks.
wowee_add_test(test_adt_alpha
    SOURCES test_adt_alpha.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wdt_loader.cpp)

# ── test_ground_clutter_scatter ────────────────────────
# TBC 2.4.3 ground-effect clutter density (N/256), patchy chunk sampling,
# monotonicity across density levels, and MCNK layer/noEffectDoodad/hole rules.
wowee_add_test(test_ground_clutter_scatter
    SOURCES test_ground_clutter_scatter.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)

# ── test_grass_terrain ─────────────────────────────────
# Whether grass grows at a point, answered from the ADT's own ground-effect
# ids rather than from a classifier of ours. Headless: the chunks are built by
# hand, so this needs no device, no tile and no world.
wowee_add_test(test_grass_terrain
    SOURCES test_grass_terrain.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_terrain.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp)

# ── test_grass_population ──────────────────────────────
# Blades generated from terrain suitability. Most of these cases are one
# property from different angles: a blade's identity comes from its world
# lattice cell and nothing else, so rebuilding the population as the player
# moves cannot shuffle the field.
wowee_add_test(test_grass_population
    SOURCES test_grass_population.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_population.cpp)

# ── test_grass_profile ─────────────────────────────────
# What grass looks like on a patch of ground, from the detail doodads the map
# places there. The asset names carry the classification, so nothing here knows
# what a zone is - a profile needing a per-zone correction would be the wrong
# shape entirely.
wowee_add_test(test_grass_profile
    SOURCES test_grass_profile.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp)

# ── test_grass_biomes ──────────────────────────────────
# The per-zone look table: parsing, subzone-over-zone matching, and that an
# override multiplies the scales and replaces the colours it names while
# leaving everything else the effect data derived.
wowee_add_test(test_grass_biomes
    SOURCES test_grass_biomes.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_biomes.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp)

# ── test_grass_clearing ────────────────────────────────
# The clearings the placed world presses into the grass: box distance, the
# cleared ring, the ease band, and the minimum across overlapping sources.
wowee_add_test(test_grass_clearing
    SOURCES test_grass_clearing.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_clearing.cpp)

# ── test_grass_cull_math ───────────────────────────────
# The frustum arithmetic the grass cull performs, run for a camera turned all
# the way round. Grass vanishing in one world direction is a claim about this
# and nothing else, and it is cheaper to measure than to reason about.
wowee_add_test(test_grass_cull_math
    SOURCES test_grass_cull_math.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_pass_ablation ───────────────────────────────
# The phase walk and the arithmetic of the ablation report. It is the only
# instrument that can attribute a frame on a driver that resolves every
# in-pass GPU timestamp to the same clock, so there is nothing else to check
# its numbers against.
wowee_add_test(test_pass_ablation
    SOURCES test_pass_ablation.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/pass_ablation.cpp)

# ── test_game_replay ─────────────────────────────────────────
# Server packets through GameHandler's own dispatch, against the real
# tables. GameHandler reaches into nearly every part of the client, so this
# links the client's own objects, minus its main, rather than a source list:
# nothing is compiled twice, and nothing here can drift from what the client
# is built from. The properties are read when the build is generated, so
# libraries the root file adds to the client after this directory are seen.
# The filter drops main by the object names Makefiles, Ninja, Xcode and Visual
# Studio give it; src/main.cpp is the only file of that name in the client.
if(NOT ANDROID)
    add_executable(test_game_replay test_game_replay.cpp test_game_replay_quests.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>")
    target_include_directories(test_game_replay PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_game_replay SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_game_replay PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_link_libraries(test_game_replay PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_game_replay)
    target_link_directories(test_game_replay PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_sources(test_game_replay PRIVATE test_game_replay_item_push.cpp)
    target_link_options(test_game_replay PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    target_sources(test_game_replay PRIVATE test_game_replay_cast_guids.cpp)
    add_dependencies(test_game_replay wowee)
    target_sources(test_game_replay PRIVATE test_game_replay_spell_execute.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_keyring.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_social.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_ready_check.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_channels.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_shard4_social_chat_lfg.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_melee_range.cpp)
    add_test(NAME game_replay COMMAND test_game_replay)
    target_sources(test_game_replay PRIVATE test_game_replay_energize.cpp)
    register_test_target(test_game_replay)
    target_sources(test_game_replay PRIVATE test_game_replay_spell_logs.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_flare_persistent_area.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_death.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_loot_attack.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_loot_switch.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_attack_events.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_loot_roll.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_transfer_abort.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_interact_range.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_meeting_stone.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_follow_sync.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_spell_power_cost.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_weapon_icons.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_warrior_charge.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_overpower.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_mirror_timer.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_warrior_combo_tooltip.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_floating_combat_text.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_go_facing.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_npc_talk.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_taxi.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_tbc_entities_movement.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_mount_poof.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_taxi_mount.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_move_acks.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_tbc_framexml_lod.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_economy_sweep.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_session_flags.cpp)

    # Same complete client objects as game_replay: never replace client classes
    # with test implementations or copy an input-routing branch into a seam.
    add_executable(test_input_integration test_input_integration.cpp test_addon_saved_variables.cpp
        test_wmo_stream_crash.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>")
    target_include_directories(test_input_integration PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_input_integration SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_input_integration PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_compile_features(test_input_integration PRIVATE cxx_std_20)
    target_link_libraries(test_input_integration PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_input_integration)
    target_link_directories(test_input_integration PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_input_integration PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_input_integration wowee)
    add_test(NAME input_integration COMMAND test_input_integration)
    register_test_target(test_input_integration)
endif()

# Finger pose selection for held equipment.
wowee_add_test(test_hand_grip SOURCES test_hand_grip.cpp)

# Weapon attachment changes own sheath animations; combat stance does not.
wowee_add_test(test_character_animator
    SOURCES test_character_animator.cpp ${TEST_COMMON_SOURCES}
        ${CMAKE_SOURCE_DIR}/src/rendering/animation/character_animator.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/animation/combat_fsm.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/animation/activity_fsm.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/animation/locomotion_fsm.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/animation/mount_fsm.cpp)

# A precompiled header for the test targets was tried here and removed: with
# ~140 executables each generating its own PCH, building them cost as much as
# the re-parsing it saved (950.8 s of CPU against 945.2 s without). The main
# target benefits because it is one target over 413 objects; the tests are the
# opposite shape. Do not re-add it without measuring.

# Expansion-specific spell failure normalization.
wowee_add_test(test_tbc_cast_results SOURCES test_tbc_cast_results.cpp)

# Cast bar words: object text, NO_CASTING_BAR_TEXT, spell name. Header-only.
wowee_add_test(test_cast_bar_text SOURCES test_cast_bar_text.cpp)

# Projected-texture M2 quads draped over the ground. Header-only.
wowee_add_test(test_projected_texture
    SOURCES test_projected_texture.cpp)

# Build 8606 indoor/outdoor unit & doodad light rig math and MCSH shadow lookup.
wowee_add_test(test_legacy_light_rig
    SOURCES test_legacy_light_rig.cpp)

# ── test_playable_animation ──────────────────────────────────
# Playable lookup stand-ins and the AnimationData chain behind them.
wowee_add_test(test_playable_animation
    SOURCES test_playable_animation.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
set_tests_properties(playable_animation PROPERTIES SKIP_RETURN_CODE 4)

# ── test_camera_shake_parity ─────────────────────────────────
# TBC 2.4.3 CameraShakes.dbc waveform evaluation, 3D distance attenuation,
# CreatureModelData FootstepShakeSize / DeathThudShakeSize, and M2 $DTH / $SHK.
wowee_add_test(test_camera_shake_parity
    SOURCES test_camera_shake_parity.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/rendering/camera_shake.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp)
target_compile_definitions(test_camera_shake_parity PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
set_tests_properties(camera_shake_parity PROPERTIES SKIP_RETURN_CODE 4)

# ── test_tbc_audio_coverage ──────────────────────────────────
# End-to-end TBC 2.4.3 audio coverage: headless PCM mix, WAV/MP3 decode,
# SoundEntries/UISoundLookups/ItemGroupSounds, ZoneMusic day/night & intro
# cooldowns, weather/underwater loops, M2 $WNG/$WGG wing events, weapons,
# SpellVisualKit sounds, GameObjectDisplayInfo sounds, NPCSounds, EmotesTextSound.
add_executable(test_tbc_audio_coverage
    test_tbc_audio_coverage.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/audio_coordinator.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/music_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/activity_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/mount_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/npc_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ambient_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ui_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/spell_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/movement_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/game/zone_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
)
target_include_directories(test_tbc_audio_coverage PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_tbc_audio_coverage SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_tbc_audio_coverage PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_tbc_audio_coverage PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_tbc_audio_coverage PRIVATE m)
endif()
wowee_test_link_glm(test_tbc_audio_coverage)
add_test(NAME tbc_audio_coverage COMMAND test_tbc_audio_coverage)
set_tests_properties(tbc_audio_coverage PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_tbc_audio_coverage)

# TBC 2.4.3 Audio Parity Shard B: SpellVisual MissileSound/AnimEventSoundID,
# stoppable StateKit/ChannelKit handles, and zero SpellSoundManager fallback pollution
if(TARGET wowee)
    add_executable(test_audio_shard_b_spells
        test_audio_shard_b_spells.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>")
    target_include_directories(test_audio_shard_b_spells PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_audio_shard_b_spells SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_audio_shard_b_spells PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_link_libraries(test_audio_shard_b_spells PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_audio_shard_b_spells)
    target_link_directories(test_audio_shard_b_spells PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_audio_shard_b_spells PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_audio_shard_b_spells wowee)
    add_test(NAME audio_shard_b_spells COMMAND test_audio_shard_b_spells)
    set_tests_properties(audio_shard_b_spells PROPERTIES SKIP_RETURN_CODE 4)
    register_test_target(test_audio_shard_b_spells)
endif()

if(TARGET wowee)
    add_executable(test_unusable_spell_click_audio
        test_unusable_spell_click_audio.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>")
    target_include_directories(test_unusable_spell_click_audio PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_unusable_spell_click_audio SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_unusable_spell_click_audio PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_link_libraries(test_unusable_spell_click_audio PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_unusable_spell_click_audio)
    target_link_directories(test_unusable_spell_click_audio PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_unusable_spell_click_audio PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_unusable_spell_click_audio wowee)
    add_test(NAME unusable_spell_click_audio COMMAND test_unusable_spell_click_audio)
    set_tests_properties(unusable_spell_click_audio PROPERTIES SKIP_RETURN_CODE 4)
    register_test_target(test_unusable_spell_click_audio)
endif()

# -- test_audio_shard_a_engine ---------------------------------
add_executable(test_audio_shard_a_engine
    test_audio_shard_a_engine.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/audio_coordinator.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/music_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/activity_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/mount_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/npc_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ambient_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ui_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/spell_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/movement_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/game/zone_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
)
target_include_directories(test_audio_shard_a_engine PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_audio_shard_a_engine SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_audio_shard_a_engine PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_audio_shard_a_engine PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_audio_shard_a_engine PRIVATE m)
endif()
wowee_test_link_glm(test_audio_shard_a_engine)
add_test(NAME audio_shard_a_engine COMMAND test_audio_shard_a_engine)
set_tests_properties(audio_shard_a_engine PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_audio_shard_a_engine)

# SpellVisualKit CharProc == 8 weapon swing trail parsing and ribbon decay tests
add_executable(test_weapon_trail
    test_weapon_trail.cpp
    ${CMAKE_SOURCE_DIR}/src/rendering/weapon_trail.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(test_weapon_trail PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_weapon_trail SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_weapon_trail PRIVATE catch2_main)
wowee_test_link_glm(test_weapon_trail)
add_test(NAME weapon_trail COMMAND test_weapon_trail)
set_tests_properties(weapon_trail PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_weapon_trail)

# TBC 2.4.3 Audio Shard C (GAP-05): WeaponSwingSounds2, 20-col WeaponImpactSounds,
# CreatureImpactType, SheatheSoundLookups/Material, $BWP/$BWR, 3D combat queue.
add_executable(test_audio_shard_c_combat
    test_audio_shard_c_combat.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
)
target_include_directories(test_audio_shard_c_combat PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_audio_shard_c_combat SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_audio_shard_c_combat PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_audio_shard_c_combat PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_audio_shard_c_combat PRIVATE m)
endif()
wowee_test_link_glm(test_audio_shard_c_combat)
add_test(NAME audio_shard_c_combat COMMAND test_audio_shard_c_combat)
set_tests_properties(audio_shard_c_combat PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_audio_shard_c_combat)

# CreatureDisplayInfoExtra.CanEquip player racial illusion tests
add_executable(test_player_illusion
    test_player_illusion.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(test_player_illusion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_player_illusion SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_player_illusion PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_player_illusion PRIVATE catch2_main)
add_test(NAME player_illusion COMMAND test_player_illusion)
set_tests_properties(player_illusion PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_player_illusion)

# Corpse aura & SpellVisualKit CharProc 13 death cleanup tests
add_executable(test_corpse_aura_kit
    test_corpse_aura_kit.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(test_corpse_aura_kit PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_corpse_aura_kit SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_corpse_aura_kit PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_corpse_aura_kit PRIVATE catch2_main)
wowee_test_link_glm(test_corpse_aura_kit)
add_test(NAME corpse_aura_kit COMMAND test_corpse_aura_kit)
set_tests_properties(corpse_aura_kit PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_corpse_aura_kit)

# Mirror image wire protocol & bare racial Character\* fallback tests
wowee_add_packet_test(test_mirror_image
    SOURCES ${CMAKE_SOURCE_DIR}/src/game/character.cpp)

# Channeled-spell caster hand glow / SpellVisual ChannelKit & M2 dedup parity tests
add_executable(test_channel_visual_parity
    test_channel_visual_parity.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
)
target_include_directories(test_channel_visual_parity PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_channel_visual_parity SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_channel_visual_parity PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_channel_visual_parity PRIVATE catch2_main)
wowee_test_link_glm(test_channel_visual_parity)
add_test(NAME channel_visual_parity COMMAND test_channel_visual_parity)
set_tests_properties(channel_visual_parity PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_channel_visual_parity)

# TBC 2.4.3 SpellMissileMotion.dbc Lua trajectory & parabolic arc parity tests
add_executable(test_spell_missile_motion
    test_spell_missile_motion.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/spell_missile_motion.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
)
target_include_directories(test_spell_missile_motion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_missile_motion SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_compile_definitions(test_spell_missile_motion PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_spell_missile_motion PRIVATE catch2_main lua51)
wowee_test_link_glm(test_spell_missile_motion)
add_test(NAME spell_missile_motion COMMAND test_spell_missile_motion)
set_tests_properties(spell_missile_motion PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_spell_missile_motion)

# Unit portrait background mode, preview FBO premultiplied/additive blend, & ghost/Wisp desaturation parity tests
add_executable(test_unit_portrait
    test_unit_portrait.cpp
    ${CMAKE_SOURCE_DIR}/src/rendering/vk_pipeline.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_unit_portrait PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_unit_portrait SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_unit_portrait PRIVATE catch2_main)
if(TARGET Vulkan::Vulkan)
    target_link_libraries(test_unit_portrait PRIVATE Vulkan::Vulkan)
endif()
add_test(NAME unit_portrait COMMAND test_unit_portrait)
register_test_target(test_unit_portrait)

# TBC 2.4.3 Network Sweep Shard 6: world/session/auth/tutorial/weather packets,
# UpdateFields.h indices, and bitflag policies
wowee_add_packet_test(test_net_sweep_shard6_session_flags
    SOURCES ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp)
target_compile_definitions(test_net_sweep_shard6_session_flags PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Ribbon-only spell M2 models (e.g. Gothik soul drain spells/zig_missile.m2)
add_executable(test_ribbon_only_spell_models
    test_ribbon_only_spell_models.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
)
target_include_directories(test_ribbon_only_spell_models PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_ribbon_only_spell_models SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_ribbon_only_spell_models PRIVATE catch2_main)
wowee_test_link_glm(test_ribbon_only_spell_models)
add_test(NAME ribbon_only_spell_models COMMAND test_ribbon_only_spell_models)
set_tests_properties(ribbon_only_spell_models PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_ribbon_only_spell_models)

# TBC 2.4.3 Audio Parity Shard D: VocalUISounds.dbc (641 rows + 58 GameErrors +
# SESound::IsPlaying handle gating), EmotesTextSound.dbc self-slash & $ESD
# Emotes.dbc col 6, and CreatureSoundData.dbc race/shapeshift/3D vocals without
# bogus *MainJump.wav fallbacks.
if(NOT ANDROID)
    add_executable(test_audio_shard_d_vocals_emotes
        test_audio_shard_d_vocals_emotes.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>"
    )
    target_include_directories(test_audio_shard_d_vocals_emotes PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_audio_shard_d_vocals_emotes SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_audio_shard_d_vocals_emotes PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_compile_features(test_audio_shard_d_vocals_emotes PRIVATE cxx_std_20)
    target_link_libraries(test_audio_shard_d_vocals_emotes PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_audio_shard_d_vocals_emotes)
    target_link_directories(test_audio_shard_d_vocals_emotes PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_audio_shard_d_vocals_emotes PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_audio_shard_d_vocals_emotes wowee)
    add_test(NAME audio_shard_d_vocals_emotes COMMAND test_audio_shard_d_vocals_emotes)
    set_tests_properties(audio_shard_d_vocals_emotes PROPERTIES SKIP_RETURN_CODE 4)
    register_test_target(test_audio_shard_d_vocals_emotes)
endif()

# TBC 2.4.3 Environmental Audio Shard 3: WorldStateZoneSounds.dbc overrides,
# AreaTable/WMOAreaTable parent & room audio inheritance, and live world-state
# ZoneMusic / SoundAmbience re-evaluation.
add_executable(test_worldstate_zone_sounds
    test_worldstate_zone_sounds.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/audio_coordinator.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/music_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/activity_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/mount_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/npc_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ambient_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ui_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/spell_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/movement_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/game/zone_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/stb_image_impl.cpp
)
target_include_directories(test_worldstate_zone_sounds PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_worldstate_zone_sounds SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_worldstate_zone_sounds PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_worldstate_zone_sounds PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_worldstate_zone_sounds PRIVATE m)
endif()
wowee_test_link_glm(test_worldstate_zone_sounds)
add_test(NAME worldstate_zone_sounds COMMAND test_worldstate_zone_sounds)
set_tests_properties(worldstate_zone_sounds PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_worldstate_zone_sounds)

# TBC 2.4.3 Environmental Audio Shard 2: SoundWaterType.dbc + LiquidType.dbc +
# ADT MCLQ / WMO MLIQ 3D liquid-body proximity & underwater loop parity.
if(NOT ANDROID)
    add_executable(test_env_audio_water_type
        test_env_audio_water_type.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>"
    )
    target_include_directories(test_env_audio_water_type PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_env_audio_water_type SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_env_audio_water_type PRIVATE
        WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_compile_features(test_env_audio_water_type PRIVATE cxx_std_20)
    target_link_libraries(test_env_audio_water_type PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_env_audio_water_type)
    target_link_directories(test_env_audio_water_type PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_link_options(test_env_audio_water_type PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    add_dependencies(test_env_audio_water_type wowee)
    add_test(NAME env_audio_water_type COMMAND test_env_audio_water_type)
    set_tests_properties(env_audio_water_type PROPERTIES SKIP_RETURN_CODE 4)
    register_test_target(test_env_audio_water_type)
endif()

# TBC 2.4.3 Environmental Reverb & Underwater Acoustic Parity (Shard 1):
# SoundProviderPreferences.dbc, SoundSamplePreferences.dbc, SoundEntries EAXDef,
# WMOAreaTable/AreaTable preset resolution, Sound_EnableReverb, and headless DSP verification.
add_executable(test_env_audio_reverb_underwater
    test_env_audio_reverb_underwater.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/audio_coordinator.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/music_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/activity_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/mount_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/npc_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ambient_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ui_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/spell_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/movement_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/game/zone_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
)
target_include_directories(test_env_audio_reverb_underwater PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_env_audio_reverb_underwater SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_env_audio_reverb_underwater PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_env_audio_reverb_underwater PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_env_audio_reverb_underwater PRIVATE m)
endif()
wowee_test_link_glm(test_env_audio_reverb_underwater)
add_test(NAME env_audio_reverb_underwater COMMAND test_env_audio_reverb_underwater)
set_tests_properties(env_audio_reverb_underwater PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_env_audio_reverb_underwater)

# Wave-2 Audio Side-Discovery Parity: Native 0.6081 * SoundEntries.vol music gain,
# simultaneous dual-decoder overlapping crossfade, Sound_EnableMusic=0 stream gate,
# and 3D DistanceCutoff pre-cull + M2 $DSO/$DSL authoritative loop modes.
add_executable(test_music_crossfade_loops
    test_music_crossfade_loops.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/audio/audio_engine.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/environment_reverb.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/sound_entries.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/audio_coordinator.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/music_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/footstep_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/creature_sound_index_assets.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/activity_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/mount_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/npc_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/player_voice_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ambient_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/ui_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/combat_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/spell_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/audio/movement_sound_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/game/zone_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manager.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/loose_file_reader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/memory_monitor.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/stb_image_impl.cpp
)
target_include_directories(test_music_crossfade_loops PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_music_crossfade_loops SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_definitions(test_music_crossfade_loops PRIVATE
    WOWEE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_music_crossfade_loops PRIVATE
    catch2_main ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_music_crossfade_loops PRIVATE m)
endif()
wowee_test_link_glm(test_music_crossfade_loops)
add_test(NAME music_crossfade_loops COMMAND test_music_crossfade_loops)
set_tests_properties(music_crossfade_loops PROPERTIES SKIP_RETURN_CODE 4)
register_test_target(test_music_crossfade_loops)

# Wave-3 M2 Creature Visibility & Geometry Parity: active server patrol spline
# live position (Ghaz'an 18105), CREATE_OBJECT2 vs CREATE_OBJECT Birth/Spawn gating
# (Ragnaros 11502), zero-CollisionHeight swimming depth fallback, and TBC M2 bounds.
wowee_add_test(test_m2_creature_visibility
    SOURCES test_m2_creature_visibility.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/entity.cpp
            ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)
set_tests_properties(m2_creature_visibility PROPERTIES SKIP_RETURN_CODE 4)

# WorldSocket auth-session encryption transition & large server header framing:
# exercises asyncPumpThread_ race between send(CMSG_AUTH_SESSION) and
# initEncryption(), split encrypted headers across the transition, pre-crypt
# plaintext SMSG_AUTH_RESPONSE rejections, TBC >32KB uint16 headers, and WotLK
# 5-byte (0x80) RC4 large headers.
add_executable(test_world_socket_framing
    test_world_socket_framing.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/world_socket.cpp
    # WorldSocket records the packets it hands on and sends (core/session_replay.hpp).
    ${CMAKE_SOURCE_DIR}/src/core/session_replay.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/network/socket.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/rc4.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/vanilla_crypt.cpp
    ${CMAKE_SOURCE_DIR}/src/game/opcode_table.cpp
)
target_include_directories(test_world_socket_framing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_world_socket_framing SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_world_socket_framing PRIVATE
    catch2_main OpenSSL::SSL OpenSSL::Crypto Threads::Threads SDL3::SDL3)
wowee_test_link_glm(test_world_socket_framing)
add_test(NAME world_socket_framing COMMAND test_world_socket_framing)
register_test_target(test_world_socket_framing)

# Auth/Realmlist TCPSocket build-aware AUTH_LOGON_PROOF (0x01) framing:
# exercises <6299 (26B), 6299..8088 (28B), and >=8089 (32B) fragmented &
# coalesced TCP reads followed by CMD_REALM_LIST (0x10), full SRP6 handshakes,
# and 2-byte vs split 4-byte failure responses.
add_executable(test_auth_framing
    test_auth_framing.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/tcp_socket.cpp
    ${CMAKE_SOURCE_DIR}/src/network/socket.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_handler.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_opcodes.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/srp.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/pin_auth.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/integrity.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
)
target_include_directories(test_auth_framing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_auth_framing SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_auth_framing PRIVATE
    catch2_main OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
wowee_test_link_glm(test_auth_framing)
add_test(NAME auth_framing COMMAND test_auth_framing)
register_test_target(test_auth_framing)

# Perf84 Shard C (Items 4 & 5): unit audio crossing/surface cache budgets,
# distant WMO transport render horizon culling, transform push deduplication,
# and vehicle MO_TRANSPORT origin path-inference guards.
wowee_add_test(test_perf84_gamehandler_spawn_queues
    SOURCES test_perf84_gamehandler_spawn_queues.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/transport_path_repository.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_clock_sync.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_animator.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp)

# M2 camera-space reflection sphere environment map UV (textureCoordLookup == -1)
# with top-down BLP V orientation, verified against Sunwell_Replica.m2 Submesh 3.
wowee_add_test(test_m2_env_map
    SOURCES test_m2_env_map.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

get_property(ALL_TEST_TARGETS GLOBAL PROPERTY WOWEE_ALL_TEST_TARGETS)
list(LENGTH ALL_TEST_TARGETS _wowee_test_target_count)
message(STATUS "Test targets registered: ${_wowee_test_target_count}")
