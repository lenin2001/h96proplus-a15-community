package com.h96.dectest;

import android.graphics.ImageFormat;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.util.Log;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.zip.CRC32;

/**
 * What a player does to a decoder apart from playing. Every picture is read back and printed with
 * the checksums of its luma and chroma, "pixels.py scenario" compares them with ffmpeg's.
 *
 *   --es script "FILE,N:ACTION,N:ACTION,..."     done as soon as N pictures have come in all
 *
 *   seek=MS       flush, go on from the key frame before MS
 *   switch=FILE   other quality without a flush: the new file goes on at the next key frame of
 *                 the old one, its parameter sets in front, as ExoPlayer does it
 *   reopen=FILE   the same after a flush, at the place of the last picture
 *   codec=FILE    release the decoder and make a new one, also for another format
 *   pause=MS      take no pictures for a while
 *   surface       go on to another surface (HOME and back)
 *   again         when the file has ended, flush and play it again
 */
final class Scenario extends Thread {
    private static final String TAG = MainActivity.TAG;
    private static final long STUCK_NS = 6000000000L;

    /** One clip; pictures are counted in the order in which they are shown. */
    private static final class Clip {
        final String name;
        final MediaExtractor source = new MediaExtractor();
        final MediaFormat format;
        final long[] times;

        Clip(String path) throws Exception {
            name = path.substring(path.lastIndexOf('/') + 1);
            source.setDataSource(path);
            MediaFormat f = null;
            for (int i = 0; i < source.getTrackCount() && f == null; i++)
                if (source.getTrackFormat(i).getString(MediaFormat.KEY_MIME).startsWith("video/")) {
                    f = source.getTrackFormat(i);
                    source.selectTrack(i);
                }
            format = f;
            ArrayList<Long> all = new ArrayList<>();
            while (source.getSampleTime() >= 0) {
                all.add(source.getSampleTime());
                source.advance();
            }
            times = new long[all.size()];
            for (int i = 0; i < times.length; i++) times[i] = all.get(i);
            Arrays.sort(times);
            source.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
        }

        int number(long time) { return Arrays.binarySearch(times, time); }
        int width() { return format.getInteger(MediaFormat.KEY_WIDTH); }
        int height() { return format.getInteger(MediaFormat.KEY_HEIGHT); }
    }

    private static final long PART = 1000000000L;       // us; tells the parts apart in the time stamps

    private final String[] steps;
    private final String directory;
    private final HashMap<String, Clip> clips = new HashMap<>();
    private final ArrayList<Clip> parts = new ArrayList<>();
    private final ImageReader[] readers = new ImageReader[2];
    private volatile boolean stop;

    private MediaCodec codec;
    private Clip clip, next;
    private int reader, fed, last, got, shown, maxWidth, maxHeight;
    private boolean header, switched, ended, reported, again;

    Scenario(String script) {
        super("scenario");
        String[] all = script.split(",");
        directory = all[0].substring(0, all[0].lastIndexOf('/') + 1);
        all[0] = all[0].substring(directory.length());
        steps = all;
    }

    void quit() { stop = true; }

    private Clip open(String name) throws Exception {
        Clip c = clips.get(name);
        if (c == null) clips.put(name, c = new Clip(directory + name));
        return c;
    }

    @Override public void run() {
        try {
            play();
        } catch (Throwable t) {
            Log.e(TAG, "SCENARIO FATAL", t);
        }
        // whatever has happened: there is only one decoder, and the next test needs it
        if (codec != null) codec.release();
        for (ImageReader r : readers) if (r != null) r.close();
        for (Clip c : clips.values()) c.source.release();
        Log.i(TAG, "SCENARIO END pictures=" + got);
    }

    private static String component(MediaFormat f) {
        String mime = f.getString(MediaFormat.KEY_MIME);
        return "c2.v4l2." + (mime.endsWith("vp9") ? "vp9" : mime.endsWith("hevc") ? "hevc" : "avc") + ".decoder";
    }

