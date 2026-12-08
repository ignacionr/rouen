#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../registrar.hpp"
#include "config_service.hpp"
#include "debug.hpp"
#include "glaze_include.hpp"
#include "notification_store.hpp"
#include "presence_service.hpp"

struct notify_service {
    struct notification_entry {
        std::uint64_t id;
        std::string timestamp;
        std::string preview;
        std::string message;
        std::chrono::system_clock::time_point created_at;
        std::string external_id;
        std::string source{"local"};
        std::string app;
        std::string title;
        std::string subtitle;
        std::string body;
    };

    struct notification_payload {
        std::string external_id;
        std::string source{"local"};
        std::string app;
        std::string title;
        std::string subtitle;
        std::string body;
        std::string message;
        uint64_t received_at_ms{0};
        std::string received_at_iso;
        bool spoken{true};
        bool honor_spoken_flag{false}; // If true, spoken==false suppresses local TTS even when global TTS is enabled
        bool quiet_backfill{false};    // If true, stores in SQLite/history without speaking or logging loudly
    };

    static constexpr std::size_t max_history = 200;

    notify_service() {
        registrar::add<std::function<void(std::string const&)>>(
            "notify",
            std::make_shared<std::function<void(std::string const&)>>(
                [](std::string const& message) {
                    notification_payload payload{};
                    payload.source = "local";
                    payload.body = message;
                    payload.message = message;
                    payload.spoken = true;
                    payload.honor_spoken_flag = false;
                    emit(payload);
                }
            )
        );
        registrar::add<std::function<bool(const notification_payload&)>>(
            "notify_structured",
            std::make_shared<std::function<bool(const notification_payload&)>>(
                [](const notification_payload& payload) {
                    return emit(payload);
                }
            )
        );
    }

    static std::string format_message(const notification_payload& p) {
        if (!p.message.empty()) {
            return p.message;
        }
        std::string out;
        if (!p.app.empty()) {
            out += "[" + p.app + "] ";
        }
        if (!p.title.empty()) {
            out += p.title;
            if (!p.subtitle.empty() && p.subtitle != p.title) {
                out += " (" + p.subtitle + ")";
            }
            if (!p.body.empty()) {
                out += ": " + p.body;
            }
        } else if (!p.subtitle.empty()) {
            out += p.subtitle;
            if (!p.body.empty()) {
                out += ": " + p.body;
            }
        } else {
            out += p.body;
        }
        return out;
    }

