/* Job queues with jobs that wait for each other: the engine's way against jobqueue.c's.
 *
 * Rebuilds the engine's queue (ring, semaphores, lock, worker loop, the job that waits for the queue
 * to run empty) with its exact struct and runs "frames" on it: jobs on their own, chains in which
 * each job waits for the one before, a long job with many waiting for it, jobs that wait for one in
 * another queue, jobs of several steps, jobs that queue two others, and jobs that wait for the main
 * thread. After every frame each job must have run exactly once, in an allowed order, and the wait
 * for the empty queue must have been right. Reports time and CPU per frame for blocked jobs going
 * round and set aside, and switches between them at random.
 * Usage: jobqueue_test.exe [seconds per variant=3] [keep: leave the job recordings] */
#include "../src/mcpu.h"
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void jobqueue_test_init(void* flush_job);
void jobqueue_test_profile(int on);
extern const char* g_test_tag;
void jobqueue_test_take(void* q, uint8_t* out);
void jobqueue_test_done(void* q);
void jobqueue_test_back(void* fn, const uint8_t* args);
int jobqueue_test_aside(void);
void jobqueue_test_counts(LONG64 out[10]);

static int g_fail;
#define EXPECT(c, ...)                                                                                                    \
    do {                                                                                                                  \
        if (!(c)) {                                                                                                       \
            if (g_fail++ < 20) {                                                                                          \
                printf("  FAIL: ");                                                                                       \
                printf(__VA_ARGS__);                                                                                      \
                printf("\n");                                                                                             \
            }                                                                                                             \
        }                                                                                                                 \
    } while (0)

/* ---------------------------------------------------------------- the engine's side */
typedef struct Sem {
    volatile LONG count;
    LONG max;
    volatile LONG waiters;
    LONG pad;
    HANDLE ev_all, ev_ack;
    CRITICAL_SECTION cs;
} Sem;

typedef struct Queue {
    volatile LONG state;
    LONG pad04;
    uint8_t* ring;
    LONG cap, head, tail, pad1c;
    void *items, *space;
    volatile LONG lock;
    LONG pad34;
    void* workers;
    LONG nworkers, pad44;
    HANDLE idle;
} Queue;

typedef void (*Job)(uint8_t* args);

static void push(Queue* q, Job fn, const void* args, size_t n)
{
    uint8_t e[80] = {0};
    *(Job*)e = fn;
    memcpy(e + 8, args, n);
    mcpu_sem_wait(q->space, 0);
    mcpu_spin_lock(&q->lock);
    memcpy(q->ring + (size_t)q->tail * 80, e, 80);
    q->tail = q->tail + 1 == q->cap ? 0 : q->tail + 1;
    mcpu_spin_unlock(&q->lock);
    mcpu_sem_post(q->items, 1);
}

static void flush_job(uint8_t* args) /* puts itself back with code of its own */
{
    Queue* q = *(Queue**)args;
    if (((Sem*)q->space)->count == q->cap - 1)
        SetEvent(q->idle);
    else
        push(q, flush_job, args, 64);
}

static int flush(Queue* q, DWORD ms)
{
    ResetEvent(q->idle);
    push(q, flush_job, &q, sizeof(q));
    return WaitForSingleObject(q->idle, ms) == WAIT_OBJECT_0;
}

static DWORD WINAPI worker(LPVOID p)
{
    Queue* q = (Queue*)p;
    while (q->state != 2) {
        uint8_t job[80] = {0};
        jobqueue_test_take(q, job);
        Job fn = *(Job*)job;
        if (fn) {
            *(Queue**)(job + 0x40) = q;
            fn(job + 8);
        }
        jobqueue_test_done(q);
    }
    return 0;
}

static Sem* sem(LONG init, LONG max)
{
    Sem* s = (Sem*)calloc(1, sizeof(Sem));
    s->count = init, s->max = max;
    return s;
}

static void queue_start(Queue* q, LONG cap, int workers, HANDLE* th)
{
    memset(q, 0, sizeof(*q));
    q->state = 1;
    q->cap = cap;
    q->ring = (uint8_t*)calloc(cap, 80);
    q->items = sem(0, cap);
    q->space = sem(cap, cap);
    q->nworkers = workers;
    q->idle = CreateEventA(NULL, TRUE, FALSE, NULL);
    for (int i = 0; i < workers; i++)
        th[i] = CreateThread(NULL, 0, worker, q, 0, NULL);
}

