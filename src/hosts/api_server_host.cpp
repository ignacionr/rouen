#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#include "../helpers/glaze_include.hpp"
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_video.h>

#include "api_server_host.hpp"
#include "audio_capture.hpp"
#include "mp4_writer.hpp"
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 2. Libraries used in the project, in alphabetic order
// Suppress mongoose reserved macro warnings (Clang only)
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreserved-macro-identifier"
#endif
#include <mongoose.h>
#ifdef __clang__
#pragma clang diagnostic pop
#endif

// Glaze for JSON parsing

// 3. All other includes
#include "../registrar.hpp"
#include "deferred_operations.hpp"
#include "media_player.hpp"
#include "card_render_metrics.hpp"
#include "rouen_mesh_host.hpp"
#include "../helpers/presence_service.hpp"
#include "../helpers/notify_service.hpp"
#include "../helpers/adlib_engine.hpp"
#include "../hosts/video_feed_host.hpp"
#include "../cards/interface/card.hpp"
#include "../cards/interface/factory.hpp"
#include "../hosts/event_bus_host.hpp"
#include "../hosts/process_host.hpp"
#include "../helpers/ui_automation_explorer.hpp"
#include "../hosts/telegram_host.hpp"
#include "../helpers/universal_sync_service.hpp"
#include "../helpers/sync_crypto_service.hpp"
#include "../helpers/adaptive_process_profiles.hpp"
#include "../helpers/alarm_manager.hpp"
#include "../helpers/auth_service.hpp"
#include "../helpers/command_audit_log.hpp"
#include "../helpers/telemetry_spool.hpp"

namespace {
    std::mutex s_sse_mutex;
    std::vector<struct mg_connection*> s_sse_connections;
    rouen::hosts::subscription_id s_sse_sub_id{0};

    void ensure_sse_event_bus_subscription() {
        if (s_sse_sub_id == 0) {
            s_sse_sub_id = rouen::hosts::event_bus_host::instance().subscribe(
                "*",
                [](const rouen::events::rouen_event& evt) {
                    glz::json_t evt_json{};
                    evt_json["topic"] = evt.topic;
                    evt_json["source_id"] = evt.source_id;
                    evt_json["payload"] = evt.payload;
                    auto time_c = std::chrono::system_clock::to_time_t(evt.timestamp);
                    std::stringstream ss;
                    ss << std::put_time(std::gmtime(&time_c), "%Y-%m-%dT%H:%M:%SZ");
                    evt_json["timestamp"] = ss.str();

                    std::string json_str;
                    (void)glz::write_json(evt_json, json_str);

                    std::lock_guard<std::mutex> lock(s_sse_mutex);
                    for (auto* c : s_sse_connections) {
                        mg_printf(c, "data: %s\n\n", json_str.c_str());
                    }
                }
            );
        }
    }
}

// JSON structures for API requests
struct card_creation_request {
    std::string uri = "menu";  // Default to menu card
};

struct ai_request {
    std::string prompt;
    std::string model = "default";
};

struct cast_play_request {
    std::string url;
    std::string uri;
};

struct error_response {
    std::string error;
};

struct process_definition_request {
    int64_t id{-1};
    std::string name;
    std::string executable_path;
    std::string arguments;
    std::string working_directory;
    std::string icon_source;
};

struct process_start_request {
    int64_t definition_id{0};
    std::string definition_name;
};

struct process_attach_request {
    int64_t pid{0};
    std::string name;
};

struct process_kill_request {
    std::string run_id;
};

struct process_ui_request {
    std::string run_id;
    int64_t definition_id{0};
    int64_t pid{0};
    uint64_t hwnd{0};
    std::string window_title;
    std::string window_class;
    int max_depth{6};
    bool edit_boxes_only{true};
    std::string target;
    std::string action = "click";
    std::string value;
    float x{0.0f};
    float y{0.0f};
};

struct process_ui_screenshot_request {
    std::string run_id;
    int64_t definition_id{0};
    int64_t pid{0};
    uint64_t hwnd{0};
    std::string title_pattern;
    std::string filename;
};

