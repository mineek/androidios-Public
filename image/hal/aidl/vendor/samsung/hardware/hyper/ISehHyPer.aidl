package vendor.samsung.hardware.hyper;

@VintfStability
interface ISehHyPer {
    oneway void acquire(int pid, int token, int hint, in int[] resources);
    oneway void release(int pid, int token);
    int[] getSupportedFrequency(int resource, int level);
    oneway void writeSysfs(int id, String value);
    String readSysfs(int id);
    boolean checkSysfsIdExist(int id);
    boolean checkHintExist(int hint);
    boolean checkResourceExist(int resource);
    oneway void acquireWithProcName(int pid, int token, String name, int hint, in int[] resources);
}
