/*
 * vdecmp FILE [SECONDS] : play a video file with android::MediaPlayer (NuPlayer in mediaserver, the decoder picked
 * from MediaCodecList, as an app's VideoView would) onto a full-screen Surface, at normal speed (hero-art
 * VIDEO-DEC.md). Prints the events, the playback position each second, the process CPU time and how it ended.
 * The decoder used and the frames rendered are in logcat (HeroOMX / HeroVdecWin / NuPlayer).
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <unistd.h>

#include <binder/IPCThreadState.h>
#include <binder/ProcessState.h>
#include <gui/ISurfaceComposer.h>
#include <gui/Surface.h>
#include <gui/SurfaceComposerClient.h>
#include <media/mediaplayer.h>
#include <ui/DisplayInfo.h>

using namespace android;

struct Listener : public MediaPlayerListener {
	volatile int done = 0, error = 0, prepared = 0, w = 0, h = 0, rendering = 0;
	void notify(int msg, int ext1, int ext2, const Parcel *) override {
		switch (msg) {
		case MEDIA_PREPARED: prepared = 1; printf("event: prepared\n"); break;
		case MEDIA_PLAYBACK_COMPLETE: done = 1; printf("event: playback complete\n"); break;
		case MEDIA_SET_VIDEO_SIZE: w = ext1; h = ext2; printf("event: video size %dx%d\n", ext1, ext2); break;
		case MEDIA_ERROR: error = ext1 ? ext1 : -1; done = 1; printf("event: ERROR %d %d\n", ext1, ext2); break;
		case MEDIA_INFO:
			if (ext1 == MEDIA_INFO_RENDERING_START) rendering = 1;
			printf("event: info %d %d\n", ext1, ext2);
			break;
		default: printf("event: %d %d %d\n", msg, ext1, ext2);
		}
		fflush(stdout);
	}
};

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: vdecmp FILE [SECONDS]\n");
		return 2;
	}
	int maxs = argc > 2 ? atoi(argv[2]) : 30;
	ProcessState::self()->startThreadPool();	/* the player's callbacks arrive on binder threads */

	sp<SurfaceComposerClient> client = new SurfaceComposerClient;
	sp<IBinder> display = SurfaceComposerClient::getBuiltInDisplay(ISurfaceComposer::eDisplayIdMain);
	DisplayInfo info;
	SurfaceComposerClient::getDisplayInfo(display, &info);
	sp<SurfaceControl> control = client->createSurface(String8("vdecmp"), info.w, info.h, PIXEL_FORMAT_RGB_565, 0);
	SurfaceComposerClient::openGlobalTransaction();
	control->setLayer(INT_MAX);
	control->show();
	SurfaceComposerClient::closeGlobalTransaction();
	sp<Surface> surface = control->getSurface();

	int fd = open(argv[1], O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) {
		perror(argv[1]);
		return 1;
	}
	sp<MediaPlayer> mp = new MediaPlayer;
	sp<Listener> l = new Listener;
	mp->setListener(l);
	status_t err = mp->setDataSource(fd, 0, st.st_size);
	if (!err)
		err = mp->setVideoSurfaceTexture(surface->getIGraphicBufferProducer());
	if (!err)
		err = mp->prepare();
	if (err) {
		printf("RESULT setup failed: %d\n", err);
		return 1;
	}
	int dur = 0;
	mp->getDuration(&dur);
	printf("duration %d ms\n", dur);
	struct tms t0;
	times(&t0);
	int64_t start = systemTime(SYSTEM_TIME_MONOTONIC);
	mp->start();
	for (int s = 0; s < maxs && !l->done; s++) {
		sleep(1);
		int pos = 0;
		mp->getCurrentPosition(&pos);
		printf("t=%d s position %d ms\n", s + 1, pos);
		fflush(stdout);
	}
	double el = (systemTime(SYSTEM_TIME_MONOTONIC) - start) / 1e9;
	int pos = 0;
	mp->getCurrentPosition(&pos);
	struct tms t1;
	times(&t1);
	long hz = sysconf(_SC_CLK_TCK);
	printf("RESULT %s: %s after %.1f s, position %d of %d ms, rendering started %d, error %d; vdecmp CPU %.2f s\n",
	       argv[1], l->done && !l->error ? "completed" : "stopped", el, pos, dur, l->rendering, l->error,
	       (double)(t1.tms_utime + t1.tms_stime - t0.tms_utime - t0.tms_stime) / hz);
	mp->stop();
	mp->reset();
	mp.clear();
	client->dispose();
	close(fd);
	return l->error ? 1 : 0;
}
