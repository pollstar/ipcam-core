/*
 * RTSP server for vrec on live555 (ROADMAP_SD 5.4). The interface and overall scheme are in rtsp.h.
 *
 * Threads: the encoder thread (vrec) puts a frame into the pipeline frame ring (ring.c, ROADMAP_SD 5.45) and calls
 * rtsp_frame() — that wakes the live555 thread with a byte into a pipe (only a socket/fd wakes select() in live555, triggerEvent
 * does not interrupt it). The live555 thread is a reader of the ring: it takes frames by number from its position, copies
 * the next frame into its own buffer (NAL units are handed out one at a time over several scheduler passes, and the ring may
 * overwrite the frame in that time), splits it into NAL units and gives them to H264VideoStreamDiscreteFramer →
 * H264VideoRTPSink. There is no frame queue of its own: the memory for video is one frame-sized buffer per stream.
 *
 * There may be several streams (vrec pipelines), each with its own path, queue and pipe — struct Stream.
 * One source for all clients of a stream (reuseFirstSource): frames are copied once.
 * The source is created on SETUP and closed with the last session. The live555 thread is woken only while at least
 * one client is in PLAY: a client that abandoned the session after SETUP (VLC after a failed UDP attempt) holds
 * the source until the session timeout (65 s). The first client in PLAY starts from a keyframe that comes after
 * that (it is requested), not from old frames of the ring: otherwise the client would lag by their duration.
 * A new client needs a keyframe — rtsp_need_idr() tells vrec, which calls AW_MPI_VENC_RequestIDR.
 * Before each IDR SPS/PPS are inserted, if the encoder did not put them itself: clients that connect later
 * and players that do not read sprop-parameter-sets from SDP start showing from the very first I-frame.
 * If a client cannot keep up — the source lags the encoder by more than 1.5 s, or the ring overwrote a frame it
 * has not taken yet — the source skips everything until the next I-frame (it is requested); such a client holds no memory.
 *
 * RTP over TCP: if send() to a client does not go through in 3 s (RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS in
 * tools/build_live555.sh, the live555 default is 500 ms), live555 removes RTP from the socket, while the RTSP session
 * stays (the client hangs without frames). Patch tools/live555-patches/0001 logs this and closes the connection,
 * so that the client reconnects. This happens less often with a larger SO_SNDBUF of client sockets (TCP_SNDBUF):
 * the burst comes from the I-frame that is requested for every new client.
 *
 * Audio (ROADMAP_SD 5.20): each stream has a second subsession with its own queue (struct Audio), the source
 * AudioSource hands out an encoder packet whole. AAC — MPEG4GenericRTPSink (RFC 3640, AAC-hbr), the ADTS header
 * is stripped, config for SDP is AudioSpecificConfig from the sample rate; G.711 A-law — SimpleRTPSink, PCMA (PT 8).
 * Audio timestamps are converted to wall-clock ones by the video anchoring of this stream (Stream::off): the player aligns
 * sound with picture by RTCP SR, and both subsessions must have one time scale.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <deque>
#include <set>
#include <string>
#include <vector>

#include <BasicUsageEnvironment.hh>
#include <GroupsockHelper.hh>
#include <liveMedia.hh>

#include "rtsp.h"
#include "ring.h"
#include "core/log.h"

namespace {

const unsigned MAX_NAL_SIZE     = 512 * 1024;  /* OutPacketBuffer: larger than a 1080p I-frame at a reasonable bitrate */
const unsigned TCP_SNDBUF       = 256 * 1024;  /* a couple of 1080p I-frames at 2 Mbit/s; the kernel will trim to wmem_max */
const uint64_t LAG_MAX_US = 1500000;           /* the source lagged the encoder by more — continue from a new I-frame */
const unsigned AUDIO_QUEUE_MAX  = 64;          /* audio packets in the queue (AAC 16 kHz — 4 s) */

struct Frame {
    uint8_t *buf;
    unsigned len;
    struct timeval pts;
    bool key;
};

struct Nal {
    const uint8_t *p;
    unsigned len;
};

/* Audio of a stream. Fields up to sessions are shared with the audio thread, only under mtx. */
struct Audio {
    pthread_mutex_t mtx;
    std::deque<Frame> q;
    bool consumer;
    int clients;

    std::set<unsigned> sessions;    /* live555 thread only */
    int pipe[2];
};

