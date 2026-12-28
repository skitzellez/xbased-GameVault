package com.crazyriddler.xbased;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/** The app's start: the access to all files asked once (the games and the
 *  data folder by their paths), the APK's files copied out after an install
 *  or an update (on a thread of its own: some 1800 files), then xbased, with
 *  the game another app asked for (a front end: XbasedGame). */
public class XbasedSetup extends Activity {
    private static final String TAG = "xbased";
    private static final int ASK_FILES = 1;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        SharedPreferences p = getSharedPreferences("xbased", MODE_PRIVATE);
        if (!XbasedPaths.allFiles(this) && !p.getBoolean("asked_files", false)) {
            p.edit().putBoolean("asked_files", true).apply();
            new AlertDialog.Builder(this)
                .setTitle("xbased")
                .setMessage("xbased keeps its folder (settings, saves, states) in the phone's storage, "
                    + "in xbased, and opens your games where they are. For that it needs the access to "
                    + "all files.\n\nWithout it, xbased keeps everything in the app's own folder, and "
                    + "only sees games copied there.")
                .setPositiveButton("Allow", (d, w) -> askFiles())
                .setNegativeButton("Not now", (d, w) -> go())
                .setCancelable(false)
                .show();
            return;
        }
        go();
    }

    private void askFiles() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            /* Android 10: the storage permission (onRequestPermissionsResult) */
            requestPermissions(new String[] {Manifest.permission.READ_EXTERNAL_STORAGE,
                Manifest.permission.WRITE_EXTERNAL_STORAGE}, ASK_FILES);
            return;
        }
        try {
            startActivityForResult(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:" + getPackageName())), ASK_FILES);
        } catch (RuntimeException e) {
            startActivityForResult(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION), ASK_FILES);
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != ASK_FILES) {
            return;
        }
        if (XbasedPaths.allFiles(this) && !XbasedPaths.usbOpen()) {
            /* Android opens the USB drives to a process as it starts: this one, from
             * before the access, saw none until xbased was closed and opened again (#851) */
            final Intent again = new Intent(getIntent()).setClass(this, XbasedSetup.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(again);
            Runtime.getRuntime().exit(0);
        }
        go();
    }

    @Override
    public void onRequestPermissionsResult(int request, String[] perms, int[] results) {
        super.onRequestPermissionsResult(request, perms, results);
        if (request == ASK_FILES) {
            go();
        }
    }

    private void go() {
        new Thread(() -> {
            copyAssets(this);
            final String game = XbasedGame.from(this, getIntent());
            runOnUiThread(() -> {
                if (game == null && XbasedGame.asked(getIntent())) {
                    Toast.makeText(this, XbasedPaths.allFiles(this) ? "xbased can't open that game's file"
                        : "xbased can't open that game's file without the access to all files", Toast.LENGTH_LONG).show();
                }
                startActivity(new Intent(this, XbasedActivity.class).putExtra(XbasedActivity.GAME, game));
                finish();
            });
        }, "xbased-setup").start();
    }

    private static long stamp(Context c) {
        try {
            PackageInfo pi = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return pi.lastUpdateTime;
        } catch (PackageManager.NameNotFoundException e) {
            return -1;
        }
    }

    /** this version's files already out */
    static boolean assetsCurrent(Context c) {
        return new File(XbasedPaths.appDir(c), ".copied").exists()
            && c.getSharedPreferences("xbased", MODE_PRIVATE).getLong("assets_stamp", 0) == stamp(c);
    }

    /** fonts, mods, cheats and the GPU drivers' hooks (libraries the linker
     *  loads by path: gpu_driver.c) into the app's folder, once a version (marked
     *  only when all of it came out: tried again at the next start if not) */
    static void copyAssets(Context c) {
        if (assetsCurrent(c)) {
            return;
        }
        final long stamp = stamp(c);
        File dir = XbasedPaths.appDir(c);
        remove(dir);
        dir.mkdirs();
        AssetManager am = c.getAssets();
        boolean ok = true;
        for (String top : new String[] {"fonts", "mods", "cheats", "gpuhooks"}) {
            try {
                final String[] in = am.list(top);
                if (in == null || in.length == 0) {
                    continue;   /* (an APK without it: gpuhooks, a build without the GPU drivers' hooks) */
                }
                copy(am, top, new File(dir, top));
            } catch (IOException e) {
                Log.e(TAG, "copying " + top + ": " + e);
                ok = false;
            }
        }
        if (!ok) {
            return;
        }
        try {
            new File(dir, ".copied").createNewFile();
        } catch (IOException e) {
            Log.e(TAG, "marking the copy: " + e);
            return;
        }
        c.getSharedPreferences("xbased", MODE_PRIVATE).edit().putLong("assets_stamp", stamp).apply();
    }

    private static void copy(AssetManager am, String path, File to) throws IOException {
        String[] list = am.list(path);
        if (list != null && list.length > 0) {
            to.mkdirs();
            for (String n : list) {
                copy(am, path + "/" + n, new File(to, n));
            }
            return;
        }
        try (InputStream in = am.open(path); OutputStream out = new FileOutputStream(to)) {
            byte[] b = new byte[65536];
            int n;
            while ((n = in.read(b)) > 0) {
                out.write(b, 0, n);
            }
        }
        if (to.getName().endsWith(".so")) {
            to.setReadOnly();   /* (loaded code read-only, as Android asks of it) */
        }
    }

    private static void remove(File f) {
        File[] l = f.listFiles();
        if (l != null) {
            for (File c : l) {
                remove(c);
            }
        }
        f.delete();
    }
}
