package org.whitehook.patch;

import android.app.Application;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.View;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Update-proof (cross-version self-adapting) hot-update DEX patch for Sogou OEM IME on tablets.
 *
 * Strategy to survive App updates automatically without manual re-adaptation:
 *  1) Prefer stable un-obfuscated Android / Oplus Framework APIs:
 *     - com.oplus.content.OplusFeatureConfigManager.hasFeature(String) -> linear motor unlock
 *     - androidx.preference.Preference.setVisible(boolean) -> never hide vibrate prefs on tablet
 *     - OppoKeyboardFeedbackView.{initView, updateUiState} -> keep mLlVibrateParent VISIBLE
 *  2) For obfuscated internal gates (`d.p()` docked-tablet gate & `ms.e()` pad check),
 *     never hardcode ProGuard method names (`F4`/`S4`/`I4`/`V4`):
 *     - Dynamically scan the installed APK's DEX tables on first launch after an App update
 *       (cached by APK size + mtime in app cacheDir, <1ms on subsequent boots!) to locate:
 *         a) The static 0-arg boolean method referencing "/app/environment" (e.g. `util.d.p()`),
 *            bypassing it whenever the immediate caller on stack is `SettingManager`!
 *         b) The pad-check method called by `OppoKeyboardFeedBackPreferenceFragment`,
 *            bypassing it whenever the caller on stack is `OppoKeyboardFeedBackPreferenceFragment`
 *            or `OppoKeyboardFeedbackView`!
 */
public class SogouTabletVibratePatch {
    private static final String TAG = "SogouTabletVibrate";

    private static final String CLS_SETTING_MANAGER = "com.sogou.bu.basic.settings.SettingManager";
    private static final String CLS_FEEDBACK_FRAG =
            "com.sogou.inputmethod.oem.oppo.dialog.preference.OppoKeyboardFeedBackPreferenceFragment";
    private static final String CLS_FEEDBACK_VIEW =
            "com.sogou.inputmethod.oem.oppo.dialog.OppoKeyboardFeedbackView";
    private static final String CLS_KEYBOARD_SETTINGS_FRAG =
            "com.sohu.inputmethod.settings.preference.KeyboardSettingsFragment";

    private static final ThreadLocal<Integer> sDockedBypassDepth = new ThreadLocal<Integer>() {
        @Override
        protected Integer initialValue() {
            return 0;
        }
    };

    private static void enterDockedBypass() {
        final Integer cur = sDockedBypassDepth.get();
        sDockedBypassDepth.set((cur != null ? cur : 0) + 1);
    }

    private static void exitDockedBypass() {
        final Integer cur = sDockedBypassDepth.get();
        sDockedBypassDepth.set(Math.max(0, (cur != null ? cur : 1) - 1));
    }

    private static Object invokeOriginal(Method backup, Object receiver, Object[] args) throws Throwable {
        try {
            return backup.invoke(receiver, args);
        } catch (InvocationTargetException e) {
            throw e.getTargetException();
        }
    }

    public static void onLoad(Object bridge, Object appObj, String enabledFeaturesCsv) {
        try {
            final Application app = (appObj instanceof Application) ? (Application) appObj : null;
            if (app == null) {
                Log.w(TAG, "Application is null; aborting");
                return;
            }
            final ClassLoader cl = app.getClassLoader();
            final Method isEnabledMid = bridge.getClass().getMethod("isFeatureEnabled", String.class);
            final Method hookMid = bridge.getClass().getMethod("hookMethod", Method.class, InvocationHandler.class);

            final boolean unlockUi = Boolean.TRUE.equals(isEnabledMid.invoke(bridge, "unlock_vibrate_ui"));
            final boolean unlockLinear = Boolean.TRUE.equals(isEnabledMid.invoke(bridge, "unlock_linear_motor"));
            final boolean autoEnable = Boolean.TRUE.equals(isEnabledMid.invoke(bridge, "auto_enable_vibrate"));

            Log.i(TAG, "Init v2.1 (self-adapting) unlockUi=" + unlockUi
                    + " unlockLinear=" + unlockLinear + " autoEnable=" + autoEnable);

            final Map<String, String> resolved = resolveDynamicTargets(app);
            int hooked = 0;

            if (unlockLinear) {
                // 1) System framework API: survives EVERY Sogou IME update!
                hooked += hookOplusFeatureForLinearMotor(cl, app, bridge, hookMid);
                // Fallback direct factory hook if class/method exists
                hooked += hookVibratorFactoryFallback(cl, bridge, hookMid, resolved);
            }

            if (unlockUi) {
                // 2) AndroidX Preference.setVisible(boolean): survives EVERY Sogou IME update!
                hooked += hookPreferenceSetVisible(cl, bridge, hookMid);
                // 3) Un-obfuscated OppoKeyboardFeedbackView custom View: survives updates!
                hooked += hookInlineFeedbackView(cl, bridge, hookMid);
                // 4) Dynamic self-located docked-tablet gate (d.p()) filtered by SettingManager caller:
                //    NO dependency on obfuscated SettingManager.F4/S4/I4/V4 names!
                hooked += hookDockedTabletGateByCaller(cl, bridge, hookMid, resolved);
                // 5) Dynamic self-located pad-check (ms.e()) filtered by Feedback Fragment/View callers:
                //    NO dependency on obfuscated Fragment.N() / Y() names!
                hooked += hookPadCheckByCaller(cl, bridge, hookMid, resolved);
            }

            if (unlockLinear || autoEnable) {
                schedulePostInitRefresh(cl, app, unlockLinear, autoEnable, resolved);
            }

            Log.i(TAG, "SogouTabletVibratePatch v2.0 installed hooks=" + hooked + " resolved=" + resolved);
        } catch (Throwable t) {
            Log.e(TAG, "SogouTabletVibratePatch.onLoad failed", t);
        }
    }

