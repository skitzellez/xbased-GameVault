package com.crazyriddler.xbased;

import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.media.AudioAttributes;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.os.PowerManager;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.Window;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** xbased: SDL's activity running libmain.so's main (win_main.c): the
 *  dashboard and every game in this one process (compat/android/android_app.c:
 *  exitApp). */
public class XbasedActivity extends SDLActivity {
    /** XbasedSetup's: the path of the game another app asked for (this
     *  activity isn't exported: no other app's intent comes here) */
    static final String GAME = "game";

    /** the one asked for while xbased runs, until native takes it (takeGame) */
    private String asked;

    /** a game's system link: the Wi-Fi lets broadcasts and multicasts in */
    private WifiManager.MulticastLock multicast;

    @Override
    protected void onCreate(Bundle saved) {
        XbasedPaths.dataDir(this).mkdirs();     /* (main asks for it: xbasedDataDir) */
        /* started straight from Recents after an update: XbasedSetup's copy
         * here (the new version's mods and cheats) */
        XbasedSetup.copyAssets(this);
        /* the way the screen is held and the display's mode, before SDL's
         * surface and its reading of the rate */
        setOrientationBis(0, 0, false, "");
        displayPrefs();
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        try {
            WifiManager wm = (WifiManager) getApplicationContext().getSystemService(WIFI_SERVICE);
            multicast = wm.createMulticastLock("xbased");
            multicast.setReferenceCounted(false);
            multicast.acquire();
        } catch (RuntimeException e) {
            multicast = null;
        }
    }

    /** main's arguments: the game another app started xbased with */
    @Override
    protected String[] getArguments() {
        final String g = getIntent() != null ? getIntent().getStringExtra(GAME) : null;
        return g != null ? new String[] {g} : new String[0];
    }

    @Override
    protected void onNewIntent(Intent i) {
        super.onNewIntent(i);
        final String g = i.getStringExtra(GAME);
        if (g != null) {
            synchronized (this) {
                asked = g;
            }
        }
    }

    /** native (android_app.c): the game asked for while xbased runs, once; null none */
    public synchronized String takeGame() {
        final String g = asked;
        asked = null;
        return g;
    }

    @Override
    protected void onDestroy() {
        if (multicast != null && multicast.isHeld()) {
            multicast.release();
        }
        super.onDestroy();
    }