    /**
     * Unified structured notification emitter.
     * Returns true if this was a newly recorded notification (false if deduplicated by external_id).
     */
    static bool emit(const notification_payload& raw_payload) {
        std::string const formatted = format_message(raw_payload);
        if (formatted.empty()) {
            return false;
        }

        uint64_t const ts_ms = raw_payload.received_at_ms > 0
            ? raw_payload.received_at_ms
            : rouen::helpers::notification_store::current_epoch_ms();
        std::string const ts_iso = raw_payload.received_at_iso.empty()
            ? rouen::helpers::notification_store::format_utc_iso8601(ts_ms)
            : raw_payload.received_at_iso;
        std::string const src = raw_payload.source.empty() ? "local" : raw_payload.source;

        rouen::helpers::stored_notification to_store{
            .external_id = raw_payload.external_id,
            .received_at_ms = ts_ms,
            .received_at_iso = ts_iso,
            .source = src,
            .app = raw_payload.app,
            .title = raw_payload.title,
            .subtitle = raw_payload.subtitle,
            .body = raw_payload.body.empty() ? formatted : raw_payload.body,
            .message = formatted,
            .spoken = raw_payload.spoken,
            .read = false
        };

        int64_t db_id = 0;
        bool inserted = true;
        try {
            auto& st = active_store();
            auto [row_id, was_inserted] = st.record(to_store);
            db_id = row_id;
            inserted = was_inserted;
        } catch (const std::exception& e) {
            NOTIFY_WARN(std::format("Failed to persist notification in SQLite: {}", e.what()));
        }

        if (!inserted) {
            return false;
        }

        record_notification(formatted, raw_payload, ts_ms);

        // Publish structured event to event_bus_host if registered
        if (auto bus_pub = registrar::try_get<std::function<void(const std::string&, const std::string&, const glz::json_t&)>>("event_bus_publish")) {
            std::string const topic = make_event_topic(src, raw_payload.app);
            glz::json_t evt_payload{
                {"id", static_cast<double>(db_id)},
                {"external_id", raw_payload.external_id},
                {"source", src},
                {"app", raw_payload.app},
                {"title", raw_payload.title},
                {"subtitle", raw_payload.subtitle},
                {"body", to_store.body},
                {"message", formatted},
                {"received_at_ms", static_cast<double>(ts_ms)},
                {"received_at_iso", ts_iso},
                {"spoken", raw_payload.spoken},
                {"backfill", raw_payload.quiet_backfill}
            };
            (*bus_pub)(topic, src, evt_payload);
        }

        if (!raw_payload.quiet_backfill) {
            bool const allow_speech = spoken_notifications_enabled() &&
                                      (!raw_payload.honor_spoken_flag || raw_payload.spoken);
            if (allow_speech) {
                bool follow_presence = CONFIG_SERVICE()->get_typed<bool>("ROUEN_NOTIFY_FOLLOW_PRESENCE").value_or(false);
                if (!follow_presence || is_user_present()) {
                    speak_notification(formatted);
                } else {
                    NOTIFY_DEBUG(std::format("Spoken notification suppressed locally; user was last active on: {}", last_active_client()));
                }
            }
            NOTIFY_INFO(formatted);
        } else {
            NOTIFY_DEBUG(std::format("Backfilled notification [{}]: {}", raw_payload.external_id, formatted));
        }

        return true;
    }

    static std::vector<rouen::helpers::stored_notification> query_stored(const rouen::helpers::notification_query& q = {}) {
        try {
            return active_store().query(q);
        } catch (const std::exception& e) {
            NOTIFY_WARN(std::format("Failed to query notification store: {}", e.what()));
            return {};
        }
    }

    static std::size_t stored_count(bool unread_only = false) {
        try {
            return active_store().count(unread_only);
        } catch (...) {
            return 0;
        }
    }

    static void mark_stored_read(int64_t id = 0) {
        try {
            active_store().mark_read(id);
        } catch (...) {}
    }

    static void set_store_for_testing(rouen::helpers::notification_store* store) {
        std::lock_guard<std::mutex> const lock(store_override_mutex_);
        test_store_override_ = store;
    }

    static bool is_notification_hub() {
        return CONFIG_SERVICE()->get_typed<bool>("ROUEN_NOTIFICATION_HUB").value_or(false);
    }

    static std::string last_active_client() {
        return rouen::services::presence_service::instance().get_last_active_client_id();
    }

    static bool is_user_present() {
        return rouen::services::presence_service::instance().should_notify_locally();
    }

    static std::string recommended_notification_target() {
        return rouen::services::presence_service::instance().get_recommended_notification_target();
    }

    static std::pair<bool, std::string> route_notification(const std::string& message, const std::string& explicit_target = "", bool spoken = true) {
        return rouen::services::presence_service::instance().route_notification(message, explicit_target, spoken);
    }

    static std::vector<notification_entry> history_snapshot() {
        std::lock_guard<std::mutex> lock(history_mutex_);
        return {history_.rbegin(), history_.rend()};
    }

    static bool spoken_notifications_enabled() {
        return CONFIG_SERVICE()->get_typed<bool>("ROUEN_SPOKEN_NOTIFICATIONS").value_or(true);
    }

    static bool set_spoken_notifications_enabled(bool enabled) {
        return CONFIG_SERVICE()->set_env_value("ROUEN_SPOKEN_NOTIFICATIONS", enabled ? "1" : "0", true);
    }

