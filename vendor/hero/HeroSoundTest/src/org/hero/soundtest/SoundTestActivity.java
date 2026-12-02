package org.hero.soundtest;

import android.app.Activity;
import android.content.Context;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaPlayer;
import java.nio.ByteBuffer;
import android.media.MediaRecorder;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;
import android.widget.TextView;

/**
 * hero-art D92: exercises the audio HAL from the app side. Extras: tone_s (3), ring (ringtone file name in
 * /system/media/audio/ringtones, "Titania.ogg"), ring_s (5), rec_s (3), vol (music volume as a fraction of max, 0.7).
 * Logs (tag HeroSoundTest): TONE, RING, REC and SUMMARY lines; the recording is reduced to levels and discarded.
 */
public class SoundTestActivity extends Activity {
    private static final String TAG = "HeroSoundTest";
    private TextView mText;

    private void say(final String s) {
        Log.i(TAG, s);
        runOnUiThread(new Runnable() { public void run() { mText.append(s + "\n"); } });
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        mText = new TextView(this);
        mText.setTextSize(14);
        setContentView(mText);
        final int toneS = getIntent().getIntExtra("tone_s", 3);
        final String ring = getIntent().getStringExtra("ring") != null ? getIntent().getStringExtra("ring") : "Titania.ogg";
        final int ringS = getIntent().getIntExtra("ring_s", 5);
        final int recS = getIntent().getIntExtra("rec_s", 3);
        final float vol = getIntent().getFloatExtra("vol", 0.7f);
        final String bench = getIntent().getStringExtra("bench");
        new Thread(new Runnable() { public void run() {
            if (bench != null) { say("SUMMARY bench=" + bench(bench)); return; }
            runTests(toneS, ring, ringS, recS, vol);
        } }).start();
    }

