// odrefresh's cache info, which never exists here.
#pragma once
#include <optional>
#include <string>
#include <vector>
namespace com::android::art {
struct KeyValuePair { std::string getK() const { return {}; } std::string getV() const { return {}; } };
struct KeyValuePairList { std::vector<KeyValuePair> v; const std::vector<KeyValuePair>& getItem() const { return v; } };
struct CacheInfo { const KeyValuePairList* getFirstSystemProperties() const { return nullptr; } };
inline std::optional<CacheInfo> parse(const char*) { return std::nullopt; }
}
