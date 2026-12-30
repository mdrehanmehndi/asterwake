package dev.nxnative.android;

import android.app.Application;
import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/**
 * 5-Tier Download-folder hotfix loader for Android 16 (SELinux W^X safe) with anti-brick rollback.
 *
 * Root: /storage/emulated/0/Download/asterwake_hotfix/
 *   Tier 1: hotfix.env                                        (highest-precedence env overrides)
 *   Tier 2: drivers/Turnip_hotfix/libvulkan_freedreno.so      (+ meta.json) -> app-private gpu_drivers/Turnip_hotfix/
 *   Tier 3: native/<libnxhost_*.so>                           (+ manifest.json) -> app-private hotfix_bin/
 *   Tier 4: pack_overlay/<titleId>/                           -> DM_VK_PACK_OVERLAY
 *   Tier 5: romfs_overlay/                                    -> prepended to DM_ROMFS_OVERLAY (first-match wins in hle_fs.c)
 *
 * Missing files cleanly fall back to baked-in APK defaults.
 */
final class HotfixLoader {
    private static final String TAG = "HotfixLoader";
    static final File ROOT = new File("/storage/emulated/0/Download/asterwake_hotfix");
    static final File LOG_DIR = new File(ROOT, "logs");
    static final File BOOT_LOG = new File(LOG_DIR, "hotfix_boot.log");
    static final File LATEST_LOG = new File(LOG_DIR, "latest.log");
    static final String DRIVER_NAME = "Turnip_hotfix";
    static final String ABI_SYMBOL = "nativeVerifyHotfixAbi";
    private static final long PAGE_16K = 16384L;

    private static boolean rollbackChecked;
    private static boolean gameBoot;
    private static String activeNativeSha;
    private static String activeDriverSha;

    private HotfixLoader() {}

    static File binDir(Context c) { return new File(c.getFilesDir(), "hotfix_bin"); }
    static File lockFile(Context c) { return new File(binDir(c), "boot_in_progress.lock"); }
    static File blocklistFile(Context c) { return new File(binDir(c), "blocklist.txt"); }
    static File driverStageDir(Context c) { return new File(GpuDriver.root(c), DRIVER_NAME); }

