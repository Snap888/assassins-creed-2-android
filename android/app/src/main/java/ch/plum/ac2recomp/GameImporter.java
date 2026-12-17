package ch.plum.ac2recomp;

import android.content.ContentResolver;
import android.database.Cursor;
import android.net.Uri;
import android.os.StatFs;
import android.provider.DocumentsContract;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Copies the player's own Assassin's Creed installation into the app's storage.
 *
 * The APK carries no game data. Everything the game loads at run time -- the exe image
 * itself, its DLLs, the DataPC*.forge archives and the videos -- comes from the player's
 * copy, picked as a folder (Storage Access Framework) or as a ZIP of that folder. Only what the
 * game uses is copied: AssassinsCreed_Dx9.exe, the DLLs, DefaultBindings.map, *.forge, Resources/
 * and Videos/ (about 6.5 GB); installers, manuals and GOG support files are left out. Files that are already there with the
 * same size are kept, so an interrupted import continues where it stopped.
 */
final class GameImporter {
    static final String MARKER = ".import-ok";

    interface Progress { void update(String file, long done, long total, long bytesPerSecond); }

    static final class Result {
        final boolean ok; final String message; final int files; final long bytes;
        Result(boolean ok, String message, int files, long bytes) { this.ok = ok; this.message = message; this.files = files; this.bytes = bytes; }
    }

    private final ContentResolver cr;
    private final File dest;
    private final Progress progress;
    private volatile boolean cancelled;
    private long done, total, t0, lastUi;
    private final byte[] buf = new byte[1 << 20];

    GameImporter(ContentResolver cr, File dest, Progress progress) { this.cr = cr; this.dest = dest; this.progress = progress; }
    void cancel() { cancelled = true; }

    /** Is "rel" (forward slashes, relative to the game folder) something the game needs? */
    static boolean wanted(String rel) {
        String l = rel.toLowerCase(Locale.ROOT);
        if (l.contains("..")) return false;
        if (l.startsWith("resources/") || l.startsWith("videos/") || l.startsWith("sounddata/")) return !l.endsWith("/");
        if (l.contains("/")) return false;
        return l.equals("assassinscreediigame.exe") || l.endsWith(".forge") || l.endsWith(".map") || l.endsWith(".lang") || l.endsWith(".dll");
    }

    /** Returns a localized string resource for an invalid game EXE, or 0 when valid. */
    static int exeProblem(File exe) {
        if (exe == null || !exe.isFile()) return R.string.need_game;
        try (InputStream in = new FileInputStream(exe)) {
            byte[] h = new byte[1 << 20];
            int n = 0, k;
            while (n < h.length && (k = in.read(h, n, h.length - n)) > 0) n += k;
            if (n < 0x100 || h[0] != 'M' || h[1] != 'Z') return R.string.imp_bad_pe;
            int pe = le32(h, 0x3c);
            if (pe < 0x40 || pe + 24 > n || h[pe] != 'P' || h[pe + 1] != 'E'
                    || h[pe + 2] != 0 || h[pe + 3] != 0) return R.string.imp_bad_pe;
            int machine = le16(h, pe + 4), sections = le16(h, pe + 6);
            int optSize = le16(h, pe + 20), opt = pe + 24;
            if (machine != 0x014c || opt + optSize > n || le16(h, opt) != 0x010b)
                return R.string.imp_bad_arch;
            int entry = le32(h, opt + 16);
            int table = opt + optSize;
            if (sections < 1 || sections > 96 || table + sections * 40 > n)
                return R.string.imp_bad_pe;
            boolean entryExecutable = false, hasText = false;
            for (int i = 0; i < sections; i++) {
                int p = table + i * 40;
                int nameLen = 0;
                while (nameLen < 8 && h[p + nameLen] != 0) nameLen++;
                String name = new String(h, p, nameLen, java.nio.charset.StandardCharsets.US_ASCII);
                long virtualSize = le32(h, p + 8) & 0xffffffffL;
                long virtualAddress = le32(h, p + 12) & 0xffffffffL;
                long rawSize = le32(h, p + 16) & 0xffffffffL;
                long span = Math.max(virtualSize, rawSize);
                long characteristics = le32(h, p + 36) & 0xffffffffL;
                if (name.equals(".text")) hasText = true;
                if ((characteristics & 0x20000000L) != 0
                        && (entry & 0xffffffffL) >= virtualAddress
                        && (entry & 0xffffffffL) < virtualAddress + span) entryExecutable = true;
            }
            if (!hasText || !entryExecutable) return R.string.imp_bad_pe;
            // The uploaded Ubisoft Game Update bootstrapper is also PE32 x86, but it is
            // not the game. Detect its product strings so the launcher never offers PLAY.
            String ascii = new String(h, 0, n, java.nio.charset.StandardCharsets.ISO_8859_1)
                    .toLowerCase(Locale.ROOT);
            if (ascii.contains("ubisoft game update")
                    && (ascii.contains("invalidproduct") || ascii.contains("description>gu</description>")))
                return R.string.imp_not_game_exe;
            return 0;
        } catch (Exception e) {
            return R.string.imp_bad_pe;
        }
    }

