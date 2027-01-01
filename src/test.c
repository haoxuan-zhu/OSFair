/* 在用户态直接验证调度器的分配规则，独立参照为按需求排序后逐项分配。 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "job.h"
#include "fair.h"

static unsigned long checks;

static void check(struct model *m, unsigned n, unsigned cores)
{
    unsigned order[MAX_JOB], sum = 0, supplied = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned k = i;
        while (k && m->d[order[k - 1]].width > m->d[i].width) {
            order[k] = order[k - 1];
            k--;
        }
        order[k] = i;
        sum += m->d[i].width;
    }
    assert(sum == m->total);
    unsigned budget = sum < cores ? sum : cores;
    double remaining = budget;
    for (unsigned i = 0; i < n; i++) {
        struct demand *d = &m->d[order[i]];
        assert(d->width == m->sorted[i]);
        double ideal = remaining / (n - i);
        if (d->width < ideal) ideal = d->width;
        remaining -= ideal;
        double error = ideal * m->per_cpu - d->units;
        assert(error >= -0.00001 && error <= 0.00001);
        if (!d->width) assert(!d->units);
        ns target = 2800000ULL * d->units;
        unsigned need = d->width * m->per_cpu;
        assert(d->slice == (need > 2 * d->units ? (target / need ?: 1) : 1400000));
        assert(d->window == ((need > d->units && d->width <= cores) ? target / m->per_cpu : 0));
        supplied += d->units;
    }
    assert(supplied == m->units && supplied == m->per_cpu * budget);
    /* 各核首选区间合计必须和最大最小公平分配逐项一致。 */
    unsigned cover[MAX_JOB] = {};
    for (unsigned cpu = 0; cpu < cores; cpu++) {
        struct placement p = intervals(m, cpu, n, cores);
        unsigned home = cpu % n;
        if (cpu / n < p.full && cpu / n < m->d[home].width) {
            cover[home] += m->per_cpu;
            continue;
        }
        unsigned used = 0;
        for (unsigned i = 0; i < n; i++) {
            unsigned span = next_overlap(&p, &m->d[i], m->per_cpu);
            cover[i] += span;
            used += span;
        }
        assert(used <= m->per_cpu);
        if (sum >= cores) assert(used == m->per_cpu);
    }
    for (unsigned i = 0; i < n; i++) assert(cover[i] == m->d[i].units);
    checks++;
}

/* 首个线程续跑期间仍需推进基准，新线程从当前进度起算。 */
static void arrival(void)
{
    ns service = 0, high = 0, progress = 0;
    for (int t = 0; t < 100; t++) advance_worker(&service, &high, &progress, 1, 1000000);
    assert(high == 100000000 && service == high && progress == high);
    ns newcomer = high;
    advance_worker(&service, &high, &progress, 2, 500000);
    assert(service - newcomer == 500000 && progress == 100250000);

    puts("PASS worker service clock");
}

int main(void)
{
    arrival();
    /* 三个线程，参考份额为 1.5 核。预支上限恰为 4.2 ms。 */
    struct model example = {};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 3; j++) demand_change(&example, i, 1, 4, 6, 2800000);
    struct demand *job = &example.d[0];
    assert(job->window == 4200000);
    assert(can_borrow(job, 3, 1, 4199999));
    assert(!can_borrow(job, 3, 1, 4200000));
    assert(!can_borrow(job, 4, 1, 0));
    assert(!can_borrow(job, 3, 0, 0));
    assert(!can_borrow(job, 3, 3, 0));
    puts("PASS team eligibility and service budget");
    srand(1);
    for (unsigned n = 1; n <= MAX_JOB; n++) {
        for (unsigned c = 1; c <= 8; c++) {
            struct model m = {};
            for (unsigned step = 0; step < 32768; step++) {
                unsigned j = rand() % n;
                int change = m.d[j].width && rand() % 2 ? -1 : 1;
                if (!m.d[j].width) {
                    m.d[j].excess = 123;
                    demand_change(&m, j, change, n, c, 2800000);
                    assert(!m.d[j].excess);
                } else
                    demand_change(&m, j, change, n, c, 2800000);
                check(&m, n, c);
            }
            for (unsigned j = 0; j < n; j++)
                while (m.d[j].width) demand_change(&m, j, -1, n, c, 2800000);
            check(&m, n, c);
        }
    }
    printf("%lu demand and placement checks passed\n", checks);
}
