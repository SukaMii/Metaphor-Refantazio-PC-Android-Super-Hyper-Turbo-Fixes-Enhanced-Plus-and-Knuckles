/* The engine's job queues: jobs that wait for another job step aside instead of going round.
 *
 * A job that needs another job's result first (an animation still being computed, a particle
 * system still being stepped) tests a flag when it runs. While the flag is set it puts itself back
 * at the end of its queue and returns, and a worker takes it again at once; the job with which the
 * main thread waits for a queue to run empty does the same. As soon as a queue holds nothing but
 * such jobs, the free workers pass them round through the queue's lock and semaphores until the
 * last long job ends: a busy wait over the queue, with all its cores fighting for the same few
 * cache lines.
 *
 * The flags are cleared by jobs. So with [JobSync] SleepBlockedJobs=1 a job that puts itself back,
 * and was tried after the last job ended, is set aside; the next job that ends puts all of those
 * back in the queue, in their order. A queue with nothing but blocked jobs is then empty, and its
 * workers sleep. Nothing is skipped or run early: each job still makes the engine's own test, and a
 * job set aside keeps its place in the queue's count, so waiting for the queue to run empty works
 * as before.
 *
 * Should something other than the end of a job clear a flag: while jobs are set aside, one of the
 * sleeping workers tries them again every millisecond. A worker that takes a job while others wait
 * makes sure that there is one.
 *
 * Patched are plain calls in the game's code, through stubs near it: the worker loop's calls that
 * take a job and that report it done, and the ~40 calls with which jobs put themselves back. Needs
 * the replaced semaphore (jobsync.c). Switchable at run time ([ABTest] Compare=blockedjobs).
 *
 * [Profiler] Jobs=1 (diagnostic) also counts and times the jobs by their code; Jobs=2 also records what
 * every worker does, job by job, for 0.4 s in each variant of an A/B cycle (tools\job_trace.py). JobsSeconds
 * ends the counting and timing before an A/B comparison starts; the short recordings go on. */
#include "mcpu.h"
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JOB_SIZE 80 /* the code's address, 64 bytes of arguments (the last 8: the queue), 8 unused */
#define JOB_ARGS 64

typedef struct GfdQueue {
    volatile LONG state; /* 2 = shut down */
    LONG pad04;
    uint8_t* ring;
    LONG cap, head, tail, pad1c;
    void* items; /* semaphores: jobs in the ring, free places */
    void* space;
    volatile LONG lock;
    LONG pad34;
    void* workers;
    LONG nworkers, pad44;
    HANDLE idle; /* set by the flush job once it is the only one left */
} GfdQueue;

/* what the mod keeps for a queue */
typedef struct __attribute__((aligned(64))) JobSide {
    GfdQueue* q;
    uint8_t* aside;       /* the jobs set aside, room for q->cap (written under the queue's lock) */
    volatile LONG naside;
    volatile LONG watch;  /* one of the sleeping workers wakes every millisecond to look after them */
    volatile LONG soon;   /* sleeping workers that look again within 5 ms (that one too) */
    LONG cap;             /* the room in `aside` */
} JobSide;

#define MAX_QUEUES 8
static JobSide g_side[MAX_QUEUES];
static volatile LONG g_nside;
static __attribute__((aligned(64))) volatile LONG g_ended; /* counts the jobs that ended */

#define JP_SLOTS 128
#define JP_HIST 14 /* under 1 us, 1-2, 2-4, ... */
typedef struct JobStat {
    void* fn;
    LONG64 runs, run_t, tries, try_t; /* time stamp counter ticks */
    LONG64 steps, late; /* runs that put something else back; runs found only by the 1 ms check */
    LONG64 hist[JP_HIST];
} JobStat;

/* what a worker counts, for the report */
typedef struct JobCounts {
    LONG64 taken, took_t, slept, aside, back, woke, checks, late;
    LONG64 woken_ran, woken_idle; /* woken, and its first job ran / was not ready either */
    LONG64 batches; /* times that jobs set aside were put back */
} JobCounts;
#define NCOUNTS (sizeof(JobCounts) / sizeof(LONG64))

typedef struct JobEvent {
    uint64_t t; /* time stamp counter: when it began, how long it took */
    uint32_t dt, kind;
    uint64_t fn, obj; /* the job's code, its first argument (the object it works on) */
} JobEvent;
enum { JE_RAN = 0, JE_BLOCKED, JE_STEP, JE_SLEEP };
#define TRACE_EVENTS 0x20000 /* for each worker */
#define TRACE_MS 400
static volatile LONG g_trace; /* a recording runs */
static volatile LONG g_prof;  /* jobs are counted and timed by their code */

