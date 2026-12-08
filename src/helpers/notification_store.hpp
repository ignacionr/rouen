#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "glaze_include.hpp"
#include "platform_utils.hpp"
#include "sqlite.hpp"

namespace rouen::helpers {

struct stored_notification {
    int64_t id{0};
    std::string external_id;
    uint64_t received_at_ms{0};
    std::string received_at_iso;
    std::string source{"local"};
    std::string app;
    std::string title;
    std::string subtitle;
    std::string body;
    std::string message;
    bool spoken{false};
    bool read{false};
};

struct notification_query {
    std::string app;
    std::string source;
    std::string search;
    uint64_t since_ms{0};
    std::size_t limit{50};
    bool unread_only{false};
};

class notification_store {
public:
    static notification_store& instance() {
        static notification_store inst;
        return inst;
    }

    notification_store() : db_(resolve_db_path()) {
        ensure_schema();
    }

    explicit notification_store(const std::string& custom_db_path) : db_(custom_db_path) {
        ensure_schema();
    }

    static uint64_t current_epoch_ms() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }

    static std::string format_utc_iso8601(uint64_t epoch_ms) {
        std::time_t const t = static_cast<std::time_t>(epoch_ms / 1000ULL);
        std::tm tm_utc{};
#if defined(_WIN32)
        gmtime_s(&tm_utc, &t);
#else
        gmtime_r(&t, &tm_utc);
#endif
        char buf[32]{};
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
        return std::string(buf);
    }

    /**
     * Record a notification in SQLite.
     * If external_id is non-empty and already exists, does not duplicate:
     *   - enriches app/title/subtitle/body if they were previously empty
     *   - returns {existing_id, false}
     * Otherwise inserts a new row and returns {new_row_id, true}.
     */
    std::pair<int64_t, bool> record(const stored_notification& item) {
        std::lock_guard<std::mutex> const lock(write_mutex_);

        uint64_t const ts_ms = item.received_at_ms > 0 ? item.received_at_ms : current_epoch_ms();
        std::string const ts_iso = item.received_at_iso.empty() ? format_utc_iso8601(ts_ms) : item.received_at_iso;
        std::string const src = item.source.empty() ? "local" : item.source;
        std::string const msg = !item.message.empty() ? item.message : item.body;

        if (!item.external_id.empty()) {
            std::optional<stored_notification> existing = find_by_external_id_locked(item.external_id);
            if (existing.has_value()) {
                bool const existing_unstructured = existing->app.empty() && existing->title.empty();
                bool needs_enrich =
                    (existing->app.empty() && !item.app.empty()) ||
                    (existing->title.empty() && !item.title.empty()) ||
                    (existing->subtitle.empty() && !item.subtitle.empty()) ||
                    (existing->body.empty() && !item.body.empty()) ||
                    (existing_unstructured && !item.body.empty() && existing->body != item.body);
                if (needs_enrich) {
                    std::string const new_app = existing->app.empty() ? item.app : existing->app;
                    std::string const new_title = existing->title.empty() ? item.title : existing->title;
                    std::string const new_subtitle = existing->subtitle.empty() ? item.subtitle : existing->subtitle;
                    std::string const new_body = (existing->body.empty() || (existing_unstructured && !item.body.empty()))
                        ? item.body
                        : existing->body;
                    std::string const new_msg = !msg.empty() ? msg : existing->message;
                    db_.exec(
                        "UPDATE notifications SET app = ?, title = ?, subtitle = ?, body = ?, message = ? WHERE id = ?;",
                        nullptr,
                        new_app,
                        new_title,
                        new_subtitle,
                        new_body,
                        new_msg,
                        static_cast<long long>(existing->id));
                }
                return {existing->id, false};
            }

            db_.exec(
                "INSERT INTO notifications ("
                "external_id, received_at_ms, received_at_iso, source, app, title, subtitle, body, message, spoken, read"
                ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                nullptr,
                item.external_id,
                static_cast<long long>(ts_ms),
                ts_iso,
                src,
                item.app,
                item.title,
                item.subtitle,
                item.body,
                msg,
                item.spoken ? 1 : 0,
                item.read ? 1 : 0);
        } else {
            db_.exec(
                "INSERT INTO notifications ("
                "external_id, received_at_ms, received_at_iso, source, app, title, subtitle, body, message, spoken, read"
                ") VALUES (NULL, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                nullptr,
                static_cast<long long>(ts_ms),
                ts_iso,
                src,
                item.app,
                item.title,
                item.subtitle,
                item.body,
                msg,
                item.spoken ? 1 : 0,
                item.read ? 1 : 0);
        }

        int64_t new_id = 0;
        db_.exec("SELECT last_insert_rowid();", [&new_id](sqlite3_stmt* stmt) {
            new_id = sqlite3_column_int64(stmt, 0);
        });
        return {new_id, true};
    }

    bool has_external_id(const std::string& external_id) {
        if (external_id.empty()) return false;
        std::lock_guard<std::mutex> const lock(write_mutex_);
        return find_by_external_id_locked(external_id).has_value();
    }

