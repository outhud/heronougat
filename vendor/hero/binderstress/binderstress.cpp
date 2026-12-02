// binderstress: a binder data-integrity stress loop (HTC Hero ROM 2, stage 6).
//
// Every transaction and every reply carries deterministic pseudo-random bytes and a UTF-16 string derived
// from a sequence number; the receiver recomputes them and counts any difference. Native code only, so the
// ART JIT and the AOT boot image play no part: a mismatch here is the kernel driver, the binder ABI or
// libbinder.
//
//   binderstress self N [MAXLEN]     fork a server, run N transactions against it (the usual test)
//   binderstress server              register "hero.binderstress" and serve
//   binderstress client N [MAXLEN]   run N transactions against a running server
// Output ends with "RESULT: PASS" or "RESULT: FAIL ..." (exit 0 / 1).
#include <binder/IPCThreadState.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <binder/ProcessState.h>
#include <utils/String16.h>
#include <utils/String8.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

using namespace android;

static const char* kName = "hero.binderstress";
static const String16 kToken("org.hero.IBinderStress");
static const uint32_t kMagic = 0x48455230;  // "HER0"

static uint32_t next(uint32_t& s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
static uint32_t seed(uint32_t seq, uint32_t salt) { uint32_t s = seq * 2654435761u ^ salt; return s ? s : 1; }

static size_t lenFor(uint32_t seq, uint32_t salt, size_t maxlen) {
    uint32_t s = seed(seq, salt ^ 0x1234567);
    return 4 + (next(s) % (maxlen - 4));
}
static void fill(uint8_t* p, size_t n, uint32_t seq, uint32_t salt) {
    uint32_t s = seed(seq, salt);
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)next(s);
}
static String16 strFor(uint32_t seq, uint32_t salt) {
    uint32_t s = seed(seq, salt ^ 0xabcdef);
    size_t n = 8 + next(s) % 120;
    char buf[160];
    for (size_t i = 0; i < n; i++) buf[i] = 'a' + next(s) % 26;
    buf[n] = 0;
    return String16(buf);
}
// first differing offset, or -1; prints a short hex window for the first few
static int g_shown = 0;
static long check(const char* who, uint32_t seq, const uint8_t* got, size_t n, uint32_t salt) {
    uint8_t* exp = (uint8_t*)malloc(n);
    fill(exp, n, seq, salt);
    long bad = -1;
    for (size_t i = 0; i < n; i++) if (got[i] != exp[i]) { bad = (long)i; break; }
    if (bad >= 0 && g_shown++ < 12) {
        size_t nbad = 0;
        for (size_t i = 0; i < n; i++) nbad += got[i] != exp[i];
        fprintf(stderr, "%s seq %u len %zu: first bad byte at %ld, %zu bad bytes\n", who, seq, n, bad, nbad);
        size_t a = (size_t)bad & ~(size_t)15;
        for (size_t row = a; row < a + 48 && row < n; row += 16) {
            fprintf(stderr, "  %5zu exp", row);
            for (size_t i = row; i < row + 16 && i < n; i++) fprintf(stderr, " %02x", exp[i]);
            fprintf(stderr, "\n  %5zu got", row);
            for (size_t i = row; i < row + 16 && i < n; i++) fprintf(stderr, " %02x", got[i]);
            fprintf(stderr, "\n");
        }
    }
    free(exp);
    return bad;
}

class Stress : public BBinder {
public:
    size_t maxlen = 6000;
    status_t onTransact(uint32_t code, const Parcel& data, Parcel* reply, uint32_t flags) override {
        if (code != 1) return BBinder::onTransact(code, data, reply, flags);
        int32_t err = 0;
        if (!data.enforceInterface(kToken)) err |= 1;
        uint32_t seq = (uint32_t)data.readInt32();
        uint32_t n = (uint32_t)data.readInt32();
        if (n != lenFor(seq, 1, maxlen)) { err |= 2; n = 0; }
        const uint8_t* p = n ? (const uint8_t*)data.readInplace(n) : nullptr;
        if (n && (!p || check("server", seq, p, n, 1) >= 0)) err |= 4;
        if (data.readString16() != strFor(seq, 1)) err |= 8;
        if ((uint32_t)data.readInt32() != kMagic) err |= 16;
        reply->writeInt32(err);
        reply->writeInt32((int32_t)seq);
        size_t m = lenFor(seq, 2, maxlen);
        reply->writeInt32((int32_t)m);
        uint8_t* q = (uint8_t*)reply->writeInplace(m);
        fill(q, m, seq, 2);
        reply->writeString16(strFor(seq, 2));
        reply->writeInt32((int32_t)kMagic);
        return NO_ERROR;
    }
};

