/**
 * Test: GeminiAdapterTest
 * Purpose: Validates that the GeminiAdapter correctly serializes conversations, 
 *          function calls, and function responses into Gemini API request payloads.
 * Category: Feature
 */

// 1. Standard headers first to prevent macro pollution
#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <optional>
#include <chrono>
#include <thread>
#include <stdexcept>
#include <ranges>

// 2. GTest and dependency headers
#include <gtest/gtest.h>

// 3. Glaze and project headers before macro definitions
#include "../src/helpers/glaze_include.hpp"
#include "../src/helpers/config_service.hpp"
#include "../src/helpers/process_helper.hpp"

// 4. Define private public with warning suppression for whitebox test access
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif

#define private public

#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include "../src/helpers/gemini_adapter.hpp"
#include "../src/hosts/llm_host.hpp"

using namespace rouen::helpers;

TEST(GeminiAdapterTest, SerializesTextMessageCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    conversation.emplace_back("user", "Hello Gemini");
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    // Parse the generated JSON back to verify its structure
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    ASSERT_TRUE(doc.contains("contents"));
    auto contents = doc["contents"];
    ASSERT_EQ(contents.size(), 1u);
    
    auto first_msg = contents[0];
    EXPECT_EQ(first_msg["role"].get<std::string>(), "user");
    
    auto parts = first_msg["parts"];
    ASSERT_EQ(parts.size(), 1u);
    EXPECT_EQ(parts[0]["text"].get<std::string>(), "Hello Gemini");
}

TEST(GeminiAdapterTest, SerializesGenerationConfigWithoutTemperature) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    conversation.emplace_back("user", "Hello Gemini");
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    ASSERT_TRUE(doc.contains("generationConfig"));
    auto gen_config = doc["generationConfig"];
    EXPECT_TRUE(gen_config.contains("maxOutputTokens"));
    EXPECT_EQ(gen_config["maxOutputTokens"].get<double>(), 4096.0);
    
    // Ensure deprecated parameters are completely omitted
    EXPECT_FALSE(gen_config.contains("temperature"));
    EXPECT_FALSE(gen_config.contains("top_p"));
    EXPECT_FALSE(gen_config.contains("top_k"));
    EXPECT_FALSE(gen_config.contains("thinking_budget"));
}

TEST(GeminiAdapterTest, SerializesThinkingLevelWhenSpecified) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    conversation.emplace_back("user", "Hello Gemini");
    
    // When thinking_level is set on adapter
    adapter.set_thinking_level("high");
    EXPECT_EQ(adapter.get_thinking_level(), "high");
    std::string request_high = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc_high;
    auto err_high = glz::read_json(doc_high, request_high);
    ASSERT_FALSE(err_high) << glz::format_error(err_high, request_high);
    ASSERT_TRUE(doc_high.contains("generationConfig"));
    EXPECT_TRUE(doc_high["generationConfig"].contains("thinkingConfig"));
    EXPECT_EQ(doc_high["generationConfig"]["thinkingConfig"]["thinkingBudget"].get<double>(), 4096.0);
    EXPECT_FALSE(doc_high["generationConfig"].contains("thinking_level"));
    EXPECT_FALSE(doc_high["generationConfig"].contains("temperature"));

    // When thinking_level is explicitly passed to build_gemini_request
    std::string request_override = adapter.build_gemini_request(conversation, 0.5f, false, "minimal");
    glz::json_t doc_override;
    auto err_override = glz::read_json(doc_override, request_override);
    ASSERT_FALSE(err_override) << glz::format_error(err_override, request_override);
    EXPECT_TRUE(doc_override["generationConfig"].contains("thinkingConfig"));
    EXPECT_EQ(doc_override["generationConfig"]["thinkingConfig"]["thinkingBudget"].get<double>(), 512.0);

    // When thinking_level is cleared/empty
    adapter.set_thinking_level("");
    std::string request_empty = adapter.build_gemini_request(conversation, 0.5f, false);
    glz::json_t doc_empty;
    auto err_empty = glz::read_json(doc_empty, request_empty);
    ASSERT_FALSE(err_empty) << glz::format_error(err_empty, request_empty);
    EXPECT_FALSE(doc_empty["generationConfig"].contains("thinkingConfig"));
    EXPECT_FALSE(doc_empty["generationConfig"].contains("thinking_level"));
}

TEST(GeminiAdapterTest, SerializesFunctionCallCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "model";
    msg.content = "I need to run a command.";
    msg.function_calls.push_back({"run_local_command", "{\"command\":\"git status\"}", "", ""});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    ASSERT_EQ(contents.size(), 1u);
    
    auto first_msg = contents[0];
    EXPECT_EQ(first_msg["role"].get<std::string>(), "model");
    
    auto parts = first_msg["parts"];
    ASSERT_EQ(parts.size(), 2u); // One text part, one functionCall part
    
    EXPECT_EQ(parts[0]["text"].get<std::string>(), "I need to run a command.");
    
    auto func_call = parts[1]["functionCall"];
    EXPECT_EQ(func_call["name"].get<std::string>(), "run_local_command");
    
    auto args = func_call["args"];
    EXPECT_EQ(args["command"].get<std::string>(), "git status");
}

