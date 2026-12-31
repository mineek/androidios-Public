package vendor.samsung.hardware.health;

import android.hardware.health.HealthInfo;

// One UI reads the standard health parcel first, followed by its charger state.
@VintfStability
parcelable SehHealthInfo {
    HealthInfo aospHealthInfo;
    int batteryCurrentNow;
    int batteryOnline;
}