static int serve(size_t maxlen) {
    sp<ProcessState> ps = ProcessState::self();
    sp<Stress> s = new Stress();
    s->maxlen = maxlen;
    status_t st = defaultServiceManager()->addService(String16(kName), s);
    if (st != NO_ERROR) { fprintf(stderr, "addService: %d\n", st); return 2; }
    ps->startThreadPool();
    IPCThreadState::self()->joinThreadPool();
    return 0;
}

static double now() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int client(long N, size_t maxlen) {
    sp<IBinder> b;
    for (int i = 0; i < 100 && b == nullptr; i++) {
        b = defaultServiceManager()->checkService(String16(kName));
        if (b == nullptr) usleep(100000);
    }
    if (b == nullptr) { fprintf(stderr, "no service %s\n", kName); return 2; }
    long srvErr[6] = {0}, cliErr[5] = {0}, txErr = 0;
    double t0 = now();
    for (long i = 0; i < N; i++) {
        uint32_t seq = (uint32_t)i + 1;
        Parcel data, reply;
        data.writeInterfaceToken(kToken);
        data.writeInt32((int32_t)seq);
        size_t n = lenFor(seq, 1, maxlen);
        data.writeInt32((int32_t)n);
        fill((uint8_t*)data.writeInplace(n), n, seq, 1);
        data.writeString16(strFor(seq, 1));
        data.writeInt32((int32_t)kMagic);
        status_t st = b->transact(1, data, &reply);
        if (st != NO_ERROR) { if (txErr++ < 5) fprintf(stderr, "seq %u: transact %d\n", seq, st); continue; }
        int32_t e = reply.readInt32();
        for (int k = 0; k < 5; k++) if (e & (1 << k)) srvErr[k]++;
        if (e) srvErr[5]++;
        if ((uint32_t)reply.readInt32() != seq) cliErr[0]++;
        uint32_t m = (uint32_t)reply.readInt32();
        if (m != lenFor(seq, 2, maxlen)) { cliErr[1]++; m = 0; }
        const uint8_t* q = m ? (const uint8_t*)reply.readInplace(m) : nullptr;
        if (m && (!q || check("client", seq, q, m, 2) >= 0)) cliErr[2]++;
        if (reply.readString16() != strFor(seq, 2)) cliErr[3]++;
        if ((uint32_t)reply.readInt32() != kMagic) cliErr[4]++;
        if ((i + 1) % 5000 == 0)
            printf("%ld transactions, %.0f/s, server-detected bad %ld, client-detected bad %ld\n", i + 1,
                   (i + 1) / (now() - t0), srvErr[5], cliErr[0] + cliErr[1] + cliErr[2] + cliErr[3] + cliErr[4]);
    }
    double dt = now() - t0;
    long cbad = cliErr[0] + cliErr[1] + cliErr[2] + cliErr[3] + cliErr[4];
    printf("transactions %ld in %.1f s (%.0f/s), maxlen %zu\n", N, dt, N / dt, maxlen);
    printf("server side (request as received): bad %ld [token %ld, len %ld, bytes %ld, string %ld, magic %ld]\n",
           srvErr[5], srvErr[0], srvErr[1], srvErr[2], srvErr[3], srvErr[4]);
    printf("client side (reply as received): bad [seq %ld, len %ld, bytes %ld, string %ld, magic %ld]\n",
           cliErr[0], cliErr[1], cliErr[2], cliErr[3], cliErr[4]);
    printf("transact errors %ld\n", txErr);
    bool ok = srvErr[5] == 0 && cbad == 0 && txErr == 0;
    if (ok) printf("RESULT: PASS\n");
    else printf("RESULT: FAIL server-bad=%ld client-bad=%ld txerr=%ld\n", srvErr[5], cbad, txErr);
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: binderstress self|server|client [N] [MAXLEN]\n"); return 2; }
    long N = argc > 2 ? atol(argv[2]) : 20000;
    size_t maxlen = argc > 3 ? (size_t)atol(argv[3]) : 6000;
    if (maxlen < 8) maxlen = 8;
    if (!strcmp(argv[1], "server")) return serve(argc > 2 ? (size_t)atol(argv[2]) : 6000);
    if (!strcmp(argv[1], "client")) return client(N, maxlen);
    if (!strcmp(argv[1], "self")) {
        pid_t pid = fork();
        if (pid == 0) _exit(serve(maxlen));
        int rc = client(N, maxlen);
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        return rc;
    }
    return 2;
}
