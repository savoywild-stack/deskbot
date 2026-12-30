#include "reminder.h"

#include <algorithm>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"
#include "settings.h"

#define TAG "Reminder"

namespace {
constexpr size_t kMaxItems = 10;
constexpr size_t kMaxText = 200;          // bytes
constexpr int kMaxRings = 3;
constexpr time_t kRepeatSeconds = 5 * 60;
constexpr time_t kClockIsSet = 1767225600;  // 2026-01-01; before this the clock is not synced
constexpr time_t kDay = 24 * 60 * 60;

// The firmware keeps local time in the system clock, so no time zone is applied here.
std::string FormatTime(time_t t) {
    struct tm tm;
    gmtime_r(&t, &tm);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &tm);
    return buffer;
}

// The wake word message is built without JSON escaping, so remove special characters.
std::string Clean(const std::string& text) {
    std::string out;
    for (char c : text) {
        bool special = c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20;
        out += special ? ' ' : c;
    }
    return out;
}
}  // namespace

void Reminder::Start() {
    Load();
    AddTools();
    esp_timer_create_args_t args = {};
    args.callback = [](void*) {
        Application::GetInstance().Schedule([]() { Reminder::GetInstance().Check(time(nullptr)); });
    };
    args.name = "reminder";
    args.skip_unhandled_events = true;
    esp_timer_handle_t timer = nullptr;
    ESP_ERROR_CHECK(esp_timer_create(&args, &timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer, 2000000));
}

void Reminder::Load() {
    Settings settings("deskbot", false);
    cJSON* root = cJSON_Parse(settings.GetString("list", "[]").c_str());
    cJSON* entry = nullptr;
    cJSON_ArrayForEach(entry, root) {
        cJSON* id = cJSON_GetObjectItem(entry, "i");
        cJSON* text = cJSON_GetObjectItem(entry, "t");
        cJSON* due = cJSON_GetObjectItem(entry, "d");
        cJSON* next = cJSON_GetObjectItem(entry, "n");
        cJSON* rings = cJSON_GetObjectItem(entry, "r");
        if (!cJSON_IsNumber(id) || !cJSON_IsString(text) || !cJSON_IsNumber(due) ||
            !cJSON_IsNumber(next) || !cJSON_IsNumber(rings)) {
            continue;
        }
        items_.push_back(Item{id->valueint, text->valuestring, static_cast<time_t>(due->valuedouble),
                              static_cast<time_t>(next->valuedouble), rings->valueint,
                              cJSON_IsTrue(cJSON_GetObjectItem(entry, "e")) != 0});
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %u reminders", static_cast<unsigned>(items_.size()));
}

void Reminder::Save() {
    cJSON* root = cJSON_CreateArray();
    for (const auto& item : items_) {
        cJSON* entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "i", item.id);
        cJSON_AddStringToObject(entry, "t", item.text.c_str());
        cJSON_AddNumberToObject(entry, "d", static_cast<double>(item.due));
        cJSON_AddNumberToObject(entry, "n", static_cast<double>(item.next));
        cJSON_AddNumberToObject(entry, "r", item.rings);
        cJSON_AddBoolToObject(entry, "e", item.daily);
        cJSON_AddItemToArray(root, entry);
    }
    char* json = cJSON_PrintUnformatted(root);
    if (json != nullptr) {
        Settings settings("deskbot", true);
        settings.SetString("list", json);
        cJSON_free(json);
    }
    cJSON_Delete(root);
}

Reminder::Item* Reminder::Find(int id) {
    for (auto& item : items_) {
        if (item.id == id) {
            return &item;
        }
    }
    return nullptr;
}

void Reminder::NextDay(Item& item, time_t now) {
    while (item.due <= now) {
        item.due += kDay;
    }
    item.next = item.due;
    item.rings = 0;
}

// Runs in the main task every two seconds.
void Reminder::Check(time_t now) {
    auto& app = Application::GetInstance();
    if (now < kClockIsSet || app.GetDeviceState() != kDeviceStateIdle) {
        return;
    }

    if (!pending_prompt_.empty()) {
        if (now - pending_since_ > 60) {
            pending_prompt_.clear();  // the user was busy; the next ring will ask again
            return;
        }
        if (chimes_left_ > 0) {
            chimes_left_--;
            app.PlaySound(Lang::Sounds::OGG_EXCLAMATION);
            return;
        }
        // Hand the reminder to the assistant so that it says it aloud and listens.
        std::string prompt = std::move(pending_prompt_);
        pending_prompt_.clear();
        app.WakeWordInvoke(prompt);
        return;
    }

    for (auto& item : items_) {
        if (item.next > now) {
            continue;
        }
        if (item.rings >= kMaxRings) {
            if (item.daily) {
                NextDay(item, now);  // nobody answered today
                Save();
                return;
            }
            continue;  // stays in the list until it is completed or deleted
        }
        item.rings++;
        item.next = now + kRepeatSeconds;
        Save();
        ESP_LOGI(TAG, "Ringing %d (%d/%d)", item.id, item.rings, kMaxRings);
        pending_prompt_ = "وصل وقت التذكير رقم " + std::to_string(item.id) + ": " + Clean(item.text) +
                          ". فكرني بيه دابا بالدارجة وسولني واش كملتو.";
        pending_since_ = now;
        chimes_left_ = 2;
        app.Alert("تذكير", item.text.c_str(), "happy", Lang::Sounds::OGG_EXCLAMATION);
        return;
    }
}

