package vendor.samsung.hardware.health;

import vendor.samsung.hardware.health.ISehHealthInfoCallback;

@VintfStability
interface ISehHealth {
    void registerCallback(in ISehHealthInfoCallback callback);
    void unregisterCallback(in ISehHealthInfoCallback callback);
    void update();
    void sehWriteEnableToParam(int offset, boolean enable);
}
