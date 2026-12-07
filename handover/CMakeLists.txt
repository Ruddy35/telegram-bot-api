# Live harness of hot handovers. It is built with TDLib of a telegram-bot-api checkout, whose CMake applies td-patches;
# td-patches/0003-hot-handover-sessions.patch must be there. See README.md.
cmake_minimum_required(VERSION 3.10 FATAL_ERROR)

project(HandoverHarness LANGUAGES CXX)

set(BOT_API_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "Directory of the telegram-bot-api sources")
if (NOT EXISTS "${BOT_API_SOURCE_DIR}/td-patches/0003-hot-handover-sessions.patch")
  message(FATAL_ERROR "Copy 0003-hot-handover-sessions.patch to ${BOT_API_SOURCE_DIR}/td-patches/")
endif()
add_subdirectory("${BOT_API_SOURCE_DIR}" bot-api EXCLUDE_FROM_ALL)

set(CMAKE_MODULE_PATH "${BOT_API_SOURCE_DIR}/td/CMake" ${CMAKE_MODULE_PATH})
include(TdSetUpCompiler)
td_set_up_compiler()

add_executable(handover-harness handover_harness.cpp fake_dc.h)
target_link_libraries(handover-harness PRIVATE tdclient tdcore tdmtproto tddb tdnet tdactor tdutils)

# Offline wire test of td-patch 0003: real TDLib against a fake DC, without network access.
add_executable(wire-test wire_test.cpp fake_dc.h)
target_link_libraries(wire-test PRIVATE tdclient tdcore tdmtproto tddb tdnet tdactor tdutils)
