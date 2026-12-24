# Live harness of hot handovers and offline tests of the TDLib patches of hot handovers. They are built with TDLib of a
# telegram-bot-api checkout, whose CMake applies td-patches: 0003-hot-handover-sessions.patch and
# 0004-successor-temp-key.patch of the repository, and the test-only patches handover/0006, handover/0007 and
# handover/0090, which must be copied to td-patches/ first (handover/Dockerfile does it inside the image). See README.md.
cmake_minimum_required(VERSION 3.10 FATAL_ERROR)

project(HandoverHarness LANGUAGES CXX)

set(BOT_API_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "Directory of the telegram-bot-api sources")
foreach (HANDOVER_PATCH 0003-hot-handover-sessions 0004-successor-temp-key 0006-test-only-fake-session-count
         0007-test-only-trust-test-rsa-key 0090-test-only-hold-hooks)
  if (NOT EXISTS "${BOT_API_SOURCE_DIR}/td-patches/${HANDOVER_PATCH}.patch")
    message(FATAL_ERROR "${BOT_API_SOURCE_DIR}/td-patches/${HANDOVER_PATCH}.patch is missing; copy the test-only "
                        "patches handover/0006-*.patch, handover/0007-*.patch and handover/0090-*.patch to td-patches/, "
                        "as handover/Dockerfile does")
  endif()
endforeach()
add_subdirectory("${BOT_API_SOURCE_DIR}" bot-api EXCLUDE_FROM_ALL)

set(CMAKE_MODULE_PATH "${BOT_API_SOURCE_DIR}/td/CMake" ${CMAKE_MODULE_PATH})
include(TdSetUpCompiler)
td_set_up_compiler()

find_package(OpenSSL REQUIRED)
set(HANDOVER_TD_LIBRARIES tdclient tdcore tdmtproto tddb tdnet tdactor tdutils)

# the dry run generates the RSA key of its key-creating fake DC with OpenSSL
add_executable(handover-harness handover_harness.cpp fake_dc.h)
target_link_libraries(handover-harness PRIVATE ${HANDOVER_TD_LIBRARIES} OpenSSL::Crypto)

# Offline wire test of td-patch 0003: real TDLib against a fake DC, without network access.
add_executable(wire-test wire_test.cpp fake_dc.h)
target_link_libraries(wire-test PRIVATE ${HANDOVER_TD_LIBRARIES})

# Offline test of td-patch 0004 (successor temporary key) against a fake DC that creates keys with a test RSA key;
# TDLib trusts it only with the test-only handover/0007-test-only-trust-test-rsa-key.patch.
add_executable(successor-key-test successor_key_test.cpp fake_dc.h)
target_link_libraries(successor-key-test PRIVATE ${HANDOVER_TD_LIBRARIES} OpenSSL::Crypto)

# Offline test of the main sessions of a bot across a hot handover, the ground of session continuation, against a fake
# DC with the MTProto session layer of a server; it creates keys like successor-key-test.
add_executable(continuation-test continuation_test.cpp all_orders.h day_run.h fake_dc.h)
target_link_libraries(continuation-test PRIVATE ${HANDOVER_TD_LIBRARIES} OpenSSL::Crypto)
