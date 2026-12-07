#pragma once

#include <string>

/// Making a downloaded file runnable is the one install step with no portable
/// spelling: POSIX carries it in the mode bits, Windows in the extension and
/// the security descriptor. The updater only needs to know whether the staged
/// file can be started before it replaces the running one, so that decision
/// lives here instead of inside update_service.cpp.
namespace molink::platform {

/// Marks @p path runnable by owner, group and others (POSIX mode 0755).
///
/// Returns false and fills @p error when the file cannot be touched; @p error
/// is left untouched on success. Windows keeps executability in the extension,
/// so there the call only checks that the staged file exists and rewrites
/// nothing about it.
bool make_executable(const std::string& path, std::string* error);

}  // namespace molink::platform
