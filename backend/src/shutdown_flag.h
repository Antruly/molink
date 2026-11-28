#pragma once

namespace molink {

/// 进程进入退出流程时置位。
///
/// 为什么需要它：退出时 `~uvcpp_web_app` 会销毁 tcp 客户端，但它自己还会泵几轮
/// 循环 —— 那时排队的 QUIC 包仍会被投递进我们的回调。回调里再往浏览器的
/// `ws_connection` 发消息，uvcpp 的 `pump_send()` 会拿着已经被销毁的 `tcp_`
/// 去 `write()`，当场 SIGSEGV（`uvcpp_tcp_client::has_status` 里 `this == nullptr`，
/// 见 2026-11-29 的 crash-*.txt）。
///
/// 所以退出顺序是：先 `begin_shutdown()`，再销毁任何 uvcpp 对象；所有可能往
/// 浏览器发消息的回调在动手前先问一句 `shutting_down()`。
void begin_shutdown();

/// 进程是否正在退出。热路径只读一个原子量。
bool shutting_down();

}  // namespace molink
