// SPDX-License-Identifier: GPL-2.0
#pragma once
enum { MAX_JOB = 8 };
typedef unsigned long long ns;
struct config {
    unsigned cpus, jobs;
    ns slice;
};

struct lab_slot {
    ns since, last_charge;
    unsigned rank, owner;
    unsigned char preemptible, wake;
    ns runtime[MAX_JOB], switches[MAX_JOB], loans[MAX_JOB];
};
struct counters {
    ns wake, preempt, long_slice, short_slice;
};
