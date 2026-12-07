# Offline tests of runtime changes of the number of main MTProto sessions: real TDLib against a fake DC.
# TDLib in td/ has td-patches 0001, 0002, 0003 and the prototype patches of this directory applied manually.
cmake_minimum_required(VERSION 3.10 FATAL_ERROR)

project(ElasticSessions LANGUAGES CXX)

add_subdirectory(td EXCLUDE_FROM_ALL)

set(CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/td/CMake" ${CMAKE_MODULE_PATH})
include(TdSetUpCompiler)
td_set_up_compiler()

add_executable(elastic-test elastic_test.cpp fake_dc.h)
target_link_libraries(elastic-test PRIVATE tdclient tdcore tdmtproto tddb tdnet tdactor tdutils)

# the wire test of td-patch 0003 (handover/wire_test.cpp, unchanged), as a regression check of the prototype patches
add_executable(wire-test wire_test.cpp fake_dc.h)
target_link_libraries(wire-test PRIVATE tdclient tdcore tdmtproto tddb tdnet tdactor tdutils)