    private void createCodec() throws Exception {
        codec = MediaCodec.createByCodecName(component(clip.format));
        MediaFormat f = new MediaFormat(clip.format);
        f.setInteger(MediaFormat.KEY_MAX_WIDTH, maxWidth);
        f.setInteger(MediaFormat.KEY_MAX_HEIGHT, maxHeight);
        f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4 << 20);
        codec.configure(f, readers[reader].getSurface(), null, 0);
        codec.start();
        switched = false;
    }

    /** A new part of the timeline: from here on every picture is one of this clip. */
    private void begin(Clip c, long from, String how) {
        clip = c;
        c.source.seekTo(from, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
        parts.add(c);
        fed = 0;
        last = -1;
        Log.i(TAG, "PART " + (parts.size() - 1) + " " + c.name + " " + c.width() + "x" + c.height()
                + " first=" + c.number(c.source.getSampleTime()) + " " + how);
    }

    /** Nothing more is fed for this part: were its pictures thrown away or must all of them come? */
    private void finish(boolean all) {
        Log.i(TAG, "FED " + (parts.size() - 1) + " packets=" + fed + " last=" + last + (all ? " all" : " cut"));
    }

    /** The decoder is about to be emptied: what it has not given out yet never comes. */
    private void cut() {
        if (!ended) finish(false);
        for (int i = shown; !reported && i < parts.size(); i++) Log.i(TAG, "CUT " + i);
        reported = false;
    }

    private void feed(int i) {
        ByteBuffer b = codec.getInputBuffer(i);
        b.clear();
        long time = clip.source.getSampleTime();
        boolean key = (clip.source.getSampleFlags() & MediaExtractor.SAMPLE_FLAG_SYNC) != 0;
        if (next != null && (time < 0 || (key && fed > 0))) {
            finish(true);
            begin(next, time < 0 ? 0 : time, "switch");
            next = null;
            header = switched = true;
            time = clip.source.getSampleTime();
        }
        if (time < 0) {
            finish(true);
            codec.queueInputBuffer(i, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
            ended = true;
            return;
        }
        int offset = 0;
        for (int n = 0; header && n < 3; n++) {         // ExoPlayer: the parameter sets first
            ByteBuffer csd = clip.format.getByteBuffer("csd-" + n);
            if (csd == null || clip.format.getString(MediaFormat.KEY_MIME).endsWith("vp9")) break;
            b.put(csd.duplicate().rewind());
            offset = b.position();
        }
        header = false;
        // the extractor empties the buffer and writes at the given place
        ByteBuffer copy = offset > 0 ? ByteBuffer.allocateDirect(b.capacity() - offset) : b;
        int size = clip.source.readSampleData(copy, 0);
        if (offset > 0) {
            copy.limit(size);
            b.limit(b.capacity());
            b.position(offset);
            b.put(copy);
        }
        codec.queueInputBuffer(i, 0, offset + size, (parts.size() - 1) * PART + time, 0);
        fed++;
        last = Math.max(last, clip.number(time));
        clip.source.advance();
    }

    private void restart(Clip c, long from, String how) {
        cut();
        codec.flush();
        ended = false;
        // MediaCodec repeats only those parameter sets that it was configured with
        header = switched |= c != clip;
        next = null;
        begin(c, from, how);
    }

    private void act(String action, long time) throws Exception {
        String[] a = action.split("=", 2);
        Log.i(TAG, "STEP " + action + " after " + got + " pictures");
        switch (a[0]) {
            case "seek":    restart(clip, Long.parseLong(a[1]) * 1000, "seek"); break;
            case "reopen":  restart(open(a[1]), time, "reopen"); break;
            case "switch":  next = open(a[1]); break;
            case "again":   again = true; break;
            case "pause":   Thread.sleep(Long.parseLong(a[1])); break;
            case "surface":
                reader ^= 1;
                codec.setOutputSurface(readers[reader].getSurface());
                break;
            case "codec":
                cut();
                codec.release();
                ended = false;
                next = null;
                begin(open(a[1]), time, "codec");
                createCodec();
                break;
            default: throw new IllegalArgumentException(action);
        }
    }

    private void play() throws Exception {
        for (String s : steps) {
            int at = s.indexOf('=');
            String name = at < 0 ? s : s.substring(at + 1);
            if (!name.contains(".")) continue;
            Clip c = open(name);
            maxWidth = Math.max(maxWidth, c.width());
            maxHeight = Math.max(maxHeight, c.height());
        }
        for (int i = 0; i < 2; i++)
            readers[i] = ImageReader.newInstance(maxWidth, maxHeight, ImageFormat.YUV_420_888, 4);
        begin(open(steps[0]), 0, "start");
        createCodec();

        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long quiet = System.nanoTime(), time = 0;
        int step = 1;
        while (!stop) {
            while (step < steps.length) {
                String[] s = steps[step].split(":", 2);
                if (got < Integer.parseInt(s[0])) break;
                act(s[1], time);
                quiet = System.nanoTime();
                step++;
            }
            int i;
            while (!ended && (i = codec.dequeueInputBuffer(0)) >= 0) feed(i);
            i = codec.dequeueOutputBuffer(info, 5000);
            if (i >= 0) {
                quiet = System.nanoTime();
                if (info.size > 0) {
                    codec.releaseOutputBuffer(i, true);
                    time = info.presentationTimeUs % PART;
                    look(info.presentationTimeUs);
                } else {
                    codec.releaseOutputBuffer(i, false);
                }
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    Log.i(TAG, "EOS " + (parts.size() - 1));
                    reported = true;
                    if (!again) break;
                    again = false;
                    restart(clip, 0, "again");
                }
            } else if (System.nanoTime() - quiet > STUCK_NS) {
                Log.e(TAG, "SCENARIO STUCK: part " + (parts.size() - 1) + ", " + fed + " packets fed, "
                        + got + " pictures" + (ended ? ", end not reported" : ""));
                break;
            }
        }
        if (step < steps.length) Log.e(TAG, "SCENARIO not reached: " + steps[step]);
        if (next != null) Log.i(TAG, "SWITCH came after the last packet");
    }

    /** Read the picture that has just been sent to the surface. */
    private void look(long time) throws Exception {
        Image image = null;
        for (int i = 0; i < 500 && image == null; i++) {
            image = readers[reader].acquireNextImage();
            if (image == null) Thread.sleep(2);
        }
        int part = shown = (int) (time / PART);
        got++;
        if (image == null) {
            Log.e(TAG, "SCENARIO no picture on the surface for " + part + " " + time % PART);
            return;
        }
        try {
            print(image, part, time);
        } finally {
            image.close();
        }
    }

    private void print(Image image, int part, long time) {
        int w = image.getWidth(), h = image.getHeight();
        Image.Plane[] p = image.getPlanes();
        CRC32 luma = new CRC32(), chroma = new CRC32();
        ByteBuffer y = p[0].getBuffer(), u = p[1].getBuffer(), v = p[2].getBuffer();
        if (p[1].getPixelStride() != 2) throw new IllegalStateException("not NV12");
        for (int r = 0; r < h; r++) add(luma, y, r * p[0].getRowStride(), w);
        for (int r = 0, at = 0; r < (h + 1) / 2; r++, at += p[1].getRowStride()) {
            int n = (w + 1) / 2 * 2;
            add(chroma, u, at, n - 1);                  // U V U V ... U
            chroma.update(v.get(at + n - 2));           // the last V lies outside of this view
        }
        Log.i(TAG, String.format("PIC %d %d %dx%d %08x %08x%s", part, parts.get(part).number(time % PART), w, h,
                luma.getValue(), chroma.getValue(), image.getTimestamp() == time * 1000 ? "" : " WRONG TIME"));
    }

    private static void add(CRC32 sum, ByteBuffer b, int at, int n) {
        b.limit(at + n);
        b.position(at);
        sum.update(b);
        b.limit(b.capacity());
    }
}