/* H.264 stream of one pipeline. Fields up to sessions are shared with the encoder thread, only under mtx. */
struct Stream {
    pthread_mutex_t mtx;
    struct ring *ring;      /* pipeline frame ring or NULL (rtsp_ring); the source reads it under mtx */
    unsigned ring_gen;      /* grows with each new ring: frame numbers start over */
    bool consumer;          /* the live555 source exists (there is a client) */
    bool restart;           /* to the source: start from a keyframe with a number no less than start_min */
    uint64_t start_min;     /* number of the next ring frame at the moment of PLAY (or SETUP): the IDR for the client comes after */
    bool need_idr;          /* ask the encoder for an IDR */
    int clients;            /* sessions in PLAY; the live555 thread is woken only with clients > 0 */

    std::set<unsigned> sessions;    /* live555 thread only */
    std::string path;
    uint8_t sps[256], pps[256];
    unsigned sps_len, pps_len;
    int pipe[2];

    /* Encoder thread of this pipeline only: anchoring of PTS to the wall clock. */
    bool based;
    uint64_t base_pts, last_pts;
    int64_t base_wall;
    /* The same anchoring for audio: wall = PTS + off, under mtx (written by the encoder thread, read by the audio thread). */
    bool off_ok;
    int64_t off;

    bool has_audio;
    Audio aud;
};

Stream g_st[RTSP_MAX_STREAMS];
int g_nst;
int g_acodec;                      /* 0 — no audio, 1 — AAC, 2 — G.711A (rtsp_audio) */
unsigned g_arate;
char g_aconfig[8];                 /* AudioSpecificConfig of AAC in hex, for SDP */

/* live555 thread only (after rtsp_run). */
BasicTaskScheduler0 *g_sched;      /* SingleStep() is public only here */
UsageEnvironment *g_env;
RTSPServer *g_server;
UserAuthenticationDatabase *g_auth;

pthread_t g_thread;
volatile char g_quit;
bool g_running;
int g_wake[2] = { -1, -1 };        /* wake SingleStep on stop */

void msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void msg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmsg("rtsp", fmt, ap);
    va_end(ap);
}

/* Under st->mtx. The client needs a keyframe that comes after this moment: the number is remembered here, not
 * when the live555 thread wakes up — otherwise the IDR requested for the client could already be in the ring and count as old. */
void restart_locked(Stream *st)
{
    st->restart = true;
    st->start_min = st->ring ? ring_head(st->ring) : 0;
    st->need_idr = true;
}

void drain_pipe(int fd)
{
    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0)
        ;
}

int pipe_nb(int fd[2])
{
    if (pipe(fd))
        return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(fd[i], F_SETFL, fcntl(fd[i], F_GETFL) | O_NONBLOCK);
        fcntl(fd[i], F_SETFD, FD_CLOEXEC);
    }
    return 0;
}

/* Annex-B → NAL units without start codes (00 00 01 and 00 00 00 01), trailing zeros are cut off. */
void split_nals(const uint8_t *b, unsigned n, std::vector<Nal> &out)
{
    unsigned i = 0, start = 0;
    bool in = false;

    out.clear();
    while (i + 3 <= n) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            if (in) {
                unsigned end = i;
                while (end > start && b[end - 1] == 0)
                    end--;
                if (end > start)
                    out.push_back(Nal{ b + start, end - start });
            }
            i += 3;
            start = i;
            in = true;
        } else {
            i++;
        }
    }
    if (!in) {                      /* no start codes — treat the whole buffer as one NAL */
        if (n)
            out.push_back(Nal{ b, n });
        return;
    }
    while (n > start && b[n - 1] == 0)
        n--;
    if (n > start)
        out.push_back(Nal{ b + start, n - start });
}

/* ---------- source: frames from the ring → NAL units ---------- */

class LiveSource : public FramedSource {
public:
    static LiveSource *createNew(UsageEnvironment &env, Stream *st) { return new LiveSource(env, st); }

protected:
    LiveSource(UsageEnvironment &env, Stream *st)
        : FramedSource(env), fSt(st), fBuf(NULL), fCap(0), fLen(0), fSeq(0), fMin(0), fGen(0), fWait(true), fIdx(0)
    {
        fPts.tv_sec = fPts.tv_usec = 0;
        pthread_mutex_lock(&st->mtx);
        st->consumer = true;
        fGen = st->ring_gen;            /* "new ring" — only a change after this moment */
        restart_locked(st);
        pthread_mutex_unlock(&st->mtx);
        drain_pipe(st->pipe[0]);
        env.taskScheduler().setBackgroundHandling(st->pipe[0], SOCKET_READABLE, onWake, this);
    }

    virtual ~LiveSource()
    {
        envir().taskScheduler().disableBackgroundHandling(fSt->pipe[0]);
        pthread_mutex_lock(&fSt->mtx);
        fSt->consumer = false;
        pthread_mutex_unlock(&fSt->mtx);
        free(fBuf);
    }

