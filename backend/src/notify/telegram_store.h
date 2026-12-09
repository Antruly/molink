#pragma once

#include <string>

namespace molink::notify {

/// Where a `/bind` leaves the chat it bound. Only the chat id is written: the
/// bot token stays in the environment, because the settings directory is
/// served to the local page and a token on disk would be readable there.
///
/// `<dir>/telegram_chat`, one id per file, owner-only, replaced atomically so
/// a crash never leaves a half-written value.
std::string bound_chat_path(const std::string& dir);

/// The persisted chat id, or an empty string when the file is missing,
/// unreadable, or does not hold a plain chat id. Never throws.
std::string load_bound_chat(const std::string& dir);

/// Persists @p chat_id for the next start. Returns false and fills @p error
/// when the write fails; the caller keeps the binding for this run either way.
bool save_bound_chat(const std::string& dir, const std::string& chat_id,
                     std::string& error);

}  // namespace molink::notify
