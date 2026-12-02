#pragma once

// Keep this in sync with the git tag and the packaging scripts. The wire protocol version is separate: kProtocolVersion in
// protocol/frame_packet.h only changes when the byte layout changes.
<<<<<<< HEAD
#define MOLINK_VERSION "0.12.54"
=======
#define MOLINK_VERSION "0.12.53"
>>>>>>> 97f4e94 (feat(cursor): 默认不把被控端光标画进画面，客户端用本机光标)
#define MOLINK_PRODUCT_NAME "moLink"
#define MOLINK_CORE_SERVICE "moLink Core"

// Built-in directory used when the user has not configured a custom URL and
// the remote directory switch is on.
#define MOLINK_DEFAULT_SERVER_URL "https://molink.ssvr.top:28430"
