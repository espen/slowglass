#include "application.h"

#include "boards/zectrix-s3-epaper-4.2/custom_lcd_display.h"
#include "boards/zectrix-s3-epaper-4.2/config.h"
#include "board.h"
#include "common/battery_stats.h"
#include "common/data_source.h"
#include "common/photo_storage.h"
#include <algorithm>

#include "ui/page_config.h"
#include "widgets/widget_registry.h"
#include "display.h"
#include "settings.h"
#include "ui/rawdraw_ui_manager.h"
#include "wifi_manager.h"

#include <esp_mac.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_pm.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_wifi.h>

#include <ctime>

namespace {

constexpr char kTag[] = "Application";
constexpr char kSyncNamespace[] = "sync";
constexpr char kSyncIntervalKey[] = "sync_interval";
constexpr char kGalleryNamespace[] = "gallery";
constexpr char kSlideshowIntervalKey[] = "slide_min";
// Battery duty cycle: short awake window per wake, then deep sleep with an
// hourly timer wake so the weather stays current off USB.
constexpr int kBatteryAwakeWindowMinutes = 4;
// Failsafe for unattended timer wakes (e.g. WiFi down); the normal path
// sleeps within seconds once fetches and the refresh finish.
constexpr int kBatteryTimerWakeFailsafeMinutes = 1;
// Idle seconds required before a quick sleep, so a render queued by a
// just-finished fetch has registered as a pending refresh.
constexpr int kQuickSleepIdleSeconds = 3;
constexpr int64_t kBatterySleepIntervalMinutes = 60;
// How often the main loop checks for USB being plugged in or pulled.
constexpr int kPowerSourceCheckSeconds = 60;
// Longest a timer wake keeps WiFi up for SNTP once its fetches are done.
constexpr int kWifiOffSntpWaitSeconds = 10;

std::atomic<bool> s_sntp_synced{false};
constexpr int kSettingsSlideshowIndex = 3;
constexpr int kSettingsWifiIndex = 5;
constexpr int kSettingsHttpServerIndex = 6;
constexpr int kSettingsLanIpIndex = 7;

std::string FormatMinutesLabel(int minutes) {
    if (minutes <= 0) return "Off";
    char buf[16];
    snprintf(buf, sizeof(buf), "%dmin", minutes);
    return buf;
}

const char* FormatMinutesLogLabel(int minutes) {
    return minutes <= 0 ? "Off" : "On";
}

int NextSlideshowInterval(int current) {
    static constexpr int kOptions[] = {0, 5, 10, 30};
    for (size_t i = 0; i < sizeof(kOptions) / sizeof(kOptions[0]); ++i) {
        if (kOptions[i] == current) {
            return kOptions[(i + 1) % (sizeof(kOptions) / sizeof(kOptions[0]))];
        }
    }
    return 5;
}

void UpdateWifiSettingsItem(rawdraw::SettingsRenderer* renderer, bool connected,
                            const char* value = nullptr) {
    if (!renderer) return;
    renderer->UpdateChecked(kSettingsWifiIndex, connected);
    renderer->UpdateItem(kSettingsWifiIndex, value ? value : (connected ? "Connected" : "Not connected"));
}

void UpdateHttpServerSettingsItem(rawdraw::SettingsRenderer* renderer, bool running,
                                  const std::string& ip_address = "") {
    if (!renderer) return;
    std::string value;
    if (running && !ip_address.empty()) {
        value = "http://" + ip_address;
    } else if (!ip_address.empty()) {
        value = ip_address;
    } else {
        value = running ? "On" : "Off";
    }
    renderer->UpdateChecked(kSettingsHttpServerIndex, running);
    renderer->UpdateItem(kSettingsHttpServerIndex, value);
}

void UpdateLanIpSettingsItem(rawdraw::SettingsRenderer* renderer, const std::string& ip_address) {
    if (!renderer) return;
    renderer->UpdateItem(kSettingsLanIpIndex, ip_address.empty() ? "None" : ip_address);
}

void StartSntpClockSyncOnce() {
    static bool s_started = false;
    if (s_started) return;

    // UTC: nothing on-screen shows device-local wall time, and the door sign
    // compares UTC epochs against feed timestamps that carry their own offsets.
    setenv("TZ", "UTC0", 1);
    tzset();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.cloudflare.com");
    esp_sntp_setservername(2, "time.google.com");
    esp_sntp_set_time_sync_notification_cb([](struct timeval*) {
        time_t now = 0;
        time(&now);
        struct tm local_tm = {};
        localtime_r(&now, &local_tm);
        char time_buf[32] = {};
        strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &local_tm);
        ESP_LOGI(kTag, "SNTP time synchronized: %s", time_buf);
        s_sntp_synced.store(true, std::memory_order_release);
        Application::GetInstance().UpdateStatusBarForUi();
    });
    esp_sntp_init();
    s_started = true;
    ESP_LOGI(kTag, "SNTP started: tz=UTC servers=pool.ntp.org,time.cloudflare.com,time.google.com");
}