    static void speak_notification(const std::string& message) {
        std::thread([message]() {
            std::string safe_message;
            safe_message.reserve(message.size());

            for (char c : message) {
                if (c == '"') {
                    safe_message += "\\\"";
                } else if (c == '\\') {
                    safe_message += "\\\\";
                } else if (c == '`' || c == '$' || c == '(' || c == ')' || c == ';' || c == '&' || c == '|' || c == '\n' || c == '\r') {
                    safe_message += ' ';
                } else {
                    safe_message += c;
                }
            }

            std::string say_path = CONFIG_SERVICE()->get_say_path();
            [[maybe_unused]] int system_result = system(std::format("\"{}\" \"{}\"", say_path, safe_message).c_str());
        }).detach();
    }

private:
    inline static std::atomic<std::uint64_t> next_id_{1};
    inline static std::mutex history_mutex_;
    inline static std::deque<notification_entry> history_;
    inline static std::mutex store_override_mutex_;
    inline static rouen::helpers::notification_store* test_store_override_{nullptr};

    static rouen::helpers::notification_store& active_store() {
        std::lock_guard<std::mutex> const lock(store_override_mutex_);
        if (test_store_override_ != nullptr) {
            return *test_store_override_;
        }
        return rouen::helpers::notification_store::instance();
    }

    static std::string sanitize_topic_segment(std::string_view raw) {
        std::string out;
        out.reserve(raw.size());
        for (char c : raw) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (std::isalnum(uc)) {
                out.push_back(static_cast<char>(std::tolower(uc)));
            } else if (c == '_' || c == '-' || c == '.') {
                out.push_back(c);
            }
        }
        return out;
    }

    static std::string make_event_topic(std::string_view source, std::string_view app) {
        if (app.empty()) {
            return "notification:received";
        }
        std::string src_prefix(source);
        if (auto colon = src_prefix.find(':'); colon != std::string::npos) {
            src_prefix.resize(colon);
        }
        std::string const clean_src = sanitize_topic_segment(src_prefix);
        std::string const clean_app = sanitize_topic_segment(app);
        if (clean_app.empty()) {
            return "notification:received";
        }
        if (clean_src.empty()) {
            return "notification:" + clean_app;
        }
        return "notification:" + clean_src + ":" + clean_app;
    }

    static void record_notification(const std::string& message, const notification_payload& payload, uint64_t ts_ms) {
        auto tp = std::chrono::system_clock::time_point(std::chrono::milliseconds(ts_ms));
        notification_entry entry{
            .id = next_id_.fetch_add(1, std::memory_order_relaxed),
            .timestamp = std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(tp)),
            .preview = make_preview(message),
            .message = message,
            .created_at = tp,
            .external_id = payload.external_id,
            .source = payload.source.empty() ? "local" : payload.source,
            .app = payload.app,
            .title = payload.title,
            .subtitle = payload.subtitle,
            .body = payload.body
        };

        std::lock_guard<std::mutex> lock(history_mutex_);
        history_.push_back(std::move(entry));
        while (history_.size() > max_history) {
            history_.pop_front();
        }
    }

    static std::string make_preview(const std::string& message) {
        std::string first_line = message;
        if (auto newline_pos = first_line.find_first_of("\r\n"); newline_pos != std::string::npos) {
            first_line.resize(newline_pos);
        }

        auto first_non_space = std::find_if_not(first_line.begin(), first_line.end(), [](unsigned char c) {
            return std::isspace(c) != 0;
        });
        first_line.erase(first_line.begin(), first_non_space);

        constexpr std::size_t max_preview_length = 80;
        if (first_line.size() > max_preview_length) {
            first_line.resize(max_preview_length - 3);
            first_line += "...";
        }

        return first_line.empty() ? std::string("(empty notification)") : first_line;
    }
};