/* ---------------------------------------------------------------- the jobs */
static double g_tpus; /* time stamp counter ticks per microsecond */
static void busy(double us)
{
    uint64_t end = __rdtsc() + (uint64_t)(us * g_tpus);
    while (__rdtsc() < end) {
    }
}

typedef struct Obj {
    volatile LONG busy, ran; /* busy: until its job is done */
    struct Obj* dep;         /* wait for this one */
    float us;
    Queue* q;
} Obj;

static volatile LONG g_ran, g_wrong;

static void obj_job(uint8_t* args)
{
    Obj* o = *(Obj**)args;
    if (o->dep && o->dep->busy) {
        jobqueue_test_back((void*)obj_job, args);
        return;
    }
    busy(o->us);
    if (InterlockedIncrement(&o->ran) != 1 || (o->dep && o->dep->busy))
        InterlockedIncrement(&g_wrong);
    InterlockedIncrement(&g_ran);
    o->busy = 0; /* a plain write, as in the engine */
}

/* three steps, the step in its arguments: it puts itself back changed */
typedef struct Steps {
    Obj* o;
    int step;
} Steps;
static void steps_job(uint8_t* args)
{
    Steps s = *(Steps*)args;
    busy(s.o->us);
    if (++s.step < 3) {
        ((Steps*)args)->step = s.step;
        jobqueue_test_back((void*)steps_job, args);
        return;
    }
    if (InterlockedIncrement(&s.o->ran) != 1)
        InterlockedIncrement(&g_wrong);
    InterlockedIncrement(&g_ran);
    s.o->busy = 0;
}

/* does its own work and puts two other jobs in its place */
typedef struct Two {
    Obj *a, *b;
} Two;
static void two_job(uint8_t* args)
{
    Two t = *(Two*)args;
    uint8_t x[64], y[64];
    memcpy(x, args, 64);
    memcpy(y, args, 64);
    *(Obj**)x = t.a;
    *(Obj**)y = t.b;
    busy(5);
    InterlockedIncrement(&g_ran);
    jobqueue_test_back((void*)obj_job, x);
    jobqueue_test_back((void*)obj_job, y);
}

/* ---------------------------------------------------------------- a frame */
#define MAXO 2048
static Obj g_o[MAXO];
static int g_no;
static uint32_t g_seed = 1;
static uint32_t rnd(uint32_t n)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return (g_seed >> 8) % n;
}
static Obj* obj(Obj* dep, float us)
{
    Obj* o = &g_o[g_no++];
    o->busy = 1, o->ran = 0, o->dep = dep, o->us = us;
    return o;
}
static void push_obj(Queue* q, Obj* o) { push(q, obj_job, &o, sizeof(o)); }