TEST(GeminiAdapterTest, SerializesFunctionResponseCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "function";
    msg.function_responses.push_back({"run_local_command", "{\"success\":true,\"output\":\"on branch main\"}"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    ASSERT_EQ(contents.size(), 1u);
    
    auto first_msg = contents[0];
    EXPECT_EQ(first_msg["role"].get<std::string>(), "user"); // function/tool maps to role "user"
    
    auto parts = first_msg["parts"];
    ASSERT_EQ(parts.size(), 1u);
    
    auto func_resp = parts[0]["functionResponse"];
    EXPECT_EQ(func_resp["name"].get<std::string>(), "run_local_command");
    
    auto response_val = func_resp["response"];
    EXPECT_TRUE(response_val["success"].get<bool>());
    EXPECT_EQ(response_val["output"].get<std::string>(), "on branch main");
}

TEST(GeminiAdapterTest, SerializesRawFunctionResponseCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "function";
    msg.function_responses.push_back({"run_local_command", "some raw non-json text response"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    auto first_msg = contents[0];
    auto parts = first_msg["parts"];
    auto func_resp = parts[0]["functionResponse"];
    
    EXPECT_EQ(func_resp["name"].get<std::string>(), "run_local_command");
    EXPECT_EQ(func_resp["response"]["result"].get<std::string>(), "some raw non-json text response");
}

TEST(GeminiAdapterTest, SerializesBracketedNonJsonResponseCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "function";
    msg.function_responses.push_back({"terminal", "[Command returned no output]"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    auto first_msg = contents[0];
    auto parts = first_msg["parts"];
    auto func_resp = parts[0]["functionResponse"];
    
    EXPECT_EQ(func_resp["name"].get<std::string>(), "terminal");
    EXPECT_EQ(func_resp["response"]["result"].get<std::string>(), "[Command returned no output]");
}

TEST(GeminiAdapterTest, SerializesBracedNonJsonResponseCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "function";
    msg.function_responses.push_back({"code_read_file", "{\n  int x = 42;\n}"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    auto first_msg = contents[0];
    auto parts = first_msg["parts"];
    auto func_resp = parts[0]["functionResponse"];
    
    EXPECT_EQ(func_resp["name"].get<std::string>(), "code_read_file");
    EXPECT_EQ(func_resp["response"]["result"].get<std::string>(), "{\n  int x = 42;\n}");
}

TEST(GeminiAdapterTest, SerializesValidJsonArrayResponseCorrectly) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "function";
    msg.function_responses.push_back({"list_files", "[\"file1.txt\", \"file2.txt\"]"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    auto first_msg = contents[0];
    auto parts = first_msg["parts"];
    auto func_resp = parts[0]["functionResponse"];
    
    EXPECT_EQ(func_resp["name"].get<std::string>(), "list_files");
    ASSERT_TRUE(func_resp["response"]["result"].is_array());
    EXPECT_EQ(func_resp["response"]["result"].get<glz::json_t::array_t>().size(), 2u);
}

#include "../src/helpers/cppgpt.hpp"

TEST(CppGptTest, ParsesToolCallsCorrectly) {
    ignacionr::cppgpt llm("key", "http://127.0.0.1:8098");
    std::vector<std::pair<std::string, std::string>> conversation;
    conversation.push_back({"user", "using the local system, find the current date and time"});

    std::vector<std::string> function_schemas = {
        "{\"name\":\"run_local_command\",\"description\":\"run command\",\"parameters\":{\"type\":\"object\"}}"
    };

    auto mock_executor = [](const std::string& name, const std::string& args) -> std::string {
        EXPECT_EQ(name, "run_local_command");
        EXPECT_EQ(args, "{\"command\": \"date\"}");
        return "Mon Jul 12 15:22:00 UTC 2026";
    };

    int post_count = 0;
    auto mock_post_stateful = [&](const std::string&, const std::string&, auto) -> std::string {
        post_count++;
        if (post_count == 1) {
            return R"({
               "choices" : [
                  {
                     "finish_reason" : "tool_calls",
                     "index" : 0,
                     "message" : {
                        "content" : null,
                        "role" : "assistant",
                        "tool_calls" : [
                           {
                              "function" : {
                                 "arguments" : "{\"command\": \"date\"}",
                                 "name" : "run_local_command"
                              },
                              "id" : "p2CwARQ3zrdiE7a3OzpaMGruupacaf1R",
                              "type" : "function"
                           }
                        ]
                     }
                  }
               ]
            })";
        } else {
            return R"({
               "choices" : [
                  {
                     "finish_reason" : "stop",
                     "index" : 0,
                     "message" : {
                        "content" : "The date is Mon Jul 12 15:22:00 UTC 2026",
                        "role" : "assistant"
                     }
                  }
               ]
            })";
        }
    };

    auto result = llm.sendMessageWithFunctionCalling(
        "using the local system, find the current date and time",
        mock_post_stateful,
        mock_executor,
        "user",
        "qwen",
        "",
        0.1f,
        &conversation,
        &function_schemas
    );

    EXPECT_EQ(result.choices.size(), 1u);
    EXPECT_EQ(result.choices[0].message.content, "The date is Mon Jul 12 15:22:00 UTC 2026");
}

TEST(CppGptTest, MergesSystemInstructionsCorrectly) {
    ignacionr::cppgpt llm("key", "http://127.0.0.1:8098");
    
    // Add multiple system instructions
    llm.add_instructions("System instruction part 1");
    llm.add_instructions("System instruction part 2");
    
    std::vector<std::pair<std::string, std::string>> conversation;
    conversation.push_back({"user", "hello"});
    
    // We mock the post call to capture the generated request body
    std::string captured_body;
    auto mock_post = [&](const std::string&, const std::string& body, auto) -> std::string {
        captured_body = body;
        return R"({
           "choices" : [
              {
                 "finish_reason" : "stop",
                 "index" : 0,
                 "message" : {
                    "content" : "hi",
                    "role" : "assistant"
                 }
              }
           ]
        })";
    };
    
    llm.sendMessage(
        "hello",
        mock_post,
        "user",
        "qwen",
        "",
        0.5f,
        &conversation
    );
    
    // Parse the captured JSON to verify system content was merged
    glz::json_t doc;
    auto err = glz::read_json(doc, captured_body);
    ASSERT_FALSE(err) << glz::format_error(err, captured_body);
    
    ASSERT_TRUE(doc.contains("messages"));
    auto messages = doc["messages"];
    ASSERT_GE(messages.size(), 1u);
    
    // The first message must be the merged system message
    auto first_msg = messages[0];
    EXPECT_EQ(first_msg["role"].get<std::string>(), "system");
    EXPECT_EQ(first_msg["content"].get<std::string>(), "System instruction part 1\n\nSystem instruction part 2");
}

TEST(CppGptTest, MergesSystemInstructionsInFunctionCallingCorrectly) {
    ignacionr::cppgpt llm("key", "http://127.0.0.1:8098");
    
    llm.add_instructions("System prompt instruction 1");
    llm.add_instructions("System prompt instruction 2");
    
    std::vector<std::pair<std::string, std::string>> conversation;
    conversation.push_back({"user", "hello"});
    
    std::vector<std::string> function_schemas = {};
    
    std::string captured_body;
    auto mock_post = [&](const std::string&, const std::string& body, auto) -> std::string {
        captured_body = body;
        return R"({
           "choices" : [
              {
                 "finish_reason" : "stop",
                 "index" : 0,
                 "message" : {
                    "content" : "hi",
                    "role" : "assistant"
                 }
              }
           ]
        })";
    };
    
    auto mock_executor = [](const std::string&, const std::string&) -> std::string {
        return "";
    };
    
    llm.sendMessageWithFunctionCalling(
        "hello",
        mock_post,
        mock_executor,
        "user",
        "qwen",
        "",
        0.5f,
        &conversation,
        &function_schemas
    );
    
    glz::json_t doc;
    auto err = glz::read_json(doc, captured_body);
    ASSERT_FALSE(err) << glz::format_error(err, captured_body);
    
    ASSERT_TRUE(doc.contains("messages"));
    auto messages = doc["messages"];
    ASSERT_GE(messages.size(), 1u);
    
    auto first_msg = messages[0];
    EXPECT_EQ(first_msg["role"].get<std::string>(), "system");
    EXPECT_EQ(first_msg["content"].get<std::string>(), "System prompt instruction 1\n\nSystem prompt instruction 2");
}

TEST(GeminiAdapterTest, FallsBackOnQuotaExhausted) {
    GeminiAdapter::clear_model_exhaustion_cache();
    GeminiAdapter adapter("test_key");
    std::vector<std::string> requested_urls;
    auto mock_post = [&](const std::string& url, const std::string&, auto) -> std::string {
        requested_urls.push_back(url);
        if (url.find("gemini-3.8-flash") != std::string::npos) {
            throw std::runtime_error("HTTP error 429: Resource exhausted / rate limit RESOURCE_EXHAUSTED");
        }
        return R"({"candidates":[{"content":{"parts":[{"text":"Fallback response successfully received"}]}}]})";
    };

    auto resp = adapter.sendMessage(
        "Hello",
        mock_post,
        "user",
        "gemini-3.8-flash"
    );

    EXPECT_FALSE(resp.choices.empty());
    EXPECT_EQ(resp.choices[0].message.content, "Fallback response successfully received");
    ASSERT_GE(requested_urls.size(), 2u);
    EXPECT_NE(requested_urls[0].find("gemini-3.8-flash"), std::string::npos);
    EXPECT_NE(requested_urls[1].find("gemini-3.1-flash-lite"), std::string::npos);
}

TEST(GeminiAdapterTest, FunctionCallingEmptyFinalTextFallback) {
    GeminiAdapter adapter("test_key");
    int turn = 0;
    auto mock_post = [&](const std::string&, const std::string&, auto) -> std::string {
        turn++;
        if (turn == 1) {
            return R"({
                "candidates": [{
                    "content": {
                        "parts": [{
                            "functionCall": {
                                "name": "select_theme",
                                "args": {"name": "Amber"}
                            }
                        }]
                    }
                }]
            })";
        } else {
            return R"({
                "candidates": [{
                    "content": {
                        "parts": []
                    }
                }]
            })";
        }
    };

    auto mock_executor = [](const std::string& name, const std::string&) -> std::string {
        EXPECT_EQ(name, "select_theme");
        return R"({"status":"success","message":"Theme 'Amber' selected successfully"})";
    };

    std::vector<std::string> schemas = {
        R"({"name":"select_theme","description":"Select theme","parameters":{"type":"object"}})"
    };

    auto resp = adapter.sendMessageWithFunctionCalling(
        "Change theme to Amber",
        mock_post,
        mock_executor,
        "user",
        "gemini-3.6-flash",
        "",
        0.5f,
        nullptr,
        &schemas
    );

    EXPECT_FALSE(resp.choices.empty());
    EXPECT_FALSE(resp.choices[0].message.content.empty());
    EXPECT_EQ(resp.choices[0].message.content, "Theme 'Amber' selected successfully");
    EXPECT_NE(resp.choices[0].message.content, "I have completed the requested operation.");
}

