package tinydroid;

import android.app.IApplicationThread;
import android.app.IServiceConnection;
import android.appwidget.*;
import android.content.*;
import android.os.IBinder;
import android.widget.RemoteViews;
import android.content.pm.*;
import android.content.res.*;
import android.os.*;
import android.util.*;
import com.android.internal.R;
import com.android.internal.appwidget.IAppWidgetHost;
import com.android.internal.appwidget.IAppWidgetService;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Widgets for the home screen. This one has no place for them, but apps look at their own: which ones there are and how large, to show them or to offer them. Nobody has put one
 * anywhere, so none of them has a number.
 */
public abstract class Widgets extends IAppWidgetService.Stub {
    // ---- state ----
    private static final AtomicInteger nextId = new AtomicInteger(1000);
    private static final HashMap<Integer, ComponentName> binding = new HashMap<>();   // appWidgetId -> provider
    private static final HashMap<Integer, Bundle> options = new HashMap<>();          // appWidgetId -> options
    private static final HashMap<Integer, RemoteViews> views = new HashMap<>();        // appWidgetId -> last RemoteViews
    private static final HashMap<Integer, String> idHost = new HashMap<>();           // appWidgetId -> host key
    private static final HashMap<String, IAppWidgetHost> hosts = new HashMap<>();     // host key -> host callback
    private static final HashMap<String, HashSet<Integer>> hostIds = new HashMap<>(); // host key -> allocated ids

    private static String hostKey(String pkg, int host) { return pkg + ":" + host; }

    // ---- enumeration ----
    public ParceledListSlice getInstalledProvidersForProfile(int category, int profile, String pkg) {
        ArrayList<AppWidgetProviderInfo> l = new ArrayList<>();
        PackageParser.Package me = Pm.get().app;
        if (me == null || !(pkg == null || pkg.equals(me.packageName))) return new ParceledListSlice<>(l);
        collect(me, l, category);
        if (Pm.get().sees()) for (Apps.App a : Apps.list()) {
            if (a.pkg.equals(me.packageName)) continue;
            PackageParser.Package p = Pm.get().pkg(a.pkg);
            if (p != null) collect(p, l, category);
        }
        return new ParceledListSlice<>(l);
    }

    private static void collect(PackageParser.Package p, ArrayList<AppWidgetProviderInfo> l, int category) {
        if (p == null || p.receivers == null) return;
        for (PackageParser.Activity r : p.receivers) {
            boolean has = false;
            if (r.intents != null) for (IntentFilter f : r.intents) if (f.hasAction(AppWidgetManager.ACTION_APPWIDGET_UPDATE)) { has = true; break; }
            if (!has) continue;
            ActivityInfo ai = PackageParser.generateActivityInfo(r, PackageManager.GET_META_DATA, Pm.get().st, 0);
            if (ai.applicationInfo == null) ai.applicationInfo = PackageParser.generateApplicationInfo(p, 0, Pm.get().st, 0);
            AppWidgetProviderInfo i = read(ai);
            if (i != null && (i.widgetCategory & category) != 0) l.add(i);
        }
    }

