// The battery. The runtime gives the phone's own through /sys/class/power_supply/battery.
#define LOG_TAG "ios-hals"
#include "hal.h"
#include <aidl/android/hardware/health/BnHealth.h>
#include <aidl/vendor/samsung/hardware/health/BnSehHealth.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mutex>
#include <thread>
#include <vector>

using namespace aidl::android::hardware::health;
namespace samsung = aidl::vendor::samsung::hardware::health;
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
    i.batteryVoltageMillivolts = 3850;
    i.batteryTemperatureTenthsCelsius = 250;
    i.batteryTechnology = "Li-ion";
    i.batteryCapacityLevel = BatteryCapacityLevel::NORMAL;
    i.batteryChargeTimeToFullNowSeconds = HealthInfo::BATTERY_CHARGE_TIME_TO_FULL_NOW_SECONDS_UNSUPPORTED;
    i.chargingState = BatteryChargingState::NORMAL;
    i.chargingPolicy = BatteryChargingPolicy::DEFAULT;
    return i;
}

template<class Payload> static Payload report();
template<> HealthInfo report<HealthInfo>() { return info(); }
template<> samsung::SehHealthInfo report<samsung::SehHealthInfo>() {
    samsung::SehHealthInfo s{};
    s.aospHealthInfo = info();
    // Samsung BatteryManager.BATTERY_ONLINE_USB / BATTERY_ONLINE_NONE.
    // Zero means an incompatible charger.
    s.batteryOnline = s.aospHealthInfo.chargerUsbOnline ? 4 : 1;
    return s;
}

template<class Base, class Callback, class Payload>
class HealthCallbacks : public Base {
    std::mutex lock_;
    std::vector<std::shared_ptr<Callback>> callbacks_;
  protected:
    static ScopedAStatus unsupported() { return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION); }
  public:
    ScopedAStatus registerCallback(const std::shared_ptr<Callback> &callback) override {
        if (!callback) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        { std::lock_guard g(lock_); callbacks_.push_back(callback); }
        callback->healthInfoChanged(report<Payload>());
        return ScopedAStatus::ok();
    }
    ScopedAStatus unregisterCallback(const std::shared_ptr<Callback> &callback) override {
        if (!callback) return ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        std::lock_guard g(lock_);
        std::erase_if(callbacks_, [&](auto &c) { return c->asBinder() == callback->asBinder(); });
        return ScopedAStatus::ok();
    }
    ScopedAStatus update() override {
        std::vector<std::shared_ptr<Callback>> all;
        { std::lock_guard g(lock_); all = callbacks_; }
        const Payload now = report<Payload>();
        for (auto &c : all)
            if (c->healthInfoChanged(now).getStatus() == STATUS_DEAD_OBJECT) unregisterCallback(c);
        return ScopedAStatus::ok();
    }
};

// One UI's BatteryService subscribes through the extension on IHealth.
class SamsungHealth : public HealthCallbacks<samsung::BnSehHealth, samsung::ISehHealthInfoCallback, samsung::SehHealthInfo> {
    ScopedAStatus sehWriteEnableToParam(int32_t, bool) override { return unsupported(); }
};

class Health : public HealthCallbacks<BnHealth, IHealthInfoCallback, HealthInfo> {
    std::shared_ptr<SamsungHealth> samsung_;
    ndk::SpAIBinder createBinder() override {
        auto binder = BnHealth::createBinder();
        if (samsung_ && AIBinder_setExtension(binder.get(), samsung_->asBinder().get()) != STATUS_OK)
            LOG(ERROR, "Cannot attach Samsung health extension");
        return binder;
    }
    template <typename T> static ScopedAStatus give(T *to, T value) { *to = std::move(value); return ScopedAStatus::ok(); }
  public:
    Health() {
        if (!access("/system/etc/floating_feature.xml", F_OK)) samsung_ = ndk::SharedRefBase::make<SamsungHealth>();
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
            if (now != last) {
                update();
                if (samsung_) samsung_->update();
            }
            last = now;
        }
    }
};

void start_health() {
    auto health = serve<Health>();
    std::thread([health] { health->watch(); }).detach();
}