static double g_worst_ms;
static int frame(Queue* q1, Queue* q0, int from_main)
{
    int want = 0;
    g_no = 0;
    g_ran = 0;
    uint64_t t0 = qpc_now();
    /* a long job, and many that wait for it */
    Obj* gate = obj(NULL, 400.0f + rnd(500));
    push_obj(q1, gate), want++;
    for (int i = 0; i < 24; i++)
        push_obj(q1, obj(gate, 5.0f + rnd(20))), want++;
    /* 40 characters: four jobs each, every one after the one before, pushed in a row */
    for (int c = 0; c < 40; c++) {
        Obj* before = NULL;
        for (int k = 0; k < 4; k++) {
            Obj* o = obj(before, 5.0f + rnd(60));
            push_obj(q1, o), want++;
            before = o;
        }
        /* one in the other queue that waits for the character */
        if (c % 4 == 0)
            push_obj(q0, obj(before, 10)), want++;
    }
    for (int i = 0; i < 6; i++) {
        Steps s = {obj(NULL, 10), 0};
        push(q1, steps_job, &s, sizeof(s)), want++;
        Two t = {obj(NULL, 8), obj(gate, 8)};
        push(q1, two_job, &t, sizeof(t)), want += 3;
    }
    Obj* m = NULL;
    if (from_main) { /* waits for the main thread, not for a job */
        m = obj(NULL, 0);
        push_obj(q1, obj(m, 5)), want++;
        busy(1500 + rnd(1000));
        m->busy = 0;
    }
    int ok = flush(q0, 3000) && flush(q1, 3000);
    double ms = qpc_to_us(qpc_now() - t0) / 1000.0;
    if (ms > g_worst_ms)
        g_worst_ms = ms;
    EXPECT(ok, "the queue never ran empty: %ld of %d jobs ran, %d set aside", g_ran, want, jobqueue_test_aside());
    if (!ok)
        return 0;
    /* q0's jobs wait for q1's, so q0 empty first; then everything has run */
    EXPECT(g_ran == want, "the wait for the empty queue ended early: %ld of %d jobs ran", g_ran, want);
    EXPECT(g_wrong == 0, "%ld jobs ran twice or before the one they wait for", g_wrong);
    for (int i = 0; i < g_no; i++)
        if (&g_o[i] != m)
            EXPECT(g_o[i].ran == 1, "job %d ran %ld times", i, g_o[i].ran);
    EXPECT(jobqueue_test_aside() == 0, "%d jobs still set aside", jobqueue_test_aside());
    EXPECT(((Sem*)q1->items)->count == 0 && ((Sem*)q1->space)->count >= q1->cap - 1, "the counts are off: %ld jobs, %ld places",
           ((Sem*)q1->items)->count, ((Sem*)q1->space)->count);
    return 1;
}

static volatile LONG g_switching;
static DWORD WINAPI switcher(LPVOID unused)
{
    (void)unused;
    uint32_t r = 12345;
    while (g_switching) {
        r = r * 1664525u + 1013904223u;
        g_cfg.sleep_blocked = (r >> 20) & 1;
        g_cfg.sleep_blocked_wake = (r >> 21) % 3;
        busy((r >> 12) % 900);
        if (((r >> 25) & 7) == 0)
            Sleep(1);
    }
    return 0;
}

static double variant(const char* name, Queue* q1, Queue* q0, double sec, int from_main, double* cpu)
{
    LONG64 a[10], b[10];
    ULONG64 c0, c1;
    const int fail0 = g_fail;
    int n = 0;
    double wall = 0;
    g_worst_ms = 0;
    jobqueue_test_counts(a);
    QueryProcessCycleTime(GetCurrentProcess(), &c0);
    uint64_t t0 = qpc_now();
    while (qpc_to_us(qpc_now() - t0) < sec * 1e6) {
        uint64_t f = qpc_now();
        if (!frame(q1, q0, from_main))
            return 0;
        wall += qpc_to_us(qpc_now() - f) / 1000.0;
        n++;
        Sleep(2);
    }
    QueryProcessCycleTime(GetCurrentProcess(), &c1);
    jobqueue_test_counts(b);
    *cpu = (double)(c1 - c0) / g_tpus / 1000.0 / n;
    printf("  %-24s %5d frames  %5.2f ms each (worst %5.1f)  CPU %5.2f ms  jobs taken %6.0f  set aside %5.0f  sleeps %4.0f  "
           "woken %4.0f (first job ran %.0f, not ready %.0f)  checks %.2f (late %.2f)%s\n",
           name, n, wall / n, g_worst_ms, *cpu, (double)(b[0] - a[0]) / n, (double)(b[3] - a[3]) / n, (double)(b[2] - a[2]) / n,
           (double)(b[5] - a[5]) / n, (double)(b[8] - a[8]) / n, (double)(b[9] - a[9]) / n, (double)(b[6] - a[6]) / n, (double)(b[7] - a[7]) / n, g_fail > fail0 ? "  FAILED" : "");
    fflush(stdout);
    return wall / n;
}

/* the profiler's part: a report, then one that also records 0.4 s of jobs */
static DWORD WINAPI reporter(LPVOID unused)
{
    (void)unused;
    jobqueue_report(1, 0); /* only takes the counters */
    Sleep(100);
    jobqueue_report(0.1, 10);
    return 0;
}

