#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "../src/helpers/config_service.hpp"
#include "../src/helpers/glaze_include.hpp"
#include "../src/helpers/notification_store.hpp"
#include "../src/helpers/notify_service.hpp"
#include "../src/hosts/event_bus_host.hpp"
#include "../src/hosts/rouen_mesh_host.hpp"
#include "../src/registrar.hpp"

using namespace rouen::helpers;
using namespace rouen::hosts;

namespace {

class NotificationsTest : public ::testing::Test {
protected:
    void SetUp() override {
        CONFIG_SERVICE()->set_env_value("ROUEN_SPOKEN_NOTIFICATIONS", "0", false);

        auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_db_path_ = (std::filesystem::temp_directory_path() /
                         ("rouen_test_notifications_" + std::to_string(now_ns) + ".db")).string();
        store_ = std::make_unique<notification_store>(temp_db_path_);
        notify_service::set_store_for_testing(store_.get());
        event_bus_host::instance().clear();
    }

    void TearDown() override {
        notify_service::set_store_for_testing(nullptr);
        registrar::remove<std::function<void(const std::string&)>>("notify");
        registrar::remove<std::function<bool(const notify_service::notification_payload&)>>("notify_structured");
        event_bus_host::instance().clear();
        store_.reset();
        std::error_code ec;
        std::filesystem::remove(temp_db_path_, ec);
        std::filesystem::remove(temp_db_path_ + "-wal", ec);
        std::filesystem::remove(temp_db_path_ + "-shm", ec);
    }

    std::string temp_db_path_;
    std::unique_ptr<notification_store> store_;
};

TEST_F(NotificationsTest, StorePersistenceFilteringAndDeduplication) {
    auto [id1, ins1] = store_->record(stored_notification{
        .external_id = "1796724606139_000001",
        .received_at_ms = 1796724606139ULL,
        .received_at_iso = "2026-12-08T10:10:06Z",
        .source = "iphone:BOG",
        .app = "",
        .title = "",
        .body = "[BOG] Payment: 25.00 GEL at Coffee Shop",
        .message = "[BOG] Payment: 25.00 GEL at Coffee Shop"
    });
    EXPECT_TRUE(ins1);
    EXPECT_GT(id1, 0);

    // Re-recording same external_id enriches structured fields without duplicating
    auto [id1_dup, ins1_dup] = store_->record(stored_notification{
        .external_id = "1796724606139_000001",
        .received_at_ms = 1796724606139ULL,
        .received_at_iso = "2026-12-08T10:10:06Z",
        .source = "iphone:BOG",
        .app = "BOG",
        .title = "Payment",
        .body = "25.00 GEL at Coffee Shop",
        .message = "[BOG] Payment: 25.00 GEL at Coffee Shop"
    });
    EXPECT_FALSE(ins1_dup);
    EXPECT_EQ(id1, id1_dup);
    EXPECT_EQ(store_->count(), 1u);

    auto [id2, ins2] = store_->record(stored_notification{
        .external_id = "1796724700000_000002",
        .received_at_ms = 1796724700000ULL,
        .received_at_iso = "2026-12-08T10:11:40Z",
        .source = "local",
        .app = "Build",
        .title = "Ninja",
        .body = "Target rouen compiled cleanly",
        .message = "[Build] Ninja: Target rouen compiled cleanly"
    });
    EXPECT_TRUE(ins2);
    EXPECT_NE(id1, id2);
    EXPECT_EQ(store_->count(), 2u);
    EXPECT_EQ(store_->count(true), 2u);

    // Filter by app (case-insensitive)
    auto bog = store_->query(notification_query{.app = "bog"});
    ASSERT_EQ(bog.size(), 1u);
    EXPECT_EQ(bog[0].app, "BOG");
    EXPECT_EQ(bog[0].title, "Payment");
    EXPECT_EQ(bog[0].body, "25.00 GEL at Coffee Shop");

    // Search by substring across fields
    auto searched = store_->query(notification_query{.search = "coffee"});
    ASSERT_EQ(searched.size(), 1u);
    EXPECT_EQ(searched[0].external_id, "1796724606139_000001");

    // Filter by source prefix
    auto iphone_only = store_->query(notification_query{.source = "iphone"});
    ASSERT_EQ(iphone_only.size(), 1u);
    EXPECT_EQ(iphone_only[0].app, "BOG");

    // Mark single item read and filter unread_only
    store_->mark_read(id1);
    EXPECT_EQ(store_->count(true), 1u);
    auto unread = store_->query(notification_query{.unread_only = true});
    ASSERT_EQ(unread.size(), 1u);
    EXPECT_EQ(unread[0].id, id2);

    // Mark all read
    store_->mark_read(0);
    EXPECT_EQ(store_->count(true), 0u);
}

TEST_F(NotificationsTest, NotifyServiceBridgesToEventBusAndHonorsDedup) {
    // Ensure event_bus_host registers its "event_bus_publish" hook
    auto& bus = event_bus_host::instance();
    notify_service const svc;

    std::vector<rouen::events::rouen_event> wildcard_events;
    std::vector<rouen::events::rouen_event> bog_events;

    auto sub_all = bus.subscribe("notification:*", [&](const rouen::events::rouen_event& evt) {
        wildcard_events.push_back(evt);
    });
    auto sub_bog = bus.subscribe("notification:iphone:bog", [&](const rouen::events::rouen_event& evt) {
        bog_events.push_back(evt);
    });

    notify_service::notification_payload payload{
        .external_id = "1796725000000_000001",
        .source = "iphone:BOG",
        .app = "BOG",
        .title = "Card Payment",
        .body = "14.90 GEL at Bakery",
        .received_at_ms = 1796725000000ULL,
        .spoken = false,
        .honor_spoken_flag = true
    };

    EXPECT_TRUE(notify_service::emit(payload));
    // Duplicate external_id must be ignored and must not re-emit
    EXPECT_FALSE(notify_service::emit(payload));

    bus.dispatch_pending_events();

    ASSERT_EQ(wildcard_events.size(), 1u);
    ASSERT_EQ(bog_events.size(), 1u);
    EXPECT_EQ(bog_events[0].topic, "notification:iphone:bog");
    EXPECT_EQ(bog_events[0].source_id, "iphone:BOG");
    EXPECT_EQ(bog_events[0].payload["app"].get<std::string>(), "BOG");
    EXPECT_EQ(bog_events[0].payload["body"].get<std::string>(), "14.90 GEL at Bakery");

    bus.unsubscribe(sub_all);
    bus.unsubscribe(sub_bog);
}

TEST_F(NotificationsTest, MeshHubDiscoveryAndRecentBackfill) {
    auto& mesh = rouen_mesh_host::instance();
    mesh.initialize();
    auto cfg = mesh.get_config();
    cfg.client_id = "rouen-hub-node";
    mesh.set_config(cfg);

    notify_service const svc;

    // 1. Register notification-hub service advertisement and verify discovery
    rouen::mesh::mesh_service_info hub_svc{
        .client_id = "rouen-hub-node",
        .service = "notification-hub",
        .protocol = "http",
        .target_port = 8081,
        .capabilities = {"notification_hub"}
    };
    std::string svc_json;
    ASSERT_EQ(glz::write_json(hub_svc, svc_json), glz::error_code::none);
    mesh.set_registry_value("services/rouen-hub-node/notification-hub", svc_json, true);

    auto hub = mesh.find_notification_hub();
    ASSERT_TRUE(hub.has_value());
    EXPECT_EQ(hub->first, "rouen-hub-node");
    EXPECT_EQ(hub->second, 8081);

    // 2. Simulate structured notifications/recent/* record missed while offline
    rouen::mesh::recent_notification_dto recent{
        .id = "1796724606139_000099",
        .received_at_ms = 1796724606139ULL,
        .received_at_iso = "2026-12-08T10:10:06Z",
        .source = "iphone:BOG",
        .app = "BOG",
        .title = "Transfer Received",
        .body = "+500.00 GEL",
        .formatted_message = "[BOG] Transfer Received: +500.00 GEL",
        .spoken = false
    };
    std::string recent_json;
    ASSERT_EQ(glz::write_json(recent, recent_json), glz::error_code::none);
    mesh.set_registry_value("notifications/recent/1796724606139_000099", recent_json, false);

    EXPECT_EQ(mesh.reconcile_recent_notifications(true), 1u);
    // Second reconcile must be idempotent (0 new inserts)
    EXPECT_EQ(mesh.reconcile_recent_notifications(true), 0u);

    auto stored = store_->query(notification_query{.app = "BOG"});
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored[0].external_id, "1796724606139_000099");
    EXPECT_EQ(stored[0].title, "Transfer Received");
    EXPECT_EQ(stored[0].body, "+500.00 GEL");