typedef struct __attribute__((aligned(64))) JobWorker {
    DWORD tid;
    JobSide* side;
    void* volatile fn; /* the job it runs, NULL between jobs */
    uint8_t args[JOB_ARGS]; /* as it took them */
    int sleep;         /* SleepBlockedJobs when it took the job: a switch never splits one */
    int back;          /* the job put itself back */
    int changed;       /* ... not as it was, or something else: a step done */
    int place_kept;    /* its place in the queue goes with the job put back: nothing to give free */
    int tries;         /* jobs not ready since the last one that ended here */
    int checked;       /* on the 1 ms check's jobs */
    int woken;         /* just woken: its first job comes */
    int own_flush;     /* the flush job, and the mod's version of it runs */
    LONG ended;        /* g_ended when it took the job, so before the job's own test */
    uint64_t t0;       /* when the job began, 0 = not timed */
    JobEvent* ev;
    volatile LONG nev;
    JobCounts n; /* statistics: only this worker writes them */
    JobStat st[JP_SLOTS];
} JobWorker;

#define MAX_WORKERS 32
static JobWorker* volatile g_worker[MAX_WORKERS];
static volatile LONG g_nworker;
static DWORD g_tls = TLS_OUT_OF_INDEXES;
static void* g_flush_job;
static int g_installed;
static uint64_t g_tsc0, g_qpc0;
static double g_tpu = 1.0; /* ticks per microsecond, refreshed by the report */
static void* volatile g_top_job[TOP_JOBS]; /* the jobs that ran longest in the last window */

static inline JobWorker* self(void)
{
    if (g_tls < 64) /* the slot itself: TlsGetValue leaves the emulated code on ARM64EC */
        return (JobWorker*)__readgsqword(0x1480 + g_tls * 8);
    return g_tls == TLS_OUT_OF_INDEXES ? NULL : (JobWorker*)TlsGetValue(g_tls);
}