    private static AppWidgetProviderInfo read(ActivityInfo a) {
        if (a == null || a.metaData == null) return null;
        int resId = a.metaData.getInt(AppWidgetManager.META_DATA_APPWIDGET_PROVIDER);
        if (resId == 0) return null;
        Resources res = resourcesFor(a.applicationInfo);
        if (res == null) return null;
        try (XmlResourceParser p = res.getXml(resId)) {
            if (p == null) return null;
            for (int t = p.next(); t != XmlResourceParser.START_TAG; t = p.next()) if (t == XmlResourceParser.END_DOCUMENT) return null;
            if (!"appwidget-provider".equals(p.getName())) return null;
            AppWidgetProviderInfo i = new AppWidgetProviderInfo(); i.provider = new ComponentName(a.packageName, a.name); i.providerInfo = a;
            TypedArray s = res.obtainAttributes(Xml.asAttributeSet(p), R.styleable.AppWidgetProviderInfo);
            TypedValue v;
            i.minWidth = (v = s.peekValue(R.styleable.AppWidgetProviderInfo_minWidth)) == null ? 0 : v.data; i.minHeight = (v = s.peekValue(R.styleable.AppWidgetProviderInfo_minHeight)) == null ? 0 : v.data;
            i.minResizeWidth = (v = s.peekValue(R.styleable.AppWidgetProviderInfo_minResizeWidth)) == null ? i.minWidth : v.data; i.minResizeHeight = (v = s.peekValue(R.styleable.AppWidgetProviderInfo_minResizeHeight)) == null ? i.minHeight : v.data;
            i.updatePeriodMillis = s.getInt(R.styleable.AppWidgetProviderInfo_updatePeriodMillis, 0);
            i.initialLayout = s.getResourceId(R.styleable.AppWidgetProviderInfo_initialLayout, 0); i.initialKeyguardLayout = s.getResourceId(R.styleable.AppWidgetProviderInfo_initialKeyguardLayout, 0);
            String c = s.getString(R.styleable.AppWidgetProviderInfo_configure); if (c != null) i.configure = new ComponentName(a.packageName, c);
            CharSequence lbl = a.nonLocalizedLabel;
            if (lbl == null && a.applicationInfo != null) lbl = a.applicationInfo.nonLocalizedLabel;
            i.label = lbl != null ? lbl.toString() : a.packageName;
            i.icon = a.getIconResource();
            i.previewImage = s.getResourceId(R.styleable.AppWidgetProviderInfo_previewImage, 0);
            i.autoAdvanceViewId = s.getResourceId(R.styleable.AppWidgetProviderInfo_autoAdvanceViewId, -1); i.resizeMode = s.getInt(R.styleable.AppWidgetProviderInfo_resizeMode, 0);
            i.widgetCategory = s.getInt(R.styleable.AppWidgetProviderInfo_widgetCategory, AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN); i.widgetFeatures = s.getInt(R.styleable.AppWidgetProviderInfo_widgetFeatures, 0);
            s.recycle();
            return i;
        } catch (java.io.IOException | org.xmlpull.v1.XmlPullParserException | RuntimeException e) { Log.w("tinydroid", "widget " + a.name, e); return null; }
    }

    private static Resources resourcesFor(ApplicationInfo ai) {
        if (ai == null || ai.sourceDir == null) return null;
        try {
            AssetManager.Builder b = new AssetManager.Builder().addApkAssets(ApkAssets.loadFromPath("/system/framework/framework-res.apk", ApkAssets.PROPERTY_SYSTEM));
            for (String s : Bundles.parts(ai.sourceDir)) b.addApkAssets(ApkAssets.loadFromPath(s));
            AssetManager am = b.build();
            DisplayMetrics dm = new DisplayMetrics();
            int[] d = Sys.display();
            dm.setToDefaults();
            dm.densityDpi = d[2]; dm.density = dm.scaledDensity = d[2] / 160f; dm.widthPixels = d[0]; dm.heightPixels = d[1]; dm.xdpi = dm.ydpi = d[2];
            return new Resources(am, dm, new Configuration(Boot.config()));
        } catch (Throwable e) { Log.w("tinydroid", "widget resources " + (ai.packageName == null ? "?" : ai.packageName), e); return null; }
    }

    // ---- provider lookup ----
    private static AppWidgetProviderInfo findProviderInfo(ComponentName provider) {
        if (provider == null) return null;
        PackageParser.Package me = Pm.get().app;
        if (me != null && provider.getPackageName().equals(me.packageName) && me.receivers != null) {
            for (PackageParser.Activity r : me.receivers) {
                if (!r.info.name.equals(provider.getClassName())) continue;
                ActivityInfo ai = PackageParser.generateActivityInfo(r, PackageManager.GET_META_DATA, Pm.get().st, 0);
                if (ai.applicationInfo == null) ai.applicationInfo = PackageParser.generateApplicationInfo(me, 0, Pm.get().st, 0);
                AppWidgetProviderInfo i = read(ai);
                if (i != null) return i;
            }
        }
        if (Pm.get().sees()) for (Apps.App a : Apps.list()) {
            if (!a.pkg.equals(provider.getPackageName())) continue;
            PackageParser.Package p = Pm.get().pkg(a.pkg);
            if (p == null || p.receivers == null) continue;
            for (PackageParser.Activity r : p.receivers) {
                if (!r.info.name.equals(provider.getClassName())) continue;
                ActivityInfo ai = PackageParser.generateActivityInfo(r, PackageManager.GET_META_DATA, Pm.get().st, 0);
                if (ai.applicationInfo == null) ai.applicationInfo = PackageParser.generateApplicationInfo(p, 0, Pm.get().st, 0);
                AppWidgetProviderInfo i = read(ai);
                if (i != null) return i;
            }
        }
        return null;
    }

    // ---- ids ----
    public int[] getAppWidgetIds(ComponentName p) {
        ArrayList<Integer> l = new ArrayList<>();
        for (java.util.Map.Entry<Integer, ComponentName> e : binding.entrySet()) if (p.equals(e.getValue())) l.add(e.getKey());
        int[] r = new int[l.size()];
        for (int i = 0; i < r.length; i++) r[i] = l.get(i);
        return r;
    }

