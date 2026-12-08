#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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

#ifndef _WIN32
#include <sys/signal.h>
#include <unistd.h>
#endif

// 2. Libraries used in the project, in alphabetic order
#include "config_service.hpp"
#include "hosts/rouen_mesh_host.hpp"
#include "hosts/telegram_host.hpp"
#include "media_player.hpp"
#include "universal_sync_host.hpp"

// Platform-specific includes for process status handling
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <iostream>
// Windows doesn't have POSIX process status macros, so we define simple alternatives
#define WIFEXITED(status) (true)
#define WEXITSTATUS(status) (status)
#define WIFSIGNALED(status) (false)
#define WTERMSIG(status) (0)
#define popen _popen
#define pclose _pclose
#else
#include <sys/wait.h>
#endif

// 3. All other includes
#include "cards/interface/deck.hpp"
#include "helpers/debug.hpp"
#include "helpers/notify_service.hpp"
#include "hosts/event_bus_host.hpp"
#include "helpers/platform_utils.hpp"
#include "helpers/presence_service.hpp"
#include "helpers/config_service_init.hpp" // For configuration service initialization
#include "helpers/fetch.hpp"
#include <glaze/glaze.hpp>
#include "hosts/api_server_host.hpp"
#include "hosts/plugin_host.hpp"
#include "hosts/rouen_mesh_host.hpp"
#include "hosts/video_feed_host.hpp"
#include "main_wnd.hpp"
#include "registrar.hpp"
#include <curl/curl.h>

inline void setup_windows_debug_console() {
    if constexpr (rouen::platform::is_windows) {
#if defined(_WIN32) && defined(_DEBUG)
        if (AllocConsole()) {
            freopen_s((FILE**)stdout, "CONOUT$", "w", stdout);
            freopen_s((FILE**)stderr, "CONOUT$", "w", stderr);
            freopen_s((FILE**)stdin, "CONIN$", "r", stdin);
            SetConsoleTitleW(L"Rouen Debug Console");
            std::ios::sync_with_stdio(true);
            HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
            if (hConsole != INVALID_HANDLE_VALUE) {
                SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
            }
            std::cout << "=== Rouen Debug Console Initialized ===" << '\n';
            std::cout << "Debug build - Console output enabled" << '\n';
            std::cout << "=========================================" << '\n';
        }
#endif
    }
}

inline void ensure_windows_console_attached() {
    if constexpr (rouen::platform::is_windows) {
#if defined(_WIN32)
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* fp = nullptr;
            freopen_s(&fp, "CONOUT$", "w", stdout);
            freopen_s(&fp, "CONOUT$", "w", stderr);
            freopen_s(&fp, "CONIN$", "r", stdin);
            std::ios::sync_with_stdio(true);
        }
#endif
    }
}