TEST(ProcessHelperTest, ExpandsTildeCorrectly) {
    const char* home = std::getenv("HOME");
    ASSERT_NE(home, nullptr);
    std::string expected = std::string(home) + "/src/rouen";
    EXPECT_EQ(ProcessHelper::expandTilde("~/src/rouen"), expected);
    EXPECT_EQ(ProcessHelper::expandTilde("~"), std::string(home));
    EXPECT_EQ(ProcessHelper::expandTilde("/var/log"), "/var/log");
    EXPECT_EQ(ProcessHelper::expandTilde(""), "");
}

TEST(GeminiAdapterTest, SerializesThoughtSignatureInFunctionCall) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    
    GeminiAdapter::Message msg;
    msg.role = "model";
    msg.function_calls.push_back({"run_local_command", "{\"command\":\"agy --version\"}", "call_123", "SIG_ABC_123"});
    conversation.push_back(msg);
    
    std::string request = adapter.build_gemini_request(conversation, 0.5f, false);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    auto contents = doc["contents"];
    ASSERT_EQ(contents.size(), 1u);
    auto parts = contents[0]["parts"];
    ASSERT_EQ(parts.size(), 1u);
    
    EXPECT_TRUE(parts[0].contains("thoughtSignature"));
    EXPECT_EQ(parts[0]["thoughtSignature"].get<std::string>(), "SIG_ABC_123");
}

TEST(GeminiAdapterTest, FallsBackToGemini3FlashPreviewOn429) {
    GeminiAdapter::clear_model_exhaustion_cache();
    GeminiAdapter adapter("test_key");
    std::vector<std::string> requested_urls;

    auto mock_post = [&](const std::string& url, const std::string&, auto) -> std::string {
        requested_urls.push_back(url);
        if (url.find("gemini-3-flash-preview") == std::string::npos) {
            throw std::runtime_error("HTTP error 429: Resource exhausted");
        }
        return R"({"candidates":[{"content":{"parts":[{"text":"Fallback from gemini-3-flash-preview"}]}}]})";
    };

    auto resp = adapter.sendMessage(
        "Hello",
        mock_post,
        "user",
        "gemini-3.6-flash"
    );

    EXPECT_FALSE(resp.choices.empty());
    EXPECT_EQ(resp.choices[0].message.content, "Fallback from gemini-3-flash-preview");
    ASSERT_GE(requested_urls.size(), 2u);
    EXPECT_NE(requested_urls[0].find("gemini-3.6-flash"), std::string::npos);
    EXPECT_NE(requested_urls.back().find("gemini-3-flash-preview"), std::string::npos);
}

#include "../src/helpers/persona_manager.hpp"

TEST(PersonaManagerTest, ThinkingLevelConfigurationAndDefaults) {
    auto& pm = PersonaManager::instance();
    const auto& personas = pm.get_personas();
    ASSERT_FALSE(personas.empty());

    const Persona* dev_arch = nullptr;
    const Persona* default_p = nullptr;
    const Persona* term_p = nullptr;
    for (const auto& p : personas) {
        if (p.name == "Code & Git Architect") dev_arch = &p;
        else if (p.name == "Rouen Assistant") default_p = &p;
        else if (p.name == "Terminal Specialist") term_p = &p;
    }

    if (dev_arch) {
        EXPECT_EQ(dev_arch->get_effective_thinking_level(), "high");
    }
    if (default_p) {
        EXPECT_EQ(default_p->get_effective_thinking_level(), "high");
    }
    if (term_p) {
        EXPECT_EQ(term_p->get_effective_thinking_level(), "minimal");
    }

    // Verify mapping when thinking_level is empty
    Persona legacy_code;
    legacy_code.temperature = 0.1f;
    EXPECT_EQ(legacy_code.get_effective_thinking_level(), "minimal");

    Persona legacy_dev;
    legacy_dev.temperature = 0.2f;
    EXPECT_EQ(legacy_dev.get_effective_thinking_level(), "low");

    Persona legacy_chat;
    legacy_chat.temperature = 0.7f;
    EXPECT_EQ(legacy_chat.get_effective_thinking_level(), "high");
}

TEST(PersonaManagerTest, AutonomousEngineerPersonaRegistrationAndMCPs) {
    auto& pm = PersonaManager::instance();
    const auto& personas = pm.get_personas();
    
    const Persona* eng_p = nullptr;
    const Persona* assistant_p = nullptr;
    for (const auto& p : personas) {
        if (p.name == "Autonomous Engineer") {
            eng_p = &p;
        } else if (p.name == "Rouen Assistant") {
            assistant_p = &p;
        }
    }

    ASSERT_NE(eng_p, nullptr) << "Autonomous Engineer persona must be registered in PersonaManager";
    EXPECT_EQ(eng_p->get_effective_thinking_level(), "high");
    EXPECT_FLOAT_EQ(eng_p->temperature, 0.1f);
    EXPECT_TRUE(eng_p->allowed_personas.empty());

    // Verify allowed MCPs include editor, terminal, git, deck, adaptive_card
    std::vector<std::string> expected_mcps = {"editor", "terminal", "git", "deck", "adaptive_card"};
    for (const auto& mcp : expected_mcps) {
        EXPECT_NE(std::find(eng_p->allowed_mcps.begin(), eng_p->allowed_mcps.end(), mcp), eng_p->allowed_mcps.end())
            << "Autonomous Engineer must have allowed_mcp: " << mcp;
    }

    // Verify system prompt enforces TDD and -j2 parallelism
    EXPECT_NE(eng_p->system_prompt.find("-j2"), std::string::npos);
    EXPECT_NE(eng_p->system_prompt.find("code_read_file"), std::string::npos);
    EXPECT_NE(eng_p->system_prompt.find("code_apply_patch"), std::string::npos);
    EXPECT_NE(eng_p->system_prompt.find("run_local_command"), std::string::npos);

    // Verify Rouen Assistant delegates directly to Autonomous Engineer
    ASSERT_NE(assistant_p, nullptr);
    EXPECT_NE(std::find(assistant_p->allowed_personas.begin(), assistant_p->allowed_personas.end(), "Autonomous Engineer"), assistant_p->allowed_personas.end())
        << "Rouen Assistant must have Autonomous Engineer in allowed_personas";
}

TEST(PersonaManagerTest, AutonomousEngineerToolFilteringAndCategorization) {
    auto& pm = PersonaManager::instance();
    const Persona* eng_p = nullptr;
    for (const auto& p : pm.get_personas()) {
        if (p.name == "Autonomous Engineer") {
            eng_p = &p;
            break;
        }
    }
    ASSERT_NE(eng_p, nullptr);

    // Simulate AIChat tool categorization & MCP matching
    auto categorize = [](std::string_view func_name, std::string_view card_type) -> std::string {
        if (func_name == "run_local_command") return "terminal";
        if (func_name == "edit_file") return "editor";
        if (func_name.starts_with("code_")) {
            if (func_name == "code_generate_conventional_commit") return "git";
            return "editor";
        }
        return std::string(card_type);
    };

    auto allows_tool = [&](const Persona& persona, std::string_view func_name, std::string_view card_type) -> bool {
        std::string cat = categorize(func_name, card_type);
        if (cat == "git" || cat == "github") {
            return std::find(persona.allowed_mcps.begin(), persona.allowed_mcps.end(), "git") != persona.allowed_mcps.end() ||
                   std::find(persona.allowed_mcps.begin(), persona.allowed_mcps.end(), "github") != persona.allowed_mcps.end() ||
                   std::find(persona.allowed_mcps.begin(), persona.allowed_mcps.end(), "editor") != persona.allowed_mcps.end();
        }
        return std::find(persona.allowed_mcps.begin(), persona.allowed_mcps.end(), cat) != persona.allowed_mcps.end();
    };

    // Autonomous Engineer must allow all core tools simultaneously without multi-hop delegation
    EXPECT_TRUE(allows_tool(*eng_p, "run_local_command", "terminal"));
    EXPECT_TRUE(allows_tool(*eng_p, "code_read_file", "editor"));
    EXPECT_TRUE(allows_tool(*eng_p, "code_apply_patch", "editor"));
    EXPECT_TRUE(allows_tool(*eng_p, "code_write_file", "editor"));
    EXPECT_TRUE(allows_tool(*eng_p, "code_generate_conventional_commit", "editor"));
    EXPECT_TRUE(allows_tool(*eng_p, "create_card", "deck"));
}

