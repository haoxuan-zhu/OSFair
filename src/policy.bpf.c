// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "job.h"
#define INLINE static __always_inline
#include "fair.h"

const volatile struct config cfg = {};
#define NJOB (cfg.jobs ?: 1)
#define NCPU (cfg.cpus ?: 1)
#define BASE cfg.slice

char LICENSE[] SEC("license") = "GPL";

extern s32 scx_bpf_create_dsq(u64, s32) __ksym;
extern void scx_bpf_dsq_insert(struct task_struct *, u64, u64, u64) __ksym;
extern void scx_bpf_dsq_insert_vtime(struct task_struct *, u64, u64, u64, u64) __ksym;
extern bool scx_bpf_dsq_move_to_local(u64) __ksym;
extern s32 scx_bpf_select_cpu_dfl(struct task_struct *, s32, u64, bool *) __ksym;
extern s32 scx_bpf_task_cpu(const struct task_struct *) __ksym;
extern s32 scx_bpf_dsq_nr_queued(u64) __ksym;
extern struct task_struct *scx_bpf_dsq_peek(u64) __ksym;
extern int bpf_iter_scx_dsq_new(struct bpf_iter_scx_dsq *, u64, u64) __ksym;
extern struct task_struct *bpf_iter_scx_dsq_next(struct bpf_iter_scx_dsq *) __ksym;
extern void bpf_iter_scx_dsq_destroy(struct bpf_iter_scx_dsq *) __ksym;
extern bool scx_bpf_dsq_move(struct bpf_iter_scx_dsq *, struct task_struct *, u64, u64) __ksym;

/* 启动时为每个实际可用 CPU 登记一个槽，编号可以不连续。 */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 1);
    __type(key, unsigned);
    __type(value, struct lab_slot);
} cpus SEC(".maps");

static __always_inline struct lab_slot *lane(unsigned id)
{
    return bpf_map_lookup_elem(&cpus, &id);
}

/* 服务时间以纳秒计。作业只按实际用时结算，线程排序另用虚拟服务量。 */
struct lab_group {
    ns raw, runs, high, progress;
    unsigned ready, running, members;
    ns since;      /* 当前运行线程的调入时刻之和 */
    ns paid, mark; /* 已结算的实际核时、上一次就绪集合变化时的进度 */
};
struct lab_worker {
    ns service, start, sampled, partial;
    unsigned job, last;
    bool blocked, sync;
};
struct ledger {
    struct bpf_spin_lock lock;
    struct lab_group jobs[MAX_JOB];
    struct model fair;
};

/* 启动器只登记作业根进程。其余线程随 task_struct 分配和回收。 */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, MAX_JOB);
    __type(key, int);
    __type(value, unsigned);
} members SEC(".maps");
struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct lab_worker);
} threads SEC(".maps");
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, int);
    __type(value, struct ledger);
} book SEC(".maps");
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, MAX_JOB);
    __type(key, int);
    __type(value, struct counters);
} totals SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, int);
    __type(value, ns);
} unassigned SEC(".maps");

static __always_inline struct ledger *ledger(void)
{
    int key = 0;
    return bpf_map_lookup_elem(&book, &key);
}

static __always_inline struct lab_worker *worker(struct task_struct *p)
{
    return bpf_task_storage_get(&threads, p, 0, 0);
}

static __always_inline struct lab_worker *join(struct task_struct *p, unsigned job)
{
    struct lab_worker init = {.job = job};
    return bpf_task_storage_get(&threads, p, &init, BPF_LOCAL_STORAGE_GET_F_CREATE);
}

static __always_inline unsigned group_id(struct lab_worker *t)
{
    return t->job % MAX_JOB;
}

/* 先登记阻塞在起跑栅栏上的根任务。派生时 current 是创建线程。 */
SEC("struct_ops.s/init_task")
s32 BPF_PROG(attach_job, struct task_struct *p, struct scx_init_task_args *args)
{
    if (args->fork) {
        struct lab_worker *parent = worker(bpf_get_current_task_btf());
        if (!parent) return 0;
        return join(p, parent->job) ? 0 : -12;
    }
    int pid = p->pid;
    unsigned *root = bpf_map_lookup_elem(&members, &pid);
    if (!root) return 0;
    return join(p, *root) ? 0 : -12;
}

