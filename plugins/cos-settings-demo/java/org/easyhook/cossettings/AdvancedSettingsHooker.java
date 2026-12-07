package org.easyhook.cossettings;

import android.app.Activity;
import android.app.Dialog;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;

/**
 * ColorOS 设置首页 ART Hook Demo 回调类。
 *
 * 1) mode == 0: 挂接 OplusTopLevelSettings.onCreate(Bundle)，
 *    在 OPPO AI (special_function_category) 与 系统与更新 (system_and_accounts_settings_category)
 *    之间动态插入独立的「高级设置」入口卡片。
 * 2) mode == 1: 挂接 OplusTopLevelSettings.onPreferenceTreeClick(Preference)，
 *    点击「高级设置」时弹出 ColorOS 风格的全屏演示界面（纯 Demo，不修改系统状态）。
 */
public class AdvancedSettingsHooker {

    private static final String TAG = "EasyHook-CosDemo";
    private static final String WHITE_TOOLS_PKG = "com.white.tools";
    private static final String WHITE_TOOLS_ACTIVITY = "com.white.tools.MainActivity";
    private static final String KEY_CATEGORY = "easy_advanced_settings_category";
    private static final String KEY_ENTRY = "easy_advanced_settings";
    private static final String KEY_SPECIAL_CAT = "special_function_category";
    private static final String KEY_SYSTEM_CAT = "system_and_accounts_settings_category";
    private static final String KEY_SYSTEM_PREF = "system_settings";

    /** 原方法备份，由 native 在 LSPlant 完成 hook 后写入。 */
    public Method backup;

    /** 0 = OplusTopLevelSettings.onCreate(Bundle); 1 = onPreferenceTreeClick(Preference) */
    public int mode;

    public Object callback(Object[] args) throws Throwable {
        if (mode == 0) {
            final Object result = invokeBackup(args);
            try {
                if (args != null && args.length > 0 && args[0] != null) {
                    injectEntryIfNeeded(args[0]);
                }
            } catch (Throwable t) {
                Log.e(TAG, "injectEntryIfNeeded failed", t);
            }
            return result;
        }

        if (mode == 1) {
            try {
                if (args != null && args.length >= 2 && args[1] != null) {
                    final String key = invokeStringNoArg(args[1], "getKey");
                    if (KEY_ENTRY.equals(key)) {
                        Context uiContext = resolveUiContext(args[0]);
                        if (uiContext != null) {
                            if (!launchWhiteTools(uiContext)) {
                                showDemoPage(uiContext);
                            }
                        } else {
                            Log.w(TAG, "clicked advanced settings but context is null");
                        }
                        return Boolean.TRUE;
                    }
                }
            } catch (Throwable t) {
                Log.e(TAG, "onPreferenceTreeClick demo failed", t);
            }
            return invokeBackup(args);
        }

        return invokeBackup(args);
    }

    private Object invokeBackup(Object[] args) throws Throwable {
        if (backup == null) {
            return null;
        }
        final Object receiver = (args != null && args.length > 0) ? args[0] : null;
        final int paramCount = (args != null && args.length > 1) ? args.length - 1 : 0;
        final Object[] params = new Object[paramCount];
        if (paramCount > 0) {
            System.arraycopy(args, 1, params, 0, paramCount);
        }
        try {
            return backup.invoke(receiver, params);
        } catch (InvocationTargetException e) {
            throw e.getTargetException();
        }
    }