TEST(GeminiAdapterTest, ConfigurableMaxOutputTokensInRequest) {
    GeminiAdapter adapter("dummy_api_key");
    std::vector<GeminiAdapter::Message> conversation;
    conversation.emplace_back("user", "Write a large C++ file");
    
    // Test with explicit max_output_tokens = 16384
    std::string request = adapter.build_gemini_request(conversation, 0.2f, false, "high", 16384);
    
    glz::json_t doc;
    auto err = glz::read_json(doc, request);
    ASSERT_FALSE(err) << glz::format_error(err, request);
    
    ASSERT_TRUE(doc.contains("generationConfig"));
    auto gen_config = doc["generationConfig"];
    EXPECT_TRUE(gen_config.contains("maxOutputTokens"));
    EXPECT_EQ(gen_config["maxOutputTokens"].get<double>(), 16384.0);
}

TEST(GeminiAdapterTest, SupportsConfigurableLoopDepthBeyondDefault) {
    GeminiAdapter adapter("dummy_api_key");
    int turn = 0;
    
    // Simulate 7 consecutive tool calls followed by final answer on turn 8
    auto mock_post = [&](const std::string&, const std::string&, auto) -> std::string {
        turn++;
        if (turn <= 7) {
            return std::format(R"({{
                "candidates": [{{
                    "content": {{
                        "parts": [{{
                            "functionCall": {{
                                "name": "step_tool",
                                "args": {{"step": {}}}
                            }}
                        }}]
                    }}
                }}]
            }})", turn);
        } else {
            return R"({
                "candidates": [{
                    "content": {
                        "parts": [{
                            "text": "Completed all 7 autonomous steps successfully."
                        }]
                    }
                }]
            })";
        }
    };

    int executed_steps = 0;
    auto mock_executor = [&](const std::string& name, const std::string&) -> std::string {
        EXPECT_EQ(name, "step_tool");
        executed_steps++;
        return std::format(R"({{"status":"success","step":{}}})", executed_steps);
    };

    std::vector<std::string> schemas = {
        R"({"name":"step_tool","description":"Perform step","parameters":{"type":"object"}})"
    };

    // Configure max_iterations = 10 (exceeding the old hardcoded 5)
    auto resp = adapter.sendMessageWithFunctionCalling(
        "Execute 7 steps",
        mock_post,
        mock_executor,
        "user",
        "gemini-3.8-flash",
        "",
        0.2f,
        nullptr,
        &schemas,
        "high",
        10,
        16384
    );

    EXPECT_EQ(executed_steps, 7);
    EXPECT_EQ(turn, 8);
    EXPECT_FALSE(resp.choices.empty());
    EXPECT_EQ(resp.choices[0].message.content, "Completed all 7 autonomous steps successfully.");
}

TEST(GeminiAdapterTest, SynthesizesResponseWhenMaxIterationsReached) {
    GeminiAdapter adapter("dummy_api_key");
    int turn = 0;
    bool received_synthesis_call = false;

    auto mock_post = [&](const std::string&, const std::string& body, auto) -> std::string {
        turn++;
        if (turn <= 2) {
            // Turns 1 & 2: model attempts tool calls
            return std::format(R"({{
                "candidates": [{{
                    "content": {{
                        "parts": [{{
                            "functionCall": {{
                                "name": "step_tool",
                                "args": {{"step": {}}}
                            }}
                        }}]
                    }}
                }}]
            }})", turn);
        } else {
            // Turn 3: Final synthesis turn! Must NOT have tools in the request
            glz::json_t req_doc;
            auto err = glz::read_json(req_doc, body);
            if (!err) {
                // Verified tools are omitted so model cannot call more tools
                EXPECT_FALSE(req_doc.contains("tools"));
            }
            received_synthesis_call = true;
            return R"({
                "candidates": [{
                    "content": {
                        "parts": [{
                            "text": "Autonomous report: steps 1 and 2 completed with verified status."
                        }]
                    }
                }]
            })";
        }
    };

    int executed_steps = 0;
    auto mock_executor = [&](const std::string&, const std::string&) -> std::string {
        executed_steps++;
        return std::format(R"({{"status":"success","step":{}}})", executed_steps);
    };

    std::vector<std::string> schemas = {
        R"({"name":"step_tool","description":"Perform step","parameters":{"type":"object"}})"
    };

    // Configure max_iterations = 2 to trigger turn ceiling
    auto resp = adapter.sendMessageWithFunctionCalling(
        "Execute 2 steps and stop",
        mock_post,
        mock_executor,
        "user",
        "gemini-3.8-flash",
        "",
        0.2f,
        nullptr,
        &schemas,
        "high",
        2,
        8192
    );

    EXPECT_EQ(executed_steps, 2);
    EXPECT_TRUE(received_synthesis_call);
    EXPECT_FALSE(resp.choices.empty());
    // Crucial: Must NOT return generic "I have completed the requested operation."
    EXPECT_NE(resp.choices[0].message.content, "I have completed the requested operation.");
    EXPECT_EQ(resp.choices[0].message.content, "Autonomous report: steps 1 and 2 completed with verified status.");
}

TEST(PersonaManagerTest, AutonomousEngineerExtendedIterationsAndTokens) {
    auto& pm = PersonaManager::instance();
    const Persona* eng_p = nullptr;
    const Persona* arch_p = nullptr;
    const Persona* def_p = nullptr;

    for (const auto& p : pm.get_personas()) {
        if (p.name == "Autonomous Engineer") eng_p = &p;
        else if (p.name == "Code & Git Architect") arch_p = &p;
        else if (p.name == "Rouen Assistant") def_p = &p;
    }

    ASSERT_NE(eng_p, nullptr);
    ASSERT_NE(arch_p, nullptr);
    ASSERT_NE(def_p, nullptr);

    EXPECT_EQ(eng_p->max_tool_iterations, 100);
    EXPECT_EQ(eng_p->max_output_tokens, 16384);
    EXPECT_NE(eng_p->system_prompt.find("Carry to Completion"), std::string::npos);

    EXPECT_EQ(arch_p->max_tool_iterations, 100);
    EXPECT_EQ(arch_p->max_output_tokens, 16384);

    EXPECT_EQ(def_p->max_tool_iterations, 100);
    EXPECT_EQ(def_p->max_output_tokens, 16384);
}

TEST(PersonaManagerTest, RouenAssistantTaskExecutionDelegationRule) {
    auto& pm = PersonaManager::instance();
    const Persona* def_p = nullptr;
    for (const auto& p : pm.get_personas()) {
        if (p.name == "Rouen Assistant") {
            def_p = &p;
            break;
        }
    }
    ASSERT_NE(def_p, nullptr);
    EXPECT_NE(def_p->system_prompt.find("Action & Task Execution"), std::string::npos);
    EXPECT_NE(def_p->system_prompt.find("call_persona_autonomous_engineer"), std::string::npos);
    EXPECT_NE(def_p->system_prompt.find("Zero Unnecessary Chat Steps"), std::string::npos);
    EXPECT_NE(def_p->system_prompt.find("Carry to Completion"), std::string::npos);
    EXPECT_NE(std::find(def_p->allowed_personas.begin(), def_p->allowed_personas.end(), "Autonomous Engineer"), def_p->allowed_personas.end());
    EXPECT_NE(std::find(def_p->allowed_personas.begin(), def_p->allowed_personas.end(), "Code & Git Architect"), def_p->allowed_personas.end());
    EXPECT_NE(std::find(def_p->allowed_personas.begin(), def_p->allowed_personas.end(), "Financial Analyst"), def_p->allowed_personas.end());
    EXPECT_NE(std::find(def_p->allowed_personas.begin(), def_p->allowed_personas.end(), "Persona Architect"), def_p->allowed_personas.end());
    EXPECT_NE(std::find(def_p->allowed_personas.begin(), def_p->allowed_personas.end(), "Adaptive Card Architect"), def_p->allowed_personas.end());

    const Persona* eng_p = pm.get_persona_by_name("Autonomous Engineer");
    ASSERT_NE(eng_p, nullptr);
    EXPECT_NE(eng_p->system_prompt.find("Zero Chat Overhead & Immediate Action"), std::string::npos);
    EXPECT_NE(eng_p->system_prompt.find("Carry to Completion"), std::string::npos);
    EXPECT_EQ(eng_p->max_tool_iterations, 100);
}