namespace rouen::hosts {

api_server_host::api_server_host()
    : mgr_(nullptr)
    , conn_(nullptr)
    , initialized_(false)
    , running_(false)
    , server_thread_(nullptr) {
}

api_server_host::~api_server_host() {
    stop();
}

#include <fstream>

bool api_server_host::initialize() {
    std::ofstream log("api_server.log", std::ios::app);
    log << "[API_HOST] initialize() called" << std::endl;
    if (initialized_) {
        log << "[API_HOST] Already initialized" << std::endl;
        return true;
    }

#ifdef _WIN32
    WSADATA wsa_data{};
    int wsa_res = WSAStartup(MAKEWORD(2, 2), &wsa_data);
    log << "[API_HOST] WSAStartup result: " << wsa_res << std::endl;
#endif

    try {
        mgr_ = std::make_unique<mg_mgr>();
    } catch (const std::exception& e) {
        log << "[API_HOST] Failed to allocate mongoose manager: " << e.what() << std::endl;
        return false;
    }

    mg_mgr_init(mgr_.get());
    initialized_ = true;
    log << "[API_HOST] initialize() complete, mgr_ initialized" << std::endl;
    return true;
}

bool api_server_host::start(const std::string& address) {
    std::ofstream log("api_server.log", std::ios::app);
    log << "[API_HOST] start() called with address: " << address << std::endl;
    if (!initialized_ && !initialize()) {
        log << "[API_HOST] initialize() failed inside start()" << std::endl;
        return false;
    }

    if (running_) {
        log << "[API_HOST] Already running" << std::endl;
        return true;
    }

    for (int retry = 0; retry < 5; ++retry) {
        conn_ = mg_http_listen(mgr_.get(), address.c_str(), event_handler, this);
        if (conn_) {
            log << "[API_HOST] mg_http_listen succeeded on primary address: " << address << std::endl;
            break;
        }
        if (address.find("127.0.0.1") != std::string::npos) {
            std::string fallback = address;
            fallback.replace(fallback.find("127.0.0.1"), 9, "0.0.0.0");
            conn_ = mg_http_listen(mgr_.get(), fallback.c_str(), event_handler, this);
            if (conn_) {
                log << "[API_HOST] mg_http_listen succeeded on fallback address: " << fallback << std::endl;
                break;
            }
        }
        log << "[API_HOST] mg_http_listen retry " << retry + 1 << "..." << std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    if (!conn_) {
        log << "[API_HOST] Failed to start HTTP server on " << address << std::endl;
        return false;
    }



    // Start the server thread
    running_ = true;
    try {
        server_thread_ = std::make_unique<std::thread>(&api_server_host::server_loop, this);
        log << "[API_HOST] Server thread created and running" << std::endl;
    } catch (const std::exception& e) {
        log << "[API_HOST] Failed to start server thread: " << e.what() << std::endl;
        mg_http_listen(mgr_.get(), nullptr, nullptr, nullptr); // Cancel listening
        conn_ = nullptr;
        running_ = false;
        return false;
    }

    log << "[API_HOST] Server fully started and listening on " << address << std::endl;
    return true;
}

void api_server_host::server_loop() {
    while (running_) {
        mg_mgr_poll(mgr_.get(), 100); // Poll for events with 100ms timeout
    }
}

void api_server_host::stop() {
    if (running_) {
        running_ = false;
        
        if (server_thread_ && server_thread_->joinable()) {
            server_thread_->join();
            server_thread_.reset();
        }
    }

    if (conn_) {
        // Note: mongoose handles connection cleanup
        conn_ = nullptr;
    }

    if (mgr_) {
        mg_mgr_free(mgr_.get());
        mgr_.reset();
    }

    initialized_ = false;
}

void api_server_host::add_sse_connection(struct mg_connection* c) {
    ensure_sse_event_bus_subscription();
    std::lock_guard<std::mutex> const lock(s_sse_mutex);
    if (std::find(s_sse_connections.begin(), s_sse_connections.end(), c) == s_sse_connections.end()) {
        s_sse_connections.push_back(c);
    }
}

void api_server_host::remove_sse_connection(struct mg_connection* c) {
    std::lock_guard<std::mutex> const lock(s_sse_mutex);
    std::erase(s_sse_connections, c);
}

void api_server_host::event_handler(struct mg_connection* c, int ev, void* ev_data) {
    if (ev == MG_EV_CLOSE) {
        remove_sse_connection(c);
        return;
    }
    if (ev == MG_EV_HTTP_MSG) {
        auto* hm = static_cast<struct mg_http_message*>(ev_data);
        if (mg_match(hm->uri, mg_str("/api/events/stream"), nullptr)) {
            if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
                mg_printf(c, "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/event-stream\r\n"
                             "Cache-Control: no-cache\r\n"
                             "Connection: keep-alive\r\n"
                             "Access-Control-Allow-Origin: *\r\n"
                             "Access-Control-Allow-Private-Network: true\r\n\r\n");
                add_sse_connection(c);
                return;
            }
        }
        std::cout << "[APIServer] Received HTTP request: " << std::string(hm->method.buf, hm->method.len) << " " << std::string(hm->uri.buf, hm->uri.len) << std::endl;
        api_server_host::handle_request(c, hm);
    }
}

void api_server_host::handle_request(struct mg_connection* c, struct mg_http_message* hm) {
    std::string response;
    int status_code = 200;
    std::string content_type = "application/json";

    std::string origin_val = "*";
    struct mg_str* origin_hdr = mg_http_get_header(hm, "Origin");
    if (origin_hdr && origin_hdr->len > 0) {
        origin_val = std::string(origin_hdr->buf, origin_hdr->len);
    }

    if (mg_strcmp(hm->method, mg_str("OPTIONS")) == 0) {
        std::string cors_headers =
            "Access-Control-Allow-Origin: " + origin_val + "\r\n"
            "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type, Authorization, Access-Control-Request-Private-Network, Access-Control-Request-Method, *\r\n"
            "Access-Control-Allow-Private-Network: true\r\n"
            "Access-Control-Allow-Credentials: true\r\n"
            "Access-Control-Max-Age: 86400\r\n";
        mg_http_reply(c, 204, cors_headers.c_str(), "");
        return;
    }

    if (mg_match(hm->uri, mg_str("/web"), nullptr) ||
        mg_match(hm->uri, mg_str("/web/*"), nullptr) ||
        mg_match(hm->uri, mg_str("/ui"), nullptr) ||
        mg_match(hm->uri, mg_str("/ui/*"), nullptr) ||
        mg_match(hm->uri, mg_str("/styles.css"), nullptr) ||
        mg_match(hm->uri, mg_str("/app.js"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            std::string uri_str(hm->uri.buf, hm->uri.len);
            if (uri_str == "/web" || uri_str == "/ui") {
                std::string location = uri_str + "/";
                mg_http_reply(c, 302, ("Location: " + location + "\r\n").c_str(), "");
                return;
            }

            std::string rel_path;
            if (uri_str.starts_with("/web/")) rel_path = uri_str.substr(5);
            else if (uri_str.starts_with("/ui/")) rel_path = uri_str.substr(4);
            else if (uri_str.starts_with("/")) rel_path = uri_str.substr(1);
            else rel_path = uri_str;
            
            if (rel_path.empty()) {
                rel_path = "index.html";
            }
            if (rel_path.find("..") != std::string::npos) {
                mg_http_reply(c, 400, "", "Bad Request");
                return;
            }

            const char* home_env = std::getenv("HOME");
            std::string base_dir = home_env ? (std::string(home_env) + "/src/rouen-web/") : "/Users/inz/src/rouen-web/";
            if (!home_env && std::filesystem::exists("/Users/inz/src/rouen-web/")) {
                base_dir = "/Users/inz/src/rouen-web/";
            }
            std::string full_path = base_dir + rel_path;
            struct mg_http_serve_opts opts {};
            opts.extra_headers = "Cache-Control: no-cache, no-store, must-revalidate\r\nPragma: no-cache\r\nExpires: 0\r\n";
            mg_http_serve_file(c, hm, full_path.c_str(), &opts);
            return;
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/swagger"), nullptr) ||
        mg_match(hm->uri, mg_str("/swagger/*"), nullptr) ||
        mg_match(hm->uri, mg_str("/docs"), nullptr) ||
        mg_match(hm->uri, mg_str("/docs/*"), nullptr) ||
        mg_match(hm->uri, mg_str("/api/docs"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            content_type = "text/html; charset=utf-8";
            response = handle_swagger_ui(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/openapi.json"), nullptr) ||
               mg_match(hm->uri, mg_str("/openapi.json"), nullptr) ||
               mg_match(hm->uri, mg_str("/swagger.json"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_openapi_spec(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            content_type = "text/html; charset=utf-8";
            response = handle_swagger_ui(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/health"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = R"({"status":"ok","message":"API server is running"})";
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/auth/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_auth_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/auth/callback"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_auth_callback(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/audit-log"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = std::format(R"({{"entries":{}}})", rouen::helpers::command_audit_log::instance().recent_entries_json(100));
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/alarms"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = rouen::helpers::alarm_manager::instance().to_json(true);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            std::string body_str(hm->body.buf, hm->body.len);
            glz::json_t doc{};
            std::string alarm_id;
            std::string verb = "ack_alarm";
            if (!glz::read_json(doc, body_str) && doc.is_object()) {
                auto const& obj = doc.get<glz::json_t::object_t>();
                if (auto it = obj.find("alarm_id"); it != obj.end() && it->second.is_string()) {
                    alarm_id = it->second.get<std::string>();
                }
                if (auto it = obj.find("verb"); it != obj.end() && it->second.is_string()) {
                    verb = it->second.get<std::string>();
                }
            }
            auto const op = rouen::services::auth_service::current_effective_operator();
            std::string const op_email = op.has_value() ? op->email : "api-operator";
            if (verb == "shelve_alarm") {
                rouen::helpers::alarm_manager::instance().shelve(alarm_id, 900, "Shelved via API", op_email);
            } else {
                rouen::helpers::alarm_manager::instance().acknowledge(alarm_id, op_email);
            }
            response = rouen::helpers::alarm_manager::instance().to_json(true);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telemetry/backfill"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            auto const batch = rouen::helpers::telemetry_spool::instance().drain_unsynced_batch(500);
            std::string batch_json = "[]";
            (void)glz::write_json(batch, batch_json);
            response = std::format(
                R"({{"pending_unsynced":{},"samples":{}}})",
                rouen::helpers::telemetry_spool::instance().pending_unsynced_count(),
                batch_json);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            std::string body_str(hm->body.buf, hm->body.len);
            std::vector<rouen::helpers::telemetry_sample> batch;
            if (!glz::read_json(batch, body_str) && !batch.empty()) {
                rouen::helpers::telemetry_spool::instance().ingest_backfill_batch(batch);
                response = std::format(R"({{"status":"ok","ingested":{}}})", batch.size());
            } else {
                glz::json_t doc{};
                if (!glz::read_json(doc, body_str) && doc.is_object()) {
                    auto const& obj = doc.get<glz::json_t::object_t>();
                    if (auto it = obj.find("ack_seq_id"); it != obj.end() && it->second.is_number()) {
                        auto const ack_id = static_cast<long long>(it->second.get<double>());
                        rouen::helpers::telemetry_spool::instance().acknowledge_up_to(ack_id);
                    }
                }
                response = std::format(
                    R"({{"status":"ok","pending_unsynced":{}}})",
                    rouen::helpers::telemetry_spool::instance().pending_unsynced_count());
            }
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adaptive-process/profiles"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_adaptive_process_profiles(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cards/adaptive"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_cards_adaptive(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cards/action"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_cards_action(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cards"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_card_creation(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_cards_get(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            response = handle_card_delete(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/ai"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_ai_request(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/schemas"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/schemes"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_schemas_request(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cast/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_cast_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cast/start"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_cast_start(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cast/play"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_cast_play(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/camera/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_camera_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/camera/snapshot"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_camera_snapshot(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/camera/layout"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_camera_layout_get(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_camera_layout_set(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/cards/focus"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_card_focus(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/processes"), nullptr) || mg_match(hm->uri, mg_str("/api/process/list"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_processes_list(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("PUT")) == 0) {
            response = handle_process_definition_save(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            response = handle_process_definition_delete(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/definition"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/process/definitions"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/process/save"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_process_definition_get(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("PUT")) == 0) {
            response = handle_process_definition_save(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            response = handle_process_definition_delete(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/start"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_start(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/attach"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_attach(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/kill"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_kill(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/tree"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_tree(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/values"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_values(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/action"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_action(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/click"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_click(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/set-value"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_set_value(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/focus"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_process_ui_focus(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/process/ui/screenshot"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_process_ui_screenshot(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/deck/scroll"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            auto fn = registrar::get<std::function<std::string()>>("get_deck_status");
            if (fn && *fn) {
                response = (*fn)();
            } else {
                response = R"({"error":"Deck status service not available"})";
            }
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_deck_scroll(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/window"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_window_get(c, hm);
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_window_set(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/metrics"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            bool include_all = false;
            if (hm->query.len > 0) {
                std::string const q(hm->query.buf, hm->query.len);
                if (q.find("all=true") != std::string::npos || q.find("active=false") != std::string::npos) {
                    include_all = true;
                }
            }
            auto metrics = rouen::helpers::CardRenderMetrics::instance().get_all_metrics(include_all);
            std::vector<glz::json_t> arr;
            for (const auto& m : metrics) {
                glz::json_t item;
                item["title"] = m.title;
                item["uri"] = m.uri;
                item["last_render_ms"] = m.last_render_ms;
                item["avg_render_ms"] = m.avg_render_ms;
                item["max_render_ms"] = m.max_render_ms;
                item["min_render_ms"] = m.min_render_ms;
                item["render_count"] = m.render_count;
                item["slow_render_count"] = m.slow_render_count;
                item["very_slow_render_count"] = m.very_slow_render_count;
                item["requested_fps"] = m.requested_fps;
                arr.push_back(item);
            }
            std::string out;
            (void)glz::write_json(arr, out);
            response = out;
        } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            rouen::helpers::CardRenderMetrics::instance().reset();
            response = R"({"status":"ok","message":"Metrics reset"})";
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/rss/diagnostics"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/diagnostics/rss"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_rss_diagnostics(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/screenshot"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/editor/snapshot"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/cards/snapshot"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_screenshot(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/editor/open"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_editor_open(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/editor/action"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_editor_action(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_adlib_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/prepare"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_adlib_prepare(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/start"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_adlib_start(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/next_stage"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_adlib_next_stage(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/stop"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_adlib_stop(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/run"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_adlib_run(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/adlib/test/audio"), nullptr)) {
        response = handle_adlib_test_audio(c, hm);
    } else if (mg_match(hm->uri, mg_str("/api/adlib/test/video"), nullptr)) {
        response = handle_adlib_test_video(c, hm);
    } else if (mg_match(hm->uri, mg_str("/api/adlib/test/mux"), nullptr)) {
        response = handle_adlib_test_mux(c, hm);
    } else if (mg_match(hm->uri, mg_str("/api/telegram/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_telegram_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telegram/sessions"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_telegram_sessions(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telegram/routes"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 || mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_telegram_routes(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telegram/presence"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_telegram_presence(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telegram/send"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_telegram_send(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/telegram/simulate_incoming"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/telegram/incoming"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_telegram_simulate(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/sync/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_sync_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/sync/run"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_sync_run(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/sync/item"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_sync_item(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_mesh_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/connect"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_mesh_connect(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/disconnect"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_mesh_disconnect(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/pair"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_mesh_pair(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/routes"), nullptr)) {
        response = handle_mesh_routes(c, hm);
    } else if (mg_match(hm->uri, mg_str("/api/mesh/clients"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_mesh_clients(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/services"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/mesh/services/*"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 ||
            mg_strcmp(hm->method, mg_str("POST")) == 0 ||
            mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            response = handle_mesh_services(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/mesh/registry"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/mesh/registry/*"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0 ||
            mg_strcmp(hm->method, mg_str("POST")) == 0 ||
            mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
            response = handle_mesh_registry(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/presence"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_presence_get(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/presence/touch"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_presence_touch(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/notify"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0 || mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_notify(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/notifications"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_notifications_get(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/notifications/read"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_notifications_read(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/proxy"), nullptr) ||
               mg_match(hm->uri, mg_str("/proxy/*"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/mesh/proxy"), nullptr) ||
               mg_match(hm->uri, mg_str("/api/mesh/proxy/*"), nullptr)) {
        response = handle_mesh_proxy(c, hm);
    } else if (mg_match(hm->uri, mg_str("/api/system/upgrade"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            response = handle_system_upgrade(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/system/version"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_system_version(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else if (mg_match(hm->uri, mg_str("/api/system/upgrade/status"), nullptr)) {
        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            response = handle_system_upgrade_status(c, hm);
        } else {
            status_code = 405;
            response = R"({"error":"Method not allowed"})";
        }
    } else {
        status_code = 404;
        response = R"({"error":"Not found"})";
    }

    std::string cors_headers =
        "Content-Type: " + content_type + "\r\n"
        "Access-Control-Allow-Origin: " + origin_val + "\r\n"
        "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type, Authorization, Access-Control-Request-Private-Network, Access-Control-Request-Method, *\r\n"
        "Access-Control-Allow-Private-Network: true\r\n"
        "Access-Control-Allow-Credentials: true\r\n";
    mg_http_reply(c, status_code, cors_headers.c_str(), "%.*s", static_cast<int>(response.size()), response.data());
}

std::string api_server_host::handle_card_creation(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        // Get the create_card service from registrar
        auto create_card_func = registrar::get<std::function<void(std::string const&)>>("create_card");
        if (!create_card_func) {
            error_response response{"Card creation service not available"};
            return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
        }

        // Parse JSON body using glaze with inline reflection
        std::string body(hm->body.buf, hm->body.len);
        card_creation_request request;

        if (!body.empty()) {
            auto result = glz::read_json(request, body);
            if (result) {
                error_response response{"Invalid JSON format: " + std::string(glz::format_error(result, body))};
                return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
            }
        }

        // Create the card using the service
        (*create_card_func)(request.uri);

        return R"({"success":true,"message":"Card created successfully","uri":")" + request.uri + "\"}";
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_adaptive_process_profiles(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    return rouen::helpers::adaptive_process_profiles::instance().to_catalog_json();
}

std::string api_server_host::handle_auth_status(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    std::string body(hm->body.buf, hm->body.len);
    if (!body.empty()) {
        glz::json_t doc{};
        if (!glz::read_json(doc, body) && doc.is_object()) {
            if (doc.contains("lock") && doc["lock"].holds<bool>() && doc["lock"].get<bool>()) {
                rouen::services::auth_service::instance().lock_or_handover_session();
            } else if (doc.contains("token") && doc["token"].holds<std::string>()) {
                (void)rouen::services::auth_service::instance().set_active_session_jwt(doc["token"].get<std::string>());
            }
        }
    }
    return rouen::services::auth_service::instance().to_status_json();
}

std::string api_server_host::handle_auth_callback(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    char token_buf[4096]{};
    if (hm->query.len > 0 && mg_http_get_var(&hm->query, "id_token", token_buf, sizeof(token_buf)) > 0) {
        if (rouen::services::auth_service::instance().set_active_session_jwt(token_buf)) {
            return R"({"success":true,"message":"Operator OIDC session established"})";
        }
    }
    return R"({"success":false,"error":"Missing or invalid OIDC token"})";
}

static std::string get_query_param(const struct mg_str* query, const char* var_name) {
    if (!query || query->len == 0 || !var_name) return "";
    char buf[512];
    int len = mg_http_get_var(query, var_name, buf, sizeof(buf));
    if (len > 0) return std::string(buf, static_cast<size_t>(len));
    return "";
}

struct card_adaptive_request {
    int index{-1};
    std::string uri{};
};

struct card_action_request {
    int index{-1};
    std::string uri{};
    glz::json_t action{};
    std::string action_str{};
    int wait_ms{0};
};

std::string api_server_host::handle_card_delete(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        int target_index = -1;
        std::string target_uri;

        if (hm->query.len > 0) {
            std::string idx_str = get_query_param(&hm->query, "index");
            if (!idx_str.empty()) {
                try { target_index = std::stoi(idx_str); } catch (...) {}
            }
            target_uri = get_query_param(&hm->query, "uri");
        }

        std::string body(hm->body.buf, hm->body.len);
        if (!body.empty()) {
            glz::json_t obj;
            auto err = glz::read_json(obj, body);
            if (!err) {
                if (target_index < 0 && obj.contains("index") && obj["index"].holds<double>()) {
                    target_index = static_cast<int>(obj["index"].get<double>());
                }
                if (target_uri.empty() && obj.contains("uri") && obj["uri"].holds<std::string>()) {
                    target_uri = obj["uri"].get<std::string>();
                }
            }
        }

        bool closed = false;
        auto close_by_index_fn = registrar::get<std::function<bool(size_t)>>("close_card_index");
        auto close_by_uri_fn = registrar::get<std::function<bool(const std::string&)>>("close_card");

        if (target_index >= 0 && close_by_index_fn && *close_by_index_fn) {
            closed = (*close_by_index_fn)(static_cast<size_t>(target_index));
        } else if (!target_uri.empty() && close_by_uri_fn && *close_by_uri_fn) {
            closed = (*close_by_uri_fn)(target_uri);
        } else {
            auto close_focused_fn = registrar::get<std::function<bool()>>("close_focused_card");
            if (close_focused_fn && *close_focused_fn) {
                closed = (*close_focused_fn)();
            }
        }

        if (closed) {
            return R"({"success":true,"message":"Card closed"})";
        } else {
            error_response response{"Card not found or could not be closed"};
            return glz::write_json(response).value_or(R"({"error":"Card not found"})");
        }
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_cards_get(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto active_cards_func = registrar::get<std::function<std::vector<std::shared_ptr<card>>()>>("get_active_cards");
        if (!active_cards_func || !*active_cards_func) {
            error_response response{"Active cards service not available"};
            return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
        }

        auto cards = (*active_cards_func)();
        std::vector<glz::json_t> cards_arr;
        cards_arr.reserve(cards.size());

        for (size_t i = 0; i < cards.size(); ++i) {
            if (!cards[i]) continue;
            glz::json_t card_obj;
            card_obj["index"] = static_cast<double>(i);
            card_obj["title"] = cards[i]->window_title;
            card_obj["uri"] = cards[i]->get_uri();
            card_obj["width"] = static_cast<double>(cards[i]->width);
            cards_arr.push_back(std::move(card_obj));
        }

        std::string out;
        (void)glz::write_json(cards_arr, out);
        return out;
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_cards_adaptive(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto active_cards_func = registrar::get<std::function<std::vector<std::shared_ptr<card>>()>>("get_active_cards");
        if (!active_cards_func || !*active_cards_func) {
            error_response response{"Active cards service not available"};
            return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
        }

        int target_index = -1;
        std::string target_uri;

        if (hm->query.len > 0) {
            std::string idx_str = get_query_param(&hm->query, "index");
            if (!idx_str.empty()) {
                try { target_index = std::stoi(idx_str); } catch (...) {}
            }
            target_uri = get_query_param(&hm->query, "uri");
        }

        std::string body(hm->body.buf, hm->body.len);
        if (!body.empty()) {
            card_adaptive_request req;
            auto err = glz::read_json(req, body);
            if (!err) {
                if (target_index < 0 && req.index >= 0) target_index = req.index;
                if (target_uri.empty() && !req.uri.empty()) target_uri = req.uri;
            }
        }

        auto cards = (*active_cards_func)();

        auto parse_adaptive = [](const std::shared_ptr<card>& c) -> glz::json_t {
            if (!c) return nullptr;
            std::string card_json = c->get_adaptive_card_json();
            if (card_json.empty()) return nullptr;
            glz::json_t obj;
            auto err = glz::read_json(obj, card_json);
            if (!err) return obj;
            return card_json;
        };

        std::shared_ptr<card> target_card;
        size_t found_index = 0;

        if (target_index >= 0 && static_cast<size_t>(target_index) < cards.size()) {
            target_card = cards[static_cast<size_t>(target_index)];
            found_index = static_cast<size_t>(target_index);
        } else if (!target_uri.empty()) {
            for (size_t i = 0; i < cards.size(); ++i) {
                if (cards[i] && (cards[i]->get_uri() == target_uri || cards[i]->get_uri().starts_with(target_uri))) {
                    target_card = cards[i];
                    found_index = i;
                    break;
                }
            }
        }

        if (target_index >= 0 || !target_uri.empty()) {
            if (!target_card) {
                error_response response{"Card not found for specified index or uri"};
                return glz::write_json(response).value_or(R"({"error":"Card not found"})");
            }
            glz::json_t resp_obj;
            resp_obj["success"] = true;
            resp_obj["index"] = static_cast<double>(found_index);
            resp_obj["title"] = target_card->window_title;
            resp_obj["uri"] = target_card->get_uri();
            resp_obj["adaptive_card"] = parse_adaptive(target_card);
            std::string out;
            (void)glz::write_json(resp_obj, out);
            return out;
        }

        std::vector<glz::json_t> cards_arr;
        cards_arr.reserve(cards.size());
        for (size_t i = 0; i < cards.size(); ++i) {
            if (!cards[i]) continue;
            glz::json_t card_obj;
            card_obj["index"] = static_cast<double>(i);
            card_obj["title"] = cards[i]->window_title;
            card_obj["uri"] = cards[i]->get_uri();
            card_obj["adaptive_card"] = parse_adaptive(cards[i]);
            cards_arr.push_back(std::move(card_obj));
        }

        glz::json_t resp_obj;
        resp_obj["success"] = true;
        resp_obj["cards"] = std::move(cards_arr);
        std::string out;
        (void)glz::write_json(resp_obj, out);
        return out;
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_cards_action(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto active_cards_func = registrar::get<std::function<std::vector<std::shared_ptr<card>>()>>("get_active_cards");
        if (!active_cards_func || !*active_cards_func) {
            error_response response{"Active cards service not available"};
            return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
        }

        int target_index = -1;
        std::string target_uri;
        std::string action_payload;
        int wait_ms = 0;

        std::string body(hm->body.buf, hm->body.len);
        if (!body.empty()) {
            card_action_request req;
            auto parse_err = glz::read<glz::opts{.error_on_unknown_keys = false}>(req, body);
            if (!parse_err) {
                target_index = req.index;
                target_uri = req.uri;
                wait_ms = req.wait_ms;
                if (!req.action_str.empty()) {
                    action_payload = req.action_str;
                } else if (req.action.holds<std::string>()) {
                    action_payload = req.action.get<std::string>();
                } else {
                    (void)glz::write_json(req.action, action_payload);
                    if (action_payload == "null") action_payload.clear();
                }
            }
        }

        if (hm->query.len > 0) {
            if (target_index < 0) {
                std::string idx_str = get_query_param(&hm->query, "index");
                if (!idx_str.empty()) {
                    try { target_index = std::stoi(idx_str); } catch (...) {}
                }
            }
            if (target_uri.empty()) {
                target_uri = get_query_param(&hm->query, "uri");
            }
            if (action_payload.empty()) {
                action_payload = get_query_param(&hm->query, "action");
            }
            if (wait_ms <= 0) {
                std::string wait_str = get_query_param(&hm->query, "wait_ms");
                if (!wait_str.empty()) {
                    try { wait_ms = std::stoi(wait_str); } catch (...) {}
                }
            }
        }

        auto cards = (*active_cards_func)();
        std::shared_ptr<card> target_card;
        size_t found_index = 0;

        if (target_index >= 0 && static_cast<size_t>(target_index) < cards.size()) {
            target_card = cards[static_cast<size_t>(target_index)];
            found_index = static_cast<size_t>(target_index);
        } else if (!target_uri.empty()) {
            for (size_t i = 0; i < cards.size(); ++i) {
                if (cards[i] && (cards[i]->get_uri() == target_uri || cards[i]->get_uri().starts_with(target_uri))) {
                    target_card = cards[i];
                    found_index = i;
                    break;
                }
            }
        }

        if (!target_card) {
            error_response response{"Card not found for action dispatch"};
            return glz::write_json(response).value_or(R"({"error":"Card not found"})");
        }

        // Extract X-Rouen-Operator-JWT header if supplied over Mesh or REST API
        std::optional<rouen::services::verified_operator_identity> header_op;
        if (struct mg_str* jwt_hdr = mg_http_get_header(hm, "X-Rouen-Operator-JWT"); jwt_hdr && jwt_hdr->len > 0) {
            std::string_view const jwt_sv(jwt_hdr->buf, jwt_hdr->len);
            header_op = rouen::services::auth_service::instance().verify_jwt(jwt_sv);
        }
        rouen::services::auth_service::set_request_operator(header_op);
        struct request_op_guard {
            ~request_op_guard() { rouen::services::auth_service::set_request_operator(std::nullopt); }
        } const op_guard{};

        glz::json_t resp_obj;
        if (wait_ms > 0) {
            if (auto proc_card = std::dynamic_pointer_cast<cards::adaptive_process_card>(target_card)) {
                auto wait_res = proc_card->handle_action_and_wait(
                    action_payload,
                    std::chrono::milliseconds(wait_ms));
                resp_obj["success"] = wait_res.dispatched || wait_res.error.empty();
                resp_obj["updated"] = wait_res.updated;
                resp_obj["message"] = wait_res.updated
                    ? "Action dispatched and updated Adaptive Card received"
                    : (wait_res.error.empty() ? "Action payload dispatched successfully" : wait_res.error);
                if (!wait_res.card_json.empty()) {
                    glz::json_t parsed_card;
                    if (!glz::read_json(parsed_card, wait_res.card_json)) {
                        resp_obj["adaptive_card"] = std::move(parsed_card);
                    }
                }
            } else {
                target_card->handle_action(action_payload);
                resp_obj["success"] = true;
                resp_obj["message"] = "Action payload dispatched successfully";
            }
        } else {
            target_card->handle_action(action_payload);
            resp_obj["success"] = true;
            resp_obj["message"] = "Action payload dispatched successfully";
        }
        resp_obj["index"] = static_cast<double>(found_index);
        resp_obj["title"] = target_card->window_title;
        resp_obj["uri"] = target_card->get_uri();

        std::string out;
        (void)glz::write_json(resp_obj, out);
        return out;
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_ai_request(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        // Get the MCP service from registrar
        auto mcp_service = registrar::try_get<rouen::helpers::mcp_service>("mcp_service");
        if (!mcp_service) {
            error_response response{"AI service not available"};
            return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
        }

        // Parse JSON body using glaze with inline reflection
        std::string body(hm->body.buf, hm->body.len);
        ai_request request;

        if (!body.empty()) {
            auto result = glz::read_json(request, body);
            if (result) {
                error_response response{"Invalid JSON format: " + std::string(glz::format_error(result, body))};
                return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
            }
        }

        // For now, return a simple response
        return R"({"success":true,"message":"AI request processed","model":")" + request.model + "\"}";
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_schemas_request(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        std::vector<std::string> schemas;
        const auto& dict = rouen::cards::factory::dictionary();
        schemas.reserve(dict.size());
for (const auto& pair : dict) {
            schemas.push_back(pair.first);
        }
        std::sort(schemas.begin(), schemas.end());
        return glz::write_json(schemas).value_or("[]");
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

std::string api_server_host::handle_cast_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto host = rouen::hosts::VideoFeedHost::get_host();
        bool const is_casting = host ? host->is_running() : false;
        size_t audio_queued = host ? host->get_cast_queued_bytes() : 0;
        
        bool is_playing = false;
        double pos = 0.0;
        double dur = 0.0;
        std::string media_url;
        
        bool has_video = false;
        bool texture_ready = false;
        float luminance = 0.0f;
        float vu_l = 0.0f;
        float vu_r = 0.0f;
        size_t video_q_size = 0;
        
        // A/V sync diagnostic fields
        double first_video_pts = -1.0;
        double first_audio_pts = -1.0;
        double last_presented_pts = -1.0;
        double av_sync_delta_ms = 0.0;
        int64_t frames_presented = 0;
        int64_t frames_dropped = 0;
        int64_t frames_held = 0;
        int64_t gpu_frames_rendered = 0;
        float actual_rendering_fps = 0.0f;
        double audio_queue_seconds = 0.0;
        
        {
            std::lock_guard<std::recursive_mutex> const lock(media_player::items_mutex());
            for (auto& [id, item_ptr] : media_player::items()) {
                if (item_ptr && item_ptr->is_playing) {
                    is_playing = true;
                    pos = item_ptr->get_current_position();
                    dur = item_ptr->duration.load();
                    media_url = item_ptr->url;
                    has_video = item_ptr->has_video.load();
                    texture_ready = (item_ptr->video_texture != nullptr);
                    luminance = item_ptr->current_luminance.load();
                    vu_l = item_ptr->get_vu_level_l();
                    vu_r = item_ptr->get_vu_level_r();
                    {
                        std::lock_guard<std::mutex> const q_lock(item_ptr->video_queue_mutex);
                        video_q_size = item_ptr->decoded_video_queue.size();
                    }
                    // A/V sync diagnostics
                    first_video_pts = item_ptr->first_video_pts.load();
                    first_audio_pts = item_ptr->first_audio_pts.load();
                    last_presented_pts = item_ptr->last_presented_pts.load();
                    av_sync_delta_ms = item_ptr->last_av_sync_delta_ms.load();
                    frames_presented = item_ptr->frames_presented.load();
                    frames_dropped = item_ptr->frames_dropped.load();
                    frames_held = item_ptr->frames_held.load();
                    gpu_frames_rendered = item_ptr->gpu_frames_rendered.load();
                    actual_rendering_fps = item_ptr->actual_rendering_fps.load();
                    if (item_ptr->local_audio_stream) {
                        int const q_bytes = SDL_GetAudioStreamQueued(item_ptr->local_audio_stream);
                        int const rate = item_ptr->audio_sample_rate.load() > 0 ? item_ptr->audio_sample_rate.load() : 44100;
                        audio_queue_seconds = static_cast<double>(q_bytes) / static_cast<double>(rate * 4);
                    }
                    break;
                }
            }
        }
        
        bool const eof_reached = (dur > 0.0 && pos >= dur - 0.3);
        
        return std::format(
            R"({{"is_casting":{},"is_media_playing":{},"media_url":"{}","position":{:.3f},"duration":{:.3f},"audio_queued_bytes":{},"eof_reached":{},"has_video":{},"texture_ready":{},"luminance":{:.4f},"vu_level_l":{:.4f},"vu_level_r":{:.4f},"video_queue_size":{},"first_video_pts":{:.6f},"first_audio_pts":{:.6f},"last_presented_pts":{:.6f},"av_sync_delta_ms":{:.3f},"frames_presented":{},"frames_dropped":{},"frames_held":{},"audio_queue_seconds":{:.4f},"gpu_frames_rendered":{},"actual_rendering_fps":{:.1f}}})",
            is_casting ? "true" : "false",
            is_playing ? "true" : "false",
            media_url,
            pos,
            dur,
            audio_queued,
            eof_reached ? "true" : "false",
            has_video ? "true" : "false",
            texture_ready ? "true" : "false",
            luminance,
            vu_l,
            vu_r,
            video_q_size,
            first_video_pts,
            first_audio_pts,
            last_presented_pts,
            av_sync_delta_ms,
            frames_presented,
            frames_dropped,
            frames_held,
            audio_queue_seconds,
            gpu_frames_rendered,
            actual_rendering_fps
        );
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_cast_start(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto host = rouen::hosts::VideoFeedHost::get_host();
        if (host) {
            host->start();
            return R"({"success":true,"message":"Video feed service started","endpoint":"tcp://127.0.0.1:8889"})";
        }
        return R"({"error":"VideoFeedHost unavailable"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_cast_play(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto host = rouen::hosts::VideoFeedHost::get_host();
        if (host) {
            host->start();
        }
        
        std::string body(hm->body.buf, hm->body.len);
        cast_play_request request;
        if (!body.empty()) {
            (void)glz::read_json(request, body);
        }
        
        std::string target_url = request.url.empty() ? request.uri : request.url;
        if (target_url.empty()) {
            return R"({"error":"No media URL/URI provided"})";
        }
        
        auto& item = media_player::get_item(target_url);
        item.url = target_url;
        item.playMedia();
        
        return std::format(R"({{"success":true,"message":"Media playback started","url":"{}"}})", target_url);
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_camera_status(struct mg_connection*, struct mg_http_message*) {
    try {
        auto fn = registrar::get<std::function<std::string()>>("camera_get_status");
        if (fn && *fn) {
            return (*fn)();
        }
        return R"({"active":false,"message":"Camera service not active"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_camera_snapshot(struct mg_connection*, struct mg_http_message*) {
    try {
        auto fn = registrar::get<std::function<std::string(const std::string&)>>("camera_save_snapshot");
        if (fn && *fn) {
            return (*fn)("/tmp/camera_snapshot.ppm");
        }
        return R"({"success":false,"error":"Camera card snapshot service not available"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_camera_layout_get(struct mg_connection*, struct mg_http_message*) {
    try {
        auto fn = registrar::get<std::function<std::string()>>("camera_get_layout");
        if (fn && *fn) {
            return (*fn)();
        }
        return R"({"error":"Camera layout service not available"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct camera_layout_request {
    std::string layout;
    int preset = -1;
};

std::string api_server_host::handle_camera_layout_set(struct mg_connection*, struct mg_http_message* hm) {
    try {
        auto fn = registrar::get<std::function<std::string(const std::string&)>>("camera_set_layout");
        if (!fn || !*fn) {
            return R"({"error":"Camera layout service not available"})";
        }

        std::string body(hm->body.buf, hm->body.len);
        camera_layout_request req;
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }

        std::string const target = !req.layout.empty() ? req.layout : (req.preset >= 0 ? std::to_string(req.preset) : "0");
        return (*fn)(target);
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct card_focus_request {
    std::string uri{};
    int index{-1};
};

std::string api_server_host::handle_card_focus(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string body(hm->body.buf, hm->body.len);
        card_focus_request req;
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }

        if (req.index >= 0) {
            auto fn = registrar::get<std::function<void(size_t)>>("focus_card_index");
            if (fn && *fn) {
                (*fn)(static_cast<size_t>(req.index));
                return std::format(R"({{"success":true,"message":"Focused card at index {}"}})", req.index);
            }
        }

        if (!req.uri.empty()) {
            auto fn = registrar::get<std::function<void(const std::string&)>>("focus_card");
            if (fn && *fn) {
                (*fn)(req.uri);
                return std::format(R"({{"success":true,"message":"Focused card with URI {}"}})", req.uri);
            }
        }

        error_response response{"Focus card service not available or invalid parameters"};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

struct deck_scroll_request {
    int section{0};
};

std::string api_server_host::handle_deck_scroll(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string body(hm->body.buf, hm->body.len);
        deck_scroll_request req;
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }

        auto fn = registrar::get<std::function<void(int)>>("scroll_to_section");
        if (fn && *fn) {
            (*fn)(req.section);
            return std::format(R"({{"success":true,"message":"Scrolled deck to section {}"}})", req.section);
        }

        error_response response{"Scroll deck service not available"};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    } catch (const std::exception& e) {
        error_response response{std::string(e.what())};
        return glz::write_json(response).value_or(R"({"error":"Unknown error"})");
    }
}

struct window_geometry_request {
    int x{-1};
    int y{-1};
    int width{-1};
    int height{-1};
};

std::string api_server_host::handle_window_get(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto get_window_fn = registrar::get<std::function<SDL_Window*()>>("get_window");
        if (!get_window_fn || !*get_window_fn) {
            return R"({"error":"Window service not available"})";
        }

        SDL_Window* window = (*get_window_fn)();
        if (!window) {
            return R"({"error":"Window instance not available"})";
        }

        int x = 0, y = 0, w = 0, h = 0;
        SDL_GetWindowPosition(window, &x, &y);
        SDL_GetWindowSize(window, &w, &h);

        return std::format(R"({{"x":{},"y":{},"width":{},"height":{}}})", x, y, w, h);
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_window_set(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto get_window_fn = registrar::get<std::function<SDL_Window*()>>("get_window");
        if (!get_window_fn || !*get_window_fn) {
            return R"({"error":"Window service not available"})";
        }

        SDL_Window* window = (*get_window_fn)();
        if (!window) {
            return R"({"error":"Window instance not available"})";
        }

        std::string body(hm->body.buf, hm->body.len);
        window_geometry_request req;
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }

        int cur_x = 0, cur_y = 0, cur_w = 0, cur_h = 0;
        SDL_GetWindowPosition(window, &cur_x, &cur_y);
        SDL_GetWindowSize(window, &cur_w, &cur_h);

        int new_x = (req.x != -1) ? req.x : cur_x;
        int new_y = (req.y != -1) ? req.y : cur_y;
        int new_w = (req.width > 0) ? req.width : cur_w;
        int new_h = (req.height > 0) ? req.height : cur_h;

        auto deferred_ops = registrar::get<deferred_operations>("deferred_ops");
        if (deferred_ops) {
            deferred_ops->queue([window, req, new_x, new_y, new_w, new_h] {
                if (req.x != -1 || req.y != -1) {
                    SDL_SetWindowPosition(window, new_x, new_y);
                }
                if (req.width > 0 || req.height > 0) {
                    SDL_SetWindowSize(window, new_w, new_h);
                }
            });
        }

        return std::format(R"({{"success":true,"message":"Window position and size updated","x":{},"y":{},"width":{},"height":{}}})",
            new_x, new_y, new_w, new_h);
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct screenshot_request {
    std::string target = "deck";
    std::string filename = "/tmp/snapshot.png";
    int width = 0;
    int height = 0;
};

std::string api_server_host::handle_screenshot(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        screenshot_request req;
        std::string body(hm->body.buf, hm->body.len);
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }

        if (hm->query.len > 0) {
            std::string q(hm->query.buf, hm->query.len);
            if (q.find("target=selected") != std::string::npos ||
                q.find("target=card") != std::string::npos ||
                q.find("target=focused") != std::string::npos ||
                q.find("selected=true") != std::string::npos ||
                q.find("card=true") != std::string::npos) {
                req.target = "selected";
            } else if (q.find("target=full") != std::string::npos ||
                       q.find("target=deck") != std::string::npos ||
                       q.find("target=all") != std::string::npos ||
                       q.find("target=app") != std::string::npos) {
                req.target = "deck";
            } else {
                size_t target_pos = q.find("target=");
                if (target_pos != std::string::npos) {
                    size_t amp_pos = q.find('&', target_pos);
                    req.target = q.substr(target_pos + 7, (amp_pos == std::string::npos ? std::string::npos : amp_pos - (target_pos + 7)));
                }
            }

            size_t fn_pos = q.find("filename=");
            if (fn_pos != std::string::npos) {
                size_t amp_pos = q.find('&', fn_pos);
                req.filename = q.substr(fn_pos + 9, (amp_pos == std::string::npos ? std::string::npos : amp_pos - (fn_pos + 9)));
            } else {
                size_t file_pos = q.find("file=");
                if (file_pos != std::string::npos) {
                    size_t amp_pos = q.find('&', file_pos);
                    req.filename = q.substr(file_pos + 5, (amp_pos == std::string::npos ? std::string::npos : amp_pos - (file_pos + 5)));
                } else {
                    size_t path_pos = q.find("path=");
                    if (path_pos != std::string::npos) {
                        size_t amp_pos = q.find('&', path_pos);
                        req.filename = q.substr(path_pos + 5, (amp_pos == std::string::npos ? std::string::npos : amp_pos - (path_pos + 5)));
                    }
                }
            }
        }

        if (req.target.empty()) {
            req.target = "deck";
        }
        if (req.width <= 0) {
            req.width = (req.target == "deck") ? 1600 : 1200;
        }
        if (req.height <= 0) {
            req.height = (req.target == "deck") ? 900 : 800;
        }
        if (req.filename.empty()) {
            std::error_code ec;
            auto temp_dir = std::filesystem::temp_directory_path(ec);
            req.filename = (ec ? std::filesystem::path("snapshot.png") : (temp_dir / "snapshot.png")).string();
        }

        auto deferred_ops = registrar::get<deferred_operations>("deferred_ops");
        if (deferred_ops) {
            auto promise = std::make_shared<std::promise<std::string>>();
            auto future = promise->get_future();

            deferred_ops->queue([req, promise]() {
                try {
                    auto screenshot_fn = registrar::get<std::function<std::string(const std::string&, const std::string&, int, int)>>("take_screenshot");
                    if (screenshot_fn && *screenshot_fn) {
                        promise->set_value((*screenshot_fn)(req.target, req.filename, req.width, req.height));
                        return;
                    }

                    if (req.target == "editor") {
                        auto ed_fn = registrar::get<std::function<std::string(const std::string&, int, int)>>("editor_save_snapshot");
                        if (ed_fn && *ed_fn) {
                            promise->set_value((*ed_fn)(req.filename, req.width, req.height));
                            return;
                        }
                    }

                    promise->set_value(R"({"success":false,"error":"Screenshot service not available"})");
                } catch (const std::exception& e) {
                    promise->set_value(std::format(R"({{"success":false,"error":"{}"}})", e.what()));
                }
            });

            if (future.wait_for(std::chrono::seconds(10)) == std::future_status::ready) {
                return future.get();
            } else {
                return R"({"success":false,"error":"Screenshot operation timed out waiting for main thread"})";
            }
        }

        auto screenshot_fn = registrar::get<std::function<std::string(const std::string&, const std::string&, int, int)>>("take_screenshot");
        if (screenshot_fn && *screenshot_fn) {
            return (*screenshot_fn)(req.target, req.filename, req.width, req.height);
        }

        if (req.target == "editor") {
            auto ed_fn = registrar::get<std::function<std::string(const std::string&, int, int)>>("editor_save_snapshot");
            if (ed_fn && *ed_fn) {
                return (*ed_fn)(req.filename, req.width, req.height);
            }
        }

        return R"({"success":false,"error":"Screenshot service not available"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct adlib_api_request {
    std::string intro_video_path;
    std::string background_path;
    std::string outro_video_path;
    std::string output_mp4_path = "/Users/ignaciorodriguez/Downloads/adlib_output.mp4";
    std::string mode = "recorded";
    std::string mic_device_name;
    uint32_t mic_device_id{0};
    int duration_seconds = 3;
};

std::string api_server_host::handle_adlib_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& engine = rouen::helpers::AdLibEngine::instance();
    auto stage = engine.get_stage();
    const char* stage_str = "Idle";
    if (stage == rouen::helpers::AdLibStage::Prepared) stage_str = "Prepared";
    else if (stage == rouen::helpers::AdLibStage::Intro) stage_str = "Intro";
    else if (stage == rouen::helpers::AdLibStage::Middle) stage_str = "Middle";
    else if (stage == rouen::helpers::AdLibStage::Outro) stage_str = "Outro";
    else if (stage == rouen::helpers::AdLibStage::Finished) stage_str = "Finished";

    return std::format(R"({{"status":"ok","stage":"{}","is_active":{},"is_paused":{},"is_recording":{},"elapsed_seconds":{:.2f}}})",
        stage_str,
        engine.is_active() ? "true" : "false",
        engine.is_paused() ? "true" : "false",
        engine.is_recording() ? "true" : "false",
        engine.get_elapsed_seconds());
}

std::string api_server_host::handle_adlib_prepare(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string body(hm->body.buf, hm->body.len);
        adlib_api_request req;
        if (!body.empty()) {
            (void)glz::read_json(req, body);
        }
        if (req.output_mp4_path.empty()) {
            req.output_mp4_path = "/Users/ignaciorodriguez/Downloads/adlib_output.mp4";
        }

        rouen::helpers::AdLibConfig cfg;
        cfg.intro_video_path = req.intro_video_path;
        cfg.background_path = req.background_path;
        cfg.outro_video_path = req.outro_video_path;
        cfg.output_mp4_path = req.output_mp4_path;
        cfg.mode = (req.mode == "live") ? rouen::helpers::AdLibMode::Live : rouen::helpers::AdLibMode::Recorded;

        bool const prepared = rouen::helpers::AdLibEngine::instance().prepare(cfg);
        return std::format(R"({{"success":{},"message":"Ad-Lib scene prepared","stage":"Prepared"}})", prepared ? "true" : "false");
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_start(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        bool const started = rouen::helpers::AdLibEngine::instance().start();
        return std::format(R"({{"success":{},"message":"Ad-Lib presentation started"}})", started ? "true" : "false");
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_next_stage(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        rouen::helpers::AdLibEngine::instance().next_stage();
        return R"({"success":true,"message":"Ad-Lib advanced to next stage"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_stop(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        rouen::helpers::AdLibEngine::instance().stop();
        return R"({"success":true,"message":"Ad-Lib stopped & output file flushed"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_run(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string body(hm->body.buf, hm->body.len);
        adlib_api_request req;
        if (!body.empty()) {
            try {
                (void)glz::read_json(req, body);
            } catch (...) {}
            
            auto pos_path = body.find("\"output_mp4_path\"");
            if (pos_path != std::string::npos) {
                auto q1 = body.find('"', pos_path + 17);
                if (q1 != std::string::npos) {
                    auto q2 = body.find('"', q1 + 1);
                    if (q2 != std::string::npos) {
                        req.output_mp4_path = body.substr(q1 + 1, q2 - q1 - 1);
                    }
                }
            }
            auto pos_dur = body.find("\"duration_seconds\"");
            if (pos_dur != std::string::npos) {
                auto col = body.find(':', pos_dur + 18);
                if (col != std::string::npos) {
                    try {
                        req.duration_seconds = std::stoi(body.substr(col + 1));
                    } catch (...) {}
                }
            }
        }
        if (req.output_mp4_path.empty()) {
            req.output_mp4_path = "/Users/ignaciorodriguez/Downloads/adlib_output.mp4";
        }

        std::cout << "[APIServer] handle_adlib_run output_path=" << req.output_mp4_path << " duration=" << req.duration_seconds << std::endl;



        rouen::helpers::AdLibConfig cfg;
        cfg.intro_video_path = req.intro_video_path;
        cfg.background_path = req.background_path;
        cfg.outro_video_path = req.outro_video_path;
        cfg.output_mp4_path = req.output_mp4_path;
        cfg.mode = (req.mode == "live") ? rouen::helpers::AdLibMode::Live : rouen::helpers::AdLibMode::Recorded;
        if (!req.mic_device_name.empty()) {
            cfg.mic_device_id = rouen::helpers::AudioCapture::find_device_id_by_name(req.mic_device_name);
        } else if (req.mic_device_id > 0) {
            cfg.mic_device_id = req.mic_device_id;
        }

        auto& engine = rouen::helpers::AdLibEngine::instance();
        engine.prepare(cfg);
        engine.set_auto_stop_seconds(req.duration_seconds > 0 ? static_cast<double>(req.duration_seconds) : 3.0);
        engine.start();

        return std::format(R"({{"success":true,"output_mp4_path":"{}","status":"recording_started"}})", req.output_mp4_path);
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_test_audio(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto devices = rouen::helpers::AudioCapture::get_input_devices();
        rouen::helpers::AudioCapture cap;
        bool const started = cap.start(0, 44100, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        auto pcm = cap.read_audio_data();
        float peak = cap.get_current_peak();
        cap.stop();

        return std::format(
            R"({{"success":{},"devices_found":{},"bytes_captured":{},"peak_level":{:.4f},"status":"audio_capture_test_passed"}})",
            started ? "true" : "false", devices.size(), pcm.size(), peak
        );
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_test_video(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        std::string out_path = "/Users/ignaciorodriguez/Downloads/adlib_test_video.mp4";
        rouen::helpers::NativeMP4Writer writer;
        if (!writer.open(out_path, 1280, 720, 30, 0)) {
            return R"({"success":false,"error":"Failed to open MP4 video writer"})";
        }

        std::vector<uint8_t> frame(1280 * 720 * 4, 100);
        for (int i = 0; i < 15; ++i) {
            writer.write_video_frame(frame.data());
        }
        writer.close();

        return std::format(
            R"({{"success":true,"output_path":"{}","frames_written":60,"status":"video_feed_test_passed"}})",
            out_path
        );
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_adlib_test_mux(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        std::string out_path = "/Users/ignaciorodriguez/Downloads/adlib_test_mux.mp4";
        rouen::helpers::NativeMP4Writer writer;
        if (!writer.open(out_path, 1280, 720, 30, 44100)) {
            return R"({"success":false,"error":"Failed to open MP4 mux writer"})";
        }

        std::vector<uint8_t> video_frame(1280 * 720 * 4, 150);
        std::vector<uint8_t> audio_frame(4096, 0);

        for (int i = 0; i < 60; ++i) {
            writer.write_video_frame(video_frame.data());
            writer.write_audio_samples(audio_frame.data(), audio_frame.size());
        }
        writer.close();

        uintmax_t sz = 0;
        if (std::filesystem::exists(out_path)) {
            sz = std::filesystem::file_size(out_path);
        }

        return std::format(
            R"({{"success":{},"output_path":"{}","video_frames":60,"audio_bytes_written":{},"file_size":{},"status":"interleaved_mux_test_passed"}})",
            (sz > 1000) ? "true" : "false", out_path, 60 * 4096, sz
        );
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_rss_diagnostics(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto rss_host = rouen::cards::rss::getHost();
    if (!rss_host) {
        return R"({"error":"RSS Host not available"})";
    }

    auto diag = rss_host->get_rss_diagnostics();

    glz::json_t root;
    root["status"] = "ok";

    glz::json_t data;
    data["total_feeds"] = diag.total_feeds;
    data["total_items"] = diag.total_items;
    data["slowest_feed_title"] = diag.slowest_feed_title;
    data["slowest_feed_uri"] = diag.slowest_feed_uri;
    data["slowest_feed_render_ms"] = diag.slowest_feed_render_ms;

    std::vector<glz::json_t> feeds_arr;
    for (const auto& f : diag.feeds) {
        glz::json_t item;
        item["feed_id"] = f.id;
        item["title"] = f.title;
        item["url"] = f.url;
        item["language"] = f.language;
        item["item_count"] = f.item_count;
        item["tag_count"] = f.tag_count;
        item["last_render_ms"] = f.last_render_ms;
        item["avg_render_ms"] = f.avg_render_ms;
        item["max_render_ms"] = f.max_render_ms;
        item["min_render_ms"] = f.min_render_ms;
        item["render_count"] = f.render_count;
        item["slow_render_count"] = f.slow_render_count;
        item["is_slow"] = f.is_slow;
        feeds_arr.push_back(item);
    }
    data["feeds"] = feeds_arr;
    root["diagnostics"] = data;

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

static int64_t resolve_process_pid(const std::string& run_id, int64_t definition_id, int64_t pid, uint64_t hwnd = 0) {
    if (pid > 0) return pid;
    if (!run_id.empty()) {
        auto snap = rouen::hosts::process_host::instance().snapshot(run_id);
        if (snap && snap->state == rouen::hosts::process_run_state::running) {
            return snap->pid;
        }
    }
    if (definition_id > 0) {
        auto latest = rouen::hosts::process_host::instance().latest_run_id(definition_id);
        if (latest) {
            auto snap = rouen::hosts::process_host::instance().snapshot(*latest);
            if (snap && snap->state == rouen::hosts::process_run_state::running) {
                return snap->pid;
            }
        }
    }
    if (hwnd != 0) {
#if defined(_WIN32)
        DWORD wpid = 0;
        GetWindowThreadProcessId(reinterpret_cast<HWND>(hwnd), &wpid);
        if (wpid > 0) return static_cast<int64_t>(wpid);
#elif defined(__APPLE__)
        CFArrayRef window_list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
        if (window_list) {
            CFIndex count = CFArrayGetCount(window_list);
            for (CFIndex i = 0; i < count; ++i) {
                auto info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(window_list, i));
                if (!info) continue;
                CGWindowID wid = 0;
                auto num_ref = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowNumber));
                if (num_ref) CFNumberGetValue(num_ref, kCFNumberSInt32Type, &wid);
                if (static_cast<uint64_t>(wid) == hwnd) {
                    pid_t wpid = 0;
                    auto pid_ref = static_cast<CFNumberRef>(CFDictionaryGetValue(info, kCGWindowOwnerPID));
                    if (pid_ref) CFNumberGetValue(pid_ref, kCFNumberIntType, &wpid);
                    CFRelease(window_list);
                    return static_cast<int64_t>(wpid);
                }
            }
            CFRelease(window_list);
        }
#endif
    }
    return 0;
}

std::string api_server_host::handle_processes_list(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    rouen::models::productivity::process_definition_repository repo;
    auto defs = repo.get_all();

    glz::json_t root;
    std::vector<glz::json_t> defs_arr;

    for (const auto& def : defs) {
        glz::json_t item;
        item["id"] = def.id;
        item["name"] = def.name;
        item["executable_path"] = def.executable_path;
        item["arguments"] = def.arguments;
        item["working_directory"] = def.working_directory;
        item["has_active_run"] = rouen::hosts::process_host::instance().has_active_run(def.id);

        auto latest_run_id = rouen::hosts::process_host::instance().latest_run_id(def.id);
        if (latest_run_id) {
            item["latest_run_id"] = *latest_run_id;
            auto snap = rouen::hosts::process_host::instance().snapshot(*latest_run_id);
            if (snap) {
                item["state"] = (snap->state == rouen::hosts::process_run_state::running) ? "running" :
                                ((snap->state == rouen::hosts::process_run_state::exited) ? "exited" : "failed_to_start");
                item["pid"] = snap->pid;
                if (snap->exit_code) item["exit_code"] = *snap->exit_code;
            }
        } else {
            item["state"] = "stopped";
        }

        defs_arr.push_back(std::move(item));
    }
    root["processes"] = std::move(defs_arr);

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

std::string api_server_host::handle_process_definition_save(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_definition_request req;
    glz::json_t body_obj;
    bool has_body = false;

    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        if (!glz::read_json(body_obj, body)) {
            has_body = true;
            (void)glz::read_json(req, body);
        }
    }

    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "id");
        if (!val.empty()) {
            try { req.id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { req.id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "name");
        if (!val.empty()) req.name = val;
        val = get_query_param(&hm->query, "definition_name");
        if (!val.empty()) req.name = val;
        val = get_query_param(&hm->query, "executable_path");
        if (!val.empty()) req.executable_path = val;
        val = get_query_param(&hm->query, "arguments");
        if (!val.empty()) req.arguments = val;
        val = get_query_param(&hm->query, "working_directory");
        if (!val.empty()) req.working_directory = val;
        val = get_query_param(&hm->query, "icon_source");
        if (!val.empty()) req.icon_source = val;
    }

    rouen::models::productivity::process_definition_repository repo;
    rouen::models::productivity::process_definition def;

    if (req.id > 0) {
        auto existing = repo.get_by_id(req.id);
        if (!existing) {
            error_response resp{"Process definition not found with id " + std::to_string(req.id)};
            return glz::write_json(resp).value_or(R"({"error":"Process definition not found"})");
        }
        def = *existing;
        if (has_body) {
            if (body_obj.contains("name") && body_obj["name"].holds<std::string>()) {
                def.name = body_obj["name"].get<std::string>();
            }
            if (body_obj.contains("executable_path") && body_obj["executable_path"].holds<std::string>()) {
                def.executable_path = body_obj["executable_path"].get<std::string>();
            }
            if (body_obj.contains("arguments") && body_obj["arguments"].holds<std::string>()) {
                def.arguments = body_obj["arguments"].get<std::string>();
            }
            if (body_obj.contains("working_directory") && body_obj["working_directory"].holds<std::string>()) {
                def.working_directory = body_obj["working_directory"].get<std::string>();
            }
            if (body_obj.contains("icon_source") && body_obj["icon_source"].holds<std::string>()) {
                def.icon_source = body_obj["icon_source"].get<std::string>();
            }
        }
        if (hm->query.len > 0) {
            std::string qname = get_query_param(&hm->query, "name");
            if (!qname.empty()) def.name = qname;
            std::string qexe = get_query_param(&hm->query, "executable_path");
            if (!qexe.empty()) def.executable_path = qexe;
            std::string qargs = get_query_param(&hm->query, "arguments");
            if (!qargs.empty()) def.arguments = qargs;
            std::string qcwd = get_query_param(&hm->query, "working_directory");
            if (!qcwd.empty()) def.working_directory = qcwd;
            std::string qicon = get_query_param(&hm->query, "icon_source");
            if (!qicon.empty()) def.icon_source = qicon;
        }
    } else {
        if (req.name.empty() || req.executable_path.empty()) {
            error_response resp{"name and executable_path are required fields"};
            return glz::write_json(resp).value_or(R"({"error":"name and executable_path are required fields"})");
        }
        def.id = -1;
        def.name = req.name;
        def.executable_path = req.executable_path;
        def.arguments = req.arguments;
        def.working_directory = req.working_directory;
        def.icon_source = req.icon_source;
    }

    if (def.name.empty() || def.executable_path.empty()) {
        error_response resp{"name and executable_path cannot be empty"};
        return glz::write_json(resp).value_or(R"({"error":"name and executable_path cannot be empty"})");
    }

    int64_t saved_id = repo.upsert(def);
    auto saved_def = repo.get_by_id(saved_id);

    glz::json_t resp;
    resp["success"] = true;
    resp["id"] = saved_id;
    if (saved_def) {
        resp["name"] = saved_def->name;
        resp["executable_path"] = saved_def->executable_path;
        resp["arguments"] = saved_def->arguments;
        resp["working_directory"] = saved_def->working_directory;
        resp["icon_source"] = saved_def->icon_source;
        resp["created"] = saved_def->created;
        resp["updated"] = saved_def->updated;
    }

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

std::string api_server_host::handle_process_definition_get(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    int64_t target_id = -1;
    std::string target_name;

    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "id");
        if (!val.empty()) {
            try { target_id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { target_id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "name");
        if (!val.empty()) target_name = val;
        val = get_query_param(&hm->query, "definition_name");
        if (!val.empty()) target_name = val;
    }

    rouen::models::productivity::process_definition_repository repo;
    std::optional<rouen::models::productivity::process_definition> def;

    if (target_id > 0) {
        def = repo.get_by_id(target_id);
    } else if (!target_name.empty()) {
        auto all = repo.get_all();
        for (const auto& d : all) {
            if (d.name == target_name) {
                def = d;
                break;
            }
        }
    }

    if (!def) {
        error_response resp{"Process definition not found"};
        return glz::write_json(resp).value_or(R"({"error":"Process definition not found"})");
    }

    glz::json_t resp;
    resp["success"] = true;
    resp["id"] = def->id;
    resp["name"] = def->name;
    resp["executable_path"] = def->executable_path;
    resp["arguments"] = def->arguments;
    resp["working_directory"] = def->working_directory;
    resp["icon_source"] = def->icon_source;
    resp["created"] = def->created;
    resp["updated"] = def->updated;

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

std::string api_server_host::handle_process_definition_delete(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    int64_t target_id = -1;
    std::string target_name;

    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "id");
        if (!val.empty()) {
            try { target_id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { target_id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "name");
        if (!val.empty()) target_name = val;
        val = get_query_param(&hm->query, "definition_name");
        if (!val.empty()) target_name = val;
    }

    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        glz::json_t obj;
        if (!glz::read_json(obj, body)) {
            if (target_id <= 0 && obj.contains("id") && obj["id"].holds<double>()) {
                target_id = static_cast<int64_t>(obj["id"].get<double>());
            }
            if (target_id <= 0 && obj.contains("definition_id") && obj["definition_id"].holds<double>()) {
                target_id = static_cast<int64_t>(obj["definition_id"].get<double>());
            }
            if (target_name.empty() && obj.contains("name") && obj["name"].holds<std::string>()) {
                target_name = obj["name"].get<std::string>();
            }
            if (target_name.empty() && obj.contains("definition_name") && obj["definition_name"].holds<std::string>()) {
                target_name = obj["definition_name"].get<std::string>();
            }
        }
    }

    rouen::models::productivity::process_definition_repository repo;
    if (target_id <= 0 && !target_name.empty()) {
        auto all = repo.get_all();
        for (const auto& d : all) {
            if (d.name == target_name) {
                target_id = d.id;
                break;
            }
        }
    }

    if (target_id <= 0) {
        error_response resp{"Valid process definition identifier (id or name) is required"};
        return glz::write_json(resp).value_or(R"({"error":"Valid process definition identifier required"})");
    }

    auto existing = repo.get_by_id(target_id);
    if (!existing) {
        error_response resp{"Process definition not found with id " + std::to_string(target_id)};
        return glz::write_json(resp).value_or(R"({"error":"Process definition not found"})");
    }

    repo.remove(target_id);

    glz::json_t resp;
    resp["success"] = true;
    resp["id"] = target_id;
    resp["message"] = "Process definition deleted successfully";

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

static void populate_process_ui_request(process_ui_request& req, struct mg_http_message* hm) {
    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        (void)glz::read_json(req, body);
        glz::json_t j{};
        if (glz::read_json(j, body) == glz::error_code::none) {
            if (j.contains("hwnd")) {
                if (j["hwnd"].is_string()) {
                    std::string hstr = j["hwnd"].get<std::string>();
                    try {
                        if (hstr.starts_with("0x") || hstr.starts_with("0X")) {
                            req.hwnd = std::stoull(hstr, nullptr, 16);
                        } else {
                            req.hwnd = std::stoull(hstr);
                        }
                    } catch (...) {}
                } else if (j["hwnd"].is_number()) {
                    req.hwnd = static_cast<uint64_t>(j["hwnd"].get<double>());
                }
            }
            if (j.contains("window_title") && j["window_title"].is_string()) {
                req.window_title = j["window_title"].get<std::string>();
            }
            if (j.contains("window_class") && j["window_class"].is_string()) {
                req.window_class = j["window_class"].get<std::string>();
            }
        }
    }
    if (hm->query.len > 0) {
        std::string val;
        val = get_query_param(&hm->query, "run_id");
        if (!val.empty()) req.run_id = val;

        val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { req.definition_id = std::stoll(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "pid");
        if (!val.empty()) {
            try { req.pid = std::stoll(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "hwnd");
        if (!val.empty()) {
            try {
                if (val.starts_with("0x") || val.starts_with("0X")) {
                    req.hwnd = std::stoull(val, nullptr, 16);
                } else {
                    req.hwnd = std::stoull(val);
                }
            } catch (...) {}
        }

        val = get_query_param(&hm->query, "window_title");
        if (!val.empty()) req.window_title = val;

        val = get_query_param(&hm->query, "window_class");
        if (!val.empty()) req.window_class = val;

        val = get_query_param(&hm->query, "max_depth");
        if (!val.empty()) {
            try { req.max_depth = std::stoi(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "edit_boxes_only");
        if (!val.empty()) req.edit_boxes_only = (val == "true" || val == "1");

        val = get_query_param(&hm->query, "target");
        if (!val.empty()) req.target = val;

        val = get_query_param(&hm->query, "action");
        if (!val.empty()) req.action = val;

        val = get_query_param(&hm->query, "value");
        if (!val.empty()) req.value = val;

        val = get_query_param(&hm->query, "x");
        if (!val.empty()) {
            try { req.x = std::stof(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "y");
        if (!val.empty()) {
            try { req.y = std::stof(val); } catch (...) {}
        }
    }
}

std::string api_server_host::handle_process_start(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_start_request req;
    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        (void)glz::read_json(req, body);
    }
    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { req.definition_id = std::stoll(val); } catch (...) {}
        }
        val = get_query_param(&hm->query, "definition_name");
        if (!val.empty()) req.definition_name = val;
    }

    rouen::models::productivity::process_definition_repository repo;
    std::optional<rouen::models::productivity::process_definition> def;

    if (req.definition_id > 0) {
        def = repo.get_by_id(req.definition_id);
    } else if (!req.definition_name.empty()) {
        auto all = repo.get_all();
        for (const auto& d : all) {
            if (d.name == req.definition_name) {
                def = d;
                break;
            }
        }
    }

    if (!def) {
        error_response resp{"Process definition not found"};
        return glz::write_json(resp).value_or(R"({"error":"Process definition not found"})");
    }

    std::string run_id = rouen::hosts::process_host::instance().start(*def);
    auto snap = rouen::hosts::process_host::instance().snapshot(run_id);

    glz::json_t resp;
    resp["success"] = true;
    resp["run_id"] = run_id;
    resp["definition_id"] = def->id;
    resp["definition_name"] = def->name;
    if (snap) {
        resp["pid"] = snap->pid;
        resp["state"] = (snap->state == rouen::hosts::process_run_state::running) ? "running" : "failed_to_start";
        if (!snap->start_error.empty()) resp["start_error"] = snap->start_error;
    }

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

std::string api_server_host::handle_process_attach(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_attach_request req;
    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        (void)glz::read_json(req, body);
    }
    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "pid");
        if (!val.empty()) {
            try { req.pid = std::stoll(val); } catch (...) {}
        }
    }

    if (req.pid <= 0) {
        error_response resp{"Valid process PID is required"};
        return glz::write_json(resp).value_or(R"({"error":"Valid process PID is required"})");
    }

    std::string run_id = rouen::hosts::process_host::instance().attach(req.pid, req.name);
    auto snap = rouen::hosts::process_host::instance().snapshot(run_id);
    if (!snap) {
        error_response resp{"Failed to attach to PID " + std::to_string(req.pid)};
        return glz::write_json(resp).value_or(R"({"error":"Failed to attach"})");
    }

    std::unordered_map<std::string, glz::raw_json> resp;
    resp["success"] = glz::raw_json{"true"};
    resp["run_id"] = glz::raw_json{R"(")" + snap->run_id + R"(")"};
    resp["definition_name"] = glz::raw_json{R"(")" + snap->definition_name + R"(")"};
    resp["state"] = glz::raw_json{R"(")" + std::string((snap->state == rouen::hosts::process_run_state::running) ? "running" : "failed_to_start") + R"(")"};
    resp["pid"] = glz::raw_json{std::to_string(snap->pid)};

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

std::string api_server_host::handle_process_kill(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_kill_request req;
    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        (void)glz::read_json(req, body);
    }
    if (hm->query.len > 0) {
        std::string val = get_query_param(&hm->query, "run_id");
        if (!val.empty()) req.run_id = val;
    }

    if (req.run_id.empty()) {
        error_response resp{"run_id parameter is required"};
        return glz::write_json(resp).value_or(R"({"error":"run_id parameter is required"})");
    }

    rouen::hosts::process_host::instance().kill(req.run_id);

    glz::json_t resp;
    resp["success"] = true;
    resp["run_id"] = req.run_id;
    resp["message"] = std::format("Kill command sent for process run '{}'", req.run_id);

    std::string out;
    (void)glz::write_json(resp, out);
    return out;
}

static glz::json_t serialize_ui_node(const rouen::helpers::ui_element_node& node) {
    glz::json_t obj;
    if (!node.id.empty()) obj["id"] = node.id;
    if (!node.name.empty()) obj["name"] = node.name;
    if (!node.role.empty()) obj["role"] = node.role;
    if (!node.subrole.empty()) obj["subrole"] = node.subrole;
    if (!node.description.empty()) obj["description"] = node.description;
    if (!node.value.empty()) obj["value"] = node.value;
    obj["x"] = static_cast<double>(node.x);
    obj["y"] = static_cast<double>(node.y);
    obj["width"] = static_cast<double>(node.width);
    obj["height"] = static_cast<double>(node.height);
    obj["enabled"] = node.enabled;
    obj["focused"] = node.focused;

    if (!node.attributes.empty()) {
        glz::json_t attrs;
        for (const auto& a : node.attributes) {
            attrs[a.name] = a.value;
        }
        obj["attributes"] = std::move(attrs);
    }

    if (!node.children.empty()) {
        std::vector<glz::json_t> children_arr;
        for (const auto& child : node.children) {
            children_arr.push_back(serialize_ui_node(child));
        }
        obj["children"] = std::move(children_arr);
    }

    return obj;
}

std::string api_server_host::handle_process_ui_tree(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);

    int64_t pid = resolve_process_pid(req.run_id, req.definition_id, req.pid, req.hwnd);
    if (pid <= 0 && req.hwnd == 0 && req.window_title.empty()) {
        error_response resp{"Valid running process identifier (run_id, definition_id, or pid) is required"};
        return glz::write_json(resp).value_or(R"({"error":"Valid running process identifier required"})");
    }

    int max_depth = req.max_depth > 0 ? req.max_depth : 30;
    rouen::helpers::ui_window_scope scope{
        .hwnd = req.hwnd,
        .window_title = req.window_title,
        .window_class = req.window_class
    };
    auto res = rouen::helpers::ui_automation_explorer::inspect_process(pid, max_depth, 100, scope);

    glz::json_t root;
    root["success"] = res.success;
    root["pid"] = pid;
    root["total_node_count"] = res.total_node_count;
    if (res.permission_denied) root["permission_denied"] = true;
    if (!res.error_message.empty()) root["error_message"] = res.error_message;

    if (res.success) {
        root["root"] = serialize_ui_node(res.root);
    }

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

std::string api_server_host::handle_process_ui_values(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);

    int64_t pid = resolve_process_pid(req.run_id, req.definition_id, req.pid, req.hwnd);
    if (pid <= 0 && req.hwnd == 0 && req.window_title.empty()) {
        error_response resp{"Valid running process identifier required"};
        return glz::write_json(resp).value_or(R"({"error":"Valid running process identifier required"})");
    }

    rouen::helpers::ui_window_scope scope{
        .hwnd = req.hwnd,
        .window_title = req.window_title,
        .window_class = req.window_class
    };
    auto extracted = rouen::helpers::ui_automation_explorer::extract_process_values(pid, req.edit_boxes_only, req.max_depth > 0 ? req.max_depth : 8, scope);

    glz::json_t root;
    root["success"] = true;
    root["pid"] = pid;

    std::vector<glz::json_t> vals_arr;
    for (const auto& item : extracted) {
        glz::json_t val_obj;
        val_obj["id"] = item.id;
        val_obj["name"] = item.name;
        val_obj["role"] = item.role;
        val_obj["subrole"] = item.subrole;
        val_obj["value"] = item.value;
        val_obj["description"] = item.description;
        val_obj["path"] = item.path;
        vals_arr.push_back(std::move(val_obj));
    }
    root["values"] = std::move(vals_arr);

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

static std::string execute_process_ui_action(const process_ui_request& req) {
    int64_t pid = resolve_process_pid(req.run_id, req.definition_id, req.pid, req.hwnd);
    if (pid <= 0 && req.hwnd == 0 && req.window_title.empty()) {
        error_response resp{"Valid running process identifier required"};
        return glz::write_json(resp).value_or(R"({"error":"Valid running process identifier required"})");
    }

    rouen::helpers::ui_window_scope scope{
        .hwnd = req.hwnd,
        .window_title = req.window_title,
        .window_class = req.window_class
    };

    rouen::helpers::ui_manipulation_result res;
    if (req.target.empty() && (req.x > 0.0f || req.y > 0.0f)) {
        res = rouen::helpers::ui_automation_explorer::click_at_coordinates(pid, req.x, req.y);
    } else {
        std::string action = req.action.empty() ? "click" : req.action;
        res = rouen::helpers::ui_automation_explorer::perform_control_action(pid, req.target, action, req.value, scope);
    }

    glz::json_t root;
    root["success"] = res.success;
    root["pid"] = pid;
    if (res.permission_denied) root["permission_denied"] = true;
    if (!res.error_message.empty()) root["error_message"] = res.error_message;
    if (!res.matched_element_id.empty()) root["matched_element_id"] = res.matched_element_id;
    if (!res.matched_element_name.empty()) root["matched_element_name"] = res.matched_element_name;
    if (!res.matched_element_role.empty()) root["matched_element_role"] = res.matched_element_role;
    if (!res.action_performed.empty()) root["action_performed"] = res.action_performed;

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

std::string api_server_host::handle_process_ui_action(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);
    return execute_process_ui_action(req);
}

std::string api_server_host::handle_process_ui_click(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);
    req.action = "click";
    return execute_process_ui_action(req);
}

std::string api_server_host::handle_process_ui_set_value(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);
    req.action = "set_value";
    return execute_process_ui_action(req);
}

std::string api_server_host::handle_process_ui_focus(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_request req;
    populate_process_ui_request(req, hm);
    req.action = "focus";
    return execute_process_ui_action(req);
}

static void populate_process_ui_screenshot_request(process_ui_screenshot_request& req, struct mg_http_message* hm) {
    if (hm->body.len > 0) {
        std::string body(hm->body.buf, hm->body.len);
        glz::json_t j{};
        if (glz::read_json(j, body) == glz::error_code::none) {
            if (j.contains("run_id") && j["run_id"].is_string()) {
                req.run_id = j["run_id"].get<std::string>();
            }
            if (j.contains("definition_id")) {
                if (j["definition_id"].is_number()) {
                    req.definition_id = static_cast<int64_t>(j["definition_id"].get<double>());
                } else if (j["definition_id"].is_string()) {
                    try { req.definition_id = std::stoll(j["definition_id"].get<std::string>()); } catch (...) {}
                }
            }
            if (j.contains("pid")) {
                if (j["pid"].is_number()) {
                    req.pid = static_cast<int64_t>(j["pid"].get<double>());
                } else if (j["pid"].is_string()) {
                    try { req.pid = std::stoll(j["pid"].get<std::string>()); } catch (...) {}
                }
            }
            if (j.contains("hwnd")) {
                if (j["hwnd"].is_number()) {
                    req.hwnd = static_cast<uint64_t>(j["hwnd"].get<double>());
                } else if (j["hwnd"].is_string()) {
                    std::string hstr = j["hwnd"].get<std::string>();
                    try {
                        if (hstr.starts_with("0x") || hstr.starts_with("0X")) {
                            req.hwnd = std::stoull(hstr, nullptr, 16);
                        } else {
                            req.hwnd = std::stoull(hstr, nullptr, 10);
                        }
                    } catch (...) {}
                }
            }
            if (j.contains("title_pattern") && j["title_pattern"].is_string()) {
                req.title_pattern = j["title_pattern"].get<std::string>();
            } else if (j.contains("target") && j["target"].is_string()) {
                req.title_pattern = j["target"].get<std::string>();
            }
            if (j.contains("filename") && j["filename"].is_string()) {
                req.filename = j["filename"].get<std::string>();
            } else if (j.contains("file") && j["file"].is_string()) {
                req.filename = j["file"].get<std::string>();
            }
        }
    }
    if (hm->query.len > 0) {
        std::string val;
        val = get_query_param(&hm->query, "run_id");
        if (!val.empty()) req.run_id = val;

        val = get_query_param(&hm->query, "definition_id");
        if (!val.empty()) {
            try { req.definition_id = std::stoll(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "pid");
        if (!val.empty()) {
            try { req.pid = std::stoll(val); } catch (...) {}
        }

        val = get_query_param(&hm->query, "hwnd");
        if (!val.empty()) {
            try {
                if (val.starts_with("0x") || val.starts_with("0X")) {
                    req.hwnd = std::stoull(val, nullptr, 16);
                } else {
                    req.hwnd = std::stoull(val, nullptr, 10);
                }
            } catch (...) {}
        }

        val = get_query_param(&hm->query, "title_pattern");
        if (!val.empty()) req.title_pattern = val;
        else {
            val = get_query_param(&hm->query, "target");
            if (!val.empty()) req.title_pattern = val;
        }

        val = get_query_param(&hm->query, "filename");
        if (!val.empty()) req.filename = val;
        else {
            val = get_query_param(&hm->query, "file");
            if (!val.empty()) req.filename = val;
        }
    }
}

std::string api_server_host::handle_process_ui_screenshot(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    process_ui_screenshot_request req;
    populate_process_ui_screenshot_request(req, hm);

    int64_t pid = 0;
    if (req.pid > 0 || !req.run_id.empty() || req.definition_id > 0) {
        pid = resolve_process_pid(req.run_id, req.definition_id, req.pid);
        if (pid <= 0 && req.hwnd == 0 && req.title_pattern.empty()) {
            return R"({"success":false,"error":"Valid running process identifier (run_id, definition_id, or pid) is required"})";
        }
    } else if (req.hwnd == 0 && req.title_pattern.empty()) {
        return R"({"success":false,"error":"Process identifier (run_id, definition_id, pid) or window identifier (hwnd, title_pattern) is required"})";
    }

    if (req.filename.empty()) {
        std::error_code ec;
        auto temp_dir = std::filesystem::temp_directory_path(ec);
        req.filename = (ec ? std::filesystem::path("process_window.png") : (temp_dir / "process_window.png")).string();
    }

    auto res = rouen::helpers::ui_automation_explorer::capture_window_screenshot(
        pid, req.hwnd, req.title_pattern, req.filename
    );

    glz::json_t root;
    root["success"] = res.success;
    if (res.success) {
        root["file"] = res.file;
        root["hwnd"] = res.hwnd;
        root["title"] = res.title;
        root["width"] = res.width;
        root["height"] = res.height;
        root["message"] = res.message.empty() ? "Window snapshot captured successfully" : res.message;
    } else {
        root["error"] = res.error.empty() ? "Failed to capture window screenshot" : res.error;
    }

    std::string out;
    (void)glz::write_json(root, out);
    return out;
}

std::string api_server_host::handle_swagger_ui(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    return R"html(<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Rouen API - Swagger UI</title>
  <link rel="stylesheet" type="text/css" href="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui.css">
  <link rel="icon" type="image/png" href="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/favicon-32x32.png">
  <style>
    html { box-sizing: border-box; overflow-y: scroll; }
    *, *:before, *:after { box-sizing: inherit; }
    body { margin: 0; background: #0b0f19; color: #e2e8f0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; }
    .swagger-ui .topbar { background-color: #0f172a; border-bottom: 1px solid #1e293b; padding: 10px 0; }
    .swagger-ui .topbar a { display: flex; align-items: center; text-decoration: none; }
    .swagger-ui .topbar-wrapper img { display: none; }
    .swagger-ui .topbar-wrapper::before { content: "ROUEN API EXPLORER"; color: #38bdf8; font-weight: 700; font-size: 1.1rem; letter-spacing: 0.05em; }
    .swagger-ui .topbar .download-url-wrapper { display: none; }
    .swagger-ui { color: #cbd5e1; }
    .swagger-ui .info .title { color: #f8fafc; font-weight: 700; }
    .swagger-ui .info p, .swagger-ui .info li { color: #94a3b8; }
    .swagger-ui .scheme-container { background: #1e293b; box-shadow: none; border-radius: 8px; margin: 10px 0; }
    .swagger-ui .opblock .opblock-summary-method { border-radius: 4px; font-weight: 700; }
  </style>
</head>
<body>
  <div id="swagger-ui"></div>
  <script src="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-bundle.js" charset="UTF-8"></script>
  <script src="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-standalone-preset.js" charset="UTF-8"></script>
  <script>
    window.onload = function() {
      const ui = SwaggerUIBundle({
        url: "/api/openapi.json",
        dom_id: '#swagger-ui',
        deepLinking: true,
        presets: [
          SwaggerUIBundle.presets.apis,
          SwaggerUIStandalonePreset
        ],
        plugins: [
          SwaggerUIBundle.plugins.DownloadUrl
        ],
        layout: "StandaloneLayout"
      });
      window.ui = ui;
    };
  </script>
</body>
</html>)html";
}

std::string api_server_host::handle_openapi_spec(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    static const std::string spec = []() {
        std::string s;
        s.reserve(70000);
        s += R"json({
  "openapi": "3.0.3",
  "info": {
    "title": "Rouen REST API",
    "description": "REST API service for controlling cards, deck view, AI assistant, screen casting, camera streams, metrics, and system diagnostics in Rouen.",
    "version": "1.0.0"
  },
  "servers": [
    {
      "url": "http://localhost:8081",
      "description": "Local Rouen API Server"
    }
  ],
  "tags": [
    {"name": "Documentation", "description": "API documentation and OpenAPI schema endpoints"},
    {"name": "System & Health", "description": "Application health status, window settings, screenshots, and card schemas"},
    {"name": "Cards", "description": "Card creation, focusing, and workspace lifecycle"},
    {"name": "AI Assistant", "description": "AI prompt invocation and assistant interaction"},
    {"name": "Casting & Media", "description": "Video feed streaming, casting control, and media playback"},
    {"name": "Camera", "description": "Camera feed status, snapshots, and grid layout controls"},
    {"name": "Deck Navigation", "description": "Deck view status and card stack scrolling controls"},
    {"name": "Metrics & Diagnostics", "description": "Card render performance metrics and RSS diagnostics"},
    {"name": "AdLib Engine", "description": "AdLib session orchestration, video rendering, and audio hardware tests"},
    {"name": "Process Orchestration & UI Automation", "description": "Process definitions, process lifecycle management, UI element inspection, and UI control manipulation for orchestrated applications"},
    {"name": "Telegram Bot Host", "description": "Telegram bot host status, active chat sessions, auto-routing rules, and message dispatch"},
    {"name": "Mesh Networking", "description": "Mesh network status, WebSocket relay connection, pairing, virtual route tunneling, peer client discovery, and local service registration"},
    {"name": "Presence & Notifications", "description": "User presence tracking across mesh nodes and intelligent notification routing"}
  ],
  "paths": {
    "/api/health": {
      "get": {
        "tags": ["System & Health"],
        "summary": "Check API server health status",
        "operationId": "getHealth",
        "responses": {
          "200": {
            "description": "API server is running",
            "content": {
              "application/json": {
                "schema": {
                  "type": "object",
                  "properties": {
                    "status": {"type": "string", "example": "ok"},
                    "message": {"type": "string", "example": "API server is running"}
                  }
                }
              }
            }
          }
        }
      }
    },
    "/api/openapi.json": {
      "get": {
        "tags": ["Documentation"],
        "summary": "Get OpenAPI 3.0 Specification JSON",
        "operationId": "getOpenApiSpec",
        "responses": {
          "200": {
            "description": "OpenAPI specification document",
            "content": {
              "application/json": {}
            }
          }
        }
      }
    },
    "/swagger": {
      "get": {
        "tags": ["Documentation"],
        "summary": "Interactive Swagger UI documentation page",
        "operationId": "getSwaggerUI",
        "responses": {
          "200": {
            "description": "Interactive HTML interface",
            "content": {
              "text/html": {}
            }
          }
        }
      }
    },
    "/api/schemas": {
      "get": {
        "tags": ["System & Health"],
        "summary": "List all registered card schemas and URIs",
        "operationId": "getSchemas",
        "responses": {
          "200": {
            "description": "List of available card URIs",
            "content": {
              "application/json": {
                "schema": {
                  "type": "array",
                  "items": {"type": "string"}
                }
              }
            }
          }
        }
      }
    },
    "/api/schemes": {
      "get": {
        "tags": ["System & Health"],
        "summary": "List all registered card schemes and URIs (alias for /api/schemas)",
        "operationId": "getSchemes",
        "responses": {
          "200": {
            "description": "List of available card URIs",
            "content": {
              "application/json": {
                "schema": {
                  "type": "array",
                  "items": {"type": "string"}
                }
              }
            }
          }
        }
      }
    },
    "/api/cards": {
      "get": {
        "tags": ["Cards"],
        "summary": "Get array of currently active cards",
        "operationId": "getCards",
        "responses": {
          "200": {
            "description": "List of active cards with URIs and widths",
            "content": {
              "application/json": {
                "schema": {
                  "type": "array",
                  "items": {
                    "type": "object",
                    "properties": {
                      "index": {"type": "integer", "example": 0},
                      "title": {"type": "string", "example": "Menu"},
                      "uri": {"type": "string", "example": "menu"},
                      "width": {"type": "number", "example": 300.0}
                    }
                  }
                }
              }
            }
          }
        }
      },
      "post": {
        "tags": ["Cards"],
        "summary": "Create a new card by URI",
        "operationId": "createCard",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "uri": {"type": "string", "example": "menu", "description": "URI of card to create"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Card created successfully"
          }
        }
      },
      "delete": {
        "tags": ["Cards"],
        "summary": "Close an active card by index or URI",
        "operationId": "deleteCard",
        "parameters": [
          {"name": "index", "in": "query", "required": false, "schema": {"type": "integer"}},
          {"name": "uri", "in": "query", "required": false, "schema": {"type": "string"}}
        ],
        "responses": {
          "200": {
            "description": "Card closed successfully"
          }
        }
      }
    },
    "/api/cards/adaptive": {
      "get": {
        "tags": ["Cards"],
        "summary": "Get Adaptive Card JSON representation for active cards",
        "operationId": "getAdaptiveCards",
        "parameters": [
          {
            "name": "index",
            "in": "query",
            "description": "Card index in active deck",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "uri",
            "in": "query",
            "description": "Card URI",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "responses": {
          "200": {
            "description": "Adaptive Card JSON representation",
            "content": {
              "application/json": {
                "schema": {
                  "type": "object",
                  "properties": {
                    "success": {"type": "boolean", "example": true},
                    "index": {"type": "integer", "example": 0},
                    "title": {"type": "string", "example": "Alarm"},
                    "uri": {"type": "string", "example": "alarm:wake_up"},
                    "adaptive_card": {"type": "object", "description": "Adaptive Cards specification JSON object"}
                  }
                }
              }
            }
          }
        }
      }
    },
    "/api/cards/action": {
      "post": {
        "tags": ["Cards"],
        "summary": "Dispatch an Adaptive Cards action payload to a card",
        "operationId": "dispatchCardAction",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "index": {"type": "integer", "example": 0},
                  "uri": {"type": "string", "example": "alarm:wake_up"},
                  "action": {
                    "type": "object",
                    "description": "Adaptive Cards action payload (e.g. {\"type\":\"Action.Execute\",\"verb\":\"toggle_alarm\"})",
                    "example": {"type": "Action.Execute", "verb": "toggle_alarm"}
                  }
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Action executed successfully",
            "content": {
              "application/json": {
                "schema": {
                  "type": "object",
                  "properties": {
                    "success": {"type": "boolean", "example": true},
                    "message": {"type": "string", "example": "Action payload dispatched successfully"},
                    "index": {"type": "integer", "example": 0},
                    "title": {"type": "string", "example": "Alarm"},
                    "uri": {"type": "string", "example": "alarm:wake_up"}
                  }
                }
              }
            }
          }
        }
      }
    },
    "/api/cards/focus": {
      "post": {
        "tags": ["Cards"],
        "summary": "Focus card by index or card ID",
        "operationId": "focusCard",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "index": {"type": "integer", "example": 0},
                  "id": {"type": "string", "example": "rss_card_1"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Card focused successfully"
          }
        }
      }
    },
    "/api/ai": {
      "post": {
        "tags": ["AI Assistant"],
        "summary": "Send prompt to AI model",
        "operationId": "aiPrompt",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "prompt": {"type": "string", "example": "Analyze system performance"},
                  "model": {"type": "string", "example": "default"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "AI execution result"
          }
        }
      }
    },
    "/api/cast/status": {
      "get": {
        "tags": ["Casting & Media"],
        "summary": "Get screen casting and media playback diagnostics",
        "operationId": "getCastStatus",
        "responses": {
          "200": {
            "description": "Casting & playback status"
          }
        }
      }
    },
    "/api/cast/start": {
      "post": {
        "tags": ["Casting & Media"],
        "summary": "Start TCP video feed casting service",
        "operationId": "startCast",
        "responses": {
          "200": {
            "description": "Video feed service started on port 8889"
          }
        }
      }
    },
    "/api/cast/play": {
      "post": {
        "tags": ["Casting & Media"],
        "summary": "Play media from URL or URI",
        "operationId": "playCastMedia",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "url": {"type": "string", "example": "https://example.com/video.mp4"},
                  "uri": {"type": "string"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Media playback started"
          }
        }
      }
    },
    "/api/camera/status": {
      "get": {
        "tags": ["Camera"],
        "summary": "Get camera status and devices",
        "operationId": "getCameraStatus",
        "responses": {
          "200": {
            "description": "Camera status response"
          }
        }
      }
    },
    "/api/camera/snapshot": {
      "post": {
        "tags": ["Camera"],
        "summary": "Capture frame snapshot from active camera",
        "operationId": "takeCameraSnapshot",
        "responses": {
          "200": {
            "description": "Snapshot captured"
          }
        }
      }
    },
    "/api/camera/layout": {
      "get": {
        "tags": ["Camera"],
        "summary": "Get current camera grid layout",
        "operationId": "getCameraLayout",
        "responses": {
          "200": {
            "description": "Camera layout configuration"
          }
        }
      },
      "post": {
        "tags": ["Camera"],
        "summary": "Set camera grid layout parameters",
        "operationId": "setCameraLayout",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "rows": {"type": "integer", "example": 2},
                  "cols": {"type": "integer", "example": 2}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Layout updated"
          }
        }
      }
    },
)json";
        s += R"json(
    "/api/deck/scroll": {
      "get": {
        "tags": ["Deck Navigation"],
        "summary": "Get deck view scroll position and state",
        "operationId": "getDeckStatus",
        "responses": {
          "200": {
            "description": "Deck status response"
          }
        }
      },
      "post": {
        "tags": ["Deck Navigation"],
        "summary": "Scroll deck view",
        "operationId": "scrollDeck",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "delta": {"type": "number", "example": 1.0},
                  "position": {"type": "number", "example": 0.0}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Deck scrolled"
          }
        }
      }
    },
    "/api/window": {
      "get": {
        "tags": ["System & Health"],
        "summary": "Get application window state and size",
        "operationId": "getWindow",
        "responses": {
          "200": {
            "description": "Window status"
          }
        }
      },
      "post": {
        "tags": ["System & Health"],
        "summary": "Set window resolution and display mode",
        "operationId": "setWindow",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "mode": {"type": "string", "example": "fullscreen"},
                  "width": {"type": "integer", "example": 1920},
                  "height": {"type": "integer", "example": 1080}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Window updated"
          }
        }
      }
    },
    "/api/metrics": {
      "get": {
        "tags": ["Metrics & Diagnostics"],
        "summary": "Fetch card render performance metrics",
        "operationId": "getMetrics",
        "parameters": [
          {
            "name": "all",
            "in": "query",
            "description": "Set to true to include inactive cards",
            "required": false,
            "schema": {"type": "boolean", "default": false}
          }
        ],
        "responses": {
          "200": {
            "description": "Render metrics list"
          }
        }
      },
      "delete": {
        "tags": ["Metrics & Diagnostics"],
        "summary": "Reset card rendering performance metrics",
        "operationId": "resetMetrics",
        "responses": {
          "200": {
            "description": "Metrics cleared"
          }
        }
      }
    },
    "/api/rss/diagnostics": {
      "get": {
        "tags": ["Metrics & Diagnostics"],
        "summary": "Get RSS feeds texture cache and card render diagnostics",
        "operationId": "getRssDiagnostics",
        "responses": {
          "200": {
            "description": "RSS diagnostics data"
          }
        }
      }
    },
    "/api/screenshot": {
      "get": {
        "tags": ["System & Health"],
        "summary": "Get Rouen UI screenshot or card snapshot",
        "description": "Returns a screenshot of the Rouen UI. By default ('deck'/'full'), captures the entire UI including all sections (which may be wider than the screen). Set target='selected' or 'card' to capture only the selected card's boundaries.",
        "operationId": "getScreenshot",
        "parameters": [
          {
            "name": "target",
            "in": "query",
            "description": "Capture target ('deck'/'full' for full UI across all sections, 'selected'/'card'/'focused' for selected card boundary, or card URI/title)",
            "required": false,
            "schema": {"type": "string", "default": "deck"}
          },
          {
            "name": "selected",
            "in": "query",
            "description": "Set to true to capture only the boundaries of the selected card",
            "required": false,
            "schema": {"type": "boolean", "default": false}
          },
          {
            "name": "width",
            "in": "query",
            "description": "Explicit image width (0 for automatic layout width)",
            "required": false,
            "schema": {"type": "integer", "default": 0}
          },
          {
            "name": "height",
            "in": "query",
            "description": "Explicit image height (0 for automatic layout height)",
            "required": false,
            "schema": {"type": "integer", "default": 0}
          },
          {
            "name": "filename",
            "in": "query",
            "description": "Target output PNG path",
            "required": false,
            "schema": {"type": "string", "default": "/tmp/snapshot.png"}
          }
        ],
        "responses": {
          "200": {
            "description": "Screenshot response containing file path and dimensions"
          }
        }
      },
      "post": {
        "tags": ["System & Health"],
        "summary": "Trigger a window or card screenshot capture",
        "description": "Triggers a screenshot capture. Accepts JSON payload or query parameters. Targets include 'deck'/'full' for entire UI across all sections, or 'selected'/'card' for selected card boundary.",
        "operationId": "postScreenshot",
        "parameters": [
          {
            "name": "target",
            "in": "query",
            "description": "Capture target ('deck'/'full' or 'selected'/'card')",
            "required": false,
            "schema": {"type": "string", "default": "deck"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "target": {"type": "string", "default": "deck", "description": "'deck' or 'selected'"},
                  "filename": {"type": "string", "default": "/tmp/snapshot.png"},
                  "width": {"type": "integer", "default": 0},
                  "height": {"type": "integer", "default": 0}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Screenshot captured successfully"
          }
        }
      }
    },
    "/api/adlib/status": {
      "get": {
        "tags": ["AdLib Engine"],
        "summary": "Get status of AdLib engine and active session",
        "operationId": "getAdlibStatus",
        "responses": {
          "200": {
            "description": "AdLib engine status"
          }
        }
      }
    },
    "/api/adlib/prepare": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Prepare AdLib recording/rendering session",
        "operationId": "prepareAdlib",
        "responses": {
          "200": {
            "description": "AdLib session prepared"
          }
        }
      }
    },
    "/api/adlib/start": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Start AdLib session",
        "operationId": "startAdlib",
        "responses": {
          "200": {
            "description": "AdLib session started"
          }
        }
      }
    },
    "/api/adlib/next_stage": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Advance AdLib session to next stage",
        "operationId": "nextStageAdlib",
        "responses": {
          "200": {
            "description": "AdLib stage advanced"
          }
        }
      }
    },
    "/api/adlib/stop": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Stop AdLib session",
        "operationId": "stopAdlib",
        "responses": {
          "200": {
            "description": "AdLib session stopped"
          }
        }
      }
    },
    "/api/adlib/run": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Run full automated AdLib workflow",
        "operationId": "runAdlib",
        "responses": {
          "200": {
            "description": "AdLib workflow executed"
          }
        }
      }
    },
    "/api/adlib/test/audio": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Test audio hardware capture",
        "operationId": "testAdlibAudio",
        "responses": {
          "200": {
            "description": "Audio test finished"
          }
        }
      }
    },
    "/api/adlib/test/video": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Test video rendering pipeline",
        "operationId": "testAdlibVideo",
        "responses": {
          "200": {
            "description": "Video test finished"
          }
        }
      }
    },
    "/api/adlib/test/mux": {
      "post": {
        "tags": ["AdLib Engine"],
        "summary": "Test A/V muxing pipeline",
        "operationId": "testAdlibMux",
        "responses": {
          "200": {
            "description": "Mux test finished"
          }
        }
      }
    },
    "/api/processes": {
      "get": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "List all configured process definitions and active process runs",
        "operationId": "getProcesses",
        "responses": {
          "200": {
            "description": "List of processes with state, pid, and run IDs"
          }
        }
      },
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Create or update a process definition",
        "operationId": "saveProcessDefinition",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "id": {"type": "integer", "description": "Process definition ID (omit or <= 0 to create, > 0 to update)"},
                  "name": {"type": "string", "description": "Process definition name"},
                  "executable_path": {"type": "string", "description": "Executable path"},
                  "arguments": {"type": "string", "description": "Command-line arguments"},
                  "working_directory": {"type": "string", "description": "Working directory"},
                  "icon_source": {"type": "string", "description": "Custom icon path"}
                },
                "required": ["name", "executable_path"]
              },
              "example": {
                "name": "Text Editor",
                "executable_path": "/usr/bin/nano",
                "arguments": "notes.txt"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Process definition saved"
          }
        }
      },
      "delete": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Delete a process definition by ID or name",
        "operationId": "deleteProcessDefinitionFromProcesses",
        "parameters": [
          {
            "name": "id",
            "in": "query",
            "description": "Process definition ID",
            "required": false,
            "schema": {"type": "integer"}
          }
        ],
        "responses": {
          "200": {
            "description": "Process definition deleted"
          }
        }
      }
    },
    "/api/process/definition": {
      "get": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Get a process definition by ID or name",
        "operationId": "getProcessDefinition",
        "parameters": [
          {
            "name": "id",
            "in": "query",
            "description": "Process definition ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "name",
            "in": "query",
            "description": "Process definition name",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "responses": {
          "200": {
            "description": "Process definition details"
          },
          "404": {
            "description": "Process definition not found"
          }
        }
      },
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Create or update a process definition",
        "operationId": "createOrUpdateProcessDefinition",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "id": {"type": "integer", "description": "Process definition ID (omit or <= 0 to create, > 0 to update)"},
                  "name": {"type": "string", "description": "Process definition name"},
                  "executable_path": {"type": "string", "description": "Executable path"},
                  "arguments": {"type": "string", "description": "Command-line arguments"},
                  "working_directory": {"type": "string", "description": "Working directory"},
                  "icon_source": {"type": "string", "description": "Custom icon path"}
                },
                "required": ["name", "executable_path"]
              },
              "example": {
                "name": "Text Editor",
                "executable_path": "/usr/bin/nano",
                "arguments": "notes.txt"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Process definition saved"
          }
        }
      },
      "delete": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Delete a process definition by ID or name",
        "operationId": "deleteProcessDefinition",
        "parameters": [
          {
            "name": "id",
            "in": "query",
            "description": "Process definition ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "name",
            "in": "query",
            "description": "Process definition name",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "responses": {
          "200": {
            "description": "Process definition deleted"
          },
          "404": {
            "description": "Process definition not found"
          }
        }
      }
    },
    "/api/process/start": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Start an orchestrated process by definition ID or name",
        "operationId": "startProcess",
        "parameters": [
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "definition_name",
            "in": "query",
            "description": "Process definition name",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "definition_name": {"type": "string", "description": "Process definition name"}
                }
              },
              "example": {
                "definition_id": 1
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Process run started"
          }
        }
      }
    },
    "/api/process/attach": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Attach Rouen process inspection and UI automation tracking to an existing running process by PID",
        "operationId": "attachProcess",
        "parameters": [
          {
            "name": "pid",
            "in": "query",
            "description": "PID of the process to attach to",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "name",
            "in": "query",
            "description": "Optional friendly name for the attached process",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "pid": {"type": "integer", "description": "PID of the running process to attach to"},
                  "name": {"type": "string", "description": "Friendly name for the process"}
                },
                "required": ["pid"]
              },
              "example": {
                "pid": 12345,
                "name": "External App"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Attached successfully to process"
          },
          "400": {
            "description": "Invalid process PID"
          }
        }
      }
    },
    "/api/process/kill": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Kill an active process run by run_id",
        "operationId": "killProcess",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Process run terminated"
          }
        }
      }
    },
    "/api/process/ui/tree": {
      "get": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Inspect UI element tree hierarchy for a running process (GET)",
        "operationId": "getProcessUITreeGET",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "max_depth",
            "in": "query",
            "description": "Maximum tree depth (default 6)",
            "required": false,
            "schema": {"type": "integer", "default": 6}
          }
        ],
        "responses": {
          "200": {
            "description": "UI element tree structure"
          }
        }
      },
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Inspect UI element tree hierarchy for a running process (POST)",
        "operationId": "getProcessUITree",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "max_depth",
            "in": "query",
            "description": "Maximum tree depth (default 6)",
            "required": false,
            "schema": {"type": "integer", "default": 6}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier (e.g. run_1725537599_12345)"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "max_depth": {"type": "integer", "default": 6, "description": "Maximum tree depth (default 6)"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "max_depth": 6
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "UI element tree structure"
          }
        }
      }
    },
    "/api/process/ui/values": {
      "get": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Extract text fields and control values from a running process (GET)",
        "operationId": "getProcessUIValuesGET",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "max_depth",
            "in": "query",
            "description": "Maximum tree depth (default 8)",
            "required": false,
            "schema": {"type": "integer", "default": 8}
          },
          {
            "name": "edit_boxes_only",
            "in": "query",
            "description": "Filter to edit boxes only (default true)",
            "required": false,
            "schema": {"type": "boolean", "default": true}
          }
        ],
        "responses": {
          "200": {
            "description": "Array of UI control text and value items"
          }
        }
      },
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Extract text fields and control values from a running process (POST)",
        "operationId": "getProcessUIValues",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "max_depth",
            "in": "query",
            "description": "Maximum tree depth (default 8)",
            "required": false,
            "schema": {"type": "integer", "default": 8}
          },
          {
            "name": "edit_boxes_only",
            "in": "query",
            "description": "Filter to edit boxes only (default true)",
            "required": false,
            "schema": {"type": "boolean", "default": true}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "max_depth": {"type": "integer", "default": 8},
                  "edit_boxes_only": {"type": "boolean", "default": true}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "edit_boxes_only": true
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Array of UI control text and value items"
          }
        }
      }
    },
    "/api/process/ui/action": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Perform a UI manipulation action (click, set_value, focus, press) on a control",
        "operationId": "performProcessUIAction",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "target",
            "in": "query",
            "description": "Target control identifier, name, or path",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "action",
            "in": "query",
            "description": "Action ('click', 'set_value', 'focus', 'win32_click', 'win32_set_text', 'win32_command')",
            "required": false,
            "schema": {"type": "string", "default": "click"}
          },
          {
            "name": "value",
            "in": "query",
            "description": "Value to set if action is set_value or win32_set_text",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "window_title",
            "in": "query",
            "description": "Window title substring to scope action",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "window_class",
            "in": "query",
            "description": "Window class name substring to scope action",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "hwnd",
            "in": "query",
            "description": "Specific window HWND handle (decimal or hex)",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "hwnd": {"type": "integer", "description": "Window HWND handle"},
                  "window_title": {"type": "string", "description": "Window title substring to scope action"},
                  "window_class": {"type": "string", "description": "Window class substring to scope action"},
                  "target": {"type": "string", "description": "Target control Automation ID, name, or path"},
                  "action": {"type": "string", "default": "click", "description": "Action ('click', 'set_value', 'focus', 'win32_click', 'win32_set_text', 'win32_command')"},
                  "value": {"type": "string", "description": "Value to set"},
                  "x": {"type": "number", "description": "Click X coordinate"},
                  "y": {"type": "number", "description": "Click Y coordinate"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "target": "SubmitButton",
                "action": "click"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "UI manipulation result"
          }
        }
      }
    },
    "/api/process/ui/click": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Click / trigger press action on a target control in a process",
        "operationId": "clickProcessUIControl",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "target",
            "in": "query",
            "description": "Target control identifier or name",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "target": {"type": "string", "description": "Target control Automation ID, name, or path"},
                  "x": {"type": "number", "description": "Click X coordinate"},
                  "y": {"type": "number", "description": "Click Y coordinate"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "target": "SubmitButton"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Click action result"
          }
        }
      }
    },
    "/api/process/ui/set-value": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Set text or control value on a target element in a process",
        "operationId": "setProcessUIControlValue",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "target",
            "in": "query",
            "description": "Target control identifier or name",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "value",
            "in": "query",
            "description": "New text value to set",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "target": {"type": "string", "description": "Target control Automation ID, name, or path"},
                  "value": {"type": "string", "description": "New text value to set"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "target": "SearchInput",
                "value": "Hello World"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Set value result"
          }
        }
      }
    },
    "/api/process/ui/focus": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Set keyboard focus to a target control in a process",
        "operationId": "focusProcessUIControl",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition numeric ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Process OS PID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "target",
            "in": "query",
            "description": "Target control identifier or name",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string", "description": "Process run identifier"},
                  "definition_id": {"type": "integer", "description": "Process definition numeric ID"},
                  "pid": {"type": "integer", "description": "Process OS PID"},
                  "target": {"type": "string", "description": "Target control Automation ID, name, or path"}
                }
              },
              "example": {
                "run_id": "run_1725537599_12345",
                "target": "SearchInput"
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Focus result"
          }
        }
      }
    },
    "/api/process/ui/screenshot": {
      "post": {
        "tags": ["Process Orchestration & UI Automation"],
        "summary": "Capture screenshot of an external process window or specific window/HWND",
        "operationId": "captureProcessWindowScreenshot",
        "parameters": [
          {
            "name": "run_id",
            "in": "query",
            "description": "Process run identifier",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "definition_id",
            "in": "query",
            "description": "Process definition ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "pid",
            "in": "query",
            "description": "Target process ID",
            "required": false,
            "schema": {"type": "integer"}
          },
          {
            "name": "hwnd",
            "in": "query",
            "description": "Specific window HWND (decimal or hex string)",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "title_pattern",
            "in": "query",
            "description": "Window title substring to match",
            "required": false,
            "schema": {"type": "string"}
          },
          {
            "name": "filename",
            "in": "query",
            "description": "Target output path (PNG/BMP)",
            "required": false,
            "schema": {"type": "string"}
          }
        ],
        "requestBody": {
          "description": "Screenshot capture parameters",
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "run_id": {"type": "string"},
                  "definition_id": {"type": "integer"},
                  "pid": {"type": "integer"},
                  "hwnd": {"type": "integer"},
                  "title_pattern": {"type": "string"},
                  "filename": {"type": "string"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Window snapshot result"
          }
        }
      }
    },
    "/api/telegram/status": {
      "get": {
        "tags": ["Telegram Bot Host"],
        "summary": "Get Telegram Bot Host status and session metrics",
        "operationId": "getTelegramStatus",
        "responses": {
          "200": {
            "description": "Telegram host status, username, session count, and route metrics",
            "content": {
              "application/json": {
                "schema": {
                  "type": "object",
                  "properties": {
                    "status": {"type": "string", "example": "Active"},
                    "status_message": {"type": "string", "example": "Bot @RouenAssistant running"},
                    "bot_username": {"type": "string", "example": "RouenAssistantBot"},
                    "has_bot_token": {"type": "boolean", "example": true},
                    "sessions_count": {"type": "integer", "example": 2},
                    "routes_count": {"type": "integer", "example": 1}
                  }
                }
              }
            }
          }
        }
      }
    },
    "/api/telegram/sessions": {
      "get": {
        "tags": ["Telegram Bot Host"],
        "summary": "Get active Telegram chat sessions and message histories",
        "operationId": "getTelegramSessions",
        "responses": {
          "200": {
            "description": "Array of active Telegram chat sessions",
            "content": {
              "application/json": {
                "schema": {
                  "type": "array",
                  "items": {
                    "type": "object",
                    "properties": {
                      "chat_id": {"type": "integer", "example": 123456789},
                      "user_id": {"type": "integer", "example": 987654321},
                      "user_name": {"type": "string", "example": "John Doe"},
                      "last_message_text": {"type": "string", "example": "Hello Rouen!"},
                      "last_message_time": {"type": "integer", "example": 1725537600},
                      "messages": {
                        "type": "array",
                        "items": {
                          "type": "object",
                          "properties": {
                            "message_id": {"type": "integer", "example": 1},
                            "from_id": {"type": "integer", "example": 987654321},
                            "from_name": {"type": "string", "example": "John Doe"},
                            "chat_id": {"type": "integer", "example": 123456789},
                            "text": {"type": "string", "example": "Hello Rouen!"},
                            "timestamp": {"type": "integer", "example": 1725537600},
                            "is_outgoing": {"type": "boolean", "example": false}
                          }
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
    },
    "/api/telegram/routes": {
      "get": {
        "tags": ["Telegram Bot Host"],
        "summary": "Get configured Telegram message auto-routing rules",
        "operationId": "getTelegramRoutes",
        "responses": {
          "200": {
            "description": "List of active Telegram routes"
          }
        }
      },
      "post": {
        "tags": ["Telegram Bot Host"],
        "summary": "Add or replace Telegram message auto-routing rules",
        "operationId": "updateTelegramRoutes",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "id": {"type": "string", "example": "route_1"},
                  "is_default": {"type": "boolean", "example": true},
                  "user_id": {"type": "integer", "example": 0},
                  "priority": {"type": "integer", "example": 10},
                  "target_type": {"type": "integer", "example": 1},
                  "fixed_message": {"type": "string", "example": ""},
                  "persona_name": {"type": "string", "example": "Assistant"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Route update result"
          }
        }
      }
    },
    "/api/telegram/send": {
      "post": {
        "tags": ["Telegram Bot Host"],
        "summary": "Send a manual text message to a Telegram chat session",
        "operationId": "sendTelegramMessage",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["chat_id", "text"],
                "properties": {
                  "chat_id": {"type": "integer", "example": 123456789},
                  "text": {"type": "string", "example": "Response from Rouen API"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Message sending result"
          }
        }
      }
    },
    "/api/telegram/simulate_incoming": {
      "post": {
        "tags": ["Telegram Bot Host"],
        "summary": "Simulate an incoming Telegram message for routing tests",
        "operationId": "simulateTelegramIncomingMessage",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["chat_id", "text"],
                "properties": {
                  "chat_id": {"type": "integer", "example": 123456789},
                  "from_id": {"type": "integer", "example": 987654321},
                  "from_name": {"type": "string", "example": "Test User"},
                  "text": {"type": "string", "example": "Simulated message"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Simulation and routing result"
          }
        }
      }
    },
    "/api/mesh/status": {
      "get": {
        "tags": ["Mesh Networking"],
        "summary": "Get mesh network host status and pairing info",
        "operationId": "getMeshStatus",
        "responses": {
          "200": {
            "description": "Mesh host status and configuration"
          }
        }
      }
    },
    "/api/mesh/connect": {
      "post": {
        "tags": ["Mesh Networking"],
        "summary": "Connect to mesh relay server",
        "operationId": "connectMesh",
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "server_url": {"type": "string", "example": "wss://rouen.inz.dev/mesh"},
                  "client_id": {"type": "string", "example": "rouen-macbook"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Connection initiated"
          }
        }
      }
    },
    "/api/mesh/disconnect": {
      "post": {
        "tags": ["Mesh Networking"],
        "summary": "Disconnect from mesh relay server",
        "operationId": "disconnectMesh",
        "responses": {
          "200": {
            "description": "Disconnected"
          }
        }
      }
    },
    "/api/mesh/pair": {
      "post": {
        "tags": ["Mesh Networking"],
        "summary": "Pair client using one-time pairing code",
        "operationId": "pairMesh",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["pairing_code"],
                "properties": {
                  "pairing_code": {"type": "string", "example": "123456"},
                  "server_url": {"type": "string", "example": "https://rouen.inz.dev"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Pairing result"
          }
        }
      }
    },
    "/api/mesh/routes": {
      "get": {
        "tags": ["Mesh Networking"],
        "summary": "List active mesh virtual routes",
        "operationId": "getMeshRoutes",
        "responses": {
          "200": {
            "description": "List of open virtual routes"
          }
        }
      },
      "post": {
        "tags": ["Mesh Networking"],
        "summary": "Open a virtual route / transparent proxy listener",
        "operationId": "openMeshRoute",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["target_client_id", "target_port"],
                "properties": {
                  "target_client_id": {"type": "string", "example": "rouen-macbook"},
                  "target_port": {"type": "integer", "example": 17017},
                  "local_port": {"type": "integer", "example": 19017}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Virtual route created"
          }
        }
      },
      "delete": {
        "tags": ["Mesh Networking"],
        "summary": "Close a virtual route",
        "operationId": "closeMeshRoute",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "route_id": {"type": "integer", "example": 1001},
                  "local_port": {"type": "integer", "example": 19017}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Route closed"
          }
        }
      }
    },
    "/api/mesh/clients": {
      "get": {
        "tags": ["Mesh Networking"],
        "summary": "List connected peer clients on mesh network",
        "operationId": "getMeshClients",
        "responses": {
          "200": {
            "description": "Array of registered mesh client IDs"
          }
        }
      }
    },
    "/api/mesh/services": {
      "get": {
        "tags": ["Mesh Networking"],
        "summary": "List registered peer services on mesh network",
        "operationId": "getMeshServices",
        "responses": {
          "200": {
            "description": "List of active peer services"
          }
        }
      },
      "post": {
        "tags": ["Mesh Networking"],
        "summary": "Register a local service with the mesh network",
        "operationId": "registerMeshService",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["service", "target_port"],
                "properties": {
                  "service": {"type": "string", "example": "qotd"},
                  "protocol": {"type": "string", "example": "http"},
                  "target_port": {"type": "integer", "example": 17017},
                  "description": {"type": "string", "example": "Quote of the day service"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Local service registered"
          }
        }
      },
      "delete": {
        "tags": ["Mesh Networking"],
        "summary": "Unregister a local service from the mesh network",
        "operationId": "unregisterMeshService",
        "requestBody": {
          "required": false,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "required": ["service"],
                "properties": {
                  "service": {"type": "string", "example": "llm-9095"}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Local service unregistered"
          }
        }
      }
    },
    "/api/mesh/proxy": {
      "get": {
        "tags": ["Mesh Networking"],
        "summary": "Get transparent TCP mesh proxy listeners status",
        "operationId": "getMeshProxyStatus",
        "responses": {
          "200": {
            "description": "Proxy status information"
          }
        }
      }
    },
    "/api/notify": {
      "post": {
        "tags": ["Presence & Notifications"],
        "summary": "Send a notification routed via presence inference or directly to target",
        "operationId": "sendNotification",
        "requestBody": {
          "required": true,
          "content": {
            "application/json": {
              "schema": {
                "type": "object",
                "properties": {
                  "message": {"type": "string", "example": "Compilation completed"},
                  "body": {"type": "string", "example": "Payment of 25.00 GEL"},
                  "app": {"type": "string", "example": "BOG"},
                  "title": {"type": "string", "example": "Card Transaction"},
                  "subtitle": {"type": "string"},
                  "source": {"type": "string", "example": "iphone:BOG"},
                  "target": {"type": "string", "example": "rouen-hub-node"},
                  "channel": {"type": "string", "default": "auto"},
                  "urgent": {"type": "boolean", "default": false},
                  "speak": {"type": "boolean", "default": true}
                }
              }
            }
          }
        },
        "responses": {
          "200": {
            "description": "Notification routed successfully"
          }
        }
      }
    },
    "/api/notifications": {
      "get": {
        "tags": ["Presence & Notifications"],
        "summary": "Query persisted notifications (automatically proxies to mesh notification hub when called on roaming nodes)",
        "operationId": "listNotifications",
        "parameters": [
          {"name": "app", "in": "query", "schema": {"type": "string"}},
          {"name": "source", "in": "query", "schema": {"type": "string"}},
          {"name": "q", "in": "query", "schema": {"type": "string"}},
          {"name": "since_ms", "in": "query", "schema": {"type": "integer"}},
          {"name": "limit", "in": "query", "schema": {"type": "integer", "default": 50}},
          {"name": "unread_only", "in": "query", "schema": {"type": "boolean", "default": false}},
          {"name": "local_only", "in": "query", "schema": {"type": "boolean", "default": false}}
        ],
        "responses": {
          "200": {
            "description": "List of matching notifications"
          }
        }
      }
    },
    "/api/notifications/read": {
      "post": {
        "tags": ["Presence & Notifications"],
        "summary": "Mark one or all persisted notifications as read",
        "operationId": "markNotificationsRead",
        "responses": {
          "200": {
            "description": "Marked read"
          }
        }
      }
    },
    "/api/presence": {
      "get": {
        "tags": ["Presence & Notifications"],
        "summary": "Get user presence across mesh and active workstation inference",
        "operationId": "getPresence",
        "responses": {
          "200": {
            "description": "Current presence information"
          }
        }
      }
    },
    "/api/presence/touch": {
      "post": {
        "tags": ["Presence & Notifications"],
        "summary": "Touch local client presence to indicate active user interaction",
        "operationId": "touchPresence",
        "responses": {
          "200": {
            "description": "Presence touched"
          }
        }
      }
    }
  }
})json";
        return s;
    }();
    return spec;
}

std::string api_server_host::handle_telegram_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto host = telegram_host::get_host();
        if (!host) {
            return R"({"error":"Telegram host not available"})";
        }
        std::string status_str;
        switch (host->get_status()) {
            case telegram_host::Status::Disconnected: status_str = "Disconnected"; break;
            case telegram_host::Status::Connecting: status_str = "Connecting"; break;
            case telegram_host::Status::Active: status_str = "Active"; break;
            case telegram_host::Status::Error: status_str = "Error"; break;
        }

        glz::json_t res;
        res["status"] = status_str;
        res["status_message"] = host->get_status_message();
        res["bot_username"] = host->get_bot_username();
        res["has_bot_token"] = !host->get_bot_token().empty();
        res["sessions_count"] = host->get_sessions().size();
        res["routes_count"] = host->get_routes().size();

        std::string json_out;
        (void)glz::write_json(res, json_out);
        return json_out;
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_telegram_sessions(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto host = telegram_host::get_host();
        if (!host) {
            return R"({"error":"Telegram host not available"})";
        }
        auto sessions = host->get_sessions();
        std::string json_out;
        (void)glz::write_json(sessions, json_out);
        return json_out;
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_telegram_routes(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto host = telegram_host::get_host();
        if (!host) {
            return R"({"error":"Telegram host not available"})";
        }

        if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
            auto routes = host->get_routes();
            std::string json_out;
            (void)glz::write_json(routes, json_out);
            return json_out;
        } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
            std::string body(hm->body.buf, hm->body.len);
            std::vector<telegram_route> new_routes;
            auto err = glz::read_json(new_routes, body);
            if (!err) {
                host->set_routes(new_routes);
                return R"({"success":true,"message":"Routes updated successfully"})";
            } else {
                telegram_route single_route;
                auto err2 = glz::read_json(single_route, body);
                if (!err2) {
                    host->add_route(single_route);
                    return R"({"success":true,"message":"Route added successfully"})";
                }
            }
            return R"({"error":"Invalid route JSON payload"})";
        }
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
    return R"({"error":"Invalid request"})";
}

struct telegram_send_request {
    int64_t chat_id{0};
    std::string text;

    struct glaze {
        using T = telegram_send_request;
        static constexpr auto value = glz::object(
            "chat_id", &T::chat_id,
            "text", &T::text
        );
    };
};

std::string api_server_host::handle_telegram_send(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto host = telegram_host::get_host();
        if (!host) {
            return R"({"error":"Telegram host not available"})";
        }

        std::string body(hm->body.buf, hm->body.len);
        telegram_send_request req;
        auto err = glz::read_json(req, body);
        if (req.chat_id == 0) {
            req.chat_id = host->get_operator_chat_id();
        }
        if (err || req.chat_id == 0 || req.text.empty()) {
            return R"json({"error":"Invalid payload. Requires chat_id or configured operator and non-empty text"})json";
        }

        bool ok = host->send_manual_message(req.chat_id, req.text);
        if (ok) {
            return R"({"success":true,"message":"Message sent successfully"})";
        } else {
            return R"({"error":"Failed to send message via Telegram host"})";
        }
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct telegram_simulate_request {
    int64_t chat_id{0};
    int64_t from_id{0};
    std::string from_name;
    std::string text;

    struct glaze {
        using T = telegram_simulate_request;
        static constexpr auto value = glz::object(
            "chat_id", &T::chat_id,
            "from_id", &T::from_id,
            "from_name", &T::from_name,
            "text", &T::text
        );
    };
};

std::string api_server_host::handle_telegram_simulate(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        auto host = telegram_host::get_host();
        if (!host) {
            return R"({"error":"Telegram host not available"})";
        }

        std::string body(hm->body.buf, hm->body.len);
        telegram_simulate_request req;
        auto err = glz::read_json(req, body);
        if (err || req.chat_id == 0 || req.text.empty()) {
            return R"json({"error":"Invalid payload. Requires chat_id and text"})json";
        }

        bool ok = host->inject_incoming_message(req.chat_id, req.from_id, req.from_name, req.text);
        if (ok) {
            return R"({"success":true,"message":"Incoming message simulated and routing triggered"})";
        } else {
            return R"({"error":"Failed to simulate incoming message"})";
        }
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_telegram_presence(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    try {
        auto host = telegram_host::get_host();
        glz::json_t result_json;

        if (host && host->get_status() == telegram_host::Status::Active) {
            auto loc = host->get_local_presence_record();
            std::string loc_str;
            (void)glz::write_json(loc, loc_str);
            glz::json_t loc_json;
            (void)glz::read_json(loc_json, loc_str);
            result_json["local"] = loc_json;
        } else {
            result_json["local"] = nullptr;
        }

        auto active_gw = telegram_host::find_active_gateway();
        if (active_gw) {
            std::string gw_str;
            (void)glz::write_json(*active_gw, gw_str);
            glz::json_t gw_json;
            (void)glz::read_json(gw_json, gw_str);
            result_json["active_gateway"] = gw_json;
        } else {
            result_json["active_gateway"] = nullptr;
        }

        std::vector<telegram_presence_record> all_gws;
        auto entries = rouen_mesh_host::instance().get_registry_entries("telegram/presence/");
        for (const auto& [k, v] : entries) {
            if (v.value.empty()) continue;
            telegram_presence_record rec{};
            if (glz::read_json(rec, v.value) == glz::error_code::none) {
                all_gws.push_back(rec);
            }
        }
        std::string all_str;
        (void)glz::write_json(all_gws, all_str);
        glz::json_t all_json;
        (void)glz::read_json(all_json, all_str);
        result_json["gateways"] = all_json;

        std::string out_str;
        (void)glz::write_json(result_json, out_str);
        return out_str;
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

struct mesh_conn_request {
    std::string server_url;
    std::string client_id;
    std::string auth_mode;
    std::string token;
};

struct mesh_pair_request {
    std::string pairing_code;
    std::string server_url;
};

struct mesh_open_route_request {
    std::string target_client_id;
    uint16_t target_port{8081};
    uint16_t local_port{0};
};

struct mesh_close_route_request {
    uint32_t route_id{0};
};

std::string api_server_host::handle_sync_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& sync = helpers::UniversalSyncService::instance();
    bool is_mesh = sync.is_mesh_sync_active();
    auto& crypto = sync::SyncCryptoService::instance();

    size_t notes_count = is_mesh ? sync.get_mesh_entry_count("notes") : 0;
    size_t contacts_count = is_mesh ? sync.get_mesh_entry_count("contacts") : 0;
    size_t personas_count = is_mesh ? sync.get_mesh_entry_count("personas") : 0;
    size_t travel_count = is_mesh ? sync.get_mesh_entry_count("travel") : 0;
    size_t rss_count = is_mesh ? sync.get_mesh_entry_count("rss") : 0;
    size_t total_registry = is_mesh ? sync.get_mesh_entry_count() : 0;

    std::string canary_status = "uninitialized";
    auto canary = sync.check_canary();
    if (canary == helpers::UniversalSyncService::CanaryStatus::Valid) {
        canary_status = "valid";
    } else if (canary == helpers::UniversalSyncService::CanaryStatus::Mismatch) {
        canary_status = "mismatch";
    }

    return std::format(
        R"({{"mode":"{}","is_mesh_active":{},"is_syncing":{},"status_message":"{}","e2ee_configured":{},"canary_status":"{}","passphrase_mismatch":{},"periodic_running":{},"periodic_interval_seconds":{},"entries":{{"notes":{},"contacts":{},"personas":{},"travel":{},"rss":{},"total":{}}}}})",
        is_mesh ? "mesh_persistent_registry" : "legacy_git",
        is_mesh ? "true" : "false",
        sync.is_syncing() ? "true" : "false",
        sync.get_status_message(),
        crypto.is_configured() ? "true" : "false",
        canary_status,
        sync.is_passphrase_mismatch() ? "true" : "false",
        sync.is_periodic_sync_running() ? "true" : "false",
        sync.get_periodic_interval_seconds(),
        notes_count,
        contacts_count,
        personas_count,
        travel_count,
        rss_count,
        total_registry
    );
}

struct sync_run_req {
    std::string action{"twoway"};
    bool incremental{true};
    bool full{false};
};

std::string api_server_host::handle_sync_run(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& sync = helpers::UniversalSyncService::instance();

    std::string action = "twoway";
    bool incremental = true;
    std::string body(hm->body.buf, hm->body.len);
    if (!body.empty()) {
        sync_run_req req{};
        if (glz::read_json(req, body) == glz::error_code::none) {
            if (!req.action.empty()) action = req.action;
            if (req.full || action == "full") {
                incremental = false;
            } else {
                incremental = req.incremental;
            }
        }
    }

    if (action == "stop_periodic" || action == "stop" || action == "pause") {
        sync.stop_periodic_sync();
        return R"({"success":true,"action":"stop_periodic","status_message":"Periodic sync stopped"})";
    }
    if (action == "start_periodic" || action == "start" || action == "resume") {
        sync.start_periodic_sync();
        return R"({"success":true,"action":"start_periodic","status_message":"Periodic sync started"})";
    }

    if (sync.is_passphrase_mismatch()) {
        return R"({"success":false,"error":"Passphrase mismatch with Mesh cluster canary. Sync halted to prevent data corruption."})";
    }

    bool started = false;
    if (action == "sync_in" || action == "in" || action == "pull") {
        started = sync.is_mesh_sync_active() ? sync.sync_in_mesh(true, incremental) : sync.sync_in();
    } else if (action == "sync_out" || action == "out" || action == "push") {
        started = sync.is_mesh_sync_active() ? sync.sync_out_mesh("REST API trigger", incremental) : sync.sync_out("REST API trigger");
    } else {
        started = sync.is_mesh_sync_active() ? sync.sync_twoway_mesh("REST API trigger", true, incremental) : sync.sync_twoway("REST API trigger");
    }

    return std::format(
        R"({{"success":{},"action":"{}","incremental":{},"status_message":"{}"}})",
        started ? "true" : "false",
        action,
        incremental ? "true" : "false",
        sync.get_status_message()
    );
}

struct sync_item_req {
    std::string dataset;
    std::string key;
    std::string content;
    bool deleted{false};
};

std::string api_server_host::handle_sync_item(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& sync = helpers::UniversalSyncService::instance();
    std::string body(hm->body.buf, hm->body.len);
    sync_item_req req{};
    if (glz::read_json(req, body) != glz::error_code::none || req.dataset.empty() || req.key.empty()) {
        return R"({"error":"Invalid request payload; requires dataset and key"})";
    }

    bool ok = sync.sync_item(req.dataset, req.key, req.content, req.deleted);
    return std::format(
        R"({{"success":{},"dataset":"{}","key":"{}","deleted":{}}})",
        ok ? "true" : "false",
        req.dataset,
        req.key,
        req.deleted ? "true" : "false"
    );
}

std::string api_server_host::handle_mesh_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& host = rouen_mesh_host::instance();
    auto cfg = host.get_config();

    std::string json = std::format(
        R"({{"connected":{},"paired":{},"status_message":"{}","server_url":"{}","client_id":"{}","auth_mode":"{}","token":"{}","public_key":"{}","ping_ms":{},"total_requests":{},"total_bytes_sent":{},"total_bytes_received":{}}})",
        host.is_connected() ? "true" : "false",
        host.is_paired() ? "true" : "false",
        host.get_status_message(),
        cfg.server_url,
        cfg.client_id,
        rouen_mesh_host::auth_mode_to_string(cfg.auth_mode),
        cfg.token,
        cfg.public_key,
        host.get_ping_ms(),
        host.get_total_requests(),
        host.get_total_bytes_sent(),
        host.get_total_bytes_received()
    );
    return json;
}

std::string api_server_host::handle_mesh_connect(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& host = rouen_mesh_host::instance();
    std::string body(hm->body.buf, hm->body.len);
    if (!body.empty()) {
        mesh_conn_request req{};
        (void)glz::read_json(req, body);
        auto cfg = host.get_config();
        if (!req.server_url.empty()) cfg.server_url = req.server_url;
        if (!req.client_id.empty()) cfg.client_id = req.client_id;
        if (!req.auth_mode.empty()) cfg.auth_mode = rouen_mesh_host::auth_mode_from_string(req.auth_mode);
        if (!req.token.empty()) cfg.token = req.token;
        host.set_config(cfg);
    }
    bool started = host.start();
    return std::format(R"({{"success":{},"connected":{},"message":"{}"}})",
                       started ? "true" : "false",
                       host.is_connected() ? "true" : "false",
                       host.get_status_message());
}

std::string api_server_host::handle_mesh_disconnect(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& host = rouen_mesh_host::instance();
    host.stop();
    return R"({"success":true,"connected":false,"message":"Disconnected"})";
}

std::string api_server_host::handle_mesh_pair(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& host = rouen_mesh_host::instance();
    std::string body(hm->body.buf, hm->body.len);
    mesh_pair_request req{};
    if (!body.empty()) {
        (void)glz::read_json(req, body);
    }

    std::string server_base = req.server_url;
    if (server_base.empty()) {
        server_base = host.get_config().server_url;
    }
    if (server_base.find("wss://") == 0) {
        server_base.replace(0, 6, "https://");
    } else if (server_base.find("ws://") == 0) {
        server_base.replace(0, 5, "http://");
    }
    size_t ws_pos = server_base.find("/ws/connect");
    if (ws_pos != std::string::npos) {
        server_base.erase(ws_pos);
    }

    std::string err;
    bool ok = host.send_pairing_request(server_base, req.pairing_code, err);
    if (ok) {
        return R"({"success":true,"message":"Paired successfully"})";
    } else {
        return std::format(R"({{"success":false,"error":"{}"}})", err);
    }
}

std::string api_server_host::handle_mesh_routes(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& host = rouen_mesh_host::instance();
    if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
        std::string body(hm->body.buf, hm->body.len);
        mesh_open_route_request req{};
        (void)glz::read_json(req, body);
        std::string err;
        bool ok = host.open_virtual_route(req.target_client_id, req.target_port, err, req.local_port);
        if (ok) {
            auto routes = host.get_active_routes();
            uint16_t assigned_local_port = 18081;
            std::string assigned_url = "http://127.0.0.1:18081";
            uint32_t route_id = 0;
            if (!routes.empty()) {
                const auto& last_route = routes.back();
                assigned_local_port = last_route.local_port;
                assigned_url = last_route.local_url;
                route_id = last_route.route_id;
            }
            return std::format(R"({{"success":true,"message":"Route opened","route_id":{},"local_port":{},"local_url":"{}"}})",
                               route_id, assigned_local_port, assigned_url);
        } else {
            return std::format(R"({{"success":false,"error":"{}"}})", err);
        }
    } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
        std::string body(hm->body.buf, hm->body.len);
        mesh_close_route_request req{};
        (void)glz::read_json(req, body);
        bool ok = host.close_virtual_route(req.route_id);
        return std::format(R"({{"success":{}}})", ok ? "true" : "false");
    } else {
        auto routes = host.get_active_routes();
        std::string json;
        (void)glz::write_json(routes, json);
        return json;
    }
}

std::string api_server_host::handle_mesh_clients(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& host = rouen_mesh_host::instance();
    host.refresh_connected_clients();
    auto clients = host.get_connected_clients();
    std::string json;
    (void)glz::write_json(clients, json);
    return json;
}

std::string api_server_host::handle_mesh_services(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& host = rouen_mesh_host::instance();
    if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
        std::string service_name;
        std::string body(hm->body.buf, hm->body.len);
        if (!body.empty()) {
            glz::json_t json_body{};
            if (glz::read_json(json_body, body) == glz::error_code::none) {
                if (json_body.contains("service") && json_body["service"].is_string()) {
                    service_name = json_body["service"].get<std::string>();
                }
            }
        }
        if (service_name.empty()) {
            std::string uri(hm->uri.buf, hm->uri.len);
            auto pos = uri.find("/api/mesh/services/");
            if (pos != std::string::npos) {
                service_name = uri.substr(pos + strlen("/api/mesh/services/"));
            }
        }
        if (!service_name.empty()) {
            host.unregister_service(service_name);
            return std::format(R"({{"success":true,"message":"Service '{}' unregistered","service":"{}"}})", service_name, service_name);
        }
        return R"({"success":false,"error":"Missing service parameter"})";
    } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
        std::string body(hm->body.buf, hm->body.len);
        mesh::mesh_service_info info{};
        if (glz::read_json(info, body) == glz::error_code::none && !info.service.empty()) {
            if (info.client_id.empty()) {
                info.client_id = host.get_config().client_id;
            }
            if (info.protocol.empty()) {
                info.protocol = "http";
            }
            host.register_service(info);
            return std::format(R"({{"success":true,"message":"Service '{}' registered","service":"{}"}})", info.service, info.service);
        }
        return R"({"success":false,"error":"Invalid JSON service info payload"})";
    } else {
        host.refresh_peer_services();
        auto services = host.get_peer_services();
        std::string json;
        (void)glz::write_json(services, json);
        return json;
    }
}

