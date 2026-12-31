// The hardware services of this device, all in one process: they are small, and
// each process costs memory on a phone.
#define LOG_TAG "ios-hals"
#include "hal.h"
#include <signal.h>
#include <AndroidKeyMintDevice.h>
#include <AndroidSecureClock.h>
#include <AndroidSharedSecret.h>

using aidl::android::hardware::security::keymint::AndroidKeyMintDevice;
using aidl::android::hardware::security::keymint::SecurityLevel;
using aidl::android::hardware::security::secureclock::AndroidSecureClock;
using aidl::android::hardware::security::sharedsecret::AndroidSharedSecret;

// Counts what is written to the flash, which is up to iOS. StorageManagerService looks for it every second until it is there.
static void start_storaged() {
    AIBinder_Class *c = AIBinder_Class_define("android.os.IStoraged", [](void *) -> void * { return nullptr; }, [](void *) {},
        [](AIBinder *, transaction_code_t, const AParcel *, AParcel *out) -> binder_status_t {
            if (!out) return STATUS_OK;
            AStatus *ok = AStatus_newOk();
            AParcel_writeStatusHeader(out, ok);
            AStatus_delete(ok);
            return AParcel_writeInt32(out, 0);
        });
    if (AServiceManager_addService(AIBinder_new(c, nullptr), "storaged")) LOG(ERROR, "storaged was not registered");
}

int main() {
    signal(SIGPIPE, SIG_IGN);              // the resolver writes to sockets that others close
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();
    start_apexservice();
    // Keys in software, which is what it says: there is no trusted environment to claim.
    auto keymint = serve<AndroidKeyMintDevice>(SecurityLevel::SOFTWARE);
    serve<AndroidSecureClock>(keymint);
    serve<AndroidSharedSecret>(keymint);
    start_graphics();
    start_power();
    start_netd();
    start_audio();
    start_health();
    start_radio();
    start_storaged();
    ABinderProcess_joinThreadPool();
    return 1;
}
