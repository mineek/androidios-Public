// The battery. The runtime gives the phone's own through /sys/class/power_supply/battery.
#define LOG_TAG "ios-hals"
#include "hal.h"
#include <aidl/android/hardware/health/BnHealth.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mutex>
#include <thread>
#include <vector>

using namespace aidl::android::hardware::health;
using ndk::ScopedAStatus;

static std::string value(const char *name) {
    char path[96], text[64] = "";
    snprintf(path, sizeof path, "/sys/class/power_supply/battery/%s", name);
    if (FILE *f = fopen(path, "re")) { if (!fgets(text, sizeof text, f)) text[0] = 0; fclose(f); }
    text[strcspn(text, "\n")] = 0;
    return text;
}

static HealthInfo info() {
    HealthInfo i;
    const std::string status = value("status"), level = value("capacity");
    i.batteryPresent = true;
    i.batteryLevel = level.empty() ? 100 : atoi(level.c_str());
    i.batteryStatus = status == "Charging" ? BatteryStatus::CHARGING : status == "Full" ? BatteryStatus::FULL
        : status == "Discharging" ? BatteryStatus::DISCHARGING : BatteryStatus::NOT_CHARGING;
    i.chargerUsbOnline = status == "Charging" || status == "Full";
    i.batteryHealth = BatteryHealth::GOOD;
    i.batteryVoltageMillivolts = 3850;          // iOS does not tell
    i.batteryTemperatureTenthsCelsius = 250;
    i.batteryTechnology = "Li-ion";
    i.batteryCapacityLevel = BatteryCapacityLevel::NORMAL;
    i.batteryChargeTimeToFullNowSeconds = HealthInfo::BATTERY_CHARGE_TIME_TO_FULL_NOW_SECONDS_UNSUPPORTED;
    i.chargingState = BatteryChargingState::NORMAL;
    i.chargingPolicy = BatteryChargingPolicy::DEFAULT;
    return i;
}

class Health : public BnHealth {
    std::mutex lock_;
    std::vector<std::shared_ptr<IHealthInfoCallback>> callbacks_;
    static ScopedAStatus unsupported() { return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION); }
    template <typename T> static ScopedAStatus give(T *to, T value) { *to = std::move(value); return ScopedAStatus::ok(); }
  public:
    ScopedAStatus registerCallback(const std::shared_ptr<IHealthInfoCallback> &callback) override {
        if (!callback) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        { std::lock_guard g(lock_); callbacks_.push_back(callback); }
        callback->healthInfoChanged(info());
        return ScopedAStatus::ok();
    }
    ScopedAStatus unregisterCallback(const std::shared_ptr<IHealthInfoCallback> &callback) override {
        if (!callback) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        std::lock_guard g(lock_);
        std::erase_if(callbacks_, [&](auto &c) { return c->asBinder() == callback->asBinder(); });
        return ScopedAStatus::ok();
    }
    ScopedAStatus update() override {
        std::vector<std::shared_ptr<IHealthInfoCallback>> all;
        { std::lock_guard g(lock_); all = callbacks_; }
        const HealthInfo now = info();
        for (auto &c : all)
            if (c->healthInfoChanged(now).getStatus() == STATUS_DEAD_OBJECT) unregisterCallback(c);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getChargeCounterUah(int32_t *) override { return unsupported(); }
    ScopedAStatus getCurrentNowMicroamps(int32_t *) override { return unsupported(); }
    ScopedAStatus getCurrentAverageMicroamps(int32_t *) override { return unsupported(); }
    ScopedAStatus getCapacity(int32_t *r) override { return give(r, info().batteryLevel); }
    ScopedAStatus getEnergyCounterNwh(int64_t *) override { return unsupported(); }
    ScopedAStatus getChargeStatus(BatteryStatus *r) override { return give(r, info().batteryStatus); }
    ScopedAStatus getStorageInfo(std::vector<StorageInfo> *) override { return unsupported(); }
    ScopedAStatus getDiskStats(std::vector<DiskStats> *) override { return unsupported(); }
    ScopedAStatus getHealthInfo(HealthInfo *r) override { return give(r, info()); }
    ScopedAStatus setChargingPolicy(BatteryChargingPolicy) override { return unsupported(); }
    ScopedAStatus getChargingPolicy(BatteryChargingPolicy *) override { return unsupported(); }
    ScopedAStatus getBatteryHealthData(BatteryHealthData *) override { return unsupported(); }
    ScopedAStatus getHingeInfo(std::vector<HingeInfo> *) override { return unsupported(); }

    // Only tells about changes: a phone at rest is not woken.
    void watch() {
        for (std::string last; ; sleep(30)) {
            const std::string now = value("status") + value("capacity");
            if (now != last) update();
            last = now;
        }
    }
};

void start_health() {
    auto health = serve<Health>();
    std::thread([health] { health->watch(); }).detach();
}