// Battery: scale the CPU down and light-sleep while idle (mostly the ~20 s
// e-paper busy wait). USB keeps full speed and no light sleep so the USB
// console stays up.
void ApplyPowerManagement(bool on_battery) {
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm = {};
    pm.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm.min_freq_mhz = on_battery ? 40 : CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm.light_sleep_enable = on_battery;
    const esp_err_t err = esp_pm_configure(&pm);
    ESP_LOGI(kTag, "Power management for %s: %d-%d MHz, light sleep %s (%s)",
             on_battery ? "battery" : "USB", pm.min_freq_mhz, pm.max_freq_mhz,
             on_battery ? "on" : "off", esp_err_to_name(err));
#else
    (void)on_battery;
#endif
}

void ReadBattery(int& pct, int& mv) {
    auto& board = Board::GetInstance();
    bool charging = false;
    bool discharging = false;
    pct = -1;
    board.GetBatteryLevel(pct, charging, discharging);
    mv = board.GetBatteryMillivolts();
}

// Start (or continue) the battery-run log shown on /device, or close it on USB.
void RecordPowerSource(bool on_battery) {
    if (on_battery) {
        int pct = 0;
        int mv = 0;
        ReadBattery(pct, mv);
        battery_stats::OnBatteryPower(pct, mv);
    } else {
        battery_stats::OnUsbPower();
    }
}

void RecordBatterySleep() {
    int pct = 0;
    int mv = 0;
    ReadBattery(pct, mv);
    battery_stats::OnSleep(pct, mv);
}

bool IsLocalHttpServiceRunning(const ui::RawDrawUiManager* manager) {
    return manager != nullptr && manager->IsHttpServerRunning();
}

// The narrow UI surface widget data callbacks may touch. Application is a
// singleton that outlives everything, so capturing `this` is safe.
widgets::WidgetContext MakeWidgetContext(Application* app) {
    widgets::WidgetContext ctx;
    ctx.current_page = [app]() {
        auto* manager = app->GetRawDrawUiManager();
        return manager ? manager->GetCurrentPage() : ui::RawDrawPageId::Count;
    };
    ctx.request_full_refresh = [app]() {
        if (auto* manager = app->GetRawDrawUiManager()) manager->RequestFullRefresh();
    };
    ctx.request_active_page_refresh = [app]() {
        if (auto* manager = app->GetRawDrawUiManager()) manager->RequestActivePageRefresh();
    };
    return ctx;
}

// Widgets name their data source after themselves ("weather").
void ActivateSourceForPage(ui::RawDrawPageId page) {
    const auto* widget = widgets::FindWidget(page);
    data_sources_set_active(widget ? widget->name : nullptr);
}

}  // namespace

Application::Application() = default;

