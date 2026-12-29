// Every APEX is part of the image, so none has a version of its own.
#pragma once
#include <optional>
#include <string>
#include <vector>
namespace com::android::apex {
struct ApexInfo {
  bool getIsActive() const { return true; }
  bool getIsFactory() const { return true; }
  std::string getModuleName() const { return {}; }
  bool hasLastUpdateMillis() const { return false; }
  int64_t getLastUpdateMillis() const { return 0; }
  int64_t getVersionCode() const { return 0; }
};
struct ApexInfoList { std::vector<ApexInfo> v; const std::vector<ApexInfo>& getApexInfo() const { return v; } };
inline std::optional<ApexInfoList> readApexInfoList(const char*) { return ApexInfoList{}; }
}
