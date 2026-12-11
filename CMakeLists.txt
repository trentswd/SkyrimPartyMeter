cmake_minimum_required(VERSION 3.26)
project(SkyrimPartyMeter VERSION 0.1.49 LANGUAGES CXX ASM_MASM)

set(PARTY_METER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}")
include(cmake/Locales.cmake)
find_package(nlohmann_json 3.11 CONFIG REQUIRED)
find_package(ZLIB REQUIRED)

set(ENABLE_SKYRIM_VR OFF CACHE BOOL "")
set(FETCHCONTENT_SOURCE_DIR_HDE64 "${CMAKE_CURRENT_SOURCE_DIR}/third_party/MinHook")
add_subdirectory(third_party/CommonLibSSE-NG CommonLibSSE EXCLUDE_FROM_ALL)

add_library(Meter STATIC
    src/Meter.cpp
    src/BindingIndex.cpp
    src/MeleeLedger.cpp
    src/Localization.cpp
    src/FollowerEvidence.cpp
    src/JournalHistory.cpp
    src/BattleArchive.cpp
)
target_include_directories(Meter PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_features(Meter PUBLIC cxx_std_23)
target_compile_options(Meter PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/permissive-;/W4>")
target_link_libraries(Meter PUBLIC nlohmann_json::nlohmann_json PRIVATE ZLIB::ZLIB winsqlite3)

# Assemble separately from CommonLib's C++ compiler flags.
add_library(PartyPhysicalContact OBJECT src/PhysicalContact.asm)
set_source_files_properties(src/PhysicalContact.asm PROPERTIES COMPILE_OPTIONS "/nologo")
add_library(SkyrimPartyMeter SHARED
    src/Plugin.cpp src/Overlay.cpp src/ArchiveWorker.cpp
    $<TARGET_OBJECTS:PartyPhysicalContact>
)
target_compile_definitions(SkyrimPartyMeter PRIVATE PARTY_PHYSICAL_ENTRY WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(SkyrimPartyMeter PRIVATE Meter CommonLibSSE user32)

install(TARGETS SkyrimPartyMeter RUNTIME DESTINATION SKSE/Plugins)
install(FILES locales/en.json locales/zh.json DESTINATION SKSE/Plugins/SkyrimPartyMeter/locales)
install(FILES COPYING EXCEPTIONS.md CREDITS.txt DESTINATION licenses)