    private void runTests(int toneS, String ring, int ringS, int recS, float vol) {
        AudioManager am = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
        int max = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
        am.setStreamVolume(AudioManager.STREAM_MUSIC, Math.round(max * vol), 0);
        say("START music volume " + am.getStreamVolume(AudioManager.STREAM_MUSIC) + "/" + max
                + " output rate " + am.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)
                + " frames/buffer " + am.getProperty(AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER)
                + " wired " + am.isWiredHeadsetOn());
        String tone = toneS > 0 ? tone(toneS) : "skipped";
        String rg = ringS > 0 ? ring(ring, ringS) : "skipped";
        String rec = recS > 0 ? rec(recS) : "skipped";
        say("SUMMARY tone=" + tone + " ring=" + rg + " rec=" + rec);
    }

    /** 1 kHz sine at -12 dBFS, 44.1 kHz stereo, streamed. */
    private String tone(int secs) {
        final int rate = 44100;
        int min = AudioTrack.getMinBufferSize(rate, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        AudioTrack t = new AudioTrack(AudioManager.STREAM_MUSIC, rate, AudioFormat.CHANNEL_OUT_STEREO,
                AudioFormat.ENCODING_PCM_16BIT, Math.max(min, 4 * 4096), AudioTrack.MODE_STREAM);
        if (t.getState() != AudioTrack.STATE_INITIALIZED) {
            say("TONE AudioTrack not initialized (min buffer " + min + ")");
            return "init-failed";
        }
        short[] buf = new short[2 * 441];       // 10 ms = 10 periods of 1 kHz
        for (int i = 0; i < 441; i++) {
            short v = (short) (Math.sin(2 * Math.PI * 1000 * i / rate) * 8192);
            buf[2 * i] = v;
            buf[2 * i + 1] = v;
        }
        long t0 = SystemClock.elapsedRealtime();
        t.play();
        int frames = 0, errs = 0;
        while (frames < secs * rate) {
            int n = t.write(buf, 0, buf.length);
            if (n < 0) { errs++; if (errs > 10) break; } else frames += n / 2;
        }
        int head = t.getPlaybackHeadPosition();     // before stop(): stop() of a streaming track resets it
        t.stop();
        long wall = SystemClock.elapsedRealtime() - t0;
        int under = t.getUnderrunCount();
        t.release();
        say("TONE frames " + frames + " head " + head + " underruns " + under + " write errors " + errs
                + " wall " + wall + " ms (min buffer " + min + ")");
        return errs == 0 && head > 0 ? "ok" : "fail";
    }

    private String ring(String name, int secs) {
        String path = "/system/media/audio/ringtones/" + name;
        MediaPlayer mp = new MediaPlayer();
        try {
            long t0 = SystemClock.elapsedRealtime();
            mp.setAudioStreamType(AudioManager.STREAM_MUSIC);
            mp.setDataSource(path);
            mp.prepare();
            long prep = SystemClock.elapsedRealtime() - t0;
            mp.start();
            SystemClock.sleep(secs * 1000L);
            int pos = mp.getCurrentPosition();
            boolean playing = mp.isPlaying();
            mp.stop();
            say("RING " + name + " prepare " + prep + " ms, duration " + mp.getDuration() + " ms, position after "
                    + secs + " s: " + pos + " ms, playing " + playing);
            return pos > 500 ? "ok" : "stalled";
        } catch (Exception e) {
            say("RING " + name + " failed: " + e);
            return "error";
        } finally {
            mp.release();
        }
    }

    /** handset mic, 16 kHz mono: RMS and peak in dBFS, per second and overall. */
    private String rec(int secs) {
        final int rate = 16000;
        int min = AudioRecord.getMinBufferSize(rate, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        AudioRecord r = new AudioRecord(MediaRecorder.AudioSource.MIC, rate, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT, Math.max(min, 8192));
        if (r.getState() != AudioRecord.STATE_INITIALIZED) {
            say("REC AudioRecord not initialized (min buffer " + min + ")");
            return "init-failed";
        }
        short[] buf = new short[rate / 10];
        r.startRecording();
        long t0 = SystemClock.elapsedRealtime();
        double sumAll = 0; long nAll = 0; int peakAll = 0; int errs = 0;
        StringBuilder per = new StringBuilder();
        for (int s = 0; s < secs; s++) {
            double sum = 0; long n = 0; long dc = 0;
            for (int k = 0; k < 10; k++) {
                int got = r.read(buf, 0, buf.length);
                if (got <= 0) { errs++; continue; }
                for (int i = 0; i < got; i++) { dc += buf[i]; }
                for (int i = 0; i < got; i++) {
                    int v = buf[i];
                    sum += (double) v * v;
                    if (Math.abs(v) > peakAll) peakAll = Math.abs(v);
                }
                n += got;
            }
            sumAll += sum; nAll += n;
            per.append(String.format(" %.1f", n > 0 ? db(Math.sqrt(sum / n)) : -999.0));
            per.append(String.format("(dc %d)", n > 0 ? dc / n : 0));
        }
        r.stop();
        long wall = SystemClock.elapsedRealtime() - t0;
        r.release();
        double rms = nAll > 0 ? db(Math.sqrt(sumAll / nAll)) : -999;
        say(String.format("REC 16 kHz mono %d frames in %d ms, read errors %d, rms %.1f dBFS, peak %.1f dBFS, per second:%s",
                nAll, wall, errs, rms, db(peakAll), per));
        return nAll > 0 && errs == 0 ? (rms > -80 ? "ok" : "silent") : "fail";
    }

    /** decode a file with MediaCodec as fast as possible (nothing played): the real-time factor of the codec path. */
    private String bench(String name) {
        String path = name.startsWith("/") ? name : "/system/media/audio/ringtones/" + name;
        MediaExtractor ex = new MediaExtractor();
        MediaCodec codec = null;
        try {
            ex.setDataSource(path);
            MediaFormat f = ex.getTrackFormat(0);
            ex.selectTrack(0);
            String mime = f.getString(MediaFormat.KEY_MIME);
            int rate = f.getInteger(MediaFormat.KEY_SAMPLE_RATE), ch = f.getInteger(MediaFormat.KEY_CHANNEL_COUNT);
            long t0 = SystemClock.elapsedRealtime(), cpu0 = android.os.Process.getElapsedCpuTime();
            codec = MediaCodec.createDecoderByType(mime);
            codec.configure(f, null, null, 0);
            codec.start();
            long tStart = SystemClock.elapsedRealtime() - t0;
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            boolean inEos = false, outEos = false;
            long frames = 0; int outBufs = 0;
            while (!outEos) {
                if (!inEos) {
                    int ii = codec.dequeueInputBuffer(10000);
                    if (ii >= 0) {
                        ByteBuffer b = codec.getInputBuffer(ii);
                        int n = ex.readSampleData(b, 0);
                        if (n < 0) { codec.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); inEos = true; }
                        else { codec.queueInputBuffer(ii, 0, n, ex.getSampleTime(), 0); ex.advance(); }
                    }
                }
                int oi = codec.dequeueOutputBuffer(info, 10000);
                if (oi >= 0) {
                    frames += info.size / (2 * ch); outBufs++;
                    codec.releaseOutputBuffer(oi, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) outEos = true;
                }
            }
            long wall = SystemClock.elapsedRealtime() - t0, cpu = android.os.Process.getElapsedCpuTime() - cpu0;
            double audioMs = frames * 1000.0 / rate;
            say(String.format("DECODE %s %s %d Hz %d ch: %.0f ms of audio in %d ms wall (codec start %d ms, app cpu %d ms, %d buffers): %.2fx real time",
                    name, mime, rate, ch, audioMs, wall, tStart, cpu, outBufs, audioMs / Math.max(1, wall)));
            return String.format("%.2fx", audioMs / Math.max(1, wall));
        } catch (Exception e) {
            say("DECODE " + name + " failed: " + e);
            return "error";
        } finally {
            if (codec != null) { try { codec.stop(); } catch (Exception e) { } codec.release(); }
            ex.release();
        }
    }

    private static double db(double v) { return v <= 0 ? -120 : 20 * Math.log10(v / 32768.0); }
}
