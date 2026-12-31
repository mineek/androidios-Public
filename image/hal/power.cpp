// Power: iOS decides about the processor's speed by the threads' priorities, so
// there is nothing to hint at. The framework does not start without the service.
#define LOG_TAG "ios-power"
#include "hal.h"
#include <aidl/android/hardware/power/BnPower.h>
#include <aidl/vendor/samsung/hardware/hyper/BnSehHyPer.h>
#include <sys/system_properties.h>
#include <unistd.h>
using namespace aidl::android::hardware::power;
using S = ndk::ScopedAStatus;

class Power : public BnPower {
    static S no() { return S::fromExceptionCode(EX_UNSUPPORTED_OPERATION); }
    S setMode(Mode, bool) override { return S::ok(); }
    S isModeSupported(Mode, bool *r) override { *r = false; return S::ok(); }
    S setBoost(Boost, int32_t) override { return S::ok(); }
    S isBoostSupported(Boost, bool *r) override { *r = false; return S::ok(); }
    S createHintSession(int32_t, int32_t, const std::vector<int32_t> &, int64_t, std::shared_ptr<IPowerHintSession> *) override { return no(); }
    S createHintSessionWithConfig(int32_t, int32_t, const std::vector<int32_t> &, int64_t, SessionTag, SessionConfig *, std::shared_ptr<IPowerHintSession> *) override { return no(); }
    S getHintSessionPreferredRate(int64_t *) override { return no(); }
    S getSessionChannel(int32_t, int32_t, ChannelConfig *) override { return no(); }
    S closeSessionChannel(int32_t, int32_t) override { return S::ok(); }
    S getSupportInfo(SupportInfo *r) override { *r = {}; return S::ok(); }
    S getCpuHeadroom(const CpuHeadroomParams &, CpuHeadroomResult *) override { return no(); }
    S getGpuHeadroom(const GpuHeadroomParams &, GpuHeadroomResult *) override { return no(); }
    S sendCompositionData(const std::vector<CompositionData> &) override { return S::ok(); }
    S sendCompositionUpdate(const CompositionUpdate &) override { return S::ok(); }
};

// Samsung Device Health Manager expects a list of clock settings even when
// the hardware supports no hints.
class SamsungPower : public aidl::vendor::samsung::hardware::hyper::BnSehHyPer {
    S acquire(int32_t, int32_t, int32_t, const std::vector<int32_t> &) override { return S::ok(); }
    S acquireWithProcName(int32_t, int32_t, const std::string &, int32_t, const std::vector<int32_t> &) override { return S::ok(); }
    S release(int32_t, int32_t) override { return S::ok(); }
    S getSupportedFrequency(int32_t resource, int32_t level, std::vector<int32_t> *r) override {
        // The thermal policy checks GPU (MHz) and CPU (kHz) limits against
        // the level-zero tables. These limits are never sent to the host.
        constexpr int cpuMax = 301993986; // SemDvfsManager.TYPE_RESOURCE_CPU_MAX
        constexpr int gpuMax = 536875010; // SemDvfsManager.TYPE_RESOURCE_GPU_MAX
        char model[PROP_VALUE_MAX] = {};
        __system_property_get("ro.product.system.model", model);
        const bool ultra = level == 0 && std::string(model) == "SM-S938B";
        if (ultra && resource == cpuMax) {
            // Some limits use half steps of the 19.2 MHz reference clock.
            for (int step = 466; step > 0; --step) r->push_back(step * 9600);
        } else if (ultra && resource == gpuMax) {
            // GPU power levels from both Sun revisions in the S25 Ultra vendor boot image.
            *r = {1200, 1150, 1100, 1050, 967, 900, 832, 779, 734, 660, 607, 525, 443, 389, 342, 222, 160, 125};
        } else *r = {0};
        return S::ok();
    }
    S writeSysfs(int32_t, const std::string &) override { return S::ok(); }
    S readSysfs(int32_t, std::string *r) override { r->clear(); return S::ok(); }
    S checkSysfsIdExist(int32_t, bool *r) override { *r = false; return S::ok(); }
    S checkHintExist(int32_t, bool *r) override { *r = false; return S::ok(); }
    S checkResourceExist(int32_t, bool *r) override { *r = false; return S::ok(); }
};

void start_power() {
    serve<Power>();
    if (!access("/system/etc/floating_feature.xml", F_OK)) serve<SamsungPower>();
}
