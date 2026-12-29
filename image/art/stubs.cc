// The parts of ART's surroundings that have no use here.
#include <memory>
#include "base/metrics/metrics.h"
#include "metrics/statsd.h"
namespace art HIDDEN {
namespace metrics {
std::unique_ptr<MetricsBackend> CreateStatsdBackend() { return nullptr; }
void SetupCallbackForDeviceStatus() {}
void ReportDeviceMetrics() {}
}  // namespace metrics
}  // namespace art
