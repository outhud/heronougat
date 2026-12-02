package org.hero.bench;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;
import android.view.Choreographer;
import android.view.View;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.Arrays;

/**
 * HTC Hero stage 6 software-drawing baseline. Scrolls a full-screen list (24 sp rows, text, a divider and
 * an alternating row colour, the typical work of a scrolling list) by 4 px per frame for SECONDS (extra
 * "seconds", default 15) after DELAY seconds of idle scrolling (extra "delay", default 6: lets the `am`
 * process that started it exit), then logs, with tag HeroBench: frames, frames/s, onDraw time percentiles,
 * and CPU over the measured window from /proc: this app, surfaceflinger, and the whole system.
 *   am start -n org.hero.bench/.BenchActivity --ei seconds 15 --ei delay 6
 */
public class BenchActivity extends Activity {
    static final String TAG = "HeroBench";

    static class ScrollView extends View implements Choreographer.FrameCallback {
        final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG), row = new Paint(), line = new Paint();
        final long[] drawNs = new long[20000];
        int frames, offset;
        long t0, tStart, tEnd, firstFrameNs, lastFrameNs;
        boolean measuring;
        final Activity act;
        int sfPid = -1;
        long[] cpu0;

        ScrollView(Context c, Activity a, int seconds) {
            super(c);
            act = a;
            float d = getResources().getDisplayMetrics().density;
            text.setTextSize(18 * d);
            text.setColor(0xffe6eae1);
            row.setColor(0xff1b2219);
            line.setColor(0xff3a4636);
            t0 = SystemClock.uptimeMillis();
            tStart = t0 + a.getIntent().getIntExtra("delay", 6) * 1000L;
            tEnd = tStart + seconds * 1000L;
            sfPid = findPid("/system/bin/surfaceflinger");
            Choreographer.getInstance().postFrameCallback(this);
        }

        @Override
        public void doFrame(long frameTimeNanos) {
            if (!measuring) {
                if (SystemClock.uptimeMillis() < tStart) {
                    offset += 4;
                    invalidate();
                    Choreographer.getInstance().postFrameCallback(this);
                    return;
                }
                measuring = true;
                frames = 0;
                cpu0 = cpuNow();
            }
            if (firstFrameNs == 0) firstFrameNs = frameTimeNanos;
            lastFrameNs = frameTimeNanos;
            if (SystemClock.uptimeMillis() < tEnd) {
                offset += 4;
                invalidate();
                Choreographer.getInstance().postFrameCallback(this);
            } else {
                report();
            }
        }

        @Override
        protected void onDraw(Canvas c) {
            long s = System.nanoTime();
            int w = getWidth(), h = getHeight();
            int rh = (int) (48 * getResources().getDisplayMetrics().density);
            c.drawColor(0xff101410);
            int first = offset / rh, y = -(offset % rh);
            for (int i = first; y < h; i++, y += rh) {
                if ((i & 1) == 1) c.drawRect(0, y, w, y + rh, row);
                c.drawText("Row " + i + "  ·  the quick brown fox", 16, y + rh * 0.65f, text);
                c.drawLine(0, y + rh - 1, w, y + rh - 1, line);
            }
            if (measuring) {
                if (frames < drawNs.length) drawNs[frames] = System.nanoTime() - s;
                frames++;
            }
        }

        /** {total jiffies, this process, surfaceflinger, idle+iowait} */
        long[] cpuNow() {
            long[] v = new long[4];
            String[] f = line("/proc/stat").trim().split("\\s+");
            for (int i = 1; i < f.length; i++) v[0] += Long.parseLong(f[i]);
            v[3] = Long.parseLong(f[4]) + Long.parseLong(f[5]);
            v[1] = procTicks("/proc/self/stat");
            v[2] = sfPid > 0 ? procTicks("/proc/" + sfPid + "/stat") : 0;
            return v;
        }

        static long procTicks(String path) {
            String l = line(path);
            String[] f = l.substring(l.lastIndexOf(')') + 2).split(" ");
            return Long.parseLong(f[11]) + Long.parseLong(f[12]);   // utime, stime
        }

        static String line(String path) {
            try (BufferedReader r = new BufferedReader(new FileReader(path))) {
                return r.readLine();
            } catch (Exception e) {
                return "";
            }
        }

        static int findPid(String cmd) {
            File[] ds = new File("/proc").listFiles();
            if (ds == null) return -1;
            for (File d : ds) {
                if (!d.getName().matches("[0-9]+")) continue;
                String c = line(d.getPath() + "/cmdline");
                if (c != null && c.startsWith(cmd)) return Integer.parseInt(d.getName());
            }
            return -1;
        }

        void report() {
            int n = Math.min(frames, drawNs.length);
            long[] a = Arrays.copyOf(drawNs, n);
            Arrays.sort(a);
            double secs = (lastFrameNs - firstFrameNs) / 1e9;
            String r = String.format("RESULT frames=%d secs=%.1f fps=%.1f draw_ms p50=%.2f p90=%.2f p99=%.2f max=%.2f",
                    frames, secs, frames / secs, a[n / 2] / 1e6, a[n * 9 / 10] / 1e6, a[Math.min(n - 1, n * 99 / 100)] / 1e6,
                    a[n - 1] / 1e6);
            long[] c1 = cpuNow();
            double tot = c1[0] - cpu0[0];
            r += String.format(" cpu%%: app=%.0f sf=%.0f other=%.0f idle=%.0f (sf pid %d)",
                    100 * (c1[1] - cpu0[1]) / tot, 100 * (c1[2] - cpu0[2]) / tot,
                    100 * ((c1[0] - cpu0[0]) - (c1[1] - cpu0[1]) - (c1[2] - cpu0[2]) - (c1[3] - cpu0[3])) / tot,
                    100 * (c1[3] - cpu0[3]) / tot, sfPid);
            Log.i(TAG, r);
            act.finish();
        }
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        setContentView(new ScrollView(this, this, getIntent().getIntExtra("seconds", 15)));
    }
}