    virtual void doGetNextFrame() { deliver(); }

private:
    static void onWake(void *cd, int)
    {
        LiveSource *s = static_cast<LiveSource *>(cd);
        drain_pipe(s->fSt->pipe[0]);
        if (s->isCurrentlyAwaitingData())
            s->deliver();
    }

    /* Next ring frame → fBuf, time — into fPts. false — no frame yet (we wait for onWake). Under fSt->mtx:
     * the encoder thread may change or remove the ring (rtsp_ring). The lock does not stop the ring writer, so
     * after copying — ring_valid(): a frame overwritten during the copy is discarded.
     * The source cannot keep up (the client does not read over TCP): a frame was overwritten before it was taken, or the source lags
     * the encoder by more than LAG_MAX_US — with event recording the ring holds many seconds, and without this limit
     * the client would get them in one batch and stay delayed. Then why is the reason, and on only from a new
     * keyframe (it is requested). No memory for a frame — nomem: the frame is skipped until the next keyframe, no IDR is
     * requested (it would not fit either). */
    bool fetch(const char *&why, bool &nomem, bool &key)
    {
        struct ring_frame f, last;
        struct ring *r;
        bool got = false;
        int64_t t;

        pthread_mutex_lock(&fSt->mtx);
        r = fSt->off_ok ? fSt->ring : NULL;         /* until PTS is anchored to the clock (rtsp_frame) the frame time is unknown */
        if (r && fSt->restart) {
            fSt->restart = false;
            fWait = true;
            fMin = fSt->start_min;
        }
        if (r && fSt->ring_gen != fGen) {           /* new ring: any keyframe in it is new */
            fGen = fSt->ring_gen;
            fWait = true;
            fMin = 0;
        }
        while (r && !got) {
            uint64_t head;
            int ret;

            if (fWait) {
                uint64_t k = ring_seek(r, 0, fMin);    /* the oldest keyframe not before fMin */

                if (k == RING_NONE)
                    break;
                fSeq = k;
                fWait = false;
            }
            ret = ring_get(r, fSeq, &f);
            if (!ret)
                break;
            head = ring_head(r);
            if (ret < 0) {
                why = "frames overwritten in the ring";
            } else if (head > fSeq + 1 && ring_get(r, head - 1, &last) == 1 && last.pts > f.pts + LAG_MAX_US) {
                why = "more than 1.5 s behind the encoder";
            } else {
                if (f.len > fCap) {
                    uint8_t *nb = (uint8_t *)realloc(fBuf, f.len + 16384);

                    if (nb) {
                        fBuf = nb;
                        fCap = f.len + 16384;
                    }
                }
                if (f.len > fCap) {                 /* no memory: without this frame the rest up to a keyframe are of no use */
                    nomem = true;
                    fWait = true;
                    fMin = fSeq + 1;
                    continue;
                }
                memcpy(fBuf, f.data, f.len);
                got = ring_valid(r, &f) != 0;
                if (!got)
                    why = "frames overwritten in the ring";
            }
            if (!got) {
                fWait = true;
                fMin = head;
                fSt->need_idr = true;
            }
        }
        if (got) {
            fLen = f.len;
            key = f.key != 0;
            fSeq++;
            t = (int64_t)f.pts + fSt->off;          /* the same wall clock anchoring as for audio */
            fPts.tv_sec = (time_t)(t / 1000000);
            fPts.tv_usec = (suseconds_t)(t % 1000000);
        }
        pthread_mutex_unlock(&fSt->mtx);
        return got;
    }

    /* Next frame → fNals. false if there is none yet. */
    bool nextFrame()
    {
        bool has_sps = false, nomem = false, key = false, got;
        const char *why = NULL;

        fNals.clear();
        fIdx = 0;
        got = fetch(why, nomem, key);
        if (why)
            msg("/%s: client too slow: %s, waiting for key frame", fSt->path.c_str(), why);
        if (nomem) {
            static time_t last;         /* live555 thread only */
            time_t now = time(NULL);

            if (now - last >= 10) {
                last = now;
                msg("/%s: no memory for a frame buffer: frames skipped up to the next key frame", fSt->path.c_str());
            }
        }
        if (!got)
            return false;
        split_nals(fBuf, fLen, fNals);
        if (key) {
            for (size_t i = 0; i < fNals.size(); i++)
                if ((fNals[i].p[0] & 0x1f) == 7)
                    has_sps = true;
            if (!has_sps) {
                fNals.insert(fNals.begin(), Nal{ fSt->pps, fSt->pps_len });
                fNals.insert(fNals.begin(), Nal{ fSt->sps, fSt->sps_len });
            }
        }
        return true;
    }

