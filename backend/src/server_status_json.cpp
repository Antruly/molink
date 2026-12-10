#include "server_status_json.h"

#include "server_client.h"
#include "settings.h"

namespace molink {

nlohmann::json server_status_json(const app_settings& settings,
                                  const server_status& status) {
  nlohmann::json json;
  json["url"] = effective_server_url(settings);
  json["custom_url"] = settings.server_url;
  json["default_url"] = default_server_url();
  json["invite"] = settings.server_invite;
  json["ca"] = settings.server_ca;
  json["enabled"] = settings.server_enabled;
  json["using_default"] =
      settings.server_enabled && settings.server_url.empty();
  json["registered"] = status.registered;
  json["online"] = status.online;
  json["device_id"] = status.device_id;
  json["display_id"] = status.display_id;
  // Which ID to show/copy: the display form once the directory knows this
  // host, otherwise the stored id. Computed by the same helper /api/device
  // uses, so the settings page and the home page cannot pick differently.
  json["public_id"] = public_device_id(status.device_id, status);
  json["domain"] = status.domain;
  json["domain_valid"] = status.domain_valid;
  json["last_error"] = status.last_error;
  json["last_error_at"] = status.last_error_at;
  json["consecutive_failures"] = status.consecutive_failures;
  return json;
}

}  // namespace molink
