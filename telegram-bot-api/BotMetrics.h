//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
#pragma once

#include "telegram-bot-api/Handover.h"
#include "telegram-bot-api/MetricsWriter.h"

#include "td/utils/common.h"
#include "td/utils/Slice.h"
#include "td/utils/Status.h"

#include <array>
#include <map>
#include <utility>

namespace telegram_bot_api {

// the reason of a failed query, which isn't determined by the error code alone; used only for metrics
enum class QueryFailReason : td::int8 {
  None,
  TelegramFlood,       // flood limit of Telegram servers
  ServerFlood,         // flood limit of the Bot API server
  WebhookChangeFlood,  // too frequent setWebhook requests
  CloseFlood,          // the method close was called too early
  Closing,             // the TDLib instance of the bot is closing or logging out
  RestartQueueFull,    // too many queries were delayed during restart of the TDLib instance
  RestartTimeout,      // restart of the TDLib instance took too long
  Dropped,             // the query was destroyed without an answer
  Size
};

// the reason of a failed graceful restart of a TDLib instance; the Client classifies the reason where it cancels the
// restart and passes it to the ClientManager in the code of the error, see create_restart_error
enum class RestartFailReason : td::int8 {
  Other,            // an unexpected error, for example, a lost promise
  DrainTimeout,     // active requests or received updates weren't finished before the drain timeout
  WebhookChanged,   // the webhook was changed after the start of the restart
  Closing,          // close, logOut or shutdown of the server
  NotRestartable,   // the instance was busy or couldn't be restarted when the step of the restart started
  Cut,              // the cut of a hot handover failed or wasn't finished in time
  Network,          // network of the instance wasn't disabled
  HotOptions,       // options of hot handovers weren't set at the start of the instance
  SuccessorFailed,  // the new instance of a hot handover failed to start; counted by the ClientManager
  Size
};

// errors of restarts have codes of their own range, so that an error with an errno code or another code of the
// server, which reaches a promise of a restart, is never taken for a reason; the range is far above errno codes, which
// are below 4096, and inside the range of codes of td::Status
constexpr int RESTART_ERROR_CODE_BASE = 1 << 20;

// returns the error, which cancels a restart because of the reason
inline td::Status create_restart_error(RestartFailReason reason, td::Slice message) {
  return td::Status::Error(RESTART_ERROR_CODE_BASE + static_cast<int>(reason), message);
}

// returns the reason of an error, which cancelled a restart; Other for an error, which create_restart_error didn't
// create, for example the error of a lost promise
inline RestartFailReason get_restart_fail_reason(const td::Status &error) {
  auto offset = error.code() - RESTART_ERROR_CODE_BASE;
  if (offset <= 0 || offset >= static_cast<int>(RestartFailReason::Size)) {
    return RestartFailReason::Other;
  }
  return static_cast<RestartFailReason>(offset);
}

// returns the value of the label reason of the reason
td::Slice get_restart_fail_reason_name(RestartFailReason reason);

// Cumulative metrics of a bot. Counters are never decreased while the bot has a ClientManager entry, including
// graceful restarts of its TDLib instance. Must be used only from the client scheduler.
class BotMetrics {
 public:
  enum class InputFileType : td::int8 { Upload, LocalPath, FileId, Url, Size };

  enum class UpdateResult : td::int8 { Queued, Filtered, Failed, Size };

  enum class DownloadResult : td::int8 { Completed, Cached, TooBig, Error, Closing, Size };

  enum class WebhookResult : td::int8 { Ok, HttpError, ConnectionClosed, Size };

  enum class CpuPart : td::int8 { Client, Tdlib, Size };

  // memory is accounted by HeapSampler; Updates is memory of the update queue, which isn't freed by restarts
  enum class MemoryPart : td::int8 { Client, Tdlib, Updates, Size };

  // the result of the step of a hot handover, in which the old instance prepares the temporary key of the new one
  enum class KeyStepResult : td::int8 { Prepared, Timeout, Error, Disabled, Skipped, Size };

  static constexpr std::size_t MAX_UPDATE_TYPES = 64;

  BotMetrics();
  BotMetrics(const BotMetrics &) = delete;
  BotMetrics &operator=(const BotMetrics &) = delete;
  BotMetrics(BotMetrics &&) = delete;
  BotMetrics &operator=(BotMetrics &&) = delete;
  ~BotMetrics();