    void deliver()
    {
        while (fIdx >= fNals.size())
            if (!nextFrame())
                return;                 /* wait for onWake */

        const Nal &n = fNals[fIdx++];
        if (n.len > fMaxSize) {
            fFrameSize = fMaxSize;
            fNumTruncatedBytes = n.len - fMaxSize;
            msg("/%s: NAL %u bytes truncated to %u", fSt->path.c_str(), n.len, fMaxSize);
        } else {
            fFrameSize = n.len;
            fNumTruncatedBytes = 0;
        }
        memcpy(fTo, n.p, fFrameSize);
        fPresentationTime = fPts;
        fDurationInMicroseconds = 0;    /* live source: the encoder sets the pace */
        FramedSource::afterGetting(this);
    }

    Stream *fSt;
    uint8_t *fBuf;                      /* current frame: a copy from the ring, fNals point into it */
    unsigned fCap, fLen;
    struct timeval fPts;
    uint64_t fSeq, fMin;                /* next frame; with fWait — a keyframe with a number no less than fMin */
    unsigned fGen;
    bool fWait;
    std::vector<Nal> fNals;
    size_t fIdx;
};

/* ---------- server: larger send buffer for client sockets ---------- */

class LiveServer : public RTSPServer {
public:
    static LiveServer *createNew(UsageEnvironment &env, Port port, UserAuthenticationDatabase *auth)
    {
        int s4 = setUpOurSocket(env, port, AF_INET);
        int s6 = setUpOurSocket(env, port, AF_INET6);
        if (s4 < 0 && s6 < 0)
            return NULL;
        return new LiveServer(env, s4, s6, port, auth);
    }

protected:
    LiveServer(UsageEnvironment &env, int s4, int s6, Port port, UserAuthenticationDatabase *auth)
        : RTSPServer(env, s4, s6, port, auth, 65) {}

    virtual ClientConnection *createNewClientConnection(int sock, struct sockaddr_storage const &addr)
    {
        static bool logged;
        unsigned was = getSendBufferSize(envir(), sock);
        unsigned now = was;

        if (was < TCP_SNDBUF)
            now = increaseSendBufferTo(envir(), sock, TCP_SNDBUF);
        if (!logged) {
            logged = true;
            msg("client socket SO_SNDBUF %u -> %u", was, now);
        }
        return RTSPServer::createNewClientConnection(sock, addr);
    }
};

/* ---------- subsession: H.264 with one shared source ---------- */

class LiveSubsession : public OnDemandServerMediaSubsession {
public:
    LiveSubsession(UsageEnvironment &env, Stream *st, unsigned kbps)
        : OnDemandServerMediaSubsession(env, True /* reuseFirstSource */), fSt(st), fKbps(kbps) {}

protected:
    virtual FramedSource *createNewStreamSource(unsigned, unsigned &estBitrate)
    {
        estBitrate = fKbps;
        return H264VideoStreamDiscreteFramer::createNew(envir(), LiveSource::createNew(envir(), fSt));
    }

    virtual RTPSink *createNewRTPSink(Groupsock *gs, unsigned char pt, FramedSource *)
    {
        /* SPS/PPS are known in advance — SDP is ready without a trial read of the source. */
        return H264VideoRTPSink::createNew(envir(), gs, pt, fSt->sps, fSt->sps_len, fSt->pps, fSt->pps_len);
    }

    virtual void startStream(unsigned clientSessionId, void *streamToken, TaskFunc *rtcpRRHandler,
                             void *rtcpRRHandlerClientData, unsigned short &rtpSeqNum, unsigned &rtpTimestamp,
                             ServerRequestAlternativeByteHandler *altHandler, void *altHandlerClientData)
    {
        OnDemandServerMediaSubsession::startStream(clientSessionId, streamToken, rtcpRRHandler,
            rtcpRRHandlerClientData, rtpSeqNum, rtpTimestamp, altHandler, altHandlerClientData);
        if (fSt->sessions.insert(clientSessionId).second) {
            pthread_mutex_lock(&fSt->mtx);
            fSt->need_idr = true;       /* a client joined a stream that is already running */
            if (!fSt->clients)          /* first in PLAY: the source was idle, old ring frames are not needed */
                restart_locked(fSt);
            fSt->clients = (int)fSt->sessions.size();
            pthread_mutex_unlock(&fSt->mtx);
            msg("/%s: client %08x playing, %d total", fSt->path.c_str(), clientSessionId, (int)fSt->sessions.size());
        }
    }

