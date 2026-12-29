cmake_minimum_required(VERSION 3.16)
project(gtasa-3ds-texcache-convert CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
  add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

# Shared console encoder library compiled in C++98 with exact floating-point rounding.
add_library(gtasa_texcache STATIC
  core/texcache/texcache_convert.cpp
  core/texcache/texcache_pack.cpp
  core/texcache/texcache_generate.cpp
  core/texcache/etc1_fast.cpp
  core/rg_etc1/rg_etc1.cpp)
set_property(TARGET gtasa_texcache PROPERTY CXX_STANDARD 98)
if(MSVC)
  target_compile_options(gtasa_texcache PRIVATE /fp:precise)
else()
  target_compile_options(gtasa_texcache PRIVATE -ffp-contract=off)
endif()
target_include_directories(gtasa_texcache
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core/texcache
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core/rg_etc1)

find_package(Threads REQUIRED)

add_library(gtasa_ps2 STATIC
  src/ps2/ps2_disc.cpp
  src/ps2/ps2_models.cpp
  src/ps2/ps2_textures.cpp
  src/ps2/ps2_loose.cpp
  src/ps2/ps2_texts.cpp
  src/ps2/ps2_audio.cpp)
set_property(TARGET gtasa_ps2 PROPERTY CXX_STANDARD 17)
target_include_directories(gtasa_ps2
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/ps2)
target_link_libraries(gtasa_ps2 PUBLIC Threads::Threads)

add_library(gtasa_pc_downgrade STATIC
  src/pc_downgrade/jojodiff.cpp
  src/pc_downgrade/zip_reader.cpp
  src/pc_downgrade/pc_downgrade.cpp)
set_property(TARGET gtasa_pc_downgrade PROPERTY CXX_STANDARD 17)
target_include_directories(gtasa_pc_downgrade
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/pc_downgrade)
target_link_libraries(gtasa_pc_downgrade PUBLIC Threads::Threads)

add_library(gtasa_texcache_host STATIC
  src/texcache_host.cpp
  src/texcache_ui.cpp
  src/ps2/ps2_pipeline.cpp)
set_property(TARGET gtasa_texcache_host PROPERTY CXX_STANDARD 17)
target_include_directories(gtasa_texcache_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gtasa_texcache_host
  PUBLIC gtasa_texcache gtasa_ps2 gtasa_pc_downgrade Threads::Threads)
if(WIN32)
  target_link_libraries(gtasa_texcache_host PUBLIC advapi32 shell32)
endif()

add_executable(texcache-convert src/texcache_main.cpp)
set_property(TARGET texcache-convert PROPERTY CXX_STANDARD 17)
target_link_libraries(texcache-convert PRIVATE gtasa_texcache_host)

add_executable(etc1-bench src/etc1_bench.cpp)
set_property(TARGET etc1-bench PROPERTY CXX_STANDARD 17)
target_include_directories(etc1-bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core/rg_etc1)
target_link_libraries(etc1-bench PRIVATE gtasa_texcache_host)

include(CTest)
if(BUILD_TESTING)
  add_executable(texcache_test tests/texcache.cpp)
  set_property(TARGET texcache_test PROPERTY CXX_STANDARD 98)
  target_include_directories(texcache_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core/rg_etc1)
  target_link_libraries(texcache_test PRIVATE gtasa_texcache)
  add_test(NAME texcache COMMAND texcache_test)

  add_executable(etc1_fast_test tests/etc1_fast.cpp)
  set_property(TARGET etc1_fast_test PROPERTY CXX_STANDARD 98)
  target_include_directories(etc1_fast_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core/rg_etc1)
  target_link_libraries(etc1_fast_test PRIVATE gtasa_texcache)
  add_test(NAME etc1_fast COMMAND etc1_fast_test)

  if(NOT WIN32)
    add_executable(texcache_tool_test tests/texcache_tool.cpp)
    set_property(TARGET texcache_tool_test PROPERTY CXX_STANDARD 17)
    target_link_libraries(texcache_tool_test PRIVATE gtasa_texcache_host)
    add_test(NAME texcache_tool COMMAND texcache_tool_test ${CMAKE_CURRENT_BINARY_DIR}/texcache-tool-work)
  endif()

  add_executable(ps2_world_test tests/ps2_world_test.cpp)
  set_property(TARGET ps2_world_test PROPERTY CXX_STANDARD 17)
  target_link_libraries(ps2_world_test PRIVATE gtasa_ps2)
  add_test(NAME ps2_world COMMAND ps2_world_test)

  add_executable(ps2_loose_texts_test tests/ps2_loose_texts_test.cpp)
  set_property(TARGET ps2_loose_texts_test PROPERTY CXX_STANDARD 17)
  target_link_libraries(ps2_loose_texts_test PRIVATE gtasa_ps2)
  add_test(NAME ps2_loose_texts COMMAND ps2_loose_texts_test)

  add_executable(ps2_audio_test tests/ps2_audio_test.cpp)
  set_property(TARGET ps2_audio_test PROPERTY CXX_STANDARD 17)
  target_link_libraries(ps2_audio_test PRIVATE gtasa_ps2)
  add_test(NAME ps2_audio COMMAND ps2_audio_test)

  add_executable(pc_downgrade_test tests/pc_downgrade_test.cpp)
  set_property(TARGET pc_downgrade_test PROPERTY CXX_STANDARD 17)
  target_link_libraries(pc_downgrade_test PRIVATE gtasa_pc_downgrade)
  add_test(NAME pc_downgrade COMMAND pc_downgrade_test)

  add_executable(ps2_pipeline_test tests/ps2_pipeline_test.cpp)
  set_property(TARGET ps2_pipeline_test PROPERTY CXX_STANDARD 17)
  target_link_libraries(ps2_pipeline_test PRIVATE gtasa_texcache_host)
  add_test(NAME ps2_pipeline COMMAND ps2_pipeline_test $<TARGET_FILE:texcache-convert>)
endif()
