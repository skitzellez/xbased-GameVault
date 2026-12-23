package com.crazyriddler.xbased;

import android.content.Context;
import android.os.Build;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.Enumeration;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipFile;

/** The GPU drivers the user installs (native/app/gpu_driver.c): each package
 *  (Adreno Tools' format: a meta.json and the driver's libraries, flat, or in
 *  one folder of the zip) in a folder of its own in the app's private storage,
 *  where the linker may load it, with xbased-driver.txt (key=value lines) for
 *  the native side. */
final class XbasedDrivers {
    private static final long MAX_BYTES = 512L << 20;  /* (a package is some 10-60 MB) */

    private XbasedDrivers() {
    }

    static File root(Context c) {
        final File d = new File(c.getFilesDir(), "drivers");
        d.mkdirs();
        return d;
    }

    /** "ok <folder>", or "err <why>": nozip (not a zip), nometa (no meta.json,
     *  or not one that reads), nolib (no driver library), api <n> (needs Android
     *  API n), copy (a file that couldn't be written) */
    static String install(Context c, String zipPath) {
        final File root = root(c);
        final File tmp = new File(root, ".installing");
        remove(tmp);
        try (ZipFile z = new ZipFile(zipPath)) {
            /* the meta.json nearest the top: the zip's own, or its one folder's */
            ZipEntry meta = null;
            for (Enumeration<? extends ZipEntry> e = z.entries(); e.hasMoreElements(); ) {
                final ZipEntry en = e.nextElement();
                final String n = en.getName();
                if (en.isDirectory() || !(n.equals("meta.json") || n.endsWith("/meta.json"))) {
                    continue;
                }
                final int depth = n.length() - n.replace("/", "").length();
                if (depth <= 1 && (meta == null || n.length() < meta.getName().length())) {
                    meta = en;
                }
            }
            if (meta == null) {
                return "err nometa";
            }
            final String prefix = meta.getName().substring(0, meta.getName().length() - "meta.json".length());
            final JSONObject j;
            try {
                j = new JSONObject(new String(read(z, meta, 1 << 20), StandardCharsets.UTF_8));
            } catch (JSONException e) {
                return "err nometa";
            }
            final String lib = j.optString("libraryName", "");
            if (!plainName(lib)) {
                return "err nolib";
            }
            final int minApi = j.optInt("minApi", 0);
            if (minApi > Build.VERSION.SDK_INT) {
                return "err api " + minApi;
            }
            /* the package's files, flat (a name with a folder in it, or one
             * starting with a dot, left out: nothing lands outside the folder) */
            if (!tmp.mkdirs()) {
                return "err copy";
            }
            boolean hasLib = false;
            long total = 0;
            final byte[] buf = new byte[1 << 16];
            for (Enumeration<? extends ZipEntry> e = z.entries(); e.hasMoreElements(); ) {
                final ZipEntry en = e.nextElement();
                final String n = en.getName();
                if (en.isDirectory() || !n.startsWith(prefix)) {
                    continue;
                }
                final String base = n.substring(prefix.length());
                if (!plainName(base) || base.equals("xbased-driver.txt")) {
                    continue;   /* (ours, written below) */
                }
                final File to = new File(tmp, base);
                try (InputStream in = z.getInputStream(en); OutputStream out = new FileOutputStream(to)) {
                    for (int r; (r = in.read(buf)) > 0; ) {
                        total += r;
                        if (total > MAX_BYTES) {
                            return "err copy";
                        }
                        out.write(buf, 0, r);
                    }
                }
                to.setReadOnly();   /* (loaded code read-only, as Android asks of it) */
                hasLib |= base.equals(lib);
            }
            if (!hasLib) {
                return "err nolib";
            }
            final String name = oneLine(j.optString("name", lib));
            final String folder = folderName(name + "-" + j.optString("packageVersion", ""));
            try (Writer w = new OutputStreamWriter(new FileOutputStream(new File(tmp, "xbased-driver.txt")),
                    StandardCharsets.UTF_8)) {
                w.write("name=" + name + "\n");
                w.write("version=" + oneLine(j.optString("driverVersion", "")) + "\n");
                w.write("vendor=" + oneLine(j.optString("vendor", "")) + "\n");
                w.write("author=" + oneLine(j.optString("author", "")) + "\n");
                w.write("package=" + oneLine(j.optString("packageVersion", "")) + "\n");
                w.write("description=" + oneLine(j.optString("description", "")) + "\n");
                w.write("lib=" + lib + "\n");
            }
            final File dest = new File(root, folder);
            remove(dest);   /* (the same package again: this copy replaces it) */
            if (!tmp.renameTo(dest)) {
                return "err copy";
            }
            return "ok " + folder;
        } catch (ZipException e) {
            return "err nozip";
        } catch (IOException | RuntimeException e) {
            return "err copy";
        } finally {
            remove(tmp);
        }
    }

    /** an installed driver's folder taken away */
    static boolean uninstall(Context c, String folder) {
        if (!plainName(folder)) {
            return false;
        }
        final File d = new File(root(c), folder);
        remove(d);
        return !d.exists();
    }

    private static boolean plainName(String n) {
        return n != null && !n.isEmpty() && !n.startsWith(".") && n.indexOf('/') < 0 && n.indexOf('\\') < 0
            && n.length() <= 128;
    }

    private static String oneLine(String s) {
        return s.replace('\r', ' ').replace('\n', ' ').trim();
    }

    /** the folder's name: letters, digits, dots, dashes and underscores */
    private static String folderName(String s) {
        final StringBuilder b = new StringBuilder();
        for (int i = 0; i < s.length() && b.length() < 64; i++) {
            final char ch = s.charAt(i);
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.'
                || ch == '-' || ch == '_') {
                b.append(ch);
            } else if (b.length() > 0 && b.charAt(b.length() - 1) != '_') {
                b.append('_');
            }
        }
        String f = b.toString();
        while (f.endsWith("_") || f.endsWith("-") || f.endsWith(".")) {
            f = f.substring(0, f.length() - 1);
        }
        while (f.startsWith(".")) {
            f = f.substring(1);
        }
        return f.isEmpty() ? "driver" : f;
    }

    private static byte[] read(ZipFile z, ZipEntry e, int max) throws IOException {
        try (InputStream in = z.getInputStream(e)) {
            final ByteArrayOutputStream out = new ByteArrayOutputStream();
            final byte[] buf = new byte[8192];
            for (int r; (r = in.read(buf)) > 0; ) {
                out.write(buf, 0, r);
                if (out.size() > max) {
                    throw new IOException("too big");
                }
            }
            return out.toByteArray();
        }
    }

    static void remove(File f) {
        final File[] list = f.listFiles();
        if (list != null) {
            for (File x : list) {
                remove(x);
            }
        }
        f.delete();
    }
}
