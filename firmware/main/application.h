#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <atomic>
#include <functional>
#include <memory>
#include <string_view>

#include "audio_service.h"
#include "device_state.h"

namespace ui {
class RawDrawUiManager;
}

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void Initialize();
    void Run();

    DeviceState GetDeviceState() const { return state_.load(std::memory_order_acquire); }
    bool SetDeviceState(DeviceState state);

    void Schedule(std::function<void()>&& callback);
    void PlaySound(const std::string_view& sound);
    void PlaySound(const std::string_view& sound, int duration_ms);
    void MuteSound();
    void StopSound();
    bool CanEnterSleepMode() const;

    AudioService& GetAudioService() { return audio_service_; }
    ui::RawDrawUiManager* GetRawDrawUiManager() { return rawdraw_ui_manager_.get(); }
    void UpdateStatusBarForUi();
    void OnUpClick();
    void OnUpDoubleClick();
    void OnDownClick();
    void OnUpLongPress();
    void OnDownLongPress();
    void OnWifiConfigComboLongPress();
    void OnBootClick();
    void OnBootLongPress();

private:
    Application();
    ~Application();

    std::atomic<DeviceState> state_{kDeviceStateUnknown};
    std::atomic<bool> wifi_connected_{false};
    AudioService audio_service_;
    std::unique_ptr<ui::RawDrawUiManager> rawdraw_ui_manager_;
    esp_timer_handle_t sleep_timer_ = nullptr;
    // Battery timer wake with no user input: sleep as soon as fetches and the
    // panel refresh are done instead of holding the full awake window.
    std::atomic<bool> quick_sleep_{false};
    std::atomic<bool> data_started_{false};
    int quick_sleep_idle_s_ = 0;
    // Timer wake: WiFi stopped once fetches finish, so the panel refresh runs
    // with the radio off. User input turns it back on.
    std::atomic<bool> wifi_off_for_refresh_{false};
    int wifi_idle_s_ = 0;
    // Last seen power source, so unplugging USB re-arms the battery duty cycle.
    // -1 until the main loop's first check.
    int last_on_battery_ = -1;
    int power_check_countdown_s_ = 0;

    void ArmSyncSleepTimer();
    void EnterScheduledSleep();
    void EnterManualSleep();
    bool IsOnBatteryPower();
    void NoteButtonActivity();
    void CancelQuickSleep();
    void PumpQuickSleep();
    void PumpPowerSource();
    void EnterWifiConfigMode();
};

#endif  // _APPLICATION_H_
