/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* flaco on several threads: see flaco_mt.h.
 *
 * How it works. The stream's blocks go round a ring of jobs. The calling thread copies each
 * block's samples into the next free job; any thread takes a job and codes it into the job's own
 * output buffer, with an encoder of its own that is told which block it is (flaco_at); the
 * calling thread writes finished jobs in the stream's order and keeps the stream's books
 * (flaco_account), on one more Flaco that codes nothing. The MD5 of the audio has to see the
 * samples in order, so it is a piece of work of its own: one thread at a time has it, block
 * after block. While the calling thread can neither hand over a block nor write one, it does a
 * piece of work itself: `threads` threads work, none only waits.
 *
 * Nothing here decides anything about the bytes: that is all in flaco.c, which is the same code
 * on every thread.
 *
 * Map: the system's threads (Lock, Cond, Thread, for Windows and for POSIX); Job, Unit and the
 * shared state (struct FlacoMt); code and hash (one piece of work), take and run (choosing and
 * doing one, under the lock), unit_main (a started thread), turn (the calling thread: writes
 * finished blocks in order, helps, waits), hand_over and feed (blocks in); then the memory
 * (everything in the caller's memory, each part on a line of its own) and the interface.
 *
 * Invariants. Blocks are written strictly in the stream's order, and hashed strictly in order.
 * A job (its samples and its output) is filled again only once it is both written and hashed:
 * turn waits while fed - min(hashed, written) = jobs. Each worker's Flaco is used by one thread
 * at a time. The counters (fed, coding, hashed, written) and each job's state change only under
 * the lock. The bytes are those of one thread because every block is coded by the same flaco.c
 * code from the same samples, told its block number by flaco_at. One lock and two conditions:
 * keep that scheme. */
#include <string.h>
#include "flaco_mt.h"

/* ---- the threads of the system: a lock, a condition to wait for, a thread ---- */
#if defined(_WIN32)
#include <windows.h>
#include <process.h>
typedef CRITICAL_SECTION Lock;
typedef CONDITION_VARIABLE Cond;
typedef HANDLE Thread;
#define THREAD_FN(name, arg) static unsigned __stdcall name(void *arg)
#define THREAD_END return 0
static void lock_init(Lock *l)
{
    InitializeCriticalSection(l);
}
static void lock_free(Lock *l)
{
    DeleteCriticalSection(l);
}
static void lock(Lock *l)
{
    EnterCriticalSection(l);
}
static void unlock(Lock *l)
{
    LeaveCriticalSection(l);
}
static void cond_init(Cond *c)
{
    InitializeConditionVariable(c);
}
static void cond_free(Cond *c)
{
    (void)c;
}
static void cond_wait(Cond *c, Lock *l)
{
    SleepConditionVariableCS(c, l, INFINITE);
}
static void cond_one(Cond *c)
{
    WakeConditionVariable(c);
}
static void cond_all(Cond *c)
{
    WakeAllConditionVariable(c);
}
static int thread_start(Thread *t, unsigned(__stdcall *fn)(void *), void *arg)
{
    *t = (HANDLE)_beginthreadex(0, 0, fn, arg, 0, 0);
    return *t == 0;
}
static void thread_join(Thread *t)
{
    WaitForSingleObject(*t, INFINITE);
    CloseHandle(*t);
}
unsigned flaco_mt_cpus(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? (unsigned)si.dwNumberOfProcessors : 1;
}
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_mutex_t Lock;
typedef pthread_cond_t Cond;
typedef pthread_t Thread;
#define THREAD_FN(name, arg) static void *name(void *arg)
#define THREAD_END return 0
static void lock_init(Lock *l)
{
    pthread_mutex_init(l, 0);
}
static void lock_free(Lock *l)
{
    pthread_mutex_destroy(l);
}
static void lock(Lock *l)
{
    pthread_mutex_lock(l);
}
static void unlock(Lock *l)
{
    pthread_mutex_unlock(l);
}
static void cond_init(Cond *c)
{
    pthread_cond_init(c, 0);
}
static void cond_free(Cond *c)
{
    pthread_cond_destroy(c);
}
static void cond_wait(Cond *c, Lock *l)
{
    pthread_cond_wait(c, l);
}
static void cond_one(Cond *c)
{
    pthread_cond_signal(c);
}
static void cond_all(Cond *c)
{
    pthread_cond_broadcast(c);
}
static int thread_start(Thread *t, void *(*fn)(void *), void *arg)
{
    return pthread_create(t, 0, fn, arg);
}
static void thread_join(Thread *t)
{
    pthread_join(*t, 0);
}
unsigned flaco_mt_cpus(void)
{
#ifdef _SC_NPROCESSORS_ONLN
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 1;
#else
    return 1;
#endif
}
#endif

/* ---- */

/* how a job holds its samples: as flaco_block_s16, flaco_block, flaco_encode_pcm take them */
enum { S16, S32, PCM };
enum { HASH = 1, CODE = 2 }; /* the two kinds of work */

typedef struct {
    uint64_t index;  /* which block of the stream */
    uint32_t n;      /* its samples */
    uint32_t out_n;  /* bytes coded */
    uint32_t frames; /* in this many frames, of these samples and bytes: */
    uint32_t fs[FLACO_MAX_CUTS], fb[FLACO_MAX_CUTS];
    int done, err;
    void *in;
    uint8_t *out;
} Job;

typedef struct { /* an encoder and the thread it is on (the first is the calling thread's) */
    FlacoMt *m;
    Flaco *e;
    Job *job; /* the job it is coding */
    Thread thread;
} Unit;

struct FlacoMt {
    Lock lock;           /* over the counters below, each job's `done`, `hashing`, `quit` */
    Cond work, progress; /* waited for by the started threads / by the calling thread */
    /* blocks handed over; taken to be coded; hashed; written. hashed, written <= fed */
    uint64_t fed, coding, hashed, written;
    uint64_t wake_at; /* the calling thread waits for this many blocks to be hashed */
    int hashing, quit;
    /* the calling thread's alone */
    Flaco *main; /* the stream's books and MD5 (the MD5 part is the hashing thread's) */
    Unit *unit;
    Job *job;
    unsigned threads, jobs, started;
    uint32_t block, have, out_cap;
    uint8_t channels, bits, by, form, from, fed_any, md5, finished;
    int err;
    flaco_write_fn write;
    void *user;
};

#define JOB(m, i) (&(m)->job[(i) % (m)->jobs])

static int unit_write(void *user, const uint8_t *d, size_t n)
{
    Unit *const u = user;
    Job *const j = u->job;
    if (n > u->m->out_cap - j->out_n) {
        return 1;
    }
    memcpy(j->out + j->out_n, d, n);
    j->out_n += (uint32_t)n;
    return 0;
}

static void unit_frame(void *user, uint64_t sample, uint64_t offset, uint32_t samples,
                       uint32_t bytes)
{
    Job *const j = ((Unit *)user)->job;
    (void)sample;
    (void)offset;
    if (j->frames < FLACO_MAX_CUTS) {
        j->fs[j->frames] = samples;
        j->fb[j->frames] = bytes;
    }
    j->frames++;
}

static void code(Unit *u, Job *j)
{
    Flaco *const e = u->e;
    const int form = u->m->form;
    int r;
    u->job = j;
    j->out_n = 0;
    j->frames = 0;
    flaco_at(e, j->index);
    if (form == PCM) {
        const long k = flaco_encode_pcm(e, j->in, j->n);
        r = k < 0 ? (int)k : 0;
    } else if (form == S16) {
        r = flaco_block_s16(e, j->in, j->n);
    } else {
        r = flaco_block(e, j->in, j->n);
    }
    if (!r) {
        r = flaco_flush(e);
    }
    if (!r && (!j->frames || j->frames > FLACO_MAX_CUTS)) {
        r = FLACO_ERR_STATE;
    }
    j->err = r;
}

static void hash(FlacoMt *m, const Job *j)
{
    if (m->form == PCM) {
        flaco_hash_pcm(m->main, j->in, j->n);
    } else if (m->form == S16) {
        flaco_hash_s16(m->main, j->in, j->n);
    } else {
        flaco_hash(m->main, j->in, j->n);
    }
}

/* (lock held) a piece of work, if there is one. The hash stays with one thread while it has
 * blocks to go on with, and with a started thread if there is one: the calling thread would
 * leave it after every block, to hand the next one over. */
static int take(FlacoMt *m, Job **j, int may_hash)
{
    if (may_hash && m->md5 && !m->hashing && m->hashed < m->fed) {
        m->hashing = 1;
        *j = JOB(m, m->hashed);
        return HASH;
    }
    if (m->coding < m->fed) {
        *j = JOB(m, m->coding++);
        return CODE;
    }
    return 0;
}

/* (lock held on entry and on return, not in between) does it */
static void run(Unit *u, int what, Job *j)
{
    FlacoMt *const m = u->m;
    unlock(&m->lock);
    if (what == HASH) {
        hash(m, j);
    } else {
        code(u, j);
    }
    lock(&m->lock);
    /* The calling thread is woken for what it waits for and no more often: the block that is
     * next to be written, or the hash having come far enough to make room for several blocks.
     * (Blocks take a tenth of a millisecond at the fast levels. A thread put to sleep and woken
     * for each of them costs more than it gains.) */
    if (what == HASH) {
        m->hashing = 0;
        m->hashed++;
        if (m->hashed >= m->wake_at) {
            cond_one(&m->progress);
        }
    } else {
        j->done = 1;
        if (j->index == m->written) {
            cond_one(&m->progress);
        }
    }
}

THREAD_FN(unit_main, arg)
{
    Unit *const u = arg;
    FlacoMt *const m = u->m;
    lock(&m->lock);
    while (!m->quit) {
        Job *j;
        const int what = take(m, &j, 1);
        if (what) {
            run(u, what, j);
        } else {
            cond_wait(&m->work, &m->lock);
        }
    }
    unlock(&m->lock);
    THREAD_END;
}

/* The calling thread's turn: writes every finished block that is next in order, and then, until
 * there is a free job for the next block (or, at the end, until every block is written and
 * hashed), does a piece of work if there is one and waits for the others if there is none. */
static void turn(FlacoMt *m, int end)
{
    lock(&m->lock);
    for (;;) {
        while (m->written < m->fed && JOB(m, m->written)->done) {
            Job *const j = JOB(m, m->written);
            unlock(&m->lock); /* (a done job is nobody's but ours until `written` passes it) */
            if (!m->err) {
                if (j->err) {
                    m->err = j->err;
                } else if (m->write(m->user, j->out, j->out_n)) {
                    m->err = FLACO_ERR_IO;
                } else {
                    m->err = flaco_account(m->main, j->n, j->fs, j->fb, j->frames);
                }
            }
            lock(&m->lock);
            m->written++;
        }
        const uint64_t low = m->md5 && m->hashed < m->written ? m->hashed : m->written;
        if (end ? low == m->fed : m->fed - low < m->jobs) {
            break;
        }
        Job *j;
        const int what = take(m, &j, m->threads == 1);
        if (what) {
            run(&m->unit[0], what, j);
        } else {
            m->wake_at = m->fed - m->hashed > m->jobs / 2 ? m->hashed + m->jobs / 2 : m->fed;
            cond_wait(&m->progress, &m->lock);
            m->wake_at = ~(uint64_t)0;
        }
    }
    unlock(&m->lock);
}

/* the job being filled is a block: over to whoever takes it */
static void hand_over(FlacoMt *m)
{
    Job *const j = JOB(m, m->fed);
    j->index = m->fed;
    j->n = m->have;
    j->done = 0;
    j->err = 0;
    m->have = 0;
    lock(&m->lock);
    m->fed++;
    /* Somebody is woken to code it if another block waits already: one block alone is for
     * whoever is done first, which may well be this thread. And somebody to hash it, if nobody
     * is hashing: whoever is will come to it. */
    if (m->fed - m->coding > 1) {
        cond_one(&m->work);
    }
    if (m->md5 && !m->hashing && m->hashed + 1 == m->fed) {
        cond_one(&m->work);
    }
    unlock(&m->lock);
}

static long feed(FlacoMt *m, const void *data, size_t frames, int from)
{
    const size_t C = m->channels;
    if (m->err) {
        return m->err;
    }
    if (m->finished || (m->fed_any && m->from != from) || (from == S16 && m->bits > 16)) {
        return m->err = FLACO_ERR_STATE;
    }
    if (!m->fed_any) { /* 16 bits and fewer are held as int16_t, whatever they come as */
        m->fed_any = 1;
        m->from = (uint8_t)from;
        m->form = (uint8_t)(m->bits <= 16 ? S16 : from);
    }
    for (size_t at = 0; at < frames;) {
        if (!m->have) {
            turn(m, 0);
            if (m->err) {
                return m->err;
            }
        }
        Job *const j = JOB(m, m->fed);
        size_t k = m->block - m->have;
        if (k > frames - at) {
            k = frames - at;
        }
        const size_t cnt = k * C, to = m->have * C;
        if (m->form == S16) {
            int16_t *const d = (int16_t *)j->in + to;
            if (from == S16) {
                memcpy(d, (const int16_t *)data + at * C, cnt * sizeof *d);
            } else if (from == S32) {
                const int32_t *const s = (const int32_t *)data + at * C;
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int16_t)s[i];
                }
            } else if (m->by == 1) {
                const uint8_t *const s = (const uint8_t *)data + at * C;
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int16_t)((s[i] ^ 0x80) - 0x80);
                }
            } else {
                const uint8_t *const s = (const uint8_t *)data + at * C * 2;
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int16_t)((int32_t)(s[2 * i] | (uint32_t)(s[2 * i + 1] ^ 0x80) << 8) -
                                     0x8000);
                }
            }
        } else if (m->form == S32) {
            memcpy((int32_t *)j->in + to, (const int32_t *)data + at * C, cnt * sizeof(int32_t));
        } else {
            memcpy((uint8_t *)j->in + to * m->by, (const uint8_t *)data + at * C * m->by,
                   cnt * m->by);
        }
        m->have += (uint32_t)k;
        at += k;
        if (m->have == m->block) {
            hand_over(m);
        }
    }
    return (long)frames;
}

