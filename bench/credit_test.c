// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <stdlib.h>
#include <limits.h>
#include "job.h"
#include "fair.h"
typedef long long s64;
struct bpf_spin_lock { unsigned value; };
static unsigned NJOB, NCPU;
#define BASE 2800000ULL
#include "ballot.h"

/* Jobs B, C and D share a common lead. A has no spare parallelism.
 * All slots except the one under consideration are occupied. */
static void common_lead(void)
{
    NJOB = 4;
    NCPU = 8;
    struct ledger b = {0};
    struct lab_slot lane = {.rank = 0, .last_charge = 1000000};
    for (unsigned i = 0; i < NJOB; i++) {
        unsigned width = i ? 4 : 2;
        for (unsigned k = 0; k < width; k++) demand_change(&b.fair, i, 1, NJOB, NCPU, BASE);
        b.jobs[i].ready = b.jobs[i].members = width;
        b.jobs[i].running = i ? 2 : 1;
    }
    for (int shift = 0; shift <= 8; shift += 8) {
        b.fair.d[0].excess = -(6LL + 3LL * shift) * 1000000;
        for (unsigned i = 1; i < NJOB; i++)
            b.fair.d[i].excess = (shift + 2LL * (i-1)) * 1000000;
        struct ledger before = b;
        struct ballot v = {0};
        reserve(&v, &b.fair, lane.rank, -1, false);
        rank_jobs(&b, &lane, -1, 0, &v);
        assert(v.team == 0xE && v.protected_jobs == 1);
        assert(choose(&v) == 0);
        assert(!memcmp(&b, &before, sizeof b));
        /* Existing credit is still visible to the ordering step. */
        assert(v.choices[1].cost == (shift - 2LL) * 1000000);
    }
}

int main(void)
{
    common_lead();
    unsigned tests = 0, adjusted = 0, protected = 0;
    srand(124);
    for (NCPU=1; NCPU<=8; NCPU++) for (NJOB=1; NJOB<=8; NJOB++)
        for (int k=0;k<4096;k++) {
            struct ledger b={0};
            struct lab_slot lane={.rank=rand()%NCPU,.last_charge=1+rand()%BASE};
            struct ballot v={0};
            unsigned occupied=0, eligible=0, count=0, mask=0;
            s64 total=0, common=LLONG_MAX, used[MAX_JOB]={};
            int prev=-1;
            for(unsigned i=0;i<NJOB;i++) {
                struct lab_group *q=&b.jobs[i];
                unsigned width=rand()%10;
                for(unsigned j=0;j<width;j++) demand_change(&b.fair,i,1,NJOB,NCPU,BASE);
                q->ready=q->members=width;
                q->running=rand()%(width+1);
                if (q->running>NCPU-occupied) q->running=NCPU-occupied;
                occupied+=q->running;
                if (q->running && rand()%2) prev=i;
                q->paid=rand()%10000000;
                q->mark=rand()%10000000;
                q->since=100000000ULL*q->running;
                used[i]=(s64)q->paid-q->mark;
                total+=used[i];
                b.fair.d[i].excess=rand()%20000000-7000000;
            }
            for(unsigned i=0;i<NJOB;i++) {
                struct demand *d=&b.fair.d[i];
                if (!d->window) continue;
                s64 z=d->excess+used[i]-total*d->units/b.fair.units;
                if(z<common) common=z;
                count++;
            }
            if(count<2 || common<0) common=0;
            adjusted+=common>0;
            ns h=lane.last_charge;
            unsigned K=b.fair.total<NCPU?b.fair.total:NCPU;
            unsigned expected=0;
            for (unsigned i=0;i<NJOB;i++) {
                struct demand *d=&b.fair.d[i];
                unsigned running=b.jobs[i].running-(prev==(int)i);
                if (d->width>running) eligible|=1U<<i;
                if (d->width && d->units==d->width*b.fair.per_cpu &&
                    (prev==(int)i || (lane.rank%NJOB==i && lane.rank/NJOB<NCPU/NJOB &&
                                     lane.rank/NJOB<d->width))) mask|=1U<<i;
                if (!d->window || !running || running>=d->width) continue;
                s64 cost=d->excess+used[i]+(s64)h*running-
                    ((s64)h*K+total)*d->units/b.fair.units;
                if (cost-common < (s64)d->window) expected|=1U<<i;
            }
            struct ledger before=b;
            reserve(&v,&b.fair,lane.rank,prev,false);
            rank_jobs(&b,&lane,prev,100000000,&v);
            assert(!memcmp(&b,&before,sizeof b));
            assert(v.protected_jobs==mask && v.eligible==eligible && v.team==expected);
            int best=choose(&v);
            if (mask & eligible) {
                assert(best >= 0 && (mask & (1U << best)));
                protected++;
            }
            tests++;
        }
    printf("PASS %u ballots, %u common adjustments, %u protected choices\n",tests,adjusted,protected);
}