SEC("struct_ops.s/init")
s32 BPF_PROG(init_queues)
{
    if (cfg.cpus < 1 || cfg.jobs < 1 || cfg.jobs > MAX_JOB) return -22;
    for (unsigned i = 1; i <= MAX_JOB && i <= NJOB; i++) {
        int err = scx_bpf_create_dsq(i, -1);
        if (err) return err;
    }
    return 0;
}

/* 正在使用的 CPU 先按占用时长估计，停止时再替换成实际执行量。 */
static __always_inline ns observed(const struct lab_group *q, ns now)
{
    s64 pending = now * q->running - q->since;
    return q->paid + (pending > 0 ? pending : 0);
}

static __always_inline s64 entitlement(const struct model *m, unsigned i, s64 total)
{
    return total < 0 ? -(s64)ideal(m, i, -total) : (s64)ideal(m, i, total);
}

/* 只把属于旧就绪集合的用时按旧份额分配，随后再更新需求。 */
static __always_inline void close_interval(struct ledger *b, ns now)
{
    s64 total = 0;
    for (unsigned j = 0; j < MAX_JOB && j < NJOB; j++) {
        struct lab_group *q = &b->jobs[j];
        ns watermark = observed(q, now);
        s64 delta = watermark - q->mark;
        q->mark = watermark;
        b->fair.d[j].excess += delta;
        total += delta;
    }
    for (unsigned j = 0; j < MAX_JOB && j < NJOB; j++) {
        struct demand *d = &b->fair.d[j];
        d->excess -= entitlement(&b->fair, j, total);
    }
}

/* 用调度类的进入与离开统计成员，和就绪数区分。 */
static __always_inline void membership(struct task_struct *p, int delta)
{
    struct lab_worker *t = worker(p);
    struct ledger *b = ledger();
    if (!t || !b) return;
    struct lab_group *g = &b->jobs[group_id(t)];
    bpf_spin_lock(&b->lock);
    g->members += delta;
    bpf_spin_unlock(&b->lock);
}
SEC("struct_ops/enable")
void BPF_PROG(enter_job, struct task_struct *p)
{
    membership(p, 1);
}
SEC("struct_ops/disable")
void BPF_PROG(leave_job, struct task_struct *p)
{
    membership(p, -1);
}

SEC("struct_ops/runnable")
void BPF_PROG(runnable, struct task_struct *p, u64 flags)
{
    struct lab_worker *t = worker(p);
    if (!t) {
        int key = 0;
        ns *miss = bpf_map_lookup_elem(&unassigned, &key);
        if (miss) __sync_fetch_and_add(miss, 1);
        return;
    }
    struct ledger *b = ledger();
    if (!b) return;
    struct lab_group *g = &b->jobs[group_id(t)];
    ns now = bpf_ktime_get_ns();
    bpf_spin_lock(&b->lock);
    close_interval(b, now);
    demand_change(&b->fair, group_id(t), 1, NJOB, NCPU, BASE);
    g->ready++;
    bpf_spin_unlock(&b->lock);
}

SEC("struct_ops/quiescent")
void BPF_PROG(quiescent, struct task_struct *p, u64 flags)
{
    struct lab_worker *t = worker(p);
    struct ledger *b = ledger();
    if (!t || !b) return;
    struct lab_group *g = &b->jobs[group_id(t)];
    ns now = bpf_ktime_get_ns();
    bpf_spin_lock(&b->lock);
    if (g->ready) {
        close_interval(b, now);
        demand_change(&b->fair, group_id(t), -1, NJOB, NCPU, BASE);
        g->ready--;
    }
    bpf_spin_unlock(&b->lock);
}

static __always_inline void wake_position(struct lab_worker *t, ns high)
{
    if (t->service + BASE < high) t->service = high - BASE;
}

