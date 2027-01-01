// SPDX-License-Identifier: GPL-2.0
#pragma once
#ifndef INLINE
#define INLINE static inline
#endif

struct demand {
    unsigned width, units; /* 当前可运行线程数、分得的核时份数 */
    ns slice, window;      /* 普通时间片、全组补齐时允许的预计超前量 */
    long long excess;      /* 已用核时减参考核时 */
};

struct model {
    struct demand d[MAX_JOB];
    unsigned sorted[MAX_JOB];
    unsigned total, per_cpu, units;
};

/* 单个线程就绪时只需把一组等值需求的末项加一。阻塞时将首项减一。 */
INLINE void reorder(struct model *m, unsigned n, unsigned prior, int delta)
{
    unsigned pos = 0;
    for (unsigned i = 0; i < MAX_JOB && i < n; i++) pos += m->sorted[i] < prior + (delta > 0);
    m->sorted[(pos - (delta > 0)) % MAX_JOB] += delta;
}

/* 最大最小公平。先满足并行度不足的作业，余下的作业平分剩余处理器。
 * 每核拆成与仍需分配的作业数相同的份数，所有参考份额均为整数。 */
INLINE void demand_change(struct model *m, unsigned j, int delta, unsigned n, unsigned cpus, ns base)
{
    struct demand *d = &m->d[j % MAX_JOB];
    reorder(m, n, d->width, delta);
    if (!d->width) d->excess = 0;
    d->width += delta;
    m->total += delta;
    unsigned available = cpus, shares = n;
    for (unsigned i = 0; i < MAX_JOB && i < n; i++) {
        unsigned width = m->sorted[i];
        if (width * shares >= available) break;
        available -= width;
        shares--;
    }
    /* 全部作业都能同时运行时，各按所需的并行度分配。 */
    if (!shares) {
        shares = 1;
        available = cpus;
    }
    m->per_cpu = shares;
    m->units = shares * (m->total < cpus ? m->total : cpus);
    for (unsigned i = 0; i < MAX_JOB && i < n; i++) {
        struct demand *q = &m->d[i];
        unsigned wanted = q->width * shares;
        q->units = wanted < available ? wanted : available;
        /* 仅就绪集合变化时重算，两次派发间沿用同一份配额。 */
        q->slice = wanted > 2 * q->units ? (base * q->units / wanted ?: 1) : base / 2;
        q->window = (wanted > q->units && q->width <= cpus) ? base * q->units / shares : 0;
    }
}

INLINE ns ideal(const struct model *m, unsigned job, ns total)
{
    return m->units ? total * m->d[job % MAX_JOB].units / m->units : 0;
}

/* 每个作业先在轮到自己的核上占用整数份。把不足一核的剩余份额
 * 连成数轴，可借用的核从中各取一个单位长度，区间会有交叠。 */
struct placement {
    unsigned left, right, full, cursor;
};

INLINE struct placement intervals(const struct model *m, unsigned cpu, unsigned n, unsigned capacity)
{
    unsigned full = capacity / n;
    unsigned row = cpu / n, column = cpu % n;
    unsigned slot = cpu;
    for (unsigned i = 0; i < MAX_JOB && i < n; i++) {
        unsigned before = row + (i < column);
        if (before > full) before = full;
        slot -= before < m->d[i].width ? before : m->d[i].width;
    }
    return (struct placement){slot * m->per_cpu, (slot + 1) * m->per_cpu, full, 0};
}

INLINE unsigned next_overlap(struct placement *p, const struct demand *d, unsigned per_cpu)
{
    unsigned fixed = d->width < p->full ? d->width : p->full;
    unsigned left = p->cursor > p->left ? p->cursor : p->left;
    p->cursor += d->units - fixed * per_cpu;
    unsigned right = p->cursor < p->right ? p->cursor : p->right;
    return right > left ? right - left : 0;
}

/* 续跑也必须推进组内基准。每次只计上一次采样以来的增量。 */
INLINE void advance_worker(ns *service, ns *high, ns *progress, unsigned width, ns charge)
{
    *service += charge;
    if (*service > *high) *high = *service;
    if (width) *progress += charge / width;
}

/* 全组已经就绪，有成员在运行且能同时放下。以一个基础片内的
 * 参考核时作为预计超前量的准入界限，实际用量照常计费。 */
INLINE int can_borrow(const struct demand *d, unsigned members, unsigned running, long long predicted)
{
    return d->window && running && running < d->width && d->width == members &&
           predicted < (long long)d->window;
}