  // method_id is a result of Client::get_method_stat_id; query_size excludes uploaded files
  void on_response(td::int32 method_id, td::int32 http_status_code, QueryFailReason fail_reason, double duration,
                   td::int64 query_size, td::int64 answer_size);

  // the HTTP connection was closed by the client before the answer was sent
  void on_query_abandoned(td::int32 method_id);

  // size is 0 if unknown
  void on_input_file(td::int32 method_id, InputFileType type, td::int64 size);

  void on_update(td::int32 update_type, UpdateResult result);

  void on_updates_fetched(td::int64 count);

  void on_webhook_result(WebhookResult result, double response_time);

  void on_webhook_update_dropped();

  // size is the size of the downloaded file; used only for completed downloads
  void on_download_finished(DownloadResult result, td::int64 size);

  void on_tdlib_update();

  void on_restart_failed(RestartFailReason reason);

  void on_handover_key_step(KeyStepResult result);

  // returns the number of a new TDLib instance of the bot: 1 for the first one since the bot was added to the server,
  // and 1 more for each next one, the new instance of a hot handover included; a part of the log tag of the instance
  td::int32 add_instance() {
    return ++instance_count_;
  }

  // a server message of a private chat or a basic group was received by the TDLib instance of the bot with the number
  // instance; see MessageGapDetector
  MessageGapDetector::MessageResult on_common_box_message(td::int32 message_id, MessageGapDetector::Source source,
                                                          td::int32 instance, double now) {
    return message_gaps_.on_message(message_id, source, now, instance);
  }

  void on_repeated_message_outcome(MessageGapDetector::RepeatOutcome outcome) {
    message_gaps_.on_repeat_outcome(outcome);
  }

  // see MessageGapDetector::on_outgoing_message
  void on_outgoing_common_box_message(bool is_started) {
    message_gaps_.on_outgoing_message(is_started);
  }

  // see MessageGapDetector::is_queued and set_queued
  bool is_message_queued(td::int32 message_id) const {
    return message_gaps_.is_queued(message_id);
  }
  void set_message_queued(td::int32 message_id) {
    message_gaps_.set_queued(message_id);
  }

  // counts of updates without a sequence, which an instance of the bot received again and skipped, by update type
  using RepeatedQueryCounts = std::array<td::int64, MAX_UPDATE_TYPES>;

  // an update without a sequence, which an instance of the bot added to the update queue before, was skipped
  void on_repeated_query(td::int32 update_type);

  void add_repeated_query_counts(RepeatedQueryCounts &counts) const;

  // returns false if a log line about a repeated update without a sequence must be suppressed; see LogLineLimiter
  bool allow_repeated_query_line(double now, td::int64 &suppressed_count) {
    return repeated_query_lines_.allow(now, suppressed_count);
  }

  // returns false if a log line about a repeated or a recovered message must be suppressed, because too many such lines
  // of the bot were logged; see LogLineLimiter
  bool allow_message_anomaly_line(double now, td::int64 &suppressed_count) {
    return message_anomaly_lines_.allow(now, suppressed_count);
  }

  void set_message_phase(MessageGapDetector::Phase phase, double now) {
    message_gaps_.set_phase(phase, now);
  }

  bool need_message_gap_check() const {
    return message_gaps_.need_check();
  }

  // counts and logs messages, which are missing for MessageGapDetector::TIMEOUT; bot_label is the bot identifier
  void check_message_gaps(double now, td::Slice bot_label);

  void add_message_gap_counts(MessageGapDetector::Counts &counts) const {
    counts.add(message_gaps_.get_counts());
  }

  void set_storage_statistics(td::int64 files_size, td::int64 file_count, td::int64 database_size);

  void set_tdlib_object_counts(td::vector<std::pair<td::string, td::int64>> object_counts);

  // registers an actor context, CPU time and memory of which are consumed by the bot; the context must be unregistered
  // by the same owner before the BotMetrics object is destroyed
  void register_context(td::uint64 context, CpuPart part, const void *owner);

  static void unregister_context(td::uint64 context, const void *owner);

  // returns false if the context isn't registered
  static bool add_cpu_samples(td::uint64 context, td::uint64 count);

  td::int64 get_cpu_sample_count() const;

  // adds the numbers of answered requests by HTTP status code
  void add_response_counts(std::map<td::int32, td::int64> &counts) const;