void Reminder::AddTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.clock.get_time",
                "Current local date and time of the user. Always use this tool for any question about "
                "the time or date, and do not trust any other clock.",
                PropertyList(), [](const PropertyList&) -> ToolResult {
                    time_t now = time(nullptr);
                    if (now < kClockIsSet) {
                        return std::unexpected("The clock is not set yet");
                    }
                    return ReturnValue(FormatTime(now));
                });

    mcp.AddTool(
        "self.reminder.add",
        "Save a reminder on this device (ذكرني / فكرني). The device itself rings at that time.\n"
        "For 'after X minutes or hours' set minutes_from_now. For a clock time set hour (0-23), "
        "minute and days_from_now (0 today, 1 tomorrow).\n"
        "Set daily to true only if the user wants it every day. Then tell the user the exact time "
        "that this tool returns.",
        PropertyList({Property("text", kPropertyTypeString),
                      Property("minutes_from_now", kPropertyTypeInteger, 0, 0, 525600),
                      Property("hour", kPropertyTypeInteger, -1, -1, 23),
                      Property("minute", kPropertyTypeInteger, 0, 0, 59),
                      Property("days_from_now", kPropertyTypeInteger, 0, 0, 365),
                      Property("daily", kPropertyTypeBoolean, false)}),
        [this](const PropertyList& properties) -> ToolResult {
            time_t now = time(nullptr);
            if (now < kClockIsSet) {
                return std::unexpected("The clock is not set yet");
            }
            auto text = properties["text"].value<std::string>();
            if (text.empty() || text.size() > kMaxText) {
                return std::unexpected("The text is empty or too long; make it shorter");
            }
            if (items_.size() >= kMaxItems) {
                return std::unexpected("The list is full (10). Ask the user which one to delete");
            }
            int minutes = properties["minutes_from_now"].value<int>();
            int hour = properties["hour"].value<int>();
            int days = properties["days_from_now"].value<int>();
            time_t due;
            if (minutes > 0) {
                due = now + static_cast<time_t>(minutes) * 60;
            } else if (hour >= 0) {
                due = now - now % kDay + days * kDay + hour * 3600 +
                      properties["minute"].value<int>() * 60;
                if (due <= now) {
                    due += kDay;  // that time already passed today
                }
            } else {
                return std::unexpected("Give minutes_from_now or hour");
            }
            int id = 1;
            while (Find(id) != nullptr) {
                id++;
            }
            items_.push_back(Item{id, text, due, due, 0, properties["daily"].value<bool>()});
            Save();
            return ReturnValue("Saved reminder " + std::to_string(id) + " for " + FormatTime(due) +
                               (items_.back().daily ? ", every day" : ""));
        });

    mcp.AddTool("self.reminder.list", "List the saved reminders with their ids and times.",
                PropertyList(), [this](const PropertyList&) -> ToolResult {
                    if (items_.empty()) {
                        return ReturnValue(std::string("No reminders"));
                    }
                    std::string out;
                    for (const auto& item : items_) {
                        out += std::to_string(item.id) + ") " + item.text + " - " +
                               FormatTime(item.due) + (item.daily ? " daily" : "") + "\n";
                    }
                    return ReturnValue(out);
                });

    mcp.AddTool("self.reminder.complete",
                "The user finished a reminder (كملت / درتها). A daily one comes back the next day.",
                PropertyList({Property("id", kPropertyTypeInteger)}),
                [this](const PropertyList& properties) -> ToolResult {
                    Item* item = Find(properties["id"].value<int>());
                    if (item == nullptr) {
                        return std::unexpected("Unknown id; call self.reminder.list first");
                    }
                    if (item->daily) {
                        NextDay(*item, time(nullptr));
                    } else {
                        items_.erase(items_.begin() + (item - items_.data()));
                    }
                    Save();
                    return ReturnValue(std::string("Done"));
                });

    mcp.AddTool("self.reminder.snooze", "Ring a reminder again later (من بعد / أجل).",
                PropertyList({Property("id", kPropertyTypeInteger),
                              Property("minutes", kPropertyTypeInteger, 10, 1, 1440)}),
                [this](const PropertyList& properties) -> ToolResult {
                    Item* item = Find(properties["id"].value<int>());
                    if (item == nullptr) {
                        return std::unexpected("Unknown id; call self.reminder.list first");
                    }
                    item->next = time(nullptr) + properties["minutes"].value<int>() * 60;
                    item->rings = 0;
                    Save();
                    return ReturnValue("Will ring at " + FormatTime(item->next));
                });

    mcp.AddTool("self.reminder.delete", "Delete a reminder for good.",
                PropertyList({Property("id", kPropertyTypeInteger)}),
                [this](const PropertyList& properties) -> ToolResult {
                    Item* item = Find(properties["id"].value<int>());
                    if (item == nullptr) {
                        return std::unexpected("Unknown id; call self.reminder.list first");
                    }
                    items_.erase(items_.begin() + (item - items_.data()));
                    Save();
                    return ReturnValue(std::string("Deleted"));
                });
}
