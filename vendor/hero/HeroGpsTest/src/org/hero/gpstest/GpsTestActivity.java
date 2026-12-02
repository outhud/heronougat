package org.hero.gpstest;

import android.app.Activity;
import android.location.GnssStatus;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.SystemClock;
import android.util.Log;
import android.view.WindowManager;
import android.widget.TextView;

/**
 * hero-art D90: request GPS fixes for "seconds" (extra, default 300) and log what the HAL delivers as counts only.
 * Privacy: latitude/longitude/altitude and satellite angles are never logged or shown; a fix shows its accuracy.
 * Log tag HeroGpsTest: "SV n=.. used=.. maxCn0=..", "FIX #k acc=.. m", "SUMMARY ...".
 */
public class GpsTestActivity extends Activity implements LocationListener {
    private static final String TAG = "HeroGpsTest";
    private LocationManager lm;
    private final Handler h = new Handler();
    private long t0;
    private int fixes, svReports, maxSv, maxUsed, firstFixS = -1;
    private float maxCn0, bestAcc = Float.MAX_VALUE;
    private TextView tv;

    private final GnssStatus.Callback gnss = new GnssStatus.Callback() {
        @Override public void onStarted() { Log.i(TAG, "GNSS started"); }
        @Override public void onStopped() { Log.i(TAG, "GNSS stopped"); }
        @Override public void onSatelliteStatusChanged(GnssStatus s) {
            int n = s.getSatelliteCount(), used = 0;
            float cn0 = 0;
            for (int i = 0; i < n; i++) {
                if (s.usedInFix(i)) used++;
                cn0 = Math.max(cn0, s.getCn0DbHz(i));
            }
            svReports++;
            maxSv = Math.max(maxSv, n);
            maxUsed = Math.max(maxUsed, used);
            maxCn0 = Math.max(maxCn0, cn0);
            if (svReports <= 20 || svReports % 10 == 0)
                Log.i(TAG, "SV n=" + n + " used=" + used + " maxCn0=" + Math.round(cn0) + " t=" + el() + "s");
            show();
        }
    };

    private long el() { return (SystemClock.elapsedRealtime() - t0) / 1000; }

    private void show() {
        tv.setText("GPS test " + el() + " s\nsatellite reports " + svReports + ", max " + maxSv + " seen, max " + maxUsed
                + " used, best C/N0 " + Math.round(maxCn0) + "\nfixes " + fixes
                + (fixes > 0 ? ", best accuracy " + Math.round(bestAcc) + " m" : ""));
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        tv = new TextView(this);
        tv.setTextSize(18);
        setContentView(tv);
        t0 = SystemClock.elapsedRealtime();
        int secs = getIntent().getIntExtra("seconds", 300);
        lm = getSystemService(LocationManager.class);
        Log.i(TAG, "start: gps provider enabled=" + lm.isProviderEnabled(LocationManager.GPS_PROVIDER) + ", " + secs + " s");
        try {
            lm.registerGnssStatusCallback(gnss);
            lm.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000, 0, this);
        } catch (SecurityException | IllegalArgumentException e) {
            Log.e(TAG, "request failed: " + e);
        }
        h.postDelayed(this::done, secs * 1000L);
        show();
    }

    private void done() {
        lm.removeUpdates(this);
        lm.unregisterGnssStatusCallback(gnss);
        Log.i(TAG, "SUMMARY " + el() + " s: " + fixes + " fixes, first fix " + (firstFixS < 0 ? "none" : firstFixS + " s")
                + ", best accuracy " + (fixes > 0 ? Math.round(bestAcc) + " m" : "-") + ", " + svReports
                + " SV reports, max " + maxSv + " seen, max " + maxUsed + " used, best C/N0 " + Math.round(maxCn0));
        finish();
    }

    @Override public void onLocationChanged(Location l) {
        fixes++;
        if (firstFixS < 0) firstFixS = (int) el();
        if (l.hasAccuracy()) bestAcc = Math.min(bestAcc, l.getAccuracy());
        Log.i(TAG, "FIX #" + fixes + " acc=" + (l.hasAccuracy() ? Math.round(l.getAccuracy()) : -1) + " m t=" + el() + "s");
        show();
    }
    @Override public void onStatusChanged(String p, int st, Bundle e) { }
    @Override public void onProviderEnabled(String p) { Log.i(TAG, "provider enabled " + p); }
    @Override public void onProviderDisabled(String p) { Log.i(TAG, "provider disabled " + p); }
    @Override protected void onDestroy() { h.removeCallbacksAndMessages(null); lm.removeUpdates(this); super.onDestroy(); }
}