Application::~Application() {
    if (sleep_timer_ != nullptr) {
        esp_timer_stop(sleep_timer_);
        esp_timer_delete(sleep_timer_);
        sleep_timer_ = nullptr;
    }
}

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    AudioCodec* codec = board.GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGE(kTag, "Audio codec is null");
        SetDeviceState(kDeviceStateFatalError);
        return;
    }

    audio_service_.Initialize(codec);
    audio_service_.Start();

    Display* display = board.GetDisplay();
    if (display == nullptr) {
        ESP_LOGW(kTag, "No display available, skipping init");
        SetDeviceState(kDeviceStateFatalError);
        return;
    }
    if (photo_storage_init() == 0) {
        ESP_LOGI(kTag, "Photo storage ready (%d photos)", photo_get_count());
    } else {
        ESP_LOGW(kTag, "Photo storage init failed");
    }

    auto* lcd = static_cast<CustomLcdDisplay*>(display);
    widgets::InitAll();  // widget boot hooks before any UI/page-config reads
    rawdraw_ui_manager_ = std::make_unique<ui::RawDrawUiManager>();
    rawdraw_ui_manager_->Init(lcd, [lcd](const rawdraw::Rect&, bool urgent) {
        if (urgent) {
            lcd->RequestUrgentFullRefresh();
        } else {
            lcd->RequestUrgentRefresh();
        }
    });
    // Only the on-screen page's data source polls, on USB and battery alike.
    ActivateSourceForPage(rawdraw_ui_manager_->GetCurrentPage());
    rawdraw_ui_manager_->SetPageSwitchCallback(
        [](ui::RawDrawPageId page) { ActivateSourceForPage(page); });

    if (auto* sr = rawdraw_ui_manager_->GetSettingsRenderer()) {
        Settings gallery_nvs(kGalleryNamespace, false);
        int slideshow_interval = gallery_nvs.GetInt(kSlideshowIntervalKey, 5);
        if (slideshow_interval != 0 && slideshow_interval != 5 &&
            slideshow_interval != 10 && slideshow_interval != 30) {
            slideshow_interval = 5;
        }
        ESP_LOGI(kTag, "Startup gallery fullscreen slideshow: %s, interval=%s",
                 FormatMinutesLogLabel(slideshow_interval),
                 FormatMinutesLabel(slideshow_interval).c_str());
        rawdraw_ui_manager_->SetGallerySlideshowIntervalMinutes(slideshow_interval);

        std::vector<rawdraw::SettingsItemDef> items;
        items.push_back({"System", "", nullptr, rawdraw::SettingsItemType::Section, false});
        items.push_back({"Restart", "Run", nullptr, rawdraw::SettingsItemType::Action, false,
                         []() { esp_restart(); }});
        items.push_back({"Gallery", "", nullptr, rawdraw::SettingsItemType::Section, false});
        items.push_back({"Slideshow", FormatMinutesLabel(slideshow_interval), nullptr,
                         rawdraw::SettingsItemType::Action, false,
                         [this, sr]() {
                             Settings nvs(kGalleryNamespace, true);
                             const int current = nvs.GetInt(kSlideshowIntervalKey, 5);
                             const int next = NextSlideshowInterval(current);
                             nvs.SetInt(kSlideshowIntervalKey, next);
                             if (rawdraw_ui_manager_) {
                                 rawdraw_ui_manager_->SetGallerySlideshowIntervalMinutes(next);
                             }
                             if (next > 0 && sleep_timer_ != nullptr) {
                                 esp_timer_stop(sleep_timer_);
                                 ESP_LOGI(kTag, "Sync sleep timer paused while gallery slideshow is enabled");
                             } else if (next <= 0 &&
                                        (wifi_connected_.load(std::memory_order_acquire) ||
                                         WifiManager::GetInstance().IsConnected())) {
                                 ArmSyncSleepTimer();
                             }
                             sr->UpdateItem(kSettingsSlideshowIndex, FormatMinutesLabel(next));
                         }});
        items.push_back({"Network", "", nullptr, rawdraw::SettingsItemType::Section, false});
        items.push_back({"Wi-Fi", "Not connected", nullptr, rawdraw::SettingsItemType::Checkbox, false,
                         [this, sr]() {
                             auto& wifi = WifiManager::GetInstance();
                             if (wifi_connected_.load(std::memory_order_acquire) || wifi.IsConnected()) {
                                 ESP_LOGI(kTag, "Wi-Fi setting toggled OFF");
                                 if (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsLanHttpServerRunning()) {
                                     rawdraw_ui_manager_->StopLanHttpServer();
                                     UpdateHttpServerSettingsItem(sr, false);
                                 }
                                 wifi.StopStation();
                                 wifi_connected_.store(false, std::memory_order_release);
                                 UpdateWifiSettingsItem(sr, false);
                                 UpdateLanIpSettingsItem(sr, "");
                             } else {
                                 ESP_LOGI(kTag, "Wi-Fi setting toggled ON");
                                 UpdateWifiSettingsItem(sr, false, "Connecting");
                                 wifi.StartStation();
                             }
                             UpdateStatusBarForUi();
                         }});
        items.push_back({"LAN Server", "Off", nullptr, rawdraw::SettingsItemType::Checkbox, false,
                         [this, sr]() {
                             if (!rawdraw_ui_manager_) return;
                             if (rawdraw_ui_manager_->IsLanHttpServerRunning()) {
                                 ESP_LOGI(kTag, "LAN HTTP server toggled OFF");
                                 rawdraw_ui_manager_->StopLanHttpServer();
                                 UpdateHttpServerSettingsItem(sr, false);
                                 UpdateStatusBarForUi();
                                 if (wifi_connected_.load(std::memory_order_acquire) ||
                                     WifiManager::GetInstance().IsConnected()) {
                                     ArmSyncSleepTimer();
                                 }
                                 return;
                             }

                             auto& wifi = WifiManager::GetInstance();
                             if (!wifi_connected_.load(std::memory_order_acquire) && !wifi.IsConnected()) {
                                 ESP_LOGW(kTag, "LAN HTTP server requires WiFi connection");
                                 UpdateHttpServerSettingsItem(sr, false, "Needs WiFi first");
                                 UpdateStatusBarForUi();
                                 return;
                             }
                             const std::string ip = wifi.GetIpAddress();
                             if (ip.empty()) {
                                 ESP_LOGW(kTag, "LAN HTTP server requires station IP");
                                 UpdateHttpServerSettingsItem(sr, false, "Waiting for IP");
                                 UpdateStatusBarForUi();
                                 return;
                             }
                             const bool started = rawdraw_ui_manager_->StartLanHttpServer(ip);
                             ESP_LOGI(kTag, "LAN HTTP server toggled ON: started=%d url=http://%s/",
                                      started ? 1 : 0, ip.c_str());
                             if (started && sleep_timer_ != nullptr) {
                                 esp_timer_stop(sleep_timer_);
                                 ESP_LOGI(kTag, "Sync sleep timer paused while LAN HTTP server is running");
                             }
                             UpdateHttpServerSettingsItem(sr, started, started ? ip : "");
                             UpdateLanIpSettingsItem(sr, started ? ip : WifiManager::GetInstance().GetIpAddress());
                             UpdateStatusBarForUi();
                         }});
        items.push_back({"LAN IP", "None", nullptr, rawdraw::SettingsItemType::Normal, false});
        items.push_back({"Power Saving", "Sleep now", nullptr,
                         rawdraw::SettingsItemType::Action, false,
                         [this]() {
                             ESP_LOGI(kTag, "Manual sleep requested from settings");
                             EnterManualSleep();
                         }});
        items.push_back({"About", "", nullptr, rawdraw::SettingsItemType::Section, false});
        items.push_back({"Firmware", PROJECT_VER, nullptr, rawdraw::SettingsItemType::Normal, false});
        sr->SetItems(items);
        sr->SetFirmwareVersion("v" PROJECT_VER);

        uint8_t mac_bytes[6] = {};
        esp_read_mac(mac_bytes, ESP_MAC_WIFI_STA);
        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac_bytes[0], mac_bytes[1], mac_bytes[2],
                 mac_bytes[3], mac_bytes[4], mac_bytes[5]);
        sr->SetDeviceInfo(mac_str, "ESP32-S3");
    }

    ESP_LOGI(kTag, "Rawdraw gallery UI initialized");
    // A timer wake redraws once its fetches land; an extra cached-data
    // refresh first would cost another full 4-color panel cycle.
    const bool timer_wake = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
    if (esp_reset_reason() == ESP_RST_DEEPSLEEP && !timer_wake) {
        ESP_LOGI(kTag, "Wake from deep sleep: flash activity LED and refresh UI");
        board.FlashActivityLed();
        if (rawdraw_ui_manager_) {
            rawdraw_ui_manager_->RequestActivePageRefresh();
        }
    }
    // Failsafe on battery: arm the sleep timer at boot so a wake with broken
    // WiFi still goes back to sleep instead of draining the battery. A later
    // WiFi connect re-arms the window from that moment.
    const bool on_battery = IsOnBatteryPower();
    ApplyPowerManagement(on_battery);
    RecordPowerSource(on_battery);
    if (on_battery) {
        if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
            battery_stats::OnWake(timer_wake);
        }
        quick_sleep_.store(timer_wake, std::memory_order_release);
        ArmSyncSleepTimer();
    }

    // Set up WiFi status callback to update StatusBar
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        switch (event) {
            case NetworkEvent::Connected:
                ESP_LOGI(kTag, "WiFi connected: %s", data.c_str());
                wifi_connected_.store(true, std::memory_order_release);
                StartSntpClockSyncOnce();
                // The LAN web server pins the device awake, so it only runs on
                // USB power; on battery the device duty-cycles instead.
                if (rawdraw_ui_manager_ && !rawdraw_ui_manager_->IsLanHttpServerRunning() &&
                    !IsOnBatteryPower()) {
                    const std::string ip = data.empty() ? WifiManager::GetInstance().GetIpAddress() : data;
                    if (!ip.empty()) {
                        const bool started = rawdraw_ui_manager_->StartLanHttpServer(ip);
                        ESP_LOGI(kTag, "LAN HTTP server auto-start after WiFi: started=%d url=http://%s/",
                                 started ? 1 : 0, ip.c_str());
                        if (auto* sr = rawdraw_ui_manager_->GetSettingsRenderer()) {
                            UpdateHttpServerSettingsItem(sr, started, started ? ip : "");
                            UpdateLanIpSettingsItem(sr, ip);
                        }
                        if (started) {
                            widgets::OnLanServerStarted("http://" + ip);
                        }
                    }
                }
                if (rawdraw_ui_manager_ &&
                    rawdraw_ui_manager_->GetCurrentPage() == ui::RawDrawPageId::APTransfer &&
                    !rawdraw_ui_manager_->IsApTransferModeRunning()) {
                    ESP_LOGI(kTag, "WiFi connected while config page is visible, returning to home page");
                    rawdraw_ui_manager_->SwitchPage(ui::pageconfig::HomePage());
                }
                // Let every widget register its data sources and wire its
                // API callbacks, then start the on-screen page's source now
                // that we have connectivity (widget hooks guard their own
                // one-time init; data_sources_start is idempotent and
                // re-fetches on reconnect if the data is stale).
                widgets::OnNetworkUp(MakeWidgetContext(this));
                data_sources_start();
                data_started_.store(true, std::memory_order_release);
                UpdateStatusBarForUi();
                ArmSyncSleepTimer();
                break;
            case NetworkEvent::Disconnected:
                ESP_LOGI(kTag, "WiFi disconnected");
                wifi_connected_.store(false, std::memory_order_release);
                // Turned off on purpose for the panel refresh: a status bar
                // update here would queue a second ~20 s refresh.
                if (wifi_off_for_refresh_.load(std::memory_order_acquire)) {
                    break;
                }
                if (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsLanHttpServerRunning()) {
                    rawdraw_ui_manager_->StopLanHttpServer();
                }
                UpdateStatusBarForUi();
                break;
            case NetworkEvent::Connecting:
            case NetworkEvent::Scanning:
                wifi_connected_.store(false, std::memory_order_release);
                UpdateStatusBarForUi();
                break;
            case NetworkEvent::WifiConfigModeEnter:
                ESP_LOGI(kTag, "WiFi config mode entered: %s", data.c_str());
                wifi_connected_.store(false, std::memory_order_release);
                if (rawdraw_ui_manager_) {
                    auto& wifi = WifiManager::GetInstance();
                    rawdraw_ui_manager_->ShowWifiConfigPage(wifi.GetApSsid(),
                                                            wifi.GetApPassword(),
                                                            wifi.GetApWebUrl());
                }
                UpdateStatusBarForUi();
                break;
            case NetworkEvent::WifiConfigModeExit:
                if (rawdraw_ui_manager_ &&
                    rawdraw_ui_manager_->GetCurrentPage() == ui::RawDrawPageId::APTransfer &&
                    !rawdraw_ui_manager_->IsApTransferModeRunning()) {
                    ESP_LOGI(kTag, "WiFi config AP exited, returning to gallery");
                    rawdraw_ui_manager_->SwitchPage(ui::RawDrawPageId::Gallery);
                }
                wifi_connected_.store(WifiManager::GetInstance().IsConnected(),
                                      std::memory_order_release);
                UpdateStatusBarForUi();
                break;
            case NetworkEvent::ModemDetecting:
            case NetworkEvent::ModemErrorNoSim:
            case NetworkEvent::ModemErrorRegDenied:
            case NetworkEvent::ModemErrorInitFailed:
            case NetworkEvent::ModemErrorTimeout:
                wifi_connected_.store(false, std::memory_order_release);
                UpdateStatusBarForUi();
                break;
        }
    });

    // Start network (non-blocking, WiFi connects asynchronously)
    board.RequestNetwork();

    SetDeviceState(kDeviceStateIdle);
}

