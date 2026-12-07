package org.whitehook.runtime;

import android.app.Application;
import android.util.Log;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.InputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Member;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

import dalvik.system.InMemoryDexClassLoader;

/**
 * Unified ART Hook Bridge v2 embedded inside libwhite_hook.so.
 *
 * Hot-update DEX patches implement:
 *   public static void onLoad(Object bridge, Object application, String enabledFeaturesCsv);
 *
 * Capabilities exposed to patches (zero framework rebuild needed for future App patches):
 *  - hookMethod(Method, InvocationHandler)        (instance & static methods)
 *  - hookConstructor(Constructor<?>, InvocationHandler)
 *  - deoptimize(Member) / deoptimize(Method)
 *  - isFeatureEnabled(String) / getPatchId()
 *  - Built-in cross-version DEX anchor finders:
 *      getApkFingerprint(Application)
 *      findClassByString(String apkPath, String classPrefix, String anchor)
 *      findMethodByString(String apkPath, String classPrefix, String anchor, String protoOrNull, Boolean wantStaticOrNull)
 *      findMethodsCalling(String apkPath, String ownerDot, String targetOwnerDot, String targetName, String targetProtoOrNull)
 */
public class WhiteHookBridge {

    private static final String TAG = "WhiteHookBridge";

    /** Registered by native libwhite_hook.so via RegisterNatives. */
    private static native Method nativeHookMethod(Method target, Object hooker, Method callback);

    private static native void nativeDeoptimize(Method target);

    private static native Method nativeHookMember(Member target, Object hooker, Method callback);

    private static native void nativeDeoptimizeMember(Member target);

    public static final class MethodHooker {
        public Method backup;
        private final InvocationHandler handler;
        private final boolean isStatic;

        public MethodHooker(InvocationHandler handler, boolean isStatic) {
            this.handler = handler;
            this.isStatic = isStatic;
        }

        public Object callback(Object[] args) throws Throwable {
            final Object receiver;
            final Object[] params;
            if (isStatic) {
                receiver = null;
                params = (args != null) ? args : new Object[0];
            } else {
                receiver = (args != null && args.length > 0) ? args[0] : null;
                final int paramCount = (args != null && args.length > 1) ? args.length - 1 : 0;
                params = new Object[paramCount];
                if (paramCount > 0) {
                    System.arraycopy(args, 1, params, 0, paramCount);
                }
            }
            if (handler == null) {
                return invokeOriginal(receiver, params);
            }
            return handler.invoke(receiver, backup, params);
        }

        private Object invokeOriginal(Object receiver, Object[] params) throws Throwable {
            if (backup == null) return null;
            try {
                return backup.invoke(receiver, params);
            } catch (InvocationTargetException e) {
                throw e.getTargetException();
            }
        }
    }

    private final String patchId;
    private final Set<String> enabledFeatures;

    public WhiteHookBridge(String patchId, String enabledFeaturesCsv) {
        this.patchId = patchId != null ? patchId : "";
        final Set<String> set = new HashSet<String>();
        if (enabledFeaturesCsv != null && !enabledFeaturesCsv.isEmpty()) {
            final String[] parts = enabledFeaturesCsv.split(",");
            for (int i = 0; i < parts.length; i++) {
                final String p = parts[i].trim();
                if (!p.isEmpty()) set.add(p);
            }
        }
        this.enabledFeatures = Collections.unmodifiableSet(set);
    }

    public int getApiVersion() {
        return 2;
    }

    public String getPatchId() {
        return patchId;
    }

    public boolean isFeatureEnabled(String featureKey) {
        return featureKey != null && enabledFeatures.contains(featureKey);
    }

