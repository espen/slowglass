/**
 * @file battery_stats.h
 * @brief Battery-run log kept in NVS, shown on the /device page
 *
 * A run starts when the device goes onto battery (USB pulled, or a cold boot
 * without USB) and ends when USB is seen again. Each wake and each sleep entry
 * updates it, so the numbers survive deep sleep and a flat battery and can be
 * read once the device is back on USB (the web UI only runs there).
 */

#ifndef COMMON_BATTERY_STATS_H
#define COMMON_BATTERY_STATS_H

#include <cstdint>
#include <string>

namespace battery_stats {

/** Device is on battery: start a run unless one is already active. */
void OnBatteryPower(int pct, int mv);

/** Device is on USB: close the active run, if any. */
void OnUsbPower();

/** Count a deep-sleep wake on battery (timer or button). */
void OnWake(bool timer_wake);

/** Record awake time and the latest battery reading before deep sleep. */
void OnSleep(int pct, int mv);

/** The current/last run as a JSON object (no trailing comma). */
std::string RunJson();

}  // namespace battery_stats

#endif  // COMMON_BATTERY_STATS_H