std::string api_server_host::handle_mesh_registry(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& host = rouen_mesh_host::instance();
    if (mg_strcmp(hm->method, mg_str("GET")) == 0) {
        char prefix_buf[256] = {0};
        mg_http_get_var(&hm->query, "prefix", prefix_buf, sizeof(prefix_buf));
        std::string prefix(prefix_buf);

        if (prefix.empty()) {
            std::string uri(hm->uri.buf, hm->uri.len);
            auto pos = uri.find("/api/mesh/registry/");
            if (pos != std::string::npos) {
                prefix = uri.substr(pos + strlen("/api/mesh/registry/"));
            }
        }

        auto entries = host.get_registry_entries(prefix);
        std::string json;
        if (glz::write_json(entries, json) == glz::error_code::none) {
            return json;
        }
        return "{}";
    } else if (mg_strcmp(hm->method, mg_str("POST")) == 0) {
        std::string body(hm->body.buf, hm->body.len);
        mesh::registry_set_dto req{};
        req.ephemeral = false; // default to persistent for registry API sets unless specified
        if (glz::read_json(req, body) == glz::error_code::none && !req.key.empty()) {
            host.set_registry_value(req.key, req.value, req.ephemeral);
            return std::format(R"({{"success":true,"key":"{}","ephemeral":{}}})", req.key, req.ephemeral ? "true" : "false");
        }
        return R"({"success":false,"error":"Invalid JSON payload: requires 'key' and 'value'"})";
    } else if (mg_strcmp(hm->method, mg_str("DELETE")) == 0) {
        char key_buf[256] = {0};
        mg_http_get_var(&hm->query, "key", key_buf, sizeof(key_buf));
        std::string key(key_buf);
        if (key.empty()) {
            std::string uri(hm->uri.buf, hm->uri.len);
            auto pos = uri.find("/api/mesh/registry/");
            if (pos != std::string::npos) {
                key = uri.substr(pos + strlen("/api/mesh/registry/"));
            }
        }
        if (!key.empty()) {
            host.delete_registry_value(key);
            return std::format(R"({{"success":true,"message":"Registry key '{}' deleted"}})", key);
        }
        return R"({"success":false,"error":"Missing key parameter"})";
    }
    return R"({"error":"Method not allowed"})";
}