static JobSide* side_of(GfdQueue* q)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    JobSide* s = NULL;
    AcquireSRWLockExclusive(&lock);
    for (LONG i = 0; i < g_nside && !s; i++)
        if (g_side[i].q == q)
            s = &g_side[i];
    if (s && s->cap != q->cap) { /* a new queue where an old one was: the old buffer may be too small */
        uint8_t* room = q->cap > 0 ? (uint8_t*)VirtualAlloc(NULL, (size_t)q->cap * JOB_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) : NULL;
        if (room) {
            s->naside = 0;
            s->aside = room;
            s->cap = q->cap;
        }
        ReleaseSRWLockExclusive(&lock);
        return room ? s : NULL;
    }
    if (!s && g_nside < MAX_QUEUES && q->cap > 0) {
        uint8_t* room = (uint8_t*)VirtualAlloc(NULL, (size_t)q->cap * JOB_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (room) {
            s = &g_side[g_nside];
            s->q = q;
            s->aside = room;
            s->cap = q->cap;
            InterlockedIncrement(&g_nside);
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return s;
}

static JobWorker* worker_of(GfdQueue* q)
{
    JobWorker* w = self();
    if (w && w->side && w->side->q == q)
        return w;
    if (!w) {
        w = (JobWorker*)VirtualAlloc(NULL, sizeof(*w), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!w)
            return NULL;
        w->tid = GetCurrentThreadId();
        TlsSetValue(g_tls, w);
        LONG i = InterlockedIncrement(&g_nworker) - 1;
        if (i < MAX_WORKERS)
            g_worker[i] = w;
    }
    w->side = side_of(q);
    return w->side ? w : NULL;
}

/* ---------------------------------------------------------------- jobs set aside */
/* Puts them back in the queue; no worker is woken. The room is there: each kept its place. */
static LONG put_all_back(JobWorker* w, JobSide* s)
{
    GfdQueue* q = s->q;
    mcpu_spin_lock(&q->lock);
    LONG n = s->naside, t = q->tail;
    for (LONG i = 0; i < n; i++) {
        memcpy(q->ring + (size_t)t * JOB_SIZE, s->aside + (size_t)i * JOB_SIZE, JOB_SIZE);
        t = t + 1 == q->cap ? 0 : t + 1;
    }
    q->tail = t;
    s->naside = 0;
    mcpu_spin_unlock(&q->lock);
    if (n > 0)
        jobsync_give(q->items, n);
    w->n.back += n;
    w->n.batches += n > 0;
    return n;
}

/* How many of the sleeping workers to wake after a job ended here. This worker goes on to the next
 * job itself, and mostly only one of the jobs put back can run now (a chain), so a second worker
 * would find nothing. SleepBlockedWake: 2 = as many as there are jobs; 1 = one; 0 = one, once two
 * jobs in a row could run at the first try: then there is work for more. */
static void wake_others(JobWorker* w, JobSide* s, LONG put_back, int first_try)
{
    const LONG jobs = jobsync_count(s->q->items) - (s == w->side); /* besides the one this worker takes */
    const LONG asleep = jobsync_asleep(s->q->items);
    LONG n = 1;
    if (jobs <= 0 || asleep <= 0)
        return;
    if (g_cfg.sleep_blocked_wake >= 2)
        n = put_back < jobs ? put_back : jobs;
    else if (g_cfg.sleep_blocked_wake == 0 && s == w->side)
        /* a sleeper that watches sees the jobs within a millisecond in any case */
        n = first_try || !s->watch;
    if (n > asleep)
        n = asleep;
    if (n > 0) {
        w->n.woke += n;
        jobsync_wake(s->q->items, n);
    }
}

static void job_ended(JobWorker* w, int first_try)
{
    InterlockedIncrement(&g_ended); /* full barrier; pairs with the re-check in job_back */
    for (LONG i = 0; i < g_nside; i++) {
        JobSide* s = &g_side[i];
        LONG n = s->naside > 0 ? put_all_back(w, s) : 0;
        if (n > 0 || s == w->side)
            wake_others(w, s, n, first_try);
    }
}

/* ---------------------------------------------------------------- profile */
static void trace(JobWorker* w, uint64_t t, uint64_t now, uint32_t kind, void* fn)
{
    LONG n = w->nev;
    if (!w->ev || n >= TRACE_EVENTS)
        return;
    JobEvent* e = &w->ev[n];
    e->t = t, e->dt = (uint32_t)(now - t), e->kind = kind;
    e->fn = (uint64_t)fn, e->obj = kind == JE_SLEEP ? 0 : *(uint64_t*)w->args;
    w->nev = n + 1;
}

static JobStat* stat_of(JobWorker* w, void* fn)
{
    unsigned h = (unsigned)(((uintptr_t)fn >> 4) * 2654435761u) >> 25;
    for (int i = 0; i < JP_SLOTS; i++) {
        JobStat* s = &w->st[(h + i) & (JP_SLOTS - 1)];
        if (s->fn == fn)
            return s;
        if (!s->fn) {
            s->fn = fn;
            return s;
        }
    }
    return NULL;
}

static void profile_job(JobWorker* w, void* fn, uint64_t dt, int ended)
{
    JobStat* s = stat_of(w, fn);
    if (!s)
        return;
    if (!ended) {
        s->tries++;
        s->try_t += (LONG64)dt;
        return;
    }
    s->runs++;
    s->run_t += (LONG64)dt;
    s->steps += w->changed;
    s->late += w->checked;
    double us = (double)dt / g_tpu;
    int b = 0;
    while (us >= 1.0 && b < JP_HIST - 1)
        us *= 0.5, b++;
    s->hist[b]++;
}

/* ---------------------------------------------------------------- the engine's calls */
static void job_flush(uint8_t* args);

static void wait_for_job(JobWorker* w, JobSide* s)
{
    void* items = s->q->items;
    for (int i = 0; i < g_cfg.sem_spin; i++) {
        if (jobsync_try(items))
            return;
        YieldProcessor();
    }
    while (!jobsync_try(items)) {
        const uint64_t t = g_trace ? __rdtsc() : 0;
        w->n.slept++;
        w->tries = w->checked = 0;
        const int soon = s->naside > 0;
        if (soon)
            InterlockedIncrement(&s->soon);
        if (soon && !InterlockedCompareExchange(&s->watch, 1, 0)) {
            w->woken = jobsync_sleep(items, 1);
            InterlockedExchange(&s->watch, 0); /* full barrier, before the next look at the count */
            if (!w->woken && s->naside > 0) {
                w->n.checks++;
                w->checked = 1;
                put_all_back(w, s);
            }
        } else { /* the timeouts: whatever happens, jobs in the queue are found */
            w->woken = jobsync_sleep(items, soon ? 5 : 100);
        }
        if (soon)
            InterlockedDecrement(&s->soon);
        if (t)
            trace(w, t, __rdtsc(), JE_SLEEP, NULL);
    }
}

/* This worker has a job now, maybe a long one. If others wait, set aside or put back by the 1 ms
 * check, and every sleeper still has the long timeout from before: one of them has to look. */
static void keep_watch(JobWorker* w, JobSide* s)
{
    void* items = s->q->items;
    if (s->soon <= 0 && (s->naside > 0 || (w->checked && jobsync_count(items) > 0)) && jobsync_asleep(items) > 0) {
        w->n.woke++;
        jobsync_wake(items, 1);
    }
}

/* the worker loop takes a job (it returns with one, always) */
static void job_take(GfdQueue* q, uint8_t* out)
{
    JobWorker* w = worker_of(q);
    const int prof = w && (g_prof || g_trace);
    if (w && (g_cfg.sleep_blocked || w->side->naside > 0)) {
        wait_for_job(w, w->side);
        keep_watch(w, w->side);
    } else
        mcpu_sem_wait(q->items, 0);

    uint64_t t = prof ? __rdtsc() : 0;
    mcpu_spin_lock(&q->lock);
    LONG head = q->head;
    memcpy(out, q->ring + (size_t)head * JOB_SIZE, JOB_SIZE);
    q->head = head + 1 == q->cap ? 0 : head + 1;
    LONG ended = g_ended;
    mcpu_spin_unlock(&q->lock); /* a full barrier: the job's own test comes after */
    if (!w)
        return;

    void* fn = *(void**)out;
    w->ended = ended;
    w->sleep = g_cfg.sleep_blocked;
    w->back = w->changed = w->place_kept = 0;
    w->n.taken++;
    if (w->sleep || g_trace)
        memcpy(w->args, out + 8, JOB_ARGS);
    /* the engine's own flush job goes round unseen; the mod's does the same through job_back */
    w->own_flush = fn == g_flush_job && fn && (w->sleep || g_trace);
    if (w->own_flush)
        *(void**)out = (void*)job_flush;
    w->t0 = prof ? __rdtsc() : 0;
    if (prof)
        w->n.took_t += (LONG64)(w->t0 - t);
    w->fn = fn;
}

/* the worker loop reports the job done: its place in the queue is free */
static void job_done(GfdQueue* q)
{
    JobWorker* w = self();
    void* fn = w ? w->fn : NULL;
    if (!fn) { /* no job, only a wake-up; or not a known worker */
        mcpu_sem_post(q->space, 1);
        return;
    }
    const int ended = !w->back || w->changed;
    if (w->t0) {
        const uint64_t now = __rdtsc();
        /* all but one of the turns of the engine's own flush job are tries */
        const int ran = ended && (w->own_flush || fn != g_flush_job);
        profile_job(w, fn, now - w->t0, ran);
        if (g_trace)
            trace(w, w->t0, now, !ran ? JE_BLOCKED : w->changed ? JE_STEP : JE_RAN, fn);
    }
    w->fn = NULL;
    if (w->place_kept)
        w->place_kept = 0;
    else
        mcpu_sem_post(q->space, 1);
    if (w->woken) {
        w->woken = 0;
        ended ? w->n.woken_ran++ : w->n.woken_idle++;
    }
    if (!ended) {
        w->tries++;
        return;
    }
    const int first_try = w->tries == 0;
    w->n.late += w->checked;
    w->tries = w->checked = 0;
    if (w->sleep || w->side->naside > 0)
        job_ended(w, first_try);
}

/* a job puts itself back: `fn` is its code, `args` its arguments as the worker loop passed them */
static void job_back(void* fn, const uint8_t* args)
{
    GfdQueue* q = *(GfdQueue* const*)(args + JOB_ARGS - 8);
    JobWorker* w = self();
    if (w && (!w->fn || !w->side || w->side->q != q))
        w = NULL;
    int again = 0;
    if (w) {
        again = w->back;
        w->back = 1;
        /* only a job that is what it was when taken just waits; any other has done something */
        if (again || fn != w->fn || (w->sleep && memcmp(args, w->args, JOB_ARGS - 8)))
            w->changed = 1;
    }
    const int sleep = w && w->sleep;
    if (sleep && !w->place_kept)
        w->place_kept = 1;
    else
        mcpu_sem_wait(q->space, 0);

    mcpu_spin_lock(&q->lock);
    const LONG ended = g_ended;
    const int aside = sleep && !w->changed && w->ended == ended;
    uint8_t* e;
    if (aside) {
        e = w->side->aside + (size_t)w->side->naside * JOB_SIZE;
        w->side->naside++;
    } else {
        e = q->ring + (size_t)q->tail * JOB_SIZE;
        q->tail = q->tail + 1 == q->cap ? 0 : q->tail + 1;
    }
    *(void**)e = fn;
    memcpy(e + 8, args, JOB_ARGS);
    mcpu_spin_unlock(&q->lock); /* a full barrier: `naside` is visible before the re-check */

    if (aside) {
        w->n.aside++;
        if (g_ended != ended) /* a job ended meanwhile and may have missed this one */
            wake_others(w, w->side, put_all_back(w, w->side), 0);
    } else if (sleep) {
        jobsync_give(q->items, 1); /* this worker comes back to the queue itself */
    } else {
        mcpu_sem_post(q->items, 1);
    }
}

/* the flush job, of the same parts: done once every other place in the queue is free */
static void job_flush(uint8_t* args)
{
    GfdQueue* q = *(GfdQueue**)args;
    if (jobsync_count(q->space) == q->cap - 1)
        SetEvent(q->idle);
    else
        job_back(g_flush_job, args);
}

/* ---------------------------------------------------------------- finding and patching the calls */
/* the worker loop: take; if there is code, call it; done; again (and: done after an exception) */
static const char SIG_JOB_LOOP[] =
    "48 8D 54 24 20 48 8B CB C5 F8 77 E8 ?? ?? ?? ?? 48 8B 44 24 20 48 85 C0 74 0D 48 89 5C 24 60 48 8D 4C "
    "24 28 FF D0 90 48 8B CB E8 ?? ?? ?? ?? EB ?? 48 8B 9C 24 80 00 00 00 48 8B CB E8 ?? ?? ?? ?? EB";

/* take: wait(items); lock; copy ring[head]; head = head + 1 == cap ? 0 : head + 1; unlock (fixes the
 * queue's layout) */
static const char SIG_JOB_TAKE[] =
    "48 89 74 24 10 57 48 83 EC 20 48 8B F2 48 8B F9 48 8B 49 20 33 D2 E8 ?? ?? ?? ?? 83 F8 01 75 5C 48 8D "
    "4F 30 48 89 5C 24 30 E8 ?? ?? ?? ?? 48 8B 47 08 33 C9 4C 63 47 14 4B 8D 14 80 48 03 D2 C5 FC 10 04 D0 "
    "C5 FC 11 06 C5 FC 10 4C D0 20 C5 FC 11 4E 20 C5 F8 10 44 D0 40 C5 F8 11 46 40 41 8D 40 01 3B 47 10 0F "
    "44 C1 48 8D 4F 30 89 47 14 C5 F8 77 E8";

/* done: post(space, 1) */
static const char SIG_JOB_DONE[] = "48 8B 49 28 BA 01 00 00 00 E9";

/* the flush job: value(space) == cap - 1 ? SetEvent(idle) : back into the ring */
static const char SIG_JOB_FLUSH[] =
    "48 89 5C 24 10 57 48 83 EC 70 48 8B 19 48 8D 94 24 80 00 00 00 48 8B F9 48 8B 4B 28 E8 ?? ?? ?? ?? 8B "
    "43 10 FF C8 39 84 24 80 00 00 00 0F 84 A5 00 00 00 C5 FC 10 07 C5 FC 10 4F 20 48 8B 7F 38 48 8D 05 B9 "
    "FF FF FF";

static uint8_t* rel_to(uint8_t* p) /* the target of the 5-byte call or jump at p */
{
    int32_t d;
    memcpy(&d, p + 1, 4);
    return p + 5 + d;
}

static int matches(uint8_t* p, const uint8_t* text, size_t len, const char* sig)
{
    int count = 0;
    const size_t n = (strlen(sig) + 1) / 3; /* "48 8D ..": three characters a byte */
    if (p < text || p + n > text + len)
        return 0;
    return sig_find(p, n, sig, &count) == p;
}

/* "put me back" is known by its callers: each loads its own address and calls or jumps there. Its
 * own code need not be readable. */
static void find_requeue(uint8_t* text, size_t len, uint8_t* near_to, JobSites* s)
{
    enum { WINDOW = 0x200000, MAXT = 64 };
    struct { uint8_t* to; int n; } seen[MAXT];
    int nt = 0;
    uint8_t* a = (size_t)(near_to - text) > WINDOW ? near_to - WINDOW : text;
    uint8_t* b = (size_t)(text + len - near_to) > WINDOW ? near_to + WINDOW : text + len;
    for (int pass = 0; pass < 2; pass++) {
        for (uint8_t* p = a; p + 40 < b; p++) {
            if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x0D) /* lea rcx, [rip + d] */
                continue;
            int32_t d;
            memcpy(&d, p + 3, 4);
            if (p + 7 + d >= p || p - (p + 7 + d) >= 0x100) /* the start of the function it is in */
                continue;
            uint8_t* c = p + 7;
            for (;;) { /* the function's way out: add rsp, n; pop reg */
                if (c[0] == 0x48 && c[1] == 0x81 && c[2] == 0xC4) c += 7;
                else if (c[0] == 0x48 && c[1] == 0x83 && c[2] == 0xC4) c += 4;
                else if (c[0] >= 0x58 && c[0] <= 0x5F && c[0] != 0x5C) c += 1;
                else if (c[0] == 0x41 && c[1] >= 0x58 && c[1] <= 0x5F) c += 2;
                else break;
                if (c > p + 24)
                    break;
            }
            if (c[0] != 0xE8 && c[0] != 0xE9)
                continue;
            uint8_t* to = rel_to(c);
            if (pass) {
                if (to == s->requeue && s->callers < (int)(sizeof(s->caller) / sizeof(s->caller[0])))
                    s->caller[s->callers++] = c;
                continue;
            }
            int i = 0;
            while (i < nt && seen[i].to != to)
                i++;
            if (i == nt && nt < MAXT)
                seen[nt].to = to, seen[nt++].n = 0;
            if (i < nt)
                seen[i].n++;
        }
        if (!pass) {
            int best = 0;
            for (int i = 0; i < nt; i++)
                if (seen[i].n > best)
                    best = seen[i].n, s->requeue = seen[i].to;
            if (best < 10) { /* a chance match, not the engine's jobs */
                s->requeue = NULL;
                return;
            }
        }
    }
}

int jobqueue_find(uint8_t* base, JobSites* s)
{
    uint8_t* text;
    size_t len;
    int count = 0;
    memset(s, 0, sizeof(*s));
    if (!sig_text_range(base, &text, &len))
        return 0;
    s->loop = sig_find(text, len, SIG_JOB_LOOP, &count);
    if (count != 1) {
        s->loop = NULL;
        return 0;
    }
    s->take_call = s->loop + 11;
    s->done_call = s->loop + 0x2A;
    s->done_call2 = s->loop + 0x3C;
    if (!matches(rel_to(s->take_call), text, len, SIG_JOB_TAKE) ||
        !matches(rel_to(s->done_call), text, len, SIG_JOB_DONE) ||
        rel_to(s->done_call2) != rel_to(s->done_call))
        return 0;
    size_t off = (size_t)(s->loop - text), span = len - off < 0x400 ? len - off : 0x400;
    s->flush = sig_find(s->loop, span, SIG_JOB_FLUSH, &count);
    if (count != 1)
        s->flush = NULL;
    find_requeue(text, len, s->loop, s);
    return s->flush && s->requeue && s->callers > 0;
}

int jobqueue_install(uint8_t* base)
{
    JobSites s;
    const int ab = g_cfg.ab_enabled && g_cfg.ab_compare == AB_BLOCKED;
    if (!g_cfg.sleep_blocked && !g_cfg.job_profile && !ab)
        return 0;
    if (!jobqueue_find(base, &s)) {
        LOGI("Job queues: not recognised in this game build; left as they are");
        return 0;
    }
    g_tls = TlsAlloc();
    if (g_tls == TLS_OUT_OF_INDEXES)
        return 0;
    g_flush_job = s.flush;
    g_prof = g_cfg.job_profile > 0;
    g_tsc0 = __rdtsc();
    g_qpc0 = qpc_now();
    uint8_t* back = near_stub(NULL, 0, (void*)job_back);
    uint8_t* done = near_stub(NULL, 0, (void*)job_done);
    uint8_t* take = near_stub(NULL, 0, (void*)job_take);
    int ok = back && done && take, n = 0;
    /* in this order a failure half way leaves the engine's behaviour: without the take call no thread
     * is known as a worker, and the other two do what the engine does */
    for (int i = 0; ok && i < s.callers; i++, n++)
        ok = retarget_rel32(s.caller[i], back);
    ok = ok && retarget_rel32(s.done_call, done) && retarget_rel32(s.done_call2, done);
    ok = ok && retarget_rel32(s.take_call, take);
    g_installed = ok;
    LOGI("Patch job queues (%d jobs that can put themselves back) -> %s: waiting jobs %s%s", n,
         ok ? "replaced" : "FAILED", g_cfg.sleep_blocked ? "are set aside until a job ends" : "go round as in the game",
         g_cfg.job_profile ? "; jobs counted and timed" : "");
    return ok;
}

int jobqueue_worker_job(int i, DWORD* tid, void** job)
{
    if (i < 0 || i >= g_nworker || i >= MAX_WORKERS || !g_worker[i])
        return 0;
    *tid = g_worker[i]->tid;
    *job = g_worker[i]->fn;
    return 1;
}

void* jobqueue_top_job(int i) { return g_top_job[i]; }

/* ---------------------------------------------------------------- the recording (profiler thread) */
/* file: "MCPUJOB2", ticks per microsecond (double), the EXE's address, the flush job's, the window's name (64 bytes), the
 * number of workers; for each its thread, its number of events, its queue and how many workers that has, the events */
static void record(const char* tag)
{
    static int files;
    static struct { char tag[64]; int n; uint64_t last; } seen[24]; /* up to 4 of a variant, 40 s apart */
    const uint64_t now = qpc_now();
    int i = 0;
    while (i < 24 && seen[i].tag[0] && strcmp(seen[i].tag, tag))
        i++;
    if (i == 24 || files >= 24 || strstr(tag, "transition") || seen[i].n >= 4 ||
        (seen[i].n && qpc_to_us(now - seen[i].last) < 40e6))
        return;
    seen[i].last = now;
    snprintf(seen[i].tag, sizeof(seen[i].tag), "%s", tag);
    seen[i].n++;
    const LONG nw = g_nworker < MAX_WORKERS ? g_nworker : MAX_WORKERS;
    for (LONG k = 0; k < nw; k++) {
        JobWorker* w = g_worker[k];
        if (w && !w->ev)
            w->ev = (JobEvent*)VirtualAlloc(NULL, TRACE_EVENTS * sizeof(JobEvent), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (w)
            w->nev = 0;
    }
    InterlockedExchange(&g_trace, 1);
    Sleep(TRACE_MS);
    InterlockedExchange(&g_trace, 0);
    Sleep(2); /* the last events are written */
    char path[MAX_PATH + 32], full[MAX_PATH];
    GetModuleFileNameA(g_self, full, sizeof(full));
    char* dot = strrchr(full, '.');
    if (dot)
        *dot = 0;
    snprintf(path, sizeof(path), "%s_jobs_%02d.bin", full, files);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        LOGI("  job recording: %s cannot be written", path);
        return;
    }
    files++;
    struct { char magic[8]; double tpu; uint64_t base, flush; char tag[64]; uint32_t workers, pad; } h = {
        {'M', 'C', 'P', 'U', 'J', 'O', 'B', '2'}, g_tpu, (uint64_t)game_base(), (uint64_t)g_flush_job, {0}, 0, 0};
    snprintf(h.tag, sizeof(h.tag), "%s", tag);
    h.workers = (uint32_t)nw;
    DWORD got;
    LONG64 total = 0;
    WriteFile(f, &h, sizeof(h), &got, NULL);
    for (LONG k = 0; k < nw; k++) {
        JobWorker* w = g_worker[k];
        const JobSide* s = w ? w->side : NULL;
        struct { uint32_t tid, n; uint64_t queue; uint32_t workers, pad; } a = {
            w ? w->tid : 0, w && w->ev ? (uint32_t)w->nev : 0, s ? (uint64_t)s->q : 0, s ? (uint32_t)s->q->nworkers : 0, 0};
        WriteFile(f, &a, sizeof(a), &got, NULL);
        if (a.n)
            WriteFile(f, w->ev, a.n * sizeof(JobEvent), &got, NULL);
        total += a.n;
    }
    CloseHandle(f);
    LOGI("  job recording: %d ms, %lld events -> %s", TRACE_MS, total, strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path);
}

/* ---------------------------------------------------------------- report (once per profiler window) */
static int by_time(const void* a, const void* b)
{
    const JobStat *x = (const JobStat*)a, *y = (const JobStat*)b;
    LONG64 p = x->run_t + x->try_t, q = y->run_t + y->try_t;
    return (p < q) - (p > q);
}

/* adds (or takes off) b's counters, all of them after `fn` */
static void add_stat(JobStat* a, const JobStat* b, LONG64 sign)
{
    LONG64* x = &a->runs;
    const LONG64* y = &b->runs;
    for (size_t i = 0; i < (sizeof(JobStat) - offsetof(JobStat, runs)) / sizeof(LONG64); i++)
        x[i] += sign * y[i];
}

static JobStat* slot_of(JobStat* t, int* n, void* fn)
{
    for (int i = 0; i < *n; i++)
        if (t[i].fn == fn)
            return &t[i];
    if (*n == JP_SLOTS)
        return NULL;
    memset(&t[*n], 0, sizeof(*t));
    t[*n].fn = fn;
    return &t[(*n)++];
}

void jobqueue_report(double seconds, LONG64 frames)
{
    static JobStat prev[JP_SLOTS], cur[JP_SLOTS], d[JP_SLOTS];
    static LONG64 pw[NCOUNTS];
    static int nprev;
    if (!g_installed)
        return;
    static LONG64 prev_shared[JP_SLOTS];
    LONG64 shared[JP_SLOTS] = {0}; /* run time in queues with several workers */
    int n = 0;
    LONG64 w[NCOUNTS] = {0}, dw[NCOUNTS];
    for (int i = 0; i < g_nworker && i < MAX_WORKERS; i++) {
        JobWorker* k = g_worker[i];
        if (!k)
            continue;
        for (size_t j = 0; j < NCOUNTS; j++)
            w[j] += ((const LONG64*)&k->n)[j];
        for (int j = 0; j < JP_SLOTS; j++) {
            JobStat* c = k->st[j].fn ? slot_of(cur, &n, k->st[j].fn) : NULL;
            if (c)
                add_stat(c, &k->st[j], 1);
            if (c && k->side && k->side->q->nworkers > 1)
                shared[c - cur] += k->st[j].run_t;
        }
    }
    for (size_t j = 0; j < NCOUNTS; j++)
        dw[j] = w[j] - pw[j], pw[j] = w[j];
    const JobCounts* c = (const JobCounts*)dw;
    double us = qpc_to_us(qpc_now() - g_qpc0);
    if (us > 1000)
        g_tpu = (double)(__rdtsc() - g_tsc0) / us;
    JobStat all;
    memset(&all, 0, sizeof(all));
    for (int m = 0; m < n; m++) {
        d[m] = cur[m];
        for (int o = 0; o < nprev; o++)
            if (prev[o].fn == cur[m].fn)
                add_stat(&d[m], &prev[o], -1);
        add_stat(&all, &d[m], 1);
    }
    /* cur lists the jobs in the workers' order, which a new job can change: found again by address */
    struct { void* fn; LONG64 time; } top[TOP_JOBS + 1] = {{0}};
    for (int m = 0; m < n; m++) {
        LONG64 time = shared[m];
        for (int o = 0; o < nprev; o++)
            if (prev[o].fn == cur[m].fn)
                time -= prev_shared[o];
        int k = cur[m].fn == g_flush_job ? 0 : TOP_JOBS;
        for (; k > 0 && time > top[k - 1].time; k--)
            top[k] = top[k - 1], top[k - 1].fn = cur[m].fn, top[k - 1].time = time;
    }
    for (int k = 0; k < TOP_JOBS && g_prof; k++)
        g_top_job[k] = top[k].fn;
    memcpy(prev_shared, shared, sizeof(shared));
    memcpy(prev, cur, n * sizeof(cur[0]));
    nprev = n;
    if (frames <= 0 || seconds <= 0)
        return;
    static const char* const how[] = {"set aside, wake as needed", "set aside, wake one", "set aside, wake all"};
    const char* mode = !g_cfg.sleep_blocked ? "go round" : how[g_cfg.sleep_blocked_wake > 2 ? 2 : g_cfg.sleep_blocked_wake];
    const double f = (double)frames, ms = 1.0 / (g_tpu * 1000.0 * f);
    LOGI("  job queues (blocked jobs: %s), per frame: %.0f jobs taken, %.1f set aside, put back %.1fx (%.1f at a "
         "time), %.1f sleeps, %.1f workers woken for them; the first job of a woken worker ran %.1fx, was not ready %.1fx; %.2f checks after 1 ms (%.3f "
         "found a job that could run)",
         mode, c->taken / f, c->aside / f, c->batches / f, c->batches ? (double)c->back / c->batches : 0.0, c->slept / f, c->woke / f, c->woken_ran / f, c->woken_idle / f, c->checks / f,
         c->late / f);
    if (!g_cfg.job_profile)
        return;
    const int in_play = c->taken / f > 20; /* not in a menu */
    if (!g_prof) {
        if (g_cfg.job_profile >= 2 && in_play)
            record(ab_window_tag());
        return;
    }
    LOGI("    per frame: %.1f jobs ran %.2f ms | %.0f tries of a job not ready %.2f ms (%.2f us each) | taking them "
         "%.2f ms (lock and copy)",
         all.runs / f, all.run_t * ms, all.tries / f, all.try_t * ms, all.tries ? all.try_t / g_tpu / all.tries : 0.0,
         c->took_t * ms);
    qsort(d, n, sizeof(d[0]), by_time);
    for (int m = 0; m < n && m < 16; m++) {
        if (d[m].run_t + d[m].try_t <= 0)
            break;
        char at[64], h[160], more[64] = "";
        int k = 0, last = -1;
        for (int b = 0; b < JP_HIST; b++)
            if (d[m].hist[b])
                last = b;
        h[0] = 0;
        for (int b = 0; b <= last && k < (int)sizeof(h) - 12; b++)
            k += snprintf(h + k, sizeof(h) - k, " %.0f", d[m].hist[b] * 100.0 / d[m].runs);
        if (d[m].steps || d[m].late)
            snprintf(more, sizeof(more), " | %.1f in steps, %.2f late", d[m].steps / f, d[m].late / f);
        LOGI("    %-26s ran %6.1f  %6.2f ms (%7.1f us each) | not ready %7.1f  %5.2f ms%s | %% <1 us, <2, <4..:%s",
             d[m].fn == g_flush_job ? "(wait for an empty queue)" : fmt_addr(d[m].fn, at, sizeof(at)), d[m].runs / f,
             d[m].run_t * ms, d[m].runs ? d[m].run_t / g_tpu / d[m].runs : 0.0, d[m].tries / f, d[m].try_t * ms, more, h);
    }
    if (g_cfg.job_profile >= 2 && in_play)
        record(ab_window_tag());
    if (g_cfg.job_profile_sec < 0 ? ab_started() : g_cfg.job_profile_sec > 0 && us > g_cfg.job_profile_sec * 1e6) {
        InterlockedExchange(&g_prof, 0);
        LOGI("    jobs are no longer counted and timed by their code (after %.0f s)", us / 1e6);
    }
}

#ifdef MCPU_TESTS
/* tests\jobqueue_test.c drives the hooks from its own copy of the engine's worker loop */
void jobqueue_test_init(void* flush_job)
{
    g_tls = TlsAlloc();
    g_flush_job = flush_job;
    g_tsc0 = __rdtsc();
    g_qpc0 = qpc_now();
    g_installed = 1;
}
void jobqueue_test_profile(int on) { g_cfg.job_profile = on, g_prof = on > 0; }
void jobqueue_test_take(void* q, uint8_t* out) { job_take((GfdQueue*)q, out); }
void jobqueue_test_done(void* q) { job_done((GfdQueue*)q); }
void jobqueue_test_back(void* fn, const uint8_t* args) { job_back(fn, args); }
int jobqueue_test_aside(void)
{
    int n = 0;
    for (LONG i = 0; i < g_nside; i++)
        n += g_side[i].naside;
    return n;
}
void jobqueue_test_counts(LONG64 out[10])
{
    memset(out, 0, 10 * sizeof(LONG64));
    for (int i = 0; i < g_nworker && i < MAX_WORKERS; i++)
        for (size_t j = 0; j < NCOUNTS && j < 10; j++)
            out[j] += ((const LONG64*)&g_worker[i]->n)[j];
}
#endif
