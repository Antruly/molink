#pragma once

#include <nlohmann/json.hpp>

namespace molink {

struct app_settings;
struct server_status;

/// The `/api/server` view of the directory status, including the registration
/// failure details. Shared with the tests so the endpoint's field names and
/// formatting are asserted, not re-implemented.
nlohmann::json server_status_json(const app_settings& settings,
                                  const server_status& status);

}  // namespace molink