static void check_recording(int i, int sleep_events, int keep)
{
    char path[MAX_PATH + 16], full[MAX_PATH];
    GetModuleFileNameA(NULL, full, sizeof(full));
    *strrchr(full, '.') = 0;
    snprintf(path, sizeof(path), "%s_jobs_%02d.bin", full, i);
    FILE* f = fopen(path, "rb");
    struct { char magic[8]; double tpu; uint64_t base, flush; char tag[64]; uint32_t workers, pad; } h;
    long kinds[4] = {0}, bad = 0, flushes = 0;
    int ok = f && fread(&h, sizeof(h), 1, f) == 1 && !memcmp(h.magic, "MCPUJOB2", 8) && h.flush == (uint64_t)flush_job;
    for (uint32_t k = 0; ok && k < h.workers; k++) {
        struct { uint32_t tid, n; uint64_t queue; uint32_t workers, pad; } a;
        ok = fread(&a, sizeof(a), 1, f) == 1 && a.queue && a.workers == 5;
        uint64_t last = 0;
        for (uint32_t n = 0; ok && n < a.n; n++) {
            struct { uint64_t t; uint32_t dt, kind; uint64_t fn, obj; } e;
            ok = fread(&e, sizeof(e), 1, f) == 1 && e.kind < 4;
            if (ok)
                kinds[e.kind]++, bad += e.t < last, last = e.t, flushes += e.kind == 0 && e.fn == h.flush;
        }
    }
    if (f)
        fclose(f);
    EXPECT(ok && !bad && kinds[0] > 1000 && kinds[1] > 1000 && kinds[2] > 10 && (kinds[3] > 100) == sleep_events &&
               flushes > 20,
           "job recording %d: read %d, ran %ld, blocked %ld, in steps %ld, sleeps %ld, flushes %ld, out of order %ld", i, ok,
           kinds[0], kinds[1], kinds[2], kinds[3], flushes, bad);
    printf("  recording %d: %ld jobs ran, %ld tries, %ld in steps, %ld sleeps, %ld waits for an empty queue\n", i, kinds[0],
           kinds[1], kinds[2], kinds[3], flushes);
    if (!keep)
        DeleteFileA(path);
}

/* One worker sleeps with the long timeout; another sets a job aside and then takes a long one, of
 * which the first was told nothing. The first has to look after the job set aside all the same. */
static Queue g_wq;
static volatile LONG g_found;
static void nothing(uint8_t* args) { (void)args; }
static DWORD WINAPI watch_sleeper(LPVOID unused)
{
    (void)unused;
    uint8_t job[80];
    jobqueue_test_take(&g_wq, job);
    InterlockedExchange(&g_found, 1);
    jobqueue_test_done(&g_wq);
    return 0;
}
static void put_quietly(Job fn) /* wakes nobody */
{
    uint8_t e[80] = {0};
    *(Job*)e = fn;
    *(Queue**)(e + 0x40) = &g_wq;
    mcpu_sem_wait(g_wq.space, 0);
    mcpu_spin_lock(&g_wq.lock);
    memcpy(g_wq.ring + (size_t)g_wq.tail * 80, e, 80);
    g_wq.tail = g_wq.tail + 1 == g_wq.cap ? 0 : g_wq.tail + 1;
    mcpu_spin_unlock(&g_wq.lock);
    jobsync_give(g_wq.items, 1);
}
static DWORD WINAPI watch_test(LPVOID unused)
{
    (void)unused;
    double worst = 0;
    int late = 0;
    for (int r = 0; r < 12; r++) {
        uint8_t job[80];
        g_found = 0;
        HANDLE s = CreateThread(NULL, 0, watch_sleeper, NULL, 0, NULL);
        while (!((Sem*)g_wq.items)->waiters)
            Sleep(1);
        put_quietly(nothing);
        jobqueue_test_take(&g_wq, job);
        jobqueue_test_back((void*)nothing, job + 8); /* not ready: set aside */
        jobqueue_test_done(&g_wq);
        put_quietly(nothing);
        jobqueue_test_take(&g_wq, job); /* the long one */
        uint64_t t = qpc_now();
        while (!g_found && qpc_to_us(qpc_now() - t) < 150e3)
            Sleep(1);
        double ms = qpc_to_us(qpc_now() - t) / 1000.0;
        worst = ms > worst ? ms : worst;
        late += ms > 40;
        jobqueue_test_done(&g_wq);
        WaitForSingleObject(s, 1000);
        CloseHandle(s);
    }
    printf("  a job set aside before a long one: looked after within %.1f ms at worst\n", worst);
    EXPECT(late <= 1, "a job set aside waited for a sleeper's long timeout: %d of 12 times, worst %.1f ms", late, worst);
    return 0;
}

