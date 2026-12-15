package org.plyx.runtime;

import android.Manifest;
import android.app.NativeActivity;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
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
import java.util.ArrayList;
import java.util.List;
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
    private static final String STORAGE_PERM_FILE = "storage_perm";

    private static final int HUD_WIDTH = 1024;
    private static final int HUD_HEIGHT = 512;
    private static final long HUD_BREATH_PERIOD_MS = 2400L;

    /* PLyx Draft 2 lockup tokens (Half-Life: Alyx typography + inverted-lambda rust-orange 'y') */
    private static final String EYEBROW_TITLE = "HALF-LIFE: ALYX FOR PICO SPACE PRO";
    private static final int COLOR_WORDMARK = 0xFFF2EFEA;
    private static final int COLOR_RUST_Y = 0xFFD25222;
    private static final int COLOR_EYEBROW = 0xFFC8C3BC;
    private static final int COLOR_EYEBROW_MUTED = 0xFF9E9992;
    private static final int COLOR_TEXT_BODY = 0xFFB8B3AC;
    private static final int COLOR_TEXT_MUTED = 0xFF7A756F;

    /* Exact silhouette vertices of PLyx app icon's lambda (bbox x:218..789, y:197..795).
     * Vertically inverted -> sculptural lowercase 'y' with matching geometric stroke weight. */
    private static final float[][] LAMBDA_UPRIGHT = {
        {337f, 197f},
        {498f, 197f},
        {683f, 682f},
        {757f, 654f},
        {789f, 738f},
        {615f, 795f},
        {495f, 480f},
        {325f, 766f},
        {218f, 766f},
        {456f, 376f},
        {428f, 286f},
        {337f, 286f},
    };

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

    private boolean hasStoragePermission() {
        boolean hasAllFiles = false;
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                hasAllFiles = Environment.isExternalStorageManager();
            } catch (Throwable ignored) {
                hasAllFiles = false;
            }
        }
        boolean hasRead = checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
        boolean hasWrite = checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
        return hasAllFiles || (hasRead && hasWrite);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        boolean zh = isChineseSystemLocale();
        boolean storageOk = hasStoragePermission();
        writeFileAtomic(SYSTEM_LANG_FILE, detectHlvrLanguageTag() + "\n");
        writeFileAtomic(STORAGE_PERM_FILE, storageOk ? "1\n" : "0\n");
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

    static final class ErrorCopy {
        final String code;
        final String title;
        final String[] lines;

        ErrorCopy(String code, String title, String[] lines) {
            this.code = code;
            this.title = title;
            this.lines = lines;
        }
    }

    static ErrorCopy resolveErrorCopy(String stageLine, boolean zh) {
        String raw = (stageLine == null) ? "" : stageLine.trim();
        String code = "UNKNOWN";
        String detail = "";
        if (raw.startsWith("ERR:")) {
            String rest = raw.substring(4).trim();
            int bar = rest.indexOf('|');
            String head = (bar >= 0) ? rest.substring(0, bar).trim() : rest;
            detail = (bar >= 0) ? rest.substring(bar + 1).trim() : "";
            if (!head.isEmpty() && !head.contains(" ")) {
                code = head;
            } else {
                detail = rest;
            }
        } else {
            detail = raw;
        }

        switch (code) {
            case "NO_STORAGE_PERMISSION":
                return zh
                        ? new ErrorCopy(code, "未授予外部存储权限", new String[]{
                                "PLyx 需要访问 /sdcard/PLyx/game 中的正版游戏文件。",
                                "请通过电脑 ADB 执行权限命令（pm grant 与 appops），",
                                "或在头显应用权限中开启「所有文件访问」后重新打开。"
                          })
                        : new ErrorCopy(code, "Storage permission required", new String[]{
                                "PLyx needs storage access to read /sdcard/PLyx/game.",
                                "Run the ADB pm grant & appops commands from README,",
                                "or enable All Files Access in Settings, then relaunch."
                          });
            case "MISSING_GAME_DIR":
                return zh
                        ? new ErrorCopy(code, "未找到游戏资源目录", new String[]{
                                "未检测到 /sdcard/PLyx/game/core 或 hlvr 目录。",
                                "请将你自己的 Steam 正版 ARM64 游戏 game 目录",
                                "完整推送至 /sdcard/PLyx/game/ 后重新打开。"
                          })
                        : new ErrorCopy(code, "Game assets not found", new String[]{
                                "Could not find /sdcard/PLyx/game/{core,hlvr}.",
                                "Push your Steam ARM64 Half-Life: Alyx game folder",
                                "to /sdcard/PLyx/game/ and relaunch PLyx."
                          });
            case "INCOMPLETE_GAME_ASSETS":
                return zh
                        ? new ErrorCopy(code, "游戏核心资源不完整", new String[]{
                                "缺少 gameinfo.gi 或 pak01_dir.vpk（Depot 546561）。",
                                "请确认约 68 GB 游戏资源已完整下载并传输至",
                                "/sdcard/PLyx/game/ 后重新启动。"
                          })
                        : new ErrorCopy(code, "Incomplete game assets", new String[]{
                                "Missing gameinfo.gi or pak01_dir.vpk (Depot 546561).",
                                "Verify your Steam asset transfer completed cleanly",
                                "under /sdcard/PLyx/game/ and relaunch."
                          });
            case "MISSING_ARM64_BINARIES":
                return zh
                        ? new ErrorCopy(code, "缺少 ARM64 引擎运行库", new String[]{
                                "未找到 bin/linuxsteamrtarm64/hlvr 或核心 .so 库。",
                                "请确认已下载 Steam ARM64 Depot 546564，并将完整",
                                "bin 与 hlvr/bin 目录推送到 /sdcard/PLyx/game/。"
                          })
                        : new ErrorCopy(code, "Missing ARM64 engine binaries", new String[]{
                                "Missing bin/linuxsteamrtarm64/hlvr or engine .so files.",
                                "Download Steam ARM64 Depot 546564 and push both",
                                "bin/ and hlvr/bin/ into /sdcard/PLyx/game/."
                          });
            case "SYNC_FAILED":
                return zh
                        ? new ErrorCopy(code, "同步游戏运行库失败", new String[]{
                                "复制 ARM64 运行库到应用私有目录时出错。",
                                "请检查头显剩余存储空间（建议 ≥ 1 GB）及读写权限，",
                                "清理空间后重新启动 PLyx。"
                          })
                        : new ErrorCopy(code, "Failed syncing engine binaries", new String[]{
                                "Could not stage ARM64 binaries into app storage.",
                                "Check free headset storage (>= 1 GB) and file",
                                "permissions, then relaunch PLyx."
                          });
            case "SAVE_MOUNT_FAILED":
                return zh
                        ? new ErrorCopy(code, "存档目录挂载失败", new String[]{
                                "无法访问或写入 /sdcard/PLyx/game/hlvr/save。",
                                "请检查存储权限与剩余空间后重新启动",
                                "（您的已有存档安全保留，不会被删除）。"
                          })
                        : new ErrorCopy(code, "Save directory mount failed", new String[]{
                                "Cannot access /sdcard/PLyx/game/hlvr/save.",
                                "Check storage permissions and free space, then",
                                "relaunch (existing saves remain untouched)."
                          });
            case "RUNTIME_CORRUPT":
                return zh
                        ? new ErrorCopy(code, "内置运行时组件异常", new String[]{
                                "PLyx 运行时文件解压失败或不完整" + (detail.isEmpty() ? "。" : "（" + detail + "）。"),
                                "请检查剩余空间并重新安装 PLyx APK 后再次启动。"
                          })
                        : new ErrorCopy(code, "Runtime files incomplete", new String[]{
                                "Bundled PLyx runtime failed to load" + (detail.isEmpty() ? "." : " (" + detail + ")."),
                                "Check free space, reinstall the PLyx APK, and relaunch."
                          });
            case "GUEST_EXITED":
            case "GUEST_CRASHED":
                String tag = detail.isEmpty() ? "" : (zh ? "（" + detail + "）" : " (" + detail + ")");
                return zh
                        ? new ErrorCopy(code, "游戏进程意外退出", new String[]{
                                "Half-Life: Alyx 启动中断或运行异常退出" + tag + "。",
                                "请核对 /sdcard/PLyx/game 资源与权限是否完整，",
                                "然后重新启动尝试。"
                          })
                        : new ErrorCopy(code, "Game process exited unexpectedly", new String[]{
                                "Half-Life: Alyx stopped unexpectedly" + tag + ".",
                                "Verify /sdcard/PLyx/game integrity and permissions,",
                                "then relaunch PLyx."
                          });
            default:
                String fallback = detail.isEmpty()
                        ? (zh ? "请检查游戏资源与存储权限后重试。" : "Check game assets and storage permissions, then retry.")
                        : detail;
                return new ErrorCopy(code, zh ? "启动遇到问题" : "Startup error", new String[]{fallback});
        }
    }

    private static List<String> wrapLines(String[] paragraphs, float maxWidth, Paint paint, int maxLines) {
        List<String> out = new ArrayList<>();
        for (String para : paragraphs) {
            if (out.size() >= maxLines) {
                break;
            }
            if (para == null || para.isEmpty()) {
                continue;
            }
            if (paint.measureText(para) <= maxWidth) {
                out.add(para);
                continue;
            }
            int start = 0;
            int len = para.length();
            while (start < len && out.size() < maxLines) {
                int count = paint.breakText(para, start, len, true, maxWidth, null);
                if (count <= 0) {
                    count = 1;
                }
                int end = start + count;
                if (end < len) {
                    int lastSpace = para.lastIndexOf(' ', end - 1);
                    if (lastSpace > start + count / 2) {
                        end = lastSpace;
                    }
                }
                String piece = para.substring(start, end).trim();
                if (!piece.isEmpty()) {
                    out.add(piece);
                }
                start = end;
                while (start < len && para.charAt(start) == ' ') {
                    start++;
                }
            }
        }
        return out;
    }

    private static void drawTrackedText(Canvas canvas, String text, float cx, float cy,
                                        float textSize, float trackingPx, int color, int alpha) {
        Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        paint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
        paint.setTextSize(textSize);
        paint.setColor(color);
        paint.setAlpha(alpha);
        paint.setTextAlign(Paint.Align.LEFT);

        int len = text.length();
        if (len == 0) {
            return;
        }
        float[] widths = new float[len];
        float total = 0f;
        for (int i = 0; i < len; i++) {
            widths[i] = paint.measureText(text, i, i + 1);
            total += widths[i];
        }
        total += trackingPx * Math.max(0, len - 1);

        float x = cx - total * 0.5f;
        float baseline = centeredBaselineY(cy, paint);
        for (int i = 0; i < len; i++) {
            canvas.drawText(text, i, i + 1, x, baseline, paint);
            x += widths[i] + trackingPx;
        }
    }

    /**
     * Draw custom geometric vector "PLyx" lockup where P, L, x match the exact optical stroke
     * weight of the vertically inverted icon lambda ("y").
     */
    private static void drawPLyxWordmark(Canvas canvas, float cx, float baselineY, float capH) {
        final float yScale = (capH * 1.05f) / 598f;
        final float sw = 93f * yScale;
        final float xH = capH * 0.77f;
        final float topY = baselineY - capH;
        final float xTopY = baselineY - xH;

        final float wP = capH * 0.65f;
        final float wL = capH * 0.54f;
        final float wY = 571f * yScale;
        final float wX = xH * 0.88f;

        final float gPL = capH * 0.125f;
        final float gLY = -capH * 0.015f;
        final float gYX = capH * 0.075f;

        final float totalW = wP + gPL + wL + gLY + wY + gYX + wX;
        float curX = cx - totalW * 0.5f;

        Paint mainPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        mainPaint.setStyle(Paint.Style.FILL);
        mainPaint.setColor(COLOR_WORDMARK);

        Paint yPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        yPaint.setStyle(Paint.Style.FILL);
        yPaint.setColor(COLOR_RUST_Y);

        // --- 'P' ---
        {
            float x0 = curX;
            float bowlH = capH * 0.56f;
            float rOuter = bowlH * 0.5f;
            float rInner = Math.max(2f, rOuter - sw);
            float straightW = Math.max(sw * 0.6f, wP - rOuter);
            float bowlCy = topY + rOuter;

            Path p = new Path();
            p.setFillType(Path.FillType.EVEN_ODD);
            p.moveTo(x0, baselineY);
            p.lineTo(x0, topY);
            p.lineTo(x0 + straightW, topY);
            p.arcTo(new RectF(x0 + straightW - rOuter, bowlCy - rOuter,
                              x0 + straightW + rOuter, bowlCy + rOuter),
                    -90f, 180f, false);
            p.lineTo(x0 + sw, topY + bowlH);
            p.lineTo(x0 + sw, baselineY);
            p.close();

            p.moveTo(x0 + sw, topY + sw);
            p.lineTo(x0 + straightW, topY + sw);
            p.arcTo(new RectF(x0 + straightW - rInner, bowlCy - rInner,
                              x0 + straightW + rInner, bowlCy + rInner),
                    -90f, 180f, false);
            p.lineTo(x0 + sw, topY + bowlH - sw);
            p.close();
            canvas.drawPath(p, mainPaint);
        }
        curX += wP + gPL;

        // --- 'L' ---
        {
            float x0 = curX;
            Path l = new Path();
            l.moveTo(x0, topY);
            l.lineTo(x0 + sw, topY);
            l.lineTo(x0 + sw, baselineY - sw);
            l.lineTo(x0 + wL, baselineY - sw);
            l.lineTo(x0 + wL, baselineY);
            l.lineTo(x0, baselineY);
            l.close();
            canvas.drawPath(l, mainPaint);
        }
        curX += wL + gLY;

        // --- Inverted-lambda 'y' ---
        {
            float yOriginY = xTopY - 29f * yScale;
            Path yPath = new Path();
            for (int i = 0; i < LAMBDA_UPRIGHT.length; i++) {
                float nx = curX + (LAMBDA_UPRIGHT[i][0] - 218f) * yScale;
                float ny = yOriginY + (795f - LAMBDA_UPRIGHT[i][1]) * yScale;
                if (i == 0) {
                    yPath.moveTo(nx, ny);
                } else {
                    yPath.lineTo(nx, ny);
                }
            }
            yPath.close();
            canvas.drawPath(yPath, yPaint);
        }
        curX += wY + gYX;

        // --- 'x' (optically matched diagonal stroke weight) ---
        {
            float x0 = curX;
            float swX = sw * 0.94f;
            double angle = Math.atan2(xH, wX - swX);
            float hSlice = (float) (swX / Math.sin(angle));

            Path x1 = new Path();
            x1.moveTo(x0, xTopY);
            x1.lineTo(x0 + hSlice, xTopY);
            x1.lineTo(x0 + wX, baselineY);
            x1.lineTo(x0 + wX - hSlice, baselineY);
            x1.close();
            canvas.drawPath(x1, mainPaint);

            Path x2 = new Path();
            x2.moveTo(x0 + wX - hSlice, xTopY);
            x2.lineTo(x0 + wX, xTopY);
            x2.lineTo(x0 + hSlice, baselineY);
            x2.lineTo(x0, baselineY);
            x2.close();
            canvas.drawPath(x2, mainPaint);
        }
    }

    private static void drawPLyxLockup(Canvas canvas, float cx, float eyebrowY,
                                       float wordmarkBaselineY, float capH) {
        float scale = capH / 122f;
        drawTrackedText(canvas, EYEBROW_TITLE, cx, eyebrowY,
                        13.5f * scale, 3.8f * scale, COLOR_EYEBROW, 214);
        drawPLyxWordmark(canvas, cx, wordmarkBaselineY, capH);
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
            ErrorCopy err = resolveErrorCopy(stageLine, zh);

            drawTrackedText(canvas, EYEBROW_TITLE, w * 0.5f, 112f,
                            12.5f, 3.5f, COLOR_EYEBROW_MUTED, 184);

            Paint errTitle = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            errTitle.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
            errTitle.setTextSize(38f);
            errTitle.setColor(COLOR_WORDMARK);
            errTitle.setTextAlign(Paint.Align.CENTER);
            drawFittedText(canvas, err.title, w * 0.5f, centeredBaselineY(182f, errTitle), w - 160f, errTitle);

            Paint bodyPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            bodyPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            bodyPaint.setTextSize(24f);
            bodyPaint.setColor(COLOR_TEXT_BODY);
            bodyPaint.setTextAlign(Paint.Align.CENTER);
            List<String> wrapped = wrapLines(err.lines, w - 180f, bodyPaint, 3);
            float lineStep = 38f;
            float blockCenterY = 272f;
            float firstCenterY = blockCenterY - ((wrapped.size() - 1) * lineStep) * 0.5f;
            for (int i = 0; i < wrapped.size(); i++) {
                float ly = centeredBaselineY(firstCenterY + i * lineStep, bodyPaint);
                drawFittedText(canvas, wrapped.get(i), w * 0.5f, ly, w - 160f, bodyPaint);
            }

            Paint footer = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            footer.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            footer.setTextSize(20f);
            footer.setColor(COLOR_TEXT_MUTED);
            footer.setTextAlign(Paint.Align.CENTER);
            String footerText = zh
                    ? "完成后重新打开 PLyx  ·  按右手柄 Home 键返回系统"
                    : "Relaunch PLyx once ready  ·  Press Home button to exit";
            drawFittedText(canvas, footerText, w * 0.5f, centeredBaselineY(384f, footer), w - 160f, footer);
        } else {
            /* Draft 2: HALF-LIFE: ALYX FOR PICO SPACE PRO + geometric PLyx (inverted-lambda rust-orange y) */
            drawPLyxLockup(canvas, w * 0.5f, 112f, 272f, 122f);

            boolean syncingBins = stageLine != null
                    && (stageLine.contains("SYNCING_BINS") || stageLine.contains("首次同步"));
            String statusText;
            if (syncingBins) {
                statusText = zh ? "首次启动，正在准备运行库…" : "First launch, preparing runtime…";
            } else {
                statusText = zh ? "正在进入游戏…" : "Entering game…";
            }

            Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            textPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            textPaint.setTextSize(29f);
            textPaint.setColor(0xFFFFFFFF);
            textPaint.setAlpha(breathingTextAlpha(nowMs));
            textPaint.setTextAlign(Paint.Align.CENTER);
            drawFittedText(canvas, statusText, w * 0.5f, centeredBaselineY(390f, textPaint), w - 128f, textPaint);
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

        int breathAlpha = breathingTextAlpha(nowMs);
        if (isStallWarning) {
            drawPLyxLockup(canvas, w * 0.5f, 96f, 238f, 106f);

            Paint line1 = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            line1.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            line1.setTextSize(29f);
            line1.setColor(0xFFFFFFFF);
            line1.setAlpha(breathAlpha);
            line1.setTextAlign(Paint.Align.CENTER);
            drawFittedText(canvas,
                           zh ? "加载较慢，请稍候…" : "Still loading, please wait…",
                           w * 0.5f, centeredBaselineY(344f, line1), w - 128f, line1);

            Paint line2 = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            line2.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            line2.setTextSize(21f);
            line2.setColor(COLOR_TEXT_MUTED);
            line2.setTextAlign(Paint.Align.CENTER);
            drawFittedText(canvas,
                           zh ? "若长时间未响应，可按右手柄 Home 键返回重试"
                              : "Press Home button to return and retry if stuck",
                           w * 0.5f, centeredBaselineY(394f, line2), w - 128f, line2);
        } else {
            drawPLyxLockup(canvas, w * 0.5f, 112f, 272f, 122f);

            Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
            textPaint.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
            textPaint.setTextSize(29f);
            textPaint.setColor(0xFFFFFFFF);
            textPaint.setAlpha(breathAlpha);
            textPaint.setTextAlign(Paint.Align.CENTER);
            drawFittedText(canvas,
                           zh ? "加载中…" : "Loading…",
                           w * 0.5f, centeredBaselineY(390f, textPaint), w - 128f, textPaint);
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
            writeBootStage("ERR:RUNTIME_CORRUPT|invalid_path");
            return false;
        }
        if (!parentDir.exists() && !parentDir.mkdirs()) {
            Log.e(TAG, "Could not create parent dir " + parentDir);
            writeBootStage("ERR:RUNTIME_CORRUPT|mkdir_failed");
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
            writeBootStage("ERR:RUNTIME_CORRUPT|" + e.getClass().getSimpleName());
            return false;
        }
    }
}