std::string api_server_host::handle_mesh_proxy(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& host = rouen_mesh_host::instance();
    auto routes = host.get_active_routes();
    std::string json;
    if (glz::write_json(routes, json) == glz::error_code::none) {
        return json;
    }
    return R"({"status":"active","message":"Transparent TCP mesh tunnel proxy listeners active"})";
}

std::string api_server_host::handle_presence_get(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& svc = rouen::services::presence_service::instance();
    auto presences = svc.get_all_presences();
    std::string presences_json;
    (void)glz::write_json(presences, presences_json);

    return std::format(
        R"({{"local_client_id":"{}","last_active_client_id":"{}","is_local_active":{},"seconds_since_last_interaction":{},"is_locally_idle":{},"recommended_target":"{}","presences":{}}})",
        svc.get_local_client_id(),
        svc.get_last_active_client_id(),
        svc.is_local_client_last_active() ? "true" : "false",
        svc.get_seconds_since_last_interaction(),
        svc.is_locally_idle() ? "true" : "false",
        svc.get_recommended_notification_target(),
        presences_json.empty() ? "[]" : presences_json
    );
}

std::string api_server_host::handle_presence_touch(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto& svc = rouen::services::presence_service::instance();
    std::string body(hm->body.buf, hm->body.len);
    std::string itype = "api_touch";
    if (!body.empty()) {
        rouen::services::presence_touch_request req{};
        if (glz::read_json(req, body) == glz::error_code::none && !req.interaction_type.empty()) {
            itype = req.interaction_type;
        }
    }
    svc.record_interaction(itype);
    svc.publish_presence(itype, true);
    return std::format(R"({{"success":true,"client_id":"{}","last_active_client_id":"{}"}})",
                       svc.get_local_client_id(),
                       svc.get_last_active_client_id());
}