    public int[] getAppWidgetIdsForHost(String pkg, int host) {
        String key = hostKey(pkg, host);
        HashSet<Integer> s = hostIds.get(key);
        ArrayList<Integer> l = new ArrayList<>();
        if (s != null) for (int id : s) l.add(id);
        int[] r = new int[l.size()];
        for (int i = 0; i < r.length; i++) r[i] = l.get(i);
        return r;
    }

    public int allocateAppWidgetId(String callingPackage, int hostId) {
        int id = nextId.incrementAndGet();
        String key = hostKey(callingPackage, hostId);
        synchronized (binding) {
            binding.put(id, null);
            idHost.put(id, key);
            HashSet<Integer> s = hostIds.get(key);
            if (s == null) { s = new HashSet<>(); hostIds.put(key, s); }
            s.add(id);
        }
        return id;
    }

    public void deleteAppWidgetId(String callingPackage, int appWidgetId) {
        synchronized (binding) {
            binding.remove(appWidgetId);
            options.remove(appWidgetId);
            views.remove(appWidgetId);
            String key = idHost.remove(appWidgetId);
            if (key != null) { HashSet<Integer> s = hostIds.get(key); if (s != null) s.remove(appWidgetId); }
        }
        // notify hosts
        for (IAppWidgetHost h : new ArrayList<>(hosts.values())) try { h.appWidgetRemoved(appWidgetId); } catch (RemoteException e) { }
    }

    public void deleteHost(String callingPackage, int hostId) {
        String key = hostKey(callingPackage, hostId);
        synchronized (binding) {
            HashSet<Integer> s = hostIds.remove(key);
            if (s != null) for (int id : s) { binding.remove(id); options.remove(id); views.remove(id); idHost.remove(id); }
        }
        hosts.remove(key);
    }

    public void deleteAllHosts() {
        synchronized (binding) {
            binding.clear(); options.clear(); views.clear(); idHost.clear(); hostIds.clear();
        }
        hosts.clear();
    }

    // ---- binding ----
    public boolean bindAppWidgetId(String callingPackage, int appWidgetId, int userId, ComponentName provider, Bundle optionsBundle) {
        if (provider == null) return false;
        AppWidgetProviderInfo info = findProviderInfo(provider);
        RemoteViews initial = null;
        if (info != null && info.initialLayout != 0) initial = new RemoteViews(provider.getPackageName(), info.initialLayout);
        synchronized (binding) {
            binding.put(appWidgetId, provider);
            if (optionsBundle != null) options.put(appWidgetId, new Bundle(optionsBundle));
            else if (!options.containsKey(appWidgetId)) options.put(appWidgetId, new Bundle());
            if (initial != null) views.put(appWidgetId, initial);
        }
        // deliver initial RemoteViews to any listening host
        if (initial != null) for (IAppWidgetHost h : new ArrayList<>(hosts.values())) try { h.updateAppWidget(appWidgetId, initial); } catch (RemoteException e) { }
        // The digital clock provider builds its RemoteViews in a private static relayoutWidget(Context, AppWidgetManager, int, Bundle), which does not need its DataModel (unlike
        // onReceive, which crashes when the clock app is not running). Call it directly with the clock's own context and class loader, so its resources and classes resolve.
        if ("com.android.deskclock".equals(provider.getPackageName()) && provider.getClassName().contains("Digital")) {
            try {
                android.content.Context ctx = Boot.thread.getApplication().createPackageContext("com.android.deskclock", Context.CONTEXT_INCLUDE_CODE | Context.CONTEXT_IGNORE_SECURITY);
                if (ctx == null) throw new IllegalStateException("no context for com.android.deskclock");
                Class<?> cls = Class.forName("com.android.alarmclock.DigitalAppWidgetProvider", true, ctx.getClassLoader());
                java.lang.reflect.Method m = cls.getDeclaredMethod("relayoutWidget", android.content.Context.class, AppWidgetManager.class, int.class, android.os.Bundle.class);
                m.setAccessible(true);
                AppWidgetManager mgr = AppWidgetManager.getInstance(ctx);
                m.invoke(null, ctx, mgr, appWidgetId, new android.os.Bundle());
                Log.i("tinydroid", "deskclock widget " + appWidgetId + " laid out");
            } catch (Throwable e) { Log.w("tinydroid", "relayoutWidget failed", e); }
        }
        return true;
    }