SEC("struct_ops/select_cpu")
s32 BPF_PROG(select_cpu, struct task_struct *p, s32 prev, u64 flags)
{
    bool idle = false;
    s32 cpu = scx_bpf_select_cpu_dfl(p, prev, flags, &idle);
    struct lab_worker *t = worker(p);
    /* 同步唤醒提示发送者可能很快让出 CPU。只跳过本次额外抢占。 */
    if (t) t->sync = (flags & SCX_WAKE_SYNC) != 0;
    if (!idle) return cpu;
    struct ledger *b = ledger();
    if (!t || !b) return cpu;
    unsigned job = group_id(t);
    bpf_spin_lock(&b->lock);
    ns high = b->jobs[job].high;
    if (!t->last)
        t->service = high;
    else
        wake_position(t, high);
    bpf_spin_unlock(&b->lock);
    struct counters *stats = bpf_map_lookup_elem(&totals, &job);
    if (stats) __sync_fetch_and_add(&stats->long_slice, 1);
    scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, BASE, 0);
    return cpu;
}

SEC("struct_ops/enqueue")
void BPF_PROG(enqueue, struct task_struct *p, u64 flags)
{
    struct ledger *b = ledger();
    struct lab_worker *t = worker(p);
    unsigned cpu = scx_bpf_task_cpu(p);
    struct lab_slot *slot = lane(cpu);
    if (!t || !b || !slot) {
        scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, BASE, flags);
        return;
    }
    unsigned job = group_id(t);
    struct lab_group *g = &b->jobs[job];
    bool wake = flags & SCX_ENQ_WAKEUP, preempt = false;
    ns now = bpf_ktime_get_ns();
    bpf_spin_lock(&b->lock);
    if (!t->last) t->service = g->high;
    if (wake) wake_position(t, g->high);
    ns key = t->service + g->progress;
    ns budget = wake ? BASE : b->fair.d[job].slice;

    /* 异步唤醒优先收回被借用的核。其余情况下比较已用份额，再决定是否抢占。 */
    if (wake && slot->owner && !t->sync) {
        unsigned other = (slot->owner - 1) % MAX_JOB;
        bool same = other == job;
        if (!same && slot->rank % NJOB == job && g->ready <= NCPU / NJOB && t->blocked)
            preempt = true;
        else if (!same && g->ready == 1) {
            ns spent = now > slot->since ? now - slot->since : 0;
            preempt =
                b->fair.d[job].excess <= b->fair.d[other].excess + (s64)(spent < BASE ? spent : BASE);
        } else if (same && g->ready == 2 && b->fair.d[job].excess <= 0) {
            slot->wake = true;
            preempt = slot->preemptible;
        }
    }
    bpf_spin_unlock(&b->lock);
    struct counters *s = bpf_map_lookup_elem(&totals, &job);
    if (s) {
        if (wake)
            __sync_fetch_and_add(&s->long_slice, 1);
        else
            __sync_fetch_and_add(&s->short_slice, 1);
        if (preempt) __sync_fetch_and_add(&s->preempt, 1);
    }
    if (preempt)
        scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, BASE, flags | SCX_ENQ_PREEMPT);
    else
        scx_bpf_dsq_insert_vtime(p, job + 1, budget, key, flags);
}

SEC("struct_ops/running")
void BPF_PROG(running, struct task_struct *p)
{
    struct lab_worker *t = worker(p);
    struct ledger *b = ledger();
    unsigned cpu = bpf_get_smp_processor_id();
    struct lab_slot *s = lane(cpu);
    if (!t || !b || !s) return;
    unsigned job = group_id(t);
    struct lab_group *g = &b->jobs[job];
    ns now = bpf_ktime_get_ns(), runtime = p->se.sum_exec_runtime;
    ns gap = t->last && runtime > t->sampled ? runtime - t->sampled : 0;
    struct lab_slot *old = gap ? lane(t->last - 1) : 0;
    bpf_spin_lock(&b->lock);
    /* 内核可能在停止回调后继续结算。下次上核时将此差额补到原 CPU。 */
    if (gap) {
        g->paid += gap;
        g->raw += gap;
        t->service += gap;
        if (old) old->runtime[group_id(t)] += gap;
    }
    if (t->service > g->high) g->high = t->service;
    g->running++;
    g->since += now;
    s->since = now;
    s->owner = job + 1;

    s->preemptible = !t->blocked && t->service >= g->high;
    t->last = cpu + 1;
    t->start = t->sampled = runtime;
    t->partial = 0;
    bpf_spin_unlock(&b->lock);
}

