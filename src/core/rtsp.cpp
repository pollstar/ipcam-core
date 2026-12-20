/*
 * RTSP-сервер для vrec на live555 (ROADMAP_SD 5.4). Интерфейс и общая схема — rtsp.h.
 *
 * Потоки: поток кодера (vrec) кладёт кадр в кольцо кадров конвейера (ring.c, ROADMAP_SD 5.45) и вызывает
 * rtsp_frame() — тот будит поток live555 байтом в pipe (select() в live555 будит только сокет/fd, triggerEvent
 * его не прерывает). Поток live555 — читатель кольца: забирает кадры по номеру со своей позиции, копирует
 * очередной кадр в свой буфер (NAL-юниты отдаются по одному за несколько проходов планировщика, а кольцо за
 * это время может затереть кадр), режет его на NAL-юниты и отдаёт H264VideoStreamDiscreteFramer →
 * H264VideoRTPSink. Своей очереди кадров нет: память под видео — один буфер на поток размером с кадр.
 *
 * Потоков (конвейеров vrec) может быть несколько, у каждого свой путь, очередь и pipe — struct Stream.
 * Один источник на всех клиентов потока (reuseFirstSource): кадры копируются один раз.
 * Источник создаётся на SETUP и закрывается с последней сессией. Поток live555 будится, только пока хотя бы
 * один клиент в PLAY: клиент, бросивший сессию после SETUP (VLC при неудачной попытке по UDP), держит
 * источник до таймаута сессии (65 с). Первый клиент в PLAY начинает с ключевого кадра, который придёт после
 * этого (он запрашивается), а не со старых кадров кольца: иначе клиент отставал бы на их длительность.
 * Новому клиенту нужен ключевой кадр — rtsp_need_idr() сообщает vrec, тот вызывает AW_MPI_VENC_RequestIDR.
 * Перед каждым IDR вставляются SPS/PPS, если кодер их сам не положил: клиенты, подключившиеся позже,
 * и плееры, не читающие sprop-parameter-sets из SDP, начинают показывать с первого же I-кадра.
 * Если клиент не успевает — источник отстал от кодера больше чем на 1.5 с или кольцо затёрло кадр, которого он
 * ещё не забрал, — источник пропускает всё до следующего I-кадра (он запрашивается); памяти такой клиент не держит.
 *
 * RTP по TCP: если send() клиенту не проходит за 3 с (RTPINTERFACE_BLOCKING_WRITE_TIMEOUT_MS в
 * tools/build_live555.sh, у live555 по умолчанию 500 мс), live555 снимает с сокета RTP, а RTSP-сессия
 * остаётся (клиент висит без кадров). Патч tools/live555-patches/0001 пишет это в лог и закрывает соединение,
 * чтобы клиент переподключился. Реже это случается с бо́льшим SO_SNDBUF клиентских сокетов (TCP_SNDBUF):
 * всплеск даёт I-кадр, который запрашивается при каждом новом клиенте.
 *
 * Звук (ROADMAP_SD 5.20): у каждого потока вторая подсессия со своей очередью (struct Audio), источник
 * AudioSource отдаёт пакет кодера целиком. AAC — MPEG4GenericRTPSink (RFC 3640, AAC-hbr), заголовок ADTS
 * снимается, config для SDP — AudioSpecificConfig из частоты; G.711 A-law — SimpleRTPSink, PCMA (PT 8).
 * Метки времени звука переводятся в настенные по привязке видео этого потока (Stream::off): плеер сводит
 * звук с картинкой по RTCP SR, и у обеих подсессий должна быть одна шкала.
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

const unsigned MAX_NAL_SIZE     = 512 * 1024;  /* OutPacketBuffer: больше I-кадра 1080p на разумном битрейте */
const unsigned TCP_SNDBUF       = 256 * 1024;  /* пара I-кадров 1080p при 2 Мбит/с; ядро урежет до wmem_max */
const uint64_t LAG_MAX_US = 1500000;           /* источник отстал от кодера больше — дальше с нового I-кадра */
const unsigned AUDIO_QUEUE_MAX  = 64;          /* пакетов звука в очереди (AAC 16 кГц — 4 с) */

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

/* Звук потока. Поля до sessions — общие с потоком звука, только под mtx. */
struct Audio {
    pthread_mutex_t mtx;
    std::deque<Frame> q;
    bool consumer;
    int clients;

    std::set<unsigned> sessions;    /* только поток live555 */
    int pipe[2];
};

