#include "common/battery_stats.h"

#include "settings.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <ctime>

namespace battery_stats {

namespace {

const char* kTag = "BatteryStats";
constexpr char kNamespace[] = "batstats";
// Anything earlier means SNTP has not set the clock since a cold boot.
constexpr time_t kMinValidEpoch = 1700000000;

int32_t NowEpoch() {
    const time_t now = time(nullptr);
    return now >= kMinValidEpoch ? static_cast<int32_t>(now) : 0;
}

}  // namespace

void OnBatteryPower(int pct, int mv) {
    Settings nvs(kNamespace, true);
    if (nvs.GetBool("active")) return;
    const int32_t now = NowEpoch();
    nvs.EraseAll();
    nvs.SetBool("active", true);
    nvs.SetInt("start", now);
    nvs.SetInt("start_pct", pct);
    nvs.SetInt("start_mv", mv);
    nvs.SetInt("last", now);
    nvs.SetInt("last_pct", pct);
    nvs.SetInt("last_mv", mv);
    ESP_LOGI(kTag, "Battery run started at %d%% (%d mV)", pct, mv);
}

void OnUsbPower() {
    Settings nvs(kNamespace, true);
    if (!nvs.GetBool("active")) return;
    nvs.SetBool("active", false);
    nvs.SetInt("end", NowEpoch());
    ESP_LOGI(kTag, "Battery run ended: %d timer + %d button wakes, %d s awake",
             (int)nvs.GetInt("wakes_timer"), (int)nvs.GetInt("wakes_button"),
             (int)nvs.GetInt("awake_s"));
}

void OnWake(bool timer_wake) {
    Settings nvs(kNamespace, true);
    if (!nvs.GetBool("active")) return;
    const char* key = timer_wake ? "wakes_timer" : "wakes_button";
    nvs.SetInt(key, nvs.GetInt(key) + 1);
}

void OnSleep(int pct, int mv) {
    Settings nvs(kNamespace, true);
    if (!nvs.GetBool("active")) return;
    const int32_t awake_s = static_cast<int32_t>(esp_timer_get_time() / 1000000);
    const int32_t now = NowEpoch();
    nvs.SetInt("awake_s", nvs.GetInt("awake_s") + awake_s);
    // A run started before SNTP synced gets its start time back-filled.
    if (now != 0 && nvs.GetInt("start") == 0) {
        nvs.SetInt("start", now - awake_s);
    }
    nvs.SetInt("last", now);
    nvs.SetInt("last_pct", pct);
    nvs.SetInt("last_mv", mv);
}

std::string RunJson() {
    Settings nvs(kNamespace, false);
    std::string json = "{\"active\":";
    json += nvs.GetBool("active") ? "true" : "false";
    const char* keys[] = {"start", "start_pct", "start_mv", "last", "last_pct",
                          "last_mv", "end", "wakes_timer", "wakes_button", "awake_s"};
    for (const char* key : keys) {
        json += ",\"";
        json += key;
        json += "\":" + std::to_string(nvs.GetInt(key));
    }
    json += "}";
    return json;
}

}  // namespace battery_stats
