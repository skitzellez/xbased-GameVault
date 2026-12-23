package com.crazyriddler.xbased;

import android.app.Activity;
import android.app.Application;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.Settings;

/** (the dev app only) Made as xbased's process starts: once an activity of
 *  the app shows, the dev host's service is started (XbasedDevHost, its own
 *  process), and the first time, with the access to all files given, Android's
 *  page for "Display over other apps" opened, which lets the host start a
 *  game while xbased isn't on the screen. Nothing in a release. */
public class XbasedDevStart extends ContentProvider {
    @Override
    public boolean onCreate() {
        final Application app = (Application) getContext().getApplicationContext();
        app.registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            boolean started;

            @Override
            public void onActivityResumed(Activity a) {
                if (!started) {
                    started = true;
                    XbasedDevHost.start(a);
                }
                final SharedPreferences p = a.getSharedPreferences("devhost", 0);
                if (XbasedPaths.allFiles(a) && !Settings.canDrawOverlays(a) && !p.getBoolean("asked_overlay", false)) {
                    p.edit().putBoolean("asked_overlay", true).apply();
                    a.startActivity(new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                            Uri.parse("package:" + a.getPackageName())));
                }
            }

            @Override
            public void onActivityCreated(Activity a, Bundle b) {
            }

            @Override
            public void onActivityStarted(Activity a) {
            }

            @Override
            public void onActivityPaused(Activity a) {
            }

            @Override
            public void onActivityStopped(Activity a) {
            }

            @Override
            public void onActivitySaveInstanceState(Activity a, Bundle b) {
            }

            @Override
            public void onActivityDestroyed(Activity a) {
            }
        });
        return true;
    }

    @Override
    public Cursor query(Uri u, String[] p, String s, String[] a, String o) {
        return null;
    }

    @Override
    public String getType(Uri u) {
        return null;
    }

    @Override
    public Uri insert(Uri u, ContentValues v) {
        return null;
    }

    @Override
    public int delete(Uri u, String s, String[] a) {
        return 0;
    }

    @Override
    public int update(Uri u, ContentValues v, String s, String[] a) {
        return 0;
    }
}