void Application::OnUpClick() {
    ESP_LOGI(kTag, "UP click");
    CancelQuickSleep();
    Board::GetInstance().FlashActivityLed();
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->HandleInput(rawdraw::ButtonEvent{rawdraw::ButtonEvent::kUpClick});
    }
}

void Application::OnUpDoubleClick() {
    ESP_LOGI(kTag, "UP double click");
    Board::GetInstance().FlashActivityLed();
    NoteButtonActivity();
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->HandleInput(rawdraw::ButtonEvent{rawdraw::ButtonEvent::kUpDoubleClick});
    }
}

void Application::OnDownClick() {
    ESP_LOGI(kTag, "DOWN click");
    CancelQuickSleep();
    Board::GetInstance().FlashActivityLed();
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->HandleInput(rawdraw::ButtonEvent{rawdraw::ButtonEvent::kDownClick});
    }
}

void Application::OnUpLongPress() {
    ESP_LOGI(kTag, "UP long press");
    NoteButtonActivity();
    if (rawdraw_ui_manager_ &&
        rawdraw_ui_manager_->GetCurrentPage() == ui::RawDrawPageId::Settings) {
        ESP_LOGI(kTag, "UP long press - leaving settings");
        rawdraw_ui_manager_->SwitchPage(ui::RawDrawPageId::Gallery);
    }
}

