package vendor.samsung.hardware.bluetooth;

@VintfStability
interface ISehBluetooth {
    boolean writeFile(byte id, String value);
    String readFile(byte id);
    boolean setProperty(byte id, String value);
    String getProperty(byte id);
}
