#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace molink {

/// One structured field on a diagnostic line.
struct diag_field {
  std::string key;
  std::string value;
};

/// Severity of a diagnostic line. `debug` is per-event detail (one line per
/// frame); it is filtered out unless the minimum level is lowered, so the
/// default file stays a 2-second summary timeline.
enum class diag_level { debug, info, warn, error };

/// Rank used for level filtering; higher is more severe.
int diag_level_rank(diag_level level);

/// Parses "debug"/"info"/"warn"/"error" (case-insensitive). False when the
/// name is not recognised.
bool diag_level_from_name(const std::string& name, diag_level& out);

/// A daily-rolling, local-only diagnostic log.
///
/// * One file per local calendar day (`molink-YYYYMMDD.log`), kept for
///   `retention_days`; older files are removed on the first write of the day
///   and by an explicit cleanup at startup.
/// * A single file is capped at `max_file_bytes`; when it would overflow it
///   is renamed to `...log.1` and a fresh file starts (the previous `.1` is
///   replaced).
/// * Every line is also kept in a small in-memory ring buffer, so `tail`
///   still works while recording is switched off.
/// * Nothing is ever uploaded. The line builder redacts credentials and
///   clipboard content before anything reaches the file or the ring.
///
/// Lines are formatted on the caller's thread and appended to a bounded queue;
/// a background thread batches them into one open/write/flush/close. A full
/// queue drops its oldest line and increments `dropped`, so `log()` never
/// blocks on the disk. `app.start`/`app.exit`/`app.crash` bypass the queue and
/// are written synchronously (the writer may already have stopped during
/// shutdown).
///
/// `now_ms` is injectable so retention and rotation can be tested with a
/// fake clock. All methods are thread-safe.
class diag_log {
 public:
  explicit diag_log(std::string directory, bool enabled = true,
                    int retention_days = 7,
                    uint64_t max_file_bytes = 32ull * 1024 * 1024,
                    std::function<int64_t()> now_ms = {},
                    std::size_t ring_lines = 2000,
                    diag_level min_level = diag_level::info,
                    std::size_t queue_lines = 8192);
  ~diag_log();

  diag_log(const diag_log&) = delete;
  diag_log& operator=(const diag_log&) = delete;

  /// Switches recording on or off. Switching off keeps the ring buffer and
  /// leaves existing files alone; it never creates the directory.
  void set_enabled(bool enabled);
  bool enabled() const;

  /// Waits (bounded at 2 s) until every line enqueued before the call has
  /// reached the file. Used by tests and by callers that want a stable file.
  void flush();

  /// Drains the queue, stops the writer thread and joins it. Bounded at 2 s;
  /// on timeout the remaining lines are counted as dropped and a
  /// `log.dropped` line is written. Idempotent.
  void stop();

  /// Lines below this level are dropped before formatting. Defaults to info;
  /// MOLINK_DIAG_LEVEL=debug (or MOLINK_DIAG_DEBUG=1) lowers it for the
  /// process-wide logger so the per-frame lines can be collected on a host.
  void set_min_level(diag_level level);
  diag_level min_level() const;
  /// Whether a line at @p level would be written. Callers use this before
  /// building per-frame fields, which are cheap but not free.
  bool would_log(diag_level level) const;

  void log(diag_level level, const std::string& event,
           const std::string& message = std::string(),
           const std::vector<diag_field>& fields = {});

  /// The newest `lines` lines, newest file first, capped at 256 KiB. When
  /// recording was never enabled (or no file exists) this falls back to the
  /// in-memory ring. An over-long result starts with a truncation marker.
  std::string tail(int lines) const;

  /// Directory, retention, size of the file currently being written and the
  /// recording switch. The directory is reported even while disabled.
  struct info {
    std::string directory;
    int retention_days = 7;
    uint64_t current_bytes = 0;
    bool enabled = false;
    std::string current_file;
  };
  info describe() const;

  /// Counters for `/api/state`: every accepted `log()` call (`lines`), lines
  /// lost to a full queue or a shutdown timeout (`dropped`), lines still
  /// queued (`pending`) and the duration of the most recent batch write.
  struct stats {
    uint64_t lines = 0;
    uint64_t dropped = 0;
    uint64_t pending = 0;
    double flush_ms = 0.0;
  };
  stats metrics() const;

  /// Removes `molink-YYYYMMDD.log*` files whose day is older than the
  /// retention window. Does nothing when the directory does not exist.
  std::size_t cleanup_old_files();

  const std::string& directory() const { return directory_; }

  // ---- pure helpers, exposed for tests --------------------------------
  static bool is_secret_key(const std::string& key);
  static std::string sanitize_message(const std::string& message);
  static std::string format_line(int64_t epoch_ms, diag_level level,
                                 const std::string& event,
                                 const std::string& message,
                                 const std::vector<diag_field>& fields);
  static std::string file_name_for_day(int64_t epoch_ms);
  static int day_number(int64_t epoch_ms);

 private:
  struct pending_line {
    std::string text;
    int64_t now = 0;
    uint64_t seq = 0;
  };

  int64_t now_ms() const;
  void writer_loop();
  void write_batch(const std::vector<pending_line>& batch);
  void open_for_day_locked(int64_t now);
  void rotate_locked();
  void push_ring_locked(const std::string& line);
  std::size_t cleanup_old_files_locked(int today);

  std::string directory_;
  std::atomic<bool> enabled_;
  int retention_days_;
  uint64_t max_file_bytes_;
  std::function<int64_t()> now_ms_;
  std::size_t ring_capacity_;
  std::size_t queue_capacity_;
  diag_level min_level_;

  /// Protects the ring, the queue, the sequence counters and the metrics.
  /// Never held across file I/O.
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable flush_cv_;
  /// Serialises file state and the actual open/write/flush/close calls.
  mutable std::mutex io_mutex_;
  std::mutex stop_mutex_;
  std::thread writer_;

  std::deque<std::string> ring_;
  std::deque<pending_line> queue_;
  bool stop_ = false;
  bool writer_finished_ = false;
  uint64_t enqueued_seq_ = 0;
  uint64_t written_seq_ = 0;
  uint64_t lines_logged_ = 0;
  uint64_t dropped_ = 0;
  std::atomic<int64_t> last_flush_us_{0};

  /// Open stream state. Empty path means no file is open.
  std::string current_path_;
  uint64_t current_bytes_ = 0;
  int open_day_ = -1;
  int last_cleanup_day_ = -1;
  /// Set after a filesystem error so a broken directory does not retry on
  /// every line (the ring buffer keeps working).
  std::atomic<bool> file_broken_{false};
  mutable std::string last_error_;
};

/// The process-wide logger used by the core. Its directory follows the
/// platform convention (Linux XDG data dir, Windows ProgramData, macOS
/// ~/Library/Logs) unless MOLINK_DIAG_LOG_DIR overrides it.
diag_log& diag();
std::string default_diag_directory();

}  // namespace molink