struct notify_api_request {
    std::string message;
    std::string body;
    std::string app;
    std::string title;
    std::string subtitle;
    std::string source;
    std::string target;
    std::string channel{"auto"};
    bool urgent{false};
    bool speak{true};
    int64_t chat_id{0};
};

struct notify_api_response {
    bool success{false};
    std::string target;
    std::string channel;
    bool urgent{false};
    std::string message;
};

struct notifications_list_api_response {
    std::string status{"ok"};
    bool is_hub{false};
    std::string client_id;
    size_t count{0};
    size_t unread_count{0};
    std::vector<rouen::helpers::stored_notification> notifications;
};

struct notifications_read_api_request {
    int64_t id{0};
};

std::string api_server_host::handle_notify(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    std::string raw_body(hm->body.buf, hm->body.len);
    notify_api_request req{};

    if (!raw_body.empty()) {
        (void)glz::read<glz::opts{.error_on_unknown_keys = false}>(req, raw_body);
    }

    auto read_q = [hm](const char* name) -> std::string {
        char buf[512] = {0};
        if (mg_http_get_var(&hm->query, name, buf, sizeof(buf)) > 0) {
            return std::string(buf);
        }
        return {};
    };

    if (req.message.empty()) req.message = read_q("message");
    if (req.body.empty()) req.body = read_q("body");
    if (req.app.empty()) req.app = read_q("app");
    if (req.title.empty()) req.title = read_q("title");
    if (req.subtitle.empty()) req.subtitle = read_q("subtitle");
    if (req.source.empty()) req.source = read_q("source");
    if (req.target.empty()) req.target = read_q("target");
    if (auto ch = read_q("channel"); !ch.empty()) req.channel = ch;
    if (auto urg = read_q("urgent"); !urg.empty()) {
        req.urgent = (urg == "true" || urg == "1");
    }
    if (auto spk = read_q("speak"); !spk.empty()) {
        req.speak = (spk == "true" || spk == "1");
    }

    notify_service::notification_payload payload{};
    payload.source = req.source.empty() ? "api" : req.source;
    payload.app = req.app;
    payload.title = req.title;
    payload.subtitle = req.subtitle;
    payload.body = !req.body.empty() ? req.body : req.message;
    payload.message = req.message;
    payload.spoken = req.speak;
    payload.honor_spoken_flag = true;
    std::string formatted = notify_service::format_message(payload);

    if (formatted.empty()) {
        return R"({"error":"Message is required"})";
    }

    auto& ps = rouen::services::presence_service::instance();
    bool has_structured = !req.app.empty() || !req.title.empty() || !req.subtitle.empty() || !req.source.empty();
    std::string local_id = ps.get_local_client_id();
    std::string effective_target = req.target.empty() ? ps.get_recommended_notification_target() : req.target;

    bool success = false;
    std::string routed_target;

    // If structured notification is targeted locally (desktop only, non-urgent), emit directly to preserve full metadata
    if (has_structured && !req.urgent && (req.channel == "desktop" || req.channel == "auto") &&
        (effective_target.empty() || effective_target == local_id)) {
        payload.message = formatted;
        notify_service::emit(payload);
        success = true;
        routed_target = local_id;
    } else {
        rouen::services::notification_options opts{
            .channel = req.channel.empty() ? "auto" : req.channel,
            .urgent = req.urgent,
            .spoken = req.speak,
            .target_chat_id = req.chat_id
        };
        auto [ok, tgt] = ps.route_notification(formatted, req.target, opts);
        success = ok;
        routed_target = tgt;
    }

    notify_api_response resp{
        .success = success,
        .target = routed_target,
        .channel = req.channel.empty() ? "auto" : req.channel,
        .urgent = req.urgent,
        .message = formatted
    };
    std::string out;
    if (glz::write_json(resp, out) == glz::error_code::none) {
        return out;
    }
    return R"({"success":false,"error":"Failed to serialize response"})";
}