/* 一次连续运行可经历多次续跑。只限制单次派发间隔对线程排序的影响。 */
static __always_inline ns sample(struct lab_worker *t, ns runtime)
{
    ns delta = runtime - t->sampled;
    t->sampled = runtime;
    t->partial += delta < BASE ? delta : BASE;
    return t->partial;
}

SEC("struct_ops/stopping")
void BPF_PROG(stopping, struct task_struct *p, bool ready)
{
    struct lab_worker *t = worker(p);
    struct ledger *b = ledger();
    unsigned cpu = bpf_get_smp_processor_id();
    struct lab_slot *s = lane(cpu);
    if (!t || !b || !s) return;
    unsigned job = group_id(t);
    struct lab_group *g = &b->jobs[job];
    ns runtime = p->se.sum_exec_runtime, used = runtime - t->start;
    ns tail = runtime - t->sampled;
    t->sampled = runtime;
    struct counters *stats = bpf_map_lookup_elem(&totals, &job);
    bpf_spin_lock(&b->lock);
    bool wake = s->wake;
    s->wake = false;
    s->owner = 0;
    s->last_charge = tail;
    g->running--;
    g->since -= s->since;
    g->paid += tail;
    advance_worker(&t->service, &g->high, &g->progress, g->ready, tail < BASE ? tail : BASE);
    g->raw += used;
    g->runs++;
    s->runtime[group_id(t)] += used;
    s->switches[group_id(t)]++;
    if (wake && stats) stats->wake++;
    bpf_spin_unlock(&b->lock);
    t->blocked = !ready;
    t->sync = false;
}

enum pick_result { PICK_NONE, PICK_TASK, PICK_PREV };

/* 每个作业只有一条按虚拟服务量排序的队列。先比较原线程与队首，
 * 仅当本地候选可以改变结果时才查找，并允许其他核先一步取走它。 */
__noinline int take_thread(unsigned job, unsigned cpu, ns previous, ns slack, ns grace)
{
    u64 id = job + 1;
    struct task_struct *head = scx_bpf_dsq_peek(id);
    if (!head) return previous == ~0ULL ? PICK_NONE : PICK_PREV;
    ns key = head->scx.dsq_vtime;
    if (previous <= key) return PICK_PREV;
    if ((unsigned)scx_bpf_task_cpu(head) != cpu) {
        ns limit = key + slack;
        if (limit > previous) limit = previous;
        bool found = false;
        if (limit > key) {
            struct bpf_iter_scx_dsq it;
            int err = bpf_iter_scx_dsq_new(&it, id, 0);
            if (!err) {
                struct task_struct *p;
                while ((p = bpf_iter_scx_dsq_next(&it))) {
                    if (p->scx.dsq_vtime >= limit) break;
                    if ((unsigned)scx_bpf_task_cpu(p) == cpu) {
                        found = scx_bpf_dsq_move(&it, p, SCX_DSQ_LOCAL, 0);
                        break;
                    }
                }
            }
            bpf_iter_scx_dsq_destroy(&it);
        }
        if (found) return PICK_TASK;
        if (previous <= key + slack) return PICK_PREV;
        if (grace && scx_bpf_dsq_nr_queued(id) == 1 && previous <= key + grace) return PICK_PREV;
    }
    return scx_bpf_dsq_move_to_local(id) ? PICK_TASK : PICK_NONE;
}

/* 先对尚未结算的运行段计价，再预测下一次派发之前的服务差。 */
struct offer {
    s64 cost;
    ns quantum;
};

struct ballot {
    struct offer choices[MAX_JOB];
    unsigned eligible, preferred, team, protected_jobs, retain;
};

