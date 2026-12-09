#include "notify/telegram_store.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/private_file.h"

namespace molink::notify {
namespace {

/// A chat id as Telegram spells it: an optional '-' for a group/channel plus
/// digits. Private chats are positive, but a negative id is accepted on read
/// so a value written by a future group binding is not silently dropped as
/// corruption.
bool valid_chat_id(const std::string& text) {
  if (text.empty()) return false;
  std::size_t start = text.front() == '-' ? 1 : 0;
  if (start >= text.size()) return false;
  return std::all_of(text.begin() + static_cast<std::ptrdiff_t>(start),
                     text.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

}  // namespace

std::string bound_chat_path(const std::string& dir) {
  if (dir.empty()) return std::string();
  return (std::filesystem::path(dir) / "telegram_chat").string();
}

std::string load_bound_chat(const std::string& dir) {
  const std::string path = bound_chat_path(dir);
  if (path.empty()) return std::string();
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::string();
  std::string value;
  std::getline(in, value);
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back()))) {
    value.pop_back();
  }
  const std::size_t first =
      value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return std::string();
  value.erase(0, first);
  return valid_chat_id(value) ? value : std::string();
}

bool save_bound_chat(const std::string& dir, const std::string& chat_id,
                     std::string& error) {
  error.clear();
  if (!valid_chat_id(chat_id)) {
    error = "not a chat id";
    return false;
  }
  const std::string path = bound_chat_path(dir);
  if (path.empty()) {
    error = "no configuration directory";
    return false;
  }
  return platform::write_private_file(path, chat_id + "\n", error);
}

}  // namespace molink::notify
