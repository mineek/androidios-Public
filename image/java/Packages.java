package com.androidios;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.util.Log;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.SynchronousQueue;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;

/**
 * Installs the APKs that were opened with the iOS app; see runtime/android/packages.c. The other
 * formats (.apks, .xapk, .apkm) are ZIP files with all the parts of one app, and perhaps the data
 * of a game (.obb).
 */
final class Packages implements Runnable {
    private static final String TAG = "IosPackages", DONE = "com.androidios.INSTALLED";
    private final Context context;
    private final SynchronousQueue<Intent> results = new SynchronousQueue<>();

    Packages(Context context) { this.context = context; }

    @Override public void run() {
        context.registerReceiver(new BroadcastReceiver() {
            @Override public void onReceive(Context c, Intent i) { new Thread(() -> { try { results.put(i); } catch (InterruptedException e) { } }).start(); }
        }, new IntentFilter(DONE), Context.RECEIVER_NOT_EXPORTED);
        try (FileInputStream in = new FileInputStream("/dev/ios-packages"); FileOutputStream out = new FileOutputStream("/dev/ios-packages")) {
            byte[] name = new byte[1024];
            for (int n; (n = in.read(name)) > 0; ) {
                String file = new String(name, 0, n), result;
                try { result = "ok " + install(in.getFD(), file.toLowerCase()); }
                catch (Exception e) { Log.e(TAG, file, e); result = "failed " + e.getMessage(); }
                Log.i(TAG, file + ": " + result);
                out.write(result.getBytes());
            }
        } catch (IOException e) { Log.e(TAG, "no packages", e); }
    }

    /** A piece of the file. */
    private static final class Piece extends InputStream {
        private final FileDescriptor fd;
        private long at;
        private final long end;
        Piece(FileDescriptor fd, long at, long size) { this.fd = fd; this.at = at; end = at + size; }
        @Override public int read() throws IOException { byte[] one = new byte[1]; return read(one, 0, 1) < 0 ? -1 : one[0] & 255; }
        @Override public int read(byte[] to, int offset, int size) throws IOException {
            if (at >= end) return -1;
            try {
                int n = Os.pread(fd, to, offset, (int) Math.min(size, end - at), at);
                if (n <= 0) throw new IOException("The file is not complete.");
                at += n;
                return n;
            } catch (ErrnoException e) { throw new IOException(e); }
        }
    }

    private static ByteBuffer bytes(FileDescriptor fd, long at, long size) throws IOException {
        if (at < 0 || size < 0 || size > 1 << 28) throw new IOException("The file is damaged.");
        byte[] all = new byte[(int) size];
        InputStream in = new Piece(fd, at, size);
        for (int n = 0; n < size; ) n += in.read(all, n, (int) size - n);
        return ByteBuffer.wrap(all).order(ByteOrder.LITTLE_ENDIAN);
    }

    /**
     * What is in a ZIP file, by the list at its end. Some of these files only have the sizes there,
     * so ZipInputStream, which reads from the start, finds nothing.
     */
    private static final class Part {
        String name;
        int method;
        long packed, size, header;

        static List<Part> all(FileDescriptor fd, long length) throws IOException {
            long tail = Math.max(0, length - 65557);
            ByteBuffer b = bytes(fd, tail, length - tail);
            int end = b.capacity() - 22;
            while (end >= 0 && b.getInt(end) != 0x06054b50) end--;
            if (end < 0) throw new IOException("This is not an app, or the file is not complete.");
            long count = b.getShort(end + 10) & 0xffff, size = b.getInt(end + 12) & 0xffffffffL, at = b.getInt(end + 16) & 0xffffffffL;
            if (end >= 20 && b.getInt(end - 20) == 0x07064b50) {           // more than 4 GB
                ByteBuffer large = bytes(fd, b.getLong(end - 12), 56);
                count = large.getLong(32); size = large.getLong(40); at = large.getLong(48);
            }
            List<Part> parts = new ArrayList<>();
            ByteBuffer list = bytes(fd, at, size);
            for (int o = 0; count-- > 0; ) {
                if (o + 46 > size || list.getInt(o) != 0x02014b50) throw new IOException("The file is damaged.");
                Part p = new Part();
                int name = list.getShort(o + 28) & 0xffff, extra = list.getShort(o + 30) & 0xffff, comment = list.getShort(o + 32) & 0xffff;
                p.method = list.getShort(o + 10);
                p.packed = list.getInt(o + 20) & 0xffffffffL; p.size = list.getInt(o + 24) & 0xffffffffL; p.header = list.getInt(o + 42) & 0xffffffffL;
                p.name = new String(list.array(), o + 46, name, StandardCharsets.UTF_8);
                for (int e = o + 46 + name, stop = e + extra; e + 4 <= stop; e += 4 + (list.getShort(e + 2) & 0xffff)) {
                    if (list.getShort(e) != 1) continue;
                    int f = e + 4;
                    if (p.size == 0xffffffffL) { p.size = list.getLong(f); f += 8; }
                    if (p.packed == 0xffffffffL) { p.packed = list.getLong(f); f += 8; }
                    if (p.header == 0xffffffffL) p.header = list.getLong(f);
                }
                parts.add(p);
                o += 46 + name + extra + comment;
            }
            return parts;
        }
        InputStream open(FileDescriptor fd) throws IOException {
            ByteBuffer h = bytes(fd, header, 30);
            InputStream in = new Piece(fd, header + 30 + (h.getShort(26) & 0xffff) + (h.getShort(28) & 0xffff), packed);
            if (method == 0) return in;
            if (method == 8) return new InflaterInputStream(in, new Inflater(true), 1 << 16);
            throw new IOException("The file is packed in a way that is not known here.");
        }
    }

