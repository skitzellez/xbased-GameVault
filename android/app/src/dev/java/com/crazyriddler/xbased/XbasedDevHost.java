package com.crazyriddler.xbased;

import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.wifi.WifiManager;
import android.os.BatteryManager;
import android.os.Build;
import android.os.IBinder;
import android.os.Process;
import android.os.StatFs;
import android.os.SystemClock;
import android.provider.Settings;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Iterator;
import java.util.List;

import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/** xbased dev's host (the dev app only, never a release: android/app/src/dev).
 *  In a process of its own, a foreground service on the phone's network does
 *  for the dev tools (a local tool) what the
 *  PC's dev host does (native/app/win_devhost.c, the same protocol): files
 *  in the data folder and the app's own, a game started with its arguments
 *  (the next run's note, as the dashboard's runs: compat/android/android_app.c),
 *  the app stopped, its log, a GPU driver installed, and a connection carried
 *  through to the running game's dev control (127.0.0.1 here). One TCP port
 *  with the token the dev APK was built with (a challenge answered with its
 *  HMAC: the token never crosses the network), the same port on UDP
 *  answering who it is so the tools find the phone. */
public class XbasedDevHost extends Service {
    static final int PORT = 47870;
    private static final int CHUNK = 1 << 20;
    private static final String CHANNEL = "devhost";

    private String token, name;
    private ServerSocket server;
    private DatagramSocket finder;
    private WifiManager.WifiLock wifi;

