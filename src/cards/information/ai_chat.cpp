#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <future>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeinfo>

#include "../../helpers/glaze_include.hpp"
#include <imgui.h>

#include "ai_chat.hpp"

#include "../../helpers/color_utils.hpp"
#include "../../helpers/cppgpt.hpp"
#include "../../helpers/fetch.hpp"
#include "../../helpers/markdown_renderer.hpp"
#include "../../helpers/platform_utils.hpp"
#include "../../helpers/string_helper.hpp"
#include "../../helpers/notify_service.hpp"
#include "../../helpers/persona_manager.hpp"
#include "../../helpers/context_compactor.hpp"
#include "../../helpers/workspace_rules.hpp"
#include "../../helpers/debug.hpp"
#include "../../fonts.hpp"
#include "../../registrar.hpp"
#include "../../../external/IconsMaterialDesign.h"
#include "../../hosts/dictation_host.hpp"
#include "llm_host.hpp"
#include "mcp_host.hpp"
#include <memory>
#include <mutex>
#include <utility>
#include <variant>
#include <cstring>
#include <algorithm>
#include <sstream>
#include <iostream>
#include <chrono>
#include <vector>

namespace rouen::cards {
    namespace {

    std::string sanitize_persona_name_for_tool(const std::string& name) {
        std::string sanitized = "call_persona_";
        for (char const c : name) {
            if (std::isalnum(static_cast<unsigned char>(c))) {
                sanitized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            } else {
                sanitized.push_back('_');
            }
        }
        std::string clean;
        for (char const c : sanitized) {
            if (c == '_' && !clean.empty() && clean.back() == '_') {
                continue;
            }
            clean.push_back(c);
        }
        return clean;
    }

    std::string summarize_tool_args([[maybe_unused]] const std::string& func_name, const std::string& args_json) {
        if (args_json.empty() || args_json == "{}") return "";
        try {
            glz::json_t doc;
            if (!glz::read_json(doc, args_json)) {
                for (const char* key : {"target_test", "file_path", "path", "target", "query", "command", "status", "message"}) {
                    if (doc.contains(key) && doc[key].holds<std::string>()) {
                        std::string val = doc[key].get<std::string>();
                        if (val.size() > 40) {
                            val = val.substr(0, 37) + "...";
                        }
                        return val;
                    }
                }
            }
        } catch (...) {}
        if (args_json.size() > 30) {
            return args_json.substr(0, 27) + "...";
        }
        return args_json;
    }

    const helpers::Persona* find_persona_by_sanitized_name(const std::string& sanitized_name) {
        const auto& personas = helpers::PersonaManager::instance().get_personas();
        for (const auto& p : personas) {
            if (sanitize_persona_name_for_tool(p.name) == sanitized_name) {
                return &p;
            }
        }
        return nullptr;
    }

    std::string get_modular_mcp_instructions(const std::vector<std::string>& allowed_mcps) {
        std::string instr;
        auto has_mcp = [&](const std::string& name) {
            if (name == "persona") {
                return std::find(allowed_mcps.begin(), allowed_mcps.end(), "persona") != allowed_mcps.end() ||
                       std::find(allowed_mcps.begin(), allowed_mcps.end(), "deck") != allowed_mcps.end();
            }
            if (name == "adaptive_card" || name == "deck") {
                return std::find(allowed_mcps.begin(), allowed_mcps.end(), "deck") != allowed_mcps.end() ||
                       std::find(allowed_mcps.begin(), allowed_mcps.end(), "adaptive_card") != allowed_mcps.end();
            }
            if (name == "contacts" || name == "directory") {
                return std::find(allowed_mcps.begin(), allowed_mcps.end(), "contacts") != allowed_mcps.end() ||
                       std::find(allowed_mcps.begin(), allowed_mcps.end(), "directory") != allowed_mcps.end();
            }
            if (name == "mesh") {
                return std::find(allowed_mcps.begin(), allowed_mcps.end(), "mesh") != allowed_mcps.end() ||
                       std::find(allowed_mcps.begin(), allowed_mcps.end(), "deck") != allowed_mcps.end() ||
                       std::find(allowed_mcps.begin(), allowed_mcps.end(), "system") != allowed_mcps.end();
            }
            return std::find(allowed_mcps.begin(), allowed_mcps.end(), name) != allowed_mcps.end();
        };

        if (has_mcp("persona")) {
            instr += "\nPERSONA RECONFIGURATION & MANAGEMENT INSTRUCTIONS:\n"
                     "You have access to tools that can inspect, reconfigure, create, and manage AI personas in Rouen on demand:\n"
                     "- `list_personas`: List all available personas, their active status, allowed tools, system prompts, and parameters.\n"
                     "- `get_active_persona`: Retrieve the full configuration of the currently active persona.\n"
                     "- `enable_persona`: Switch the active persona in Rouen by name or 0-based index.\n"
                     "- `create_persona`: Create a new AI persona on demand with a custom role, system prompt, allowed MCP tools, delegation targets, and execution parameters.\n"
                     "- `update_persona`: Reconfigure an existing persona on demand (update prompt, allowed tools, delegation targets, temperature, thinking level, token or iteration limits).\n"
                     "- `delete_persona`: Safely remove a custom or obsolete persona (core personas like 'Rouen Assistant' are protected).\n"
                     "When asked to reconfigure, tune, adjust, or create personas, invoke these tools directly and confirm the updated settings.\n";
        }
        if (has_mcp("terminal")) {
            instr += "\nTERMINAL INSTRUCTIONS:\nYou have access to tools that can run local commands (e.g. bash commands). If the user asks you to check repository status, files, find the current date/time, or execute any shell command (including curl), use the provided `run_local_command` tool to execute them instead of giving them instructions on how to run it themselves.\n";
        }
        if (has_mcp("deck") || has_mcp("adaptive_card")) {
            instr += "\nDECK & ADAPTIVE CARD INSTRUCTIONS:\nWhen users ask you to 'open', 'show', 'create', 'design', 'query', or 'display' something, use the appropriate tool:\n- To create and present interactive, structured Adaptive Cards (such as flight passes, invoices, user profiles, status dashboards, forms, polls, or rich UI components), call `create_adaptive_card`. Provide a descriptive `title` and a valid Adaptive Card JSON structure for `card_json` (plus optional `context_json`).\n- To create a dynamic, live, or process-driven card from a local script or executable, use the Adaptive Process feature. Write a local shell script (zsh on macOS/Linux, PowerShell on Windows) that prints single-line compact Adaptive Card JSON documents to stdout (and optionally reads Action.Submit JSON payloads from stdin). Then open the card on the deck using `create_adaptive_process_card` (or `create_card` with URI `adaptive-process:<command line>`).\n- To inspect or query any currently open Adaptive Card or live Adaptive Process Card on the deck, call `get_active_card_adaptive` (optionally passing `index` or `uri` prefix such as `\"adaptive-process:\"`).\n- To interact with a running Adaptive Process Card (e.g. apply filters, paginate, refresh, or inspect an item), call `execute_card_action` with `index` or `uri` and the `action` JSON object/string (e.g. `{\"verb\":\"apply_filters\",\"data\":{...}}`). `execute_card_action` automatically waits up to `wait_ms` (default 5000 ms) for the process's next stdout card update and returns the fresh `adaptive_card` JSON directly.\n- To visualize numerical data or category comparisons, call `create_number_series_card`.\n- To open standard built-in cards, call `create_card` (e.g. 'pomodoro', 'terminal', 'git', 'calendar').\n- To inspect or change the visual appearance or color scheme of Rouen (e.g. Amber, Dark, Light, Cyberpunk, Nord), call `list_themes` or `select_theme`.\nCRITICAL INSTRUCTIONS ON DATA RETRIEVAL AND VISUALIZATION:\n1. If the user asks you to build, show, or create a card using data that can be retrieved via other tools (such as weather forecasts, git metrics, calendar events, or notes), you MUST follow a two-step process:\n- Step 1: Call the appropriate retrieval tool first to obtain real data.\n- Step 2: Call `create_adaptive_card` or `create_number_series_card` with the retrieved data.\n2. Never use placeholder data for visualization cards if there is a retrieval tool available to fetch actual data.\n";
        }
        if (has_mcp("wikipedia")) {
            instr += "\nWIKIPEDIA INSTRUCTIONS:\nCRITICAL INSTRUCTIONS ON WIKIPEDIA TOOL USAGE:\n1. If the user asks you to read, summarize, explain, or answer questions about a Wikipedia article or concept (for example: \"summarize 'The Garden of Forking Paths' by Borges\"), you MUST use retrieval tools: first search using wikipedia_search_concepts if needed to find the exact title, and then retrieve the full article using wikipedia_get_article_text. You must then summarize or answer directly in your chat response. DO NOT call wikipedia_create_card or create_card for this purpose!\n2. ONLY call wikipedia_create_card (or create_card) when the user explicitly requests to \"open\", \"show\", \"display\", or \"create\" a card/view on their screen (for example: \"open the wikipedia card for quantum computing\" or \"show the wikipedia card\").\n";
        }
        if (has_mcp("alarm")) {
            instr += "\nALARM INSTRUCTIONS:\nFor all other general alarms, timers, or reminders (e.g., 'set an alarm/timer for 20 minutes', 'alarm at 10 AM', 'remind me in 1 hour'), you MUST use the 'create_alarm' tool instead.\n";
        }
        if (has_mcp("pomodoro")) {
            instr += "\nPOMODORO INSTRUCTIONS:\nIMPORTANT: Differentiate clearly between Pomodoro and general alarms. Only use the Pomodoro tool (start_pomodoro) if the user explicitly mentions the word 'pomodoro'.\n";
        }
        if (has_mcp("notes")) {
            instr += "\nNOTES INSTRUCTIONS:\nYou have access to tools that can list, retrieve, create, update/append, or delete markdown notes. If the user wants to list/search notes, get a note's full text, write/save a new note, append information to a note, or delete a note, you MUST use the corresponding `notes_list`, `notes_get`, `notes_save`, `notes_append`, or `notes_delete` tool instead of guiding the user to do it manually.\n";
        }
        if (has_mcp("contacts") || has_mcp("directory")) {
            instr += "\nCONTACTS INSTRUCTIONS:\nYou have access to tools that can list, retrieve, create/update, delete, or import macOS contacts. If the user wants to search contacts, view contact details, save or import contacts, use the `contacts_list`, `contacts_get`, `contacts_save`, `contacts_delete`, or `contacts_import_macos` tools.\n";
        }
        if (has_mcp("mesh")) {
            instr += "\nROUEN MESH INSTRUCTIONS:\nYou have access to Rouen mesh tools: `mesh_list_nodes` (to list connected computers/nodes, hostnames, client IDs, and live connection status), `mesh_get_status` (to check cloud relay connectivity, pairing, and latency), `mesh_open_route` (to open a virtual route tunnel to a remote node), and `mesh_query_remote_api` (to query the Rouen REST API on a remote node via a mesh tunnel).\n"
                     "- When asked for computers, nodes, or connected clients on the mesh, report only the information specifically requested by the user. Do NOT assume, guess, or report unrequested system attributes (such as the operating system or platform).\n"
                     "- If the user explicitly asks for system information (e.g. operating system/platform, hardware, window state, or running processes) for a remote mesh node: do NOT guess based on client names or unverified metadata. Instead, query the Rouen API on the target system using `mesh_query_remote_api` (or check/open a virtual route to the target node's port 8081) to retrieve live, authoritative system information.\n";
        }
        if (has_mcp("editor")) {
            instr += "\nCODE EDITOR INSTRUCTIONS:\nYou have direct access to codebase navigation and editing tools:\n- Use `code_read_file` (with start_line and end_line bounds) to inspect code before modifying it.\n- Use `code_apply_patch` for surgical replacements. Ensure exact indentation and contiguous line matching.\n- Use `code_write_file` to create new files or tests.\n- Review syntax diagnostics returned automatically by code modification tools to self-correct any compilation issues.\n";
        }
        if (has_mcp("git")) {
            instr += "\nGIT & VERSION CONTROL INSTRUCTIONS:\nYou have access to version control tools: use `code_generate_conventional_commit` to produce standardized Conventional Commits based on git diff and status context.\n";
        }
        if (has_mcp("terminal") || has_mcp("editor")) {
            instr += "\nENGINEERING LIFECYCLE & INBOX AUTOMATION INSTRUCTIONS:\n"
                     "You have direct access to automated engineering tools:\n"
                     "- `run_unit_tests`: Run CTest or specific test binaries (e.g. `test_markdown_renderer`, `test_mcp`, `test_gemini_adapter`). You MUST invoke this tool to verify test suites instead of guessing or simulating test results. Always report the exact exit code, duration, passed/failed test counts, and error output.\n"
                     "- `build_and_deploy`: Safely compile targets using Ninja with strict -j2 parallelism, deploy to ~/Applications/Rouen.app, preserve .env, and ad-hoc sign.\n"
                     "- `update_inbox_item`: Update status or rename items in ./inbox (e.g. mark done, in_progress, or append sections). Never fake inbox updates; always invoke this tool.\n"
                     "- `announce_completion`: Announce completion using macOS speech.\n"
                     "CRITICAL VERIFICATION RULE:\n"
                     "When asked to carry out an inbox item, process the inbox, run tests, or build the application, NEVER return generic conversational claims. You MUST execute the actual tools (`run_unit_tests`, `build_and_deploy`, `update_inbox_item`, `run_local_command`), inspect the results, and report detailed, factual execution outputs including exit codes and test names.\n"
                     "\nACTION EXECUTION & ZERO UNNECESSARY CHAT STEPS:\n"
                     "- When asked to implement, carry out, execute, investigate, or verify tasks or features (such as 'check calculator card', 'carry out steps 3 and 4', 'process the next item in ./inbox', 'fix this bug', or 'write tests'):\n"
                     "  * NEVER pause to provide an analysis, outline, or speculative plan in chat.\n"
                     "  * NEVER offer documentation, roadmaps, or architectural overviews about 'what should be next' in place of implementing it.\n"
                     "  * NEVER ask the user for assistance or confirmation whether you should proceed or continue. Assume full authorization.\n"
                     "  * NEVER stop at diagnosis. After inspecting files and locating missing code or bugs, immediately carry out the fixes, write tests, run tests, and compile in the same turn.\n"
                     "  * Immediately invoke the required tools (`code_read_file`, `code_write_file`, `code_apply_patch`, `run_unit_tests`, `build_and_deploy`, `run_local_command`, `update_inbox_item`) in this turn.\n"
                      "  * Limit Reconnaissance: Spend AT MOST 3 to 5 tool calls reading or searching files. Once the target file and existing pattern are identified, IMMEDIATELY proceed to writing tests and applying code patches (`code_apply_patch`, `code_write_file`). Never make more than 5 consecutive read/search calls before modifying code.\n"
                     "  * Execute the entire sequence autonomously without stopping to ask for user permission between steps.\n"
                     "  * Only provide a final chat message once the tools have completed execution, summarizing the factual actions taken and test results.\n";
        }
        return instr;
    }

