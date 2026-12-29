cmake_minimum_required(VERSION 3.10 FATAL_ERROR)

project(TelegramBotApi VERSION 10.3 LANGUAGES CXX)

# apply patches from td-patches to TDLib sources; already applied patches are skipped
option(TELEGRAM_BOT_API_APPLY_TD_PATCHES "Apply patches from td-patches to TDLib sources" ON)
if (TELEGRAM_BOT_API_APPLY_TD_PATCHES)
  file(GLOB TD_PATCHES "${CMAKE_CURRENT_SOURCE_DIR}/td-patches/*.patch")
  list(SORT TD_PATCHES)
  if (TD_PATCHES)
    find_package(Git)
    if (NOT GIT_FOUND)
      message(FATAL_ERROR "Git is needed to apply patches from td-patches to TDLib sources. Apply them manually and "
                          "pass -DTELEGRAM_BOT_API_APPLY_TD_PATCHES=OFF to CMake.")
    endif()
  endif()
  # an empty private repository is used, so the patches are applied in the same way whether td is a submodule,
  # a plain directory inside another repository, or a copy with a broken .git link
  set(TD_PATCHES_GIT_DIR "${CMAKE_CURRENT_BINARY_DIR}/td-patches-git")
  if (TD_PATCHES AND NOT EXISTS "${TD_PATCHES_GIT_DIR}/HEAD")
    execute_process(COMMAND "${GIT_EXECUTABLE}" init --quiet --bare "${TD_PATCHES_GIT_DIR}"
                    RESULT_VARIABLE TD_PATCHES_GIT_INIT_RESULT)
    if (NOT TD_PATCHES_GIT_INIT_RESULT EQUAL 0)
      message(FATAL_ERROR "Failed to create ${TD_PATCHES_GIT_DIR}")
    endif()
  endif()
  set(TD_GIT_APPLY "${GIT_EXECUTABLE}" "--git-dir=${TD_PATCHES_GIT_DIR}" --work-tree=. apply --whitespace=nowarn)
  foreach (TD_PATCH ${TD_PATCHES})
    execute_process(COMMAND ${TD_GIT_APPLY} --reverse --check "${TD_PATCH}"
                    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/td"
                    RESULT_VARIABLE TD_PATCH_IS_APPLIED OUTPUT_QUIET ERROR_QUIET)
    if (NOT TD_PATCH_IS_APPLIED EQUAL 0)
      execute_process(COMMAND ${TD_GIT_APPLY} "${TD_PATCH}"
                      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/td"
                      RESULT_VARIABLE TD_PATCH_RESULT ERROR_VARIABLE TD_PATCH_ERROR)
      if (NOT TD_PATCH_RESULT EQUAL 0)
        message(FATAL_ERROR "Failed to apply ${TD_PATCH} to TDLib sources: ${TD_PATCH_ERROR}If td has an earlier "
                            "version of a patch applied, revert all patches (git -C td checkout .) and run CMake "
                            "again; see td-patches/README.md, \"After a patch changed\"")
      endif()
      message(STATUS "Applied ${TD_PATCH} to TDLib sources")
    endif()
  endforeach()
endif()