TEST(PersonaManagerTest, ImportFromDirectoryPreservesAndMigratesCorePersonaIntegrity) {
    auto& pm = PersonaManager::instance();
    auto temp_dir = std::filesystem::temp_directory_path() / "test_rouen_persona_sync_migration";
    std::filesystem::create_directories(temp_dir);

    // Create a stale rouen-assistant.json with only Financial Analyst and 10 iterations
    std::string stale_ra = R"({
        "name": "Rouen Assistant",
        "description": "Primary orchestrator",
        "allowed_mcps": ["deck"],
        "system_prompt": "You are Rouen Assistant.",
        "llm_config_name": "Gemini Flash",
        "enable_search": false,
        "allowed_personas": ["Financial Analyst"],
        "temperature": 0.7,
        "max_tool_iterations": 10,
        "max_output_tokens": 8192
    })";
    {
        std::ofstream f(temp_dir / "rouen-assistant.json");
        f << stale_ra;
    }

    bool imported = pm.import_from_directory(temp_dir);
    EXPECT_TRUE(imported);

    const Persona* ra = pm.get_persona_by_name("Rouen Assistant");
    ASSERT_NE(ra, nullptr);
    EXPECT_GE(ra->max_tool_iterations, 50);
    EXPECT_NE(std::find(ra->allowed_personas.begin(), ra->allowed_personas.end(), "Autonomous Engineer"), ra->allowed_personas.end());
    EXPECT_NE(std::find(ra->allowed_personas.begin(), ra->allowed_personas.end(), "Adaptive Card Architect"), ra->allowed_personas.end());
    EXPECT_NE(ra->system_prompt.find("Zero Unnecessary Chat Steps"), std::string::npos);

    // Verify cache directory was also updated by export_to_directory
    std::ifstream updated_f(temp_dir / "rouen-assistant.json");
    std::string updated_content((std::istreambuf_iterator<char>(updated_f)), std::istreambuf_iterator<char>());
    EXPECT_NE(updated_content.find("Autonomous Engineer"), std::string::npos);

    std::filesystem::remove_all(temp_dir);
}

TEST(PersonaManagerTest, AdaptiveCardArchitectCapabilities) {
    auto& pm = PersonaManager::instance();
    const Persona* aca_p = pm.get_persona_by_name("Adaptive Card Architect");
    ASSERT_NE(aca_p, nullptr) << "Adaptive Card Architect must be registered in PersonaManager";
    EXPECT_EQ(aca_p->get_effective_thinking_level(), "high");
    EXPECT_FLOAT_EQ(aca_p->temperature, 0.2f);
    EXPECT_EQ(aca_p->max_tool_iterations, 50);
    EXPECT_EQ(aca_p->max_output_tokens, 16384);

    // Verify allowed MCPs include deck, adaptive_card, terminal, editor, notes
    EXPECT_NE(std::find(aca_p->allowed_mcps.begin(), aca_p->allowed_mcps.end(), "deck"), aca_p->allowed_mcps.end());
    EXPECT_NE(std::find(aca_p->allowed_mcps.begin(), aca_p->allowed_mcps.end(), "adaptive_card"), aca_p->allowed_mcps.end());
    EXPECT_NE(std::find(aca_p->allowed_mcps.begin(), aca_p->allowed_mcps.end(), "terminal"), aca_p->allowed_mcps.end());
    EXPECT_NE(std::find(aca_p->allowed_mcps.begin(), aca_p->allowed_mcps.end(), "editor"), aca_p->allowed_mcps.end());
    EXPECT_NE(std::find(aca_p->allowed_mcps.begin(), aca_p->allowed_mcps.end(), "notes"), aca_p->allowed_mcps.end());

    // Verify system prompt explains adaptive process creation
    EXPECT_NE(aca_p->system_prompt.find("create_adaptive_process_card"), std::string::npos);
    EXPECT_NE(aca_p->system_prompt.find("zsh"), std::string::npos);
    EXPECT_NE(aca_p->system_prompt.find("PowerShell"), std::string::npos);
}

TEST(PersonaManagerTest, PersonaArchitectRegistrationAndCapabilities) {
    auto& pm = PersonaManager::instance();
    const Persona* arch_p = pm.get_persona_by_name("Persona Architect");
    ASSERT_NE(arch_p, nullptr) << "Persona Architect must be registered in PersonaManager";
    EXPECT_EQ(arch_p->get_effective_thinking_level(), "high");
    EXPECT_FLOAT_EQ(arch_p->temperature, 0.2f);
    EXPECT_EQ(arch_p->max_tool_iterations, 50);

    // Verify allowed MCPs include persona, deck, notes
    EXPECT_NE(std::find(arch_p->allowed_mcps.begin(), arch_p->allowed_mcps.end(), "persona"), arch_p->allowed_mcps.end());
    EXPECT_NE(std::find(arch_p->allowed_mcps.begin(), arch_p->allowed_mcps.end(), "deck"), arch_p->allowed_mcps.end());
    EXPECT_NE(std::find(arch_p->allowed_mcps.begin(), arch_p->allowed_mcps.end(), "notes"), arch_p->allowed_mcps.end());

    // Verify system prompt explains persona reconfiguration tools
    EXPECT_NE(arch_p->system_prompt.find("create_persona"), std::string::npos);
    EXPECT_NE(arch_p->system_prompt.find("update_persona"), std::string::npos);
    EXPECT_NE(arch_p->system_prompt.find("list_personas"), std::string::npos);
    EXPECT_NE(arch_p->system_prompt.find("delete_persona"), std::string::npos);
}

TEST(PersonaManagerTest, LoadsDefaultPersonasFromExternalJsonAndMarkdownResources) {
    auto manifest_path = rouen::platform::get_resource_path("manifest.json", "personas");
    EXPECT_TRUE(std::filesystem::exists(manifest_path))
        << "Expected resources/personas/manifest.json to exist at: " << manifest_path.string();

    auto resource_personas = PersonaManager::load_default_personas_from_resources();
    ASSERT_GE(resource_personas.size(), 15u)
        << "Expected at least 15 built-in personas loaded from resources/personas/";

    // First default persona must be Rouen Assistant
    EXPECT_EQ(resource_personas.front().name, "Rouen Assistant");

    for (const auto& p : resource_personas) {
        std::string slug = PersonaManager::slugify(p.name);
        auto json_path = rouen::platform::get_resource_path(slug + ".json", "personas");
        auto md_path = rouen::platform::get_resource_path(slug + ".md", "personas");
        EXPECT_TRUE(std::filesystem::exists(json_path)) << "Missing JSON resource for " << p.name << " (" << slug << ".json)";
        EXPECT_TRUE(std::filesystem::exists(md_path)) << "Missing Markdown prompt resource for " << p.name << " (" << slug << ".md)";
        EXPECT_FALSE(p.description.empty()) << "Empty description for " << p.name;
        EXPECT_FALSE(p.system_prompt.empty()) << "Empty system_prompt for " << p.name;
    }
}

TEST(PersonaManagerTest, LoadsCustomPersonaFromJsonAndCompanionMarkdownFile) {
    auto temp_dir = std::filesystem::temp_directory_path() / "test_rouen_persona_json_md_pair";
    std::filesystem::create_directories(temp_dir);

    auto json_path = temp_dir / "custom-specialist.json";
    auto md_path = temp_dir / "custom-specialist.md";

    {
        std::ofstream jf(json_path);
        jf << R"({
  "name": "Custom Specialist",
  "description": "Resource-backed test persona",
  "allowed_mcps": ["terminal", "notes"],
  "llm_config_name": "Gemini 3.8 Flash",
  "enable_search": false,
  "allowed_personas": [],
  "temperature": 0.15,
  "thinking_level": "low",
  "max_tool_iterations": 25,
  "max_output_tokens": 8192
})";
    }
    {
        std::ofstream mf(md_path);
        mf << "You are Custom Specialist.\n\nFollow the Markdown prompt rules strictly.\n";
    }

    auto loaded = PersonaManager::load_persona_from_resource_files(json_path, md_path);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->name, "Custom Specialist");
    EXPECT_EQ(loaded->description, "Resource-backed test persona");
    EXPECT_EQ(loaded->max_tool_iterations, 25);
    EXPECT_EQ(loaded->system_prompt, "You are Custom Specialist.\n\nFollow the Markdown prompt rules strictly.");

    // Also verify import_from_directory picks up companion .md when system_prompt is omitted in .json
    auto& pm = PersonaManager::instance();
    bool imported = pm.import_from_directory(temp_dir);
    EXPECT_TRUE(imported);
    const Persona* p = pm.get_persona_by_name("Custom Specialist");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->system_prompt, "You are Custom Specialist.\n\nFollow the Markdown prompt rules strictly.");

    if (auto idx = pm.find_persona_index("Custom Specialist"); idx.has_value()) {
        pm.delete_persona(*idx);
    }
    std::filesystem::remove_all(temp_dir);
}