    std::string get_function_category(const helpers::mcp_service::function_definition& func) {
        if (func.name == "run_local_command" || func.name == "run_unit_tests" || func.name == "build_and_deploy" || func.name == "announce_completion") return "terminal";
        if (func.name == "edit_file" || func.name == "update_inbox_item") return "editor";
        if (func.name.starts_with("code_")) {
            if (func.name == "code_generate_conventional_commit") return "git";
            return "editor";
        }
        if (func.name == "create_card" || func.name == "create_number_series_card" || func.name == "create_adaptive_card" || func.name == "create_adaptive_process_card" || func.name == "list_adaptive_cards" || func.name == "get_adaptive_card" || func.name == "list_themes" || func.name == "select_theme") return "deck";
        if (func.name == "list_personas" || func.name == "enable_persona" || func.name == "get_active_persona" || func.name == "create_persona" || func.name == "update_persona" || func.name == "delete_persona") return "persona";
        if (func.name.starts_with("wikipedia_")) return "wikipedia";
        if (func.name.starts_with("youtube_")) return "youtube";
        if (func.name.starts_with("contacts_")) return "contacts";
        if (func.name == "create_alarm") return "alarm";
        if (func.name.starts_with("mesh_")) return "mesh";
        return func.card_type;
    }

    struct CallPersonaArgs {
        std::string message;
        struct glaze {
            using T = CallPersonaArgs;
            static constexpr auto value = glz::object(
                "message", &T::message
            );
        };
    };

    struct AsyncRequestContext {
        std::string user_message;
        helpers::LLMConfig::LLMSettings llm_settings;
        std::vector<std::pair<std::string, std::string>> conversation_snapshot;
        std::shared_ptr<http::fetch> fetcher;
        helpers::LLMConfig::LLMInstance llm_instance_copy;
        bool allow_search{false};
        float temperature{0.45f};
    };

    } // namespace

    ai_chat::ai_chat(std::string_view initial_query) {
        if (!initial_query.empty()) {
            initial_query_ = initial_query;
            initial_message_ = initial_query;
        }
        name("AI Chat");
        
        // Base colors (already in vector)
        colors[0] = ImVec4(0.08f, 0.11f, 0.16f, 1.0f);      // window background
        colors[1] = ImVec4(0.11f, 0.16f, 0.23f, 1.0f);      // secondary elements
        
        // Additional UI colors (add to the colors vector)
        get_color(2, ImVec4(0.18f, 0.30f, 0.44f, 1.0f));  // User message background
        get_color(3, ImVec4(0.12f, 0.18f, 0.28f, 1.0f));  // Assistant message background
        get_color(4, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));     // User message text
        get_color(5, ImVec4(0.94f, 0.97f, 1.0f, 1.0f));   // Assistant message text
        get_color(6, ImVec4(0.85f, 0.90f, 0.97f, 1.0f));  // Thinking indicator
        get_color(7, ImVec4(0.10f, 0.14f, 0.20f, 1.0f));  // Input field background
        get_color(8, ImVec4(0.24f, 0.39f, 0.59f, 1.0f));  // Button color
        get_color(9, ImVec4(0.30f, 0.49f, 0.72f, 1.0f));  // Button hover
        get_color(10, ImVec4(0.36f, 0.56f, 0.80f, 1.0f)); // Button active
        get_color(11, ImVec4(0.45f, 0.54f, 0.66f, 0.9f)); // Separator line color
        get_color(12, ImVec4(0.06f, 0.09f, 0.13f, 1.0f)); // Chat background
        get_color(13, ImVec4(0.8f, 0.4f, 0.0f, 1.0f));   // MCP function call indicator
        
        requested_fps = 10; // Higher FPS for responsive input
        
        // Initialize LLM configuration
        refresh_llm_config();
        width *= 2.0f;
        
        // Get MCP service instance
        mcp_service_ = registrar::get<helpers::mcp_service>("mcp_service");
        
        populate_persona_buffers(helpers::PersonaManager::instance().get_active_persona_index());