/* A job which already receives its entire runnable width has no
 * additional parallelism available to recover service lost now. */
static __always_inline bool at_capacity(const struct model *m, unsigned job)
{
    const struct demand *d = &m->d[job % MAX_JOB];
    return d->width && d->units == d->width * m->per_cpu;
}

static __always_inline void reserve(struct ballot *v, const struct model *m,
                                    unsigned cpu, int prev, bool complete)
{
    unsigned home = cpu % NJOB, row = cpu / NJOB;
    unsigned width = m->d[home % MAX_JOB].width;
    if (row < NCPU / NJOB && row < width && at_capacity(m, home))
        v->protected_jobs |= 1U << (home % MAX_JOB);
    if (prev < 0) return;
    unsigned self = 1U << (prev % MAX_JOB);
    if (at_capacity(m, prev)) v->protected_jobs |= self;
    if (complete) v->retain = self;
}

static __always_inline void rank_jobs(struct ledger *b, struct lab_slot *lane, int incumbent, ns now,
                                      struct ballot *v)
{
    unsigned cpu = lane->rank, home = cpu % NJOB;
    struct placement place = intervals(&b->fair, cpu, NJOB, NCPU);
    /* All demands above the max-min water level have equal shares.
     * Remove only their common positive lead from the lending test. */
    s64 pending = 0, smallest = 0;
    unsigned count = 0, sample = 0;
    for (unsigned i = 0; i < MAX_JOB && i < NJOB; i++) {
        struct lab_group *q = &b->jobs[i];
        struct demand *d = &b->fair.d[i];
        s64 used = observed(q, now) - q->mark;
        pending += used;
        if (d->window) {
            s64 raw = d->excess + used;
            if (!count || raw < smallest) smallest = raw;
            sample = i;
            count++;
        }
    }
    s64 common = count > 1 ? smallest - entitlement(&b->fair, sample, pending) : 0;
    if (common < 0) common = 0;
    ns h = lane->last_charge;
    if (!h || h > BASE) h = BASE;
    unsigned occupied = b->fair.total < NCPU ? b->fair.total : NCPU;
    for (unsigned i = 0; i < MAX_JOB && i < NJOB; i++) {
        struct lab_group *q = &b->jobs[i];
        ns mean = q->runs ? q->raw / q->runs : BASE;
        ns step = mean < BASE ? mean : BASE;
        unsigned others = q->running - (i == (unsigned)incumbent);
        s64 in_flight = observed(q, now) - q->mark;
        struct demand *d = &b->fair.d[i];
        s64 cost = d->excess + in_flight + (s64)(h * others) -
                   entitlement(&b->fair, i, pending + h * occupied);
        /* 每个整核有一个首选作业，共享核则取份额区间的交集。 */
        bool pref;
        if (cpu / NJOB < place.full && cpu / NJOB < b->fair.d[home % MAX_JOB].width)
            pref = i == home;
        else {
            /* 运行段平均短于当前时间片的作业可竞争任意共享核，仍按服务差排序。 */
            pref = next_overlap(&place, d, b->fair.per_cpu) > 0 || mean < d->slice;
        }
        if (pref) v->preferred |= 1U << i;
        /* 同组已有线程在核时，允许临时补齐并行度。
         * 超前预算等于一个基础片内该作业的参考核时，仍按实际执行量结算。 */
        if (mean >= d->slice && can_borrow(d, q->members, others, cost - common)) {
            v->team |= 1U << i;
            /* 准入仍检查预计用量。组间排序时不再预扣同伴下一段尚未发生的用时。 */
            cost -= (s64)(h * others);
        }
        if (q->ready > others) v->eligible |= 1U << i;
        v->choices[i].cost = cost;
        v->choices[i].quantum = step;
    }
}

