"""What the game's job workers do, from a recording ([Profiler] Jobs=2: MetaphorCPU_jobs_NN.bin).

usage: job_trace.py FILE... [--frame N] [--brief]     one summary per file; --frame N lists that frame job by job

A job that waits for another one is tried again and again; here all its tries belong to one instance (same code,
same object, until it ran). For each frame of the queue with the most work: how many jobs ran, how many of them had
to wait, how often they were tried, how many could run after each end of a job, how many workers the work kept busy,
and how often a worker slept."""
import bisect
import collections
import struct
import sys

RAN, BLOCKED, STEP, SLEEP = range(4)
HEAD, WORKER, EVENT = '<8sdQQ64sII', '<IIQII', '<QIIQQ'


def load(path):
    d = open(path, 'rb').read()
    magic, tpu, base, flush, tag, nw, _ = struct.unpack_from(HEAD, d, 0)
    if magic != b'MCPUJOB2':
        raise SystemExit(f'{path}: not a job recording')
    o, queues = struct.calcsize(HEAD), collections.defaultdict(list)
    for _ in range(nw):
        tid, n, queue, size, _ = struct.unpack_from(WORKER, d, o)
        o += struct.calcsize(WORKER)
        end = o + n * struct.calcsize(EVENT)
        queues[queue, size].append((tid, list(struct.iter_unpack(EVENT, d[o:end]))))
        o = end
    return tpu, base, flush, tag.split(b'\0')[0].decode(), queues


def name(fn, base, flush):
    return '(wait for empty)' if fn == flush else f'+{fn - base:#x}' if 0 <= fn - base < 1 << 30 else f'{fn:#x}'


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))] if v else 0


def busy_levels(spans):
    """time with 1, 2, 3 ... of the spans (start, length) under way at once"""
    ev = sorted([(t, 1) for t, d in spans] + [(t + d, -1) for t, d in spans])
    level, last, out = 0, 0.0, collections.Counter()
    for t, s in ev:
        out[level] += t - last
        level, last = level + s, t
    del out[0]
    return out


def summary(path, show, brief):
    tpu, base, flush, tag, queues = load(path)
    work = {q: sum(e[1] for _, es in ws for e in es if e[2] != SLEEP) for q, ws in queues.items() if q[1] > 1}
    if not work or not max(work.values()):
        return print(f'{path}: nothing recorded')
    q = max(work, key=work.get)
    ev = sorted((t / tpu, dt / tpu, k, fn, obj, i) for i, (_, es) in enumerate(queues[q]) for t, dt, k, fn, obj in es)
    ends = [t + dt for t, dt, k, fn, obj, _ in ev if fn == flush and k == RAN and obj == q[0]]
    print(f'== {path.replace(chr(92), "/").split("/")[-1]}{tag}: {len(queues[q])} workers, '
          f'{(ev[-1][0] - ev[0][0]) / 1000:.0f} ms, {len(ends)} frames')
    if len(ends) < 3:
        return
    rows, codes, ready_after, levels = [], collections.defaultdict(lambda: [0, 0.0, 0, 0.0]), collections.Counter(), collections.Counter()
    i = 0
    while i < len(ev) and ev[i][0] < ends[0]:
        i += 1
    for fi, (a, b) in enumerate(zip(ends, ends[1:])):
        fr = []
        while i < len(ev) and ev[i][0] < b:
            fr.append(ev[i])
            i += 1
        jobs = [e for e in fr if e[2] != SLEEP]
        if not jobs:
            continue
        first, tries, inst = {}, collections.Counter(), []
        for t, dt, k, fn, obj, w in jobs:
            key, c = (fn, obj), codes[fn]
            first.setdefault(key, t)
            if k == BLOCKED:
                tries[key] += 1
                c[2] += 1
                c[3] += dt
            else:
                inst.append((first.pop(key), t, dt, k, fn, obj, w, tries.pop(key, 0)))
                c[0] += 1
                c[1] += dt
        real = [x for x in inst if x[4] != flush]
        lv = busy_levels([(x[1], x[2]) for x in real])
        levels.update(lv)
        waited = [x for x in real if x[7]]
        # what let a waiting job run: the last end of a job before it ran
        done = sorted(x[1] + x[2] for x in real)
        ready_after.update(collections.Counter(bisect.bisect_right(done, x[1]) for x in waited).values())
        rows.append((len(real), len(waited), sum(1 for e in jobs if e[2] == BLOCKED), sum(x[2] for x in real),
                     sum(e[1] for e in jobs if e[2] == BLOCKED), sum(lv.values()), sum(1 for e in fr if e[2] == SLEEP),
                     sum(e[1] for e in fr if e[2] == SLEEP)))
        if show == fi:
            t0 = jobs[0][0]
            for f0, t, dt, k, fn, obj, w, n in inst:
                print(f'  {t - t0:9.1f} us  worker {w}  {dt:8.1f} us  {name(fn, base, flush):18s} {obj:#x}  '
                      + (f'waited {t - f0:.0f} us, {n} tries' if n else '') + ('  (a step)' if k == STEP else ''))
    med = lambda j: pct([r[j] for r in rows], 0.5)
    nf = len(rows)
    print(f'  per frame (median of {nf}): {med(0):.0f} jobs ran {med(3) / 1000:.2f} ms in all, {med(1):.0f} of them had to '
          f'wait for another: {med(2):.0f} tries {med(4) / 1000:.2f} ms; {med(6):.0f} sleeps')
    print(f'  with 1, 2, 3.. jobs under way at once, ms per frame:', ' '.join(f'{levels[k] / nf / 1000:.2f}' for k in range(1, max(levels) + 1)))
    tot = sum(ready_after.values())
    if tot:
        print('  waiting jobs that could run after one end:', ', '.join(f'{k}: {100 * v / tot:.0f}%' for k, v in sorted(ready_after.items())[:8]),
              f'(most {max(ready_after)})')
    if not brief:
        for fn, (r, rt, t, tt) in sorted(codes.items(), key=lambda c: -c[1][1] - c[1][3])[:18]:
            print(f'    {name(fn, base, flush):18s} ran {r / nf:7.1f}  {rt / nf / 1000:6.2f} ms ({rt / max(r, 1):7.1f} us each) | '
                  f'not ready {t / nf:7.1f}  {tt / nf / 1000:6.3f} ms')


def main():
    files, show, brief, a = [], None, False, sys.argv[1:]
    while a:
        x = a.pop(0)
        if x == '--frame':
            show = int(a.pop(0))
        elif x == '--brief':
            brief = True
        else:
            files.append(x)
    if not files:
        raise SystemExit(__doc__)
    for f in files:
        summary(f, show, brief)


if __name__ == '__main__':
    main()