    public boolean hasBindAppWidgetPermission(String callingPackage, int userId) { return true; }
    public AppWidgetProviderInfo getAppWidgetInfo(String callingPackage, int appWidgetId) {
        ComponentName provider;
        synchronized (binding) { provider = binding.get(appWidgetId); }
        if (provider == null) return null;
        return findProviderInfo(provider);
    }

    // ---- options ----
    public Bundle getAppWidgetOptions(String callingPackage, int appWidgetId) {
        synchronized (binding) { Bundle b = options.get(appWidgetId); return b == null ? new Bundle() : new Bundle(b); }
    }

    public void updateAppWidgetOptions(String callingPackage, int appWidgetId, Bundle newOptions) {
        synchronized (binding) {
            if (newOptions != null) options.put(appWidgetId, new Bundle(newOptions));
        }
    }

    // ---- listening ----
    public RemoteViews getAppWidgetViews(String callingPackage, int appWidgetId) {
        synchronized (binding) { return views.get(appWidgetId); }
    }

    public ParceledListSlice startListening(IAppWidgetHost host, String callingPackage, int hostId, int[] appWidgetIds) {
        String key = hostKey(callingPackage, hostId);
        if (host != null) hosts.put(key, host);
        // Pending host updates: what arrived while the host was not listening (the host applies them itself)
        ArrayList<PendingHostUpdate> updates = new ArrayList<>();
        HashSet<Integer> ids = new HashSet<>();
        if (appWidgetIds != null) for (int id : appWidgetIds) ids.add(id);
        synchronized (binding) {
            for (java.util.Map.Entry<Integer, String> e : idHost.entrySet()) if (key.equals(e.getValue())) ids.add(e.getKey());
            for (int id : ids) {
                RemoteViews rv = views.get(id);
                if (rv != null) updates.add(PendingHostUpdate.updateAppWidget(id, rv));
            }
        }
        return new ParceledListSlice<>(updates);
    }

    public void stopListening(String callingPackage, int hostId) {
        hosts.remove(hostKey(callingPackage, hostId));
    }

    // ---- updates ----
    public void updateAppWidgetIds(String callingPackage, int[] appWidgetIds, RemoteViews viewsIn) {
        if (appWidgetIds == null || viewsIn == null) return;
        for (int id : appWidgetIds) {
            synchronized (binding) { views.put(id, viewsIn); }
            for (IAppWidgetHost h : new ArrayList<>(hosts.values())) try { h.updateAppWidget(id, viewsIn); } catch (RemoteException e) { }
        }
    }

    public void partiallyUpdateAppWidgetIds(String callingPackage, int[] appWidgetIds, RemoteViews viewsIn) {
        updateAppWidgetIds(callingPackage, appWidgetIds, viewsIn);
    }

    public void updateAppWidgetProvider(ComponentName provider, RemoteViews viewsIn) {
        if (provider == null || viewsIn == null) return;
        ArrayList<Integer> targets = new ArrayList<>();
        synchronized (binding) { for (java.util.Map.Entry<Integer, ComponentName> e : binding.entrySet()) if (provider.equals(e.getValue())) targets.add(e.getKey()); }
        if (!targets.isEmpty()) {
            int[] ids = new int[targets.size()];
            for (int i = 0; i < ids.length; i++) ids[i] = targets.get(i);
            updateAppWidgetIds(null, ids, viewsIn);
        }
    }

    public void updateAppWidgetOptions(int appWidgetId, Bundle optionsIn) { updateAppWidgetOptions(null, appWidgetId, optionsIn); }

    public void notifyAppWidgetViewDataChanged(String callingPackage, int[] appWidgetIds, int viewId) {
        if (appWidgetIds == null) return;
        for (int id : appWidgetIds) for (IAppWidgetHost h : new ArrayList<>(hosts.values())) try { h.viewDataChanged(id, viewId); } catch (RemoteException e) { }
    }

    public void noteAppWidgetTapped(String callingPackage, int appWidgetId) { }

    // ---- pinning ----
    public boolean isRequestPinAppWidgetSupported() { return false; }
    public boolean requestPinAppWidget(ComponentName provider, Bundle extras, IntentSender successCallback) { return false; }

    // ---- misc / stubs ----
    public android.content.IntentSender createAppWidgetConfigIntentSender(String callingPackage, int appWidgetId, int intentFlags) { return null; }
    public boolean bindRemoteViewsService(String callingPackage, int appWidgetId, Intent intent, IApplicationThread connection, IBinder connectionToken, IServiceConnection serviceConnection, int flags) { return false; }
    public boolean isBoundWidgetPackage(String callingPackage, int appWidgetId) { return false; }
    public void setBindAppWidgetPermission(String callingPackage, int userId, boolean permission) { }
}