    // 3. Simulate real-time inbox delivery paired with notifications/recent/*
    rouen::mesh::recent_notification_dto live_recent{
        .id = "1796724800000_000100",
        .received_at_ms = 1796724800000ULL,
        .received_at_iso = "2026-12-08T10:13:20Z",
        .source = "iphone:BOG",
        .app = "BOG",
        .title = "ATM Withdrawal",
        .body = "100.00 GEL",
        .formatted_message = "[BOG] ATM Withdrawal: 100.00 GEL",
        .spoken = false
    };
    std::string live_recent_json;
    ASSERT_EQ(glz::write_json(live_recent, live_recent_json), glz::error_code::none);
    mesh.set_registry_value("notifications/recent/1796724800000_000100", live_recent_json, false);

    rouen::mesh::inbox_notification_dto live_inbox{
        .message = "[BOG] ATM Withdrawal: 100.00 GEL",
        .from_client = "iphone:BOG",
        .spoken = false,
        .timestamp_ms = 1796724800000ULL
    };
    std::string live_inbox_json;
    ASSERT_EQ(glz::write_json(live_inbox, live_inbox_json), glz::error_code::none);
    mesh.set_registry_value("notifications/inbox/rouen-hub-node/1796724800000_000100", live_inbox_json, true);

    mesh.process_incoming_notifications();

    // Inbox must be consumed & cleared
    EXPECT_TRUE(mesh.get_registry_entries("notifications/inbox/rouen-hub-node/").empty());
    // Structured fields must be persisted in SQLite
    auto after_live = store_->query(notification_query{.search = "ATM"});
    ASSERT_EQ(after_live.size(), 1u);
    EXPECT_EQ(after_live[0].app, "BOG");
    EXPECT_EQ(after_live[0].title, "ATM Withdrawal");
    EXPECT_EQ(after_live[0].body, "100.00 GEL");
}

} // namespace
