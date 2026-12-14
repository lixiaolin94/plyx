package org.plyx.runtime;

import android.app.NativeActivity;
import android.content.pm.PackageInfo;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.LocaleList;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.WindowManager;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Thin NativeActivity wrapper for PLyx (org.plyx.runtime — Bionic OpenXR Host).
 * Extracts bundled open-source assets/guest_runtime.zip whenever the installed APK
 * timestamp changes (Valve proprietary binaries are never bundled; run_plyx.sh stages
 * them from the user's own /sdcard/PLyx/game/ on first launch), renders the pure-black
 * bilingual breathing loading HUD, then hands execution to libpico_xr_host.so.
 */
public class PicoHostActivity extends NativeActivity {
    private static final String TAG = "PicoHostActivity";
    private static final String RUNTIME_ZIP = "guest_runtime.zip";
    private static final String BOOT_STAGE_FILE = "boot_stage.txt";
    private static final String SYSTEM_LANG_FILE = "system_lang";

    private static final int HUD_WIDTH = 1024;
    private static final int HUD_HEIGHT = 512;
    private static final long HUD_BREATH_PERIOD_MS = 2400L;

    private static Locale currentSystemLocale() {
        try {
            Resources sysRes = Resources.getSystem();
            if (sysRes != null && sysRes.getConfiguration() != null) {
                LocaleList locales = sysRes.getConfiguration().getLocales();
                if (locales != null && !locales.isEmpty()) {
                    Locale first = locales.get(0);
                    if (first != null) {
                        return first;
                    }
                }
            }
        } catch (Throwable ignored) {
            // Fall through to Locale.getDefault()
        }
        Locale def = Locale.getDefault();
        return (def != null) ? def : Locale.US;
    }

    public static boolean isChineseLocale(Locale locale) {
        if (locale == null) {
            return false;
        }
        String lang = locale.getLanguage();
        return lang != null && lang.toLowerCase(Locale.ROOT).startsWith("zh");
    }

    public static boolean isChineseSystemLocale() {
        return isChineseLocale(currentSystemLocale());
    }

    public static String detectHlvrLanguageTag(Locale locale) {
        if (!isChineseLocale(locale)) {
            return "english";
        }
        String script = locale.getScript();
        String country = locale.getCountry();
        String tag = locale.toLanguageTag();
        if ("Hant".equalsIgnoreCase(script)
                || "TW".equalsIgnoreCase(country)
                || "HK".equalsIgnoreCase(country)
                || "MO".equalsIgnoreCase(country)
                || (tag != null && tag.toLowerCase(Locale.ROOT).contains("hant"))) {
            return "tchinese";
        }
        return "schinese";
    }

    public static String detectHlvrLanguageTag() {
        return detectHlvrLanguageTag(currentSystemLocale());
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        boolean zh = isChineseSystemLocale();
        writeFileAtomic(SYSTEM_LANG_FILE, detectHlvrLanguageTag() + "\n");
        writeBootStage(zh ? "正在准备运行时..." : "Preparing runtime...");
        String apkStamp = getApkUpdateStamp();
        boolean runtimeOk = extractAssetZipIfNeeded(
                RUNTIME_ZIP, new File(getFilesDir(), "guest_runtime"),
                ".runtime_stamp_" + apkStamp);
        if (runtimeOk) {
            writeBootStage(zh ? "正在进入游戏..." : "Entering game...");
        }
        // Do NOT call requestPermissions() here: a modal permission dialog steals
        // VR window focus and keeps Pico XRRuntime stuck in XR_SESSION_STATE_IDLE.
        // Pre-grant com.picovr.permission.EYE_TRACKING & storage via adb shell pm grant.
        super.onCreate(savedInstanceState);
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        // Swallow Android Back so PICO OS 6 right-B / left-Y back mapping never exits HL:A.
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event != null && event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    private void writeFileAtomic(String fileName, String content) {
        File tmp = new File(getFilesDir(), fileName + ".tmp");
        File dst = new File(getFilesDir(), fileName);
        try {
            File dir = getFilesDir();
            if (dir != null && !dir.exists()) {
                dir.mkdirs();
            }
            byte[] bytes = content.getBytes(StandardCharsets.UTF_8);
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(bytes);
            }
            if (!tmp.renameTo(dst)) {
                try (FileOutputStream fos = new FileOutputStream(dst)) {
                    fos.write(bytes);
                }
                tmp.delete();
            }
        } catch (Exception e) {
            Log.w(TAG, "writeFileAtomic(" + fileName + ") failed: " + e.getMessage());
        }
    }

    private void writeBootStage(String stageLine) {
        writeFileAtomic(BOOT_STAGE_FILE, stageLine + "\n");
    }

    private static float centeredBaselineY(float centerY, Paint paint) {
        Paint.FontMetrics fm = paint.getFontMetrics();
        return centerY - (fm.ascent + fm.descent) * 0.5f;
    }

    /**
     * Calm 2.4s cosine ease-in-out opacity breathing curve for status text ONLY.
     * Starts at 1.0 (alpha=255), smoothly breathes down to 0.34 (alpha=87), and returns to 1.0.
     */
    static int breathingTextAlpha(long nowMs) {
        long wrapped = nowMs % HUD_BREATH_PERIOD_MS;
        if (wrapped < 0L) {
            wrapped += HUD_BREATH_PERIOD_MS;
        }
        double phase = (wrapped / (double) HUD_BREATH_PERIOD_MS) * (2.0 * Math.PI);
        double t = 0.5 + 0.5 * Math.cos(phase);
        double alpha = 0.34 + 0.66 * t;
        return Math.max(85, Math.min(255, (int) Math.round(alpha * 255.0)));
    }

    private static void drawFittedText(Canvas canvas, String text, float x, float y,
                                       float maxWidth, Paint paint) {
        float origSize = paint.getTextSize();
        float width = paint.measureText(text);
        if (width > maxWidth && width > 1.0f) {
            paint.setTextSize(origSize * (maxWidth / width));
        }
        canvas.drawText(text, x, y, paint);
        paint.setTextSize(origSize);
    }

    private static byte[] bitmapToRgba(Bitmap bmp, int w, int h) {
        int[] pixels = new int[w * h];
        bmp.getPixels(pixels, 0, w, 0, 0, w, h);
        bmp.recycle();

        byte[] rgba = new byte[w * h * 4];
        for (int i = 0, j = 0; i < pixels.length; i++, j += 4) {
            int p = pixels[i];
            rgba[j]     = (byte) ((p >> 16) & 0xFF); // R
            rgba[j + 1] = (byte) ((p >> 8) & 0xFF);  // G
            rgba[j + 2] = (byte) (p & 0xFF);         // B
            rgba[j + 3] = (byte) ((p >>> 24) & 0xFF);// A
        }
        return rgba;
    }

    /**
     * Render a minimal 1024x512 unpremultiplied RGBA8 boot HUD on a transparent canvas
     * (pure-black projection backdrop) for OpenXR XrCompositionLayerQuad upload.
     * Preserves JNI signature (Ljava/lang/String;II)[B.
     */
    public static byte[] renderBootHudRgba(String stageLine, int progressPct, int elapsedSec) {
        return renderBootHudRgbaAt(stageLine, progressPct, elapsedSec, SystemClock.uptimeMillis());
    }

    static byte[] renderBootHudRgbaAt(String stageLine, int progressPct, int elapsedSec, long nowMs) {
        final int w = HUD_WIDTH;
        final int h = HUD_HEIGHT;
        final boolean zh = isChineseSystemLocale();
        final boolean isError = stageLine != null
                && (stageLine.startsWith("ERR:")
                    || stageLine.contains("FATAL")
                    || stageLine.contains("错误")
                    || stageLine.contains("失败"));

        Bitmap bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bmp);
        canvas.drawColor(Color.TRANSPARENT);

        if (isError) {
            Paint errTitle = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            errTitle.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            errTitle.setTextSize(40f);
            errTitle.setColor(0xFFFFFFFF);
            errTitle.setTextAlign(Paint.Align.CENTER);
            float titleY = centeredBaselineY(h * 0.5f - 24f, errTitle);
            drawFittedText(canvas,
                           zh ? "启动遇到问题" : "Startup error",
                           w * 0.5f, titleY, w - 96f, errTitle);

            Paint errDetail = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            errDetail.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            errDetail.setTextSize(26f);
            errDetail.setColor(0xFF9CA3AF);
            errDetail.setTextAlign(Paint.Align.CENTER);
            float detailY = centeredBaselineY(h * 0.5f + 34f, errDetail);
            drawFittedText(canvas, stageLine, w * 0.5f, detailY, w - 96f, errDetail);
        } else {
            Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            textPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            textPaint.setTextSize(44f);
            textPaint.setColor(0xFFFFFFFF);
            textPaint.setAlpha(breathingTextAlpha(nowMs));
            textPaint.setTextAlign(Paint.Align.CENTER);
            float cy = centeredBaselineY(h * 0.5f, textPaint);
            drawFittedText(canvas,
                           zh ? "正在进入游戏…" : "Entering game…",
                           w * 0.5f, cy, w - 96f, textPaint);
        }

        return bitmapToRgba(bmp, w, h);
    }

    /**
     * Render a minimal 1024x512 unpremultiplied RGBA8 VR loading transition HUD on a
     * transparent canvas for world-locked XrCompositionLayerQuad presentation.
     * Preserves JNI signature (Ljava/lang/String;Ljava/lang/String;I)[B.
     */
    public static byte[] renderLoadingHudRgba(String titleLine, String subtitleLine, int elapsedSec) {
        return renderLoadingHudRgbaAt(titleLine, subtitleLine, elapsedSec, SystemClock.uptimeMillis());
    }

    static byte[] renderLoadingHudRgbaAt(String titleLine, String subtitleLine, int elapsedSec, long nowMs) {
        final int w = HUD_WIDTH;
        final int h = HUD_HEIGHT;
        final boolean zh = isChineseSystemLocale();
        final boolean isStallWarning = (elapsedSec >= 20)
                && (titleLine != null && (titleLine.contains("超时") || titleLine.contains("STALL")));

        Bitmap bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        Canvas canvas = new Canvas(bmp);
        canvas.drawColor(Color.TRANSPARENT);

        if (isStallWarning) {
            Paint line1 = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            line1.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            line1.setTextSize(40f);
            line1.setColor(0xFFFFFFFF);
            line1.setAlpha(breathingTextAlpha(nowMs));
            line1.setTextAlign(Paint.Align.CENTER);
            float y1 = centeredBaselineY(h * 0.5f - 24f, line1);
            drawFittedText(canvas,
                           zh ? "加载较慢，请稍候…" : "Still loading, please wait…",
                           w * 0.5f, y1, w - 96f, line1);

            Paint line2 = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            line2.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            line2.setTextSize(26f);
            line2.setColor(0xFF9CA3AF);
            line2.setTextAlign(Paint.Align.CENTER);
            float y2 = centeredBaselineY(h * 0.5f + 34f, line2);
            drawFittedText(canvas,
                           zh ? "若长时间未响应，可长按 Home 键返回重试"
                              : "Hold Home button to return and retry if stuck",
                           w * 0.5f, y2, w - 96f, line2);
        } else {
            Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            textPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            textPaint.setTextSize(44f);
            textPaint.setColor(0xFFFFFFFF);
            textPaint.setAlpha(breathingTextAlpha(nowMs));
            textPaint.setTextAlign(Paint.Align.CENTER);
            float cy = centeredBaselineY(h * 0.5f, textPaint);
            drawFittedText(canvas,
                           zh ? "加载中…" : "Loading…",
                           w * 0.5f, cy, w - 96f, textPaint);
        }

        return bitmapToRgba(bmp, w, h);
    }

    private String getApkUpdateStamp() {
        try {
            PackageInfo pi = getPackageManager().getPackageInfo(getPackageName(), 0);
            return pi.versionCode + "_" + pi.lastUpdateTime;
        } catch (Exception e) {
            return "v9";
        }
    }

    private static void deleteRecursively(File f) {
        if (f == null || !f.exists()) {
            return;
        }
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (File c : children) {
                    deleteRecursively(c);
                }
            }
        }
        f.delete();
    }

    /**
     * Atomically stage & swap assets/guest_runtime.zip into outDir:
     *   1. Fast-path returns true only when stamp + core extracted files are non-empty.
     *   2. Extracts completely into outDir.new with FileDescriptor.sync() on every file & stamp.
     *   3. Swaps outDir -> outDir.old, outDir.new -> outDir (rolling back on rename failure),
     *      then deletes outDir.old so stale files/stamps from older APKs never linger.
     *   4. On failure, records ERR: in boot_stage.txt instead of silently continuing.
     */
    private boolean extractAssetZipIfNeeded(String assetName, File outDir, String stampName) {
        File stamp = new File(outDir, stampName);
        File keyScript = new File(outDir, "run_plyx.sh");
        File keyVrClient = new File(outDir, "xrizer/bin/linuxarm64/vrclient.so");
        if (stamp.exists() && keyScript.length() > 0 && keyVrClient.length() > 0) {
            return true;
        }

        File parentDir = outDir.getParentFile();
        if (parentDir == null) {
            writeBootStage("ERR: Invalid runtime storage path");
            return false;
        }
        if (!parentDir.exists() && !parentDir.mkdirs()) {
            Log.e(TAG, "Could not create parent dir " + parentDir);
            writeBootStage("ERR: Cannot create app storage directory");
            return false;
        }

        File stageDir = new File(parentDir, outDir.getName() + ".new");
        File backupDir = new File(parentDir, outDir.getName() + ".old");
        deleteRecursively(stageDir);
        deleteRecursively(backupDir);

        try (InputStream raw = getAssets().open(assetName);
             ZipInputStream zis = new ZipInputStream(new BufferedInputStream(raw))) {
            if (!stageDir.mkdirs()) {
                throw new IOException("Could not create staging dir " + stageDir);
            }
            String canonicalRoot = stageDir.getCanonicalPath() + File.separator;
            byte[] buf = new byte[65536];
            ZipEntry entry;
            int count = 0;
            while ((entry = zis.getNextEntry()) != null) {
                File dst = new File(stageDir, entry.getName());
                if (!dst.getCanonicalPath().startsWith(canonicalRoot)) {
                    throw new IOException("Zip traversal blocked: " + entry.getName());
                }
                if (entry.isDirectory()) {
                    if (!dst.exists() && !dst.mkdirs()) {
                        throw new IOException("Could not mkdir " + dst);
                    }
                } else {
                    File parent = dst.getParentFile();
                    if (parent != null && !parent.exists() && !parent.mkdirs()) {
                        throw new IOException("Could not mkdir " + parent);
                    }
                    try (FileOutputStream fos = new FileOutputStream(dst)) {
                        int n;
                        while ((n = zis.read(buf)) > 0) {
                            fos.write(buf, 0, n);
                        }
                        fos.flush();
                        fos.getFD().sync();
                    }
                    if (dst.getName().contains(".so") || dst.getName().endsWith(".sh")) {
                        dst.setExecutable(true, false);
                    }
                    count++;
                }
                zis.closeEntry();
            }
            if (count == 0) {
                throw new IOException("Empty runtime archive " + assetName);
            }
            File stageStamp = new File(stageDir, stampName);
            try (FileOutputStream fos = new FileOutputStream(stageStamp)) {
                fos.write((stampName + "\n").getBytes(StandardCharsets.UTF_8));
                fos.flush();
                fos.getFD().sync();
            }

            boolean hadOld = outDir.exists();
            if (hadOld && !outDir.renameTo(backupDir)) {
                throw new IOException("Could not move previous runtime dir to backup");
            }
            if (!stageDir.renameTo(outDir)) {
                if (hadOld) {
                    backupDir.renameTo(outDir);
                }
                throw new IOException("Could not commit staged runtime dir");
            }
            deleteRecursively(backupDir);
            Log.i(TAG, "Atomically extracted " + count + " files from " + assetName + " to " + outDir);
            return true;
        } catch (Exception e) {
            deleteRecursively(stageDir);
            Log.e(TAG, "Failed extracting " + assetName + ": " + e.getMessage(), e);
            writeBootStage("ERR: Failed extracting runtime (" + e.getClass().getSimpleName() + ")");
            return false;
        }
    }
}