    private static void bootLog(String msg) {
        String ts = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.ROOT).format(new Date());
        String line = ts + " [hotfix] " + msg + "\n";
        Log.i(TAG, msg);
        try {
            if (!LOG_DIR.isDirectory()) LOG_DIR.mkdirs();
            try (FileWriter fw = new FileWriter(BOOT_LOG, true)) { fw.write(line); }
        } catch (IOException | SecurityException ignored) {}
    }

    private static boolean isGameProcess() {
        try {
            String proc = Application.getProcessName();
            return proc != null && proc.endsWith(":game");
        } catch (Throwable ignored) {
            return false;
        }
    }

    /** Check if a previous :game boot crashed before Frame 30 cleared boot_in_progress.lock; blocklist its SHA-256(s). */
    static synchronized void checkRollback(Context c) {
        if (rollbackChecked || c == null || !isGameProcess()) return;
        rollbackChecked = true;
        File lock = lockFile(c);
        if (!lock.isFile()) return;
        List<String> badShas = new ArrayList<>();
        try {
            for (String line : Files.readAllLines(lock.toPath(), StandardCharsets.UTF_8)) {
                String t = line.trim();
                int eq = t.indexOf('=');
                if (eq > 0 && eq < t.length() - 1) badShas.add(t.substring(eq + 1).trim().toLowerCase(Locale.ROOT));
                else if (t.matches("[0-9a-fA-F]{64}")) badShas.add(t.toLowerCase(Locale.ROOT));
            }
        } catch (IOException e) {
            bootLog("failed reading boot lock for rollback: " + e.getMessage());
        }
        for (String sha : badShas) addBlocklist(c, sha, "crashed before frame 30 (boot lock persisted)");
        if (!lock.delete()) bootLog("warning: could not delete stale boot lock " + lock);
        bootLog("auto-rollback triggered: blocklisted " + badShas + "; falling back to previous/bundled binary");
    }

    private static Set<String> readBlocklist(Context c) {
        Set<String> out = new HashSet<>();
        File f = blocklistFile(c);
        if (!f.isFile()) return out;
        try {
            for (String line : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                String s = line.trim().toLowerCase(Locale.ROOT);
                if (s.isEmpty() || s.startsWith("#")) continue;
                String[] parts = s.split("\\s+");
                if (parts.length > 0 && parts[0].length() == 64) out.add(parts[0]);
            }
        } catch (IOException ignored) {}
        return out;
    }

    private static void addBlocklist(Context c, String sha, String reason) {
        if (sha == null || sha.length() != 64 || !isGameProcess()) return;
        try {
            File dir = binDir(c);
            if (!dir.isDirectory()) dir.mkdirs();
            try (FileWriter fw = new FileWriter(blocklistFile(c), true)) {
                fw.write(sha.toLowerCase(Locale.ROOT) + " # " + reason + "\n");
            }
        } catch (IOException ignored) {}
        bootLog("blocklisted sha256=" + sha + ": " + reason);
    }

    private static void writeLock(Context c) {
        if (!isGameProcess() || (activeNativeSha == null && activeDriverSha == null)) return;
        try {
            File dir = binDir(c);
            if (!dir.isDirectory()) dir.mkdirs();
            StringBuilder sb = new StringBuilder();
            if (activeNativeSha != null) sb.append("native=").append(activeNativeSha).append('\n');
            if (activeDriverSha != null) sb.append("driver=").append(activeDriverSha).append('\n');
            File tmp = new File(dir, "boot_in_progress.lock.tmp");
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(sb.toString().getBytes(StandardCharsets.UTF_8));
                fos.flush();
                fos.getFD().sync();
            }
            if (!tmp.renameTo(lockFile(c))) throw new IOException("rename failed");
        } catch (IOException e) {
            bootLog("failed writing boot lock: " + e.getMessage());
        }
    }

    static String sha256(File f) throws IOException {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            try (FileInputStream fis = new FileInputStream(f)) {
                byte[] buf = new byte[65536];
                int n;
                while ((n = fis.read(buf)) > 0) md.update(buf, 0, n);
            }
            byte[] d = md.digest();
            StringBuilder sb = new StringBuilder(64);
            for (byte b : d) sb.append(String.format(Locale.ROOT, "%02x", b & 0xff));
            return sb.toString();
        } catch (java.security.NoSuchAlgorithmException e) {
            throw new IOException("SHA-256 unavailable", e);
        }
    }

    /** Atomically stage src -> dstDir/dstName with fsync, chmod 0444 (Android 16 DCL/W^X safe), and rename. */
    private static File atomicStageReadOnly(File src, File dstDir, String dstName) throws IOException {
        if (!dstDir.isDirectory() && !dstDir.mkdirs()) throw new IOException("mkdirs failed: " + dstDir);
        File dst = new File(dstDir, dstName);
        File tmp = new File(dstDir, dstName + ".tmp");
        try (FileInputStream in = new FileInputStream(src);
             FileOutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            out.flush();
            out.getFD().sync();
        }
        try {
            Os.chmod(tmp.getAbsolutePath(), 0444);
        } catch (ErrnoException e) {
            tmp.delete();
            throw new IOException("chmod 0444 failed: " + e.getMessage(), e);
        }
        if (dst.exists()) {
            // Allow replacing read-only file on atomic rename (unlink old is controlled by dir write bit).
            try { Os.chmod(dst.getAbsolutePath(), 0644); } catch (ErrnoException ignored) {}
        }
        if (!tmp.renameTo(dst)) {
            tmp.delete();
            throw new IOException("atomic rename failed: " + tmp + " -> " + dst);
        }
        return dst;
    }

    /** Verify ELF64 AArch64, 16 KB PT_LOAD alignment, and optional exported symbol presence before System.load(). */
    static String verifyElf16k(File so, String requiredSymbol) {
        try (RandomAccessFile raf = new RandomAccessFile(so, "r")) {
            byte[] ehdr = new byte[64];
            raf.readFully(ehdr);
            if (ehdr[0] != 0x7f || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F') return "not an ELF file";
            if (ehdr[4] != 2) return "not ELF64";
            if (ehdr[5] != 1) return "not little-endian ELF";
            ByteBuffer bb = ByteBuffer.wrap(ehdr).order(ByteOrder.LITTLE_ENDIAN);
            int eMachine = bb.getShort(18) & 0xffff;
            if (eMachine != 183) return "not AArch64 (e_machine=" + eMachine + ")";
            long ePhoff = bb.getLong(32);
            long eShoff = bb.getLong(40);
            int ePhentsize = bb.getShort(54) & 0xffff;
            int ePhnum = bb.getShort(56) & 0xffff;
            int eShentsize = bb.getShort(58) & 0xffff;
            int eShnum = bb.getShort(60) & 0xffff;
            if (ePhentsize < 56 || ePhnum <= 0) return "invalid program headers";
            for (int i = 0; i < ePhnum; i++) {
                byte[] ph = new byte[56];
                raf.seek(ePhoff + (long) i * ePhentsize);
                raf.readFully(ph);
                ByteBuffer pb = ByteBuffer.wrap(ph).order(ByteOrder.LITTLE_ENDIAN);
                int pType = pb.getInt(0);
                if (pType != 1) continue; // PT_LOAD
                long pOffset = pb.getLong(8);
                long pVaddr = pb.getLong(16);
                long pAlign = pb.getLong(48);
                if (pAlign < PAGE_16K || (pAlign % PAGE_16K) != 0)
                    return "PT_LOAD[" + i + "] p_align=0x" + Long.toHexString(pAlign) + " not 16 KB aligned";
                if ((pOffset % PAGE_16K) != (pVaddr % PAGE_16K))
                    return "PT_LOAD[" + i + "] offset/vaddr misaligned mod 16 KB";
            }
            if (requiredSymbol != null && !requiredSymbol.isEmpty()) {
                if (eShentsize < 64 || eShnum <= 0) return "missing section headers for symbol check";
                boolean foundSym = false;
                for (int i = 0; i < eShnum && !foundSym; i++) {
                    byte[] sh = new byte[64];
                    raf.seek(eShoff + (long) i * eShentsize);
                    raf.readFully(sh);
                    ByteBuffer sb = ByteBuffer.wrap(sh).order(ByteOrder.LITTLE_ENDIAN);
                    int shType = sb.getInt(4);
                    if (shType != 11) continue; // SHT_DYNSYM
                    long symOff = sb.getLong(24);
                    long symSize = sb.getLong(32);
                    int strIdx = sb.getInt(40);
                    long symEnt = sb.getLong(56);
                    if (symEnt < 24 || strIdx < 0 || strIdx >= eShnum) continue;
                    byte[] strSh = new byte[64];
                    raf.seek(eShoff + (long) strIdx * eShentsize);
                    raf.readFully(strSh);
                    ByteBuffer stb = ByteBuffer.wrap(strSh).order(ByteOrder.LITTLE_ENDIAN);
                    long strOff = stb.getLong(24);
                    long strSize = stb.getLong(32);
                    if (strSize <= 0 || strSize > 8 * 1024 * 1024) continue;
                    byte[] dynstr = new byte[(int) strSize];
                    raf.seek(strOff);
                    raf.readFully(dynstr);
                    long count = symSize / symEnt;
                    byte[] sym = new byte[24];
                    for (long s = 0; s < count; s++) {
                        raf.seek(symOff + s * symEnt);
                        raf.readFully(sym);
                        ByteBuffer eb = ByteBuffer.wrap(sym).order(ByteOrder.LITTLE_ENDIAN);
                        int stName = eb.getInt(0);
                        int stShndx = eb.getShort(6) & 0xffff;
                        if (stShndx == 0 || stName <= 0 || stName >= dynstr.length) continue;
                        int end = stName;
                        while (end < dynstr.length && dynstr[end] != 0) end++;
                        if (new String(dynstr, stName, end - stName, StandardCharsets.US_ASCII).equals(requiredSymbol)) {
                            foundSym = true;
                            break;
                        }
                    }
                }
                if (!foundSym) return "missing exported symbol " + requiredSymbol;
            }
            return null;
        } catch (IOException e) {
            return "ELF read error: " + e.getMessage();
        }
    }

    /** Tier 3: load hotfix libnxhost_<host>.so from Download -> app-private hotfix_bin (0444) if valid, else prev/bundled. */
    static void loadHost(String host) {
        Context c = NxApp.app;
        if (c == null) {
            System.loadLibrary("nxhost_" + host);
            System.loadLibrary("nxlaunch_" + host);
            return;
        }
        checkRollback(c);
        String soName = "libnxhost_" + host + ".so";
        File extSo = new File(ROOT, "native/" + soName);
        File extManifest = new File(ROOT, "native/manifest.json");
        File bDir = binDir(c);
        File activeSo = new File(bDir, soName);
        File prevSo = new File(bDir, soName + ".prev");
        Set<String> blocked = readBlocklist(c);
        boolean loadedHotfix = false;

        if (extSo.isFile() && extManifest.isFile()) {
            try {
                JSONObject m = new JSONObject(new String(Files.readAllBytes(extManifest.toPath()), StandardCharsets.UTF_8));
                String expected = m.optString("sha256", "").trim().toLowerCase(Locale.ROOT);
                String actual = sha256(extSo);
                if (expected.length() == 64 && !expected.equals(actual)) {
                    bootLog("Tier 3 rejected: SHA-256 mismatch for " + soName + " (expected " + expected + ", got " + actual + ")");
                } else if (blocked.contains(actual)) {
                    bootLog("Tier 3 skipped: " + soName + " sha256=" + actual + " is blocklisted");
                } else {
                    String err = verifyElf16k(extSo, ABI_SYMBOL);
                    if (err != null) {
                        bootLog("Tier 3 rejected: " + soName + " failed verification: " + err);
                        addBlocklist(c, actual, err);
                    } else {
                        String curSha = activeSo.isFile() ? sha256(activeSo) : "";
                        if (!actual.equals(curSha)) {
                            if (activeSo.isFile() && !blocked.contains(curSha)) {
                                atomicStageReadOnly(activeSo, bDir, soName + ".prev");
                            }
                            atomicStageReadOnly(extSo, bDir, soName);
                            bootLog("Tier 3 staged " + soName + " sha256=" + actual + " (0444)");
                        }
                        activeNativeSha = actual;
                        if (gameBoot) writeLock(c);
                        System.load(activeSo.getAbsolutePath());
                        loadedHotfix = true;
                        bootLog("Tier 3 loaded hotfix " + soName + " sha256=" + actual);
                    }
                }
            } catch (Throwable t) {
                bootLog("Tier 3 load failed (" + t.getClass().getSimpleName() + ": " + t.getMessage() + "); falling back");
                if (activeNativeSha != null) addBlocklist(c, activeNativeSha, "load error: " + t.getMessage());
                activeNativeSha = null;
                if (isGameProcess()) lockFile(c).delete();
            }
        }

        if (!loadedHotfix && prevSo.isFile()) {
            try {
                String pSha = sha256(prevSo);
                if (!blocked.contains(pSha) && verifyElf16k(prevSo, ABI_SYMBOL) == null) {
                    activeNativeSha = pSha;
                    if (gameBoot) writeLock(c);
                    System.load(prevSo.getAbsolutePath());
                    loadedHotfix = true;
                    bootLog("Tier 3 loaded previous known-good " + prevSo.getName() + " sha256=" + pSha);
                }
            } catch (Throwable t) {
                bootLog("Tier 3 previous fallback failed: " + t.getMessage());
                activeNativeSha = null;
                if (isGameProcess()) lockFile(c).delete();
            }
        }

        if (!loadedHotfix) {
            System.loadLibrary("nxhost_" + host);
        }
        System.loadLibrary("nxlaunch_" + host);
    }

    /** Tier 2: stage drivers/Turnip_hotfix/libvulkan_freedreno.so + meta.json into app-private gpu_drivers/Turnip_hotfix/. */
    static String stageDriverIfPresent(Context c) {
        if (c == null) return null;
        checkRollback(c);
        File extDir = new File(ROOT, "drivers/" + DRIVER_NAME);
        File extSo = new File(extDir, "libvulkan_freedreno.so");
        File extMeta = new File(extDir, "meta.json");
        if (!extSo.isFile() || !extMeta.isFile()) return null;
        try {
            String metaText = new String(Files.readAllBytes(extMeta.toPath()), StandardCharsets.UTF_8);
            JSONObject meta = new JSONObject(metaText);
            String expected = meta.optString("sha256", "").trim().toLowerCase(Locale.ROOT);
            String actual = sha256(extSo);
            if (expected.length() == 64 && !expected.equals(actual)) {
                bootLog("Tier 2 rejected: Turnip_hotfix SHA-256 mismatch (expected " + expected + ", got " + actual + ")");
                return null;
            }
            if (readBlocklist(c).contains(actual)) {
                bootLog("Tier 2 skipped: Turnip_hotfix sha256=" + actual + " is blocklisted");
                return null;
            }
            String elfErr = verifyElf16k(extSo, null);
            if (elfErr != null) {
                bootLog("Tier 2 rejected: Turnip_hotfix failed ELF check: " + elfErr);
                addBlocklist(c, actual, elfErr);
                return null;
            }
            File dstDir = driverStageDir(c);
            File dstSo = new File(dstDir, "libvulkan_freedreno.so");
            String curSha = dstSo.isFile() ? sha256(dstSo) : "";
            if (!actual.equals(curSha)) {
                atomicStageReadOnly(extSo, dstDir, "libvulkan_freedreno.so");
                atomicStageReadOnly(extMeta, dstDir, "meta.json");
                bootLog("Tier 2 staged Turnip_hotfix sha256=" + actual + " (0444)");
            }
            activeDriverSha = actual;
            if (gameBoot) writeLock(c);
            return dstDir.getAbsolutePath();
        } catch (Exception e) {
            bootLog("Tier 2 error: " + e.getMessage());
            return null;
        }
    }

    /** Tier 1: parse /storage/emulated/0/Download/asterwake_hotfix/hotfix.env (highest precedence). */
    static List<String> readTier1Env() {
        List<String> out = new ArrayList<>();
        File f = new File(ROOT, "hotfix.env");
        if (!f.isFile()) return out;
        try (BufferedReader br = new BufferedReader(new FileReader(f))) {
            String line;
            while ((line = br.readLine()) != null) {
                String t = line.trim();
                if (t.isEmpty() || t.startsWith("#")) continue;
                int eq = t.indexOf('=');
                if (eq > 0) out.add(t);
            }
            if (!out.isEmpty()) bootLog("Tier 1 loaded " + out.size() + " override(s) from hotfix.env");
        } catch (IOException | SecurityException e) {
            bootLog("Tier 1 read error: " + e.getMessage());
        }
        return out;
    }

    /** Tier 4: pack_overlay/<titleId>/ (optional AOT SPIR-V packs / shader TSVs). */
    static File packOverlayDir(String titleId) {
        File d = new File(ROOT, "pack_overlay/" + titleId);
        return d.isDirectory() ? d : null;
    }

    /** Tier 5: prepend romfs_overlay/ as highest-priority layer in DM_ROMFS_OVERLAY (hle_fs.c matches left-to-right). */
    static void prependRomfsOverlay(List<String> env) {
        File d = new File(ROOT, "romfs_overlay");
        String[] contents = d.isDirectory() ? d.list() : null;
        if (contents == null || contents.length == 0) return;
        String key = "DM_ROMFS_OVERLAY=";
        String path = d.getAbsolutePath();
        for (int i = env.size() - 1; i >= 0; i--) {
            if (env.get(i).startsWith(key)) {
                String cur = env.get(i).substring(key.length());
                env.set(i, key + (cur.isEmpty() ? path : path + ":" + cur));
                bootLog("Tier 5 prepended romfs_overlay: " + path);
                return;
            }
        }
        env.add(key + path);
        bootLog("Tier 5 added romfs_overlay: " + path);
    }

    /** Ensure lock path env is passed to native layer for Frame-30 clear, and write boot lock only for actual GameActivity launches. */
    static void addLockEnv(Context c, List<String> env) {
        if (c == null) return;
        gameBoot = true;
        writeLock(c);
        env.add("DM_HOTFIX_LOCK=" + lockFile(c).getAbsolutePath());
    }
}