long flaco_mt_encode(FlacoMt *m, const int32_t *pcm, size_t frames)
{
    return feed(m, pcm, frames, S32);
}
long flaco_mt_encode_s16(FlacoMt *m, const int16_t *pcm, size_t frames)
{
    return feed(m, pcm, frames, S16);
}
long flaco_mt_encode_pcm(FlacoMt *m, const void *bytes, size_t frames)
{
    return feed(m, bytes, frames, PCM);
}

static void stop(FlacoMt *m)
{
    lock(&m->lock);
    m->quit = 1;
    cond_all(&m->work);
    unlock(&m->lock);
    for (unsigned i = 1; i <= m->started; i++) {
        thread_join(&m->unit[i].thread);
    }
    m->started = 0;
    cond_free(&m->work);
    cond_free(&m->progress);
    lock_free(&m->lock);
}

int flaco_mt_finish(FlacoMt *m)
{
    if (m->finished) {
        return m->err;
    }
    if (!m->err && m->have) {
        hand_over(m); /* the stream's last block, a short one */
    }
    if (!m->err) {
        turn(m, 1);
    }
    stop(m); /* (after an error: each thread ends what it is on, no more) */
    if (!m->err) {
        m->err = flaco_finish(m->main);
    }
    m->finished = 1;
    return m->err;
}