void Application::OnDownLongPress() {
    ESP_LOGI(kTag, "DOWN long press");
    NoteButtonActivity();
    if (rawdraw_ui_manager_) {
        ESP_LOGI(kTag, "DOWN long press - entering settings");
        rawdraw_ui_manager_->SwitchPage(ui::RawDrawPageId::Settings);
    }
}

void Application::OnWifiConfigComboLongPress() {
    ESP_LOGI(kTag, "UP+DOWN long press");
    NoteButtonActivity();
    EnterWifiConfigMode();
}

void Application::OnBootClick() {
    ESP_LOGI(kTag, "BOOT click");
    CancelQuickSleep();
    Board::GetInstance().FlashActivityLed();
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->HandleInput(rawdraw::ButtonEvent{rawdraw::ButtonEvent::kBootClick});
    }
}

void Application::OnBootLongPress() {
    ESP_LOGI(kTag, "BOOT long press");
    NoteButtonActivity();
    if (WifiManager::GetInstance().IsConfigMode()) {
        ESP_LOGI(kTag, "BOOT long press - exiting WiFi config AP");
        if (rawdraw_ui_manager_) {
            rawdraw_ui_manager_->SwitchPage(ui::RawDrawPageId::Gallery);
        }
        WifiManager::GetInstance().StartStation();
        return;
    }
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->HandleInput(rawdraw::ButtonEvent{rawdraw::ButtonEvent::kBootLongPress});
    }
}

