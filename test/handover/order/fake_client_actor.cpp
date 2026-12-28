//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// td::ClientActor, the only seam between telegram-bot-api and TDLib, without TDLib behind it: every request of the
// server goes to the driver of the test, test/handover/order/order_test.py, and every answer and update comes from it.
// The driver is a TCP server on 127.0.0.1, whose port is in the environment variable ORDER_TEST_PORT. order-test-server
// is linked from this file and the object files of the production server; see VERIFICATION.md, "The order test".
//
// Lines with JSON arrays to the driver:
//   ["start", instance]                           the server created a TDLib instance
//   ["request", instance, id, handler, request]   a request; handler is the offset of the vtable of its handler in the
//                                                 program, which tells the class, for example TdOnCheckChatCallback
//   ["mark", instance, mark, state]               the Client handled everything before the mark; state: get_state()
//   ["closed", instance]                          the server destroyed the TDLib instance
// and from the driver:
//   ["events", instance, [[id, object], ...]]     the answers to the requests with the identifiers, updates with
//                                                 id == 0, and marks with id == -1, whose object is an integer; the
//                                                 Client gets the events of a line together, so that nothing comes
//                                                 between them
//   ["events_when", state, instance, [...]]       the same, as soon as the restart state of the Client is the given one

#include "telegram-bot-api/Client.h"

#include "order_td_api_json.h"

#include "td/telegram/ClientActor.h"
#include "td/telegram/td_api.h"
#include "td/telegram/td_api.hpp"

#include "td/actor/actor.h"

#include "td/tl/tl_json.h"

#include "td/utils/BufferedFd.h"
#include "td/utils/common.h"
#include "td/utils/FlatHashMap.h"
#include "td/utils/JsonBuilder.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/IPAddress.h"
#include "td/utils/port/SocketFd.h"
#include "td/utils/Slice.h"
#include "td/utils/SliceBuilder.h"

#include <cstdlib>
#include <memory>
#include <utility>

extern "C" const char __executable_start;

namespace td {

using telegram_bot_api::Client;

namespace {

struct TestEvent {
  int64 id = 0;
  int64 mark = 0;
  td_api::object_ptr<td_api::Object> object;
};

class TestDriver;
ActorId<TestDriver> test_driver;  // used only on the scheduler of ClientActor
int32 instance_count = 0;

// this file is compiled with -fno-access-control
Slice get_restart_state_name(const Client *client) {
  using State = Client::RestartState;
  switch (client->restart_state_) {
    case State::None:
      return Slice("None");
    case State::Preparing:
      return Slice("Preparing");
    case State::Pausing:
      return Slice("Pausing");
    case State::Paused:
      return Slice("Paused");
    case State::Draining:
      return Slice("Draining");
    case State::GoingOffline:
      return Slice("GoingOffline");
    case State::Offline:
      return Slice("Offline");
    case State::Retiring:
      return Slice("Retiring");
    case State::Closing:
      return Slice("Closing");
    default:
      return Slice("Unknown");
  }
}

// the restart state of the Client and its flags, which matter for the order of updates and answers
string get_state(const Client *client) {
  StringBuilder sb;
  sb << get_restart_state_name(client);
  auto add = [&](bool flag, Slice name) {
    if (flag) {
      sb << '+' << name;
    }
  };
  add(client->is_update_buffering_, "cut");
  add(client->is_copying_, "copying");
  add(client->is_retired_, "retired");
  add(client->is_request_target_, "target");
  add(!client->was_authorized_, "unauthorized");
  add(!client->was_connected_, "unconnected");
  add(client->is_successor_, "successor");
  add(client->closing_, "closing");
  return sb.as_cslice().str();
}

}  // namespace

class NetQueryStats {};

// the TDLib instance, which only passes requests, answers and updates
class Td final : public Actor {
 public:
  explicit Td(unique_ptr<TdCallback> callback) : callback_(callback.release()) {
    // TdCallback of Client::start_up is a local class, whose first field is the identifier of its Client
    client_ = *reinterpret_cast<const ActorId<Client> *>(reinterpret_cast<const char *>(callback_.get()) +
                                                         sizeof(void *));
    LOG_CHECK(begins_with(client_.get_name(), "Client/")) << "Found actor " << client_.get_name();
  }