    virtual void deleteStream(unsigned clientSessionId, void *&streamToken)
    {
        if (fSt->sessions.erase(clientSessionId)) {
            pthread_mutex_lock(&fSt->mtx);
            fSt->clients = (int)fSt->sessions.size();
            pthread_mutex_unlock(&fSt->mtx);
            msg("/%s: client %08x gone, %d left", fSt->path.c_str(), clientSessionId, (int)fSt->sessions.size());
        }
        OnDemandServerMediaSubsession::deleteStream(clientSessionId, streamToken);
    }

private:
    Stream *fSt;
    unsigned fKbps;
};

/* ---------- audio: source and subsession ---------- */

class AudioSource : public FramedSource {
public:
    static AudioSource *createNew(UsageEnvironment &env, Audio *a) { return new AudioSource(env, a); }

protected:
    AudioSource(UsageEnvironment &env, Audio *a) : FramedSource(env), fA(a)
    {
        pthread_mutex_lock(&a->mtx);
        for (size_t i = 0; i < a->q.size(); i++)
            free(a->q[i].buf);
        a->q.clear();
        a->consumer = true;
        pthread_mutex_unlock(&a->mtx);
        drain_pipe(a->pipe[0]);
        env.taskScheduler().setBackgroundHandling(a->pipe[0], SOCKET_READABLE, onWake, this);
    }

    virtual ~AudioSource()
    {
        envir().taskScheduler().disableBackgroundHandling(fA->pipe[0]);
        pthread_mutex_lock(&fA->mtx);
        fA->consumer = false;
        for (size_t i = 0; i < fA->q.size(); i++)
            free(fA->q[i].buf);
        fA->q.clear();
        pthread_mutex_unlock(&fA->mtx);
    }

    virtual void doGetNextFrame() { deliver(); }

private:
    static void onWake(void *cd, int)
    {
        AudioSource *s = static_cast<AudioSource *>(cd);
        drain_pipe(s->fA->pipe[0]);
        if (s->isCurrentlyAwaitingData())
            s->deliver();
    }

    void deliver()
    {
        Frame f;

        pthread_mutex_lock(&fA->mtx);
        if (fA->q.empty()) {
            pthread_mutex_unlock(&fA->mtx);
            return;                     /* wait for onWake */
        }
        f = fA->q.front();
        fA->q.pop_front();
        pthread_mutex_unlock(&fA->mtx);

        if (f.len > fMaxSize) {
            fFrameSize = fMaxSize;
            fNumTruncatedBytes = f.len - fMaxSize;
        } else {
            fFrameSize = f.len;
            fNumTruncatedBytes = 0;
        }
        memcpy(fTo, f.buf, fFrameSize);
        free(f.buf);
        fPresentationTime = f.pts;
        fDurationInMicroseconds = 0;
        FramedSource::afterGetting(this);
    }

    Audio *fA;
};

class AudioSubsession : public OnDemandServerMediaSubsession {
public:
    AudioSubsession(UsageEnvironment &env, Stream *st)
        : OnDemandServerMediaSubsession(env, True /* reuseFirstSource */), fSt(st) {}

protected:
    virtual FramedSource *createNewStreamSource(unsigned, unsigned &estBitrate)
    {
        estBitrate = g_acodec == 1 ? 40 : 64;
        return AudioSource::createNew(envir(), &fSt->aud);
    }

    virtual RTPSink *createNewRTPSink(Groupsock *gs, unsigned char pt, FramedSource *)
    {
        if (g_acodec == 1)
            return MPEG4GenericRTPSink::createNew(envir(), gs, pt, g_arate, "audio", "AAC-hbr", g_aconfig, 1);
        return SimpleRTPSink::createNew(envir(), gs, 8, 8000, "audio", "PCMA", 1, False);
    }

    virtual void startStream(unsigned clientSessionId, void *streamToken, TaskFunc *rtcpRRHandler,
                             void *rtcpRRHandlerClientData, unsigned short &rtpSeqNum, unsigned &rtpTimestamp,
                             ServerRequestAlternativeByteHandler *altHandler, void *altHandlerClientData)
    {
        OnDemandServerMediaSubsession::startStream(clientSessionId, streamToken, rtcpRRHandler,
            rtcpRRHandlerClientData, rtpSeqNum, rtpTimestamp, altHandler, altHandlerClientData);
        if (fSt->aud.sessions.insert(clientSessionId).second) {
            pthread_mutex_lock(&fSt->aud.mtx);
            fSt->aud.clients = (int)fSt->aud.sessions.size();
            pthread_mutex_unlock(&fSt->aud.mtx);
            msg("/%s: client %08x playing audio", fSt->path.c_str(), clientSessionId);
        }
    }