    std::vector<stored_notification> query(const notification_query& q = {}) {
        std::vector<stored_notification> out;
        std::size_t const clamped_limit = (q.limit == 0) ? 50 : std::min<std::size_t>(q.limit, 500);

        std::string const like_pattern = q.search.empty() ? std::string{} : ("%" + q.search + "%");
        long long const since_val = static_cast<long long>(q.since_ms);
        int const unread_flag = q.unread_only ? 1 : 0;

        db_.exec(
            "SELECT id, COALESCE(external_id, ''), received_at_ms, received_at_iso, "
            "source, app, title, subtitle, body, message, spoken, read "
            "FROM notifications "
            "WHERE (? = '' OR LOWER(app) = LOWER(?)) "
            "  AND (? = '' OR LOWER(source) = LOWER(?) OR LOWER(source) LIKE LOWER(? || '%')) "
            "  AND (? = 0 OR received_at_ms >= ?) "
            "  AND (? = 0 OR read = 0) "
            "  AND (? = '' OR app LIKE ? COLLATE NOCASE OR title LIKE ? COLLATE NOCASE "
            "       OR subtitle LIKE ? COLLATE NOCASE OR body LIKE ? COLLATE NOCASE "
            "       OR message LIKE ? COLLATE NOCASE) "
            "ORDER BY received_at_ms DESC, id DESC "
            "LIMIT ?;",
            [&out](sqlite3_stmt* stmt) {
                out.push_back(read_row(stmt));
            },
            q.app, q.app,
            q.source, q.source, q.source,
            since_val, since_val,
            unread_flag,
            like_pattern, like_pattern, like_pattern, like_pattern, like_pattern, like_pattern,
            static_cast<long long>(clamped_limit));

        return out;
    }

    std::size_t count(bool unread_only = false) {
        int64_t total = 0;
        if (unread_only) {
            db_.exec("SELECT COUNT(*) FROM notifications WHERE read = 0;", [&total](sqlite3_stmt* stmt) {
                total = sqlite3_column_int64(stmt, 0);
            });
        } else {
            db_.exec("SELECT COUNT(*) FROM notifications;", [&total](sqlite3_stmt* stmt) {
                total = sqlite3_column_int64(stmt, 0);
            });
        }
        return total > 0 ? static_cast<std::size_t>(total) : 0;
    }

    void mark_read(int64_t id = 0) {
        std::lock_guard<std::mutex> const lock(write_mutex_);
        if (id > 0) {
            db_.exec("UPDATE notifications SET read = 1 WHERE id = ?;", nullptr, static_cast<long long>(id));
        } else {
            db_.exec("UPDATE notifications SET read = 1 WHERE read = 0;");
        }
    }

    void clear_all() {
        std::lock_guard<std::mutex> const lock(write_mutex_);
        db_.exec("DELETE FROM notifications;");
    }

private:
    static std::string resolve_db_path() {
        auto const path = platform::get_user_data_path("notifications.db");
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path());
        }
        return path.string();
    }

    static stored_notification read_row(sqlite3_stmt* stmt) {
        auto col_str = [stmt](int idx) -> std::string {
            const unsigned char* txt = sqlite3_column_text(stmt, idx);
            return txt ? reinterpret_cast<const char*>(txt) : "";
        };
        stored_notification n;
        n.id = sqlite3_column_int64(stmt, 0);
        n.external_id = col_str(1);
        n.received_at_ms = static_cast<uint64_t>(std::max<int64_t>(0, sqlite3_column_int64(stmt, 2)));
        n.received_at_iso = col_str(3);
        n.source = col_str(4);
        n.app = col_str(5);
        n.title = col_str(6);
        n.subtitle = col_str(7);
        n.body = col_str(8);
        n.message = col_str(9);
        n.spoken = sqlite3_column_int(stmt, 10) != 0;
        n.read = sqlite3_column_int(stmt, 11) != 0;
        return n;
    }

    std::optional<stored_notification> find_by_external_id_locked(const std::string& external_id) {
        std::optional<stored_notification> found;
        db_.exec(
            "SELECT id, COALESCE(external_id, ''), received_at_ms, received_at_iso, "
            "source, app, title, subtitle, body, message, spoken, read "
            "FROM notifications WHERE external_id = ? LIMIT 1;",
            [&found](sqlite3_stmt* stmt) {
                found = read_row(stmt);
            },
            external_id);
        return found;
    }

    void ensure_schema() {
        db_.ensure_table(
            "notifications",
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "external_id TEXT UNIQUE, "
            "received_at_ms INTEGER NOT NULL, "
            "received_at_iso TEXT NOT NULL, "
            "source TEXT NOT NULL DEFAULT 'local', "
            "app TEXT NOT NULL DEFAULT '', "
            "title TEXT NOT NULL DEFAULT '', "
            "subtitle TEXT NOT NULL DEFAULT '', "
            "body TEXT NOT NULL DEFAULT '', "
            "message TEXT NOT NULL DEFAULT '', "
            "spoken INTEGER NOT NULL DEFAULT 0, "
            "read INTEGER NOT NULL DEFAULT 0");
        db_.exec("CREATE INDEX IF NOT EXISTS idx_notifications_received_at ON notifications(received_at_ms DESC);");
        db_.exec("CREATE INDEX IF NOT EXISTS idx_notifications_app ON notifications(app);");
        db_.exec("CREATE INDEX IF NOT EXISTS idx_notifications_source ON notifications(source);");
    }

    hosting::db::sqlite db_;
    std::mutex write_mutex_;
};

} // namespace rouen::helpers