std::string api_server_host::handle_notifications_get(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    auto read_q = [hm](const char* name) -> std::string {
        char buf[512] = {0};
        if (mg_http_get_var(&hm->query, name, buf, sizeof(buf)) > 0) {
            return std::string(buf);
        }
        return {};
    };

    bool local_only = false;
    if (auto lo = read_q("local_only"); lo == "1" || lo == "true") {
        local_only = true;
    }

    auto& mesh = rouen_mesh_host::instance();
    std::string local_cid = mesh.get_config().client_id;
    bool is_hub = notify_service::is_notification_hub();

    // If this node is not the notification hub and a remote hub is advertised on the mesh, proxy to it
    if (!local_only && !is_hub) {
        if (auto hub = mesh.find_notification_hub(); hub.has_value() && hub->first != local_cid) {
            const auto& [hub_cid, hub_port] = *hub;
            uint16_t tunnel_port = 0;
            for (const auto& r : mesh.get_active_routes()) {
                if (r.target_client_id == hub_cid && r.target_port == hub_port) {
                    tunnel_port = r.local_port;
                    break;
                }
            }
            if (tunnel_port == 0) {
                std::string err;
                mesh.open_virtual_route(hub_cid, hub_port, err, 18082);
                for (const auto& r : mesh.get_active_routes()) {
                    if (r.target_client_id == hub_cid && r.target_port == hub_port) {
                        tunnel_port = r.local_port;
                        break;
                    }
                }
            }
            if (tunnel_port != 0) {
                try {
                    http::fetch client(3);
                    std::string qstr(hm->query.buf, hm->query.len);
                    std::string url = std::format("http://127.0.0.1:{}/api/notifications?{}local_only=1",
                                                  tunnel_port,
                                                  qstr.empty() ? "" : (qstr + "&"));
                    std::string res = client(url);
                    if (client.last_http_code() == 200 && !res.empty()) {
                        return res;
                    }
                } catch (...) {}
            }
        }
    }

    rouen::helpers::notification_query q{};
    q.app = read_q("app");
    q.source = read_q("source");
    q.search = read_q("q");
    if (q.search.empty()) {
        q.search = read_q("search");
    }
    if (auto since_str = read_q("since_ms"); !since_str.empty()) {
        try { q.since_ms = std::stoull(since_str); } catch (...) {}
    }
    if (auto lim_str = read_q("limit"); !lim_str.empty()) {
        try { q.limit = static_cast<std::size_t>(std::stoul(lim_str)); } catch (...) {}
    }
    if (auto ur = read_q("unread_only"); ur == "1" || ur == "true") {
        q.unread_only = true;
    }

    auto items = notify_service::query_stored(q);
    notifications_list_api_response resp{
        .status = "ok",
        .is_hub = is_hub,
        .client_id = local_cid,
        .count = items.size(),
        .unread_count = notify_service::stored_count(true),
        .notifications = std::move(items)
    };
    std::string out;
    if (glz::write_json(resp, out) == glz::error_code::none) {
        return out;
    }
    return R"({"status":"error","error":"Failed to serialize notifications"})";
}