    @Override
    public IBinder onBind(Intent i) {
        return null;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        token = getString(R.string.devhost_token);
        name = ("android-" + Build.MANUFACTURER + "-" + Build.MODEL).replaceAll("[^A-Za-z0-9._-]", "_");
        final NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Dev tools", NotificationManager.IMPORTANCE_LOW));
        final Notification n = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                .setContentTitle("xbased dev")
                .setContentText("Dev tools on the network, port " + PORT)
                .setOngoing(true)
                .build();
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        } else {
            startForeground(1, n);
        }
        final WifiManager wm = getApplicationContext().getSystemService(WifiManager.class);
        if (wm != null) {
            wifi = wm.createWifiLock(Build.VERSION.SDK_INT >= 29 ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                    : WifiManager.WIFI_MODE_FULL_HIGH_PERF, "xbased:devhost");
            wifi.acquire();
        }
        if (token.isEmpty()) {
            return;                     /* (built without one: nothing listens) */
        }
        new Thread(this::serve, "devhost").start();
        new Thread(this::find, "devhost-find").start();
    }

    @Override
    public int onStartCommand(Intent i, int flags, int id) {
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        close(server);
        if (finder != null) {
            finder.close();
        }
        if (wifi != null && wifi.isHeld()) {
            wifi.release();
        }
        super.onDestroy();
    }

    private static void close(java.io.Closeable c) {
        try {
            if (c != null) {
                c.close();
            }
        } catch (IOException ignored) {
        }
    }

    /* ---- the network ---------------------------------------------------------------------- */

    private void serve() {
        for (int tries = 0; tries < 120 && server == null; tries++) {
            try {
                final ServerSocket s = new ServerSocket();
                s.setReuseAddress(true);
                s.bind(new InetSocketAddress(PORT), 8);
                server = s;
            } catch (IOException e) {
                SystemClock.sleep(250);
            }
        }
        while (server != null) {
            try {
                final Socket c = server.accept();
                c.setTcpNoDelay(true);
                new Thread(() -> client(c), "devhost-client").start();
            } catch (IOException e) {
                if (server.isClosed()) {
                    break;
                }
            }
        }
    }

    /** who is here: "xbased-devhost?" answered with the name, the port, the version */
    private void find() {
        try {
            finder = new DatagramSocket(null);
            finder.setReuseAddress(true);
            finder.bind(new InetSocketAddress(PORT));
            final byte[] b = new byte[512];
            for (;;) {
                final DatagramPacket p = new DatagramPacket(b, b.length);
                finder.receive(p);
                if (new String(b, 0, p.getLength(), StandardCharsets.UTF_8).startsWith("xbased-devhost?")) {
                    final byte[] r = ("xbased-devhost " + name + " " + PORT + " " + version()).getBytes(StandardCharsets.UTF_8);
                    finder.send(new DatagramPacket(r, r.length, p.getAddress(), p.getPort()));
                }
            }
        } catch (IOException ignored) {
        }
    }

    private String version() {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception e) {
            return "?";
        }
    }

    /** a client's connection: the challenge, then one command a line */
    private static final class Conn {
        final Socket s;
        final InputStream in;
        final OutputStream out;

        Conn(Socket s) throws IOException {
            this.s = s;
            in = new BufferedInputStream(s.getInputStream(), 1 << 16);
            out = s.getOutputStream();
        }

        /** a line (without its end), null at the connection's end */
        String line() throws IOException {
            final ByteArrayOutputStream b = new ByteArrayOutputStream(256);
            for (int c; (c = in.read()) != -1; ) {
                if (c == '\n') {
                    final String l = b.toString("UTF-8");
                    return l.endsWith("\r") ? l.substring(0, l.length() - 1) : l;
                }
                if (b.size() < 65536) {
                    b.write(c);
                }
            }
            return null;
        }

        void bytes(byte[] b, int n) throws IOException {
            for (int got = 0; got < n; ) {
                final int r = in.read(b, got, n - got);
                if (r < 0) {
                    throw new IOException("closed");
                }
                got += r;
            }
        }

        void reply(JSONObject o) throws IOException {
            out.write((o.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
        }
    }

    private static JSONObject ok() {
        try {
            return new JSONObject().put("ok", true);
        } catch (JSONException e) {
            throw new RuntimeException(e);
        }
    }

    private static JSONObject err(String why) {
        try {
            return new JSONObject().put("ok", false).put("error", why);
        } catch (JSONException e) {
            throw new RuntimeException(e);
        }
    }

    private void client(Socket s) {
        try (Socket ignored = s) {
            final Conn c = new Conn(s);
            final byte[] nb = new byte[16];
            new SecureRandom().nextBytes(nb);
            final String nonce = hex(nb);
            c.reply(ok().put("hello", "xbased-devhost").put("v", 1).put("host", name).put("nonce", nonce));
            final String want = hex(hmac(token, nonce));
            final String a = c.line();
            if (a == null || !MessageDigest.isEqual(("auth " + want).getBytes(StandardCharsets.UTF_8),
                    a.getBytes(StandardCharsets.UTF_8))) {
                SystemClock.sleep(1000);
                c.reply(err("auth"));
                return;
            }
            c.reply(ok());
            for (String l; (l = c.line()) != null; ) {
                if (l.startsWith("tunnel ")) {
                    tunnel(c, Integer.parseInt(l.substring(7).trim()));
                    return;
                }
                JSONObject r;
                try {
                    r = command(c, l);
                } catch (IOException e) {
                    throw e;
                } catch (Exception e) {
                    r = err(e.toString());
                }
                if (r != null) {
                    c.reply(r);
                }
            }
        } catch (Exception ignored) {
        }
    }

    private static String hex(byte[] b) {
        final StringBuilder s = new StringBuilder(b.length * 2);
        for (byte x : b) {
            s.append(String.format("%02x", x & 0xff));
        }
        return s.toString();
    }

    private static byte[] hmac(String key, String msg) throws Exception {
        final Mac m = Mac.getInstance("HmacSHA256");
        m.init(new SecretKeySpec(key.getBytes(StandardCharsets.UTF_8), "HmacSHA256"));
        return m.doFinal(msg.getBytes(StandardCharsets.UTF_8));
    }

    /* ---- the commands ----------------------------------------------------------------------- */

    /** one command's reply (null: it answered itself) */
    private JSONObject command(Conn c, String l) throws Exception {
        final int sp = l.indexOf(' ');
        final String cmd = sp < 0 ? l : l.substring(0, sp), a = sp < 0 ? "" : l.substring(sp + 1);
        switch (cmd) {
            case "info":
                return info();
            case "ls":
                return ls(a);
            case "stat":
                return stat(new File(a));
            case "get":
                get(c, a);
                return null;
            case "put":
                return put(c, a);
            case "commit": {
                final File part = new File(a + ".part"), to = new File(a);
                return part.renameTo(to) ? ok() : err("not put in place");
            }
            case "mkdir": {
                final File d = new File(a);
                return d.isDirectory() || d.mkdirs() ? ok() : err("not made");
            }
            case "rm":
                return rm(new File(a)) ? ok() : err("not removed");
            case "mv": {
                final int bar = a.indexOf('|');
                if (bar < 0) {
                    return err("mv <from>|<to>");
                }
                final File to = new File(a.substring(bar + 1));
                to.getParentFile().mkdirs();
                return new File(a.substring(0, bar)).renameTo(to) ? ok() : err("not moved");
            }
            case "hash":
                return hash(new File(a));
            case "wait":
                return waitPid(a);
            case "kill":
                return kill(a);
            case "killall":
                return ok().put("killed", killApp());
            case "procs":
                return procs();
            case "launch":
                return launch(c, Integer.parseInt(a.trim()));
            case "logcat":
                return logcat(a);
            case "driver":
                return ok().put("result", XbasedDrivers.install(this, a));
            case "drivers":
                return ok().put("root", XbasedDrivers.root(this).getAbsolutePath())
                        .put("items", list(XbasedDrivers.root(this)));
            default:
                return err("unknown command");
        }
    }

    private JSONObject info() throws JSONException {
        final ActivityManager am = getSystemService(ActivityManager.class);
        final ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
        am.getMemoryInfo(mi);
        final File data = XbasedPaths.dataDir(this);
        final StatFs fs = new StatFs(data.exists() ? data.getPath() : getFilesDir().getPath());
        final BatteryManager bm = getSystemService(BatteryManager.class);
        final String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL : Build.HARDWARE;
        String root = data.getAbsolutePath();
        return ok().put("host", name).put("devhost", version()).put("android", true)
                .put("root", root).put("app_dir", getFilesDir().getAbsolutePath())
                .put("package", getPackageName())
                .put("os", "Android " + Build.VERSION.RELEASE).put("os_version", Build.VERSION.SDK_INT)
                .put("model", Build.MANUFACTURER + " " + Build.MODEL).put("cpu", soc)
                .put("cores", Runtime.getRuntime().availableProcessors())
                .put("ram_mb", mi.totalMem >> 20).put("ram_free_mb", mi.availMem >> 20)
                .put("disk_free_gb", fs.getAvailableBytes() / 1073741824.0)
                .put("battery_pct", bm != null ? bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY) : -1)
                .put("charging", bm != null && bm.isCharging())
                .put("all_files", XbasedPaths.allFiles(this))
                .put("overlay", Settings.canDrawOverlays(this))
                .put("thermal", Build.VERSION.SDK_INT >= 29 ? getSystemService(android.os.PowerManager.class)
                        .getCurrentThermalStatus() : -1);
    }

    private static JSONArray list(File d) throws JSONException {
        final JSONArray items = new JSONArray();
        final File[] fs = d.listFiles();
        if (fs != null) {
            for (File f : fs) {
                items.put(new JSONObject().put("name", f.getName()).put("dir", f.isDirectory())
                        .put("size", f.isFile() ? f.length() : 0).put("mtime", f.lastModified() / 1000));
            }
        }
        return items;
    }

    private static JSONObject ls(String a) throws JSONException {
        final File d = new File(a);
        if (!d.isDirectory()) {
            return err("not listed");
        }
        return ok().put("path", d.getAbsolutePath()).put("items", list(d));
    }

    private static JSONObject stat(File f) throws JSONException {
        if (!f.exists()) {
            return ok().put("exists", false);
        }
        return ok().put("exists", true).put("dir", f.isDirectory()).put("size", f.isFile() ? f.length() : 0)
                .put("mtime", f.lastModified() / 1000);
    }

    /** get <offset> <length, -1 to the end> <path>: a header, then the bytes */
    private static void get(Conn c, String a) throws Exception {
        final String[] p = a.split(" ", 3);
        if (p.length < 3) {
            c.reply(err("get <offset> <length> <path>"));
            return;
        }
        final File f = new File(p[2]);
        if (!f.isFile()) {
            c.reply(err("not opened"));
            return;
        }
        final long size = f.length();
        final long off = Math.min(Long.parseLong(p[0]), size);
        final long len = Long.parseLong(p[1]);
        long n = size - off;
        if (len >= 0 && len < n) {
            n = len;
        }
        c.reply(ok().put("size", size).put("offset", off).put("length", n));
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            r.seek(off);
            final byte[] b = new byte[CHUNK];
            while (n > 0) {
                final int want = (int) Math.min(n, CHUNK);
                int got = r.read(b, 0, want);
                if (got <= 0) {
                    java.util.Arrays.fill(b, 0, want, (byte) 0);    /* (shrank: the promised bytes still sent) */
                    got = want;
                }
                c.out.write(b, 0, got);
                n -= got;
            }
            c.out.flush();
        }
    }

    /** put <length> <offset> <path>: the bytes into <path>.part at offset (0 starts it over) */
    private static JSONObject put(Conn c, String a) throws Exception {
        final String[] p = a.split(" ", 3);
        final long n = Long.parseLong(p[0]), off = Long.parseLong(p[1]);
        final File part = new File(p[2] + ".part");
        part.getParentFile().mkdirs();
        boolean wrote = true;
        final byte[] b = new byte[CHUNK];
        try (RandomAccessFile f = new RandomAccessFile(part, "rw")) {
            if (off == 0) {
                f.setLength(0);
            }
            f.seek(off);
            for (long left = n; left > 0; ) {
                final int k = (int) Math.min(left, CHUNK);
                c.bytes(b, k);
                f.write(b, 0, k);
                left -= k;
            }
        } catch (IOException e) {
            if (e.getMessage() != null && e.getMessage().equals("closed")) {
                throw e;
            }
            wrote = false;
        }
        return wrote ? ok().put("written", n) : err("not written");
    }

    private static boolean rm(File f) {
        final File[] kids = f.isDirectory() ? f.listFiles() : null;
        if (kids != null) {
            for (File k : kids) {
                rm(k);
            }
        }
        return f.delete();
    }

    private static JSONObject hash(File f) throws Exception {
        if (!f.isFile()) {
            return ok().put("exists", false);
        }
        final MessageDigest md = MessageDigest.getInstance("SHA-256");
        try (InputStream in = new FileInputStream(f)) {
            final byte[] b = new byte[CHUNK];
            for (int r; (r = in.read(b)) > 0; ) {
                md.update(b, 0, r);
            }
        }
        return ok().put("exists", true).put("sha256", hex(md.digest())).put("size", f.length());
    }

    private static JSONObject waitPid(String a) throws JSONException {
        final String[] p = a.trim().split(" ");
        final int pid = Integer.parseInt(p[0]);
        final long until = SystemClock.uptimeMillis() + (p.length > 1 ? Long.parseLong(p[1]) : 0);
        while (new File("/proc/" + pid).exists()) {
            if (SystemClock.uptimeMillis() >= until) {
                return ok().put("exited", false);
            }
            SystemClock.sleep(20);
        }
        return ok().put("exited", true).put("code", JSONObject.NULL).put("code_hex", "?");
    }

    /** this app's processes but this one: pid, name */
    private List<ActivityManager.RunningAppProcessInfo> appProcs() {
        final List<ActivityManager.RunningAppProcessInfo> l = getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (l != null) {
            for (Iterator<ActivityManager.RunningAppProcessInfo> i = l.iterator(); i.hasNext(); ) {
                if (i.next().pid == Process.myPid()) {
                    i.remove();
                }
            }
        }
        return l != null ? l : new java.util.ArrayList<>();
    }

    private JSONObject procs() throws JSONException {
        final JSONArray a = new JSONArray();
        for (ActivityManager.RunningAppProcessInfo p : appProcs()) {
            a.put(new JSONObject().put("pid", p.pid).put("name", p.processName).put("importance", p.importance));
        }
        return ok().put("self", Process.myPid()).put("procs", a);
    }

    private JSONObject kill(String a) throws JSONException {
        final int pid = Integer.parseInt(a.trim().split(" ")[0]);
        for (ActivityManager.RunningAppProcessInfo p : appProcs()) {
            if (p.pid == pid) {
                Process.killProcess(pid);
                return ok().put("killed", 1);
            }
        }
        return ok().put("killed", 0);
    }

    /** xbased's own process (the game or the dashboard) ended, waited for (5 s) */
    private int killApp() {
        int k = 0;
        for (ActivityManager.RunningAppProcessInfo p : appProcs()) {
            if (p.processName.equals(getPackageName())) {
                Process.killProcess(p.pid);
                final long until = SystemClock.uptimeMillis() + 5000;
                while (new File("/proc/" + p.pid).exists() && SystemClock.uptimeMillis() < until) {
                    SystemClock.sleep(20);
                }
                k++;
            }
        }
        return k;
    }

    /** launch <length>: a JSON object follows ({"args": [...], "env": {...}}): the
     *  next run's note written (android_app.c's format), xbased stopped and
     *  started again on it. Without the overlay permission ("Display over other
     *  apps") Android lets this start xbased only while it shows. */
    private JSONObject launch(Conn c, int n) throws Exception {
        final byte[] b = new byte[n];
        c.bytes(b, n);
        final JSONObject j = new JSONObject(new String(b, StandardCharsets.UTF_8));
        final StringBuilder note = new StringBuilder("xbased-next-run 1\nuntil ")
                .append(System.currentTimeMillis() + 60000).append('\n');
        final JSONArray args = j.optJSONArray("args");
        for (int i = 0; args != null && i < args.length(); i++) {
            note.append("arg ").append(noteValue(args.getString(i))).append('\n');
        }
        final JSONObject env = j.optJSONObject("env");
        if (env != null) {
            for (Iterator<String> k = env.keys(); k.hasNext(); ) {
                final String key = k.next();
                note.append("env ").append(noteValue(key + "=" + env.getString(key))).append('\n');
            }
        }
        final File data = XbasedPaths.dataDir(this);
        data.mkdirs();
        new File(data, "devtmp").mkdirs();
        final int killed = killApp();
        final File tmp = new File(data, "next-run.txt.new");
        try (FileOutputStream o = new FileOutputStream(tmp)) {
            o.write(note.toString().getBytes(StandardCharsets.UTF_8));
        }
        if (!tmp.renameTo(new File(data, "next-run.txt"))) {
            return err("the note not written in " + data);
        }
        final Intent i = new Intent(this, XbasedActivity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        startActivity(i);
        return ok().put("stopped", killed).put("overlay", Settings.canDrawOverlays(this)).put("data_dir", data.getAbsolutePath());
    }

    private static String noteValue(String v) {
        return v.replace("\\", "\\\\").replace("\r", "").replace("\n", "\\n");
    }

    /** logcat [lines]: this app's log lines (Android's own and the crashes'), into devtmp */
    private JSONObject logcat(String a) throws Exception {
        final int lines = a.trim().isEmpty() ? 2000 : Integer.parseInt(a.trim());
        final File out = new File(new File(XbasedPaths.dataDir(this), "devtmp"), "logcat.txt");
        out.getParentFile().mkdirs();
        final java.lang.Process p = new ProcessBuilder("logcat", "-d", "-v", "threadtime", "-t", String.valueOf(lines))
                .redirectErrorStream(true).redirectOutput(out).start();
        p.waitFor();
        return ok().put("path", out.getAbsolutePath()).put("size", out.length());
    }

    /** tunnel <port>: the connection carried to 127.0.0.1:port both ways, to its end */
    private static void tunnel(Conn c, int port) throws IOException {
        final Socket t = new Socket();
        try {
            t.connect(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), port), 3000);   /* (IPv4: the control listens there) */
        } catch (IOException e) {
            c.reply(err("nothing listening on that port (the game not started yet?)"));
            t.close();
            return;
        }
        t.setTcpNoDelay(true);
        try {
            c.reply(ok().put("tunnel", port));
        } catch (JSONException e) {
            t.close();
            return;
        }
        final Thread back = new Thread(() -> pump(getIn(t), c.out, t, c.s), "devhost-tunnel");
        back.start();
        pump(c.in, t.getOutputStream(), t, c.s);
        try {
            back.join(2000);
        } catch (InterruptedException ignored) {
        }
    }

    private static InputStream getIn(Socket s) {
        try {
            return s.getInputStream();
        } catch (IOException e) {
            return new java.io.ByteArrayInputStream(new byte[0]);
        }
    }

    private static void pump(InputStream in, OutputStream out, Socket a, Socket b) {
        final byte[] buf = new byte[1 << 16];
        try {
            for (int r; (r = in.read(buf)) > 0; ) {
                out.write(buf, 0, r);
                out.flush();
            }
        } catch (IOException ignored) {
        }
        close(a);
        close(b);
    }

    static void start(Context c) {
        c.startForegroundService(new Intent(c, XbasedDevHost.class));
    }
}