/* 只在首个有可派发线程的集合内，比较同类作业的服务差。 */
__noinline int choose(struct ballot *votes)
{
    if (!votes) return -1;
    unsigned options = votes->protected_jobs & votes->eligible;
    if (!options) options = votes->retain & votes->team & votes->eligible;
    if (!options) options = votes->team & votes->eligible;
    if (!options) options = votes->preferred & votes->eligible;
    if (!options) options = votes->eligible;
    s64 low = 0;
    int best = -1;
    for (unsigned j = 0; j < MAX_JOB && j < NJOB; j++) {
        if ((options & (1U << j)) && (best < 0 || votes->choices[j].cost < low)) {
            best = j;
            low = votes->choices[j].cost;
        }
    }
    return best;
}

SEC("struct_ops/dispatch")
void BPF_PROG(dispatch, s32 id, struct task_struct *prev)
{
    unsigned cpu = id;
    struct lab_slot *s = lane(cpu);
    if (!s) return;
    struct ledger *b = ledger();
    if (!b) return;
    int incumbent = -1;
    ns previous = ~0ULL, uninterrupted = 0, delta = 0;
    struct lab_worker *m = 0;
    if (prev && (prev->scx.flags & SCX_TASK_QUEUED)) {
        m = worker(prev);
        if (m) {
            incumbent = group_id(m);
            ns runtime = prev->se.sum_exec_runtime;
            delta = runtime - m->sampled;
            uninterrupted = sample(m, runtime);
        }
    }
    struct ballot votes = {};
    struct offer *offers = votes.choices;
    ns now = bpf_ktime_get_ns();
    unsigned width = 0, busy = 0;
    bpf_spin_lock(&b->lock);
    if (m) {
        unsigned j = (unsigned)incumbent % MAX_JOB;
        struct lab_group *q = &b->jobs[j];
        q->since += now - s->since;
        width = q->ready;
        busy = q->running;
        q->paid += delta;
        advance_worker(&m->service, &q->high, &q->progress, q->ready, delta < BASE ? delta : BASE);
        previous = m->service + q->progress;
    }
    if (incumbent >= 0) s->last_charge = delta;
    s->since = now;
    reserve(&votes, &b->fair, s->rank, incumbent, width == busy);
    rank_jobs(b, s, incumbent, now, &votes);
    ns next = incumbent >= 0 ? b->fair.d[(unsigned)incumbent % MAX_JOB].slice : BASE;
    bpf_spin_unlock(&b->lock);

    /* 观察到的队首可能已由其他核取走。只有在这种情况下才试下一组。 */
    for (unsigned k = 0; k < MAX_JOB && k < NJOB; k++) {
        int winner = choose(&votes);
        if (winner < 0) break;
        unsigned best = (unsigned)winner % MAX_JOB;
        bool keep = prev && best == (unsigned)incumbent;
        if (keep && width == 1) {
            prev->scx.slice = next;
            return;
        }
        ns margin = offers[best % MAX_JOB].quantum;
        ns grace = 0;
        if (keep && busy < width && width < 2 * busy) {
            ns bound = margin * busy;
            if (uninterrupted < bound) grace = bound * (1 + width);
        }
        int result = take_thread(best, cpu, keep ? previous : ~0ULL, margin, grace);
        if (prev && result == PICK_PREV) prev->scx.slice = next;
        if (result) {
            /* 只统计原首选组可运行、实际却跨区派发的补齐决策。 */
            if ((votes.team & (1U << best)) && !(votes.preferred & (1U << best)) &&
                (votes.preferred & votes.eligible))
                s->loans[best % MAX_JOB]++;
            return;
        }
        votes.eligible &= ~(1U << best);
    }
    if (prev && incumbent >= 0) prev->scx.slice = next;
}

SEC(".struct_ops.link")
struct sched_ext_ops os_smp = {
    .init = (void *)init_queues,
    .enable = (void *)enter_job,
    .disable = (void *)leave_job,
    .init_task = (void *)attach_job,
    .select_cpu = (void *)select_cpu,
    .runnable = (void *)runnable,
    .quiescent = (void *)quiescent,
    .enqueue = (void *)enqueue,
    .dispatch = (void *)dispatch,
    .running = (void *)running,
    .stopping = (void *)stopping,
    .flags = SCX_OPS_SWITCH_PARTIAL,
    .name = "osfair",
};