/* Поток H.264 одного конвейера. Поля до sessions — общие с потоком кодера, только под mtx. */
struct Stream {
    pthread_mutex_t mtx;
    struct ring *ring;      /* кольцо кадров конвейера или NULL (rtsp_ring); источник читает его под mtx */
    unsigned ring_gen;      /* растёт с каждым новым кольцом: номера кадров начинаются заново */
    bool consumer;          /* источник live555 существует (есть клиент) */
    bool restart;           /* источнику: начать с ключевого кадра с номером не меньше start_min */
    uint64_t start_min;     /* номер следующего кадра кольца на момент PLAY (или SETUP): IDR для клиента — после */
    bool need_idr;          /* попросить у кодера IDR */
    int clients;            /* сессий в PLAY; поток live555 будится только при clients > 0 */

    std::set<unsigned> sessions;    /* только поток live555 */
    std::string path;
    uint8_t sps[256], pps[256];
    unsigned sps_len, pps_len;
    int pipe[2];

    /* Только поток кодера этого конвейера: привязка PTS к настенным часам. */
    bool based;
    uint64_t base_pts, last_pts;
    int64_t base_wall;
    /* Та же привязка для звука: настенное = PTS + off, под mtx (пишет поток кодера, читает поток звука). */
    bool off_ok;
    int64_t off;

    bool has_audio;
    Audio aud;
};

Stream g_st[RTSP_MAX_STREAMS];
int g_nst;
int g_acodec;                      /* 0 — без звука, 1 — AAC, 2 — G.711A (rtsp_audio) */
unsigned g_arate;
char g_aconfig[8];                 /* AudioSpecificConfig AAC в hex, для SDP */

/* Только поток live555 (после rtsp_run). */
BasicTaskScheduler0 *g_sched;      /* SingleStep() публичен только здесь */
UsageEnvironment *g_env;
RTSPServer *g_server;
UserAuthenticationDatabase *g_auth;

pthread_t g_thread;
volatile char g_quit;
bool g_running;
int g_wake[2] = { -1, -1 };        /* разбудить SingleStep при остановке */

void msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void msg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vmsg("rtsp", fmt, ap);
    va_end(ap);
}

/* Под st->mtx. Клиенту нужен ключевой кадр, который придёт после этого момента: номер запоминается здесь, а не
 * когда проснётся поток live555, — иначе запрошенный для клиента IDR мог бы уже лежать в кольце и считаться старым. */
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

/* Annex-B → NAL-юниты без стартовых кодов (00 00 01 и 00 00 00 01), хвостовые нули отрезаются. */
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
    if (!in) {                      /* без стартовых кодов — считаем весь буфер одним NAL */
        if (n)
            out.push_back(Nal{ b, n });
        return;
    }
    while (n > start && b[n - 1] == 0)
        n--;
    if (n > start)
        out.push_back(Nal{ b + start, n - start });
}

/* ---------- источник: кадры из кольца → NAL-юниты ---------- */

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
        fGen = st->ring_gen;            /* «новое кольцо» — только смена после этого момента */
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

    /* Следующий кадр кольца → fBuf, время — в fPts. false — кадра пока нет (ждём onWake). Под fSt->mtx:
     * кольцо может сменить или убрать поток кодера (rtsp_ring). Писателя кольца замок не останавливает, поэтому
     * после копирования — ring_valid(): кадр, затёртый во время копирования, выбрасывается.
     * Источник не успевает (клиент по TCP не читает): кадр затёрт раньше, чем забран, или источник отстал от
     * кодера больше чем на LAG_MAX_US — кольцо при записи по событию держит много секунд, и без этого предела
     * клиент получил бы их пачкой и остался с задержкой. Тогда why — причина, дальше только с нового ключевого
     * кадра (запрашивается). Нет памяти под кадр — nomem: кадр пропускается до следующего ключевого, IDR не
     * запрашивается (он не поместился бы так же). */
    bool fetch(const char *&why, bool &nomem, bool &key)
    {
        struct ring_frame f, last;
        struct ring *r;
        bool got = false;
        int64_t t;

        pthread_mutex_lock(&fSt->mtx);
        r = fSt->off_ok ? fSt->ring : NULL;         /* до привязки PTS к часам (rtsp_frame) время кадра неизвестно */
        if (r && fSt->restart) {
            fSt->restart = false;
            fWait = true;
            fMin = fSt->start_min;
        }
        if (r && fSt->ring_gen != fGen) {           /* новое кольцо: любой ключевой кадр в нём — новый */
            fGen = fSt->ring_gen;
            fWait = true;
            fMin = 0;
        }
        while (r && !got) {
            uint64_t head;
            int ret;

            if (fWait) {
                uint64_t k = ring_seek(r, 0, fMin);    /* самый старый ключевой не раньше fMin */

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
                if (f.len > fCap) {                 /* памяти нет: без этого кадра остальные до ключевого не нужны */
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
            t = (int64_t)f.pts + fSt->off;          /* та же привязка к настенным часам, что у звука */
            fPts.tv_sec = (time_t)(t / 1000000);
            fPts.tv_usec = (suseconds_t)(t % 1000000);
        }
        pthread_mutex_unlock(&fSt->mtx);
        return got;
    }

    /* Следующий кадр → fNals. false, если его пока нет. */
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
            static time_t last;         /* только поток live555 */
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
                return;                 /* ждём onWake */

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
        fDurationInMicroseconds = 0;    /* живой источник: темп задаёт кодер */
        FramedSource::afterGetting(this);
    }

    Stream *fSt;
    uint8_t *fBuf;                      /* текущий кадр: копия из кольца, на неё смотрят fNals */
    unsigned fCap, fLen;
    struct timeval fPts;
    uint64_t fSeq, fMin;                /* следующий кадр; при fWait — ключевой с номером не меньше fMin */
    unsigned fGen;
    bool fWait;
    std::vector<Nal> fNals;
    size_t fIdx;
};