TEST(PersonaManagerTest, WindowsMsiAndInstallerManifestsIncludeAllPersonaResources) {
    auto wxs_path = rouen::platform::get_resource_path("rouen.wxs", "installer");
    if (!std::filesystem::exists(wxs_path)) {
        wxs_path = std::filesystem::current_path() / "installer" / "rouen.wxs";
    }
    ASSERT_TRUE(std::filesystem::exists(wxs_path)) << "Could not locate installer/rouen.wxs";

    std::ifstream wf(wxs_path);
    std::string wxs_content((std::istreambuf_iterator<char>(wf)), std::istreambuf_iterator<char>());

    EXPECT_NE(wxs_content.find("PersonasFolder"), std::string::npos);
    EXPECT_NE(wxs_content.find("PersonasAssets"), std::string::npos);
    EXPECT_NE(wxs_content.find("personas\\manifest.json"), std::string::npos);

    auto resource_personas = PersonaManager::load_default_personas_from_resources();
    ASSERT_FALSE(resource_personas.empty());
    for (const auto& p : resource_personas) {
        std::string slug = PersonaManager::slugify(p.name);
        EXPECT_NE(wxs_content.find("personas\\" + slug + ".json"), std::string::npos)
            << "installer/rouen.wxs is missing " << slug << ".json";
        EXPECT_NE(wxs_content.find("personas\\" + slug + ".md"), std::string::npos)
            << "installer/rouen.wxs is missing " << slug << ".md";
    }
}

TEST(GeminiAdapterTest, ConfiguresGemini38AndExcludes35) {
    GeminiAdapter::clear_model_exhaustion_cache();
    GeminiAdapter adapter("dummy_key");
    EXPECT_EQ(adapter.model_, "gemini-3.8-flash");

    std::vector<std::string> requested_urls;
    auto mock_post = [&](const std::string& url, const std::string&, auto) -> std::string {
        requested_urls.push_back(url);
        // Force fallback through candidates by rejecting initial
        if (requested_urls.size() < 3) {
            throw std::runtime_error("HTTP error 429: rate limit");
        }
        return R"({"candidates":[{"content":{"parts":[{"text":"Candidate success"}]}}]})";
    };

    auto resp = adapter.sendMessage("Hi", mock_post);
    EXPECT_FALSE(resp.choices.empty());

    // Verify all requested candidate URLs use valid models and none use 3.5
    for (const auto& u : requested_urls) {
        EXPECT_EQ(u.find("gemini-3.5"), std::string::npos) << "URL contained invalid gemini-3.5: " << u;
    }
    EXPECT_NE(requested_urls[0].find("gemini-3.8-flash"), std::string::npos);
}

TEST(GeminiAdapterTest, DirectGlazeParsingWithEscapedQuotesAndCandidateFallback) {
    GeminiAdapter adapter("dummy_key");
    // Response with complex JSON, escaped characters, and extra metadata keys
    std::string response = R"({
        "candidates": [{
            "content": {
                "parts": [{
                    "text": "Found path: C:\\\\Users\\\\Alice\\\"Docs\\\" and file [report.txt]."
                }]
            },
            "finishReason": "STOP",
            "index": 0
        }],
        "usageMetadata": {"promptTokenCount": 12, "candidatesTokenCount": 34},
        "modelVersion": "gemini-3.8-flash"
    })";

    auto parsed = adapter.parse_gemini_response_full(response);
    ASSERT_FALSE(parsed.candidates.empty());
    ASSERT_FALSE(parsed.candidates[0].content.parts.empty());
    EXPECT_EQ(parsed.candidates[0].content.parts[0].text, "Found path: C:\\\\Users\\\\Alice\\\"Docs\\\" and file [report.txt].");
}

TEST(GeminiAdapterTest, SynthesisTurnIncludesOriginalUserQueryAnchor) {
    GeminiAdapter adapter("dummy_key");
    int turn = 0;
    std::string captured_synth_body;

    auto mock_post = [&](const std::string&, const std::string& body, auto) -> std::string {
        turn++;
        if (turn == 1) {
            return R"({
                "candidates": [{
                    "content": {
                        "parts": [{
                            "functionCall": {
                                "name": "check_status",
                                "args": {}
                            }
                        }]
                    }
                }]
            })";
        } else {
            captured_synth_body = body;
            return R"({
                "candidates": [{
                    "content": {
                        "parts": [{
                            "text": "Synthesized: Checked status and all systems are running."
                        }]
                    }
                }]
            })";
        }
    };

    auto mock_executor = [](const std::string&, const std::string&) -> std::string {
        return R"({"status":"ok"})";
    };

    std::vector<std::string> schemas = {
        R"({"name":"check_status","description":"Check status","parameters":{"type":"object"}})"
    };

    auto resp = adapter.sendMessageWithFunctionCalling(
        "Please check the system health status",
        mock_post,
        mock_executor,
        "user",
        "gemini-3.8-flash",
        "",
        0.2f,
        nullptr,
        &schemas,
        "high",
        1,
        4096
    );

    EXPECT_FALSE(captured_synth_body.empty());
    EXPECT_NE(captured_synth_body.find("Please check the system health status"), std::string::npos);
    EXPECT_NE(resp.choices[0].message.content, "I have completed the requested operation.");
    EXPECT_EQ(resp.choices[0].message.content, "Synthesized: Checked status and all systems are running.");
}

TEST(GeminiAdapterTest, ModelExhaustionCacheSkipsExhaustedModelOnSubsequentTurns) {
    GeminiAdapter::clear_model_exhaustion_cache();
    GeminiAdapter adapter("test_key");
    std::vector<std::string> requested_urls;
    auto mock_post = [&](const std::string& url, const std::string&, auto) -> std::string {
        requested_urls.push_back(url);
        if (url.find("gemini-3.8-flash") != std::string::npos) {
            throw std::runtime_error("HTTP error 429: Resource exhausted / rate limit RESOURCE_EXHAUSTED");
        }
        return R"({"candidates":[{"content":{"parts":[{"text":"Turn response"}]}}]})";
    };

    // First call: attempts gemini-3.8-flash, encounters 429, falls back
    auto resp1 = adapter.sendMessage("First turn", mock_post, "user", "gemini-3.8-flash");
    EXPECT_EQ(resp1.choices[0].message.content, "Turn response");
    EXPECT_TRUE(GeminiAdapter::is_model_exhausted("gemini-3.8-flash"));

    // Second call: gemini-3.8-flash should be skipped completely from candidates
    requested_urls.clear();
    auto resp2 = adapter.sendMessage("Second turn", mock_post, "user", "gemini-3.8-flash");
    EXPECT_EQ(resp2.choices[0].message.content, "Turn response");
    for (const auto& url : requested_urls) {
        EXPECT_EQ(url.find("gemini-3.8-flash"), std::string::npos) << "Exhausted model should not have been requested: " << url;
    }
}

