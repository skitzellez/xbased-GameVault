package com.crazyriddler.xbased;

import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.system.ErrnoException;
import android.system.Os;

import java.io.File;
import java.io.IOException;

/** The game another app asks for (a front end, a file manager: #843), as the
 *  path the emulator opens: the intent's data (file: or content:) or any of
 *  its text extras that names a file, whatever the front end calls it. Only
 *  ever a file's path: nothing else of the intent reaches xbased. */
final class XbasedGame {
    private XbasedGame() {
    }

    /** the intent names a file at all (one that can't be read too) */
    static boolean asked(Intent i) {
        if (i == null) {
            return false;
        }
        if (i.getData() != null) {
            return true;
        }
        for (String s : extras(i)) {
            if (names(s)) {
                return true;
            }
        }
        return false;
    }

    /** the game's path, null when there is none xbased can read */
    static String from(Context c, Intent i) {
        if (i == null) {
            return null;
        }
        String p = i.getData() != null ? path(c, i.getData()) : null;
        if (p != null) {
            return p;
        }
        for (String s : extras(i)) {
            p = !names(s) ? null : s.startsWith("/") ? readable(s) : path(c, Uri.parse(s));
            if (p != null) {
                return p;
            }
        }
        return null;
    }

    private static boolean names(String s) {
        return s.startsWith("/") || s.startsWith("file://") || s.startsWith("content://");
    }

    private static String[] extras(Intent i) {
        try {
            final Bundle b = i.getExtras();
            if (b == null) {
                return new String[0];
            }
            final java.util.ArrayList<String> out = new java.util.ArrayList<>();
            for (String k : b.keySet()) {
                final Object v = b.get(k);
                if (v instanceof String || v instanceof Uri) {
                    out.add(v.toString());
                }
            }
            return out.toArray(new String[0]);
        } catch (RuntimeException e) {
            return new String[0];   /* (extras of classes this app hasn't) */
        }
    }

    /** the file there and readable: its real path, else null */
    private static String readable(String p) {
        final File f = new File(p);
        if (!f.canRead()) {
            return null;
        }
        try {
            final File r = f.getCanonicalFile();    /* (/sdcard: the library's own path of it) */
            return r.canRead() ? r.getPath() : f.getPath();
        } catch (IOException e) {
            return f.getPath();
        }
    }

    private static String path(Context c, Uri u) {
        if ("file".equals(u.getScheme())) {
            return u.getPath() != null ? readable(u.getPath()) : null;
        }
        if (!"content".equals(u.getScheme())) {
            return u.getScheme() == null && u.getPath() != null && u.getPath().startsWith("/")
                ? readable(u.getPath()) : null;
        }
        /* the system's files (a document of the storage's, by its volume and path) */
        if ("com.android.externalstorage.documents".equals(u.getAuthority())) {
            try {
                final String id = DocumentsContract.getDocumentId(u);
                final int k = id.indexOf(':');
                if (k > 0) {
                    final String vol = id.substring(0, k);
                    final String p = readable(("primary".equals(vol)
                        ? Environment.getExternalStorageDirectory().getPath() : "/storage/" + vol)
                        + "/" + id.substring(k + 1));
                    if (p != null) {
                        return p;
                    }
                }
            } catch (IllegalArgumentException e) {
                /* (not a document's: by its file, below) */
            }
        }
        /* another app's own provider: the file it opens says where it is */
        try (ParcelFileDescriptor fd = c.getContentResolver().openFileDescriptor(u, "r")) {
            if (fd == null) {
                return null;
            }
            final String p = Os.readlink("/proc/self/fd/" + fd.getFd());
            if (p.startsWith("/mnt/user/") || p.startsWith("/mnt/media_rw/")) {
                /* /mnt/user/0/primary/..., /mnt/user/0/<card>/..., /mnt/media_rw/<card>/... */
                final String[] s = p.split("/", p.startsWith("/mnt/user/") ? 6 : 5);
                final int v = s.length - 2;
                final String q = readable(("primary".equals(s[v]) ? Environment.getExternalStorageDirectory().getPath()
                    : "emulated".equals(s[v]) ? "/storage/emulated" : "/storage/" + s[v]) + "/" + s[v + 1]);
                if (q != null) {
                    return q;
                }
            }
            return p.startsWith("/") ? readable(p) : null;
        } catch (IOException | ErrnoException | RuntimeException e) {
            return null;
        }
    }
}
