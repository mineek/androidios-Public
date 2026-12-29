// Stands in for apexd: the modules lie unpacked in /apex, never change, and are
// listed in /apex/apex-info-list.xml (image/unpack.sh).
#define LOG_TAG "ios-hals"
#include "hal.h"
#include <aidl/android/apex/BnApexService.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

using namespace aidl::android::apex;
using ndk::ScopedAStatus;
using std::string, std::vector;

static string attribute(const string &tag, const char *name) {
    const string key = string(" ") + name + "=\"";
    const size_t at = tag.find(key);
    if (at == string::npos) return "";
    return tag.substr(at + key.size(), tag.find('"', at + key.size()) - at - key.size());
}

static vector<ApexInfo> modules() {
    string text; char buf[4096];
    if (FILE *f = fopen("/apex/apex-info-list.xml", "re")) {
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)); ) text.append(buf, n);
        fclose(f);
    }
    vector<ApexInfo> all;
    for (size_t at = 0; (at = text.find("<apex-info ", at)) != string::npos; at++) {
        const string tag = text.substr(at, text.find('>', at) - at);
        ApexInfo i;
        i.moduleName = attribute(tag, "moduleName");
        i.modulePath = attribute(tag, "modulePath");
        i.preinstalledModulePath = attribute(tag, "preinstalledModulePath");
        i.versionCode = atoll(attribute(tag, "versionCode").c_str());
        i.versionName = attribute(tag, "versionName");
        i.isFactory = i.isActive = true;
        i.hasClassPathJars = i.activeApexChanged = false;
        i.partition = ApexInfo::Partition::SYSTEM;
        all.push_back(std::move(i));
    }
    return all;
}

class ApexService : public BnApexService {
    using S = ScopedAStatus;
    static S ok() { return S::ok(); }
    static S no() { return S::fromExceptionCode(EX_UNSUPPORTED_OPERATION); }
  public:
    S getActivePackages(vector<ApexInfo> *r) override { *r = modules(); return ok(); }
    S getAllPackages(vector<ApexInfo> *r) override { *r = modules(); return ok(); }
    S getSessions(vector<ApexSessionInfo> *r) override { r->clear(); return ok(); }
    S getStagedApexInfos(const ApexSessionParams &, vector<ApexInfo> *r) override { r->clear(); return ok(); }
    S getStagedSessionInfo(int32_t id, ApexSessionInfo *r) override { r->sessionId = id; r->isUnknown = true; return ok(); }
    S resumeRevertIfNeeded() override { return ok(); }
    S recollectPreinstalledData() override { return ok(); }
    S markBootCompleted() override { return ok(); }
    S snapshotCeData(int32_t, int32_t, const string &) override { return ok(); }
    S restoreCeData(int32_t, int32_t, const string &) override { return ok(); }
    S destroyDeSnapshots(int32_t) override { return ok(); }
    S destroyCeSnapshots(int32_t, int32_t) override { return ok(); }
    S destroyCeSnapshotsNotSpecified(int32_t, const vector<int32_t> &) override { return ok(); }
    S calculateSizeForCompressedApex(const CompressedApexInfoList &, int64_t *r) override { *r = 0; return ok(); }
    S reserveSpaceForCompressedApex(const CompressedApexInfoList &) override { return ok(); }
    S submitStagedSession(const ApexSessionParams &, ApexInfoList *) override { return no(); }
    S markStagedSessionReady(int32_t) override { return no(); }
    S markStagedSessionSuccessful(int32_t) override { return no(); }
    S abortStagedSession(int32_t) override { return no(); }
    S revertActiveSessions() override { return no(); }
    S unstagePackages(const vector<string> &) override { return no(); }
    S stagePackages(const vector<string> &) override { return no(); }
    S installAndActivatePackage(const string &, bool, ApexInfo *) override { return no(); }
};

void start_apexservice() {
    static auto service = ndk::SharedRefBase::make<ApexService>();
    AServiceManager_addService(service->asBinder().get(), "apexservice");
}