  void request(uint64 id, td_api::object_ptr<td_api::Function> function);

  void events(vector<TestEvent> events) {
    // the Client runs on another thread, so everything is put into its mailbox at once there
    send_lambda(client_, [client = client_, callback = callback_, instance = instance_,
                          events = std::move(events)]() mutable {
      for (auto &event : events) {
        if (event.id == -1) {
          Scheduler::instance()->send_lambda_later(
              client, [client, instance, mark = event.mark] { send_mark(client, instance, mark); });
        } else if (event.object->get_id() == td_api::error::ID) {
          callback->on_error(static_cast<uint64>(event.id), move_tl_object_as<td_api::error>(event.object));
        } else {
          callback->on_result(static_cast<uint64>(event.id), std::move(event.object));
        }
      }
    });
  }

  void events_when(string state_name, vector<TestEvent> events) {
    awaited_state_name_ = std::move(state_name);
    awaited_state_events_ = std::move(events);
    check_state();
  }

  void on_state_checked(bool is_awaited) {
    if (is_awaited) {
      return this->events(std::move(awaited_state_events_));
    }
    set_timeout_in(0.0005);
  }

 private:
  std::shared_ptr<TdCallback> callback_;
  ActorId<Client> client_;
  int32 instance_ = 0;
  string awaited_state_name_;
  vector<TestEvent> awaited_state_events_;

  void check_state() {
    send_lambda(client_, [client = client_, actor_id = actor_id(this), state_name = awaited_state_name_] {
      send_closure(actor_id, &Td::on_state_checked, get_restart_state_name(client.get_actor_unsafe()) == state_name);
    });
  }

  void timeout_expired() final {
    check_state();
  }

  static void send_mark(const ActorId<Client> &client, int32 instance, int64 mark);

  void start_up() final;

  void tear_down() final;
};

namespace {

class TestDriver final : public Actor {
 public:
  void add_instance(int32 instance, ActorId<Td> td) {
    instances_[instance] = std::move(td);
    write(PSTRING() << "[\"start\"," << instance << "]\n");
  }

  void remove_instance(int32 instance) {
    instances_.erase(instance);
    write(PSTRING() << "[\"closed\"," << instance << "]\n");
  }

  void write(string line) {
    fd_.output_buffer().append(line);
    loop();
  }

 private:
  BufferedFd<SocketFd> fd_;
  FlatHashMap<int32, ActorId<Td>> instances_;
  string input_;

  void start_up() final {
    const char *port = std::getenv("ORDER_TEST_PORT");
    LOG_CHECK(port != nullptr) << "ORDER_TEST_PORT isn't set";
    IPAddress address;
    address.init_ipv4_port("127.0.0.1", to_integer<int32>(Slice(port))).ensure();
    fd_ = BufferedFd<SocketFd>(SocketFd::open(address).move_as_ok());
    Scheduler::subscribe(fd_.get_poll_info().extract_pollable_fd(this));
  }

  void tear_down() final {
    Scheduler::unsubscribe_before_close(fd_.get_poll_info().get_pollable_fd_ref());
    fd_.close();
  }

  void loop() final {
    sync_with_poll(fd_);
    fd_.flush_read().ensure();
    auto &reader = fd_.input_buffer();
    auto offset = input_.size();
    input_.resize(offset + reader.size());
    reader.advance(reader.size(), MutableSlice(input_).substr(offset));
    size_t begin = 0;
    for (auto end = input_.find('\n', offset); end != string::npos; end = input_.find('\n', begin)) {
      on_line(MutableSlice(input_).substr(begin, end - begin));
      begin = end + 1;
    }
    input_.erase(0, begin);
    fd_.flush_write().ensure();
    if (can_close_local(fd_)) {
      LOG(FATAL) << "The driver of the test closed the connection";
    }
  }