    private static void copy(InputStream in, OutputStream out, long size) throws IOException {
        byte[] buffer = new byte[1 << 20];
        long all = 0;
        for (int n; (n = in.read(buffer)) > 0; all += n) out.write(buffer, 0, n);
        if (all != size) throw new IOException("The file is damaged.");
    }
    private static void copy(InputStream in, PackageInstaller.Session session, String name, long size) throws IOException {
        try (OutputStream out = session.openWrite(name, 0, size)) { copy(in, out, size); session.fsync(out); }
    }

    /** The data of a game, where it looks for it. The device lets this thread write there (packages.c). */
    private static void copyData(FileDescriptor fd, List<Part> data, String name) throws Exception {
        File all = new File("/data/media/0/Android/obb"), dir = new File(all, name);
        for (int i = 0; i < 60 && !all.isDirectory(); i++) Thread.sleep(1000);       // made while Android starts
        if (!dir.isDirectory() && !dir.mkdir()) throw new IOException("The game is installed, but there is no place for its data.");
        Os.chmod(dir.getPath(), 02775);
        for (Part p : data) {
            File file = new File(dir, new File(p.name).getName()), part = new File(file.getPath() + ".part");
            try (InputStream in = p.open(fd); FileOutputStream out = new FileOutputStream(part)) { copy(in, out, p.size); }
            catch (IOException e) { part.delete(); throw new IOException("The game is installed, but not its data: " + e.getMessage(), e); }
            Os.chmod(part.getPath(), 0664);
            Os.rename(part.getPath(), file.getPath());
        }
    }

    private String install(FileDescriptor fd, String file) throws Exception {
        PackageManager packages = context.getPackageManager();
        PackageInstaller installer = packages.getPackageInstaller();
        long length = Os.lseek(fd, 0, OsConstants.SEEK_END);
        List<Part> apks = new ArrayList<>(), data = new ArrayList<>();
        if (!file.endsWith(".apk")) {
            boolean app = false, splits = false;
            List<Part> all = Part.all(fd, length);
            for (Part p : all) { app |= p.name.equals("AndroidManifest.xml"); splits |= p.name.startsWith("splits/"); }
            if (!app) {                    // else it is an APK with another name
                for (Part p : all)         // next to splits, bundletool puts the same app in other forms
                    if (p.name.endsWith(".apk") && (!splits || p.name.startsWith("splits/"))) apks.add(p);
                    else if (p.name.endsWith(".obb")) data.add(p);
                if (apks.isEmpty()) throw new IOException("There is no app in this file.");
            }
        }
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setInstallReason(PackageManager.INSTALL_REASON_USER);
        int id = installer.createSession(params);
        try (PackageInstaller.Session session = installer.openSession(id)) {
            for (int i = 0; i < apks.size(); i++) copy(apks.get(i).open(fd), session, "part" + i + ".apk", apks.get(i).size);
            if (apks.isEmpty()) copy(new Piece(fd, 0, length), session, "base.apk", length);
            PendingIntent done = PendingIntent.getBroadcast(context, id, new Intent(DONE).setPackage(context.getPackageName()),
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
            session.commit(done.getIntentSender());
        } catch (Exception e) { installer.abandonSession(id); throw e; }
        Intent result = results.take();
        if (result.getIntExtra(PackageInstaller.EXTRA_STATUS, -1) != PackageInstaller.STATUS_SUCCESS) {
            String why = result.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            if (why != null && why.contains("NO_MATCHING_ABIS")) why = "It has no 64-bit ARM code, which is all that this device can run.";
            throw new IOException(why);
        }
        String name = result.getStringExtra(PackageInstaller.EXTRA_PACKAGE_NAME);
        if (!data.isEmpty()) copyData(fd, data, name);
        return packages.getApplicationLabel(packages.getApplicationInfo(name, 0)).toString();
    }
}
