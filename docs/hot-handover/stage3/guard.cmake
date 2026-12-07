# without td-patches/0003-hot-handover-sessions.patch TDLib ignores the options of hot handovers: the old and the new
# instance of a bot would open more main sessions than the server allows, which makes it invalidate the bot's key
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/td-patches/0003-hot-handover-sessions.patch")
  foreach (TD_HANDOVER_CHECK "net/NetQueryDispatcher.cpp|\"xsingle_main_session\"" "UpdatesManager.cpp|retired_qts_")
    string(REPLACE "|" ";" TD_HANDOVER_CHECK "${TD_HANDOVER_CHECK}")
    list(GET TD_HANDOVER_CHECK 0 TD_HANDOVER_FILE)
    list(GET TD_HANDOVER_CHECK 1 TD_HANDOVER_MARKER)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/td/td/telegram/${TD_HANDOVER_FILE}" TD_HANDOVER_SOURCE)
    string(FIND "${TD_HANDOVER_SOURCE}" "${TD_HANDOVER_MARKER}" TD_HANDOVER_POSITION)
    if (TD_HANDOVER_POSITION EQUAL -1)
      message(FATAL_ERROR "TDLib sources don't contain td-patches/0003-hot-handover-sessions.patch; see td-patches/README.md")
    endif()
  endforeach()
endif()