    public Method hookMethod(Method target, InvocationHandler handler) throws Throwable {
        if (target == null || handler == null) {
            throw new IllegalArgumentException("target and handler must not be null");
        }
        final boolean isStatic = Modifier.isStatic(target.getModifiers());
        final MethodHooker hooker = new MethodHooker(handler, isStatic);
        final Method cb = MethodHooker.class.getDeclaredMethod("callback", Object[].class);
        final Method backup = nativeHookMethod(target, hooker, cb);
        if (backup == null) {
            throw new IllegalStateException("LSPlant hook failed for " + target);
        }
        hooker.backup = backup;
        nativeDeoptimize(target);
        return backup;
    }

    public Method hookConstructor(Constructor<?> target, InvocationHandler handler) throws Throwable {
        if (target == null || handler == null) {
            throw new IllegalArgumentException("constructor target and handler must not be null");
        }
        final MethodHooker hooker = new MethodHooker(handler, false);
        final Method cb = MethodHooker.class.getDeclaredMethod("callback", Object[].class);
        final Method backup = nativeHookMember(target, hooker, cb);
        if (backup == null) {
            throw new IllegalStateException("LSPlant constructor hook failed for " + target);
        }
        hooker.backup = backup;
        nativeDeoptimizeMember(target);
        return backup;
    }

    public void deoptimize(Method target) {
        if (target != null) {
            nativeDeoptimize(target);
        }
    }

    public void deoptimize(Member target) {
        if (target != null) {
            nativeDeoptimizeMember(target);
        }
    }

    // -------------------------------------------------------------------------
    // Built-in Cross-Version DEX Anchor Finders (reusable by ANY hotpatch!)
    // -------------------------------------------------------------------------

    public String getApkFingerprint(Application app) {
        if (app == null) return "";
        try {
            final File f = new File(app.getApplicationInfo().sourceDir);
            return f.length() + "_" + f.lastModified();
        } catch (Throwable ignored) {
            return "";
        }
    }