    virtual void deleteStream(unsigned clientSessionId, void *&streamToken)
    {
        if (fSt->aud.sessions.erase(clientSessionId)) {
            pthread_mutex_lock(&fSt->aud.mtx);
            fSt->aud.clients = (int)fSt->aud.sessions.size();
            if (!fSt->aud.clients) {
                for (size_t i = 0; i < fSt->aud.q.size(); i++)
                    free(fSt->aud.q[i].buf);
                fSt->aud.q.clear();
            }
            pthread_mutex_unlock(&fSt->aud.mtx);
        }
        OnDemandServerMediaSubsession::deleteStream(clientSessionId, streamToken);
    }

private:
    Stream *fSt;
};

void on_wake(void *, int)
{
    drain_pipe(g_wake[0]);
}

void *loop(void *)
{
    g_sched->setBackgroundHandling(g_wake[0], SOCKET_READABLE, on_wake, NULL);
    while (!g_quit)
        g_sched->SingleStep(500000);    /* 0.5 s — to notice g_quit; frames wake select through the pipe */
    return NULL;
}

void close_pipe(int fd[2])
{
    for (int i = 0; i < 2; i++) {
        if (fd[i] >= 0)
            close(fd[i]);
        fd[i] = -1;
    }
}

void cleanup()
{
    if (g_server)
        Medium::close(g_server);
    g_server = NULL;
    delete g_auth;
    g_auth = NULL;
    if (g_env)
        g_env->reclaim();
    g_env = NULL;
    delete g_sched;
    g_sched = NULL;
    close_pipe(g_wake);
    for (int i = 0; i < g_nst; i++) {
        Stream *st = &g_st[i];

        close_pipe(st->pipe);
        pthread_mutex_lock(&st->mtx);
        st->consumer = false;
        st->clients = 0;
        pthread_mutex_unlock(&st->mtx);
        st->sessions.clear();
        if (st->has_audio) {
            close_pipe(st->aud.pipe);
            pthread_mutex_lock(&st->aud.mtx);
            for (size_t j = 0; j < st->aud.q.size(); j++)
                free(st->aud.q[j].buf);
            st->aud.q.clear();
            st->aud.consumer = false;
            st->aud.clients = 0;
            pthread_mutex_unlock(&st->aud.mtx);
            st->aud.sessions.clear();
            st->has_audio = false;
        }
    }
    g_nst = 0;
    g_acodec = 0;
}

/* Encoder PTS (us, monotonic) → wall-clock time, as live555 expects (RTCP SR). Encoder thread only. */
struct timeval pts_to_wall(Stream *st, uint64_t pts_us)
{
    struct timeval tv;
    int64_t wall, t;

    gettimeofday(&tv, NULL);
    wall = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    if (!pts_us)
        return tv;
    t = st->base_wall + (int64_t)(pts_us - st->base_pts);
    /* First anchoring, PTS going backwards or a discrepancy > 1 s (NTP changed the clock) — re-anchor. */
    if (!st->based || pts_us < st->last_pts || t - wall > 1000000 || wall - t > 1000000) {
        if (st->based)                  /* time jump at the clients: visible in the log (VLC hangs, 5.20) */
            msg("/%s: rebase: pts %s by %lld ms, wall - mapped %+lld ms", st->path.c_str(),
                pts_us < st->last_pts ? "back" : "step", (long long)((int64_t)pts_us - (int64_t)st->last_pts) / 1000,
                (long long)(wall - t) / 1000);
        st->based = true;
        st->base_pts = pts_us;
        st->base_wall = wall;
        t = wall;
        pthread_mutex_lock(&st->mtx);
        st->off = wall - (int64_t)pts_us;
        st->off_ok = true;
        pthread_mutex_unlock(&st->mtx);
    }
    st->last_pts = pts_us;
    tv.tv_sec = (time_t)(t / 1000000);
    tv.tv_usec = (suseconds_t)(t % 1000000);
    return tv;
}

Stream *stream(int id)
{
    return g_running && id >= 0 && id < g_nst ? &g_st[id] : NULL;
}

} /* namespace */