void Application::NoteButtonActivity() {
    CancelQuickSleep();
    Board::GetInstance().FlashActivityLed();
    if (rawdraw_ui_manager_) {
        rawdraw_ui_manager_->RequestActivePageRefresh();
    }
}

void Application::CancelQuickSleep() {
    if (quick_sleep_.exchange(false, std::memory_order_acq_rel)) {
        ESP_LOGI(kTag, "User input on timer wake: keeping the full awake window");
        if (wifi_off_for_refresh_.exchange(false, std::memory_order_acq_rel)) {
            WifiManager::GetInstance().StartStation();
        }
        ArmSyncSleepTimer();
    }
}

void Application::PumpQuickSleep() {
    if (!quick_sleep_.load(std::memory_order_acquire) ||
        !data_started_.load(std::memory_order_acquire)) {
        return;
    }
    if (!IsOnBatteryPower()) {
        quick_sleep_.store(false, std::memory_order_release);
        return;
    }
    // Fetches done (and SNTP, briefly): drop WiFi before the panel refresh
    // instead of holding the radio up for its ~20 s.
    const bool fetching = data_sources_busy();
    if (!wifi_off_for_refresh_.load(std::memory_order_acquire)) {
        wifi_idle_s_ = fetching ? 0 : wifi_idle_s_ + 1;
        if (wifi_idle_s_ >= kQuickSleepIdleSeconds &&
            (s_sntp_synced.load(std::memory_order_acquire) ||
             wifi_idle_s_ >= kWifiOffSntpWaitSeconds)) {
            ESP_LOGI(kTag, "Timer wake fetches done; WiFi off for the panel refresh");
            wifi_off_for_refresh_.store(true, std::memory_order_release);
            WifiManager::GetInstance().StopStation();
        }
    }
    const bool busy = fetching ||
                      (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsDisplayRefreshPending());
    quick_sleep_idle_s_ = busy ? 0 : quick_sleep_idle_s_ + 1;
    if (quick_sleep_idle_s_ >= kQuickSleepIdleSeconds) {
        ESP_LOGI(kTag, "Timer wake work done after %lld ms; sleeping early",
                 esp_timer_get_time() / 1000);
        EnterScheduledSleep();
    }
}

// On USB the sleep timer stays disarmed (LAN server, slideshow), so without
// this an unplugged device would stay awake with WiFi up until the battery dies.
void Application::PumpPowerSource() {
    if (power_check_countdown_s_-- > 0) {
        return;
    }
    power_check_countdown_s_ = kPowerSourceCheckSeconds - 1;
    const int on_battery = IsOnBatteryPower() ? 1 : 0;
    const int previous = last_on_battery_;
    last_on_battery_ = on_battery;
    if (previous < 0 || previous == on_battery) {
        return;
    }
    ESP_LOGI(kTag, "Power source changed: now on %s", on_battery ? "battery" : "USB");
    ApplyPowerManagement(on_battery);
    RecordPowerSource(on_battery);
    if (on_battery && rawdraw_ui_manager_ && rawdraw_ui_manager_->IsLanHttpServerRunning()) {
        rawdraw_ui_manager_->StopLanHttpServer();
        UpdateStatusBarForUi();
    }
    quick_sleep_.store(false, std::memory_order_release);
    ArmSyncSleepTimer();
}