  void on_line(MutableSlice line) {
    auto value = json_decode(line).move_as_ok();
    auto &parts = value.get_array();
    bool is_conditional = parts[0].get_string() == "events_when";
    size_t pos = 1;
    auto state_name = is_conditional ? parts[pos++].get_string().str() : string();
    auto instance = to_integer<int32>(parts[pos++].get_number());
    vector<TestEvent> events;
    for (auto &event_value : parts[pos].get_array()) {
      auto &event_parts = event_value.get_array();
      TestEvent event;
      event.id = to_integer<int64>(event_parts[0].get_number());
      if (event.id == -1) {
        event.mark = to_integer<int64>(event_parts[1].get_number());
      } else {
        auto status = td_api::from_json(event.object, std::move(event_parts[1]));
        LOG_CHECK(status.is_ok() && event.object != nullptr) << "Wrong object from the driver: " << status;
      }
      events.push_back(std::move(event));
    }
    auto it = instances_.find(instance);
    if (it == instances_.end()) {
      return;  // the server has already destroyed the instance
    }
    if (is_conditional) {
      send_closure(it->second, &Td::events_when, std::move(state_name), std::move(events));
    } else {
      send_closure(it->second, &Td::events, std::move(events));
    }
  }
};

}  // namespace

void Td::start_up() {
  if (test_driver.empty()) {
    test_driver = create_actor<TestDriver>("TestDriver").release();
  }
  instance_ = ++instance_count;
  send_closure(test_driver, &TestDriver::add_instance, instance_, actor_id(this));
}

void Td::tear_down() {
  send_closure(test_driver, &TestDriver::remove_instance, instance_);
}

void Td::send_mark(const ActorId<Client> &client, int32 instance, int64 mark) {
  send_closure(test_driver, &TestDriver::write,
               PSTRING() << "[\"mark\"," << instance << ',' << mark << ",\"" << get_state(client.get_actor_unsafe())
                         << "\"]\n");
}

void Td::request(uint64 id, td_api::object_ptr<td_api::Function> function) {
  auto json = json_encode<string>(ToJson(function));
  // the handlers of the requests can be read only on the thread of the Client; the answer can't come before
  send_lambda(client_, [client = client_, instance = instance_, id, json = std::move(json)] {
    const auto *handler = client.get_actor_unsafe()->handlers_.get(id);
    LOG_CHECK(handler != nullptr) << json;
    auto vtable = *reinterpret_cast<const char *const *>(handler->get());
    send_closure(test_driver, &TestDriver::write,
                 PSTRING() << "[\"request\"," << instance << ',' << id << ',' << (vtable - &__executable_start) << ','
                           << json << "]\n");
  });
}

ClientActor::ClientActor(unique_ptr<TdCallback> callback, Options options)
    : callback_(std::move(callback)), options_(std::move(options)) {
}

ClientActor::~ClientActor() = default;

ClientActor::ClientActor(ClientActor &&) noexcept = default;

ClientActor &ClientActor::operator=(ClientActor &&) noexcept = default;

void ClientActor::start_up() {
  td_ = create_actor<Td>("Td", std::move(callback_));
}

void ClientActor::request(uint64 id, td_api::object_ptr<td_api::Function> request) {
  send_closure(td_, &Td::request, id, std::move(request));
}

td_api::object_ptr<td_api::Object> ClientActor::execute(td_api::object_ptr<td_api::Function> request) {
  switch (request->get_id()) {
    case td_api::parseTextEntities::ID:
      // the test doesn't use formatting; the text must reach the request
      return td_api::make_object<td_api::formattedText>(
          std::move(static_cast<td_api::parseTextEntities *>(request.get())->text_),
          vector<td_api::object_ptr<td_api::textEntity>>());
    case td_api::setLogTagVerbosityLevel::ID:
      return td_api::make_object<td_api::ok>();
    default:
      LOG(FATAL) << "Unsupported synchronous request " << to_string(request);
      return nullptr;
  }
}

std::shared_ptr<NetQueryStats> create_net_query_stats() {
  return std::make_shared<NetQueryStats>();
}

void dump_pending_network_queries(NetQueryStats &) {
}

uint64 get_pending_network_query_count(NetQueryStats &) {
  return 0;
}

}  // namespace td