extern "C" int rtsp_start(int port, const char *auth)
{
    if (g_server)
        return -1;
    OutPacketBuffer::maxSize = MAX_NAL_SIZE;
    g_sched = BasicTaskScheduler::createNew();
    g_env = BasicUsageEnvironment::createNew(*g_sched);
    if (pipe_nb(g_wake)) {
        msg("pipe: %s", strerror(errno));
        cleanup();
        return -1;
    }
    if (auth && *auth) {
        const char *colon = strchr(auth, ':');
        std::string user(auth, colon ? (size_t)(colon - auth) : strlen(auth));
        g_auth = new UserAuthenticationDatabase;
        g_auth->addUserRecord(user.c_str(), colon ? colon + 1 : "");
    }
    g_server = LiveServer::createNew(*g_env, Port(port), g_auth);
    if (!g_server) {
        msg("cannot listen on port %d: %s", port, g_env->getResultMsg());
        cleanup();
        return -1;
    }
    return 0;
}

extern "C" int rtsp_add(const char *path, const uint8_t *hdr, unsigned hdr_len, unsigned kbps)
{
    std::vector<Nal> nals;
    ServerMediaSession *sms;
    Stream *st;
    char *url;

    if (!g_server || g_running || g_nst >= RTSP_MAX_STREAMS)
        return -1;
    for (int i = 0; i < g_nst; i++) {
        if (g_st[i].path == path) {
            msg("/%s: path already used by another stream", path);
            return -1;
        }
    }
    st = &g_st[g_nst];
    pthread_mutex_init(&st->mtx, NULL);
    st->ring = NULL;
    st->ring_gen = 0;
    st->consumer = st->restart = st->need_idr = st->based = false;
    st->clients = 0;
    st->sps_len = st->pps_len = 0;
    st->path = path;
    split_nals(hdr, hdr_len, nals);
    for (size_t i = 0; i < nals.size(); i++) {
        unsigned t = nals[i].p[0] & 0x1f;
        if (t == 7 && nals[i].len <= sizeof(st->sps)) {
            memcpy(st->sps, nals[i].p, nals[i].len);
            st->sps_len = nals[i].len;
        } else if (t == 8 && nals[i].len <= sizeof(st->pps)) {
            memcpy(st->pps, nals[i].p, nals[i].len);
            st->pps_len = nals[i].len;
        }
    }
    if (!st->sps_len || !st->pps_len) {
        msg("/%s: no SPS/PPS in encoder header (%u bytes), stream disabled", path, hdr_len);
        return -1;
    }
    if (pipe_nb(st->pipe)) {
        msg("pipe: %s", strerror(errno));
        return -1;
    }
    st->off_ok = false;
    st->has_audio = false;
    if (g_acodec) {
        pthread_mutex_init(&st->aud.mtx, NULL);
        st->aud.consumer = false;
        st->aud.clients = 0;
        if (pipe_nb(st->aud.pipe)) {
            msg("pipe: %s", strerror(errno));
            close_pipe(st->pipe);
            return -1;
        }
        st->has_audio = true;
    }
    sms = ServerMediaSession::createNew(*g_env, path, "vrec", st->has_audio ? "camera live H.264 + audio"
                                                                             : "camera live H.264");
    sms->addSubsession(new LiveSubsession(*g_env, st, kbps));
    if (st->has_audio)
        sms->addSubsession(new AudioSubsession(*g_env, st));
    g_server->addServerMediaSession(sms);

    url = g_server->rtspURL(sms);
    msg("serving %s%s, SPS %u + PPS %u bytes%s", url, g_auth ? " (digest auth)" : "", st->sps_len, st->pps_len,
        !st->has_audio ? "" : g_acodec == 1 ? ", audio AAC" : ", audio PCMA");
    delete[] url;
    return g_nst++;
}

extern "C" int rtsp_audio(int codec, unsigned rate)
{
    static const unsigned rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000,
                                      11025, 8000, 7350 };
    unsigned idx;

    if (!g_server || g_running || g_nst)
        return -1;                      /* only before rtsp_add */
    if (codec == 1) {
        for (idx = 0; idx < sizeof(rates) / sizeof(rates[0]) && rates[idx] != rate; idx++)
            ;
        if (idx == sizeof(rates) / sizeof(rates[0]))
            return -1;
        /* AudioSpecificConfig: object type 2 (AAC-LC, 5 bits), frequency index (4 bits), channels 1 (4 bits), 000. */
        snprintf(g_aconfig, sizeof(g_aconfig), "%02X%02X", (2 << 3) | (idx >> 1), ((idx & 1) << 7) | (1 << 3));
    } else if (codec == 2) {
        if (rate != 8000)
            return -1;
    } else {
        return -1;
    }
    g_acodec = codec;
    g_arate = rate;
    return 0;
}

