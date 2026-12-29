// Power: iOS decides about the processor's speed by the threads' priorities, so
// there is nothing to hint at. The framework does not start without the service.
#define LOG_TAG "ios-power"
#include "hal.h"
#include <aidl/android/hardware/power/BnPower.h>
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
void start_power() { serve<Power>(); }