TEST(GeminiAdapterTest, ParsesQuotaFailureMetadata) {
    std::string free_tier_error = R"({
        "error": {
            "code": 429,
            "status": "RESOURCE_EXHAUSTED",
            "details": [
                {
                    "@type": "type.googleapis.com/google.rpc.QuotaFailure",
                    "violations": [
                        {
                            "quotaMetric": "generativelanguage.googleapis.com/generate_content_free_tier_requests",
                            "quotaId": "GenerateRequestsPerDayPerProjectPerModel-FreeTier",
                            "quotaValue": "20"
                        }
                    ]
                }
            ]
        }
    })";

    auto telemetry = GeminiAdapter::parse_quota_failure(free_tier_error);
    EXPECT_TRUE(telemetry.is_quota_exhausted);
    EXPECT_TRUE(telemetry.is_free_tier);
    EXPECT_EQ(telemetry.quota_metric, "generativelanguage.googleapis.com/generate_content_free_tier_requests");
    EXPECT_EQ(telemetry.quota_id, "GenerateRequestsPerDayPerProjectPerModel-FreeTier");
    EXPECT_EQ(telemetry.quota_value, "20");

    std::string paid_tier_error = R"({
        "error": {
            "code": 429,
            "status": "RESOURCE_EXHAUSTED",
            "details": [
                {
                    "@type": "type.googleapis.com/google.rpc.QuotaFailure",
                    "violations": [
                        {
                            "quotaMetric": "generativelanguage.googleapis.com/generate_content_paid_tier_requests",
                            "quotaId": "GenerateRequestsPerMinutePerProjectPerModel-PayAsYouGo",
                            "quotaValue": "1000"
                        }
                    ]
                }
            ]
        }
    })";

    auto paid_telemetry = GeminiAdapter::parse_quota_failure(paid_tier_error);
    EXPECT_TRUE(paid_telemetry.is_quota_exhausted);
    EXPECT_FALSE(paid_telemetry.is_free_tier);
    EXPECT_EQ(paid_telemetry.quota_id, "GenerateRequestsPerMinutePerProjectPerModel-PayAsYouGo");
}

TEST(GeminiAdapterTest, VerifyKeyTierProbe) {
    // 1. Paid tier probe simulation
    std::string paid_response = R"({
        "error": {
            "code": 403,
            "status": "PERMISSION_DENIED",
            "details": [
                {
                    "@type": "type.googleapis.com/google.rpc.ErrorInfo",
                    "reason": "SERVICE_DISABLED",
                    "metadata": {
                        "consumer": "projects/694481925042"
                    }
                }
            ]
        }
    })";

    auto paid_result = GeminiAdapter::verify_key_tier("test_paid_key", [&](const std::string&) {
        return paid_response;
    });
    EXPECT_TRUE(paid_result.is_valid);
    EXPECT_TRUE(paid_result.is_paid_tier);
    EXPECT_EQ(paid_result.project_container, "projects/694481925042");

    // 2. Free tier restricted key probe simulation
    std::string free_response = R"({
        "error": {
            "code": 403,
            "status": "PERMISSION_DENIED",
            "details": [
                {
                    "@type": "type.googleapis.com/google.rpc.ErrorInfo",
                    "reason": "API_KEY_SERVICE_BLOCKED"
                }
            ]
        }
    })";

    auto free_result = GeminiAdapter::verify_key_tier("test_free_key", [&](const std::string&) {
        return free_response;
    });
    EXPECT_TRUE(free_result.is_valid);
    EXPECT_FALSE(free_result.is_paid_tier);

    // 3. Invalid key simulation
    std::string invalid_response = R"({
        "error": {
            "code": 400,
            "status": "INVALID_ARGUMENT",
            "message": "API key not valid. Please pass a valid API key."
        }
    })";

    auto invalid_result = GeminiAdapter::verify_key_tier("bad_key", [&](const std::string&) {
        return invalid_response;
    });
    EXPECT_FALSE(invalid_result.is_valid);
}

TEST(GeminiAdapterTest, ParseGeminiResponseFullDoesNotThrowOnQuotaOr429InContent) {
    GeminiAdapter adapter("dummy_key");
    std::string response = R"({
        "candidates": [{
            "content": {
                "parts": [{
                    "text": "Reviewed the quota telemetry document and fixed issue #429."
                }]
            },
            "finishReason": "STOP",
            "index": 0
        }],
        "usageMetadata": {
            "promptTokenCount": 429,
            "candidatesTokenCount": 1429,
            "totalTokenCount": 2429
        },
        "modelVersion": "gemini-3.8-flash"
    })";

    EXPECT_NO_THROW({
        auto parsed = adapter.parse_gemini_response_full(response);
        ASSERT_FALSE(parsed.candidates.empty());
        ASSERT_FALSE(parsed.candidates[0].content.parts.empty());
        EXPECT_EQ(parsed.candidates[0].content.parts[0].text, "Reviewed the quota telemetry document and fixed issue #429.");
    });
}

TEST(GeminiAdapterTest, ParseGeminiResponseFullThrowsOnTopLevelErrorObject) {
    GeminiAdapter adapter("dummy_key");
    std::string err_response = R"({
        "error": {
            "code": 429,
            "status": "RESOURCE_EXHAUSTED",
            "message": "Resource has been exhausted (e.g. check quota)."
        }
    })";

    EXPECT_THROW({
        adapter.parse_gemini_response_full(err_response);
    }, std::runtime_error);

    try {
        adapter.parse_gemini_response_full(err_response);
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find("HTTP error 429"), std::string::npos);
    }
}

TEST(GeminiAdapterTest, SendMessageWithFunctionCallingFallsBackOnCandidate429) {
    GeminiAdapter::clear_model_exhaustion_cache();
    GeminiAdapter adapter("test_key");
    std::vector<std::string> requested_urls;

    auto mock_post = [&](const std::string& url, const std::string&, auto) -> std::string {
        requested_urls.push_back(url);
        if (url.find("gemini-3.8-flash") != std::string::npos) {
            throw std::runtime_error("HTTP error 429: Resource exhausted / rate limit RESOURCE_EXHAUSTED");
        }
        return R"({
            "candidates": [{
                "content": {
                    "parts": [{
                        "text": "Function calling turn response from fallback model"
                    }]
                }
            }]
        })";
    };

    auto mock_executor = [](const std::string&, const std::string&) -> std::string {
        return R"({"status":"ok"})";
    };

    std::vector<std::string> schemas = {
        R"({"name":"test_tool","description":"Test tool","parameters":{"type":"object"}})"
    };

    auto resp = adapter.sendMessageWithFunctionCalling(
        "Test message",
        mock_post,
        mock_executor,
        "user",
        "gemini-3.8-flash",
        "",
        0.2f,
        nullptr,
        &schemas,
        "off",
        5,
        4096
    );

    EXPECT_FALSE(resp.choices.empty());
    EXPECT_EQ(resp.choices[0].message.content, "Function calling turn response from fallback model");
    ASSERT_GE(requested_urls.size(), 2u);
    EXPECT_NE(requested_urls[0].find("gemini-3.8-flash"), std::string::npos);
    EXPECT_NE(requested_urls[1].find("gemini-3.1-flash-lite"), std::string::npos);
}

TEST(PersonaMultiModelTest, LLMConfigManagerRegistersAllFourGeminiProfiles) {
    auto& lcm = rouen::hosts::LLMConfigManager::instance();
    lcm.ensure_standard_configs();

    const auto* argon = lcm.get_config("Gemini 4 Argon");
    ASSERT_NE(argon, nullptr);
    EXPECT_EQ(argon->provider, "gemini");
    EXPECT_EQ(argon->model_name, "gemini-4-argon");
    EXPECT_EQ(argon->thinking_level, "high");

    const auto* flash = lcm.get_config("Gemini 3.8 Flash");
    ASSERT_NE(flash, nullptr);
    EXPECT_EQ(flash->provider, "gemini");
    EXPECT_EQ(flash->model_name, "gemini-3.8-flash");
    EXPECT_EQ(flash->thinking_level, "high");

    const auto* pro_tools = lcm.get_config("Gemini Pro Custom Tools");
    ASSERT_NE(pro_tools, nullptr);
    EXPECT_EQ(pro_tools->provider, "gemini");
    EXPECT_EQ(pro_tools->model_name, "gemini-3.1-pro-preview-customtools");
    EXPECT_EQ(pro_tools->thinking_level, "high");

    const auto* lite = lcm.get_config("Gemini Flash Lite");
    ASSERT_NE(lite, nullptr);
    EXPECT_EQ(lite->provider, "gemini");
    EXPECT_EQ(lite->model_name, "gemini-3.5-flash-lite");
    EXPECT_EQ(lite->thinking_level, "minimal");

    // Backward compatibility for "Gemini Flash"
    const auto* legacy_flash = lcm.get_config("Gemini Flash");
    ASSERT_NE(legacy_flash, nullptr);
    EXPECT_EQ(legacy_flash->provider, "gemini");
    EXPECT_FALSE(legacy_flash->model_name.empty());

    // Self-healing when a Gemini profile was accidentally saved with provider="openai"
    rouen::hosts::LLMConfigEntry corrupted = *flash;
    corrupted.provider = "openai";
    lcm.update_config("Gemini 3.8 Flash", corrupted);
    EXPECT_TRUE(lcm.ensure_standard_configs());
    const auto* healed = lcm.get_config("Gemini 3.8 Flash");
    ASSERT_NE(healed, nullptr);
    EXPECT_EQ(healed->provider, "gemini");
}