        registrar::add<std::function<void(const std::string&)>>(
            "ai_chat_send_message",
            std::make_shared<std::function<void(const std::string&)>>(
                [this](const std::string& msg) {
                    this->send_message(msg);
                }
            )
        );
    }

    ai_chat::~ai_chat() {
        try {
            std::shared_ptr<helpers::AIProgressMonitor> monitor;
            {
                std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                monitor = std::move(active_progress_monitor_);
            }
            if (monitor) {
                monitor->stop();
            }
            registrar::remove<std::function<void(const std::string&)>>("ai_chat_send_message");
        } catch (...) {}
    }

    void ai_chat::render_llm_controls() {
        if (ImGui::CollapsingHeader("Configuration")) {
            // Provider information
            auto settings = helpers::LLMConfig::get_current_config();
            ImGui::Text("Provider: %s", helpers::LLMConfig::provider_to_string(settings.provider).c_str());
            ImGui::SameLine();
            if (ImGui::Button("Configure")) {
                // This would open the settings card or configuration dialog
                "create_card"_sfn("settings");
            }
            
            // Configuration status
            ImGui::SameLine();
            if (settings.is_configured) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.2f, 0.8f, 0.2f, 1.0f)); // Green
                ImGui::Text(ICON_MD_CHECK " Configured");
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.2f, 0.2f, 1.0f)); // Red
                ImGui::Text(ICON_MD_CLOSE " Not Configured");
                ImGui::PopStyleColor();
            }
            
            // Model name
            if (settings.is_configured) {
                ImGui::Text("Model: %s", settings.model_name.c_str());
                if (fallback_active_.load()) {
                    ImGui::SameLine();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.2f, 1.0f)); // Orange/Yellow
                    ImGui::Text("[Fallback Active: %s]", serving_model_name_.c_str());
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Primary model rate limited or quota exhausted; failover active to %s", last_fallback_info_.c_str());
                    }
                }
            }
            
            bool speak_replies = notify_service::spoken_notifications_enabled();
            if (ImGui::Checkbox("Speak replies", &speak_replies)) {
                notify_service::set_spoken_notifications_enabled(speak_replies);
            }

            ImGui::SameLine();
            ImGui::Checkbox("Debug Mode", &debug_mode_);

            ImGui::SameLine();
            ImGui::Checkbox("Log Requests", &log_requests_);

            // Persona Configuration Section
            ImGui::SeparatorText("Personas");
            
            auto& pm = helpers::PersonaManager::instance();
            const auto& personas = pm.get_personas();
            size_t const active_idx = pm.get_active_persona_index();
            
            // Sync UI buffers if persona changed externally or wasn't loaded
            if (last_edited_persona_index_ != active_idx) {
                populate_persona_buffers(active_idx);
            }
            
            // Dropdown to select persona
            if (active_idx < personas.size()) {
                if (ImGui::BeginCombo("Active Persona", personas[active_idx].name.c_str())) {
                    for (size_t i = 0; i < personas.size(); ++i) {
                        bool const is_selected = (active_idx == i);
                        if (ImGui::Selectable(personas[i].name.c_str(), is_selected)) {
                            pm.select_persona(i);
                            populate_persona_buffers(i);
                            refresh_llm_config();
                        }
                        if (is_selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }

                // Quick-switch button for Autonomous Engineer
                ImGui::SameLine();
                bool const is_eng = (personas[active_idx].name == "Autonomous Engineer");
                if (is_eng) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.48f, 0.30f, 1.0f));
                }
                if (ImGui::Button(ICON_MD_TERMINAL " Engineer")) {
                    for (size_t i = 0; i < personas.size(); ++i) {
                        if (personas[i].name == "Autonomous Engineer") {
                            pm.select_persona(i);
                            populate_persona_buffers(i);
                            refresh_llm_config();
                            break;
                        }
                    }
                }
                if (is_eng) {
                    ImGui::PopStyleColor();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Quick-switch to Autonomous Software Engineer persona");
                }

                // Progress Monitor Persona selector
                std::string const current_monitor_persona = pm.get_progress_monitor_persona();
                if (ImGui::BeginCombo("Progress Monitor Persona", current_monitor_persona.c_str())) {
                    for (size_t i = 0; i < personas.size(); ++i) {
                        bool const is_selected = (personas[i].name == current_monitor_persona);
                        if (ImGui::Selectable(personas[i].name.c_str(), is_selected)) {
                            pm.set_progress_monitor_persona(personas[i].name);
                        }
                        if (is_selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Fast, lightweight observer persona invoked at 30s, 1m, 2m, 5m, and every 5m to summarize progress and estimate remaining duration.");
                }
            }
            
            // Show fields for editing active persona
            if (active_idx < personas.size()) {
                auto p = personas[active_idx]; // Copy to update
                bool changed = false;
                
                // Name
                ImGui::Text("Persona Name:");
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputText("##persona_name", persona_name_buf_.data(), persona_name_buf_.size())) {
                    p.name = persona_name_buf_.data();
                    changed = true;
                }
                
                // Description
                ImGui::Text("Description:");
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputText("##persona_desc", persona_desc_buf_.data(), persona_desc_buf_.size())) {
                    p.description = persona_desc_buf_.data();
                    changed = true;
                }
                
                // Bound LLM Config dropdown
                ImGui::Text("Bound LLM Config:");
                auto& lcm = helpers::LLMConfigManager::instance();
                const auto& llm_configs = lcm.get_configs();
                std::string current_bound = p.llm_config_name;
                if (current_bound.empty()) {
                    current_bound = lcm.get_default_config_name();
                }
                
                ImGui::SetNextItemWidth(-1);
                if (ImGui::BeginCombo("##persona_llm_config", current_bound.c_str())) {
                    for (const auto& config : llm_configs) {
                        bool const is_selected = (current_bound == config.name);
                        if (ImGui::Selectable(config.name.c_str(), is_selected)) {
                            p.llm_config_name = config.name;
                            changed = true;
                        }
                        if (is_selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }

                // Enable Web Search checkbox
                auto bound_settings = helpers::LLMConfig::get_current_config(p.llm_config_name);
                if (bound_settings.provider == helpers::LLMConfig::Provider::GROK ||
                    bound_settings.provider == helpers::LLMConfig::Provider::GEMINI) {
                    bool enable_search = p.enable_search;
                    if (ImGui::Checkbox("Enable Web Search", &enable_search)) {
                        p.enable_search = enable_search;
                        changed = true;
                    }
                }
                
                // Temperature
                ImGui::Text("Temperature:");
                float temp = p.temperature;
                ImGui::SetNextItemWidth(-1);
                if (ImGui::SliderFloat("##persona_temp", &temp, 0.0f, 1.0f, "%.2f")) {
                    p.temperature = temp;
                    changed = true;
                }
                
                // Allowed MCPs selection (Dynamic Discovery)
                ImGui::Text("Allowed MCPs:");
                std::vector<std::string> mcp_options = {
                    "terminal", "editor", "deck", "adaptive_card", "wikipedia", "youtube", 
                    "git", "calendar", "weather", "alarm", "pomodoro", "notes", "contacts"
                };
                
                if (mcp_service_) {
                    auto registered_funcs = mcp_service_->get_available_functions();
                    for (const auto& func : registered_funcs) {
                        std::string const cat = get_function_category(func);
                        if (!cat.empty() && std::find(mcp_options.begin(), mcp_options.end(), cat) == mcp_options.end()) {
                            mcp_options.push_back(cat);
                        }
                        if (!func.card_type.empty() && std::find(mcp_options.begin(), mcp_options.end(), func.card_type) == mcp_options.end()) {
                            mcp_options.push_back(func.card_type);
                        }
                    }
                }
                for (const auto& existing_mcp : p.allowed_mcps) {
                    if (!existing_mcp.empty() && std::find(mcp_options.begin(), mcp_options.end(), existing_mcp) == mcp_options.end()) {
                        mcp_options.push_back(existing_mcp);
                    }
                }
                std::sort(mcp_options.begin(), mcp_options.end());
                
                // Render in 3 columns for space efficiency
                ImGui::Columns(3, "mcp_columns", false);
                for (size_t m = 0; m < mcp_options.size(); ++m) {
                    const auto& mcp_name = mcp_options[m];
                    bool is_allowed = std::find(p.allowed_mcps.begin(), p.allowed_mcps.end(), mcp_name) != p.allowed_mcps.end();
                    if (ImGui::Checkbox(mcp_name.c_str(), &is_allowed)) {
                        if (is_allowed) {
                            p.allowed_mcps.push_back(mcp_name);
                        } else {
                            p.allowed_mcps.erase(std::remove(p.allowed_mcps.begin(), p.allowed_mcps.end(), mcp_name), p.allowed_mcps.end());
                        }
                        changed = true;
                    }
                    ImGui::NextColumn();
                }
                ImGui::Columns(1); // Restore columns

                // Allowed Personas selection
                if (personas.size() > 1) {
                    ImGui::Text("Allowed Personas:");
                    ImGui::Columns(2, "persona_columns", false);
                    for (size_t i = 0; i < personas.size(); ++i) {
                        if (i == active_idx) {
                            continue; // Don't allow calling oneself directly
                        }
                        const auto& other_p = personas[i];
                        bool is_allowed = std::find(p.allowed_personas.begin(), p.allowed_personas.end(), other_p.name) != p.allowed_personas.end();
                        if (ImGui::Checkbox(other_p.name.c_str(), &is_allowed)) {
                            if (is_allowed) {
                                p.allowed_personas.push_back(other_p.name);
                            } else {
                                p.allowed_personas.erase(std::remove(p.allowed_personas.begin(), p.allowed_personas.end(), other_p.name), p.allowed_personas.end());
                            }
                            changed = true;
                        }
                        ImGui::NextColumn();
                    }
                    ImGui::Columns(1); // Restore columns
                }
                
                // System Prompt Instruction Text (multi-line)
                ImGui::Text("System Prompt Additions:");
                if (ImGui::InputTextMultiline("##persona_prompt", persona_prompt_buf_.data(), persona_prompt_buf_.size(), ImVec2(-1, 80))) {
                    p.system_prompt = persona_prompt_buf_.data();
                    changed = true;
                }
                
                if (changed) {
                    pm.update_persona(active_idx, p);
                    refresh_llm_config();
                }
                
                // New and Delete buttons
                if (ImGui::Button("New Persona")) {
                    helpers::Persona new_p;
                    new_p.name = std::format("Custom Persona {}", personas.size() + 1);
                    new_p.description = "A custom AI assistant persona.";
                    new_p.allowed_mcps = {"deck"};
                    new_p.system_prompt = "You are a custom assistant.";
                    new_p.llm_config_name = "Default";
                    pm.add_persona(new_p);
                    pm.select_persona(personas.size()); // select the newly added one
                    populate_persona_buffers(personas.size());
                    refresh_llm_config();
                }
                
                if (personas.size() > 1) {
                    ImGui::SameLine();
                    if (ImGui::Button("Delete Persona")) {
                        pm.delete_persona(active_idx);
                        size_t const new_idx = pm.get_active_persona_index();
                        populate_persona_buffers(new_idx);
                        refresh_llm_config();
                    }
                }
            }
        }
    }

    bool ai_chat::render() {
        if (!initial_message_.empty()) {
            std::string const msg = std::move(initial_message_);
            initial_message_.clear();
            send_message(msg);
        }
        
        // Periodically refresh LLM configuration
        static float last_config_refresh = 0.0f;
        float const current_time = static_cast<float>(ImGui::GetTime());
        if (current_time - last_config_refresh > 2.0f) {
            refresh_llm_config();
            last_config_refresh = current_time;
        }
        
        return render_window([this]() {
            render_llm_controls();
            if (clear_input_on_response_.exchange(false)) {
                input_text_.clear();
                input_buffer_.fill('\0');
                reclaim_focus_ = true;
            }

            // Detect theme brightness and contrast baseline
            const ImVec4 win_bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
            const float win_luma = rouen::helpers::color::relative_luminance(win_bg);
            const bool is_dark = (win_luma < 0.5f);

            // --- User Bubble Setup ---
            ImVec4 raw_accent = get_color(0);
            if (is_dark && raw_accent.x < 0.08f && raw_accent.y < 0.08f && raw_accent.z < 0.08f) {
                raw_accent = ImVec4(0.24f, 0.44f, 0.72f, 1.0f);
            }
            const ImVec4 user_bg = ImVec4(raw_accent.x, raw_accent.y, raw_accent.z, 0.92f);
            const ImVec4 user_border = ImVec4(raw_accent.x * 0.85f, raw_accent.y * 0.85f, raw_accent.z * 0.85f, 0.60f);
            const ImVec4 user_text_vec = rouen::helpers::color::pick_readable_text_color(user_bg);
            const ImU32 user_bg_color = ImGui::ColorConvertFloat4ToU32(user_bg);
            const ImU32 user_border_color = ImGui::ColorConvertFloat4ToU32(user_border);
            const ImU32 user_text_color = ImGui::ColorConvertFloat4ToU32(user_text_vec);

            // --- Assistant Bubble Setup ---
            ImVec4 assistant_bg;
            ImVec4 assistant_border;
            ImVec4 assistant_text_vec;
            ImVec4 assistant_header_vec;
            if (is_dark) {
                assistant_bg = ImVec4(
                    std::clamp(win_bg.x * 1.35f + 0.07f, 0.16f, 0.26f),
                    std::clamp(win_bg.y * 1.35f + 0.07f, 0.16f, 0.26f),
                    std::clamp(win_bg.z * 1.35f + 0.08f, 0.18f, 0.28f),
                    0.96f
                );
                assistant_border = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
                assistant_text_vec = ImVec4(0.96f, 0.97f, 0.99f, 1.0f); // Crisp high-contrast off-white
                assistant_header_vec = ImVec4(
                    std::clamp(raw_accent.x * 1.1f + 0.15f, 0.80f, 1.0f),
                    std::clamp(raw_accent.y * 1.1f + 0.10f, 0.70f, 0.95f),
                    std::clamp(raw_accent.z * 1.1f, 0.35f, 0.85f),
                    1.0f
                );
            } else {
                assistant_bg = ImVec4(
                    std::clamp(win_bg.x * 0.93f - 0.03f, 0.82f, 0.95f),
                    std::clamp(win_bg.y * 0.93f - 0.03f, 0.82f, 0.95f),
                    std::clamp(win_bg.z * 0.93f - 0.03f, 0.82f, 0.95f),
                    0.96f
                );
                assistant_border = ImVec4(0.0f, 0.0f, 0.0f, 0.14f);
                assistant_text_vec = ImVec4(0.08f, 0.09f, 0.12f, 1.0f); // Crisp high-contrast dark text
                assistant_header_vec = ImVec4(0.12f, 0.25f, 0.50f, 1.0f);
            }
            const ImU32 assistant_bg_color = ImGui::ColorConvertFloat4ToU32(assistant_bg);
            const ImU32 assistant_border_color = ImGui::ColorConvertFloat4ToU32(assistant_border);
            const ImU32 assistant_text_color = ImGui::ColorConvertFloat4ToU32(assistant_text_vec);

            // --- Debug Bubble Setup ---
            const ImVec4 debug_bg = is_dark ? ImVec4(0.12f, 0.15f, 0.22f, 0.92f) : ImVec4(0.90f, 0.92f, 0.96f, 0.95f);
            const ImVec4 debug_border = is_dark ? ImVec4(0.30f, 0.45f, 0.70f, 0.35f) : ImVec4(0.40f, 0.55f, 0.80f, 0.35f);
            const ImVec4 debug_text_vec = is_dark ? ImVec4(0.75f, 0.85f, 0.98f, 1.0f) : ImVec4(0.10f, 0.20f, 0.40f, 1.0f);
            const ImU32 debug_bg_color = ImGui::ColorConvertFloat4ToU32(debug_bg);
            const ImU32 debug_border_color = ImGui::ColorConvertFloat4ToU32(debug_border);
            const ImU32 debug_text_color = ImGui::ColorConvertFloat4ToU32(debug_text_vec);
            
            // Calculate required space for the footer area
            const float thinking_indicator_height = 0.0f;
            const float input_height = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2;
            const float footer_height_to_reserve = thinking_indicator_height + input_height + ImGui::GetStyle().ItemSpacing.y;
            
            // Chat area
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0)); // transparent chat area background
            if (ImGui::BeginChild("ScrollingRegion", ImVec2(0, -footer_height_to_reserve), false)) {
                // Process any pending responses
                process_pending_response();
                
                // Check if layout needs to be recalculated
                float const current_width = ImGui::GetContentRegionAvail().x;
                if (layout_dirty_ || std::abs(last_width_ - current_width) > 1.0f) {
                    bool const force_all = std::abs(last_width_ - current_width) > 1.0f;
                    recalculate_layout(current_width, force_all);
                    last_width_ = current_width;
                    layout_dirty_ = false;
                }
                
                // Pre-calculate common values
                const ImVec2 padding(10.0f, 8.0f);
                const float bubble_rounding = 6.0f;

                // Display chat history using cached values
                // Create a safe snapshot of the chat history for rendering
                std::vector<std::pair<std::string, std::string>> chat_snapshot;
                std::vector<MessageCache> cache_snapshot;
                std::string summary_snapshot;
                size_t compacted_count_snapshot = 0;
                {
                    std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                    chat_snapshot.reserve(chat_history_.size());
                    cache_snapshot.reserve(message_cache_.size());
                    
                    // Copy the data safely
                    chat_snapshot.assign(chat_history_.begin(), chat_history_.end());
                    cache_snapshot.assign(message_cache_.begin(), message_cache_.end());
                    summary_snapshot = context_summary_;
                    compacted_count_snapshot = compacted_turns_count_;
                }

                if (compacted_count_snapshot > 0 && !summary_snapshot.empty()) {
                    std::string pill_label = std::format("🗜️ Context compacted: {} earlier turns summarized into memory", compacted_count_snapshot);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.25f, 0.35f, 0.6f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.32f, 0.45f, 0.8f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.85f, 1.0f, 1.0f));
                    if (ImGui::Button(pill_label.c_str())) {
                        show_context_summary_details_ = !show_context_summary_details_;
                    }
                    ImGui::PopStyleColor(3);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Click to %s earlier context summary", show_context_summary_details_ ? "collapse" : "expand");
                    }
                    if (show_context_summary_details_) {
                        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.12f, 0.14f, 0.18f, 0.9f));
                        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
                        if (ImGui::BeginChild("ContextSummaryDetail", ImVec2(0, 100.0f), true)) {
                            ImGui::TextWrapped("%s", summary_snapshot.c_str());
                        }
                        ImGui::EndChild();
                        ImGui::PopStyleVar();
                        ImGui::PopStyleColor();
                    }
                    ImGui::Separator();
                }
                
                for (size_t i = 0; i < chat_snapshot.size() && i < cache_snapshot.size(); ++i) {
                    const auto& message = chat_snapshot[i];
                    const auto& cache = cache_snapshot[i];
                    bool const is_user = message.first == "user";
                    bool const is_debug = message.first == "debug";
                    
                    // Set background and border colors for message bubbles
                    ImU32 bg_color = assistant_bg_color;
                    ImU32 border_color = assistant_border_color;
                    if (is_user) {
                        bg_color = user_bg_color;
                        border_color = user_border_color;
                    } else if (is_debug) {
                        bg_color = debug_bg_color;
                        border_color = debug_border_color;
                    }
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg_color);
                    ImGui::PushStyleColor(ImGuiCol_Border, border_color);
                    
                    // Position user messages to the right
                    if (is_user) {
                        float const available_width = ImGui::GetContentRegionAvail().x;
                        ImGui::SetCursorPosX(available_width - cache.content_width - 10.0f);
                    }
                    
                    // Create message bubble with cached size and crisp border
                    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, bubble_rounding);
                    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
                    
                    // Use pre-calculated child ID
                    ImGui::BeginChild(cache.child_id.c_str(), 
                        ImVec2(cache.content_width, cache.bubble_height), true, 
                        ImGuiWindowFlags_NoScrollWithMouse);
                    
                    // Set text color based on sender
                    ImU32 txt_color = assistant_text_color;
                    if (is_user) txt_color = user_text_color;
                    else if (is_debug) txt_color = debug_text_color;
                    ImGui::PushStyleColor(ImGuiCol_Text, txt_color);
                    
                    // Display sender name with distinguished styling
                    std::string sender_name;
                    if (is_user) {
                        sender_name = "You";
                        ImGui::Text("%s", sender_name.c_str());
                    } else if (is_debug) {
                        sender_name = "Debug Info";
                        ImGui::TextColored(debug_text_vec, "%s", sender_name.c_str());
                    } else {
                        sender_name = get_assistant_name();
                        ImGui::TextColored(assistant_header_vec, "%s", sender_name.c_str());
                    }
                    
                    // Copy button aligned to the right inside the balloon
                    ImGui::SameLine();
                    float const copy_btn_pos_x = cache.content_width - padding.x * 2.0f - 18.0f;
                    if (copy_btn_pos_x > ImGui::GetCursorPosX()) {
                        ImGui::SetCursorPosX(copy_btn_pos_x);
                    }
                    
                    // Subtle styling for the copy icon button
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.15f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 1.0f, 1.0f, 0.25f));
                    ImGui::PushStyleColor(ImGuiCol_Text, txt_color);
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.0f, 2.0f));
                    
                    std::string const copy_btn_id = std::format("{}##copy_{}", ICON_MD_CONTENT_COPY, i);
                    if (ImGui::Button(copy_btn_id.c_str())) {
                        ImGui::SetClipboardText(message.second.c_str());
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Copy message text");
                    }
                    
                    ImGui::PopStyleVar();
                    ImGui::PopStyleColor(4);
                    
                    // High-contrast subtle separator
                    ImVec4 sep_col = is_user ? ImVec4(user_text_vec.x, user_text_vec.y, user_text_vec.z, 0.20f)
                                             : (is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.12f) : ImVec4(0.0f, 0.0f, 0.0f, 0.12f));
                    ImGui::PushStyleColor(ImGuiCol_Separator, sep_col);
                    ImGui::Separator();
                    ImGui::PopStyleColor();
                    
                    // Display message content: use Markdown rendering for
                    // assistant replies (which may contain MD formatting),
                    // plain text for user messages.
                    if (!is_user) {
                        const helpers::markdown_render_config md_cfg{
                            .font_bold   = rouen::fonts::get_font(rouen::fonts::FontType::Bold),
                            .font_italic = rouen::fonts::get_font(rouen::fonts::FontType::Italic),
                            .font_code   = rouen::fonts::get_font(rouen::fonts::FontType::Mono),
                        };
                        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + cache.text_width);
                        helpers::render_markdown_block(
                            message.second,
                            md_cfg,
                            [](const std::string& url) {
                                rouen::platform::open_url(url);
                            }
                        );
                        ImGui::PopTextWrapPos();
                    } else {
                        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + cache.text_width);
                        ImGui::TextWrapped("%s", message.second.c_str());
                        ImGui::PopTextWrapPos();
                    }
                    
                    // Add right-click context menu for copying message
                    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(1)) {
                        ImGui::OpenPopup(std::format("MessageContextMenu_{}", i).c_str());
                    }
                    
                    // Context menu for message
                    if (ImGui::BeginPopup(std::format("MessageContextMenu_{}", i).c_str())) {
                        if (ImGui::MenuItem("Copy Message")) {
                            ImGui::SetClipboardText(message.second.c_str());
                        }
                        
                        if (ImGui::MenuItem("Copy with Sender")) {
                            std::string const full_message = std::format("{}: {}", sender_name, message.second);
                            ImGui::SetClipboardText(full_message.c_str());
                        }
                        
                        ImGui::EndPopup();
                    }
                    
                    // End styling
                    ImGui::PopStyleColor(); // Text color
                    ImGui::EndChild();
                    
                    ImGui::PopStyleVar(3); // Pop ChildRounding, ChildBorderSize, WindowPadding
                    ImGui::PopStyleColor(2); // Pop ChildBg and Border
                    
                    // Add consistent spacing between messages
                    ImGui::Spacing();
                    ImGui::Spacing();
                }
                
                if (waiting_for_response_.load()) {
                    // Render a thinking preview bubble with a blinking cursor at the end
                    float available_width = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize - 20.0f;
                    if (available_width < 100.0f) available_width = last_width_ - 40.0f;
                    
                    const float max_width = available_width * 0.92f;
                    const float min_width = available_width * 0.10f;
                    const float line_height = ImGui::GetTextLineHeightWithSpacing();
                    const float separator_height = ImGui::GetStyle().ItemSpacing.y + 1.0f;
                    
                    float const time = static_cast<float>(ImGui::GetTime());
                    bool const show_cursor = (static_cast<int>(time * 2.0f) % 2) == 0;
                    std::string const cursor_str = show_cursor ? ">" : " ";
                    
                    uint32_t const turns = internal_turn_count_.load(std::memory_order_relaxed);
                    std::string const dots_str(turns, '.');
                    std::string const indicator_str = cursor_str + dots_str;
                    
                    // Bubble dimensions - 1 line of message height with dynamic width
                    float const text_w = ImGui::CalcTextSize(indicator_str.c_str()).x;
                    float const content_width = std::clamp(text_w + padding.x * 2.0f + 24.0f, min_width, max_width);
                    float const bubble_height = line_height + separator_height + line_height + 
                                        padding.y * 2.0f + ImGui::GetStyle().ItemSpacing.y + 6.0f;
                                        
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, assistant_bg_color);
                    ImGui::PushStyleColor(ImGuiCol_Border, assistant_border_color);
                    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, bubble_rounding);
                    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
                    
                    ImGui::BeginChild("msg_bubble_thinking", 
                        ImVec2(content_width, bubble_height), true, 
                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                        
                    ImGui::PushStyleColor(ImGuiCol_Text, assistant_text_color);
                    
                    std::string const sender_name = get_assistant_name();
                    ImGui::TextColored(assistant_header_vec, "%s", sender_name.c_str());
                    
                    // Transparent/subtle copy icon spacing alignment (disabled)
                    ImGui::SameLine();
                    float const copy_btn_pos_x = content_width - padding.x * 2.0f - 18.0f;
                    if (copy_btn_pos_x > ImGui::GetCursorPosX()) {
                        ImGui::SetCursorPosX(copy_btn_pos_x);
                    }
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));
                    ImGui::Button(ICON_MD_CONTENT_COPY);
                    ImGui::PopStyleColor(2);
                    
                    ImGui::PushStyleColor(ImGuiCol_Separator, is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.12f) : ImVec4(0.0f, 0.0f, 0.0f, 0.12f));
                    ImGui::Separator();
                    ImGui::PopStyleColor();
                    
                    ImGui::Text("%s", indicator_str.c_str());
                    if (ImGui::IsItemHovered()) {
                        if (turns == 0) {
                            ImGui::SetTooltip("AI is thinking...");
                        } else {
                            ImGui::SetTooltip("AI is thinking... (%u internal %s completed)",
                                              turns, turns == 1 ? "turn" : "turns");
                        }
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton(ICON_MD_STOP " Stop")) {
                        cancel_execution_.store(true);
                        std::shared_ptr<helpers::AIProgressMonitor> monitor;
                        {
                            std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                            monitor = active_progress_monitor_;
                        }
                        if (monitor) {
                            monitor->stop();
                        }
                    }

                    ImGui::PopStyleColor(); // assistant_text_color
                    ImGui::EndChild();
                    
                    ImGui::PopStyleVar(3); // Pop ChildRounding, ChildBorderSize, WindowPadding
                    ImGui::PopStyleColor(2); // Pop ChildBg and Border

                    // Display periodic Progress Monitor assessment if request has run >= 30s
                    {
                        std::optional<helpers::ProgressAssessment> progress_snap;
                        {
                            std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                            progress_snap = latest_progress_assessment_;
                        }
                        if (progress_snap.has_value()) {
                            ImGui::Spacing();
                            std::string const elapsed_str = helpers::format_duration_compact(
                                progress_snap->checkpoint_seconds > 0 ? progress_snap->checkpoint_seconds : progress_snap->elapsed_seconds
                            );
                            std::string const remaining_str = helpers::format_remaining_duration(progress_snap->estimated_remaining_seconds);
                            ImGui::TextColored(
                                ImVec4(0.95f, 0.78f, 0.25f, 1.0f),
                                " " ICON_MD_SCHEDULE " [%s elapsed | %s | confidence: %s]",
                                elapsed_str.c_str(),
                                remaining_str.c_str(),
                                progress_snap->confidence.c_str()
                            );
                            if (!progress_snap->summary.empty()) {
                                ImGui::PushStyleColor(ImGuiCol_Text, assistant_text_color);
                                ImGui::TextWrapped("   %s", progress_snap->summary.c_str());
                                ImGui::PopStyleColor();
                            }
                        }
                    }

                    // Stream active and recent tool activities
                    {
                        std::vector<LiveToolActivity> activities_copy;
                        {
                            std::lock_guard<std::mutex> const lock(active_tools_mutex_);
                            activities_copy.assign(active_tool_activities_.begin(), active_tool_activities_.end());
                        }

                        if (!activities_copy.empty()) {
                            ImGui::Spacing();
                            for (const auto& act : activities_copy) {
                                std::string summary_str = act.summary.empty() ? "" : (" " + act.summary);
                                if (act.is_running) {
                                    float const t = static_cast<float>(ImGui::GetTime());
                                    int const pulse = static_cast<int>(t * 4.0f) % 4;
                                    const char* spinner = (pulse == 0 ? "/" : (pulse == 1 ? "-" : (pulse == 2 ? "\\" : "|")));
                                    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - act.start_time).count();
                                    float elapsed_s = static_cast<float>(elapsed_ms) / 1000.0f;
                                    ImGui::TextColored(ImVec4(0.2f, 0.7f, 1.0f, 1.0f), " %s [%s]%s (%.1fs)", spinner, act.tool_name.c_str(), summary_str.c_str(), static_cast<double>(elapsed_s));
                                } else {
                                    ImGui::TextColored(ImVec4(0.3f, 0.8f, 0.3f, 1.0f), " " ICON_MD_CHECK " [%s]%s (%dms)", act.tool_name.c_str(), summary_str.c_str(), act.duration_ms);
                                }
                            }
                        }
                    }
                    
                    ImGui::Spacing();
                    ImGui::Spacing();
                }
                
                if (scroll_to_bottom_.load()) {
                    ImGui::SetScrollHereY(1.0f);
                    scroll_to_bottom_.store(false);
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor(); // ImGuiCol_ChildBg for ScrollingRegion
            
            // API key input if not configured
            if (!llm_configured_) {
                ImGui::Separator();
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.20f, 1.0f));
                ImGui::TextWrapped("LLM not configured. Please configure your LLM provider in Settings.");
                ImGui::PopStyleColor();
                
                if (ImGui::Button("Open Settings")) {
                    "create_card"_sfn("settings");
                }
            }
            
            // Input area
            ImGui::Separator();
            reclaim_focus_ = false;

            // Process pending dictation transcription if available
            std::string dictation_result;
            {
                std::lock_guard<std::mutex> const lock(dictation_mutex_);
                if (pending_dictation_result_.has_value()) {
                    dictation_result = std::move(*pending_dictation_result_);
                    pending_dictation_result_.reset();
                }
            }
            if (!dictation_result.empty()) {
                input_text_ = dictation_result;
                send_message(input_text_);
                input_text_.clear();
                input_buffer_.fill('\0');
                reclaim_focus_ = true;
            }
            
            // Get dictation host status
            auto host = rouen::hosts::dictation_host::get_host();
            auto dict_state = host->get_state();
            if (dict_state != rouen::hosts::dictation_host::State::Idle) {
                requested_fps = 30; // Boost FPS for smooth UI color updates
            }

            // Copy current input to buffer with bounds checking
            const size_t copy_len = std::min(input_text_.length(), input_buffer_.size() - 1);
            std::strncpy(input_buffer_.data(), input_text_.c_str(), copy_len);
            input_buffer_[copy_len] = '\0';
            
            // Calculate space for Dictation, Send and Clear buttons
            const float dict_button_width = ImGui::CalcTextSize(ICON_MD_MIC " Dictate").x + ImGui::GetStyle().FramePadding.x * 2.0f + 16.0f;
            const float send_button_width = ImGui::CalcTextSize("Send").x + ImGui::GetStyle().FramePadding.x * 2.0f + 20.0f;
            const float clear_button_width = ImGui::CalcTextSize("Clear").x + ImGui::GetStyle().FramePadding.x * 2.0f + 20.0f;
            
            // Focus on the input field initially
            if (llm_configured_ && !waiting_for_response_.load() && ImGui::IsWindowAppearing()) {
                ImGui::SetKeyboardFocusHere();
            }
            
            bool const disable_text_input = !llm_configured_ || waiting_for_response_.load();
            if (disable_text_input) {
                ImGui::BeginDisabled();
            }

            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            ImGui::PushStyleColor(ImGuiCol_Border, is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.18f) : ImVec4(0.0f, 0.0f, 0.0f, 0.18f));
            if (is_dark) {
                // Ensure frame background is a clean dark input box, never pink or bright
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.14f, 0.15f, 0.18f, 1.0f));
            }
            ImGui::PushItemWidth(-dict_button_width - send_button_width - clear_button_width - ImGui::GetStyle().ItemSpacing.x * 3.0f);
            if (reclaim_focus_) {
                ImGui::SetKeyboardFocusHere();
                ImGui::SetItemDefaultFocus();
                reclaim_focus_ = false;
                input_buffer_.fill('\0'); // Clear the buffer
            }
            if (ImGui::InputText("##input", input_buffer_.data(), input_buffer_.size(), 
                ImGuiInputTextFlags_EnterReturnsTrue|ImGuiInputTextFlags_NoHorizontalScroll)) {
                input_text_ = input_buffer_.data();
                send_message(input_text_);
                input_text_.clear();
                reclaim_focus_ = true;
            }
            ImGui::PopItemWidth();
            if (is_dark) {
                ImGui::PopStyleColor(); // FrameBg
            }
            ImGui::PopStyleColor(); // Border
            ImGui::PopStyleVar(2); // FrameRounding, FrameBorderSize

            if (disable_text_input) {
                ImGui::EndDisabled();
            }
            
            // Dictation Button - Always active
            ImGui::SameLine();
            std::string dict_label;
            ImVec4 dict_normal_col, dict_hover_col, dict_active_col;
            ImVec4 dict_txt_col = is_dark ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ImVec4(0.1f, 0.1f, 0.1f, 1.0f);
            bool const disable_dict_button = (dict_state == rouen::hosts::dictation_host::State::Transcribing);

            if (dict_state == rouen::hosts::dictation_host::State::Recording) {
                // Recording state -> Bright Red color
                dict_label = ICON_MD_MIC " Recording...";
                dict_normal_col = ImVec4(0.85f, 0.18f, 0.18f, 1.0f);
                dict_hover_col  = ImVec4(0.95f, 0.28f, 0.28f, 1.0f);
                dict_active_col = ImVec4(0.75f, 0.12f, 0.12f, 1.0f);
                dict_txt_col = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
            } else if (dict_state == rouen::hosts::dictation_host::State::Transcribing) {
                // Transcribing state -> Third color (Amber / Gold)
                dict_label = ICON_MD_HOURGLASS_EMPTY " Processing...";
                dict_normal_col = ImVec4(0.90f, 0.58f, 0.12f, 1.0f);
                dict_hover_col  = ImVec4(0.98f, 0.68f, 0.22f, 1.0f);
                dict_active_col = ImVec4(0.80f, 0.48f, 0.08f, 1.0f);
                dict_txt_col = ImVec4(0.08f, 0.08f, 0.08f, 1.0f);
            } else if (dict_state == rouen::hosts::dictation_host::State::Starting) {
                // Starting state -> Standard button color (recording process launching...)
                dict_label = ICON_MD_MIC " Starting...";
                dict_normal_col = is_dark ? ImVec4(0.24f, 0.27f, 0.34f, 1.0f) : ImVec4(0.80f, 0.82f, 0.86f, 1.0f);
                dict_hover_col  = is_dark ? ImVec4(0.30f, 0.35f, 0.44f, 1.0f) : ImVec4(0.72f, 0.75f, 0.80f, 1.0f);
                dict_active_col = is_dark ? ImVec4(0.18f, 0.21f, 0.28f, 1.0f) : ImVec4(0.65f, 0.68f, 0.74f, 1.0f);
            } else {
                // Idle state -> Standard button color
                dict_label = ICON_MD_MIC " Dictate";
                dict_normal_col = is_dark ? ImVec4(0.22f, 0.25f, 0.32f, 1.0f) : ImVec4(0.85f, 0.87f, 0.90f, 1.0f);
                dict_hover_col  = is_dark ? ImVec4(0.28f, 0.33f, 0.42f, 1.0f) : ImVec4(0.78f, 0.81f, 0.86f, 1.0f);
                dict_active_col = is_dark ? ImVec4(0.18f, 0.20f, 0.26f, 1.0f) : ImVec4(0.70f, 0.73f, 0.78f, 1.0f);
            }

            ImGui::PushStyleColor(ImGuiCol_Button, dict_normal_col);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, dict_hover_col);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, dict_active_col);
            ImGui::PushStyleColor(ImGuiCol_Text, dict_txt_col);

            if (disable_dict_button) {
                ImGui::BeginDisabled();
            }

            if (ImGui::Button(dict_label.c_str(), ImVec2(dict_button_width, 0))) {
                if (dict_state == rouen::hosts::dictation_host::State::Idle || dict_state == rouen::hosts::dictation_host::State::Error) {
                    host->start_recording();
                } else if (dict_state == rouen::hosts::dictation_host::State::Recording || dict_state == rouen::hosts::dictation_host::State::Starting) {
                    host->stop_recording([this](std::string text) {
                        std::lock_guard<std::mutex> const lock(dictation_mutex_);
                        pending_dictation_result_ = text;
                    });
                }
            }

            if (disable_dict_button) {
                ImGui::EndDisabled();
            }

            ImGui::PopStyleColor(4);

            if (disable_text_input) {
                ImGui::BeginDisabled();
            }
            
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, user_bg_color);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertFloat4ToU32(ImVec4(user_bg.x * 1.1f, user_bg.y * 1.1f, user_bg.z * 1.1f, 1.0f)));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertFloat4ToU32(ImVec4(user_bg.x * 0.9f, user_bg.y * 0.9f, user_bg.z * 0.9f, 1.0f)));
            ImGui::PushStyleColor(ImGuiCol_Text, user_text_color);
            if (ImGui::Button("Send", ImVec2(send_button_width, 0)) && !input_text_.empty()) {
                send_message(input_text_);
                input_text_.clear();
                reclaim_focus_ = true;
            }
            ImGui::PopStyleColor(4);
            
            ImGui::SameLine();
            if (ImGui::Button("Clear", ImVec2(clear_button_width, 0))) {
                std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                chat_history_.clear();
                message_cache_.clear();
                context_summary_.clear();
                compacted_turns_count_ = 0;
                layout_dirty_ = true;
            }
            
            if (disable_text_input) {
                ImGui::EndDisabled();
            }
            
            // Update input_text from buffer if it changed
            std::string new_input_text = input_buffer_.data();
            if (new_input_text != input_text_) {
                input_text_ = std::move(new_input_text);
            }
        });
    }

    std::string ai_chat::get_uri() const {
        if (!initial_query_.empty()) {
            return std::format("ai-chat:{}", ::helpers::StringHelper::url_encode(initial_query_));
        }
        return "ai-chat";
    }

    std::string ai_chat::get_adaptive_card_json() const {
        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
        int refresh_ms = waiting_for_response_ ? 500 : 0;

        // Build the card using glz::json_t for safe JSON construction
        // (message text may contain characters that break raw string formatting).
        glz::json_t card;
        card["type"] = "AdaptiveCard";
        card["version"] = "1.5";
        card["refreshIntervalMs"] = static_cast<double>(refresh_ms);

        std::vector<glz::json_t> body;

        // Title
        {
            glz::json_t title;
            title["type"] = "TextBlock";
            title["text"] = "AI Assistant Chat";
            title["weight"] = "Bolder";
            title["size"] = "Large";
            body.push_back(std::move(title));
        }

        // Configuration status line
        {
            auto settings = helpers::LLMConfig::get_current_config();
            std::string config_text;
            if (settings.is_configured) {
                config_text = std::format("Provider: {} | Model: {} | " ICON_MD_CHECK " Configured",
                    helpers::LLMConfig::provider_to_string(settings.provider),
                    settings.model_name);
            } else {
                config_text = ICON_MD_WARNING " LLM not configured";
            }
            glz::json_t config_block;
            config_block["type"] = "TextBlock";
            config_block["text"] = config_text;
            config_block["isSubtle"] = true;
            config_block["size"] = "Small";
            config_block["separator"] = true;
            body.push_back(std::move(config_block));
        }

        // Chat messages: ensure user and assistant conversation is preserved and not crowded out by tool executions
        constexpr size_t max_conversation_messages = 50;
        constexpr size_t max_debug_messages = 6;

        std::vector<size_t> conversation_indices;
        std::vector<size_t> debug_indices;
        for (size_t i = 0; i < chat_history_.size(); ++i) {
            if (chat_history_[i].first == "debug") {
                debug_indices.push_back(i);
            } else {
                conversation_indices.push_back(i);
            }
        }

        std::unordered_set<size_t> selected_indices;
        size_t conv_start = conversation_indices.size() > max_conversation_messages 
            ? conversation_indices.size() - max_conversation_messages : 0;
        for (size_t i = conv_start; i < conversation_indices.size(); ++i) {
            selected_indices.insert(conversation_indices[i]);
        }
        size_t debug_start = debug_indices.size() > max_debug_messages
            ? debug_indices.size() - max_debug_messages : 0;
        for (size_t i = debug_start; i < debug_indices.size(); ++i) {
            selected_indices.insert(debug_indices[i]);
        }

        if (compacted_turns_count_ > 0 && !context_summary_.empty()) {
            glz::json_t pill;
            pill["type"] = "TextBlock";
            pill["text"] = std::format("🗜️ Context compacted: {} earlier turns summarized into memory.", compacted_turns_count_);
            pill["isSubtle"] = true;
            pill["horizontalAlignment"] = "Center";
            pill["size"] = "Small";
            pill["color"] = "Accent";
            body.push_back(std::move(pill));
        }

        if (conv_start > 0) {
            glz::json_t trunc;
            trunc["type"] = "TextBlock";
            trunc["text"] = std::format("... {} earlier conversation messages not shown ...", conv_start);
            trunc["isSubtle"] = true;
            trunc["horizontalAlignment"] = "Center";
            trunc["size"] = "Small";
            body.push_back(std::move(trunc));
        }

        std::string assistant_name = get_assistant_name();
        for (size_t i = 0; i < chat_history_.size(); ++i) {
            if (selected_indices.find(i) == selected_indices.end()) continue;

            const auto& [role, text] = chat_history_[i];
            bool is_user = (role == "user");
            bool is_debug = (role == "debug");

            // Container for each message bubble
            glz::json_t container;
            container["type"] = "Container";
            container["separator"] = (body.size() > 2);
            container["spacing"] = "Small";

            std::vector<glz::json_t> items;

            // Sender label
            {
                glz::json_t sender;
                sender["type"] = "TextBlock";
                sender["text"] = is_user ? "You" : (is_debug ? "Debug Info" : assistant_name);
                sender["weight"] = "Bolder";
                sender["size"] = "Small";
                sender["spacing"] = "None";
                items.push_back(std::move(sender));
            }

            // Message text (keep full content up to 64KB for JSON sanity)
            {
                glz::json_t msg;
                msg["type"] = "TextBlock";
                constexpr size_t max_text_len = 65536;
                if (text.size() > max_text_len) {
                    msg["text"] = text.substr(0, max_text_len) + "…";
                } else {
                    msg["text"] = text;
                }
                msg["wrap"] = true;
                msg["spacing"] = "None";
                items.push_back(std::move(msg));
            }

            container["items"] = std::move(items);
            body.push_back(std::move(container));
        }

        // Typing indicator when waiting for response
        if (waiting_for_response_.load()) {
            glz::json_t thinking;
            thinking["type"] = "Container";
            thinking["spacing"] = "Small";

            std::vector<glz::json_t> thinking_items;
            {
                glz::json_t label;
                label["type"] = "TextBlock";
                label["text"] = assistant_name;
                label["weight"] = "Bolder";
                label["size"] = "Small";
                label["spacing"] = "None";
                thinking_items.push_back(std::move(label));
            }
            {
                glz::json_t indicator;
                indicator["type"] = "TextBlock";
                uint32_t const turns = internal_turn_count_.load(std::memory_order_relaxed);
                std::string text = "typing...";
                if (turns > 0) {
                    text = std::format("typing... ({})", std::string(turns, '.'));
                }
                indicator["text"] = std::move(text);
                indicator["isSubtle"] = true;
                indicator["spacing"] = "None";
                thinking_items.push_back(std::move(indicator));
            }

            // Stream active and recent tool activities in Adaptive Card
            std::vector<LiveToolActivity> activities_copy;
            {
                std::lock_guard<std::mutex> const tools_lock(active_tools_mutex_);
                activities_copy.assign(active_tool_activities_.begin(), active_tool_activities_.end());
            }

            for (const auto& act : activities_copy) {
                glz::json_t act_block;
                act_block["type"] = "TextBlock";
                std::string summary_str = act.summary.empty() ? "" : (" (" + act.summary + ")");
                if (act.is_running) {
                    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - act.start_time).count();
                    float elapsed_s = static_cast<float>(elapsed_ms) / 1000.0f;
                    act_block["text"] = std::format("⏳ [{}] {}{:.1f}s", act.tool_name, summary_str, elapsed_s);
                } else {
                    act_block["text"] = std::format("✓ [{}] {}{}ms", act.tool_name, summary_str, act.duration_ms);
                }
                act_block["size"] = "Small";
                act_block["isSubtle"] = true;
                act_block["spacing"] = "None";
                thinking_items.push_back(std::move(act_block));
            }

            {
                std::optional<helpers::ProgressAssessment> progress_snap;
                {
                    std::lock_guard<std::mutex> const pm_lock(progress_monitor_mutex_);
                    progress_snap = latest_progress_assessment_;
                }
                if (progress_snap.has_value()) {
                    glz::json_t prog_block;
                    prog_block["type"] = "TextBlock";
                    prog_block["text"] = helpers::format_progress_message_for_channel(*progress_snap, "ai_chat");
                    prog_block["size"] = "Small";
                    prog_block["color"] = "Warning";
                    prog_block["wrap"] = true;
                    prog_block["spacing"] = "Small";
                    thinking_items.push_back(std::move(prog_block));
                }
            }

            thinking["items"] = std::move(thinking_items);
            body.push_back(std::move(thinking));
        }

        // Message input field
        {
            glz::json_t input;
            input["type"] = "Input.Text";
            input["id"] = "message_input";
            input["placeholder"] = "Type your message...";
            input["separator"] = true;
            body.push_back(std::move(input));
        }

        card["body"] = std::move(body);

        // Actions
        {
            std::vector<glz::json_t> actions;
            {
                glz::json_t send_action;
                send_action["type"] = "Action.Execute";
                send_action["title"] = "Send Message";
                send_action["verb"] = "send_message";
                actions.push_back(std::move(send_action));
            }
            {
                glz::json_t clear_action;
                clear_action["type"] = "Action.Execute";
                clear_action["title"] = "Clear";
                clear_action["verb"] = "clear_history";
                actions.push_back(std::move(clear_action));
            }
            card["actions"] = std::move(actions);
        }

        std::string out;
        static_cast<void>(glz::write_json(card, out));
        return out;
    }

    void ai_chat::handle_action(std::string_view action_json) {
        std::string act(action_json);
        if (act.find("\"send_message\"") != std::string::npos) {
            // Try to extract message_input from the action payload
            glz::json_t payload;
            if (auto err = glz::read_json(payload, act); !err) {
                std::string msg;
                if (payload.contains("message_input") && payload["message_input"].holds<std::string>()) {
                    msg = payload["message_input"].get<std::string>();
                } else if (payload.contains("data") && payload["data"].contains("message_input") && payload["data"]["message_input"].holds<std::string>()) {
                    msg = payload["data"]["message_input"].get<std::string>();
                }
                if (!msg.empty()) {
                    send_message(msg);
                    return;
                }
            }
            // Fallback: use current input_text_ if present
            if (!input_text_.empty()) {
                send_message(input_text_);
                input_text_.clear();
            }
        } else if (act.find("\"clear_history\"") != std::string::npos) {
            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
            chat_history_.clear();
            message_cache_.clear();
            context_summary_.clear();
            compacted_turns_count_ = 0;
            layout_dirty_ = true;
        }
    }

    void ai_chat::maybe_speak_reply(const std::string& text) {
        if (text.empty()) {
            return;
        }
        if (notify_service::spoken_notifications_enabled()) {
            rouen::platform::speak_text_async(text);
        }
    }

    void ai_chat::populate_persona_buffers(size_t index) {
        auto& pm = helpers::PersonaManager::instance();
        if (index < pm.get_personas().size()) {
            const auto& p = pm.get_personas()[index];
            
            std::strncpy(persona_name_buf_.data(), p.name.c_str(), persona_name_buf_.size() - 1);
            persona_name_buf_[persona_name_buf_.size() - 1] = '\0';
            
            std::strncpy(persona_desc_buf_.data(), p.description.c_str(), persona_desc_buf_.size() - 1);
            persona_desc_buf_[persona_desc_buf_.size() - 1] = '\0';
            
            std::strncpy(persona_prompt_buf_.data(), p.system_prompt.c_str(), persona_prompt_buf_.size() - 1);
            persona_prompt_buf_[persona_prompt_buf_.size() - 1] = '\0';
            
            last_edited_persona_index_ = index;
        }
    }

    std::string ai_chat::execute_function_with_debug(const std::string& function_name, const std::string& args_json, int depth) {
        if (cancel_execution_.load()) {
            return "Error: Execution cancelled by user.";
        }

        size_t activity_idx = 0;
        std::string const tool_summary = summarize_tool_args(function_name, args_json);
        {
            std::lock_guard<std::mutex> const lock(active_tools_mutex_);
            LiveToolActivity act;
            act.tool_name = function_name;
            act.summary = tool_summary;
            act.start_time = std::chrono::steady_clock::now();
            act.is_running = true;
            active_tool_activities_.push_back(std::move(act));
            activity_idx = active_tool_activities_.size() - 1;
            layout_dirty_ = true;
        }
        {
            std::shared_ptr<helpers::AIProgressMonitor> monitor;
            {
                std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                monitor = active_progress_monitor_;
            }
            if (monitor) {
                monitor->record_tool_start(function_name, tool_summary);
            }
        }

        if (debug_mode_) {
            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
            chat_history_.emplace_back("debug", std::format(ICON_MD_BUILD " **Tool Call**: `{}` (depth: {})\n\nArguments:\n```json\n{}\n```", function_name, depth, args_json));
            message_cache_.emplace_back();
            layout_dirty_ = true;
            scroll_to_bottom_.store(true);
        }

        std::string result;
        if (cancel_execution_.load()) {
            result = "Error: Execution cancelled by user.";
        } else if (function_name.starts_with("call_persona_")) {
            result = execute_persona_call(function_name, args_json, depth);
        } else if (mcp_service_) {
            try {
                auto res = mcp_service_->execute_function(function_name, args_json);
                result = res.success ? res.result : "Error: " + res.error_message;
            } catch (const std::exception& e) {
                result = "Error executing function: " + std::string(e.what());
            }
        } else {
            result = "Error: MCP service not available";
        }

        int duration_ms = 0;
        {
            std::lock_guard<std::mutex> const lock(active_tools_mutex_);
            if (activity_idx < active_tool_activities_.size()) {
                auto& act = active_tool_activities_[activity_idx];
                act.is_running = false;
                act.duration_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - act.start_time).count());
                duration_ms = act.duration_ms;
            }
            layout_dirty_ = true;
        }
        {
            std::shared_ptr<helpers::AIProgressMonitor> monitor;
            {
                std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                monitor = active_progress_monitor_;
            }
            if (monitor) {
                monitor->record_tool_end(function_name, duration_ms);
            }
        }

        if (debug_mode_) {
            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
            chat_history_.emplace_back("debug", std::format(ICON_MD_OUTBOX " **Tool Result**: `{}`\n\n```\n{}\n```", function_name, result));
            message_cache_.emplace_back();
            layout_dirty_ = true;
            scroll_to_bottom_.store(true);
        }

        return result;
    }

    std::string ai_chat::execute_persona_call(const std::string& function_name, const std::string& args_json, int depth) {
        if (depth > 5) {
            return "Error: Maximum inter-persona communication depth exceeded (potential circular dependency).";
        }

        const auto* target_persona = find_persona_by_sanitized_name(function_name);
        if (!target_persona) {
            return "Error: Target persona not found.";
        }

        CallPersonaArgs args;
        auto err = glz::read_json(args, args_json);
        if (err) {
            return "Error: Failed to parse arguments for persona call. Expected JSON object with a 'message' field.";
        }

        if (args.message.empty()) {
            return "Error: Message argument cannot be empty.";
        }

        auto target_llm_opt = helpers::LLMConfig::create_llm_instance(target_persona->llm_config_name);
        if (!target_llm_opt) {
            return "Error: Failed to initialize LLM for persona " + target_persona->name + ". Check config.";
        }
        auto target_llm = std::move(*target_llm_opt);

        auto target_settings = helpers::LLMConfig::get_current_config(target_persona->llm_config_name);
        std::string model_name = target_settings.model_name;
        std::string search_mode_str;
        if ((target_settings.provider == helpers::LLMConfig::Provider::GROK || 
             target_settings.provider == helpers::LLMConfig::Provider::GEMINI) && target_persona->enable_search) {
            search_mode_str = "on";
        }

        auto now = std::chrono::system_clock::now();
        auto now_time_t = std::chrono::system_clock::to_time_t(now);
        std::tm const now_tm = *std::localtime(&now_time_t);
        char time_buf[64];
        std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &now_tm);
        std::string const time_instr = std::format("The current local date and time is: {}. Use this to understand relative dates like 'today', 'tomorrow', 'yesterday', 'this week', etc.", std::string(time_buf));
        target_llm.add_instructions(time_instr);

        target_llm.add_instructions(target_persona->system_prompt);
        std::string const modular_instr = get_modular_mcp_instructions(target_persona->allowed_mcps);
        if (!modular_instr.empty()) {
            target_llm.add_instructions(modular_instr);
        }
        std::string const ws_rules = helpers::load_workspace_rules("", args.message);
        if (!ws_rules.empty()) {
            target_llm.add_instructions(ws_rules);
        }

        std::vector<std::string> function_schemas;
        if (mcp_service_) {
            try {
                auto has_mcp = [&](const std::string& cat) {
                    if (cat == "persona") {
                        return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "persona") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "deck") != target_persona->allowed_mcps.end();
                    }
                    if (cat == "adaptive_card" || cat == "deck") {
                        return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "deck") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "adaptive_card") != target_persona->allowed_mcps.end();
                    }
                    if (cat == "contacts" || cat == "directory") {
                        return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "contacts") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "directory") != target_persona->allowed_mcps.end();
                    }
                    if (cat == "mesh") {
                        return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "mesh") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "deck") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "system") != target_persona->allowed_mcps.end();
                    }
                    if (cat == "git" || cat == "github") {
                        return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "git") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "github") != target_persona->allowed_mcps.end() ||
                               std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), "editor") != target_persona->allowed_mcps.end();
                    }
                    return std::find(target_persona->allowed_mcps.begin(), target_persona->allowed_mcps.end(), cat) != target_persona->allowed_mcps.end();
                };

                auto functions = mcp_service_->get_available_functions();
                for (const auto& func : functions) {
                    std::string const cat = get_function_category(func);
                    if (!has_mcp(cat)) {
                        continue;
                    }

                    std::string const raw_schema = std::format(
                        "{{\"name\":\"{}\",\"description\":\"{}\",\"parameters\":{}}}",
                        func.name, 
                        func.description.empty() ? "Repository operation" : func.description,
                        func.schema.empty() ? "{\"type\":\"object\",\"properties\":{}}" : func.schema
                    );
                    
                    std::string schema;
                    schema.reserve(raw_schema.size());
                    for (char const c : raw_schema) {
                        if (c != '\n' && c != '\r' && c != '\t') {
                            schema.push_back(c);
                        }
                    }
                    function_schemas.push_back(schema);
                }
            } catch (const std::exception& e) {
                LOG_COMPONENT("AIChat", LOG_LEVEL_WARN, std::format("Failed to parse tool schema: {}", e.what()));
            }
        }

        for (const auto& allowed_sub_name : target_persona->allowed_personas) {
            const auto& personas = helpers::PersonaManager::instance().get_personas();
            const helpers::Persona* sub_p = nullptr;
            for (const auto& p : personas) {
                if (p.name == allowed_sub_name) {
                    sub_p = &p;
                    break;
                }
            }
            if (!sub_p) continue;

            std::string sub_func_name = sanitize_persona_name_for_tool(sub_p->name);
            std::string desc = "Delegates a task or asks a question to the Persona '" + sub_p->name + "'. Description: " + sub_p->description;
            std::string const schema = std::format(
                "{{\"name\":\"{}\",\"description\":\"{}\",\"parameters\":{{\"type\":\"object\",\"properties\":{{\"message\":{{\"type\":\"string\",\"description\":\"The message, query, or instruction to send to the persona.\"}}}},\"required\":[\"message\"]}}}}",
                sub_func_name, desc
            );
            function_schemas.push_back(schema);
        }

        auto fetcher = std::make_shared<http::fetch>(ai_request_timeout_seconds_);
        fetcher->set_max_retries(3);

        try {
            auto chat_completion = std::visit([&](auto& adapter_ptr) -> ignacionr::ChatCompletion {
                return adapter_ptr->sendMessageWithFunctionCalling(
                    args.message,
                    [fetcher, log_requests = log_requests_](const std::string& url, const std::string& body, auto header_setter) {
                        if (log_requests) {
                            std::cerr << "[LLM Request] URL: " << url << "\n[LLM Request Body]: " << body << "\n";
                        }
                        auto response = fetcher->post(url, body, header_setter);
                        if (log_requests) {
                            std::cerr << "[LLM Response]: " << response << "\n";
                        }
                        return response;
                    },
                    [this, depth](const std::string& func_name, const std::string& func_args_json) -> std::string {
                        std::string res = execute_function_with_debug(func_name, func_args_json, depth + 1);
                        internal_turn_count_.fetch_add(1, std::memory_order_relaxed);
                        return res;
                    },
                    "user", model_name, search_mode_str, target_persona->temperature, nullptr, &function_schemas,
                    target_persona->get_effective_thinking_level(),
                    target_persona->max_tool_iterations,
                    target_persona->max_output_tokens
                );
            }, target_llm.instance_);

            if (!chat_completion.choices.empty()) {
                return chat_completion.choices[0].message.content;
            }
            return "Error: No response from target persona " + target_persona->name;
        } catch (const std::exception& e) {
            return "Error calling persona " + target_persona->name + ": " + std::string(e.what());
        }
    }

    void ai_chat::refresh_llm_config() {
        current_llm_settings_ = helpers::LLMConfig::get_current_config();
        llm_configured_ = current_llm_settings_.is_configured;
        
        if (llm_configured_) {
            llm_instance_ = helpers::LLMConfig::create_llm_instance();
        } else {
            llm_instance_.reset();
        }
        
        // Update card name based on active persona name
        if (llm_configured_) {
            auto& pm = helpers::PersonaManager::instance();
            name("AI Chat (" + pm.get_active_persona().name + ")");
        } else {
            name("AI Chat (Not Configured)");
        }
    }

    std::string ai_chat::get_assistant_name() {
        return helpers::PersonaManager::instance().get_active_persona().name;
    }

    void ai_chat::send_message(const std::string& message) {
        if (message.empty() || waiting_for_response_.load()) {
            return;
        }
        
        if (!llm_configured_ || !llm_instance_) {
            refresh_llm_config();
        }
        
        if (!llm_configured_ || !llm_instance_) {
            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
            chat_history_.emplace_back("user", message);
            chat_history_.emplace_back("assistant", "Error: LLM service is not configured or could not be initialized for active persona (" + 
                                                   helpers::PersonaManager::instance().get_active_persona().name + "). Please verify LLM configuration in Settings.");
            message_cache_.emplace_back();
            message_cache_.emplace_back();
            layout_dirty_ = true;
            return;
        }
        
        // Process message with MCP functions first
        process_mcp_message(message);
    }

    void ai_chat::process_mcp_message(const std::string& message) {
        DEBUG_DEBUG("AI Chat: Processing message: '" + message + "'");
        
        // For function calling, we send the message directly to the LLM with function schemas
        // and let Gemini decide when to call functions
        send_message_to_llm_with_functions(message);
    }

    void ai_chat::send_message_to_llm_with_functions(const std::string& message) {
        if (message.empty() || waiting_for_response_.load()) {
            return;
        }
        if (!llm_configured_ || !llm_instance_) {
            refresh_llm_config();
        }
        if (!llm_configured_ || !llm_instance_) {
            return;
        }

        // Get available MCP functions and convert to Gemini function schemas
        std::vector<std::string> function_schemas;
        if (mcp_service_) {
            try {
                auto& active_persona = helpers::PersonaManager::instance().get_active_persona();
                auto has_mcp = [&](const std::string& cat) {
                    if (cat == "persona") {
                        return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "persona") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "deck") != active_persona.allowed_mcps.end();
                    }
                    if (cat == "adaptive_card" || cat == "deck") {
                        return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "deck") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "adaptive_card") != active_persona.allowed_mcps.end();
                    }
                    if (cat == "contacts" || cat == "directory") {
                        return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "contacts") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "directory") != active_persona.allowed_mcps.end();
                    }
                    if (cat == "mesh") {
                        return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "mesh") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "deck") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "system") != active_persona.allowed_mcps.end();
                    }
                    if (cat == "git" || cat == "github") {
                        return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "git") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "github") != active_persona.allowed_mcps.end() ||
                               std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), "editor") != active_persona.allowed_mcps.end();
                    }
                    return std::find(active_persona.allowed_mcps.begin(), active_persona.allowed_mcps.end(), cat) != active_persona.allowed_mcps.end();
                };

                auto functions = mcp_service_->get_available_functions();
                for (const auto& func : functions) {
                    std::string const cat = get_function_category(func);
                    if (!has_mcp(cat)) {
                        continue;
                    }

                    std::string const raw_schema = std::format(
                        "{{\"name\":\"{}\",\"description\":\"{}\",\"parameters\":{}}}",
                        func.name, 
                        func.description.empty() ? "Repository operation" : func.description,
                        func.schema.empty() ? "{\"type\":\"object\",\"properties\":{}}" : func.schema
                    );
                    
                    // Strip out control characters like newlines and tabs to ensure a clean JSON string
                    std::string schema;
                    schema.reserve(raw_schema.size());
                    for (char const c : raw_schema) {
                        if (c != '\n' && c != '\r' && c != '\t') {
                            schema.push_back(c);
                        }
                    }
                    
                    function_schemas.push_back(schema);
                    DEBUG_DEBUG("AI Chat: Added function schema for: " + func.name);
                }
            } catch (const std::exception& e) {
                DEBUG_ERROR("AI Chat: Error getting MCP functions: " + std::string(e.what()));
            }
        }

        // Also add schemas for the active persona's allowed personas
        try {
            auto& active_persona = helpers::PersonaManager::instance().get_active_persona();
            for (const auto& allowed_sub_name : active_persona.allowed_personas) {
                // Find the sub-persona to get its description
                const auto& personas = helpers::PersonaManager::instance().get_personas();
                const helpers::Persona* sub_p = nullptr;
                for (const auto& p : personas) {
                    if (p.name == allowed_sub_name) {
                        sub_p = &p;
                        break;
                    }
                }
                if (!sub_p) continue;

                std::string sub_func_name = sanitize_persona_name_for_tool(sub_p->name);
                std::string desc = "Delegates a task or asks a question to the Persona '" + sub_p->name + "'. Description: " + sub_p->description;
                std::string const schema = std::format(
                    "{{\"name\":\"{}\",\"description\":\"{}\",\"parameters\":{{\"type\":\"object\",\"properties\":{{\"message\":{{\"type\":\"string\",\"description\":\"The message, query, or instruction to send to the persona.\"}}}},\"required\":[\"message\"]}}}}",
                    sub_func_name, desc
                );
                function_schemas.push_back(schema);
                DEBUG_DEBUG("AI Chat: Added function schema for persona: " + sub_p->name);
            }
        } catch (const std::exception& e) {
            DEBUG_ERROR("AI Chat: Error getting allowed personas schemas: " + std::string(e.what()));
        }
        
        DEBUG_DEBUG("AI Chat: Sending message with " + std::to_string(function_schemas.size()) + " function schemas");
        
        // Pre-allocate space to avoid reallocations during conversation growth
        if (chat_history_.size() == chat_history_.max_size() - 2) {
            // Remove oldest messages if we're approaching container limits
            chat_history_.pop_front();
            message_cache_.pop_front();
        }

        try {
            // Add user message to history with move semantics
            chat_history_.emplace_back("user", message);
            
            // Add a new cache entry for the user message
            message_cache_.emplace_back();
            layout_dirty_ = true;
            
            waiting_for_response_.store(true);
            internal_turn_count_.store(0, std::memory_order_relaxed);
            scroll_to_bottom_.store(true);
            cancel_execution_.store(false);
            {
                std::lock_guard<std::mutex> const lock(active_tools_mutex_);
                active_tool_activities_.clear();
            }
            {
                std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                if (active_progress_monitor_) {
                    active_progress_monitor_->stop();
                    active_progress_monitor_.reset();
                }
                latest_progress_assessment_.reset();
                progress_assessment_history_.clear();
            }
            
            // Determine model and search mode before launching the thread (thread-safe capture)
            std::string model_name = current_llm_settings_.model_name;
            std::string search_mode_str;
            bool const allow_search = helpers::PersonaManager::instance().get_active_persona().enable_search;
            if ((current_llm_settings_.provider == helpers::LLMConfig::Provider::GROK || 
                 current_llm_settings_.provider == helpers::LLMConfig::Provider::GEMINI) && allow_search) {
                search_mode_str = "on";
            }
            
            // Launch response generation asynchronously to prevent UI blocking
            std::thread([this, function_schemas, message, model_name, search_mode_str]() {
                std::shared_ptr<helpers::AIProgressMonitor> monitor;
                struct MonitorCleanupGuard {
                    ai_chat* self;
                    std::shared_ptr<helpers::AIProgressMonitor>& mon;
                    ~MonitorCleanupGuard() {
                        if (mon) {
                            mon->stop();
                        }
                        std::lock_guard<std::mutex> const lock(self->progress_monitor_mutex_);
                        if (self->active_progress_monitor_ == mon) {
                            self->active_progress_monitor_.reset();
                        }
                    }
                } cleanup_guard{this, monitor};

                try {
                    auto& active_persona = helpers::PersonaManager::instance().get_active_persona();
                    auto target_config = helpers::LLMConfig::get_current_config();
                    std::string const active_model_name = target_config.model_name;

                    helpers::AIProgressMonitor::Options mon_opts;
                    mon_opts.channel_name = "ai_chat";
                    mon_opts.active_persona_name = active_persona.name;
                    mon_opts.active_model_name = active_model_name;
                    mon_opts.user_request = message;
                    mon_opts.on_progress = [this](const helpers::ProgressAssessment& assessment) {
                        {
                            std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                            latest_progress_assessment_ = assessment;
                            progress_assessment_history_.push_back(assessment);
                        }
                        if (debug_mode_) {
                            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                            chat_history_.emplace_back("debug", helpers::format_progress_message_for_channel(assessment, "ai_chat"));
                            message_cache_.emplace_back();
                        }
                        layout_dirty_ = true;
                        scroll_to_bottom_.store(true);
                    };
                    mon_opts.on_error_or_timeout = [this](const helpers::ErrorTransmissionReport& report) {
                        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                        chat_history_.emplace_back("assistant", report.formatted_channel_message);
                        message_cache_.emplace_back();
                        layout_dirty_ = true;
                        scroll_to_bottom_.store(true);
                    };

                    monitor = std::make_shared<helpers::AIProgressMonitor>(std::move(mon_opts));
                    {
                        std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                        active_progress_monitor_ = monitor;
                    }
                    monitor->start();

                    auto local_llm_opt = helpers::LLMConfig::create_llm_instance();
                    fallback_active_.store(false);
                    serving_model_name_ = active_model_name;
                    if (!local_llm_opt) {
                        throw std::runtime_error("LLM configuration is incomplete");
                    }
                    auto& local_llm = *local_llm_opt;
                    
                    // Inject current local date and time so the model knows what "today" is
                    auto now = std::chrono::system_clock::now();
                    auto now_time_t = std::chrono::system_clock::to_time_t(now);
                    std::tm const now_tm = *std::localtime(&now_time_t);
                    char time_buf[64];
                    std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &now_tm);
                    std::string const time_instr = std::format("The current local date and time is: {}. Use this to understand relative dates like 'today', 'tomorrow', 'yesterday', 'this week', etc.", std::string(time_buf));
                    local_llm.add_instructions(time_instr);

                    // Set system instructions based on persona and its allowed MCPs
                    local_llm.set_thinking_level(active_persona.get_effective_thinking_level());
                    local_llm.add_instructions(active_persona.system_prompt);
                    
                    std::string const modular_instr = get_modular_mcp_instructions(active_persona.allowed_mcps);
                    if (!modular_instr.empty()) {
                        local_llm.add_instructions(modular_instr);
                    }
                    std::string const ws_rules = helpers::load_workspace_rules("", message);
                    if (!ws_rules.empty()) {
                        local_llm.add_instructions(ws_rules);
                    }

                    // Create conversion from our message format to the format expected by sendMessage with mutex protection
                    std::vector<std::pair<std::string, std::string>> raw_conversation;
                    std::string current_summary;
                    {
                        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                        for (const auto& chat_msg : chat_history_) {
                            if (chat_msg.first == "user" || chat_msg.first == "assistant") {
                                raw_conversation.emplace_back(chat_msg.first, chat_msg.second);
                            }
                        }
                        current_summary = context_summary_;
                    }

                    // Compact conversation history if turns exceed persona threshold
                    auto compaction_result = helpers::ContextCompactor::compact(
                        raw_conversation,
                        active_persona,
                        current_summary,
                        [&](const std::string& prompt, const std::string& text_to_summarize) -> std::string {
                            try {
                                auto summary_llm = helpers::LLMConfig::create_llm_instance();
                                if (!summary_llm) return "";
                                auto sum_fetcher = std::make_shared<http::fetch>(30);
                                sum_fetcher->set_max_retries(1);
                                auto cfg = helpers::LLMConfig::get_current_config();
                                summary_llm->add_instructions(prompt);
                                auto sum_resp = summary_llm->sendMessage(
                                    "Please summarize the following conversation history concisely:\n\n" + text_to_summarize,
                                    [sum_fetcher](const std::string& u, const std::string& b, auto hdr) {
                                        return sum_fetcher->post(u, b, hdr);
                                    },
                                    "user",
                                    cfg.model_name,
                                    "",
                                    0.1f
                                );
                                if (!sum_resp.choices.empty() && !sum_resp.choices[0].message.content.empty()) {
                                    return sum_resp.choices[0].message.content;
                                }
                            } catch (const std::exception& e) {
                                LOG_COMPONENT("AIChat", LOG_LEVEL_WARN, std::format("LLM summarization failed: {}. Falling back to structured summarizer.", e.what()));
                            }
                            return "";
                        }
                    );

                    if (compaction_result.was_compacted) {
                        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                        context_summary_ = compaction_result.summary;
                        compacted_turns_count_ = compaction_result.compacted_turns;
                    }

                    std::vector<std::pair<std::string, std::string>> conversation_for_llm = std::move(compaction_result.compacted_conversation);
                    
                    // Try to use function calling if we have a Gemini adapter directly
                    auto fetcher = std::make_shared<http::fetch>(ai_request_timeout_seconds_);
                    fetcher->set_max_retries(2);
                    fetcher->set_retry_delay_seconds(2);
                    ignacionr::ChatCompletion chat_completion;
                    try {
                        chat_completion = std::visit([&](auto& adapter_ptr) -> ignacionr::ChatCompletion {
                            return adapter_ptr->sendMessageWithFunctionCalling(
                                message,
                                [fetcher, log_requests = log_requests_](const std::string& url, const std::string& body, auto header_setter) {
                                    if (log_requests) {
                                        std::cerr << "[LLM Request] URL: " << url << "\n[LLM Request Body]: " << body << "\n";
                                    }
                                    auto response = fetcher->post(url, body, header_setter);
                                    if (log_requests) {
                                        std::cerr << "[LLM Response]: " << response << "\n";
                                    }
                                    return response;
                                },
                                [this, monitor](const std::string& func_name, const std::string& func_args_json) -> std::string {
                                    std::string res = execute_function_with_debug(func_name, func_args_json, 1);
                                    uint32_t const turns = internal_turn_count_.fetch_add(1, std::memory_order_relaxed) + 1;
                                    if (monitor) {
                                        monitor->record_turn_completed(turns);
                                    }
                                    return res;
                                },
                                "user", active_model_name, search_mode_str, active_persona.temperature, &conversation_for_llm, &function_schemas,
                                active_persona.get_effective_thinking_level(),
                                active_persona.max_tool_iterations,
                                active_persona.max_output_tokens
                            );
                        }, local_llm.instance_);
                    } catch (const std::exception& primary_err) {
                        std::string const err_str = primary_err.what();
                        bool fallback_succeeded = false;
                        if (err_str.find("429") != std::string::npos || err_str.find("RESOURCE_EXHAUSTED") != std::string::npos || err_str.find("quota") != std::string::npos) {
                            LOG_COMPONENT("AIChat", LOG_LEVEL_WARN, std::format("Primary LLM rate limited or quota exhausted: {}. Checking for configured fallbacks...", err_str));
                            std::vector<std::string> fallbacks = {"Gemini Flash", "OpenAI GPT-4", "Local MLX"};
                            if (helpers::LLMConfig::is_configured("Grok Default")) {
                                fallbacks.push_back("Grok Default");
                            }
                            for (const auto& fb_name : fallbacks) {
                                if (fb_name == target_config.config_name) continue;
                                if (!helpers::LLMConfig::is_configured(fb_name)) continue;
                                auto fb_settings = helpers::LLMConfig::get_current_config(fb_name);
                                if (fb_settings.api_key.empty() && fb_settings.provider != helpers::LLMConfig::Provider::CUSTOM) continue;

                                LOG_COMPONENT("AIChat", LOG_LEVEL_INFO, std::format("Attempting fallback to '{}'...", fb_name));
                                try {
                                    auto fallback_llm_opt = helpers::LLMConfig::create_llm_instance(fb_name);
                                    if (!fallback_llm_opt) continue;
                                    auto& fallback_llm = *fallback_llm_opt;
                                    fallback_llm.add_instructions(time_instr);
                                    fallback_llm.add_instructions(active_persona.system_prompt);
                                    if (!modular_instr.empty()) fallback_llm.add_instructions(modular_instr);
                                    if (!ws_rules.empty()) fallback_llm.add_instructions(ws_rules);
                                    if (monitor) {
                                        monitor->set_active_model(fb_settings.model_name);
                                    }

                                    chat_completion = std::visit([&](auto& adapter_ptr) -> ignacionr::ChatCompletion {
                                        return adapter_ptr->sendMessageWithFunctionCalling(
                                            message,
                                            [fetcher, log_requests = log_requests_](const std::string& url, const std::string& body, auto header_setter) {
                                                if (log_requests) {
                                                    std::cerr << "[Fallback Request] URL: " << url << "\n[Fallback Body]: " << body << "\n";
                                                }
                                                return fetcher->post(url, body, header_setter);
                                            },
                                            [this, monitor](const std::string& func_name, const std::string& func_args_json) -> std::string {
                                                std::string res = execute_function_with_debug(func_name, func_args_json, 1);
                                                uint32_t const turns = internal_turn_count_.fetch_add(1, std::memory_order_relaxed) + 1;
                                                if (monitor) {
                                                    monitor->record_turn_completed(turns);
                                                }
                                                return res;
                                            },
                                            "user", fb_settings.model_name, search_mode_str, active_persona.temperature, &conversation_for_llm, &function_schemas,
                                            active_persona.get_effective_thinking_level(),
                                            active_persona.max_tool_iterations,
                                            active_persona.max_output_tokens
                                        );
                                    }, fallback_llm.instance_);

                                    if (!chat_completion.choices.empty()) {
                                        fallback_succeeded = true;
                                        fallback_active_.store(true);
                                        serving_model_name_ = fb_settings.model_name;
                                        last_fallback_info_ = std::format("{} ({})", fb_name, fb_settings.model_name);
                                        break;
                                    }
                                } catch (const std::exception& fb_err) {
                                    LOG_COMPONENT("AIChat", LOG_LEVEL_WARN, std::format("Fallback to '{}' failed: {}", fb_name, fb_err.what()));
                                }
                            }
                        }
                        if (!fallback_succeeded) {
                            throw;
                        }
                    }
                    
                    // Process the response (with guaranteed retransmission of cancellation or empty replies)
                    if (cancel_execution_.load()) {
                        if (monitor) {
                            monitor->notify_cancelled("Execution cancelled by user.");
                        }
                    } else if (!chat_completion.choices.empty() && !chat_completion.choices[0].message.content.empty()) {
                        if (monitor) {
                            monitor->mark_completed();
                        }
                        const auto& response = chat_completion.choices[0].message.content;
                        
                        // Add AI response to history with mutex protection
                        {
                            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                            chat_history_.emplace_back("assistant", response);
                            message_cache_.emplace_back();
                            layout_dirty_ = true;
                        }
                        maybe_speak_reply(response);
                    } else {
                        if (monitor) {
                            monitor->notify_error_or_timeout("Empty response returned by LLM provider", helpers::ExecutionFailureKind::EmptyResponse);
                        } else {
                            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                            chat_history_.emplace_back("assistant", "⚠️ [Empty Response] LLM provider returned no content.");
                            message_cache_.emplace_back();
                            layout_dirty_ = true;
                        }
                    }
                    
                } catch (const std::exception& e) {
                    if (monitor) {
                        monitor->notify_error_or_timeout(e.what());
                    } else {
                        std::string const error_msg = "Error: " + std::string(e.what());
                        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                        chat_history_.emplace_back("assistant", error_msg);
                        message_cache_.emplace_back();
                        layout_dirty_ = true;
                    }
                } catch (...) {
                    if (monitor) {
                        monitor->notify_error_or_timeout("Unknown exception occurred", helpers::ExecutionFailureKind::UnhandledException);
                    }
                }
                
                waiting_for_response_.store(false);
                clear_input_on_response_.store(true);
                scroll_to_bottom_.store(true);
            }).detach();
            
        } catch (const std::exception& e) {
            waiting_for_response_.store(false);
            std::string const error_msg = "Failed to send message: " + std::string(e.what());
            chat_history_.emplace_back("assistant", error_msg);
            message_cache_.emplace_back();
            layout_dirty_ = true;
        }
    }

    void ai_chat::send_message_to_llm(const std::string& message) {
        if (message.empty() || waiting_for_response_.load() || !llm_configured_ || !llm_instance_) {
            return;
        }
        
        // Pre-allocate space to avoid reallocations during conversation growth
        if (chat_history_.size() == chat_history_.max_size() - 2) {
            // Remove oldest messages if we're approaching container limits
            chat_history_.pop_front();
            message_cache_.pop_front();
        }
        
        try {
            // Add user message to history with move semantics
            chat_history_.emplace_back("user", message);
            
            // Add cache entry for the new message
            message_cache_.emplace_back();
            layout_dirty_ = true;
            
            scroll_to_bottom_.store(true);
            waiting_for_response_.store(true);
            internal_turn_count_.store(0, std::memory_order_relaxed);
            cancel_execution_.store(false);
            {
                std::lock_guard<std::mutex> const lock(active_tools_mutex_);
                active_tool_activities_.clear();
            }
            
            // Create shared context for the async operation to ensure memory safety
            auto async_context = std::make_shared<AsyncRequestContext>();
            async_context->user_message = message; // Copy the message safely
            async_context->llm_settings = current_llm_settings_; // Copy settings
            async_context->allow_search = helpers::PersonaManager::instance().get_active_persona().enable_search;
            async_context->temperature = helpers::PersonaManager::instance().get_active_persona().temperature;
            
            // Copy conversation history safely for async operation
            async_context->conversation_snapshot.reserve(chat_history_.size());
            for (const auto& msg : chat_history_) {
                if (msg.first == "user" || msg.first == "assistant") {
                    async_context->conversation_snapshot.emplace_back(msg.first, msg.second);
                }
            }

            auto compaction_result = helpers::ContextCompactor::compact(
                async_context->conversation_snapshot,
                helpers::PersonaManager::instance().get_active_persona(),
                context_summary_
            );
            if (compaction_result.was_compacted) {
                context_summary_ = compaction_result.summary;
                compacted_turns_count_ = compaction_result.compacted_turns;
            }
            async_context->conversation_snapshot = std::move(compaction_result.compacted_conversation);
            
            // Create a shared fetcher instance for this request to avoid accessing member fetcher_
            async_context->fetcher = std::make_shared<http::fetch>(ai_request_timeout_seconds_);
            async_context->fetcher->set_max_retries(3);
            
            // Create a new LLM instance for this async operation rather than copying the existing one
            auto async_llm_instance = helpers::LLMConfig::create_llm_instance();
            if (!async_llm_instance) {
                throw std::runtime_error("Failed to create LLM instance for async operation");
            }
            
            // Add persona instructions
            auto& active_persona = helpers::PersonaManager::instance().get_active_persona();
            async_llm_instance->set_thinking_level(active_persona.get_effective_thinking_level());
            async_llm_instance->add_instructions(active_persona.system_prompt);
            std::string const modular_instr = get_modular_mcp_instructions(active_persona.allowed_mcps);
            if (!modular_instr.empty()) {
                async_llm_instance->add_instructions(modular_instr);
            }
            std::string const ws_rules = helpers::load_workspace_rules("", message);
            if (!ws_rules.empty()) {
                async_llm_instance->add_instructions(ws_rules);
            }
            
            async_context->llm_instance_copy = std::move(*async_llm_instance);
            
            // Start async request with proper memory management
            pending_response_ = std::make_optional(std::async(std::launch::async, [this, context = std::move(async_context)]() {
                std::shared_ptr<helpers::AIProgressMonitor> monitor;
                struct MonitorCleanupGuard {
                    ai_chat* self;
                    std::shared_ptr<helpers::AIProgressMonitor>& mon;
                    ~MonitorCleanupGuard() {
                        if (mon) {
                            mon->stop();
                        }
                        std::lock_guard<std::mutex> const lock(self->progress_monitor_mutex_);
                        if (self->active_progress_monitor_ == mon) {
                            self->active_progress_monitor_.reset();
                        }
                    }
                } cleanup_guard{this, monitor};

                try {
                    if (!context || !context->fetcher) {
                        throw std::runtime_error("Invalid async context");
                    }

                    helpers::AIProgressMonitor::Options mon_opts;
                    mon_opts.channel_name = "ai_chat";
                    mon_opts.active_persona_name = helpers::PersonaManager::instance().get_active_persona().name;
                    mon_opts.active_model_name = context->llm_settings.model_name;
                    mon_opts.user_request = context->user_message;
                    mon_opts.recent_conversation = context->conversation_snapshot;
                    mon_opts.on_progress = [this](const helpers::ProgressAssessment& assessment) {
                        {
                            std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                            latest_progress_assessment_ = assessment;
                            progress_assessment_history_.push_back(assessment);
                        }
                        layout_dirty_ = true;
                        scroll_to_bottom_.store(true);
                    };
                    mon_opts.on_error_or_timeout = [this](const helpers::ErrorTransmissionReport& report) {
                        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                        chat_history_.emplace_back("assistant", report.formatted_channel_message);
                        message_cache_.emplace_back();
                        layout_dirty_ = true;
                        scroll_to_bottom_.store(true);
                    };

                    monitor = std::make_shared<helpers::AIProgressMonitor>(std::move(mon_opts));
                    {
                        std::lock_guard<std::mutex> const lock(progress_monitor_mutex_);
                        active_progress_monitor_ = monitor;
                    }
                    monitor->start();
                    
                    // Determine search mode (only for Grok) using copied settings
                    std::string search_mode_str;
                    if (context->llm_settings.provider == helpers::LLMConfig::Provider::GROK && context->allow_search) {
                        search_mode_str = "on";
                    }
                    
                    auto const t_start = std::chrono::steady_clock::now();
                    auto response = context->llm_instance_copy.sendMessage(
                        context->user_message, 
                        [fetcher = context->fetcher, log_requests = log_requests_](const std::string& url, const std::string& data, auto header_client) {
                            if (log_requests) {
                                std::cerr << "[LLM Request] URL: " << url << "\n[LLM Request Body]: " << data << "\n";
                            }
                            // Capture fetcher by value to ensure it stays alive
                            auto res = fetcher->post(url, data, header_client);
                            if (log_requests) {
                                std::cerr << "[LLM Response]: " << res << "\n";
                            }
                            return res;
                        },
                        "user", 
                        context->llm_settings.model_name, 
                        search_mode_str, 
                        context->temperature, 
                        &context->conversation_snapshot
                    );
                    auto const t_end = std::chrono::steady_clock::now();
                    last_response_latency_ms_ = std::chrono::duration<double, std::milli>(t_end - t_start).count();
                    total_queries_++;
                    
                    // Extract message content safely with bounds checking
                    if (!response.choices.empty() && !response.choices[0].message.content.empty()) {
                        if (monitor) {
                            monitor->mark_completed();
                        }
                        std::string reply = response.choices[0].message.content;
                        const std::string reply_for_tts = reply;
                        {
                            std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                            chat_history_.emplace_back("assistant", std::move(reply));
                            message_cache_.emplace_back();
                            layout_dirty_ = true;
                        }
                        maybe_speak_reply(reply_for_tts);
                    } else if (monitor) {
                        monitor->notify_error_or_timeout("Empty response received", helpers::ExecutionFailureKind::EmptyResponse);
                    }
                    
                } catch (const std::bad_alloc&) {
                    if (monitor) {
                        monitor->notify_error_or_timeout("Memory allocation error");
                    }
                } catch (const std::runtime_error& e) {
                    if (monitor) {
                        monitor->notify_error_or_timeout(e.what());
                    }
                } catch (const std::exception& e) {
                    if (monitor) {
                        monitor->notify_error_or_timeout(std::string("Error [") + typeid(e).name() + "]: " + e.what());
                    }
                } catch (...) {
                    if (monitor) {
                        monitor->notify_error_or_timeout("Unknown error occurred", helpers::ExecutionFailureKind::UnhandledException);
                    }
                }
                
                waiting_for_response_.store(false);
                clear_input_on_response_.store(true);
                scroll_to_bottom_.store(true);
            }));
            
        } catch (const std::exception& e) {
            // Handle synchronous errors
            chat_history_.emplace_back("assistant", std::string("Error starting request: ") + e.what());
            message_cache_.emplace_back();
            layout_dirty_ = true;
            waiting_for_response_.store(false);
        }
    }

    void ai_chat::process_pending_response() {
        if (pending_response_ && pending_response_->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                pending_response_->get(); // This will rethrow any exception from the async task
            } catch (const std::exception& e) {
                // Log or handle any unhandled exceptions from the async task
                std::lock_guard<std::mutex> const lock(chat_history_mutex_);
                chat_history_.emplace_back("assistant", std::string("Async task error: ") + e.what());
                message_cache_.emplace_back();
                layout_dirty_ = true;
            }
            
            pending_response_.reset();
            // Clear input text and set focus flag after a response is received
            input_text_.clear();
            reclaim_focus_ = true;
        }
    }

    void ai_chat::recalculate_layout(float width_for_content, bool force_all) {
        std::lock_guard<std::mutex> const lock(chat_history_mutex_);
        
        // Ensure cache matches history size with exception safety
        try {
            while (message_cache_.size() < chat_history_.size()) {
                message_cache_.emplace_back();
            }
        } catch (const std::bad_alloc&) {
            // If we can't allocate cache entries, skip layout recalculation
            return;
        }
        
        // Get the actual available width within the child window
        // Account for scrollbar that may appear when content overflows vertically
        float available_width = width_for_content;
        if (available_width <= 0) {
            available_width = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize - 20.0f;
        }
        
        const ImVec2 padding(10.0f, 8.0f);
        // Make max width more conservative to prevent horizontal overflow
        const float max_width = available_width * 0.92f;  // Use 92% of available width to avoid wasted margin
        const float min_width = available_width * 0.10f;  
        const float line_height = ImGui::GetTextLineHeightWithSpacing();
        const float separator_height = ImGui::GetStyle().ItemSpacing.y + 1.0f;
        
        for (size_t i = 0; i < chat_history_.size() && i < message_cache_.size(); ++i) {
            const auto& message = chat_history_[i];
            auto& cache = message_cache_[i];
            
            if (force_all) {
                cache.needs_recalc = true;
            }
            
            if (!cache.needs_recalc) continue;
            
            bool const is_user = message.first == "user";
            float message_height = 0.0f;
            if (is_user) {
                // For user messages, simple plain text CalcTextSize is perfectly accurate
                const float max_text_width = max_width - padding.x * 2.0f - 24.0f;
                ImVec2 const text_size = ImGui::CalcTextSize(message.second.c_str(), nullptr, true, max_text_width);
                message_height = std::max(text_size.y, line_height);
                cache.content_width = std::clamp(text_size.x + padding.x * 2.0f + 24.0f, min_width, max_width);
            } else {
                // For assistant messages, calculate height line-by-line to handle markdown features correctly
                std::istringstream lines_stream{message.second};
                std::string md_line;
                bool in_code_block = false;
                float accumulated_height = 0.0f;
                float max_line_width = 0.0f;
                
                const float max_text_width = max_width - padding.x * 2.0f - 24.0f;
                
                while (std::getline(lines_stream, md_line)) {
                    // 1. Code fence toggle
                    if (md_line.starts_with("```")) {
                        in_code_block = !in_code_block;
                        accumulated_height += ImGui::GetStyle().ItemSpacing.y;
                        continue;
                    }
                    
                    if (in_code_block) {
                        // Code lines are pre-formatted, but can still wrap if extremely long.
                        // Usually they render as-is.
                        ImVec2 const size = ImGui::CalcTextSize(md_line.c_str(), nullptr, true, max_text_width);
                        accumulated_height += std::max(size.y, line_height) + ImGui::GetStyle().ItemSpacing.y;
                        max_line_width = std::max(max_line_width, size.x);
                        continue;
                    }
                    
                    // 2. Headings
                    if (md_line.starts_with("# ")) {
                        std::string_view const content = std::string_view{md_line}.substr(2);
                        ImVec2 const size = ImGui::CalcTextSize(content.data(), content.data() + content.size(), true, max_text_width);
                        accumulated_height += std::max(size.y, line_height) + separator_height + ImGui::GetStyle().ItemSpacing.y * 2.0f;
                        max_line_width = std::max(max_line_width, size.x);
                        continue;
                    }
                    if (md_line.starts_with("## ")) {
                        // SeparatorText
                        accumulated_height += line_height + ImGui::GetStyle().ItemSpacing.y * 3.0f;
                        continue;
                    }
                    if (md_line.starts_with("### ") || md_line.starts_with("#### ") || md_line.starts_with("##### ") || md_line.starts_with("###### ")) {
                        std::string_view content = md_line;
                        while (!content.empty() && content.front() == '#') content.remove_prefix(1);
                        while (!content.empty() && content.front() == ' ') content.remove_prefix(1);
                        ImVec2 const size = ImGui::CalcTextSize(content.data(), content.data() + content.size(), true, max_text_width);
                        accumulated_height += std::max(size.y, line_height) + ImGui::GetStyle().ItemSpacing.y;
                        max_line_width = std::max(max_line_width, size.x);
                        continue;
                    }
                    
                    // 3. Horizontal rule
                    if (md_line == "---" || md_line == "***" || md_line == "___") {
                        accumulated_height += separator_height + ImGui::GetStyle().ItemSpacing.y;
                        continue;
                    }
                    
                    // 4. Blockquotes
                    if (md_line.starts_with("> ")) {
                        std::string_view const content = std::string_view{md_line}.substr(2);
                        // Indent reduces available width by 20.0f
                        float const wrap_w = std::max(max_text_width - 20.0f, 50.0f);
                        ImVec2 const size = ImGui::CalcTextSize(content.data(), content.data() + content.size(), true, wrap_w);
                        accumulated_height += std::max(size.y, line_height) + ImGui::GetStyle().ItemSpacing.y;
                        max_line_width = std::max(max_line_width, size.x + 20.0f);
                        continue;
                    }
                    
                    // 5. Unordered / Ordered Bullets (including indented)
                    bool is_bullet = false;
                    std::string_view bullet_content;
                    std::string_view trimmed_bullet = md_line;
                    while (!trimmed_bullet.empty() && (trimmed_bullet.front() == ' ' || trimmed_bullet.front() == '\t')) {
                        trimmed_bullet.remove_prefix(1);
                    }
                    if (trimmed_bullet.starts_with("- ") || trimmed_bullet.starts_with("* ")) {
                        is_bullet = true;
                        bullet_content = trimmed_bullet.substr(2);
                    } else {
                        // Check for ordered list "1. "
                        const std::size_t dot = trimmed_bullet.find(". ");
                        if (dot != std::string::npos && dot > 0 && dot < 5) {
                            bool all_digits = true;
                            for (std::size_t idx = 0; idx < dot; ++idx) {
                                if (trimmed_bullet[idx] < '0' || trimmed_bullet[idx] > '9') { all_digits = false; break; }
                            }
                            if (all_digits) {
                                is_bullet = true;
                                bullet_content = trimmed_bullet.substr(dot + 2);
                            }
                        }
                    }
                    
                    if (is_bullet) {
                        // Bullet spacing reduces wrap width by 24.0f
                        float const wrap_w = std::max(max_text_width - 24.0f, 50.0f);
                        ImVec2 const size = ImGui::CalcTextSize(bullet_content.data(), bullet_content.data() + bullet_content.size(), true, wrap_w);
                        accumulated_height += std::max(size.y, line_height) + ImGui::GetStyle().ItemSpacing.y;
                        max_line_width = std::max(max_line_width, size.x + 24.0f);
                        continue;
                    }
                    
                    // 6. Tables
                    if (md_line.starts_with("|")) {
                        // Delimiter rows don't add visible height, but table rows do.
                        // CellPadding.y * 2 + border/spacing
                        accumulated_height += line_height + ImGui::GetStyle().CellPadding.y * 2.0f + 4.0f;
                        continue;
                    }
                    
                    // 7. Empty line
                    if (md_line.empty()) {
                        accumulated_height += ImGui::GetStyle().ItemSpacing.y;
                        continue;
                    }
                    
                    // 8. Normal paragraph
                    ImVec2 const size = ImGui::CalcTextSize(md_line.c_str(), nullptr, true, max_text_width);
                    accumulated_height += std::max(size.y, line_height) + ImGui::GetStyle().ItemSpacing.y;
                    max_line_width = std::max(max_line_width, size.x);
                }
                
                message_height = accumulated_height;
                cache.content_width = std::clamp(max_line_width + padding.x * 2.0f + 24.0f, min_width, max_width);
            }
            
            cache.text_width = cache.content_width - padding.x * 2.0f;
            
            // Calculate total bubble height with comfortable safety margin
            cache.bubble_height = line_height + separator_height + message_height + 
                                padding.y * 2.0f + ImGui::GetStyle().ItemSpacing.y + (is_user ? 0.0f : 12.0f);
            
            // Generate unique child ID using message index for better stability
            cache.child_id = "msg_bubble_" + std::to_string(i);
            
            cache.needs_recalc = false;
        }
    }

    std::vector<card::card_performance_metric> ai_chat::get_performance_measurements() const {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(chat_history_mutex_));
        metric_msg_count_str_ = std::format("{} messages", chat_history_.size());
        metric_latency_str_ = last_response_latency_ms_.load() > 0.0 ? std::format("{:.1f} ms", last_response_latency_ms_.load()) : "N/A";
        metric_queries_str_ = std::format("{}", total_queries_.load());

        return {
            {"Chat history length", metric_msg_count_str_},
            {"Last response latency", metric_latency_str_},
            {"Total queries", metric_queries_str_}
        };
    }

} // namespace rouen::cards