int main(int argc, char* argv[]) {
    (void)argc; // Suppress unused parameter warning
    (void)argv; // Suppress unused parameter warning
    
    // Initialize Windows debug console for development builds
    setup_windows_debug_console();
    // Initialize CURL globally on the main thread before starting any threads
    http::ensure_curl_global_init();
    bool cli_mode = false;
    bool daemon_mode = false;
    std::string notify_message;
    std::string explicit_target;
    bool spoken = true;
    bool show_presence = false;
    bool show_help = false;
    bool connect_mesh_on_startup = false;
    std::string mesh_server_url;
    std::string mesh_client_id;
    std::string mesh_auth_mode_str;
    std::string mesh_token_str;
    bool execute_upgrade = false;
    std::string upgrade_source;
    bool notify_telegram = false;
    bool notify_urgent = false;

    for (int i = 1; i < argc; ++i) {
        std::string_view const arg(argv[i]);
        if (arg == "--notify" || arg == "-n") {
            cli_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                notify_message = argv[++i];
            }
        } else if (arg == "--target" || arg == "-t") {
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                explicit_target = argv[++i];
            }
        } else if (arg == "--telegram") {
            notify_telegram = true;
        } else if (arg == "--urgent") {
            notify_urgent = true;
        } else if (arg == "--no-speak" || arg == "--silent") {
            spoken = false;
        } else if (arg == "--presence" || arg == "-p") {
            cli_mode = true;
            show_presence = true;
        } else if (arg == "--daemon" || arg == "-d" || arg == "--headless" || arg == "--headless-mesh") {
            daemon_mode = true;
            connect_mesh_on_startup = true;
        } else if (arg == "--help" || arg == "-h") {
            cli_mode = true;
            show_help = true;
        } else if (arg == "--upgrade" || arg == "--self-upgrade") {
            cli_mode = true;
            execute_upgrade = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                upgrade_source = argv[++i];
            }
        } else if (arg.starts_with("--upgrade=")) {
            cli_mode = true;
            execute_upgrade = true;
            upgrade_source = std::string(arg.substr(10));
        } else if (arg == "--no-initial-cards" || arg == "--no-cards") {
            deck::no_initial_cards = true;
            rouen::hosts::RSSHost::no_initial_cards = true;
        } else if (arg == "--mesh" || arg == "--connect-mesh" || arg == "--mesh-connect") {
            connect_mesh_on_startup = true;
        } else if (arg.starts_with("--mesh-server=")) {
            mesh_server_url = std::string(arg.substr(14));
            connect_mesh_on_startup = true;
        } else if (arg == "--mesh-server" && i + 1 < argc) {
            mesh_server_url = argv[++i];
            connect_mesh_on_startup = true;
        } else if (arg.starts_with("--mesh-client-id=")) {
            mesh_client_id = std::string(arg.substr(17));
        } else if (arg == "--mesh-client-id" && i + 1 < argc) {
            mesh_client_id = argv[++i];
        } else if (arg == "--mesh-unauthenticated") {
            mesh_auth_mode_str = "unauthenticated";
        } else if (arg.starts_with("--mesh-auth=")) {
            mesh_auth_mode_str = std::string(arg.substr(12));
        } else if (arg == "--mesh-auth" && i + 1 < argc) {
            mesh_auth_mode_str = argv[++i];
        } else if (arg.starts_with("--mesh-token=")) {
            mesh_token_str = std::string(arg.substr(13));
        } else if (arg == "--mesh-token" && i + 1 < argc) {
            mesh_token_str = argv[++i];
        }
    }

    if (cli_mode) {
        ensure_windows_console_attached();
        if (show_help) {
            std::cout << "Rouen - Universal AI & Dashboard Mesh\n\n"
                      << "Usage:\n"
                      << "  rouen [options]\n\n"
                      << "Headless CLI & Daemon Options:\n"
                      << "  -d, --daemon, --headless       Run as headless background service (mesh tunnel + REST API, no GUI)\n"
                      << "  -n, --notify <message>         Send a notification routed to user's active presence\n"
                      << "      --telegram                 Send notification directly to Telegram operator\n"
                      << "      --urgent                   Urgent priority (alerts locally + pushes to Telegram)\n"
                      << "  -t, --target <client_id>       Specify explicit recipient client ID (optional)\n"
                      << "      --no-speak, --silent       Send notification silently without speech\n"
                      << "  -p, --presence                 Query and display current presence across mesh\n"
                      << "      --upgrade [source]         Safely upgrade Rouen and restart mesh services\n"
                      << "  -h, --help                     Display this help message\n\n"
                      << "GUI & Mesh Options:\n"
                      << "  --mesh, --connect-mesh         Auto-connect to Rouen Mesh network on startup\n"
                      << "  --mesh-server=<URL>            Set Rouen Mesh relay server WSS URL\n"
                      << "  --mesh-client-id=<ID>          Set Rouen Mesh client node identifier\n"
                      << "  --mesh-unauthenticated         Force pure unauthenticated WS upgrade (no challenge)\n"
                      << "  --mesh-auth=<mode>             Auth mode: challenge_preferred, unauthenticated, challenge_enforced\n"
                      << "  --mesh-token=<token>           Optional pre-shared bearer token\n"
                      << "  --no-cards                     Start with an empty deck\n";
            curl_global_cleanup();
            return 0;
        }

        if (execute_upgrade) {
            std::cout << "\n=== Rouen Self-Upgrade & Service Restoration ===\n";
            std::cout << "Initiating detached safe upgrade pipeline...\n";
            rouen::helpers::ConfigServiceInitializer::initialize();
            auto config_svc = rouen::helpers::ConfigService::instance();
            config_svc->load_env_file();
            std::string exe_dir = rouen::helpers::ConfigService::get_executable_directory();
            std::string script_path;

            if constexpr (rouen::platform::is_windows) {
                std::vector<std::string> candidates = {
                    (std::filesystem::path(exe_dir) / "upgrade-rouen.ps1").string(),
                    (std::filesystem::path(exe_dir) / "scripts" / "upgrade-rouen.ps1").string(),
                    (std::filesystem::current_path() / "scripts" / "upgrade-rouen.ps1").string(),
                    (std::filesystem::current_path() / "upgrade-rouen.ps1").string()
                };
                for (const auto& c : candidates) {
                    if (std::filesystem::exists(c)) {
                        script_path = c;
                        break;
                    }
                }
                if (script_path.empty()) {
                    std::cerr << "[Rouen Upgrade] Error: upgrade-rouen.ps1 script could not be located.\n";
                    curl_global_cleanup();
                    return 1;
                }
                std::string cmd = std::format("powershell.exe -ExecutionPolicy Bypass -NoProfile -File \"{}\" -Source \"{}\" -InstallDir \"{}\"",
                                              script_path, upgrade_source, exe_dir);
                std::cout << "[Rouen Upgrade] Running upgrade script: " << script_path << "\n";
                int res = std::system(cmd.c_str());
                curl_global_cleanup();
                return res;
            } else {
                std::vector<std::string> candidates = {
                    (std::filesystem::path(exe_dir) / "upgrade-rouen.sh").string(),
                    (std::filesystem::path(exe_dir) / "scripts" / "upgrade-rouen.sh").string(),
                    (std::filesystem::current_path() / "scripts" / "upgrade-rouen.sh").string(),
                    (std::filesystem::current_path() / "upgrade-rouen.sh").string()
                };
                for (const auto& c : candidates) {
                    if (std::filesystem::exists(c)) {
                        script_path = c;
                        break;
                    }
                }
                if (script_path.empty()) {
                    std::cerr << "[Rouen Upgrade] Error: upgrade-rouen.sh script could not be located.\n";
                    curl_global_cleanup();
                    return 1;
                }
                std::string cmd = std::format("/bin/bash \"{}\" \"{}\" \"{}\"", script_path, upgrade_source, exe_dir);
                std::cout << "[Rouen Upgrade] Running upgrade script: " << script_path << "\n";
                int res = std::system(cmd.c_str());
                curl_global_cleanup();
                return res;
            }
        }

        if (notify_message.empty() && !show_presence) {
            std::cerr << "Error: --notify / -n requires a message argument.\n"
                      << "Usage: rouen --notify \"Your message here\"\n";
            curl_global_cleanup();
            return 1;
        }

        // 1. Fast path: check if local Rouen GUI instance is running on port 8081
        bool local_api_available = false;
        try {
            http::fetch api_check(1);
            std::string health = api_check("http://127.0.0.1:8081/api/health");
            if (api_check.last_http_code() == 200 && health.find("\"ok\"") != std::string::npos) {
                local_api_available = true;
            }
        } catch (...) {
            local_api_available = false;
        }

        if (local_api_available) {
            http::fetch api_client(3);
            if (show_presence) {
                try {
                    std::string pres_json = api_client("http://127.0.0.1:8081/api/presence");
                    glz::json_t doc;
                    if (glz::read_json(doc, pres_json) == glz::error_code::none) {
                        std::string rec_target;
                        if (doc.contains("recommended_target") && doc["recommended_target"].is_string()) {
                            rec_target = doc["recommended_target"].get<std::string>();
                        }
                        std::cout << "\n=== Rouen Mesh Presence ===\n";
                        std::cout << "Recommended Target: " << (rec_target.empty() ? "(none / local)" : rec_target) << "\n\n";
                        std::cout << std::format("{:<28} {:<12} {:<10} {:<16} {:<24}\n", "CLIENT ID", "USER", "PLATFORM", "STATUS", "LAST ACTIVE");
                        std::cout << std::string(90, '-') << "\n";
                        if (doc.contains("presences") && doc["presences"].is_array()) {
                            for (const auto& p : doc["presences"].get<std::vector<glz::json_t>>()) {
                                std::cout << std::format("{:<28} {:<12} {:<10} {:<16} {:<24}\n",
                                    p.contains("client_id") ? p["client_id"].get<std::string>() : "",
                                    p.contains("user") ? p["user"].get<std::string>() : "",
                                    p.contains("platform") ? p["platform"].get<std::string>() : "",
                                    p.contains("status") ? p["status"].get<std::string>() : "",
                                    p.contains("last_active_iso") ? p["last_active_iso"].get<std::string>() : "");
                            }
                        }
                        std::cout << "\n";
                        curl_global_cleanup();
                        return 0;
                    }
                } catch (const std::exception& e) {
                    std::cerr << "[Rouen CLI] Local API presence query error: " << e.what() << "\n";
                }
            } else if (!notify_message.empty()) {
                try {
                    glz::json_t req;
                    req["message"] = notify_message;
                    if (!explicit_target.empty()) {
                        req["target"] = explicit_target;
                    }
                    req["speak"] = spoken;
                    req["channel"] = notify_telegram ? "telegram" : "auto";
                    req["urgent"] = notify_urgent;
                    std::string req_json;
                    (void)glz::write_json(req, req_json);

                    std::string res = api_client.post("http://127.0.0.1:8081/api/notify", req_json, {"Content-Type: application/json"});
                    if (api_client.last_http_code() == 200) {
                        std::cout << "[Rouen CLI] Notification successfully sent to running Rouen instance.\n";
                        curl_global_cleanup();
                        return 0;
                    }
                } catch (const std::exception& e) {
                    std::cerr << "[Rouen CLI] Local API notify error: " << e.what() << ", attempting fallback...\n";
                }
            }
        }

        rouen::helpers::ConfigServiceInitializer::initialize();
        auto config_service = rouen::helpers::ConfigService::instance();
        config_service->load_env_file();

        auto& mesh = rouen::hosts::rouen_mesh_host::instance();
        mesh.initialize();
        auto mesh_cfg = mesh.get_config();
        rouen::services::presence_service::instance().set_headless(true);
        mg_log_set(MG_LL_NONE);
        mesh.start();

        std::cout << "[Rouen CLI] Connecting to Rouen Mesh..." << std::flush;
        auto start_wait = std::chrono::steady_clock::now();
        bool connected = false;
        while (std::chrono::steady_clock::now() - start_wait < std::chrono::milliseconds(5000)) {
            if (mesh.is_connected()) {
                connected = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        if (connected) {
            std::cout << " connected (" << mesh.get_status_message() << ").\n";
            mesh.refresh_registry();
            mesh.refresh_connected_clients();
            auto reg_wait = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - reg_wait < std::chrono::milliseconds(1500)) {
                auto entries = mesh.get_registry_entries("presence/");
                if (!entries.empty()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            std::cout << " offline (mesh server unavailable).\n";
        }

        if (show_presence) {
            auto& ps = rouen::services::presence_service::instance();
            auto presences = ps.get_all_presences();
            std::string rec_target = ps.get_recommended_notification_target();
            std::cout << "\n=== Rouen Mesh Presence ===\n";
            std::cout << "Recommended Notification Target: " << (rec_target.empty() ? "(none / local)" : rec_target) << "\n\n";
            std::cout << std::format("{:<28} {:<12} {:<10} {:<16} {:<24}\n", "CLIENT ID", "USER", "PLATFORM", "STATUS", "LAST ACTIVE");
            std::cout << std::string(90, '-') << "\n";
            for (const auto& p : presences) {
                std::cout << std::format("{:<28} {:<12} {:<10} {:<16} {:<24}\n",
                                         p.client_id, p.user, p.platform, p.status, p.last_active_iso);
            }
            std::cout << "\n";
            mesh.stop();
            curl_global_cleanup();
            return 0;
        }

        // Route notification
        auto& ps = rouen::services::presence_service::instance();
        rouen::services::notification_options opts{
            .channel = notify_telegram ? "telegram" : "auto",
            .urgent = notify_urgent,
            .spoken = spoken
        };

        std::cout << std::format("[Rouen CLI] Routing notification (channel: {}, urgent: {}, spoken: {})...\n",
                                 opts.channel, opts.urgent ? "yes" : "no", spoken ? "yes" : "no");
        auto [sent, routed_to] = ps.route_notification(notify_message, explicit_target, opts);
        if (sent) {
            std::cout << std::format("[Rouen CLI] Successfully delivered notification to '{}'.\n", routed_to);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        } else {
            std::cerr << std::format("[Rouen CLI] Notification routing returned: '{}'.\n", routed_to);
        }

        mesh.stop();
        curl_global_cleanup();
        return 0;
    }

    if (daemon_mode) {
        ensure_windows_console_attached();
        std::cout << "[Rouen Daemon] Starting in headless background mode...\n";

        // Initialize notify service & event bus bridge
        (void)rouen::hosts::event_bus_host::instance();
        notify_service const notify;

        // Initialize configuration service & load .env
        rouen::helpers::ConfigServiceInitializer::initialize();
        auto config_service = rouen::helpers::ConfigService::instance();
        config_service->load_env_file();

        // Mark presence as headless and register
        rouen::services::presence_service::instance().set_headless(true);
        rouen::services::presence_service::instance().start();
        registrar::add<rouen::services::presence_service>("presence_service",
            std::shared_ptr<rouen::services::presence_service>(&rouen::services::presence_service::instance(), [](auto*){}));

        // Load dynamic plugins and instantiate headless card deck
        rouen::hosts::plugin_host::instance().load_all_plugins();
        deck daemon_deck{nullptr};

        // Start embedded REST API server
        auto api_server = std::make_unique<rouen::hosts::api_server_host>();
        if (api_server->initialize()) {
            uint16_t api_port = 8081;
            std::string api_addr = std::format("http://127.0.0.1:{}", api_port);
            if (api_server->start(api_addr)) {
                std::cout << "[Rouen Daemon] Embedded REST API listening on " << api_addr << '\n';
            } else {
                std::cerr << "[Rouen Daemon] Failed to start REST API on " << api_addr << '\n';
            }
        }

        // Start Rouen Mesh Host
        auto& mesh_host = rouen::hosts::rouen_mesh_host::instance();
        mesh_host.initialize();
        auto cfg = mesh_host.get_config();
        if (!mesh_server_url.empty()) {
            cfg.server_url = mesh_server_url;
        }
        if (!mesh_client_id.empty()) {
            cfg.client_id = mesh_client_id;
        }
        if (!mesh_auth_mode_str.empty()) {
            cfg.auth_mode = rouen::hosts::rouen_mesh_host::auth_mode_from_string(mesh_auth_mode_str);
        }
        if (!mesh_token_str.empty()) {
            cfg.token = mesh_token_str;
        }
        mesh_host.set_config(cfg);

        if (mesh_host.start()) {
            std::cout << "[Rouen Daemon] Mesh host started successfully (" << cfg.client_id << " -> " << cfg.server_url << ")\n";
        } else {
            std::cerr << "[Rouen Daemon] Failed to start Mesh host\n";
        }

        // Start Telegram Host (background polling and mesh presence)
        auto telegram_host = rouen::hosts::telegram_host::get_host();
        if (telegram_host && !telegram_host->get_bot_token().empty()) {
            std::cout << "[Rouen Daemon] Telegram host initialized with token\n";
        }

        // Start periodic Mesh Universal Sync in daemon mode
        if (rouen::helpers::UniversalSyncService::instance().is_mesh_sync_active()) {
            std::string interval_str = config_service->get_env("ROUEN_SYNC_PERIODIC_INTERVAL_SEC");
            uint32_t interval_sec = 300;
            if (!interval_str.empty()) {
                try { interval_sec = static_cast<uint32_t>(std::stoul(interval_str)); } catch (...) {}
            }
            if (config_service->get_env("ROUEN_SYNC_PERIODIC_ENABLED") != "0") {
                std::cout << "[Rouen Daemon] Starting periodic background Mesh sync (" << interval_sec << "s interval)...\n";
                rouen::helpers::UniversalSyncService::instance().start_periodic_sync(interval_sec);
            }
        }

        // Setup termination signal handling
        static std::atomic<bool> s_daemon_running{true};
        auto signal_handler = [](int) {
            std::cout << "\n[Rouen Daemon] Termination signal received, shutting down...\n";
            s_daemon_running.store(false);
        };
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
#ifdef _WIN32
        SetConsoleCtrlHandler([](DWORD ctrl_type) -> BOOL {
            if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || 
                ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) {
                std::cout << "\n[Rouen Daemon] Windows control event " << ctrl_type << " received, shutting down...\n";
                s_daemon_running.store(false);
                return TRUE;
            }
            return FALSE;
        }, TRUE);
#endif

        std::cout << "[Rouen Daemon] Running 24/7 background worker. Press Ctrl+C or send SIGTERM to stop.\n";

        while (s_daemon_running.load()) {
            daemon_deck.tick_headless();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        rouen::helpers::UniversalSyncService::instance().stop_periodic_sync();

        if (telegram_host) {
            std::cout << "[Rouen Daemon] Stopping telegram host presence...\n";
            telegram_host->unpublish_telegram_presence();
        }

        std::cout << "[Rouen Daemon] Stopping mesh host...\n";
        mesh_host.stop();

        std::cout << "[Rouen Daemon] Stopping REST API...\n";
        api_server->stop();

        std::cout << "[Rouen Daemon] Stopping presence service...\n";
        rouen::services::presence_service::instance().stop();

        std::cout << "[Rouen Daemon] Shutdown complete.\n";
        curl_global_cleanup();
        return 0;
    }

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    try {
    // Debug: Print working directory at startup
    std::cout << "[DEBUG] Application starting from: " << std::filesystem::current_path() << '\n';
    std::cout << "[DEBUG] .env file should be at: " << std::filesystem::current_path() / ".env" << '\n';
    std::cout << "[DEBUG] .env file exists: " << (std::filesystem::exists(std::filesystem::current_path() / ".env") ? "YES" : "NO") << '\n';
    
    // Initialize the configuration service first and load .env file
    rouen::helpers::ConfigServiceInitializer::initialize();
    auto config_service = rouen::helpers::ConfigService::instance();
    config_service->load_env_file();
    std::cout << "[DEBUG] Forced reload of .env file completed" << '\n';

    (void)rouen::hosts::event_bus_host::instance();
    notify_service const notify; // Initialize the notify service
    
    // Initialize the presence service and register in service registrar
    rouen::services::presence_service::instance().start();
    registrar::add<rouen::services::presence_service>("presence_service",
        std::shared_ptr<rouen::services::presence_service>(&rouen::services::presence_service::instance(), [](auto*){}));
    
    // Auto-connect to Rouen Mesh if requested via CLI flags or enabled in configuration
    bool const auto_connect_mesh = connect_mesh_on_startup ||
        (config_service->get_env("ROUEN_MESH_AUTO_CONNECT") == "1") ||
        (config_service->get_env("ROUEN_MESH_AUTO_CONNECT") == "true") ||
        (config_service->get_env("ROUEN_MESH_PAIRED") == "1");

    if (auto_connect_mesh) {
        std::cout << "[INFO] Connecting to Rouen Mesh network...\n";
        auto& mesh_host = rouen::hosts::rouen_mesh_host::instance();
        mesh_host.initialize();
        auto cfg = mesh_host.get_config();
        if (!mesh_server_url.empty()) {
            cfg.server_url = mesh_server_url;
        }
        if (!mesh_client_id.empty()) {
            cfg.client_id = mesh_client_id;
        }
        if (!mesh_auth_mode_str.empty()) {
            cfg.auth_mode = rouen::hosts::rouen_mesh_host::auth_mode_from_string(mesh_auth_mode_str);
        }
        if (!mesh_token_str.empty()) {
            cfg.token = mesh_token_str;
        }
        mesh_host.set_config(cfg);
        if (mesh_host.start()) {
            std::cout << "[INFO] Rouen Mesh host started successfully.\n";
        } else {
            std::cerr << "[WARN] Failed to start Rouen Mesh host.\n";
        }
    }
    
    // Initialize Telegram Host (starts background polling & mesh presence)
    auto telegram_host = rouen::hosts::telegram_host::get_host();
    
    // Register the run_command function - non-blocking with incremental output
    registrar::add<std::function<void(std::string const&, std::shared_ptr<std::function<void(std::string)>>)>>(
        "run_command", 
        std::make_shared<std::function<void(std::string const&, std::shared_ptr<std::function<void(std::string)>>)>>(
            [](std::string const& cmd, std::shared_ptr<std::function<void(std::string)>> const& callback) {
                // Launch the command in a background thread to avoid freezing the UI
                std::thread([cmd, callback]() noexcept { // NOLINT(bugprone-exception-escape)
                    try {
                        // Create a pipe to the command
                        FILE* pipe = popen(cmd.c_str(), "r"); // NOLINT(cert-env33-c)
                        if (!pipe) {
                            if (callback) {
                                (*callback)("Error: Failed to execute command");
                            }
                            return;
                        }
                        
                        // Buffer for reading output
                        std::array<char, 128> buffer;
                        std::string current_output;
                        bool has_output = false;
                        
                        // Read output incrementally
                        while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
                            has_output = true;
                            current_output += buffer.data();
                            
                            // Send the current output to the callback
                            if (callback) {
                                (*callback)(current_output);
                            }
                        }
                        
                        // Get the exit status of the command
                        int status = pclose(pipe);
                        
                        // If there was no output but the command completed, provide a default message
                        if (!has_output) {
                            if (WIFEXITED(status)) {
                                int exit_status = WEXITSTATUS(status);
                                if (exit_status == 0) {
                                    current_output = "Command completed successfully with no output.";
                                } else {
                                    current_output = std::format("Command failed with exit code: {}", exit_status);
                                }
                            } else {
                                current_output = "Command terminated abnormally.";
                            }
                            
                            // Send the final status message to the callback
                            if (callback) {
                                (*callback)(current_output);
                            }
                        } else {
                            // For commands with output, append the exit status
                            std::string status_message;
                            if (WIFEXITED(status)) {
                                int exit_status = WEXITSTATUS(status);
                                status_message = std::format("\n\nProcess exited with code: {}", exit_status);
                            } else if (WIFSIGNALED(status)) {
                                int term_signal = WTERMSIG(status);
                                status_message = std::format("\n\nProcess terminated by signal: {}", term_signal);
                            } else {
                                status_message = "\n\nProcess completed.";
                            }
                            
                            current_output += status_message;
                            
                            // Send the final output with status to the callback
                            if (callback) {
                                (*callback)(current_output);
                            }
                        }
                        
                        // Add a small marker to indicate process completion
                        if (callback) {
                            // Send a specially marked message that the card can detect to know the process is definitely complete
                            (*callback)(current_output + "\n<PROCESS_COMPLETED>");
                        }
                    } catch (std::exception const& e) {
                        std::cerr << "[ERROR] Exception in run_command thread: " << e.what() << '\n';
                    } catch (...) {
                        std::cerr << "[ERROR] Unknown exception in run_command thread\n";
                    }
                }).detach(); // Detach the thread so it runs independently
            }
        )
    );
    
    // Run startup synchronization if enabled (enabled by default in Mesh mode)
    bool const is_mesh_sync = rouen::helpers::UniversalSyncService::instance().is_mesh_sync_active();
    bool const auto_startup = is_mesh_sync
        ? (config_service->get_env("ROUEN_SYNC_AUTO_ON_STARTUP") != "0")
        : (config_service->get_env("ROUEN_SYNC_AUTO_ON_STARTUP") == "1");

    if (auto_startup) {
        std::cout << "[INFO] Auto-sync on startup is enabled. Running Sync In...\n";
        rouen::helpers::UniversalSyncService::instance().sync_in();
    }

    // Start periodic background synchronization in Mesh mode (default: 300s / 5 minutes)
    if (is_mesh_sync) {
        std::string interval_str = config_service->get_env("ROUEN_SYNC_PERIODIC_INTERVAL_SEC");
        uint32_t interval_sec = 300;
        if (!interval_str.empty()) {
            try { interval_sec = static_cast<uint32_t>(std::stoul(interval_str)); } catch (...) {}
        }
        if (config_service->get_env("ROUEN_SYNC_PERIODIC_ENABLED") != "0") {
            std::cout << "[INFO] Starting periodic background Mesh sync (" << interval_sec << "s interval)...\n";
            rouen::helpers::UniversalSyncService::instance().start_periodic_sync(interval_sec);
        }
    }
    
    // Get the video feed host instance (do not auto-start)
    auto video_feed = rouen::hosts::VideoFeedHost::get_host();
    
    // Create and initialize the main window
    std::cout << "Creating main window..." << '\n';
    main_wnd window;
    std::cout << "Initializing main window..." << '\n';
    if (!window.initialize()) {
        std::cout << "Failed to initialize window!" << '\n';
        SYS_ERROR("Failed to initialize window");
        return -1;
    }
    std::cout << "Main window initialized successfully, starting main loop..." << '\n';

    // Load plugins now that the ImGui context exists, but before the
    // deck (created at the top of window.run()) recreates any cards
    // persisted from a previous session - a persisted plugin card's
    // schema must already be registered by then.
    rouen::hosts::plugin_host::instance().load_all_plugins();

    // Run the main loop
    window.run();

    // Stop periodic sync worker before application teardown
    rouen::helpers::UniversalSyncService::instance().stop_periodic_sync();

    // Stop presence service
    rouen::services::presence_service::instance().stop();

    if (telegram_host) {
        telegram_host->unpublish_telegram_presence();
    }

    // Stop all media players and video feed host
    media_player::shutdown();
    video_feed->stop();

    // Run shutdown synchronization if enabled (enabled by default in Mesh mode)
    bool const auto_shutdown = is_mesh_sync
        ? (config_service->get_env("ROUEN_SYNC_AUTO_ON_SHUTDOWN") != "0")
        : (config_service->get_env("ROUEN_SYNC_AUTO_ON_SHUTDOWN") == "1");

    if (auto_shutdown) {
        std::cout << "[INFO] Auto-sync on shutdown is enabled. Running Two-Way Sync...\n";
        rouen::helpers::UniversalSyncService::instance().sync_twoway("Auto-sync shutdown update", false);
    }

    } catch (const std::exception& e) {
        std::cerr << "Fatal exception: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Unknown fatal exception occurred\n";
        return 1;
    }

    curl_global_cleanup();
    return 0;
}

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;
    return main(__argc, __argv);
}
#endif
