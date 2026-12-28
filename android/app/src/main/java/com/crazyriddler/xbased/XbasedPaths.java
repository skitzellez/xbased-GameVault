package com.crazyriddler.xbased;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Environment;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;

/** xbased's two folders, asked for by libmain.so (config.c through
 *  XbasedActivity): the user's (settings, saves, states, logs, covers):
 *  "xbased" in the phone's storage with the access to all files, the app's
 *  own external folder without it; the APK's files copied out (fonts, mods,
 *  cheats: XbasedSetup). */
final class XbasedPaths {
    private XbasedPaths() {
    }

    /** the access to all files: Android 11's own, Android 10's storage
     *  permission (with the manifest's requestLegacyExternalStorage) */
    static boolean allFiles(Context c) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return c.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    /** this process has the group the USB drives' own mounts are opened to
     *  (Android 11 and newer, with the access to all files; true if not told) */
    static boolean usbOpen() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            return true;
        }
        try (BufferedReader r = new BufferedReader(
                new InputStreamReader(new FileInputStream("/proc/self/status"), StandardCharsets.UTF_8))) {
            for (String l; (l = r.readLine()) != null; ) {
                if (l.startsWith("Groups:")) {
                    return (l.substring(7).replace('\t', ' ') + " ").contains(" 1077 ");   /* external_storage */
                }
            }
        } catch (IOException e) {
            /* (not told) */
        }
        return true;
    }

    static File dataDir(Context c) {
        if (allFiles(c)) {
            return new File(Environment.getExternalStorageDirectory(), "xbased");
        }
        File e = c.getExternalFilesDir(null);
        return e != null ? e : c.getFilesDir();
    }

    static File appDir(Context c) {
        return new File(c.getFilesDir(), "app");
    }

    /** a setting of xbased.ini's (config.c's format: key=value a line), or def */
    static String setting(Context c, String key, String def) {
        final File ini = new File(dataDir(c), "xbased.ini");
        try (BufferedReader r = new BufferedReader(
                new InputStreamReader(new FileInputStream(ini), StandardCharsets.UTF_8))) {
            String v = def;
            for (String l; (l = r.readLine()) != null; ) {
                final int eq = l.indexOf('=');
                if (!l.startsWith("#") && eq > 0 && l.substring(0, eq).trim().equals(key)) {
                    v = l.substring(eq + 1).trim();
                }
            }
            return v;
        } catch (IOException e) {
            return def;
        }
    }
}