void flaco_mt_on_frame(FlacoMt *m, void (*on_frame)(void *user, uint64_t sample, uint64_t offset,
                                                    uint32_t samples, uint32_t bytes))
{
    m->main->on_frame = on_frame;
}

void flaco_mt_streaminfo(const FlacoMt *m, uint8_t out[34])
{
    flaco_streaminfo(m->main, out);
}

/* ---- the memory: everything in one piece of the caller's, each part on a 64-byte line ---- */

#define UP(x) (((size_t)(x) + 63) & ~(size_t)63)

typedef struct {
    FlacoConfig main, unit;
    unsigned jobs;
    size_t in, out, head, total;
} Layout;

static int layout(const FlacoConfig *c, unsigned threads, Layout *l)
{
    if (!c || threads < 1 || threads > FLACO_MT_MAX_THREADS) {
        return FLACO_ERR_ARG;
    }
    l->main = *c;
    l->unit = *c;
    /* the books' encoder codes nothing and holds nothing. The others hash nothing, and hold a
     * block only to unpack bytes of more than 16 bits each into */
    l->main.flags = (c->flags & FLACO_NO_MD5) | FLACO_NO_BUFFER | FLACO_NO_RESIDUAL;
    l->unit.flags =
        (c->flags & FLACO_NO_RESIDUAL) | FLACO_NO_MD5 | (c->bits <= 16 ? FLACO_NO_BUFFER : 0);
    const size_t mm = flaco_mem(&l->main), um = flaco_mem(&l->unit), mf = flaco_max_frame(c);
    if (!mm || !um || !mf) {
        return FLACO_ERR_ARG;
    }
    l->jobs = 2 * threads + 2;
    /* a block's samples in the largest form they are held in; its frames, with room for the
     * headers of the frames a cut block has more of */
    l->in = UP((size_t)flaco_block_size(c) * c->channels * (c->bits <= 16 ? 2 : 4));
    l->out = UP(mf + 32 * FLACO_MAX_CUTS);
    l->head = UP(sizeof(FlacoMt)) + UP(sizeof(Unit) * threads) + UP(sizeof(Job) * l->jobs) +
              UP(sizeof(Flaco)) + UP(mm);
    l->total = 63 + l->head + threads * (UP(sizeof(Flaco)) + UP(um)) + l->jobs * (l->in + l->out);
    return 0;
}