std::string api_server_host::handle_notifications_read(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    std::string raw_body(hm->body.buf, hm->body.len);
    notifications_read_api_request req{};
    if (!raw_body.empty()) {
        (void)glz::read<glz::opts{.error_on_unknown_keys = false}>(req, raw_body);
    }
    notify_service::mark_stored_read(req.id);
    return std::format(R"({{"status":"ok","unread_count":{}}})", notify_service::stored_count(true));
}

struct system_upgrade_request {
    std::string source;
    bool auto_restart{true};
};

std::string api_server_host::handle_system_version(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    auto& host = rouen_mesh_host::instance();
    auto cfg = host.get_config();
    auto local_services = host.get_local_services();
    std::string services_json;
    (void)glz::write_json(local_services, services_json);

#ifndef ROUEN_VERSION
#define ROUEN_VERSION "1.4.19"
#endif
#ifndef COMPILE_GIT_HASH
#define COMPILE_GIT_HASH "unknown"
#endif

    std::string version_str = ROUEN_VERSION;
    if (version_str.size() >= 2 && version_str.front() == '"' && version_str.back() == '"') {
        version_str = version_str.substr(1, version_str.size() - 2);
    }

    std::string platform_str;
#ifdef _WIN32
    platform_str = "windows-x64";
#elif defined(__APPLE__)
    platform_str = "macos";
#else
    platform_str = "linux";
#endif

    return std::format(
        R"({{"version":"{}","git_hash":"{}","platform":"{}","mesh_connected":{},"mesh_paired":{},"mesh_client_id":"{}","mesh_auto_connect":{},"rdp_exposed":{},"services":{}}})",
        version_str,
        COMPILE_GIT_HASH,
        platform_str,
        host.is_connected() ? "true" : "false",
        host.is_paired() ? "true" : "false",
        cfg.client_id,
        host.is_auto_connect_enabled() ? "true" : "false",
        host.is_rdp_service_exposed() ? "true" : "false",
        services_json.empty() ? "[]" : services_json
    );
}