void Application::EnterWifiConfigMode() {
    if (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsLanHttpServerRunning()) {
        rawdraw_ui_manager_->StopLanHttpServer();
    }
    wifi_connected_.store(false, std::memory_order_release);
    ESP_LOGI(kTag, "Entering WiFi config mode by long press");
    WifiManager::GetInstance().StartConfigAp();
    if (rawdraw_ui_manager_ && WifiManager::GetInstance().IsConfigMode()) {
        auto& wifi = WifiManager::GetInstance();
        rawdraw_ui_manager_->ShowWifiConfigPage(wifi.GetApSsid(),
                                                wifi.GetApPassword(),
                                                wifi.GetApWebUrl());
    }
    UpdateStatusBarForUi();
}

bool Application::IsOnBatteryPower() {
    return Board::GetInstance().IsDischarging();
}

void Application::ArmSyncSleepTimer() {
    const bool on_battery = IsOnBatteryPower();

    // On battery the dashboard duty-cycles: a short awake window per wake,
    // then deep sleep with an hourly timer wake. USB keeps the original
    // always-on semantics, so the blockers below only apply there.
    if (!on_battery) {
        if (IsLocalHttpServiceRunning(rawdraw_ui_manager_.get())) {
            if (sleep_timer_ != nullptr) {
                esp_timer_stop(sleep_timer_);
            }
            ESP_LOGI(kTag, "Sync sleep timer skipped while local HTTP transfer service is running");
            return;
        }
        if (rawdraw_ui_manager_ &&
            rawdraw_ui_manager_->GetGallerySlideshowIntervalMinutes() > 0) {
            if (sleep_timer_ != nullptr) {
                esp_timer_stop(sleep_timer_);
            }
            ESP_LOGI(kTag, "Sync sleep timer skipped while gallery slideshow is enabled");
            return;
        }
    }

    int interval_minutes;
    if (on_battery) {
        interval_minutes = quick_sleep_.load(std::memory_order_acquire)
                               ? kBatteryTimerWakeFailsafeMinutes
                               : kBatteryAwakeWindowMinutes;
    } else {
        Settings nvs(kSyncNamespace, false);
        interval_minutes = nvs.GetInt(kSyncIntervalKey, 30);
        if (interval_minutes <= 0) {
            ESP_LOGI(kTag, "Sync sleep interval: disabled");
            return;
        }
    }
    if (sleep_timer_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = [](void* arg) {
            static_cast<Application*>(arg)->EnterScheduledSleep();
        };
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "app_sync_sleep";
        ESP_ERROR_CHECK(esp_timer_create(&args, &sleep_timer_));
    }
    esp_timer_stop(sleep_timer_);
    const int64_t delay_us = static_cast<int64_t>(interval_minutes) * 60 * 1000 * 1000;
    ESP_LOGI(kTag, "Scheduling sleep in %d minutes (%s power)", interval_minutes,
             on_battery ? "battery" : "USB");
    ESP_ERROR_CHECK(esp_timer_start_once(sleep_timer_, delay_us));
}

