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
add_library(gtasa_texcache_host STATIC
  src/texcache_host.cpp
  src/texcache_ui.cpp)
set_property(TARGET gtasa_texcache_host PROPERTY CXX_STANDARD 17)
target_include_directories(gtasa_texcache_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gtasa_texcache_host PUBLIC gtasa_texcache Threads::Threads)
if(WIN32)
  target_link_libraries(gtasa_texcache_host PUBLIC advapi32)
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
endif()
