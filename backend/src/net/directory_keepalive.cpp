#include "net/directory_keepalive.h"

#include "net/directory_stage.h"

namespace molink::net {

int pending_retry_delay_ms(int consecutive_failures) {
  if (consecutive_failures <= 0) return 0;
  return pending_backoff_ms(consecutive_failures);
}

}  // namespace molink::net