    /**
     * 若运行时附加时设置首页已经处于打开状态，主动找到当前存活的 OplusTopLevelSettings
     * 并在主线程补插入口，无需重启设置即可立即生效。
     */
    public static void tryInjectIntoRunningHomepage(final Object app) {
        if (app == null) {
            return;
        }
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                try {
                    final Object homeActivity = invokeNoArg(app, "getHomeActivityEx");
                    if (homeActivity == null) {
                        Log.i(TAG, "no active OplusSettingsHomepageActivity yet (will inject onCreate)");
                        return;
                    }
                    final Object fm = invokeNoArg(homeActivity, "getSupportFragmentManager");
                    if (fm == null) {
                        return;
                    }
                    final Object fragsObj = invokeNoArg(fm, "getFragments");
                    if (!(fragsObj instanceof List)) {
                        return;
                    }
                    final List<?> frags = (List<?>) fragsObj;
                    for (int i = 0; i < frags.size(); i++) {
                        final Object f = frags.get(i);
                        if (f != null && "com.oplus.settings.feature.homepage.OplusTopLevelSettings"
                                .equals(f.getClass().getName())) {
                            injectEntryIfNeeded(f);
                            Log.i(TAG, "hot-injected Advanced Settings into active homepage");
                            return;
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "tryInjectIntoRunningHomepage skipped: " + t);
                }
            }
        });
    }

    private static Context resolveUiContext(Object fragment) {
        if (fragment == null) {
            return null;
        }
        try {
            Object activity = invokeNoArg(fragment, "getActivity");
            if (activity instanceof Activity) {
                return (Activity) activity;
            }
        } catch (Throwable ignored) {
        }
        try {
            Object ctx = invokeNoArg(fragment, "getContext");
            if (ctx instanceof Context) {
                return (Context) ctx;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static void injectEntryIfNeeded(Object fragment) throws Throwable {
        final Object screen = invokeNoArg(fragment, "getPreferenceScreen");
        final Context ctx = resolveUiContext(fragment);
        if (screen == null || ctx == null) {
            Log.w(TAG, "screen or context is null, skip inject");
            return;
        }

        final Object existing = findPreference(screen, KEY_ENTRY);
        if (existing != null) {
            return;
        }

        final Object specialCat = findPreference(screen, KEY_SPECIAL_CAT);
        final Object systemCat = findPreference(screen, KEY_SYSTEM_CAT);
        final Object systemPref = findPreference(screen, KEY_SYSTEM_PREF);

        int insertOrder = 500;
        if (systemCat != null) {
            insertOrder = invokeIntNoArg(systemCat, "getOrder");
            // 将 system_and_accounts_settings_category 及其后续分组的 order 整体后移 1，
            // 确保新卡片严格位于 OPPO AI (special_function_category) 与 系统与更新 之间。
            final int count = invokeIntNoArg(screen, "getPreferenceCount");
            final List<Object> toShift = new ArrayList<Object>();
            for (int i = 0; i < count; i++) {
                final Object child = invokeGetPreference(screen, i);
                if (child == null) {
                    continue;
                }
                final int childOrder = invokeIntNoArg(child, "getOrder");
                if (childOrder >= insertOrder && childOrder < Integer.MAX_VALUE - 1) {
                    toShift.add(child);
                }
            }
            for (int i = 0; i < toShift.size(); i++) {
                final Object child = toShift.get(i);
                final int oldOrder = invokeIntNoArg(child, "getOrder");
                invokeIntSetter(child, "setOrder", oldOrder + 1);
            }
        } else if (specialCat != null) {
            insertOrder = invokeIntNoArg(specialCat, "getOrder") + 1;
        }

        final ClassLoader cl = fragment.getClass().getClassLoader();
        final Class<?> catClass = Class.forName(
                "com.oplus.settings.widget.preference.SettingsPreferenceCategory", false, cl);
        final Class<?> prefClass = Class.forName(
                "com.oplus.settings.widget.preference.SettingsSimpleJumpPreference", false, cl);

        final Object category = constructWithContext(catClass, ctx);
        invokeStringSetter(category, "setKey", KEY_CATEGORY);
        invokeBoolSetter(category, "setPersistent", false);
        invokeIntSetter(category, "setOrder", insertOrder);

        final Object pref = constructWithContext(prefClass, ctx);
        invokeStringSetter(pref, "setKey", KEY_ENTRY);
        invokeCharSeqSetter(pref, "setTitle", "\u9ad8\u7ea7\u8bbe\u7f6e"); // 高级设置
        invokeBoolSetter(pref, "setPersistent", false);
        invokeIntSetter(pref, "setOrder", 0);

        // 复用相邻「系统与更新」条目的 layout 与 widgetLayout，保持与 ColorOS 首页一致的圆角卡片与高度。
        if (systemPref != null) {
            final int layoutRes = invokeIntNoArg(systemPref, "getLayoutResource");
            if (layoutRes != 0) {
                invokeIntSetter(pref, "setLayoutResource", layoutRes);
            }
            final int widgetRes = invokeIntNoArg(systemPref, "getWidgetLayoutResource");
            if (widgetRes != 0) {
                invokeIntSetter(pref, "setWidgetLayoutResource", widgetRes);
            }
        }
        tryInvokeBoolSetter(pref, "setJumpImageVisible", true);

        final int iconRes = resolveIconRes(ctx);
        if (iconRes != 0) {
            invokeIntSetter(pref, "setIcon", iconRes);
        }

        // 必须先将 category 挂到 screen 上获得 PreferenceManager，再往 category 里加子项！
        invokeAddPreference(screen, category);
        invokeAddPreference(category, pref);

        Log.i(TAG, "injected Advanced Settings entry at order=" + insertOrder
                + " (specialCat=" + (specialCat != null) + ", systemCat=" + (systemCat != null) + ")");
    }

    private static int resolveIconRes(Context ctx) {
        final String pkg = ctx.getPackageName();
        final String[] candidates = new String[] {
            "settings_laboratory_ic",
            "settings_special_function_ic",
            "settings_general_system_ic"
        };
        for (int i = 0; i < candidates.length; i++) {
            final int id = ctx.getResources().getIdentifier(candidates[i], "drawable", pkg);
            if (id != 0) {
                return id;
            }
        }
        return 0;
    }

    private static boolean launchWhiteTools(Context ctx) {
        try {
            final Intent intent = new Intent();
            intent.setComponent(new ComponentName(WHITE_TOOLS_PKG, WHITE_TOOLS_ACTIVITY));
            intent.putExtra("from_system_settings", true);
            intent.putExtra("hook_platform", "white-hook-framework");
            intent.putExtra("hook_target", "com.android.settings");
            if (!(ctx instanceof Activity)) {
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            }
            ctx.startActivity(intent);
            Log.i(TAG, "launched " + WHITE_TOOLS_PKG + "/" + WHITE_TOOLS_ACTIVITY);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "failed to launch White Tools, fallback to demo dialog: " + t);
            return false;
        }
    }

    private static void showDemoPage(Context ctx) {
        final boolean dark = isNightMode(ctx);
        final int bgColor = dark ? Color.parseColor("#000000") : Color.parseColor("#F7F7F7");
        final int cardColor = dark ? Color.parseColor("#1C1C1E") : Color.parseColor("#FFFFFF");
        final int textPrimary = dark ? Color.parseColor("#F2F2F7") : Color.parseColor("#1A1A1A");
        final int textSecondary = dark ? Color.parseColor("#9A9AA0") : Color.parseColor("#6E6E73");
        final int dividerColor = dark ? Color.parseColor("#2C2C2E") : Color.parseColor("#ECECEF");
        final int accentColor = Color.parseColor("#007AFF");

        final Dialog dialog = new Dialog(ctx);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);

        final LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(bgColor);
        root.setFitsSystemWindows(true);

        // 顶部栏
        final LinearLayout topBar = new LinearLayout(ctx);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        topBar.setPadding(dp(ctx, 16), dp(ctx, 16), dp(ctx, 20), dp(ctx, 12));

        final TextView backBtn = new TextView(ctx);
        backBtn.setText("\u2190"); // ←
        backBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        backBtn.setTextColor(textPrimary);
        backBtn.setPadding(dp(ctx, 8), dp(ctx, 4), dp(ctx, 16), dp(ctx, 4));
        backBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                dialog.dismiss();
            }
        });
        topBar.addView(backBtn);

        final TextView titleView = new TextView(ctx);
        titleView.setText("\u9ad8\u7ea7\u8bbe\u7f6e"); // 高级设置
        titleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        titleView.setTypeface(Typeface.DEFAULT_BOLD);
        titleView.setTextColor(textPrimary);
        topBar.addView(titleView);

        final TextView badge = new TextView(ctx);
        badge.setText("DEMO");
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        badge.setTextColor(Color.WHITE);
        badge.setTypeface(Typeface.DEFAULT_BOLD);
        badge.setPadding(dp(ctx, 8), dp(ctx, 2), dp(ctx, 8), dp(ctx, 2));
        final GradientDrawable badgeBg = new GradientDrawable();
        badgeBg.setColor(accentColor);
        badgeBg.setCornerRadius(dp(ctx, 10));
        badge.setBackground(badgeBg);
        final LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        badgeLp.leftMargin = dp(ctx, 10);
        topBar.addView(badge, badgeLp);

        root.addView(topBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 滚动内容区
        final ScrollView scroll = new ScrollView(ctx);
        final LinearLayout content = new LinearLayout(ctx);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(dp(ctx, 16), dp(ctx, 8), dp(ctx, 16), dp(ctx, 24));

        // 卡片 1：运行状态信息
        content.addView(makeSectionHeader(ctx, "\u8fd0\u884c\u72b6\u6001", textSecondary)); // 运行状态
        final LinearLayout infoCard = makeCard(ctx, cardColor);
        infoCard.addView(makeInfoRow(ctx, "ART Hook \u5f15\u64ce", "Easy Hook (LSPlant + Dobby)",
                textPrimary, textSecondary));
        infoCard.addView(makeDivider(ctx, dividerColor));
        infoCard.addView(makeInfoRow(ctx, "\u52a0\u8f7d\u65b9\u5f0f",
                "Settings \u72ec\u7acb\u52a0\u8f7d\uff08\u65e0 Zygote DT_NEEDED\uff09",
                textPrimary, textSecondary));
        infoCard.addView(makeDivider(ctx, dividerColor));
        infoCard.addView(makeInfoRow(ctx, "\u5f53\u524d\u8fdb\u7a0b",
                ctx.getPackageName() + " (PID " + Process.myPid() + ", API " + Build.VERSION.SDK_INT + ")",
                textPrimary, textSecondary));
        content.addView(infoCard, makeCardLp(ctx));

        // 卡片 2：纯界面演示项（无副作用）
        content.addView(makeSectionHeader(ctx, "\u754c\u9762\u6f14\u793a\uff08\u65e0\u5b9e\u9645\u529f\u80fd\uff09", textSecondary));
        final LinearLayout demoCard = makeCard(ctx, cardColor);
        demoCard.addView(makeDemoSwitchRow(ctx, "\u6f14\u793a\u5f00\u5173 A",
                "\u4ec5\u7528\u4e8e\u9a8c\u8bc1 ART Hook \u52a8\u6001 UI \u6e32\u67d3\u4e0e\u4ea4\u4e92",
                true, textPrimary, textSecondary));
        demoCard.addView(makeDivider(ctx, dividerColor));
        demoCard.addView(makeDemoSwitchRow(ctx, "\u6f14\u793a\u5f00\u5173 B",
                "\u5207\u6362\u4e0d\u4f1a\u4fee\u6539\u4efb\u4f55\u7cfb\u7edf\u5c5e\u6027\u6216\u914d\u7f6e",
                false, textPrimary, textSecondary));
        content.addView(demoCard, makeCardLp(ctx));

        // 底部返回按钮
        final TextView closeBtn = new TextView(ctx);
        closeBtn.setText("\u8fd4\u56de\u8bbe\u7f6e"); // 返回设置
        closeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        closeBtn.setTypeface(Typeface.DEFAULT_BOLD);
        closeBtn.setTextColor(Color.WHITE);
        closeBtn.setGravity(Gravity.CENTER);
        closeBtn.setPadding(dp(ctx, 16), dp(ctx, 13), dp(ctx, 16), dp(ctx, 13));
        final GradientDrawable btnBg = new GradientDrawable();
        btnBg.setColor(accentColor);
        btnBg.setCornerRadius(dp(ctx, 22));
        closeBtn.setBackground(btnBg);
        closeBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                dialog.dismiss();
            }
        });
        final LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnLp.topMargin = dp(ctx, 24);
        content.addView(closeBtn, btnLp);

        scroll.addView(content, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        dialog.setContentView(root);
        final Window win = dialog.getWindow();
        if (win != null) {
            win.setBackgroundDrawable(new ColorDrawable(bgColor));
            win.setLayout(WindowManager.LayoutParams.MATCH_PARENT,
                    WindowManager.LayoutParams.MATCH_PARENT);
        }
        dialog.show();
    }

    private static boolean isNightMode(Context ctx) {
        final int mask = ctx.getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK;
        return mask == Configuration.UI_MODE_NIGHT_YES;
    }

    private static int dp(Context ctx, int value) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, value, ctx.getResources().getDisplayMetrics()));
    }

    private static TextView makeSectionHeader(Context ctx, String text, int color) {
        final TextView tv = new TextView(ctx);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        tv.setTextColor(color);
        tv.setPadding(dp(ctx, 12), dp(ctx, 14), dp(ctx, 12), dp(ctx, 8));
        return tv;
    }

    private static LinearLayout makeCard(Context ctx, int bgColor) {
        final LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        final GradientDrawable bg = new GradientDrawable();
        bg.setColor(bgColor);
        bg.setCornerRadius(dp(ctx, 18));
        card.setBackground(bg);
        card.setPadding(dp(ctx, 18), dp(ctx, 6), dp(ctx, 18), dp(ctx, 6));
        return card;
    }

    private static LinearLayout.LayoutParams makeCardLp(Context ctx) {
        final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(ctx, 8);
        return lp;
    }

    private static View makeDivider(Context ctx, int color) {
        final View v = new View(ctx);
        v.setBackgroundColor(color);
        v.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(ctx, 1) / 2)));
        return v;
    }

    private static LinearLayout makeInfoRow(Context ctx, String title, String value,
                                            int primary, int secondary) {
        final LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.VERTICAL);
        row.setPadding(0, dp(ctx, 12), 0, dp(ctx, 12));

        final TextView t = new TextView(ctx);
        t.setText(title);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        t.setTextColor(primary);
        row.addView(t);

        final TextView s = new TextView(ctx);
        s.setText(value);
        s.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        s.setTextColor(secondary);
        s.setPadding(0, dp(ctx, 3), 0, 0);
        row.addView(s);
        return row;
    }

    private static LinearLayout makeDemoSwitchRow(Context ctx, String title, String summary,
                                                  boolean checked, int primary, int secondary) {
        final LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, dp(ctx, 12), 0, dp(ctx, 12));

        final LinearLayout textCol = new LinearLayout(ctx);
        textCol.setOrientation(LinearLayout.VERTICAL);

        final TextView t = new TextView(ctx);
        t.setText(title);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        t.setTextColor(primary);
        textCol.addView(t);

        final TextView s = new TextView(ctx);
        s.setText(summary);
        s.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        s.setTextColor(secondary);
        s.setPadding(0, dp(ctx, 2), 0, 0);
        textCol.addView(s);

        row.addView(textCol, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        final Switch sw = new Switch(ctx);
        sw.setChecked(checked);
        row.addView(sw);
        return row;
    }

    // ---- 反射辅助：兼容 androidx.preference.* 与 com.oplus.settings.* ----

    private static Object constructWithContext(Class<?> cls, Context ctx) throws Throwable {
        final Constructor<?> ctor = cls.getConstructor(Context.class);
        return ctor.newInstance(ctx);
    }

    private static Object invokeNoArg(Object target, String name) throws Throwable {
        final Method m = findMethod(target.getClass(), name);
        return m.invoke(target);
    }

    private static String invokeStringNoArg(Object target, String name) throws Throwable {
        final Object v = invokeNoArg(target, name);
        return v instanceof String ? (String) v : null;
    }

    private static int invokeIntNoArg(Object target, String name) throws Throwable {
        final Object v = invokeNoArg(target, name);
        return v instanceof Integer ? ((Integer) v).intValue() : 0;
    }

    private static Object findPreference(Object group, String key) throws Throwable {
        final Method m = findMethod(group.getClass(), "findPreference", CharSequence.class);
        return m.invoke(group, key);
    }

    private static Object invokeGetPreference(Object group, int index) throws Throwable {
        final Method m = findMethod(group.getClass(), "getPreference", int.class);
        return m.invoke(group, Integer.valueOf(index));
    }

    private static void invokeAddPreference(Object group, Object pref) throws Throwable {
        final Class<?> prefBase = findPreferenceBaseClass(pref.getClass());
        final Method m = findMethod(group.getClass(), "addPreference", prefBase);
        m.invoke(group, pref);
    }

    private static void invokeStringSetter(Object target, String name, String val) throws Throwable {
        final Method m = findMethod(target.getClass(), name, String.class);
        m.invoke(target, val);
    }

    private static void invokeCharSeqSetter(Object target, String name, CharSequence val) throws Throwable {
        final Method m = findMethod(target.getClass(), name, CharSequence.class);
        m.invoke(target, val);
    }

    private static void invokeIntSetter(Object target, String name, int val) throws Throwable {
        final Method m = findMethod(target.getClass(), name, int.class);
        m.invoke(target, Integer.valueOf(val));
    }

    private static void invokeBoolSetter(Object target, String name, boolean val) throws Throwable {
        final Method m = findMethod(target.getClass(), name, boolean.class);
        m.invoke(target, Boolean.valueOf(val));
    }

    private static void tryInvokeBoolSetter(Object target, String name, boolean val) {
        try {
            invokeBoolSetter(target, name, val);
        } catch (Throwable ignored) {
        }
    }

    private static Class<?> findPreferenceBaseClass(Class<?> cls) {
        for (Class<?> c = cls; c != null; c = c.getSuperclass()) {
            if ("androidx.preference.Preference".equals(c.getName())) {
                return c;
            }
        }
        return cls;
    }

    private static Method findMethod(Class<?> cls, String name, Class<?>... paramTypes)
            throws NoSuchMethodException {
        for (Class<?> c = cls; c != null; c = c.getSuperclass()) {
            try {
                final Method m = c.getDeclaredMethod(name, paramTypes);
                m.setAccessible(true);
                return m;
            } catch (NoSuchMethodException ignored) {
            }
        }
        return cls.getMethod(name, paramTypes);
    }
}
