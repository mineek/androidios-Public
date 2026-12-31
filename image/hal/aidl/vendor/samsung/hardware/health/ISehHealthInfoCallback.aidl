package vendor.samsung.hardware.health;

import vendor.samsung.hardware.health.SehHealthInfo;

@VintfStability
interface ISehHealthInfoCallback {
    oneway void healthInfoChanged(in SehHealthInfo info);
}