  // estimated memory used by the bot; zeros if memory accounting is disabled
  struct MemoryStats {
    td::int64 bytes[static_cast<std::size_t>(MemoryPart::Size)] = {};
    td::int64 sample_count = 0;
    double variance = 0.0;                                                   // of the sum of bytes
    td::int64 exact_bytes[static_cast<std::size_t>(MemoryPart::Size)] = {};  // only in audit mode
  };
  MemoryStats get_memory_stats() const;

  // memory, which can be released by a restart of the TDLib instance
  td::int64 get_restartable_memory() const;

  static void declare_metrics(MetricsWriter &writer);

  // bot_label identifies the bot, for example, 'bot="123"'; cpu_sampling_period is 0 if CPU sampling is disabled
  void write_metrics(MetricsWriter &writer, td::Slice bot_label, double cpu_sampling_period) const;

 private:
  static constexpr std::size_t INPUT_FILE_TYPE_COUNT = static_cast<std::size_t>(InputFileType::Size);
  static constexpr std::size_t UPDATE_RESULT_COUNT = static_cast<std::size_t>(UpdateResult::Size);
  static constexpr std::size_t DOWNLOAD_RESULT_COUNT = static_cast<std::size_t>(DownloadResult::Size);
  static constexpr std::size_t WEBHOOK_RESULT_COUNT = static_cast<std::size_t>(WebhookResult::Size);
  static constexpr std::size_t CPU_PART_COUNT = static_cast<std::size_t>(CpuPart::Size);
  static constexpr std::size_t MEMORY_PART_COUNT = static_cast<std::size_t>(MemoryPart::Size);
  static constexpr std::size_t RESTART_FAIL_REASON_COUNT = static_cast<std::size_t>(RestartFailReason::Size);
  static constexpr std::size_t KEY_STEP_RESULT_COUNT = static_cast<std::size_t>(KeyStepResult::Size);

  struct MethodStats {
    std::map<std::pair<td::int32, QueryFailReason>, td::int64> responses;  // (HTTP status code, fail reason) -> count
    double duration = 0.0;
    td::int64 query_bytes = 0;
    td::int64 answer_bytes = 0;
    td::int64 abandoned_count = 0;
    std::array<td::int64, INPUT_FILE_TYPE_COUNT> input_file_counts{};
    std::array<td::int64, INPUT_FILE_TYPE_COUNT> input_file_bytes{};
  };
  std::map<td::int32, MethodStats> methods_;  // method_id -> statistics

  // durations of answered requests except getUpdates
  static constexpr double DURATION_BUCKETS[] = {0.005, 0.01, 0.025, 0.05, 0.1,  0.25, 0.5,
                                                1.0,   2.5,  5.0,   10.0, 30.0, 60.0};
  std::array<td::uint64, sizeof(DURATION_BUCKETS) / sizeof(DURATION_BUCKETS[0]) + 1> duration_counts_{};
  double duration_sum_ = 0.0;

  std::array<std::array<td::int64, UPDATE_RESULT_COUNT>, MAX_UPDATE_TYPES> updates_{};
  td::int64 fetched_updates_ = 0;

  std::array<td::int64, WEBHOOK_RESULT_COUNT> webhook_results_{};
  double webhook_response_time_ = 0.0;
  td::int64 webhook_dropped_updates_ = 0;

  std::array<td::int64, DOWNLOAD_RESULT_COUNT> downloads_{};
  td::int64 downloaded_bytes_ = 0;

  td::int64 tdlib_updates_ = 0;

  std::array<td::int64, RESTART_FAIL_REASON_COUNT> failed_restarts_{};
  std::array<td::int64, KEY_STEP_RESULT_COUNT> key_steps_{};

  MessageGapDetector message_gaps_;
  LogLineLimiter message_anomaly_lines_;
  RepeatedQueryCounts repeated_queries_{};
  LogLineLimiter repeated_query_lines_;
  td::int32 instance_count_ = 0;

  std::array<td::int64, CPU_PART_COUNT> cpu_samples_{};

  td::int32 heap_owner_ = 0;  // owner in HeapSampler or 0

  bool has_storage_statistics_ = false;
  td::int64 storage_files_size_ = 0;
  td::int64 storage_file_count_ = 0;
  td::int64 storage_database_size_ = 0;

  // numbers of objects in memory of the current TDLib instance by type
  td::vector<std::pair<td::string, td::int64>> tdlib_object_counts_;
};

}  // namespace telegram_bot_api