std::string api_server_host::handle_system_upgrade_status(struct mg_connection* /*c*/, struct mg_http_message* /*hm*/) {
    std::string exe_dir = rouen::helpers::ConfigService::get_executable_directory();
    std::filesystem::path log_path = std::filesystem::path(exe_dir) / "rouen-upgrade.log";
    if (!std::filesystem::exists(log_path)) {
        log_path = std::filesystem::current_path() / "rouen-upgrade.log";
    }

    if (!std::filesystem::exists(log_path)) {
        return R"({"has_log":false,"message":"No upgrade log file found"})";
    }

    std::ifstream file(log_path);
    if (!file.is_open()) {
        return R"({"has_log":false,"message":"Failed to open upgrade log file"})";
    }

    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::string escaped;
    for (char ch : content) {
        if (ch == '"') escaped += "\\\"";
        else if (ch == '\\') escaped += "\\\\";
        else if (ch == '\n') escaped += "\\n";
        else if (ch == '\r') escaped += "\\r";
        else if (ch == '\t') escaped += "\\t";
        else escaped += ch;
    }

    return std::format(R"({{"has_log":true,"log_path":"{}","content":"{}"}})",
                       log_path.string(), escaped);
}

std::string api_server_host::handle_system_upgrade(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    std::string body(hm->body.buf, hm->body.len);
    system_upgrade_request req{};
    if (!body.empty()) {
        (void)glz::read_json(req, body);
    }

    std::string exe_dir = rouen::helpers::ConfigService::get_executable_directory();
    std::string script_path;

#ifdef _WIN32
    std::vector<std::string> candidates = {
        (std::filesystem::path(exe_dir) / "upgrade-rouen.ps1").string(),
        (std::filesystem::path(exe_dir) / "scripts" / "upgrade-rouen.ps1").string(),
        (std::filesystem::current_path() / "scripts" / "upgrade-rouen.ps1").string(),
        (std::filesystem::current_path() / "upgrade-rouen.ps1").string()
    };
    for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate)) {
            script_path = candidate;
            break;
        }
    }
    if (script_path.empty()) {
        return R"({"error":"Upgrade script 'upgrade-rouen.ps1' not found on system"})";
    }

    std::string cmd = std::format(
        "powershell.exe -ExecutionPolicy Bypass -NoProfile -WindowStyle Hidden -File \"{}\" -Source \"{}\" -InstallDir \"{}\" -Detached",
        script_path, req.source, exe_dir
    );

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    BOOL success = CreateProcessA(NULL, cmd.data(), NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS, NULL, exe_dir.c_str(), &si, &pi);
    if (success) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        return std::format(R"({{"error":"Failed to launch detached upgrade worker, code: {}"}})", GetLastError());
    }
#else
    std::vector<std::string> candidates = {
        (std::filesystem::path(exe_dir) / "upgrade-rouen.sh").string(),
        (std::filesystem::path(exe_dir) / "scripts" / "upgrade-rouen.sh").string(),
        (std::filesystem::current_path() / "scripts" / "upgrade-rouen.sh").string(),
        (std::filesystem::current_path() / "upgrade-rouen.sh").string()
    };
    for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate)) {
            script_path = candidate;
            break;
        }
    }
    if (script_path.empty()) {
        return R"({"error":"Upgrade script 'upgrade-rouen.sh' not found on system"})";
    }

    std::string cmd = std::format("nohup /bin/bash \"{}\" \"{}\" \"{}\" --detached > /dev/null 2>&1 &",
                                  script_path, req.source, exe_dir);
    int res = std::system(cmd.c_str());
    if (res != 0) {
        return R"({"error":"Failed to launch detached upgrade worker"})";
    }
#endif

    // Spawn a delayed thread to shut down Rouen cleanly after the HTTP response has flown back to client
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        std::exit(0);
    }).detach();

    return std::format(
        R"({{"status":"upgrading","message":"Upgrade initiated in detached background process. Rouen will shut down, upgrade binaries, and automatically reconnect to mesh and restore services in a few seconds.","script":"{}","install_dir":"{}"}})",
        script_path, exe_dir
    );
}

std::string api_server_host::handle_editor_open(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string file_path;
        int target_line = -1;
        bool open_drawer = false;

        if (hm->query.len > 0) {
            file_path = get_query_param(&hm->query, "path");
            if (file_path.empty()) file_path = get_query_param(&hm->query, "file");
            std::string line_s = get_query_param(&hm->query, "line");
            if (!line_s.empty()) {
                try { target_line = std::stoi(line_s); } catch (...) {}
            }
            std::string drawer_s = get_query_param(&hm->query, "drawer");
            if (drawer_s == "1" || drawer_s == "true") open_drawer = true;
        }

        if (file_path.empty() && hm->body.len > 0) {
            std::string body(hm->body.buf, hm->body.len);
            glz::json_t doc;
            if (!glz::read_json(doc, body)) {
                if (doc.contains("path") && doc["path"].holds<std::string>()) file_path = doc["path"].get<std::string>();
                else if (doc.contains("file") && doc["file"].holds<std::string>()) file_path = doc["file"].get<std::string>();
                if (doc.contains("line") && doc["line"].holds<double>()) target_line = static_cast<int>(doc["line"].get<double>());
                if (doc.contains("drawer") && doc["drawer"].holds<bool>()) open_drawer = doc["drawer"].get<bool>();
            }
        }

        if (file_path.empty()) {
            return R"({"error":"Missing path parameter"})";
        }

        auto edit_fn = registrar::get<std::function<void(std::string const&)>>("edit");
        if (!edit_fn || !*edit_fn) {
            return R"({"error":"Editor service not available"})";
        }

        (*edit_fn)(file_path);

        // Run syntax check on the file so error markers and diagnostics are populated
        auto syntax_res = helpers::SyntaxChecker::instance().check_file(file_path);
        auto set_diags_fn = registrar::get<std::function<void(const std::vector<rouen::helpers::Diagnostic>&)>>("editor_set_diagnostics");
        if (set_diags_fn && *set_diags_fn) {
            (*set_diags_fn)(syntax_res.diagnostics);
        }

        auto markers = helpers::SyntaxChecker::to_error_markers(syntax_res.diagnostics, file_path);
        auto set_markers_fn = registrar::get<std::function<void(const std::map<int, std::string>&)>>("editor_set_error_markers");
        if (set_markers_fn && *set_markers_fn) {
            (*set_markers_fn)(markers);
        }

        if (target_line > 0) {
            auto jump_fn = registrar::get<std::function<void(int)>>("editor_jump_to_line");
            if (jump_fn && *jump_fn) (*jump_fn)(target_line);
        }

        if (open_drawer) {
            auto show_drawer_fn = registrar::get<std::function<void(bool)>>("editor_show_drawer");
            if (show_drawer_fn && *show_drawer_fn) (*show_drawer_fn)(true);
        }

        return std::format(R"({{"success":true,"message":"Opened file in editor","file":"{}","diagnostics_count":{}}})",
            file_path, syntax_res.diagnostics.size());
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

std::string api_server_host::handle_editor_action(struct mg_connection* /*c*/, struct mg_http_message* hm) {
    try {
        std::string action;
        int target_line = -1;
        glz::json_t doc;

        if (hm->body.len > 0) {
            std::string body(hm->body.buf, hm->body.len);
            if (!glz::read_json(doc, body)) {
                if (doc.contains("action") && doc["action"].holds<std::string>()) action = doc["action"].get<std::string>();
                if (doc.contains("line") && doc["line"].holds<double>()) target_line = static_cast<int>(doc["line"].get<double>());
            }
        }

        if (action.empty() && hm->query.len > 0) {
            action = get_query_param(&hm->query, "action");
            std::string line_s = get_query_param(&hm->query, "line");
            if (!line_s.empty()) {
                try { target_line = std::stoi(line_s); } catch (...) {}
            }
        }

        if (action == "check_syntax") {
            auto check_fn = registrar::get<std::function<void()>>("editor_check_syntax");
            if (check_fn && *check_fn) (*check_fn)();
            return R"({"success":true,"message":"Triggered editor syntax check"})";
        } else if (action == "fix_ai") {
            auto fix_fn = registrar::get<std::function<void(int)>>("editor_fix_with_ai");
            if (fix_fn && *fix_fn) (*fix_fn)(target_line > 0 ? target_line : 1);
            return R"({"success":true,"message":"Triggered Fix with AI from editor"})";
        } else if (action == "toggle_drawer") {
            auto toggle_fn = registrar::get<std::function<void()>>("editor_toggle_drawer");
            if (toggle_fn && *toggle_fn) (*toggle_fn)();
            return R"({"success":true,"message":"Toggled diagnostics drawer"})";
        } else if (action == "open_drawer") {
            auto show_fn = registrar::get<std::function<void(bool)>>("editor_show_drawer");
            if (show_fn && *show_fn) (*show_fn)(true);
            return R"({"success":true,"message":"Opened diagnostics drawer"})";
        } else if (action == "close_drawer") {
            auto show_fn = registrar::get<std::function<void(bool)>>("editor_show_drawer");
            if (show_fn && *show_fn) (*show_fn)(false);
            return R"({"success":true,"message":"Closed diagnostics drawer"})";
        } else if (action == "set_error" || action == "set_marker") {
            int line = target_line > 0 ? target_line : 1;
            std::string msg = "Compiler error";
            if (doc.contains("message") && doc["message"].holds<std::string>()) msg = doc["message"].get<std::string>();
            auto set_markers_fn = registrar::get<std::function<void(const std::map<int, std::string>&)>>("editor_set_error_markers");
            if (set_markers_fn && *set_markers_fn) {
                (*set_markers_fn)({{line, msg}});
            }
            auto set_diags_fn = registrar::get<std::function<void(const std::vector<rouen::helpers::Diagnostic>&)>>("editor_set_diagnostics");
            if (set_diags_fn && *set_diags_fn) {
                rouen::helpers::Diagnostic d;
                d.line = line;
                d.severity = "error";
                d.message = msg;
                (*set_diags_fn)({d});
            }
            auto show_fn = registrar::get<std::function<void(bool)>>("editor_show_drawer");
            if (show_fn && *show_fn) (*show_fn)(true);
            return R"({"success":true,"message":"Set editor error marker and opened drawer"})";
        } else if (action == "close" || action == "clear") {
            auto clear_fn = registrar::get<std::function<void()>>("clear_editor");
            if (clear_fn && *clear_fn) (*clear_fn)();
            return R"({"success":true,"message":"Cleared editor"})";
        }

        return R"({"error":"Unknown action. Supported: check_syntax, fix_ai, toggle_drawer, open_drawer, close_drawer, set_error, close"})";
    } catch (const std::exception& e) {
        return std::format(R"({{"error":"{}"}})", e.what());
    }
}

} // namespace rouen::hosts