extern "C" void rtsp_push_audio(const uint8_t *p, unsigned len, uint64_t pts_us)
{
    char c = 1;

    if (!g_running || !g_acodec)
        return;
    /* AAC: strip ADTS (7 bytes, 9 with CRC); RTP per RFC 3640 carries the bare frame. */
    if (g_acodec == 1) {
        unsigned h;

        if (len < 7 || p[0] != 0xFF || (p[1] & 0xF0) != 0xF0)
            return;
        h = (p[1] & 1) ? 7 : 9;
        if (len <= h)
            return;
        p += h;
        len -= h;
    }
    for (int i = 0; i < g_nst; i++) {
        Stream *st = &g_st[i];
        Audio *a = &st->aud;
        struct timeval tv;
        int64_t t;
        uint8_t *buf;

        if (!st->has_audio)
            continue;
        pthread_mutex_lock(&st->mtx);
        if (st->off_ok) {
            t = (int64_t)pts_us + st->off;
            tv.tv_sec = (time_t)(t / 1000000);
            tv.tv_usec = (suseconds_t)(t % 1000000);
        } else {
            gettimeofday(&tv, NULL);    /* no video yet: own time scale, the player will adjust */
        }
        pthread_mutex_unlock(&st->mtx);

        pthread_mutex_lock(&a->mtx);
        if (!a->consumer || !a->clients) {
            pthread_mutex_unlock(&a->mtx);
            continue;
        }
        if (a->q.size() >= AUDIO_QUEUE_MAX) {      /* the client cannot keep up: the old is not needed */
            free(a->q.front().buf);
            a->q.pop_front();
        }
        buf = (uint8_t *)malloc(len);
        if (!buf) {
            pthread_mutex_unlock(&a->mtx);
            continue;
        }
        memcpy(buf, p, len);
        a->q.push_back(Frame{ buf, len, tv, true });
        pthread_mutex_unlock(&a->mtx);
        if (write(a->pipe[1], &c, 1) < 0 && errno != EAGAIN)
            msg("wake pipe: %s", strerror(errno));
    }
}

extern "C" int rtsp_audio_clients(void)
{
    int n = 0;

    if (!g_running)
        return 0;
    for (int i = 0; i < g_nst; i++) {
        if (!g_st[i].has_audio)
            continue;
        pthread_mutex_lock(&g_st[i].aud.mtx);
        n += g_st[i].aud.clients;
        pthread_mutex_unlock(&g_st[i].aud.mtx);
    }
    return n;
}

extern "C" int rtsp_run(void)
{
    if (!g_server || g_running)
        return -1;
    if (!g_nst) {
        msg("no streams, RTSP disabled");
        cleanup();
        return -1;
    }
    g_quit = 0;
    if (pthread_create(&g_thread, NULL, loop, NULL)) {
        msg("pthread_create failed");
        cleanup();
        return -1;
    }
    g_running = true;
    return 0;
}

extern "C" void rtsp_ring(int id, struct ring *r)
{
    Stream *st = stream(id);

    if (!st)
        return;
    pthread_mutex_lock(&st->mtx);       /* the source reads the ring under this lock: after leaving it the old one is free */
    st->ring = r;
    st->start_min = 0;                  /* numbers in the new ring start from zero */
    if (r)
        st->ring_gen++;
    pthread_mutex_unlock(&st->mtx);
}

extern "C" void rtsp_frame(int id, uint64_t pts_us)
{
    Stream *st = stream(id);
    bool wake;
    char c = 1;

    if (!st)
        return;
    pts_to_wall(st, pts_us);            /* always, so that the anchoring does not drift between clients */
    pthread_mutex_lock(&st->mtx);
    wake = st->consumer && st->clients;
    pthread_mutex_unlock(&st->mtx);
    if (wake && write(st->pipe[1], &c, 1) < 0 && errno != EAGAIN)
        msg("wake pipe: %s", strerror(errno));
}

extern "C" int rtsp_need_idr(int id)
{
    Stream *st = stream(id);
    int r;

    if (!st)
        return 0;
    pthread_mutex_lock(&st->mtx);
    r = st->need_idr;
    st->need_idr = false;
    pthread_mutex_unlock(&st->mtx);
    return r;
}

extern "C" int rtsp_clients(int id)
{
    Stream *st = stream(id);
    int n;

    if (!st)
        return 0;
    pthread_mutex_lock(&st->mtx);
    n = st->clients;
    pthread_mutex_unlock(&st->mtx);
    return n;
}

extern "C" void rtsp_stop(void)
{
    char c = 1;

    if (g_running) {
        g_quit = 1;
        if (write(g_wake[1], &c, 1) < 0) {
            /* not a problem: SingleStep will wake on the 0.5 s timeout */
        }
        pthread_join(g_thread, NULL);
        g_running = false;
    }
    cleanup();
}