    // -------------------------------------------------------------------------
    // 1) System Framework API Hook: OplusFeatureConfigManager.hasFeature(String)
    // -------------------------------------------------------------------------
    private static int hookOplusFeatureForLinearMotor(
            ClassLoader cl, final Application app, Object bridge, Method hookMid) {
        try {
            final Class<?> mgrCls = cl.loadClass("com.oplus.content.OplusFeatureConfigManager");
            final Method hasFeatureMid = mgrCls.getMethod("hasFeature", String.class);
            final boolean hasLinearService = checkHasLinearMotorService(app);
            if (!hasLinearService) {
                Log.w(TAG, "device has no linearmotor service; skipping linear motor feature override");
                return 0;
            }
            hookMid.invoke(bridge, hasFeatureMid, new InvocationHandler() {
                @Override
                public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                    if (args != null && args.length > 0 && args[0] instanceof String) {
                        final String feat = (String) args[0];
                        if ("oplus.software.vibrator_lmvibrator".equals(feat)
                                || "oplus.software.vibrator_luxunvibrator".equals(feat)) {
                            return Boolean.TRUE;
                        }
                    }
                    return invokeOriginal(backup, receiver, args);
                }
            });
            Log.i(TAG, "hooked OplusFeatureConfigManager.hasFeature(String) [update-proof]");
            return 1;
        } catch (Throwable t) {
            Log.w(TAG, "hook OplusFeatureConfigManager.hasFeature skipped: " + t.getMessage());
            return 0;
        }
    }

    private static boolean checkHasLinearMotorService(Context ctx) {
        try {
            return ctx != null && ctx.getSystemService("linearmotor") != null;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static int hookVibratorFactoryFallback(
            ClassLoader cl, Object bridge, Method hookMid, Map<String, String> resolved) {
        final String spec = resolved.get("linear_factory");
        if (spec == null || !spec.contains("#")) return 0;
        try {
            final String[] parts = spec.split("#", 2);
            final Class<?> cls = cl.loadClass(parts[0]);
            final Method mid = cls.getDeclaredMethod(parts[1], Context.class);
            hookMid.invoke(bridge, mid, new InvocationHandler() {
                @Override
                public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                    final Object orig = invokeOriginal(backup, receiver, args);
                    if (Boolean.TRUE.equals(orig)) return Boolean.TRUE;
                    final Context ctx = (args != null && args.length > 0 && args[0] instanceof Context)
                            ? (Context) args[0] : null;
                    return checkHasLinearMotorService(ctx) ? Boolean.TRUE : orig;
                }
            });
            Log.i(TAG, "hooked vibrator factory fallback: " + spec);
            return 1;
        } catch (Throwable t) {
            Log.w(TAG, "hook vibrator factory fallback skipped: " + t.getMessage());
            return 0;
        }
    }

    // -------------------------------------------------------------------------
    // 2) AndroidX Public API Hook: Preference.setVisible(boolean)
    // -------------------------------------------------------------------------
    private static int hookPreferenceSetVisible(ClassLoader cl, Object bridge, Method hookMid) {
        try {
            final Class<?> prefCls = cl.loadClass("androidx.preference.Preference");
            final Method setVisibleMid = prefCls.getMethod("setVisible", boolean.class);
            final Method getKeyMid = prefCls.getMethod("getKey");
            final Method getTitleMid = prefCls.getMethod("getTitle");
            hookMid.invoke(bridge, setVisibleMid, new InvocationHandler() {
                @Override
                public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                    if (receiver != null && args != null && args.length == 1
                            && Boolean.FALSE.equals(args[0])) {
                        if (isVibratePreference(receiver, getKeyMid, getTitleMid)) {
                            // Keep vibration switch & intensity slider visible when tablet settings hide them
                            if (isCalledFromSettingsFragment()) {
                                args[0] = Boolean.TRUE;
                            }
                        }
                    }
                    return invokeOriginal(backup, receiver, args);
                }
            });
            Log.i(TAG, "hooked androidx.preference.Preference.setVisible(boolean) [update-proof]");
            return 1;
        } catch (Throwable t) {
            Log.w(TAG, "hook Preference.setVisible skipped: " + t.getMessage());
            return 0;
        }
    }

    private static boolean isVibratePreference(Object pref, Method getKeyMid, Method getTitleMid) {
        try {
            final Object keyObj = getKeyMid.invoke(pref);
            if (keyObj != null) {
                final String k = keyObj.toString().toLowerCase();
                if (k.contains("vibrate") || k.contains("vibrator") || k.contains("haptic")) {
                    return true;
                }
            }
            final Object titleObj = getTitleMid.invoke(pref);
            if (titleObj != null) {
                final String t = titleObj.toString();
                if (t.contains("振动") || t.contains("震动") || t.contains("振感")) {
                    return true;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private static boolean isCalledFromSettingsFragment() {
        final StackTraceElement[] st = new Throwable().getStackTrace();
        final int limit = Math.min(st.length, 10);
        for (int i = 2; i < limit; i++) {
            final String cn = st[i].getClassName();
            if (CLS_KEYBOARD_SETTINGS_FRAG.equals(cn) || CLS_FEEDBACK_FRAG.equals(cn)) {
                return true;
            }
        }
        return false;
    }

    // -------------------------------------------------------------------------
    // 3) Un-obfuscated Custom View Hook: OppoKeyboardFeedbackView
    // -------------------------------------------------------------------------
    private static int hookInlineFeedbackView(ClassLoader cl, Object bridge, Method hookMid) {
        int count = 0;
        try {
            final Class<?> viewCls = cl.loadClass(CLS_FEEDBACK_VIEW);
            final Field llField = viewCls.getDeclaredField("mLlVibrateParent");
            llField.setAccessible(true);

            for (final String mName : new String[]{"initView", "updateUiState"}) {
                try {
                    final Method mid = viewCls.getDeclaredMethod(mName);
                    hookMid.invoke(bridge, mid, new InvocationHandler() {
                        @Override
                        public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                            final Object ret = invokeOriginal(backup, receiver, args);
                            try {
                                final Object ll = llField.get(receiver);
                                if (ll instanceof View) {
                                    final View v = (View) ll;
                                    if (v.getVisibility() != View.VISIBLE) {
                                        v.setVisibility(View.VISIBLE);
                                    }
                                }
                            } catch (Throwable ignored) {
                            }
                            return ret;
                        }
                    });
                    count++;
                    Log.i(TAG, "hooked OppoKeyboardFeedbackView." + mName + "() [update-proof]");
                } catch (Throwable t) {
                    Log.w(TAG, "hook OppoKeyboardFeedbackView." + mName + " skipped: " + t.getMessage());
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "hook OppoKeyboardFeedbackView skipped: " + t.getMessage());
        }
        return count;
    }

    // -------------------------------------------------------------------------
    // 4) Self-Adapting Docked Tablet Vibration Gate (d.p()) filtered by caller
    // -------------------------------------------------------------------------
    private static int hookDockedTabletGateByCaller(
            ClassLoader cl, Object bridge, Method hookMid, Map<String, String> resolved) {
        final String spec = resolved.get("docked_gate");
        if (spec == null || !spec.contains("#")) {
            Log.w(TAG, "docked_gate target not resolved");
            return 0;
        }
        int count = 0;
        try {
            final String[] parts = spec.split("#", 2);
            final Class<?> cls = cl.loadClass(parts[0]);
            final Method mid = cls.getDeclaredMethod(parts[1]);
            hookMid.invoke(bridge, mid, new InvocationHandler() {
                @Override
                public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                    // Fast path: ThreadLocal set by auto-discovered SettingManager vibrate getters
                    final Integer depth = sDockedBypassDepth.get();
                    if (depth != null && depth > 0) {
                        return Boolean.FALSE;
                    }
                    // Fallback stack scan (do NOT early-break on LSPlant synthetic LSPHooker_ frames!)
                    final StackTraceElement[] st = new Throwable().getStackTrace();
                    final int limit = Math.min(st.length, 10);
                    for (int i = 1; i < limit; i++) {
                        if (CLS_SETTING_MANAGER.equals(st[i].getClassName())) {
                            return Boolean.FALSE;
                        }
                    }
                    return invokeOriginal(backup, receiver, args);
                }
            });
            count++;
            Log.i(TAG, "hooked docked tablet gate: " + spec + " [update-proof]");
        } catch (Throwable t) {
            Log.e(TAG, "hook docked_gate failed: " + spec, t);
            return 0;
        }

        // Also hook & deoptimize the auto-discovered SettingManager vibrate getters (e.g. F4/S4 or I4/V4)
        // so ART AOT cannot inline util.d.p() into them AND keystrokes hit the zero-alloc fast path!
        final String smCallers = resolved.get("sm_vibrate_getters");
        if (smCallers != null && !smCallers.isEmpty()) {
            try {
                final Class<?> smCls = cl.loadClass(CLS_SETTING_MANAGER);
                for (final String entry : smCallers.split(",")) {
                    final String trimmed = entry.trim();
                    if (trimmed.isEmpty()) continue;
                    try {
                        final Method m;
                        if (trimmed.endsWith("(Z)")) {
                            m = smCls.getDeclaredMethod(trimmed.substring(0, trimmed.length() - 3), boolean.class);
                        } else if (trimmed.endsWith("()")) {
                            m = smCls.getDeclaredMethod(trimmed.substring(0, trimmed.length() - 2));
                        } else {
                            continue;
                        }
                        hookMid.invoke(bridge, m, new InvocationHandler() {
                            @Override
                            public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                                enterDockedBypass();
                                try {
                                    return invokeOriginal(backup, receiver, args);
                                } finally {
                                    exitDockedBypass();
                                }
                            }
                        });
                        count++;
                        Log.i(TAG, "hooked auto-discovered SettingManager." + trimmed);
                    } catch (Throwable t) {
                        Log.w(TAG, "hook SettingManager." + trimmed + " skipped: " + t.getMessage());
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "SettingManager caller hook skipped: " + t.getMessage());
            }
        }
        return count;
    }

    // -------------------------------------------------------------------------
    // 5) Self-Adapting Pad Check (ms.e()) filtered by Feedback Fragment/View
    // -------------------------------------------------------------------------
    private static int hookPadCheckByCaller(
            ClassLoader cl, Object bridge, Method hookMid, Map<String, String> resolved) {
        final String spec = resolved.get("pad_check");
        if (spec == null || !spec.contains("#")) {
            Log.w(TAG, "pad_check target not resolved");
            return 0;
        }
        try {
            final String[] parts = spec.split("#", 2);
            final Class<?> cls = cl.loadClass(parts[0]);
            final Method mid = cls.getDeclaredMethod(parts[1]);
            hookMid.invoke(bridge, mid, new InvocationHandler() {
                @Override
                public Object invoke(Object receiver, Method backup, Object[] args) throws Throwable {
                    // Scan frames 1..9 without early-breaking on LSPlant LSPHooker_ proxy frames
                    final StackTraceElement[] st = new Throwable().getStackTrace();
                    final int limit = Math.min(st.length, 10);
                    for (int i = 1; i < limit; i++) {
                        final String cn = st[i].getClassName();
                        if (CLS_FEEDBACK_FRAG.equals(cn) || CLS_FEEDBACK_VIEW.equals(cn)) {
                            return Boolean.FALSE;
                        }
                    }
                    return invokeOriginal(backup, receiver, args);
                }
            });
            Log.i(TAG, "hooked pad_check by caller: " + spec + " [update-proof]");
            return 1;
        } catch (Throwable t) {
            Log.e(TAG, "hook pad_check failed: " + spec, t);
            return 0;
        }
    }

    private static void schedulePostInitRefresh(
            final ClassLoader cl,
            final Application app,
            final boolean refreshLinear,
            final boolean autoEnable,
            final Map<String, String> resolved) {
        new Handler(Looper.getMainLooper()).postDelayed(new Runnable() {
            @Override
            public void run() {
                try {
                    if (refreshLinear) {
                        final String mgrSpec = resolved.get("vibrate_mgr");
                        if (mgrSpec != null && mgrSpec.contains("#")) {
                            final String[] p = mgrSpec.split("#");
                            final Class<?> mgrCls = cl.loadClass(p[0]);
                            final Object mgr = mgrCls.getMethod(p[1]).invoke(null);
                            if (mgr != null && p.length >= 3) {
                                mgrCls.getMethod(p[2]).invoke(mgr);
                                Log.i(TAG, "refreshed OppoVibrateManager (" + mgrSpec + ")");
                            }
                        }
                    }
                    if (autoEnable) {
                        final String cfgSpec = resolved.get("vibrate_toggle");
                        if (cfgSpec != null && cfgSpec.contains("#")) {
                            final String[] p = cfgSpec.split("#", 2);
                            final Class<?> cfgCls = cl.loadClass(p[0]);
                            cfgCls.getMethod(p[1], Context.class, boolean.class).invoke(null, app, true);
                            Log.i(TAG, "auto-enabled keyboard vibration (" + cfgSpec + ")");
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "post-init refresh skipped: " + t.getMessage());
                }
            }
        }, 1200L);
    }

    // =========================================================================
    // Lightweight Runtime DEX Auto-Locator (caches per APK fingerprint!)
    // =========================================================================
    private static Map<String, String> resolveDynamicTargets(Application app) {
        final Map<String, String> map = new HashMap<String, String>();
        // Known defaults as immediate fallback if scan finds nothing
        map.put("docked_gate", "com.sogou.bu.basic.util.d#p");
        map.put("pad_check", "ms#e");
        map.put("linear_factory", "com.sogou.inputmethod.oem.oppo.vibrate.p#b");
        map.put("vibrate_mgr", "com.sogou.inputmethod.oem.oppo.vibrate.n#b#o");
        map.put("vibrate_toggle", "com.sogou.common_components.vibratesound.vibrator.f#A");

        try {
            final String apkPath = app.getApplicationInfo().sourceDir;
            final File apkFile = new File(apkPath);
            final String fingerprint = apkFile.length() + "_" + apkFile.lastModified() + "_v21";
            final File cacheFile = new File(app.getCacheDir(), "wh_sogou_vibrate_targets.properties");

            if (cacheFile.isFile()) {
                final Properties cached = new Properties();
                try (FileInputStream fis = new FileInputStream(cacheFile)) {
                    cached.load(fis);
                }
                if (fingerprint.equals(cached.getProperty("fingerprint"))) {
                    for (String k : cached.stringPropertyNames()) {
                        if (!"fingerprint".equals(k)) {
                            map.put(k, cached.getProperty(k));
                        }
                    }
                    return map;
                }
            }

            // First boot after install/update: scan APK classes*.dex tables directly!
            final long t0 = System.currentTimeMillis();
            scanApkForTargets(apkPath, map);
            Log.i(TAG, "DEX auto-scan finished in " + (System.currentTimeMillis() - t0) + "ms -> " + map);

            final Properties toSave = new Properties();
            toSave.setProperty("fingerprint", fingerprint);
            for (Map.Entry<String, String> e : map.entrySet()) {
                toSave.setProperty(e.getKey(), e.getValue());
            }
            try (FileOutputStream fos = new FileOutputStream(cacheFile)) {
                toSave.store(fos, "WhiteHook Sogou auto-resolved targets");
            }
        } catch (Throwable t) {
            Log.w(TAG, "resolveDynamicTargets fallback to defaults: " + t.getMessage());
        }
        return map;
    }

    /**
     * Parses raw DEX headers/tables in base.apk (no external libs) to locate obfuscated classes/methods
     * by their immutable string/API anchors even across major R8/ProGuard app updates.
     */
    private static void scanApkForTargets(String apkPath, Map<String, String> out) throws Exception {
        try (ZipFile zip = new ZipFile(apkPath)) {
            final Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                final ZipEntry ent = entries.nextElement();
                final String name = ent.getName();
                if (!name.startsWith("classes") || !name.endsWith(".dex") || name.contains("/")) {
                    continue;
                }
                final byte[] dex = readZipEntry(zip, ent);
                inspectDex(dex, out);
            }
        }
    }

    private static byte[] readZipEntry(ZipFile zip, ZipEntry entry) throws Exception {
        final ByteArrayOutputStream bos = new ByteArrayOutputStream(
                entry.getSize() > 0 && entry.getSize() < 24 * 1024 * 1024 ? (int) entry.getSize() : 65536);
        try (InputStream is = new BufferedInputStream(zip.getInputStream(entry), 16384)) {
            final byte[] buf = new byte[16384];
            int n;
            while ((n = is.read(buf)) > 0) {
                bos.write(buf, 0, n);
            }
        }
        return bos.toByteArray();
    }

    private static void inspectDex(byte[] data, Map<String, String> out) {
        final ByteBuffer bb = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        if (data.length < 112 || data[0] != 'd' || data[1] != 'e' || data[2] != 'x') return;

        final int strCnt = bb.getInt(56);
        final int strOff = bb.getInt(60);
        final int typeCnt = bb.getInt(64);
        final int typeOff = bb.getInt(68);
        final int protoCnt = bb.getInt(72);
        final int protoOff = bb.getInt(76);
        final int methodCnt = bb.getInt(88);
        final int methodOff = bb.getInt(92);
        final int classCnt = bb.getInt(96);
        final int classOff = bb.getInt(100);

        // Lazy string table lookup
        final int[] strDataOff = new int[strCnt];
        for (int i = 0; i < strCnt; i++) {
            strDataOff[i] = bb.getInt(strOff + i * 4);
        }

        final String[] types = new String[typeCnt];
        for (int i = 0; i < typeCnt; i++) {
            final int sIdx = bb.getInt(typeOff + i * 4);
            types[i] = readDexString(data, strDataOff[sIdx]);
        }

        // Quick pre-check: find string indices of anchors in this DEX
        int envStrIdx = -1;
        int lmFeatureStrIdx = -1;
        int inputShockStrIdx = -1;
        for (int i = 0; i < strCnt; i++) {
            final String s = readDexString(data, strDataOff[i]);
            if ("/app/environment".equals(s)) envStrIdx = i;
            else if ("oplus.software.vibrator_lmvibrator".equals(s)) lmFeatureStrIdx = i;
            else if ("oplus_input_shock".equals(s)) inputShockStrIdx = i;
        }

        // Check if OppoKeyboardFeedBackPreferenceFragment is defined in this DEX -> extract its pad-check call!
        for (int i = 0; i < classCnt; i++) {
            final int base = classOff + i * 32;
            final int cIdx = bb.getInt(base);
            final int cDataOff = bb.getInt(base + 24);
            if (cDataOff == 0) continue;
            final String cname = types[cIdx];

            // Anchor A: Linear motor factory class referencing "oplus.software.vibrator_lmvibrator"
            if (lmFeatureStrIdx >= 0 && cname.startsWith("Lcom/sogou/inputmethod/oem/oppo/vibrate/")) {
                final String hit = findMethodReferencingString(
                        data, bb, cDataOff, methodOff, protoOff, types, strDataOff,
                        lmFeatureStrIdx, "(Landroid/content/Context;)Z", true);
                if (hit != null) {
                    out.put("linear_factory", dexTypeToDot(cname) + "#" + hit);
                }
            }

            // Anchor B: Docked tablet gate in com/sogou/bu/basic/util/* referencing "/app/environment"
            // with signature static ()Z and referencing static boolean field
            if (envStrIdx >= 0 && cname.startsWith("Lcom/sogou/bu/basic/util/")) {
                final String hit = findMethodReferencingString(
                        data, bb, cDataOff, methodOff, protoOff, types, strDataOff,
                        envStrIdx, "()Z", true);
                if (hit != null) {
                    out.put("docked_gate", dexTypeToDot(cname) + "#" + hit);
                }
            }

            // Anchor C: OppoVibrateManager class referencing "oplus_input_shock"
            if (inputShockStrIdx >= 0 && cname.startsWith("Lcom/sogou/inputmethod/oem/oppo/vibrate/")) {
                if (classReferencesString(data, bb, cDataOff, inputShockStrIdx)) {
                    final String singleton = findFirstMethodByProto(
                            data, bb, cDataOff, methodOff, protoOff, types, strDataOff,
                            "()" + cname, true);
                    final String refresh = findMethodCallingClass(
                            data, bb, cDataOff, methodOff, protoOff, types, strDataOff,
                            "()V", false, "Lcom/sogou/common_components/vibratesound/vibrator/IVibrator;");
                    if (singleton != null && refresh != null) {
                        out.put("vibrate_mgr", dexTypeToDot(cname) + "#" + singleton + "#" + refresh);
                    }
                }
            }

            // Anchor D: OppoKeyboardFeedBackPreferenceFragment -> find the 0-arg boolean method
            // called right before setVisible(false) (that's `ms.e()`!)
            if ("Lcom/sogou/inputmethod/oem/oppo/dialog/preference/OppoKeyboardFeedBackPreferenceFragment;".equals(cname)) {
                final String padSpec = findPadCheckInFeedbackFrag(
                        data, bb, cDataOff, methodOff, protoOff, types, strDataOff);
                if (padSpec != null) {
                    out.put("pad_check", padSpec);
                }
            }

            // Anchor E: SettingManager -> auto-discover the exact methods calling util/d;->p()Z
            // (old APK: F4(Z),S4(); v10.32: I4(Z),V4(); future APKs: auto-matched!)
            if ("Lcom/sogou/bu/basic/settings/SettingManager;".equals(cname)) {
                final String gateSpec = out.get("docked_gate");
                if (gateSpec != null && gateSpec.contains("#")) {
                    final String[] gp = gateSpec.split("#", 2);
                    final String gateDesc = "L" + gp[0].replace('.', '/') + ";";
                    final String callers = findMethodsCallingTarget(
                            data, bb, cDataOff, methodOff, protoOff, types, strDataOff,
                            gateDesc, gp[1], "()Z");
                    if (callers != null && !callers.isEmpty()) {
                        out.put("sm_vibrate_getters", callers);
                    }
                }
            }
        }
    }

    private static String findMethodsCallingTarget(
            byte[] data, ByteBuffer bb, int cDataOff, int methodOff, int protoOff,
            String[] types, int[] strDataOff, String targetOwnerDesc, String targetName, String targetProto) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        final StringBuilder sb = new StringBuilder();
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            int midx = 0;
            for (int i = 0; i < cnt; i++) {
                midx += readUleb(data, pos);
                readUleb(data, pos);
                final int codeOff = readUleb(data, pos);
                if (codeOff == 0) continue;
                final int mBase = methodOff + midx * 8;
                final int mProtoIdx = bb.getShort(mBase + 2) & 0xffff;
                final String mProto = getProtoSignature(bb, protoOff, mProtoIdx, types);
                if (!"(Z)Z".equals(mProto) && !"()Z".equals(mProto)) continue;
                final List<Integer> invoked = scanInvokedMethodIds(bb, codeOff);
                for (int cid : invoked) {
                    final int cmBase = methodOff + cid * 8;
                    final int cOwnerIdx = bb.getShort(cmBase) & 0xffff;
                    if (!targetOwnerDesc.equals(types[cOwnerIdx])) continue;
                    final int cNameIdx = bb.getInt(cmBase + 4);
                    if (!targetName.equals(readDexString(data, strDataOff[cNameIdx]))) continue;
                    final int cProtoIdx = bb.getShort(cmBase + 2) & 0xffff;
                    if (!targetProto.equals(getProtoSignature(bb, protoOff, cProtoIdx, types))) continue;
                    final int nameIdx = bb.getInt(mBase + 4);
                    final String mName = readDexString(data, strDataOff[nameIdx]);
                    if (sb.length() > 0) sb.append(',');
                    sb.append(mName).append("(Z)Z".equals(mProto) ? "(Z)" : "()");
                    break;
                }
            }
        }
        return sb.toString();
    }

    private static String dexTypeToDot(String desc) {
        if (desc.startsWith("L") && desc.endsWith(";")) {
            return desc.substring(1, desc.length() - 1).replace('/', '.');
        }
        return desc;
    }

    private static String readDexString(byte[] data, int off) {
        int p = off;
        // Skip ULEB128 utf16 length
        while ((data[p++] & 0x80) != 0) {}
        int end = p;
        while (end < data.length && data[end] != 0) end++;
        return new String(data, p, end - p, StandardCharsets.UTF_8);
    }

    private static int readUleb(byte[] data, int[] pos) {
        int res = 0;
        int shift = 0;
        while (true) {
            final int b = data[pos[0]++] & 0xff;
            res |= (b & 0x7f) << shift;
            if ((b & 0x80) == 0) break;
            shift += 7;
        }
        return res;
    }

    private static String getProtoSignature(
            ByteBuffer bb, int protoOff, int protoIdx, String[] types) {
        final int pBase = protoOff + protoIdx * 12;
        final int retIdx = bb.getInt(pBase + 4);
        final int paramsOff = bb.getInt(pBase + 8);
        final StringBuilder sb = new StringBuilder("(");
        if (paramsOff != 0) {
            final int n = bb.getInt(paramsOff);
            for (int i = 0; i < n; i++) {
                final int tIdx = bb.getShort(paramsOff + 4 + i * 2) & 0xffff;
                sb.append(types[tIdx]);
            }
        }
        sb.append(')').append(types[retIdx]);
        return sb.toString();
    }

    private static boolean codeContainsConstString(byte[] data, ByteBuffer bb, int codeOff, int strIdx) {
        if (codeOff == 0) return false;
        final int insnsSize = bb.getInt(codeOff + 12);
        final int start = codeOff + 16;
        int i = 0;
        while (i < insnsSize) {
            final int unit = bb.getShort(start + i * 2) & 0xffff;
            final int op = unit & 0xff;
            if (op == 0x1a && i + 1 < insnsSize) { // const-string vAA, string@BBBB
                final int idx = bb.getShort(start + (i + 1) * 2) & 0xffff;
                if (idx == strIdx) return true;
                i += 2;
            } else if (op == 0x1b && i + 2 < insnsSize) { // const-string/jumbo
                final int idx = bb.getInt(start + (i + 1) * 2);
                if (idx == strIdx) return true;
                i += 3;
            } else {
                i += 1;
            }
        }
        return false;
    }

    private static boolean classReferencesString(byte[] data, ByteBuffer bb, int cDataOff, int strIdx) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            for (int i = 0; i < cnt; i++) {
                readUleb(data, pos);
                readUleb(data, pos);
                final int codeOff = readUleb(data, pos);
                if (codeContainsConstString(data, bb, codeOff, strIdx)) return true;
            }
        }
        return false;
    }

    private static String findMethodReferencingString(
            byte[] data, ByteBuffer bb, int cDataOff, int methodOff, int protoOff,
            String[] types, int[] strDataOff, int strIdx, String wantedProto, boolean wantStatic) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            int midx = 0;
            for (int i = 0; i < cnt; i++) {
                midx += readUleb(data, pos);
                final int acc = readUleb(data, pos);
                final int codeOff = readUleb(data, pos);
                final boolean isStatic = (acc & Modifier.STATIC) != 0;
                if (isStatic != wantStatic || codeOff == 0) continue;
                final int mBase = methodOff + midx * 8;
                final int protoIdx = bb.getShort(mBase + 2) & 0xffff;
                if (!wantedProto.equals(getProtoSignature(bb, protoOff, protoIdx, types))) continue;
                if (codeContainsConstString(data, bb, codeOff, strIdx)) {
                    final int nameIdx = bb.getInt(mBase + 4);
                    return readDexString(data, strDataOff[nameIdx]);
                }
            }
        }
        return null;
    }

    private static String findFirstMethodByProto(
            byte[] data, ByteBuffer bb, int cDataOff, int methodOff, int protoOff,
            String[] types, int[] strDataOff, String wantedProto, boolean wantStatic) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            int midx = 0;
            for (int i = 0; i < cnt; i++) {
                midx += readUleb(data, pos);
                final int acc = readUleb(data, pos);
                readUleb(data, pos);
                if (((acc & Modifier.STATIC) != 0) != wantStatic) continue;
                final int mBase = methodOff + midx * 8;
                final int protoIdx = bb.getShort(mBase + 2) & 0xffff;
                if (wantedProto.equals(getProtoSignature(bb, protoOff, protoIdx, types))) {
                    final int nameIdx = bb.getInt(mBase + 4);
                    return readDexString(data, strDataOff[nameIdx]);
                }
            }
        }
        return null;
    }

    private static String findMethodCallingClass(
            byte[] data, ByteBuffer bb, int cDataOff, int methodOff, int protoOff,
            String[] types, int[] strDataOff, String wantedProto, boolean wantStatic, String calleeRetOrParam) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            int midx = 0;
            for (int i = 0; i < cnt; i++) {
                midx += readUleb(data, pos);
                final int acc = readUleb(data, pos);
                final int codeOff = readUleb(data, pos);
                if (((acc & Modifier.STATIC) != 0) != wantStatic || codeOff == 0) continue;
                final int mBase = methodOff + midx * 8;
                final int protoIdx = bb.getShort(mBase + 2) & 0xffff;
                if (!wantedProto.equals(getProtoSignature(bb, protoOff, protoIdx, types))) continue;
                final List<Integer> invoked = scanInvokedMethodIds(bb, codeOff);
                for (int cid : invoked) {
                    final int cmBase = methodOff + cid * 8;
                    final int cProto = bb.getShort(cmBase + 2) & 0xffff;
                    if (getProtoSignature(bb, protoOff, cProto, types).contains(calleeRetOrParam)) {
                        final int nameIdx = bb.getInt(mBase + 4);
                        return readDexString(data, strDataOff[nameIdx]);
                    }
                }
            }
        }
        return null;
    }

    /**
     * In OppoKeyboardFeedBackPreferenceFragment, locates the 0-arg `()Z` virtual call on a short
     * singleton class (like `ms.e()`) that precedes `Preference.setVisible(Z)V`.
     */
    private static String findPadCheckInFeedbackFrag(
            byte[] data, ByteBuffer bb, int cDataOff, int methodOff, int protoOff,
            String[] types, int[] strDataOff) {
        final int[] pos = new int[]{cDataOff};
        final int sf = readUleb(data, pos);
        final int inf = readUleb(data, pos);
        final int dm = readUleb(data, pos);
        final int vm = readUleb(data, pos);
        for (int i = 0; i < sf + inf; i++) {
            readUleb(data, pos);
            readUleb(data, pos);
        }
        for (int g = 0; g < 2; g++) {
            final int cnt = (g == 0) ? dm : vm;
            for (int i = 0; i < cnt; i++) {
                readUleb(data, pos);
                readUleb(data, pos);
                final int codeOff = readUleb(data, pos);
                if (codeOff == 0) continue;
                final List<Integer> invoked = scanInvokedMethodIds(bb, codeOff);
                boolean hasSetVisible = false;
                for (int cid : invoked) {
                    final int cmBase = methodOff + cid * 8;
                    final int nameIdx = bb.getInt(cmBase + 4);
                    if ("setVisible".equals(readDexString(data, strDataOff[nameIdx]))) {
                        hasSetVisible = true;
                        break;
                    }
                }
                if (!hasSetVisible) continue;
                // Find the call to a top-level short class (no package slash, e.g. `Lms;`) with `()Z`
                for (int cid : invoked) {
                    final int cmBase = methodOff + cid * 8;
                    final int cTypeIdx = bb.getShort(cmBase) & 0xffff;
                    final int cProtoIdx = bb.getShort(cmBase + 2) & 0xffff;
                    final String owner = types[cTypeIdx];
                    if (owner.startsWith("L") && owner.endsWith(";") && !owner.contains("/")) {
                        if ("()Z".equals(getProtoSignature(bb, protoOff, cProtoIdx, types))) {
                            final int nameIdx = bb.getInt(cmBase + 4);
                            return dexTypeToDot(owner) + "#" + readDexString(data, strDataOff[nameIdx]);
                        }
                    }
                }
            }
        }
        return null;
    }

    private static List<Integer> scanInvokedMethodIds(ByteBuffer bb, int codeOff) {
        final List<Integer> list = new ArrayList<Integer>();
        final int insnsSize = bb.getInt(codeOff + 12);
        final int start = codeOff + 16;
        int i = 0;
        while (i < insnsSize) {
            final int unit = bb.getShort(start + i * 2) & 0xffff;
            final int op = unit & 0xff;
            // invoke-virtual (0x6e), invoke-super (0x6f), invoke-direct (0x70),
            // invoke-static (0x71), invoke-interface (0x72), and /range (0x74..0x78)
            if (((op >= 0x6e && op <= 0x72) || (op >= 0x74 && op <= 0x78)) && i + 2 < insnsSize) {
                final int mid = bb.getShort(start + (i + 1) * 2) & 0xffff;
                list.add(mid);
                i += 3;
            } else {
                i += 1;
            }
        }
        return list;
    }
}