TEST(PersonaMultiModelTest, PersonaSpecializationAndMigrationMatrix) {
    auto& pm = PersonaManager::instance();
    auto& lcm = rouen::hosts::LLMConfigManager::instance();
    lcm.ensure_standard_configs();

    // Simulate legacy personas with "Gemini Flash" and run migration
    for (auto& p : pm.personas_) {
        if (p.name == "Autonomous Engineer" || p.name == "Persona Architect" ||
            p.name == "Code & Git Architect" || p.name == "Terminal Specialist") {
            p.llm_config_name = "Gemini Flash";
        }
    }
    pm.sanitize_and_migrate_personas();

    const auto* ae = pm.get_persona_by_name("Autonomous Engineer");
    ASSERT_NE(ae, nullptr);
    EXPECT_EQ(ae->llm_config_name, "Gemini 4 Argon");
    EXPECT_FLOAT_EQ(ae->temperature, 0.1f);
    EXPECT_EQ(ae->thinking_level, "high");
    EXPECT_EQ(ae->max_tool_iterations, 100);
    EXPECT_EQ(ae->max_output_tokens, 16384);

    const auto* pa = pm.get_persona_by_name("Persona Architect");
    ASSERT_NE(pa, nullptr);
    EXPECT_EQ(pa->llm_config_name, "Gemini 4 Argon");
    EXPECT_FLOAT_EQ(pa->temperature, 0.2f);
    EXPECT_EQ(pa->thinking_level, "high");
    EXPECT_EQ(pa->max_tool_iterations, 50);
    EXPECT_EQ(pa->max_output_tokens, 8192);

    const auto* cga = pm.get_persona_by_name("Code & Git Architect");
    ASSERT_NE(cga, nullptr);
    EXPECT_EQ(cga->llm_config_name, "Gemini Pro Custom Tools");
    EXPECT_FLOAT_EQ(cga->temperature, 0.2f);
    EXPECT_EQ(cga->thinking_level, "high");
    EXPECT_EQ(cga->max_tool_iterations, 100);
    EXPECT_EQ(cga->max_output_tokens, 16384);

    const auto* ra = pm.get_persona_by_name("Rouen Assistant");
    ASSERT_NE(ra, nullptr);
    EXPECT_EQ(ra->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_FLOAT_EQ(ra->temperature, 0.1f);
    EXPECT_EQ(ra->thinking_level, "high");
    EXPECT_EQ(ra->max_tool_iterations, 100);
    EXPECT_EQ(ra->max_output_tokens, 16384);

    const auto* aca = pm.get_persona_by_name("Adaptive Card Architect");
    ASSERT_NE(aca, nullptr);
    EXPECT_EQ(aca->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_FLOAT_EQ(aca->temperature, 0.2f);
    EXPECT_EQ(aca->thinking_level, "high");
    EXPECT_EQ(aca->max_tool_iterations, 50);
    EXPECT_EQ(aca->max_output_tokens, 16384);

    const auto* mkd = pm.get_persona_by_name("Media & Knowledge Director");
    ASSERT_NE(mkd, nullptr);
    EXPECT_EQ(mkd->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_FLOAT_EQ(mkd->temperature, 0.3f);
    EXPECT_EQ(mkd->thinking_level, "medium");
    EXPECT_EQ(mkd->max_tool_iterations, 20);
    EXPECT_EQ(mkd->max_output_tokens, 8192);

    const auto* ppl = pm.get_persona_by_name("Personal Productivity Lead");
    ASSERT_NE(ppl, nullptr);
    EXPECT_EQ(ppl->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_FLOAT_EQ(ppl->temperature, 0.2f);
    EXPECT_EQ(ppl->thinking_level, "low");
    EXPECT_EQ(ppl->max_tool_iterations, 20);
    EXPECT_EQ(ppl->max_output_tokens, 8192);

    const auto* term = pm.get_persona_by_name("Terminal Specialist");
    ASSERT_NE(term, nullptr);
    EXPECT_EQ(term->llm_config_name, "Gemini Flash Lite");
    EXPECT_FLOAT_EQ(term->temperature, 0.1f);
    EXPECT_EQ(term->thinking_level, "minimal");
    EXPECT_EQ(term->max_tool_iterations, 15);
    EXPECT_EQ(term->max_output_tokens, 8192);

    const auto* edit = pm.get_persona_by_name("Editor Specialist");
    ASSERT_NE(edit, nullptr);
    EXPECT_EQ(edit->llm_config_name, "Gemini Flash Lite");
    EXPECT_FLOAT_EQ(edit->temperature, 0.1f);
    EXPECT_EQ(edit->thinking_level, "low");
    EXPECT_EQ(edit->max_tool_iterations, 20);
    EXPECT_EQ(edit->max_output_tokens, 8192);

    const auto* git = pm.get_persona_by_name("Git & GitHub Specialist");
    ASSERT_NE(git, nullptr);
    EXPECT_EQ(git->llm_config_name, "Gemini Flash Lite");
    EXPECT_FLOAT_EQ(git->temperature, 0.1f);
    EXPECT_EQ(git->thinking_level, "low");
    EXPECT_EQ(git->max_tool_iterations, 20);
    EXPECT_EQ(git->max_output_tokens, 8192);

    for (const char* leaf_name : {"Archiver of all data", "Directory & Address Book", "Schedule & Timekeeper", "System Health & Metrics", "Mesh Specialist"}) {
        const auto* leaf = pm.get_persona_by_name(leaf_name);
        ASSERT_NE(leaf, nullptr) << "Missing leaf specialist: " << leaf_name;
        EXPECT_EQ(leaf->llm_config_name, "Gemini Flash Lite") << "For persona: " << leaf_name;
        EXPECT_EQ(leaf->thinking_level, "minimal") << "For persona: " << leaf_name;
        EXPECT_EQ(leaf->max_tool_iterations, 10) << "For persona: " << leaf_name;
        EXPECT_EQ(leaf->max_output_tokens, 8192) << "For persona: " << leaf_name;
    }

    const auto* fa = pm.get_persona_by_name("Financial Analyst");
    ASSERT_NE(fa, nullptr);
    EXPECT_EQ(fa->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_EQ(fa->thinking_level, "high");
    EXPECT_EQ(fa->max_tool_iterations, 30);
    EXPECT_EQ(fa->max_output_tokens, 8192);

    const auto* msd = pm.get_persona_by_name("Media & Stream Director");
    ASSERT_NE(msd, nullptr);
    EXPECT_EQ(msd->llm_config_name, "Gemini 3.8 Flash");
    EXPECT_FLOAT_EQ(msd->temperature, 0.2f);
    EXPECT_EQ(msd->thinking_level, "low");
    EXPECT_EQ(msd->max_tool_iterations, 15);
    EXPECT_EQ(msd->max_output_tokens, 8192);

    // Verify LLMHost model resolution for Autonomous Engineer and Terminal Specialist
    auto ae_settings = rouen::hosts::LLMHost::get_current_config(ae->llm_config_name);
    EXPECT_EQ(ae_settings.model_name, "gemini-4-argon");
    auto term_settings = rouen::hosts::LLMHost::get_current_config(term->llm_config_name);
    EXPECT_EQ(term_settings.model_name, "gemini-3.5-flash-lite");
}


