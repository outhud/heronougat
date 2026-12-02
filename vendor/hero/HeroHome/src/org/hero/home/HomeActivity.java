package org.hero.home;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.StateListDrawable;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.TypedValue;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.TextClock;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.FileReader;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * HTC Hero ROM 2 home screen: clock, system facts (refreshed every 5 s) and the launchable apps.
 * Stage 6: file and PackageManager work runs on a background thread (boot 14: a /proc read on the main
 * thread was a StrictMode violation on this eng build); the app list reloads when user 0 unlocks and when
 * packages change (before the unlock only direct-boot-aware apps resolve); the list works with touch,
 * the trackball and the keys.
 */
public class HomeActivity extends Activity {
    private static final String TAG = "HeroHome";
    private static final int BG = 0xff101410, FG = 0xffe6eae1, MUTED = 0xff98a291, ACCENT = 0xffa4c639;
    private final Handler mMain = new Handler();
    private HandlerThread mWorkerThread;
    private Handler mWorker;
    private TextView mFacts;
    private ListView mList;
    private ArrayAdapter<String> mAdapter;
    private final List<ComponentName> mApps = new ArrayList<>();
    private boolean mResumed;

    private TextView text(float sp, int color) {
        TextView t = new TextView(this);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        return t;
    }

    private final BroadcastReceiver mReload = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            Log.i(TAG, "reload apps: " + i.getAction());
            loadApps();
        }
    };

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        mWorkerThread = new HandlerThread("HeroHome-worker");
        mWorkerThread.start();
        mWorker = new Handler(mWorkerThread.getLooper());

        float dp = getResources().getDisplayMetrics().density;
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(BG);
        int pad = (int) (12 * dp);
        root.setPadding(pad, pad, pad, pad);

        TextClock clock = new TextClock(this);
        clock.setFormat24Hour("HH:mm");
        clock.setFormat12Hour("HH:mm");
        clock.setTextSize(TypedValue.COMPLEX_UNIT_SP, 54);
        clock.setTextColor(FG);
        clock.setTypeface(Typeface.create("sans-serif-light", Typeface.NORMAL));
        root.addView(clock);

        TextClock date = new TextClock(this);
        date.setFormat24Hour("EEEE d MMMM yyyy");
        date.setFormat12Hour("EEEE d MMMM yyyy");
        date.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        date.setTextColor(MUTED);
        root.addView(date);

        TextView title = text(17, ACCENT);
        title.setText("HTC Hero · Android " + Build.VERSION.RELEASE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setPadding(0, pad, 0, 0);
        root.addView(title);

        mFacts = text(13, FG);
        mFacts.setTypeface(Typeface.MONOSPACE);
        root.addView(mFacts);

        TextView apps = text(13, MUTED);
        apps.setText("APPS");
        apps.setLetterSpacing(0.1f);
        apps.setPadding(0, pad, 0, pad / 2);
        root.addView(apps);

        final int rowMin = (int) (48 * dp);
        mList = new ListView(this);
        mAdapter = new ArrayAdapter<String>(this, android.R.layout.simple_list_item_1) {
            @Override
            public View getView(int pos, View convert, ViewGroup parent) {
                TextView v = (TextView) super.getView(pos, convert, parent);
                v.setTextColor(FG);
                v.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
                v.setMinHeight(rowMin);
                return v;
            }
        };
        mList.setAdapter(mAdapter);
        // a pressed row turns bright, a trackball-selected row grey: visible on this panel, and a clear
        // target for the webcam's touch-to-photon measurement (stage 6, latency.sh)
        StateListDrawable sel = new StateListDrawable();
        sel.addState(new int[] { android.R.attr.state_pressed }, new ColorDrawable(ACCENT));
        sel.addState(new int[] { android.R.attr.state_focused }, new ColorDrawable(0xff3a4636));
        sel.addState(new int[] { android.R.attr.state_selected }, new ColorDrawable(0xff3a4636));
        mList.setSelector(sel);
        // trackball and D-pad: the list takes focus and shows its selector; centre/enter opens the row
        mList.setFocusable(true);
        mList.setFocusableInTouchMode(false);
        mList.setItemsCanFocus(false);
        mList.setOnItemClickListener(new AdapterView.OnItemClickListener() {
            @Override
            public void onItemClick(AdapterView<?> p, View v, int pos, long id) {
                launch(pos);
            }
        });
        root.addView(mList, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        setContentView(root);
        mList.requestFocus();

        IntentFilter f = new IntentFilter();
        f.addAction(Intent.ACTION_USER_UNLOCKED);
        f.addAction(Intent.ACTION_BOOT_COMPLETED);
        f.addAction(Intent.ACTION_LOCKED_BOOT_COMPLETED);
        registerReceiver(mReload, f);
        IntentFilter pf = new IntentFilter();
        pf.addAction(Intent.ACTION_PACKAGE_ADDED);
        pf.addAction(Intent.ACTION_PACKAGE_REMOVED);
        pf.addAction(Intent.ACTION_PACKAGE_CHANGED);
        pf.addAction(Intent.ACTION_PACKAGE_REPLACED);
        pf.addDataScheme("package");
        registerReceiver(mReload, pf);
        loadApps();
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(mReload);
        mWorkerThread.quitSafely();
        super.onDestroy();
    }

    private void launch(int pos) {
        if (pos < 0 || pos >= mApps.size()) return;
        Intent i = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
                .setComponent(mApps.get(pos)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        Log.i(TAG, "launch " + mApps.get(pos).flattenToShortString());
        startActivity(i);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent e) {
        // the keypad's call key, and a trackball press that reaches the activity, open the selected row
        if (keyCode == KeyEvent.KEYCODE_CALL || keyCode == KeyEvent.KEYCODE_DPAD_CENTER
                || keyCode == KeyEvent.KEYCODE_ENTER) {
            int pos = mList.getSelectedItemPosition();
            if (pos != AdapterView.INVALID_POSITION) { launch(pos); return true; }
        }
        return super.onKeyDown(keyCode, e);
    }

    private final Runnable mTick = new Runnable() {
        @Override
        public void run() {
            final String s = facts();   // worker thread: /proc reads
            mMain.post(new Runnable() {
                @Override
                public void run() {
                    mFacts.setText(s);
                    if (mResumed) mWorker.postDelayed(mTick, 5000);
                }
            });
        }
    };

    @Override
    protected void onResume() {
        super.onResume();
        mResumed = true;
        mWorker.removeCallbacks(mTick);
        mWorker.post(mTick);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mResumed = false;
        mWorker.removeCallbacks(mTick);
    }

    @Override
    public void onBackPressed() {
        // the home screen stays
    }

    /** PackageManager query and label loading on the worker thread; the adapter is updated on the main one. */
    private void loadApps() {
        mWorker.post(new Runnable() {
            @Override
            public void run() {
                PackageManager pm = getPackageManager();
                List<ResolveInfo> ris = pm.queryIntentActivities(
                        new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER), 0);
                List<ResolveInfo> sorted = new ArrayList<>(ris);
                Collections.sort(sorted, new ResolveInfo.DisplayNameComparator(pm));
                final List<String> labels = new ArrayList<>();
                final List<ComponentName> comps = new ArrayList<>();
                for (ResolveInfo ri : sorted) {
                    if (getPackageName().equals(ri.activityInfo.packageName)) continue;
                    labels.add(ri.loadLabel(pm).toString());
                    comps.add(new ComponentName(ri.activityInfo.packageName, ri.activityInfo.name));
                }
                Log.i(TAG, "apps: " + labels);
                mMain.post(new Runnable() {
                    @Override
                    public void run() {
                        mApps.clear();
                        mApps.addAll(comps);
                        mAdapter.clear();
                        if (labels.isEmpty()) mAdapter.add("(no apps yet)");
                        else mAdapter.addAll(labels);
                    }
                });
            }
        });
    }

    private static String firstLine(String path) {
        try (BufferedReader r = new BufferedReader(new FileReader(path))) {
            return r.readLine();
        } catch (Exception e) {
            return "";
        }
    }

    private static long meminfoKb(String key) {
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/meminfo"))) {
            String l;
            while ((l = r.readLine()) != null) {
                if (l.startsWith(key)) return Long.parseLong(l.replaceAll("[^0-9]", ""));
            }
        } catch (Exception e) {
            // fall through
        }
        return -1;
    }

    private String facts() {
        String[] v = firstLine("/proc/version").split(" ");
        String kernel = v.length > 2 ? v[2] : "?";
        long up = SystemClock.elapsedRealtime() / 1000;
        Intent bat = registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        int level = bat == null ? -1 : bat.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
        return "Linux " + kernel + "\n"
                + "RAM free " + meminfoKb("MemAvailable:") / 1024 + " of " + meminfoKb("MemTotal:") / 1024 + " MB\n"
                + String.format("up %d:%02d:%02d", up / 3600, (up / 60) % 60, up % 60)
                + (level >= 0 ? "  ·  battery " + level + " %" : "");
    }
}