    /** SDL's, at its window's start too: always sideways, as the setting
     *  android.orientation says (xbased.ini's) */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        turnScreen(XbasedPaths.setting(this, "android.orientation", "auto"));
    }

    private String mWay = "";

    /** native (dash_settings.c), when the setting changes: auto (either way
     *  up, turned with the phone while its auto-rotate is on), landscape or
     *  reversed (always that way up, #915) */
    public boolean turnScreen(String way) {
        final boolean back = "reversed".equals(mWay) && "auto".equals(way);
        mWay = way;
        ask(back);
        if (back) {
            /* with its auto-rotate off a phone leaves the screen as it is,
             * either way up being landscape to it: the usual way first */
            getWindow().getDecorView().postDelayed(() -> ask(false), 1000);
        }
        return true;
    }

    private void ask(boolean usual) {
        try {
            setRequestedOrientation("reversed".equals(mWay) ? ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE
                    : usual || "landscape".equals(mWay) ? ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
                    : ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE);
        } catch (RuntimeException e) {
            /* (as the phone has it) */
        }
    }

    /** Before SDL reads the display (its refresh, for the frames' pace): the
     *  settings android.refresh (auto: the screen's fastest mode that is a
     *  whole multiple of 60 Hz, at its size; system: as the phone sets it)
     *  and android.sustained (1: the clocks kept to what the phone holds for
     *  long, the throttling's drops left out). xbased.ini's, as this start
     *  found it: a change counts from the next. */
    private void displayPrefs() {
        final Window w = getWindow();
        try {
            final PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
            if (pm != null && pm.isSustainedPerformanceModeSupported()) {
                w.setSustainedPerformanceMode("1".equals(XbasedPaths.setting(this, "android.sustained", "0")));
            }
            if ("system".equals(XbasedPaths.setting(this, "android.refresh", "auto"))) {
                return;
            }
            final Display d = getWindowManager().getDefaultDisplay();
            final Display.Mode cur = d.getMode();
            int pick = 0;
            float best = 0;
            for (Display.Mode m : d.getSupportedModes()) {
                if (m.getPhysicalWidth() != cur.getPhysicalWidth() || m.getPhysicalHeight() != cur.getPhysicalHeight()) {
                    continue;
                }
                final float hz = m.getRefreshRate();
                final int k = Math.round(hz / 60f);
                if (k >= 1 && Math.abs(hz - 60f * k) <= 0.6f * k && hz > best) {
                    best = hz;
                    pick = m.getModeId();
                }
            }
            final WindowManager.LayoutParams lp = w.getAttributes();
            if (pick != 0 && lp.preferredDisplayModeId != pick) {
                lp.preferredDisplayModeId = pick;
                w.setAttributes(lp);
            }
        } catch (RuntimeException e) {
            /* (as the phone has it) */
        }
    }

    /** native (win_main.c): the display's modes and the one in use, for the log */
    public String displayModes() {
        try {
            final Display d = getWindowManager().getDefaultDisplay();
            final StringBuilder s = new StringBuilder();
            s.append(String.format(java.util.Locale.ROOT, "%dx%d %.2f Hz of", d.getMode().getPhysicalWidth(),
                    d.getMode().getPhysicalHeight(), d.getMode().getRefreshRate()));
            for (Display.Mode m : d.getSupportedModes()) {
                s.append(String.format(java.util.Locale.ROOT, " %dx%d@%.2f", m.getPhysicalWidth(),
                        m.getPhysicalHeight(), m.getRefreshRate()));
            }
            final PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
            s.append(pm != null && pm.isSustainedPerformanceModeSupported() ? "; sustained mode there" : "; no sustained mode");
            return s.toString();
        } catch (RuntimeException e) {
            return "";
        }
    }

    private Paint mGlyphPaint;

    /** native (ui.c): the character cp as the system's fonts draw it, its line px pixels high (the
     *  height stb_truetype gives a face at px): {width, height, left, top from the baseline,
     *  advance in 1/64 pixels, then width * height coverages 0..255}; null when no font has it.
     *  The menus' font has no CJK, and Android 15's CJK font is a variable CFF2 one that
     *  stb_truetype can't draw: with the phone in Chinese the menus had no text at all (#830). */
    public int[] glyph(int cp, int px, boolean bold) {
        try {
            final String s = new String(Character.toChars(cp));
            if (mGlyphPaint == null) {
                mGlyphPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
                mGlyphPaint.setColor(0xFFFFFFFF);
            }
            final Paint p = mGlyphPaint;
            p.setTypeface(bold ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            p.setTextSize(px);
            final Paint.FontMetrics fm = p.getFontMetrics();
            final float line = fm.descent - fm.ascent;
            p.setTextSize(line > 0 ? px * px / line : px);
            if (!p.hasGlyph(s)) {
                return null;
            }
            final Rect b = new Rect();
            p.getTextBounds(s, 0, s.length(), b);
            final int w = Math.max(0, b.width()), h = Math.max(0, b.height());
            final int[] out = new int[5 + w * h];
            out[0] = w;
            out[1] = h;
            out[2] = b.left;
            out[3] = b.top;
            out[4] = Math.round(p.measureText(s) * 64);
            if (w > 0 && h > 0) {
                final Bitmap bm = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                new Canvas(bm).drawText(s, -b.left, -b.top, p);
                bm.getPixels(out, 5, w, 0, 0, w, h);
                bm.recycle();
                for (int i = 5; i < out.length; i++) {
                    out[i] >>>= 24;
                }
            }
            return out;
        } catch (RuntimeException e) {
            return null;
        }
    }

    private Vibrator mVibrator;

    /** native (touch.c): the phone shaken at strength 1..255 for ms (0: stopped),
     *  as a game's (the media's vibration setting, not the touch feedback's) */
    public boolean rumble(int strength, int ms) {
        try {
            if (mVibrator == null) {
                final Vibrator v = Build.VERSION.SDK_INT >= 31
                        ? ((VibratorManager) getSystemService(VIBRATOR_MANAGER_SERVICE)).getDefaultVibrator()
                        : (Vibrator) getSystemService(VIBRATOR_SERVICE);
                if (v == null || !v.hasVibrator()) {
                    return false;
                }
                mVibrator = v;
            }
            if (strength <= 0) {
                mVibrator.cancel();
                return true;
            }
            final VibrationEffect e = VibrationEffect.createOneShot(Math.max(1, ms),
                    mVibrator.hasAmplitudeControl() ? Math.min(255, strength) : VibrationEffect.DEFAULT_AMPLITUDE);
            if (Build.VERSION.SDK_INT >= 33) {
                mVibrator.vibrate(e, VibrationAttributes.createForUsage(VibrationAttributes.USAGE_MEDIA));
            } else {
                mVibrator.vibrate(e, new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).build());
            }
            return true;
        } catch (RuntimeException e) {
            return false;
        }
    }

    /** native (update.c): the folder whose files other apps may be handed, a separator at its end */
    public String xbasedSharedDir() {
        return XbasedFiles.sharedDir(this).getAbsolutePath() + "/";
    }

    /** native (config.c cfg_fetch): url's body into the file to; an HTTP 2xx
     *  answer within maxSeconds, redirects followed. accept: a header, or null */
    public boolean xbasedFetch(String url, String to, String accept, int maxSeconds) {
        final long deadline = System.currentTimeMillis() + Math.max(1, maxSeconds) * 1000L;
        final File out = new File(to);
        HttpURLConnection c = null;
        try {
            URL u = new URL(url);
            for (int hop = 0; hop < 8; hop++) {
                final int left = (int) Math.max(1000, deadline - System.currentTimeMillis());
                c = (HttpURLConnection) u.openConnection();
                c.setInstanceFollowRedirects(false);
                c.setConnectTimeout(Math.min(left, 15000));
                c.setReadTimeout(Math.min(left, 30000));
                c.setRequestProperty("User-Agent", "xbased");
                if (accept != null) {
                    c.setRequestProperty("Accept", accept);
                }
                final int code = c.getResponseCode();
                if (code >= 300 && code < 400) {
                    final String to2 = c.getHeaderField("Location");
                    c.disconnect();
                    c = null;
                    if (to2 == null) {
                        return false;
                    }
                    u = new URL(u, to2);
                    continue;
                }
                if (code < 200 || code >= 300) {
                    return false;
                }
                final long want = c.getContentLengthLong();
                long got = 0;
                try (InputStream in = c.getInputStream(); OutputStream os = new FileOutputStream(out)) {
                    final byte[] buf = new byte[1 << 16];
                    for (int n; (n = in.read(buf)) > 0; ) {
                        if (System.currentTimeMillis() > deadline) {
                            throw new IOException("out of time");
                        }
                        os.write(buf, 0, n);
                        got += n;
                    }
                }
                if (want >= 0 && got != want) {
                    throw new IOException("cut short");     /* (the connection dropped: not a whole file) */
                }
                return true;
            }
            return false;
        } catch (IOException | RuntimeException e) {
            out.delete();
            return false;
        } finally {
            if (c != null) {
                c.disconnect();
            }
        }
    }

    /** native (update.c): the APK at path, in the shared folder, to the system's installer */
    public boolean installApk(String path) {
        final File f = new File(path);
        if (!f.isFile() || !f.getParentFile().equals(XbasedFiles.sharedDir(this))) {
            return false;
        }
        final Intent i = new Intent(Intent.ACTION_VIEW);
        i.setDataAndType(XbasedFiles.uriFor(this, f), "application/vnd.android.package-archive");
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
        final boolean[] failed = {false};
        final boolean ran = onUi(() -> {
            try {
                startActivity(i);
            } catch (RuntimeException e) {
                failed[0] = true;
            }
        });
        return !ran || !failed[0];     /* (still on its way: the installer comes up) */
    }

    /** native (dash): a copy of the file at path shared with an app the user picks */
    public boolean shareFile(String path, String title) {
        final File from = new File(path);
        final File copy = new File(XbasedFiles.sharedDir(this), from.getName());
        if (!copy.equals(from)) {
            try (InputStream in = new FileInputStream(from); OutputStream os = new FileOutputStream(copy)) {
                final byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0; ) {
                    os.write(buf, 0, n);
                }
            } catch (IOException e) {
                return false;
            }
        }
        final Intent send = new Intent(Intent.ACTION_SEND);
        send.setType(copy.getName().endsWith(".zip") ? "application/zip" : "text/plain");
        send.putExtra(Intent.EXTRA_STREAM, XbasedFiles.uriFor(this, copy));
        send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        final Intent pick = Intent.createChooser(send, title);
        pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        final boolean[] failed = {false};
        final boolean ran = onUi(() -> {
            try {
                startActivity(pick);
            } catch (RuntimeException e) {
                failed[0] = true;
            }
        });
        return !ran || !failed[0];
    }

    /** native (gpu_driver.c): the installed GPU drivers' folder, each in a
     *  folder of its own, a separator at its end */
    public String xbasedDriversDir() {
        return XbasedDrivers.root(this).getAbsolutePath() + "/";
    }

    /** native (gpu_driver.c): the driver package at zip installed: "ok
     *  <folder>" or "err <why>" (XbasedDrivers.install) */
    public String installDriver(String zip) {
        return XbasedDrivers.install(this, zip);
    }

    /** native (gpu_driver.c): an installed driver's folder taken away */
    public boolean uninstallDriver(String folder) {
        return XbasedDrivers.uninstall(this, folder);
    }

    /** native (config.c): the user's folder, a separator at its end */
    public String xbasedDataDir() {
        return XbasedPaths.dataDir(this).getAbsolutePath() + "/";
    }

    /** native (dash_browse.c): the SD cards and USB drives mounted, a line each with its
     *  folder (none: it can't be opened), its name and xbased's own folder on it, tabs between
     *  (most phones don't let /storage be listed), then what Android told of it, for the log */
    public String xbasedVolumes() {
        final StringBuilder sb = new StringBuilder();
        try {
            final StorageManager sm = (StorageManager) getSystemService(STORAGE_SERVICE);
            final File[] own = getExternalFilesDirs(null);
            for (StorageVolume v : sm.getStorageVolumes()) {
                final String st = v.getState();
                if (v.isPrimary()) {
                    continue;
                }
                final String told = " (" + st + ", id " + v.getUuid() + (XbasedPaths.allFiles(this) ? "" : ", no access to all files")
                    + (XbasedPaths.usbOpen() ? "" : ", USB drives not open to this process") + ")";
                if (!(Environment.MEDIA_MOUNTED.equals(st) || Environment.MEDIA_MOUNTED_READ_ONLY.equals(st))) {
                    sb.append('\t').append(v.getDescription(this)).append("\t\t").append(told).append('\n');
                    continue;
                }
                String dir = Build.VERSION.SDK_INT >= 30 && v.getDirectory() != null ? v.getDirectory().getAbsolutePath() : null;
                String mine = "";
                for (File f : own) {
                    final String p = f != null ? f.getAbsolutePath() : "";
                    final int i = p.indexOf("/Android/data/");
                    if (i > 0 && (dir != null ? p.startsWith(dir + "/")
                                              : v.getUuid() != null && p.startsWith("/storage/" + v.getUuid() + "/"))) {
                        dir = p.substring(0, i);
                        mine = p;
                    }
                }
                if (v.getUuid() != null && (dir == null || !new File(dir).canRead())) {
                    /* a USB drive most devices don't show to apps in /storage (no folder told, or
                     * one that can't be read): its own mount, which Android 11 and newer open to
                     * the apps with the access to all files (#851) */
                    final File usb = new File("/mnt/media_rw/" + v.getUuid());
                    if (usb.canRead()) {
                        dir = usb.getPath();
                    }
                }
                sb.append(dir != null ? dir : "").append('\t').append(v.getDescription(this)).append('\t').append(mine)
                    .append('\t').append(told).append('\n');
            }
        } catch (RuntimeException e) {
            /* (none told: /storage's listing is still tried) */
        }
        return sb.toString();
    }

    /** native (config.c): the APK's files copied out, a separator at its end */
    public String xbasedAppDir() {
        return XbasedPaths.appDir(this).getAbsolutePath() + "/";
    }

    /** A handheld's own Back key (a Retroid's, an Odin's: the controller's,
     *  beside its Select) is Android's back, the menu in a game, not the
     *  Xbox's Back: SDL takes both for the controller's Back (#813). A
     *  controller with no Select (an Xbox one's View, sent as Back) keeps it. */
    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        final InputDevice d = event.getDevice();
        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && !mBrokenLibraries && d != null &&
            (d.getSources() & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK)) != 0 &&
            d.hasKeys(KeyEvent.KEYCODE_BUTTON_SELECT)[0]) {
            if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
                onNativeKeyDown(KeyEvent.KEYCODE_BACK);
            } else if (event.getAction() == KeyEvent.ACTION_UP) {
                onNativeKeyUp(KeyEvent.KEYCODE_BACK);
            }
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    protected String[] getLibraries() {
        return new String[] {"main"};   /* SDL3 is inside it */
    }

    /** the dev app's (res bool dev_native, false in xbased): a libmain.so the dev tools sent
     *  (files/dev/libmain.so) in place of the APK's, a native build tried without installing */
    private File devNative() {
        if (!getResources().getBoolean(R.bool.dev_native)) {
            return null;
        }
        final File f = new File(getFilesDir(), "dev/libmain.so");
        if (!f.isFile()) {
            return null;
        }
        try {
            /* one sent before this APK was installed is older than the APK's own: gone */
            if (f.lastModified() < getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime) {
                f.delete();
                return null;
            }
        } catch (PackageManager.NameNotFoundException e) {
            return null;
        }
        return f;
    }

    @Override
    public void loadLibraries() {
        final File f = devNative();
        if (f == null) {
            super.loadLibraries();
        } else {
            System.load(f.getAbsolutePath());
        }
    }

    @Override
    protected String getMainSharedObject() {
        final File f = devNative();
        return f != null ? f.getAbsolutePath() : super.getMainSharedObject();
    }

    /** on the UI thread, waited for (at most 2 s); false if it hadn't run by then */
    private boolean onUi(Runnable r) {
        CountDownLatch done = new CountDownLatch(1);
        runOnUiThread(() -> {
            try {
                r.run();
            } finally {
                done.countDown();
            }
        });
        try {
            return done.await(2, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    /** native: xbased closes; this process ends right after */
    public void exitApp() {
        onUi(this::finishAndRemoveTask);
    }

    /** native: xbased closes and starts again, at its menu; this process ends right after */
    public void restartApp() {
        onUi(() -> startActivity(new Intent(this, XbasedSetup.class)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK)));
    }
}