    private static int le16(byte[] b, int p) {
        return (b[p] & 255) | ((b[p + 1] & 255) << 8);
    }

    private static int le32(byte[] b, int p) {
        return (b[p] & 255) | ((b[p + 1] & 255) << 8)
                | ((b[p + 2] & 255) << 16) | (b[p + 3] << 24);
    }

    static boolean installed(File dir) {
        File exe = new File(dir, "AssassinsCreedIIGame.exe");
        return exe.isFile() && new File(dir, "DataPC.forge").isFile() && exeProblem(exe) == 0;
    }

    static long freeBytes(File dir) {
        dir.mkdirs();
        StatFs s = new StatFs(dir.getAbsolutePath());
        return s.getAvailableBytes();
    }

    // ------------------------------------------------------------------ folder (SAF tree)
    private static final class Doc { String id, rel; long size; }

    private List<Doc> list(Uri tree, String docId, String rel, int depth, List<Doc> out) {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        try (Cursor c = cr.query(children, new String[] {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE, DocumentsContract.Document.COLUMN_SIZE }, null, null, null)) {
            if (c == null) return out;
            while (c.moveToNext()) {
                String id = c.getString(0), name = c.getString(1), mime = c.getString(2);
                String r = rel.isEmpty() ? name : rel + "/" + name;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    if (depth < 8) list(tree, id, r, depth + 1, out);
                } else {
                    Doc d = new Doc(); d.id = id; d.rel = r; d.size = c.isNull(3) ? 0 : c.getLong(3);
                    out.add(d);
                }
            }
        }
        return out;
    }

    /** The player picked a folder: the game folder itself, or a folder that contains it. */
    Result importTree(Uri tree) {
        try {
            String rootId = DocumentsContract.getTreeDocumentId(tree);
            List<Doc> all = list(tree, rootId, "", 0, new ArrayList<>());
            String prefix = findPrefix(all);
            if (prefix == null) {
                boolean updater = all.stream().anyMatch(d -> d.rel.toLowerCase(Locale.ROOT).endsWith("/assassinscreedii.exe")
                        || d.rel.equalsIgnoreCase("AssassinsCreedII.exe"));
                return new Result(false, S.t(updater ? R.string.imp_not_game_exe : R.string.imp_no_exe_dir), 0, 0);
            }
            List<Doc> files = new ArrayList<>();
            total = 0;
            for (Doc d : all) {
                if (!d.rel.startsWith(prefix)) continue;
                String rel = d.rel.substring(prefix.length());
                if (!wanted(rel)) continue;
                d.rel = rel; files.add(d); total += d.size;
            }
            // the exe first: a wrong game version stops the import before 5.8 GB are copied
            files.sort((a, b) -> Boolean.compare(!a.rel.equalsIgnoreCase("AssassinsCreedIIGame.exe"), !b.rel.equalsIgnoreCase("AssassinsCreedIIGame.exe")));
            long need = 0;
            for (Doc d : files) { File f = new File(dest, d.rel); if (!(f.isFile() && f.length() == d.size)) need += d.size; }
            if (need > freeBytes(dest) - (200L << 20))
                return new Result(false, S.f(R.string.imp_no_space, need / 1e9, freeBytes(dest) / 1e9), 0, 0);
            t0 = System.nanoTime(); done = 0;
            int n = 0;
            for (Doc d : files) {
                if (cancelled) return new Result(false, S.t(R.string.imp_cancelled), n, done);
                File out = new File(dest, d.rel);
                if (out.isFile() && out.length() == d.size) { done += d.size; tick(d.rel); n++; continue; }
                try (InputStream in = cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, d.id))) {
                    copy(in, out, d.rel);
                }
                n++;
                if (d.rel.equalsIgnoreCase("AssassinsCreedIIGame.exe")) {
                    Result bad = checkExe();
                    if (bad != null) return bad;
                }
            }
            return finish(n);
        } catch (Exception e) {
            return new Result(false, S.f(R.string.imp_failed, e.getMessage()), 0, done);
        }
    }

    private static String findPrefix(List<Doc> all) {
        String best = null;
        for (Doc d : all) {
            String l = d.rel.toLowerCase(Locale.ROOT);
            if (l.equals("assassinscreediigame.exe") || l.endsWith("/assassinscreediigame.exe")) {
                String p = d.rel.substring(0, d.rel.length() - "AssassinsCreedIIGame.exe".length());
                if (best == null || p.length() < best.length()) best = p;
            }
        }
        return best;
    }

    // ------------------------------------------------------------------ ZIP
    /** The player picked a ZIP of the game folder (possibly with a top folder inside). */
    Result importZip(Uri zip, long zipSize) {
        try {
            total = zipSize > 0 ? zipSize : 0;
            if (zipSize > freeBytes(dest) - (200L << 20))
                return new Result(false, S.f(R.string.imp_no_space, zipSize / 1e9, freeBytes(dest) / 1e9), 0, 0);
            t0 = System.nanoTime(); done = 0;
            int n = 0; boolean sawExe = false, sawUpdater = false;
            CountingStream counted;
            try (InputStream raw = cr.openInputStream(zip)) {
                // ZipInputStream reads 512 bytes at a time; straight from shared storage (FUSE /
                // a SAF pipe) that is one slow system call each: 0.2 MB/s. A big buffer in between.
                counted = new CountingStream(new java.io.BufferedInputStream(raw, 1 << 20));
                try (ZipInputStream zin = new ZipInputStream(counted)) {
                    ZipEntry e;
                    while ((e = zin.getNextEntry()) != null) {
                        if (cancelled) return new Result(false, S.t(R.string.imp_cancelled), n, done);
                        if (e.isDirectory()) continue;
                        String entryName = e.getName().replace('\\', '/');
                        String baseName = entryName.substring(entryName.lastIndexOf('/') + 1);
                        if (baseName.equalsIgnoreCase("AssassinsCreedII.exe")) sawUpdater = true;
                        String rel = strip(entryName);
                        if (rel == null || !wanted(rel)) continue;
                        File out = new File(dest, rel);
                        if (out.isFile() && e.getSize() >= 0 && out.length() == e.getSize()) { n++; continue; }
                        copyZip(zin, out, rel, counted);
                        n++;
                        if (rel.equalsIgnoreCase("AssassinsCreedIIGame.exe")) {
                            sawExe = true;
                            Result bad = checkExe();
                            if (bad != null) return bad;
                        }
                    }
                }
            }
            if (!sawExe && !new File(dest, "AssassinsCreedIIGame.exe").isFile())
                return new Result(false, S.t(sawUpdater ? R.string.imp_not_game_exe : R.string.imp_no_exe_zip), n, done);
            return finish(n);
        } catch (Exception e) {
            return new Result(false, S.f(R.string.imp_failed, e.getMessage()), 0, done);
        }
    }

    /** Drops leading folders until the path starts with something of the game folder. */
    private static String strip(String name) {
        String s = name;
        while (true) {
            String first = s.contains("/") ? s.substring(0, s.indexOf('/')) : s;
            String l = first.toLowerCase(Locale.ROOT);
            if (l.equals("resources") || l.equals("videos") || l.equals("sounddata") || (!s.contains("/") && wanted(s))) return s;
            if (!s.contains("/")) return null;
            s = s.substring(s.indexOf('/') + 1);
        }
    }

    private static final class CountingStream extends java.io.FilterInputStream {
        long count;
        CountingStream(InputStream in) { super(in); }
        @Override public int read() throws IOException { int r = super.read(); if (r >= 0) count++; return r; }
        @Override public int read(byte[] b, int o, int l) throws IOException { int r = super.read(b, o, l); if (r > 0) count += r; return r; }
        @Override public long skip(long n) throws IOException { long r = super.skip(n); if (r > 0) count += r; return r; }
    }

    // ------------------------------------------------------------------ common
    private void copy(InputStream in, File out, String rel) throws IOException {
        out.getParentFile().mkdirs();
        File part = new File(out.getPath() + ".part");
        try (OutputStream o = new FileOutputStream(part)) {
            int k;
            while ((k = in.read(buf)) > 0) {
                if (cancelled) throw new IOException("abgebrochen");
                o.write(buf, 0, k); done += k; tick(rel);
            }
        }
        if (!part.renameTo(out)) { out.delete(); if (!part.renameTo(out)) throw new IOException("cannot write " + out); }
    }

    private void copyZip(ZipInputStream in, File out, String rel, CountingStream counted) throws IOException {
        out.getParentFile().mkdirs();
        File part = new File(out.getPath() + ".part");
        try (OutputStream o = new FileOutputStream(part)) {
            int k;
            while ((k = in.read(buf)) > 0) {
                if (cancelled) throw new IOException("abgebrochen");
                o.write(buf, 0, k); done = counted.count; tick(rel);
            }
        }
        if (!part.renameTo(out)) { out.delete(); if (!part.renameTo(out)) throw new IOException("cannot write " + out); }
    }

    private void tick(String rel) {
        long now = System.nanoTime();
        if (now - lastUi < 150_000_000L && done < total) return;
        lastUi = now;
        double s = (now - t0) / 1e9;
        progress.update(rel, done, total, s > 0.5 ? (long) (done / s) : 0);
    }

    // Deliberately do not pin the imported executable to one SHA-256 or one
    // reference game build. The runtime/JIT handles the user's local PE image.
    // Keep the import pipeline independent of the reference EXE fingerprint.
    private Result checkExe() {
        int problem = exeProblem(new File(dest, "AssassinsCreedIIGame.exe"));
        return problem == 0 ? null : new Result(false, S.t(problem), 0, done);
    }

    private Result finish(int n) throws IOException {
        int problem = exeProblem(new File(dest, "AssassinsCreedIIGame.exe"));
        if (problem != 0) return new Result(false, S.t(problem), n, done);
        if (!new File(dest, "DataPC.forge").isFile())
            return new Result(false, S.t(R.string.imp_incomplete), n, done);
        try (FileOutputStream o = new FileOutputStream(new File(dest, MARKER))) {
            o.write(("verification=disabled\nfiles=" + n + "\nbytes=" + done + "\n").getBytes("UTF-8"));
        }
        return new Result(true, S.f(R.string.imp_done, n, done / 1e9), n, done);
    }
}
