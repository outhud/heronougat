/*
 * venc-test: encode synthetic (or raw NV21/NV12) frames with a MediaCodec video encoder and mux them into an MP4
 * (hero-art VIDEO-ENC.md). It goes the same way as a camera recording (MediaCodec -> ACodec -> the OMX plugin), without
 * the camera, so the encoder can be proved on its own.
 *   venc-test [-c codec] [-m mime] [-s WxH] [-n frames] [-f fps] [-b bitrate] [-i raw.yuv] [-o out.mp4]
 * Defaults: OMX.qcom.video.encoder.mpeg4, video/mp4v-es, 320x240, 75 frames, 15 fps, 384 kbit/s,
 * /data/local/tmp/venc.mp4. The synthetic picture: a luma gradient that scrolls, a moving white box, coloured bands.
 * Prints per-frame queue/dequeue timing and a summary line (frames, bytes, encode fps).
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG 2	/* MediaCodec.BUFFER_FLAG_CODEC_CONFIG; not in the 7.1 NDK header */

#include <binder/ProcessState.h>
#include <ndk/NdkMediaCodec.h>
#include <ndk/NdkMediaFormat.h>
#include <ndk/NdkMediaMuxer.h>

static double now_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* YUV420 semi-planar (chroma pairs after the luma plane; order depends on the format, the pattern does not care) */
static void synth(uint8_t *p, int w, int h, int n)
{
	int x, y, bx = (n * 4) % (w - 32), by = (n * 2) % (h - 32);
	uint8_t *c = p + w * h;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			p[y * w + x] = (x >= bx && x < bx + 32 && y >= by && y < by + 32) ? 235 : (uint8_t)(16 + ((x + y + n * 3) % 200));
	for (y = 0; y < h / 2; y++)
		for (x = 0; x < w / 2; x++) {
			c[y * w + 2 * x] = (uint8_t)(64 + (y * 4 * 128 / h));
			c[y * w + 2 * x + 1] = (uint8_t)(64 + (x * 4 * 128 / w));
		}
}

int main(int argc, char **argv)
{
	const char *codec = "OMX.qcom.video.encoder.mpeg4", *mime = "video/mp4v-es", *out = "/data/local/tmp/venc.mp4";
	const char *in = NULL;
	int w = 320, h = 240, frames = 75, fps = 15, bitrate = 384000, opt, color = 21;	/* YUV420SemiPlanar */
	FILE *raw = NULL;

	while ((opt = getopt(argc, argv, "c:m:s:n:f:b:i:o:k:")) != -1) {
		switch (opt) {
		case 'c': codec = optarg; break;
		case 'm': mime = optarg; break;
		case 's': sscanf(optarg, "%dx%d", &w, &h); break;
		case 'n': frames = atoi(optarg); break;
		case 'f': fps = atoi(optarg); break;
		case 'b': bitrate = atoi(optarg); break;
		case 'i': in = optarg; break;
		case 'o': out = optarg; break;
		case 'k': color = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-c codec] [-m mime] [-s WxH] [-n frames] [-f fps] [-b bitrate] "
					"[-k colorformat] [-i raw.yuv] [-o out.mp4]\n", argv[0]);
			return 2;
		}
	}
	/* the codec's callbacks (OMX events, buffer done) come back over binder: a native process needs its own binder
	 * threads, or ACodec never hears that the component reached Idle (venc-k1..k4 stalled there) */
	android::ProcessState::self()->startThreadPool();
	if (in && !(raw = fopen(in, "rb"))) {
		perror(in);
		return 1;
	}
	AMediaCodec *enc = AMediaCodec_createCodecByName(codec);
	if (!enc) {
		fprintf(stderr, "createCodecByName %s failed\n", codec);
		return 1;
	}
	AMediaFormat *f = AMediaFormat_new();
	AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, w);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, color);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
	AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
	media_status_t st = AMediaCodec_configure(enc, f, NULL, NULL, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
	if (st != AMEDIA_OK) {
		fprintf(stderr, "configure failed: %d\n", st);
		return 1;
	}
	if ((st = AMediaCodec_start(enc)) != AMEDIA_OK) {
		fprintf(stderr, "start failed: %d\n", st);
		return 1;
	}
	int fd = open(out, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0) {
		perror(out);
		return 1;
	}
	AMediaMuxer *mux = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
	ssize_t track = -1;
	int sent = 0, got = 0, eos_in = 0, eos_out = 0;
	size_t bytes = 0, fsz = (size_t)w * h * 3 / 2;
	double t0 = now_s(), tq = 0;
	uint8_t *frame = (uint8_t *)malloc(fsz);

	while (!eos_out) {
		if (!eos_in) {
			ssize_t i = AMediaCodec_dequeueInputBuffer(enc, 20000);
			if (i >= 0) {
				size_t cap;
				uint8_t *b = AMediaCodec_getInputBuffer(enc, i, &cap);
				int64_t pts = (int64_t)sent * 1000000 / fps;

				if (sent >= frames || (raw && fread(frame, 1, fsz, raw) != fsz)) {
					AMediaCodec_queueInputBuffer(enc, i, 0, 0, pts, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
					eos_in = 1;
				} else {
					double a = now_s();

					if (!raw)
						synth(frame, w, h, sent);
					if (cap < fsz) {
						fprintf(stderr, "input buffer %zu < frame %zu\n", cap, fsz);
						return 1;
					}
					memcpy(b, frame, fsz);
					AMediaCodec_queueInputBuffer(enc, i, 0, fsz, pts, 0);
					tq += now_s() - a;
					sent++;
				}
			}
		}
		AMediaCodecBufferInfo info;
		ssize_t o = AMediaCodec_dequeueOutputBuffer(enc, &info, 20000);
		if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			AMediaFormat *of = AMediaCodec_getOutputFormat(enc);
			printf("output format: %s\n", AMediaFormat_toString(of));
			track = AMediaMuxer_addTrack(mux, of);
			AMediaFormat_delete(of);
			AMediaMuxer_start(mux);
		} else if (o >= 0) {
			size_t cap;
			uint8_t *b = AMediaCodec_getOutputBuffer(enc, o, &cap);

			if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
				eos_out = 1;
			if (info.size > 0 && !(info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) && track >= 0) {
				AMediaMuxer_writeSampleData(mux, track, b, &info);
				got++;
				bytes += info.size;
				if (got <= 3 || got % 15 == 0)
					printf("frame %d: %d bytes pts %lld flags 0x%x (%.2f s)\n", got, info.size,
					       (long long)info.presentationTimeUs, info.flags, now_s() - t0);
			} else if (info.size > 0) {
				printf("codec config: %d bytes\n", info.size);
			}
			AMediaCodec_releaseOutputBuffer(enc, o, false);
		}
		if (now_s() - t0 > 120) {
			fprintf(stderr, "timeout: sent %d, got %d\n", sent, got);
			break;
		}
	}
	double dt = now_s() - t0;
	if (track >= 0)
		AMediaMuxer_stop(mux);
	AMediaMuxer_delete(mux);
	close(fd);
	AMediaCodec_stop(enc);
	AMediaCodec_delete(enc);
	printf("RESULT codec=%s %dx%d frames_in=%d frames_out=%d bytes=%zu time=%.2fs fps=%.1f copy_ms=%.1f out=%s\n",
	       codec, w, h, sent, got, bytes, dt, got / dt, sent ? tq * 1000 / sent : 0.0, out);
	return got > 0 && eos_out ? 0 : 1;
}