# without td-patches/0002-container-retired-slots.patch the server compiles, but graceful restarts and webhooks of
# long-running bots stop working, so a changed line of each function is checked, also when patches are applied manually
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/td-patches/0002-container-retired-slots.patch")
  set(TD_CONTAINER_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/td/tdutils/td/utils/Container.h")
  if (NOT EXISTS "${TD_CONTAINER_HEADER}")
    message(FATAL_ERROR "TDLib sources aren't found in td; run git submodule update --init --recursive")
  endif()
  file(READ "${TD_CONTAINER_HEADER}" TD_CONTAINER_SOURCE)
  foreach (TD_CONTAINER_PATCH_PART "if (is_retired(slots_[slot_id].generation))" "!is_retired(slots_[i].generation)"
           "empty_slots_.size() - retired_slots_.size()" "|| is_retired(generation)" "retired_slots_.push_back(id)")
    string(FIND "${TD_CONTAINER_SOURCE}" "${TD_CONTAINER_PATCH_PART}" TD_CONTAINER_PATCH_POSITION)
    if (TD_CONTAINER_PATCH_POSITION EQUAL -1)
      message(FATAL_ERROR "TDLib sources don't contain td-patches/0002-container-retired-slots.patch; "
                          "see td-patches/README.md")
    endif()
  endforeach()
endif()

# without td-patches 0003 and 0004 TDLib ignores the options of hot handovers, and two instances of a bot would open more
# main sessions than the Telegram server allows; without 0005 messages skipped after updates.getDifference are lost
# silently, most of all during hot handovers, and a send, whose query was repeated, can wait for its answer until the
# next getDifference or forever; without 0008 the new instance of a hot handover doesn't continue the main sessions of
# the old one, and what the Telegram server kept for them is lost silently, and without its relay the pushes, which the
# old instance received, but didn't handle, are lost; so changed lines of these patches are checked, as for the patch 0002
foreach (TD_HANDOVER_CHECK
         "0003-hot-handover-sessions|net/NetQueryDispatcher.cpp|\"xreserved_main_session_count\""
         "0003-hot-handover-sessions|UpdatesManager.cpp|retired_qts_"
         "0003-hot-handover-sessions|net/SessionMultiProxy.cpp|SessionMultiProxy::update_first_session("
         "0003-hot-handover-sessions|net/TempAuthKeyWatchdog.h|void on_keep_auth_keys_updated() {"
         "0003-hot-handover-sessions|net/NetQueryDispatcher.cpp|auto min_count = 1;"
         "0004-successor-temp-key|net/SessionProxy.cpp|\"tmp_auth_successor\""
         "0005-deliver-skipped-messages|MessagesManager.cpp|\" of the cold start\""
         "0005-deliver-skipped-messages|UpdatesManager.cpp|static bool check_pts_chain("
         "0005-deliver-skipped-messages|MessagesManager.cpp| of them in channels; "
         "0005-deliver-skipped-messages|UpdatesManager.cpp|Receive in the answer to the repair of PTS "
         "0005-deliver-skipped-messages|UpdatesManager.cpp|bool UpdatesManager::is_after_start("
         "0005-deliver-skipped-messages|MessagesManager.cpp| by a repeated answer with pts_count 0, PTS "
         "0005-deliver-skipped-messages|UpdatesManager.cpp|update.pts, update.pts, 0,"
         "0008-continue-main-sessions|net/Session.cpp|auth_data_.set_duplicate_checkers("
         "0008-continue-main-sessions|net/TempAuthKeyWatchdog.h|add_used_tmp_auth_key_ids("
         "0008-continue-main-sessions|net/TempAuthKeyWatchdog.h|bool drop_replaced_auth_keys() {"
         "0008-continue-main-sessions|net/Session.cpp|void Session::update_live_session() {"
         "0008-continue-main-sessions|net/SessionMultiProxy.cpp|SessionMultiProxy::release_first_session("
         "0008-continue-main-sessions|net/Session.cpp|UpdateRelays::get_producer_relay(G())"
         "0008-continue-main-sessions|UpdatesManager.cpp|void UpdatesManager::check_update_relay_clean() {"
         "0008-continue-main-sessions|UpdatesManager.cpp|void UpdatesManager::on_repair_finished() {"
         "0008-continue-main-sessions|Td.cpp|Close the relay of updates of the instance: "
         "0008-continue-main-sessions|UpdatesManager.cpp|void UpdatesManager::take_over_update_relay("
         "0008-continue-main-sessions|net/UpdateRelay.h|bool mark_last_attempt(uint64 instance) {"
         "0008-continue-main-sessions|UpdatesManager.cpp|void UpdatesManager::skip_applied_difference_qts_updates("
         "0008-continue-main-sessions|net/UpdateRelay.h|bool is_journal_broken() const {"
         "0008-continue-main-sessions|MessagesManager.cpp|void MessagesManager::save_kept_channel_pts() {"
         "0008-continue-main-sessions|UpdatesManager.cpp|passed_seqs_.extract("
         "0008-continue-main-sessions|net/HandedOverSessions.h|class HandedOverSessionTable {"
         "0008-continue-main-sessions|net/Session.cpp|bool Session::on_too_old_update("
         "0008-continue-main-sessions|net/Session.cpp|void Session::on_message_refused(")
  string(REPLACE "|" ";" TD_HANDOVER_CHECK "${TD_HANDOVER_CHECK}")
  list(GET TD_HANDOVER_CHECK 0 TD_HANDOVER_PATCH)
  list(GET TD_HANDOVER_CHECK 1 TD_HANDOVER_FILE)
  list(GET TD_HANDOVER_CHECK 2 TD_HANDOVER_MARKER)
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/td/td/telegram/${TD_HANDOVER_FILE}" TD_HANDOVER_SOURCE)
  string(FIND "${TD_HANDOVER_SOURCE}" "${TD_HANDOVER_MARKER}" TD_HANDOVER_POSITION)
  if (TD_HANDOVER_POSITION EQUAL -1)
    message(FATAL_ERROR "TDLib sources don't contain td-patches/${TD_HANDOVER_PATCH}.patch; see td-patches/README.md")
  endif()
endforeach()

add_subdirectory(td EXCLUDE_FROM_ALL)

if (NOT DEFINED CMAKE_MODULE_PATH)
  set(CMAKE_MODULE_PATH "")
endif()
set(CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/td/CMake" "${CMAKE_MODULE_PATH}")

if (NOT DEFINED CMAKE_INSTALL_BINDIR)
  set(CMAKE_INSTALL_BINDIR "bin")
endif()

if (POLICY CMP0074)
  # use environment variables to find libraries
  cmake_policy(SET CMP0074 NEW)
endif()

include(PreventInSourceBuild)
prevent_in_source_build()

if (TELEGRAM_BOT_API_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT IPO_SUPPORTED LANGUAGES CXX)
  if (IPO_SUPPORTED)
    string(REPLACE ";" " " CXX_FLAGS_IPO "${CMAKE_CXX_COMPILE_OPTIONS_IPO}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CXX_FLAGS_IPO}")

    string(REPLACE ";" " " LINK_FLAGS_IPO "${CMAKE_CXX_LINK_OPTIONS_IPO}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${LINK_FLAGS_IPO}")
  endif()
endif()

set(CMAKE_THREAD_PREFER_PTHREAD ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

if (THREADS_HAVE_PTHREAD_ARG)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
endif()

include(TdSetUpCompiler)
td_set_up_compiler()

if (CLANG OR GCC)
  if (MEMPROF)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag(-no-pie CXX_NO_PIE_FLAG)
    if (CXX_NO_PIE_FLAG)
      set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -no-pie")
    elseif (APPLE)
      set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-no_pie")
    endif()
    include(AddCXXCompilerFlag)
    add_cxx_compiler_flag("-static-libstdc++")
    add_cxx_compiler_flag("-static-libgcc")
  endif()
endif()

set(TELEGRAM_BOT_API_SOURCE
  telegram-bot-api/telegram-bot-api.cpp

  telegram-bot-api/BotMetrics.cpp
  telegram-bot-api/Client.cpp
  telegram-bot-api/ClientManager.cpp
  telegram-bot-api/ClientManagerMetrics.cpp
  telegram-bot-api/CpuSampler.cpp
  telegram-bot-api/Handover.cpp
  telegram-bot-api/HeapSampler.cpp
  telegram-bot-api/HttpConnection.cpp
  telegram-bot-api/HttpStatConnection.cpp
  telegram-bot-api/MetricsWriter.cpp
  telegram-bot-api/Query.cpp
  telegram-bot-api/Stats.cpp
  telegram-bot-api/Watchdog.cpp
  telegram-bot-api/WebhookActor.cpp

  telegram-bot-api/BotMetrics.h
  telegram-bot-api/Client.h
  telegram-bot-api/ClientManager.h
  telegram-bot-api/ClientParameters.h
  telegram-bot-api/CpuSampler.h
  telegram-bot-api/Handover.h
  telegram-bot-api/HeapSampler.h
  telegram-bot-api/HttpConnection.h
  telegram-bot-api/HttpServer.h
  telegram-bot-api/HttpStatConnection.h
  telegram-bot-api/MetricsWriter.h
  telegram-bot-api/Query.h
  telegram-bot-api/Stats.h
  telegram-bot-api/Watchdog.h
  telegram-bot-api/WebhookActor.h
)

add_executable(telegram-bot-api ${TELEGRAM_BOT_API_SOURCE})
target_include_directories(telegram-bot-api PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_link_libraries(telegram-bot-api PRIVATE memprof tdactor tdcore tddb tdnet tdutils)
if (CMAKE_SYSTEM_NAME MATCHES "Linux")
  # timer_create is in librt before glibc 2.34
  include(CheckLibraryExists)
  check_library_exists(rt timer_create "" TELEGRAM_BOT_API_HAVE_LIBRT)
  if (TELEGRAM_BOT_API_HAVE_LIBRT)
    target_link_libraries(telegram-bot-api PRIVATE rt)
  endif()
endif()

# accounting of memory usage of each bot replaces memory allocation functions; it requires dynamic linking with glibc
option(TELEGRAM_BOT_API_HEAP_SAMPLING "Account memory usage of each bot by replacing memory allocation functions" ON)
if (TELEGRAM_BOT_API_HEAP_SAMPLING AND CMAKE_SYSTEM_NAME MATCHES "Linux" AND NOT MEMPROF AND
    NOT "${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_CXX_FLAGS}" MATCHES "(^| )-static( |$)")
  target_compile_definitions(telegram-bot-api PRIVATE TELEGRAM_BOT_API_HEAP_SAMPLING)
  target_link_libraries(telegram-bot-api PRIVATE ${CMAKE_DL_LIBS})
endif()

# test-only tools for test/restart/restart_test.py
add_executable(restart-test-fake-auth EXCLUDE_FROM_ALL test/restart/fake_auth.cpp)
target_link_libraries(restart-test-fake-auth PRIVATE tdmtproto tddb tdutils)
add_executable(restart-test-fake-updates EXCLUDE_FROM_ALL test/restart/fake_updates.cpp)
target_link_libraries(restart-test-fake-updates PRIVATE tddb tdutils)
# a fake DC, through which the server receives pushed updates offline: test/restart/repeated_message_test.py
add_executable(restart-test-fake-dc EXCLUDE_FROM_ALL test/restart/fake_dc.cpp)
target_include_directories(restart-test-fake-dc PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_include_directories(restart-test-fake-dc SYSTEM PRIVATE ${OPENSSL_INCLUDE_DIR})
# the key exchange with a test RSA key of test/restart/continuation_test.py
target_link_libraries(restart-test-fake-dc PRIVATE tdcore tdmtproto tddb tdnet tdutils ${OPENSSL_CRYPTO_LIBRARY})
# holds a thread of the server between two steps of a hot handover: test/restart/continuation_test.py
add_library(restart-test-hold-read MODULE EXCLUDE_FROM_ALL test/restart/hold_read.cpp)
target_link_libraries(restart-test-hold-read PRIVATE ${CMAKE_DL_LIBS})
# the fake Telegram server and the conditions of production of the run of the whole server: test/restart/world.py
add_executable(restart-test-world-dc EXCLUDE_FROM_ALL test/restart/world_dc.cpp)
target_include_directories(restart-test-world-dc PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_include_directories(restart-test-world-dc SYSTEM PRIVATE ${OPENSSL_INCLUDE_DIR})
target_link_libraries(restart-test-world-dc PRIVATE tdcore tdmtproto tddb tdnet tdutils ${OPENSSL_CRYPTO_LIBRARY})
add_library(restart-test-world-preload MODULE EXCLUDE_FROM_ALL test/restart/world_preload.cpp)
target_link_libraries(restart-test-world-preload PRIVATE ${CMAKE_DL_LIBS})

# verification of memory accounting: test/heap/heap_sampler_test.cpp
add_executable(heap-sampler-test EXCLUDE_FROM_ALL test/heap/heap_sampler_test.cpp telegram-bot-api/HeapSampler.cpp)
target_include_directories(heap-sampler-test PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_compile_definitions(heap-sampler-test PRIVATE TELEGRAM_BOT_API_HEAP_SAMPLING)
target_link_libraries(heap-sampler-test PRIVATE tdactor tdutils ${CMAKE_DL_LIBS})

# verification of td-patches/0002-container-retired-slots.patch: test/container/container_test.cpp
add_executable(container-test EXCLUDE_FROM_ALL test/container/container_test.cpp)
target_link_libraries(container-test PRIVATE tdutils)

# the log tags of TDLib instances, td-patch 0009: test/log_tag/log_tag_test.cpp
add_executable(log-tag-test EXCLUDE_FROM_ALL test/log_tag/log_tag_test.cpp)
target_link_libraries(log-tag-test PRIVATE tdactor tdutils)

# unit tests of hot handovers and of the detector of missing messages: test/handover/handover_test.cpp
add_executable(handover-test EXCLUDE_FROM_ALL test/handover/handover_test.cpp telegram-bot-api/Handover.cpp
  telegram-bot-api/MetricsWriter.cpp)
target_include_directories(handover-test PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
target_link_libraries(handover-test PRIVATE tdapi tdutils)

# the relay of pushes of a hot handover, td-patch 0008: test/handover/relay_test.cpp; it uses only tdutils, so that it is
# also built with ThreadSanitizer quickly
add_executable(relay-test EXCLUDE_FROM_ALL test/handover/relay_test.cpp)
target_include_directories(relay-test PRIVATE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/td>)
target_link_libraries(relay-test PRIVATE tdutils)

# every answer and update of TDLib at every step of a hot handover: test/handover/order/order_test.py; the test server is
# linked from the object files of the server itself, but gets a fake TDLib instead of tdcore. The fake TDLib needs the
# conversion of answers and updates from JSON, which TDLib doesn't have, but its generator can write it
if (NOT CMAKE_CROSSCOMPILING)
  add_executable(order-test-generate-json EXCLUDE_FROM_ALL test/handover/order/generate_json.cpp
    td/td/generate/tl_json_converter.cpp)
  target_include_directories(order-test-generate-json PRIVATE td/td/generate)
  target_link_libraries(order-test-generate-json PRIVATE tdtl tdutils)
  set(ORDER_TEST_JSON_DIR "${CMAKE_CURRENT_BINARY_DIR}/order-test")
  set(ORDER_TEST_JSON_FILE_COUNT 10)
  set(ORDER_TEST_JSON_SOURCE)
  math(EXPR ORDER_TEST_JSON_LAST_FILE "${ORDER_TEST_JSON_FILE_COUNT} - 1")
  foreach (FILE_NUMBER RANGE ${ORDER_TEST_JSON_LAST_FILE})
    list(APPEND ORDER_TEST_JSON_SOURCE "${ORDER_TEST_JSON_DIR}/order_td_api_json_${FILE_NUMBER}.cpp")
  endforeach()
  file(MAKE_DIRECTORY "${ORDER_TEST_JSON_DIR}")
  add_custom_command(OUTPUT "${ORDER_TEST_JSON_DIR}/order_td_api_json.h" ${ORDER_TEST_JSON_SOURCE}
    COMMAND order-test-generate-json "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/auto/tlo/td_api.tlo" order_td_api_json
      ${ORDER_TEST_JSON_FILE_COUNT}
    WORKING_DIRECTORY "${ORDER_TEST_JSON_DIR}"
    DEPENDS order-test-generate-json tl_generate_tlo "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/scheme/td_api.tl")

  add_executable(order-test-server EXCLUDE_FROM_ALL test/handover/order/fake_client_actor.cpp ${ORDER_TEST_JSON_SOURCE}
    $<TARGET_OBJECTS:telegram-bot-api>)
  target_include_directories(order-test-server PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/td"
    "${ORDER_TEST_JSON_DIR}")
  # the test looks at the state of the Client
  set_source_files_properties(test/handover/order/fake_client_actor.cpp PROPERTIES COMPILE_OPTIONS -fno-access-control)
  set_source_files_properties(${ORDER_TEST_JSON_SOURCE} PROPERTIES COMPILE_OPTIONS -O0)
  target_link_libraries(order-test-server PRIVATE memprof tdactor tdapi tddb tdnet tdutils ${CMAKE_DL_LIBS})
  if (TELEGRAM_BOT_API_HAVE_LIBRT)
    target_link_libraries(order-test-server PRIVATE rt)
  endif()
endif()

install(TARGETS telegram-bot-api RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if (MSVC AND VCPKG_TOOLCHAIN)
  install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/" DESTINATION "${CMAKE_INSTALL_BINDIR}" FILES_MATCHING PATTERN "*.dll" PATTERN "*.pdb")
endif()