void Application::EnterScheduledSleep() {
    const bool on_battery = IsOnBatteryPower();

    // Never sleep mid e-paper refresh — retry shortly after the panel idles.
    if (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsDisplayRefreshPending()) {
        ESP_LOGI(kTag, "Scheduled sleep deferred: display refresh in progress");
        if (sleep_timer_ != nullptr) {
            esp_timer_start_once(sleep_timer_, 15LL * 1000 * 1000);
        }
        return;
    }

    if (!on_battery) {
        if (IsLocalHttpServiceRunning(rawdraw_ui_manager_.get())) {
            ESP_LOGI(kTag, "Scheduled sleep skipped: local HTTP transfer service is running");
            ArmSyncSleepTimer();
            return;
        }
        if (rawdraw_ui_manager_ &&
            rawdraw_ui_manager_->GetGallerySlideshowIntervalMinutes() > 0) {
            ESP_LOGI(kTag, "Scheduled sleep skipped: gallery slideshow is enabled");
            ArmSyncSleepTimer();
            return;
        }
    }

    if (on_battery) {
        // Self-wake at the cadence of the page left on the panel: its data
        // source interval, shortened by its widget (e.g. the door sign wakes
        // at the next booking boundary). Off-screen sources don't wake us.
        const ui::RawDrawPageId page = rawdraw_ui_manager_
                                           ? rawdraw_ui_manager_->GetCurrentPage()
                                           : ui::pageconfig::HomePage();
        const int wake_minutes =
            widgets::MinutesToNextWake(page, (int)kBatterySleepIntervalMinutes);
        esp_sleep_enable_timer_wakeup(wake_minutes * 60LL * 1000 * 1000);
        ESP_LOGI(kTag, "Entering deep sleep; timer wake in %d min, BOOT wakes sooner",
                 wake_minutes);
        RecordBatterySleep();
    } else {
        ESP_LOGI(kTag, "Entering deep sleep after sync interval; BOOT wakes device");
    }
    wifi_connected_.store(false, std::memory_order_release);
    esp_wifi_disconnect();
    esp_wifi_stop();
    Board::GetInstance().PrepareForDeepSleep();
    esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(BOOT_BUTTON_GPIO), 0);
    esp_deep_sleep_start();
}

void Application::EnterManualSleep() {
    ESP_LOGI(kTag, "Entering manual deep sleep; stopping local services and WiFi");
    if (sleep_timer_ != nullptr) {
        esp_timer_stop(sleep_timer_);
    }
    if (rawdraw_ui_manager_ && rawdraw_ui_manager_->IsHttpServerRunning()) {
        rawdraw_ui_manager_->StopApTransferMode();
    }
    wifi_connected_.store(false, std::memory_order_release);
    esp_wifi_disconnect();
    esp_wifi_stop();
    UpdateStatusBarForUi();
    if (IsOnBatteryPower()) {
        RecordBatterySleep();
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    Board::GetInstance().PrepareForDeepSleep();
    esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(BOOT_BUTTON_GPIO), 0);
    esp_deep_sleep_start();
}

void Application::Run() {
    while (true) {
        if (rawdraw_ui_manager_) {
            rawdraw_ui_manager_->PumpClockRefresh();
        }
        PumpPowerSource();
        PumpQuickSleep();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

bool Application::SetDeviceState(DeviceState state) {
    const DeviceState old_state = state_.exchange(state, std::memory_order_acq_rel);
    ESP_LOGI(kTag, "State %d -> %d", old_state, state);
    return true;
}

void Application::Schedule(std::function<void()>&& callback) {
    if (callback) {
        callback();
    }
}

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

void Application::PlaySound(const std::string_view& sound, int duration_ms) {
    audio_service_.PlaySound(sound, duration_ms);
}

void Application::MuteSound() {
    audio_service_.MuteOutput();
}

void Application::StopSound() {
    audio_service_.ResetDecoder();
}

bool Application::CanEnterSleepMode() const {
    return false;
}

void Application::UpdateStatusBarForUi() {
    auto& board = Board::GetInstance();
    int battery_level = -1;
    bool charging = false;
    bool discharging = false;
    board.GetBatteryLevel(battery_level, charging, discharging);

    if (rawdraw_ui_manager_) {
        const bool wifi_connected = wifi_connected_.load(std::memory_order_acquire);
        const bool http_server_running = rawdraw_ui_manager_->IsHttpServerRunning();
        ui::RawDrawStatusBarData data = rawdraw_ui_manager_->GetStatusBarData();
        data.page_title = rawdraw_ui_manager_->StatusTitleFor(rawdraw_ui_manager_->GetCurrentPage());
        data.wifi_connected = wifi_connected;
        data.server_connected = http_server_running;
        data.battery_level = battery_level;
        data.battery_charging = charging;
        rawdraw_ui_manager_->UpdateStatusBar(data);
        UpdateWifiSettingsItem(rawdraw_ui_manager_->GetSettingsRenderer(), wifi_connected);
        const std::string lan_ip = wifi_connected ? WifiManager::GetInstance().GetIpAddress() : "";
        UpdateLanIpSettingsItem(rawdraw_ui_manager_->GetSettingsRenderer(), lan_ip);
        UpdateHttpServerSettingsItem(rawdraw_ui_manager_->GetSettingsRenderer(),
                                     rawdraw_ui_manager_->IsLanHttpServerRunning(),
                                     rawdraw_ui_manager_->IsLanHttpServerRunning()
                                         ? lan_ip
                                         : "");
        rawdraw_ui_manager_->RequestActivePageRefresh();
    }
    return;
}