    public String findClassByString(String apkPath, String classPrefixDot, String anchorString) {
        if (apkPath == null || anchorString == null) return null;
        final String prefixDesc = (classPrefixDot != null && !classPrefixDot.isEmpty())
                ? "L" + classPrefixDot.replace('.', '/') : "L";
        try (ZipFile zip = new ZipFile(apkPath)) {
            final Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                final ZipEntry ent = entries.nextElement();
                final String name = ent.getName();
                if (!name.startsWith("classes") || !name.endsWith(".dex") || name.contains("/")) continue;
                final byte[] dex = readZipEntry(zip, ent);
                final String hit = dexFindClassByString(dex, prefixDesc, anchorString);
                if (hit != null) return hit;
            }
        } catch (Throwable t) {
            Log.w(TAG, "findClassByString failed: " + t.getMessage());
        }
        return null;
    }

    public String findMethodByString(
            String apkPath,
            String classPrefixDot,
            String anchorString,
            String protoOrNull,
            Boolean wantStaticOrNull) {
        if (apkPath == null || anchorString == null) return null;
        final String prefixDesc = (classPrefixDot != null && !classPrefixDot.isEmpty())
                ? "L" + classPrefixDot.replace('.', '/') : "L";
        try (ZipFile zip = new ZipFile(apkPath)) {
            final Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                final ZipEntry ent = entries.nextElement();
                final String name = ent.getName();
                if (!name.startsWith("classes") || !name.endsWith(".dex") || name.contains("/")) continue;
                final byte[] dex = readZipEntry(zip, ent);
                final String hit = dexFindMethodByString(dex, prefixDesc, anchorString, protoOrNull, wantStaticOrNull);
                if (hit != null) return hit;
            }
        } catch (Throwable t) {
            Log.w(TAG, "findMethodByString failed: " + t.getMessage());
        }
        return null;
    }

    public List<String> findMethodsCalling(
            String apkPath,
            String ownerDot,
            String targetOwnerDot,
            String targetMethodName,
            String targetProtoOrNull) {
        final List<String> results = new ArrayList<String>();
        if (apkPath == null || ownerDot == null || targetOwnerDot == null || targetMethodName == null) {
            return results;
        }
        final String ownerDesc = "L" + ownerDot.replace('.', '/') + ";";
        final String targetOwnerDesc = "L" + targetOwnerDot.replace('.', '/') + ";";
        try (ZipFile zip = new ZipFile(apkPath)) {
            final Enumeration<? extends ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                final ZipEntry ent = entries.nextElement();
                final String name = ent.getName();
                if (!name.startsWith("classes") || !name.endsWith(".dex") || name.contains("/")) continue;
                final byte[] dex = readZipEntry(zip, ent);
                dexFindMethodsCalling(dex, ownerDesc, targetOwnerDesc, targetMethodName, targetProtoOrNull, results);
                if (!results.isEmpty()) break;
            }
        } catch (Throwable t) {
            Log.w(TAG, "findMethodsCalling failed: " + t.getMessage());
        }
        return results;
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

    private static String dexTypeToDot(String desc) {
        if (desc.startsWith("L") && desc.endsWith(";")) {
            return desc.substring(1, desc.length() - 1).replace('/', '.');
        }
        return desc;
    }

    private static String readDexString(byte[] data, int off) {
        int p = off;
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

    private static String getProtoSignature(ByteBuffer bb, int protoOff, int protoIdx, String[] types) {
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

    private static boolean codeContainsConstString(ByteBuffer bb, int codeOff, int strIdx) {
        if (codeOff == 0) return false;
        final int insnsSize = bb.getInt(codeOff + 12);
        final int start = codeOff + 16;
        int i = 0;
        while (i < insnsSize) {
            final int op = bb.getShort(start + i * 2) & 0xff;
            if (op == 0x1a && i + 1 < insnsSize) {
                if ((bb.getShort(start + (i + 1) * 2) & 0xffff) == strIdx) return true;
                i += 2;
            } else if (op == 0x1b && i + 2 < insnsSize) {
                if (bb.getInt(start + (i + 1) * 2) == strIdx) return true;
                i += 3;
            } else {
                i += 1;
            }
        }
        return false;
    }

    private static String dexFindClassByString(byte[] data, String prefixDesc, String anchor) {
        final ByteBuffer bb = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        if (data.length < 112 || data[0] != 'd' || data[1] != 'e' || data[2] != 'x') return null;
        final int strCnt = bb.getInt(56);
        final int strOff = bb.getInt(60);
        final int typeCnt = bb.getInt(64);
        final int typeOff = bb.getInt(68);
        final int classCnt = bb.getInt(96);
        final int classOff = bb.getInt(100);
        int anchorIdx = -1;
        final int[] strDataOff = new int[strCnt];
        for (int i = 0; i < strCnt; i++) {
            strDataOff[i] = bb.getInt(strOff + i * 4);
            if (anchorIdx < 0 && anchor.equals(readDexString(data, strDataOff[i]))) {
                anchorIdx = i;
            }
        }
        if (anchorIdx < 0) return null;
        final String[] types = new String[typeCnt];
        for (int i = 0; i < typeCnt; i++) {
            types[i] = readDexString(data, strDataOff[bb.getInt(typeOff + i * 4)]);
        }
        for (int i = 0; i < classCnt; i++) {
            final int base = classOff + i * 32;
            final String cname = types[bb.getInt(base)];
            final int cDataOff = bb.getInt(base + 24);
            if (cDataOff == 0 || !cname.startsWith(prefixDesc)) continue;
            final int[] pos = new int[]{cDataOff};
            final int sf = readUleb(data, pos);
            final int inf = readUleb(data, pos);
            final int dm = readUleb(data, pos);
            final int vm = readUleb(data, pos);
            for (int k = 0; k < sf + inf; k++) { readUleb(data, pos); readUleb(data, pos); }
            for (int k = 0; k < dm + vm; k++) {
                readUleb(data, pos);
                readUleb(data, pos);
                if (codeContainsConstString(bb, readUleb(data, pos), anchorIdx)) {
                    return dexTypeToDot(cname);
                }
            }
        }
        return null;
    }

    private static String dexFindMethodByString(
            byte[] data, String prefixDesc, String anchor, String protoOrNull, Boolean wantStaticOrNull) {
        final ByteBuffer bb = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        if (data.length < 112 || data[0] != 'd' || data[1] != 'e' || data[2] != 'x') return null;
        final int strCnt = bb.getInt(56);
        final int strOff = bb.getInt(60);
        final int typeCnt = bb.getInt(64);
        final int typeOff = bb.getInt(68);
        final int protoOff = bb.getInt(76);
        final int methodOff = bb.getInt(92);
        final int classCnt = bb.getInt(96);
        final int classOff = bb.getInt(100);
        int anchorIdx = -1;
        final int[] strDataOff = new int[strCnt];
        for (int i = 0; i < strCnt; i++) {
            strDataOff[i] = bb.getInt(strOff + i * 4);
            if (anchorIdx < 0 && anchor.equals(readDexString(data, strDataOff[i]))) {
                anchorIdx = i;
            }
        }
        if (anchorIdx < 0) return null;
        final String[] types = new String[typeCnt];
        for (int i = 0; i < typeCnt; i++) {
            types[i] = readDexString(data, strDataOff[bb.getInt(typeOff + i * 4)]);
        }
        for (int i = 0; i < classCnt; i++) {
            final int base = classOff + i * 32;
            final String cname = types[bb.getInt(base)];
            final int cDataOff = bb.getInt(base + 24);
            if (cDataOff == 0 || !cname.startsWith(prefixDesc)) continue;
            final int[] pos = new int[]{cDataOff};
            final int sf = readUleb(data, pos);
            final int inf = readUleb(data, pos);
            final int dm = readUleb(data, pos);
            final int vm = readUleb(data, pos);
            for (int k = 0; k < sf + inf; k++) { readUleb(data, pos); readUleb(data, pos); }
            for (int g = 0; g < 2; g++) {
                final int cnt = (g == 0) ? dm : vm;
                int midx = 0;
                for (int k = 0; k < cnt; k++) {
                    midx += readUleb(data, pos);
                    final int acc = readUleb(data, pos);
                    final int codeOff = readUleb(data, pos);
                    if (codeOff == 0) continue;
                    if (wantStaticOrNull != null && ((acc & Modifier.STATIC) != 0) != wantStaticOrNull.booleanValue()) {
                        continue;
                    }
                    final int mBase = methodOff + midx * 8;
                    if (protoOrNull != null) {
                        final int pIdx = bb.getShort(mBase + 2) & 0xffff;
                        if (!protoOrNull.equals(getProtoSignature(bb, protoOff, pIdx, types))) continue;
                    }
                    if (codeContainsConstString(bb, codeOff, anchorIdx)) {
                        final int nIdx = bb.getInt(mBase + 4);
                        return dexTypeToDot(cname) + "#" + readDexString(data, strDataOff[nIdx]);
                    }
                }
            }
        }
        return null;
    }

    private static void dexFindMethodsCalling(
            byte[] data, String ownerDesc, String targetOwnerDesc, String targetName,
            String targetProtoOrNull, List<String> out) {
        final ByteBuffer bb = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        if (data.length < 112 || data[0] != 'd' || data[1] != 'e' || data[2] != 'x') return;
        final int strCnt = bb.getInt(56);
        final int strOff = bb.getInt(60);
        final int typeCnt = bb.getInt(64);
        final int typeOff = bb.getInt(68);
        final int protoOff = bb.getInt(76);
        final int methodOff = bb.getInt(92);
        final int classCnt = bb.getInt(96);
        final int classOff = bb.getInt(100);
        final int[] strDataOff = new int[strCnt];
        for (int i = 0; i < strCnt; i++) strDataOff[i] = bb.getInt(strOff + i * 4);
        final String[] types = new String[typeCnt];
        for (int i = 0; i < typeCnt; i++) types[i] = readDexString(data, strDataOff[bb.getInt(typeOff + i * 4)]);
        for (int i = 0; i < classCnt; i++) {
            final int base = classOff + i * 32;
            if (!ownerDesc.equals(types[bb.getInt(base)])) continue;
            final int cDataOff = bb.getInt(base + 24);
            if (cDataOff == 0) return;
            final int[] pos = new int[]{cDataOff};
            final int sf = readUleb(data, pos);
            final int inf = readUleb(data, pos);
            final int dm = readUleb(data, pos);
            final int vm = readUleb(data, pos);
            for (int k = 0; k < sf + inf; k++) { readUleb(data, pos); readUleb(data, pos); }
            for (int g = 0; g < 2; g++) {
                final int cnt = (g == 0) ? dm : vm;
                int midx = 0;
                for (int k = 0; k < cnt; k++) {
                    midx += readUleb(data, pos);
                    readUleb(data, pos);
                    final int codeOff = readUleb(data, pos);
                    if (codeOff == 0) continue;
                    final int insnsSize = bb.getInt(codeOff + 12);
                    final int start = codeOff + 16;
                    int p = 0;
                    while (p < insnsSize) {
                        final int op = bb.getShort(start + p * 2) & 0xff;
                        if (((op >= 0x6e && op <= 0x72) || (op >= 0x74 && op <= 0x78)) && p + 2 < insnsSize) {
                            final int cid = bb.getShort(start + (p + 1) * 2) & 0xffff;
                            final int cmBase = methodOff + cid * 8;
                            if (targetOwnerDesc.equals(types[bb.getShort(cmBase) & 0xffff])
                                    && targetName.equals(readDexString(data, strDataOff[bb.getInt(cmBase + 4)]))) {
                                final boolean protoOk = (targetProtoOrNull == null)
                                        || targetProtoOrNull.equals(
                                                getProtoSignature(bb, protoOff, bb.getShort(cmBase + 2) & 0xffff, types));
                                if (protoOk) {
                                    final int mBase = methodOff + midx * 8;
                                    final String mn = readDexString(data, strDataOff[bb.getInt(mBase + 4)]);
                                    final String mp = getProtoSignature(bb, protoOff, bb.getShort(mBase + 2) & 0xffff, types);
                                    out.add(mn + mp);
                                    break;
                                }
                            }
                            p += 3;
                        } else {
                            p += 1;
                        }
                    }
                }
            }
            return;
        }
    }

    /**
     * Loads a hot-update DEX buffer in memory and invokes its entry class:
     *   public static void onLoad(Object bridge, Object app, String enabledFeaturesCsv)
     */
    public static boolean loadDexPatch(
            byte[] dexBytes,
            ClassLoader appLoader,
            Object app,
            String patchId,
            String entryClassName,
            String enabledFeaturesCsv) {
        if (dexBytes == null || dexBytes.length == 0 || entryClassName == null || entryClassName.isEmpty()) {
            Log.w(TAG, "skip invalid dex patch: " + patchId);
            return false;
        }
        try {
            final ClassLoader parent = (appLoader != null) ? appLoader : WhiteHookBridge.class.getClassLoader();
            final InMemoryDexClassLoader loader =
                    new InMemoryDexClassLoader(ByteBuffer.wrap(dexBytes), parent);
            final Class<?> entryCls = loader.loadClass(entryClassName);
            final Method onLoad = entryCls.getMethod("onLoad", Object.class, Object.class, String.class);
            final WhiteHookBridge bridge = new WhiteHookBridge(patchId, enabledFeaturesCsv);
            onLoad.invoke(null, bridge, app, enabledFeaturesCsv != null ? enabledFeaturesCsv : "");
            Log.i(TAG, "loaded hotpatch dex: id=" + patchId + " entry=" + entryClassName);
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "failed to load hotpatch dex id=" + patchId + " entry=" + entryClassName, t);
            return false;
        }
    }
}
