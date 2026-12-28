//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Generates the conversion of every TDLib object from and to JSON for test/handover/order/fake_client_actor.cpp by the
// generator of TDLib itself. TDLib generates only what a client needs: requests from JSON, and answers and updates to
// JSON; a fake TDLib needs the opposite.
//
// Usage: order-test-generate-json <td_api.tlo> <base name of the files> <number of the files>

#include "tl_json_converter.h"

#include "td/tl/tl_config.h"
#include "td/tl/tl_generate.h"

#include "td/utils/common.h"
#include "td/utils/filesystem.h"
#include "td/utils/logging.h"
#include "td/utils/misc.h"
#include "td/utils/port/path.h"

#include <string>

// replaces every occurrence of a string in a file, which must have it, so that a change of the generator is noticed
static void replace_in_file(const std::string &name, const std::string &from, const std::string &to) {
  auto content = td::read_file_str(name).move_as_ok();
  auto pos = content.find(from);
  LOG_CHECK(pos != std::string::npos) << "No \"" << from << "\" in " << name;
  for (; pos != std::string::npos; pos = content.find(from, pos + to.size())) {
    content.replace(pos, from.size(), to);
  }
  td::write_file(name, content).ensure();
}

int main(int argc, char *argv[]) {
  if (argc != 4) {
    LOG(ERROR) << "Usage: " << argv[0] << " <td_api.tlo> <base name of the files> <number of the files>";
    return 2;
  }
  std::string base_name = argv[2];
  auto file_count = td::to_integer<int>(td::Slice(argv[3]));
  auto get_name = [&](int file_number) { return base_name + "_" + td::to_string(file_number) + ".cpp"; };
  // the generator compares its result with the old file, and the old files were changed below
  td::unlink(base_name + ".h").ignore();
  for (int i = 0; i < file_count; i++) {
    td::unlink(get_name(i)).ignore();
  }
  td::gen_json_converter(td::tl::read_tl_config_from_file(argv[1]), base_name, td::tl::TL_writer::Client, file_count);

  // the generator writes the functions of the base classes only for the mode Server; here requests are converted to
  // JSON and objects from JSON
  for (const auto &name : {base_name + ".h", get_name(0)}) {
    replace_in_file(name, "Status from_json(td_api::object_ptr<Function> &to",
                    "Status from_json(td_api::object_ptr<Object> &to");
    replace_in_file(name, "const td_api::object_ptr<Object> &value)", "const td_api::object_ptr<Function> &value)");
    replace_in_file(name, "const Object &object)", "const Function &object)");
  }
  replace_in_file(get_name(0), " &>(object));", " &>(static_cast<const ::td::TlObject &>(object)));");
  // only answers and updates are converted from JSON
  replace_in_file(get_name(0), "namespace td_api {\n",
                  "namespace td_api {\n"
                  "template <class T>\n"
                  "static Status from_json(T &, JsonObject &) {\n"
                  "  return Status::Error(\"The object isn't in answers and updates\");\n"
                  "}\n");
  // the generator can't write a vector of bytes, which only setPassportElementErrors has; the test doesn't read it
  int file_with_bytes = 0;
  while (td::read_file_str(get_name(file_with_bytes)).move_as_ok().find("UNSUPPORTED") == std::string::npos) {
    file_with_bytes++;
  }
  replace_in_file(get_name(file_with_bytes), "UNSUPPORTED STORED VECTOR OF BYTES", "vector<int32>()");
}