/* ---------- сервер: больший буфер отправки клиентским сокетам ---------- */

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

/* ---------- подсессия: H.264 с одним общим источником ---------- */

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
        /* SPS/PPS известны заранее — SDP готов без пробного чтения источника. */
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
            fSt->need_idr = true;       /* клиент подключился к уже идущему потоку */
            if (!fSt->clients)          /* первый в PLAY: источник простаивал, старые кадры кольца не нужны */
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

/* ---------- звук: источник и подсессия ---------- */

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
            return;                     /* ждём onWake */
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
        g_sched->SingleStep(500000);    /* 0.5 с — чтобы заметить g_quit; кадры будят select через pipe */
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

/* PTS кодера (мкс, монотонные) → настенное время, как ждёт live555 (RTCP SR). Только поток кодера. */
struct timeval pts_to_wall(Stream *st, uint64_t pts_us)
{
    struct timeval tv;
    int64_t wall, t;

    gettimeofday(&tv, NULL);
    wall = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    if (!pts_us)
        return tv;
    t = st->base_wall + (int64_t)(pts_us - st->base_pts);
    /* Первая привязка, PTS назад или расхождение > 1 с (часы перевёл NTP) — перепривязать. */
    if (!st->based || pts_us < st->last_pts || t - wall > 1000000 || wall - t > 1000000) {
        if (st->based)                  /* скачок времени у клиентов: видно в логе (зависания VLC, 5.20) */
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
        return -1;                      /* только до rtsp_add */
    if (codec == 1) {
        for (idx = 0; idx < sizeof(rates) / sizeof(rates[0]) && rates[idx] != rate; idx++)
            ;
        if (idx == sizeof(rates) / sizeof(rates[0]))
            return -1;
        /* AudioSpecificConfig: object type 2 (AAC-LC, 5 бит), индекс частоты (4 бита), каналов 1 (4 бита), 000. */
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
    /* AAC: снять ADTS (7 байт, 9 — с CRC); RTP по RFC 3640 несёт голый кадр. */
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
            gettimeofday(&tv, NULL);    /* видео ещё не шло: шкала своя, плеер подстроится */
        }
        pthread_mutex_unlock(&st->mtx);

        pthread_mutex_lock(&a->mtx);
        if (!a->consumer || !a->clients) {
            pthread_mutex_unlock(&a->mtx);
            continue;
        }
        if (a->q.size() >= AUDIO_QUEUE_MAX) {      /* клиент не успевает: старое не нужно */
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
    pthread_mutex_lock(&st->mtx);       /* источник читает кольцо под этим замком: после выхода старое свободно */
    st->ring = r;
    st->start_min = 0;                  /* в новом кольце номера с нуля */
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
    pts_to_wall(st, pts_us);            /* всегда, чтобы привязка не плыла между клиентами */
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
            /* не страшно: SingleStep проснётся по таймауту 0.5 с */
        }
        pthread_join(g_thread, NULL);
        g_running = false;
    }
    cleanup();
}