int main(int argc, char** argv)
{
    const int keep = argc > 2 && !strcmp(argv[2], "keep");
    const double sec = argc > 1 ? atof(argv[1]) : 3;
    memset(&g_cfg, 0, sizeof(g_cfg));
    config_defaults(&g_cfg);
    g_cfg.replace_spinlock = 1;
    timing_init();
    spinlock_init();
    if (!jobsync_init()) {
        printf("FAIL (1 failures) jobqueue_test: no WaitOnAddress\n");
        return 1;
    }
    uint64_t q0 = qpc_now(), t0 = __rdtsc();
    Sleep(50);
    g_tpus = (double)(__rdtsc() - t0) / qpc_to_us(qpc_now() - q0);
    jobqueue_test_init((void*)flush_job);
    static Queue a, b;
    HANDLE th[10];
    queue_start(&a, 0x2800, 5, th);
    queue_start(&b, 0x2000, 5, th + 5);
    timeBeginPeriod(1);

    static const char* const name[] = {"go round (the game)", "set aside, as needed", "set aside, wake one", "set aside, wake all"};
    double wall[4], cpu[4], x;
    for (int v = 0; v < 4; v++) {
        g_cfg.sleep_blocked = v > 0;
        g_cfg.sleep_blocked_wake = v > 0 ? v - 1 : 0;
        wall[v] = variant(name[v], &a, &b, sec, 0, &cpu[v]);
        if (!wall[v])
            break;
    }
    for (int r = 0; r < 2 && !g_fail; r++) {
        jobqueue_test_profile(2);
        g_test_tag = r ? " [recorded, set aside]" : " [recorded, go round]"; /* one name is recorded every 40 s at most */
        g_cfg.sleep_blocked = r;
        g_cfg.sleep_blocked_wake = 0;
        HANDLE p = CreateThread(NULL, 0, reporter, NULL, 0, NULL);
        variant(r ? "recorded, set aside" : "recorded, go round", &a, &b, 0.8, 0, &x);
        EXPECT(WaitForSingleObject(p, 5000) == WAIT_OBJECT_0, "the report does not end");
        check_recording(r, r, keep);
        jobqueue_test_profile(0);
    }
    if (!g_fail) {
        g_cfg.sleep_blocked = 1;
        g_cfg.sleep_blocked_wake = 0;
        variant("a flag from the main thread", &a, &b, sec / 2, 1, &x);
    }
    if (!g_fail) {
        g_switching = 1;
        HANDLE s = CreateThread(NULL, 0, switcher, NULL, 0, NULL);
        g_cfg.job_profile = 1;
        variant("switched at random", &a, &b, sec, 0, &x);
        variant("switched, main flag", &a, &b, sec / 2, 1, &x);
        g_switching = 0;
        WaitForSingleObject(s, 1000);
    }
    if (!g_fail) {
        g_cfg.sleep_blocked = 1;
        g_cfg.sleep_blocked_wake = 0;
        g_cfg.job_profile = 0;
        queue_start(&g_wq, 64, 0, NULL);
        HANDLE t = CreateThread(NULL, 0, watch_test, NULL, 0, NULL);
        EXPECT(WaitForSingleObject(t, 20000) == WAIT_OBJECT_0, "the watch test does not end");
    }
    if (!g_fail) {
        EXPECT(cpu[1] < cpu[0], "setting blocked jobs aside costs more CPU: %.2f ms against %.2f", cpu[1], cpu[0]);
        EXPECT(wall[1] < wall[0] * 1.25, "setting blocked jobs aside is slower: %.2f ms against %.2f", wall[1], wall[0]);
        /* the workers end with the queue */
        a.state = b.state = 2;
        for (int i = 0; i < 5; i++) {
            uint8_t none[8] = {0};
            push(&a, NULL, none, 8);
            push(&b, NULL, none, 8);
        }
        EXPECT(WaitForMultipleObjects(10, th, TRUE, 2000) == WAIT_OBJECT_0, "the workers do not end");
    }
    printf("%s (%d failures) jobqueue_test\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail != 0;
}
