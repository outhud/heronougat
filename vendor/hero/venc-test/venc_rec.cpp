/*
 * venc-rec: camera video recording through MediaRecorder from a native process (hero-art VIDEO-ENC.md), i.e. the
 * camera app's path (camera HAL -> CameraSource -> MediaCodecSource -> the encoder -> MPEG4Writer) without an app.
 *   venc-rec [-s WxH] [-c h263|mpeg4] [-t seconds] [-f fps] [-b bitrate] [-a] [-o out.mp4]
 * Defaults: 352x288, h263, 8 s, 15 fps, 512 kbit/s, no audio, /data/local/tmp/omx/rec.mp4. Runs as root over adb
 * (root passes the camera and recording permission checks). The camera service needs a preview surface before it
 * records (CameraClient: "mSurface or mPreviewWindow must be set before startRecordingMode", venc-k8): a small
 * SurfaceFlinger layer shows the viewfinder in the top left corner while recording.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <binder/ProcessState.h>
#include <gui/Surface.h>
#include <gui/SurfaceComposerClient.h>
#include <ui/PixelFormat.h>
#include <camera/Camera.h>
#include <camera/CameraParameters.h>
#include <media/mediarecorder.h>
#include <utils/String16.h>
#include <utils/String8.h>

using namespace android;

int main(int argc, char **argv)
{
	int w = 352, h = 288, secs = 8, fps = 15, bitrate = 512000, opt, fd;
	bool h263 = true, audio = false;
	const char *out = "/data/local/tmp/omx/rec.mp4";
	status_t st;

	while ((opt = getopt(argc, argv, "s:c:t:f:b:ao:")) != -1) {
		switch (opt) {
		case 's': sscanf(optarg, "%dx%d", &w, &h); break;
		case 'c': h263 = strcmp(optarg, "mpeg4") != 0; break;
		case 't': secs = atoi(optarg); break;
		case 'f': fps = atoi(optarg); break;
		case 'b': bitrate = atoi(optarg); break;
		case 'a': audio = true; break;
		case 'o': out = optarg; break;
		default:
			fprintf(stderr, "usage: %s [-s WxH] [-c h263|mpeg4] [-t s] [-f fps] [-b bps] [-a] [-o out.mp4]\n", argv[0]);
			return 2;
		}
	}
	ProcessState::self()->startThreadPool();
	sp<SurfaceComposerClient> sfc = new SurfaceComposerClient();
	sp<SurfaceControl> sc = sfc->createSurface(String8("venc-rec"), w, h, PIXEL_FORMAT_RGB_565, 0);
	if (sc == NULL || !sc->isValid()) {
		fprintf(stderr, "preview surface failed\n");
		return 1;
	}
	SurfaceComposerClient::openGlobalTransaction();
	sc->setLayer(0x7fffffff);
	sc->setPosition(0, 0);
	sc->show();
	SurfaceComposerClient::closeGlobalTransaction();
	sp<IGraphicBufferProducer> preview = sc->getSurface()->getIGraphicBufferProducer();
	sp<Camera> cam = Camera::connect(0, String16("venc-rec"), Camera::USE_CALLING_UID, Camera::USE_CALLING_PID);
	if (cam == NULL) {
		fprintf(stderr, "camera connect failed\n");
		return 1;
	}
	CameraParameters p(cam->getParameters());
	p.setPreviewSize(w, h);
	if ((st = cam->setParameters(p.flatten())) != OK)
		fprintf(stderr, "setParameters: %d\n", st);
	cam->unlock();
	fd = open(out, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0) {
		perror(out);
		return 1;
	}
	sp<MediaRecorder> mr = new MediaRecorder(String16("venc-rec"));
#define CHK(x) do { if ((st = (x)) != OK) { fprintf(stderr, "%s: %d\n", #x, st); goto fail; } } while (0)
	CHK(mr->setCamera(cam->remote(), cam->getRecordingProxy()));
	if (audio)
		CHK(mr->setAudioSource(AUDIO_SOURCE_MIC));
	CHK(mr->setVideoSource(VIDEO_SOURCE_CAMERA));
	CHK(mr->setOutputFormat(OUTPUT_FORMAT_MPEG_4));
	CHK(mr->setVideoEncoder(h263 ? VIDEO_ENCODER_H263 : VIDEO_ENCODER_MPEG_4_SP));
	if (audio)
		CHK(mr->setAudioEncoder(AUDIO_ENCODER_AMR_NB));
	CHK(mr->setVideoSize(w, h));
	CHK(mr->setVideoFrameRate(fps));
	CHK(mr->setParameters(String8::format("video-param-encoding-bitrate=%d", bitrate)));
	CHK(mr->setOutputFile(fd, 0, 0));
	CHK(mr->setPreviewSurface(preview));
	CHK(mr->prepare());
	CHK(mr->start());
	printf("recording %dx%d %s %d fps %d bit/s audio=%d for %d s\n", w, h, h263 ? "h263" : "mpeg4", fps, bitrate,
	       audio, secs);
	fflush(stdout);
	sleep(secs);
	CHK(mr->stop());
	mr->release();
	close(fd);
	cam->reconnect();
	cam->disconnect();
	{
		struct stat s;
		stat(out, &s);
		printf("RESULT ok %lld bytes %s\n", (long long)s.st_size, out);
	}
	return 0;
fail:
	mr->release();
	close(fd);
	cam->reconnect();
	cam->disconnect();
	printf("RESULT error %d\n", st);
	return 1;
}