size_t flaco_mt_mem(const FlacoConfig *c, unsigned threads)
{
    Layout l;
    return layout(c, threads, &l) ? 0 : l.total;
}

int flaco_mt_init(FlacoMt **mp, const FlacoConfig *c, unsigned threads, void *mem, size_t mem_bytes,
                  flaco_write_fn write, void *user)
{
    Layout l;
    int r;
    if (!mp || !write) {
        return FLACO_ERR_ARG;
    }
    *mp = 0;
    if ((r = layout(c, threads, &l)) != 0) {
        return r;
    }
    if (!mem || mem_bytes < l.total) {
        return FLACO_ERR_MEM;
    }
    uint8_t *p = (uint8_t *)mem + (64 - (uintptr_t)mem % 64) % 64;
    FlacoMt *const m = (FlacoMt *)p;
    p += UP(sizeof *m);
    memset(m, 0, sizeof *m);
    m->unit = (Unit *)p;
    p += UP(sizeof(Unit) * threads);
    m->job = (Job *)p;
    p += UP(sizeof(Job) * l.jobs);
    m->main = (Flaco *)p;
    p += UP(sizeof(Flaco));
    const size_t mm = flaco_mem(&l.main), um = flaco_mem(&l.unit);
    if ((r = flaco_init(m->main, &l.main, p, mm, write, user)) != 0) {
        return r;
    }
    p += UP(mm);
    m->threads = threads;
    m->jobs = l.jobs;
    m->out_cap = (uint32_t)l.out;
    m->block = m->main->block;
    m->channels = (uint8_t)c->channels;
    m->bits = (uint8_t)c->bits;
    m->by = (uint8_t)((c->bits + 7) / 8);
    m->md5 = !(c->flags & FLACO_NO_MD5);
    m->write = write;
    m->user = user;
    for (unsigned i = 0; i < threads; i++) {
        Unit *const u = &m->unit[i];
        u->m = m;
        u->job = 0;
        u->e = (Flaco *)p;
        p += UP(sizeof(Flaco));
        if ((r = flaco_init(u->e, &l.unit, p, um, unit_write, u)) != 0) {
            return r;
        }
        u->e->on_frame = unit_frame;
        p += UP(um);
    }
    for (unsigned i = 0; i < l.jobs; i++) {
        Job *const j = &m->job[i];
        memset(j, 0, sizeof *j);
        j->in = p;
        p += l.in;
        j->out = p;
        p += l.out;
    }
    m->wake_at = ~(uint64_t)0;
    lock_init(&m->lock);
    cond_init(&m->work);
    cond_init(&m->progress);
    for (unsigned i = 1; i < threads; i++) {
        if (thread_start(&m->unit[i].thread, unit_main, &m->unit[i])) {
            stop(m);
            return FLACO_ERR_STATE;
        }
        m->started = i;
    }
    *mp = m;
    return 0;
}
