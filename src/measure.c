// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "job.h"
#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

static struct job {
    char **argv;
    int pid, migrations;
    ns end;
    struct rusage usage;
} jobs[MAX_JOB];
static int n, cores, policy;
static struct rusage *initial;
enum { LINUX_DEFAULT, CGROUP, CUSTOM };
static struct config cfg;
static cpu_set_t *mask;
static size_t mask_size;
static unsigned *ids;

/* 读取完整的进程 CPU 亲和性集合。内核要求的位图可能比当前在线 CPU 数大。 */
static void select_cpus(const char *request)
{
    long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count <= 0) errx(1, "no CPU topology");
    for (;;) {
        mask_size = CPU_ALLOC_SIZE(count);
        mask = CPU_ALLOC(count);
        if (!mask) err(1, "CPU_ALLOC");
        if (!sched_getaffinity(0, mask_size, mask)) break;
        if (errno != EINVAL) err(1, "sched_getaffinity");
        CPU_FREE(mask);
        count *= 2;
    }
    int available = CPU_COUNT_S(mask_size, mask);
    cores = !strcmp(request, "auto") ? available : atoi(request);
    if (cores < 1 || cores > available) errx(2, "invalid CPU count");
    ids = calloc(cores, sizeof(*ids));
    if (!ids) err(1, "CPU list");
    unsigned used = 0;
    for (size_t c = 0; c < mask_size * 8; c++) {
        if (!CPU_ISSET_S(c, mask_size, mask)) continue;
        if (used < (unsigned)cores)
            ids[used++] = c;
        else
            CPU_CLR_S(c, mask_size, mask);
    }
}

static ns linux_slice(void)
{
    /* 对普通调度实体，sched_getattr 返回当前任务的公平调度时间片。 */
    struct {
        unsigned size, policy;
        ns flags;
        int nice;
        unsigned priority;
        ns runtime, deadline, period;
    } attr = {};
    if (syscall(SYS_sched_getattr, 0, &attr, sizeof attr, 0) < 0) err(1, "sched_getattr");
    if (!attr.runtime) errx(1, "no fair scheduling slice");
    return attr.runtime;
}

static void configure(const char *request, const char *mode)
{
    select_cpus(request);
    cfg.cpus = cores;
    cfg.jobs = n;
    if (!strcmp(mode, "fair"))
        policy = LINUX_DEFAULT;
    else if (!strcmp(mode, "nativecg"))
        policy = CGROUP;
    else if (!strcmp(mode, "osfair")) {
        policy = CUSTOM;
        cfg.slice = linux_slice();
    } else
        errx(2, "unknown scheduler");
}

static const char *root, *output;

static ns now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

static void launch(int id, int gate, int ready)
{
    if (sched_setaffinity(0, mask_size, mask)) err(1, "affinity");
    cpu_set_t *allowed = malloc(mask_size);
    if (!allowed || sched_getaffinity(0, mask_size, allowed) || !CPU_EQUAL_S(mask_size, allowed, mask))
        errx(1, "CPU mask mismatch");
    free(allowed);
    if (setgroups(0, NULL) || setgid(atoi(getenv("SUDO_GID"))) || setuid(atoi(getenv("SUDO_UID"))))
        err(1, "drop privileges");
    if (prctl(PR_SET_PDEATHSIG, SIGTERM)) err(1, "pdeathsig");
    char path[512], c;
    snprintf(path, sizeof path, "%s/%d/cgroup.procs", root, policy == CGROUP ? id : 0);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || dprintf(fd, "%d\n", getpid()) < 0) err(1, "join group");
    close(fd);
    snprintf(path, sizeof path, "%s.%d.log", output, id);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) err(1, "log");
    close(fd);
    if (write(ready, "!", 1) != 1 || read(gate, &c, 1) != 1) _exit(2);
    /* 放行后再读计时起点，排除亲和性配置、身份切换及栅栏等待。 */
    if (getrusage(RUSAGE_SELF, &initial[id])) err(1, "getrusage");
    execv(jobs[id].argv[0], jobs[id].argv);
    err(1, "exec");
}

static struct bpf_object *obj;
static struct bpf_link *scheduler;

static struct bpf_map *map(const char *name)
{
    struct bpf_map *m = bpf_object__find_map_by_name(obj, name);
    if (!m) errx(1, "missing map %s", name);
    return m;
}

static void enable(void)
{
    obj = bpf_object__open_file("sched.bpf.o", NULL);
    if (!obj || bpf_map__set_max_entries(map("cpus"), cores) ||
        bpf_map__set_initial_value(map(".rodata"), &cfg, sizeof cfg) || bpf_object__load(obj))
        err(1, "load");
    int lanes = bpf_map__fd(map("cpus"));
    for (int i = 0; i < cores; i++) {
        struct lab_slot s = {.rank = i};
        if (bpf_map_update_elem(lanes, &ids[i], &s, BPF_NOEXIST)) err(1, "register CPU");
    }
    /* 加载时只登记等待统一放行的作业根进程。 */
    for (int i = 0; i < n; i++) {
        int pid = jobs[i].pid;
        if (bpf_map_update_elem(bpf_map__fd(map("members")), &pid, &i, BPF_NOEXIST)) err(1, "register");
    }
    scheduler = bpf_map__attach_struct_ops(map("os_smp"));
    if (!scheduler) err(1, "attach");
    for (int i = 0; i < n; i++)
        if (sched_setscheduler(jobs[i].pid, SCHED_EXT, &(struct sched_param){0}) ||
            sched_getscheduler(jobs[i].pid) != SCHED_EXT)
            err(1, "SCHED_EXT");
}

static double ms(struct timeval t)
{
    return 1000.0 * t.tv_sec + t.tv_usec / 1000.0;
}

int main(int argc, char **argv)
{
    if (argc < 6 || !getenv("SUDO_UID") || !getenv("SUDO_GID"))
        errx(2, "measure CORES POLICY CGROUP LOG CMD... [:: CMD...]");
    root = argv[3];
    output = argv[4];
    jobs[n++].argv = argv + 5;
    for (int i = 5; i < argc; i++)
        if (!strcmp(argv[i], "::")) {
            if (n == MAX_JOB || i + 1 == argc || jobs[n - 1].argv == argv + i)
                errx(2, "invalid job list");
            argv[i] = NULL;
            jobs[n++].argv = argv + i + 1;
        }
    configure(argv[1], argv[2]);
    initial =
        mmap(NULL, n * sizeof(*initial), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (initial == MAP_FAILED) err(1, "rusage");
    int gate[2], ready[2];
    if (pipe2(gate, O_CLOEXEC) || pipe2(ready, O_CLOEXEC)) err(1, "pipe");
    for (int i = 0; i < n; i++) {
        int pid = fork();
        if (pid < 0) err(1, "fork");
        if (!pid) {
            close(gate[1]);
            close(ready[0]);
            launch(i, gate[0], ready[1]);
        }
        jobs[i].pid = pid;
    }
    close(gate[0]);
    close(ready[1]);
    char c;
    for (int i = 0; i < n; i++)
        if (read(ready[0], &c, 1) != 1) errx(1, "not ready");
    if (policy == CUSTOM) enable();
    struct perf_event_attr attr = {.type = PERF_TYPE_SOFTWARE,
                                   .size = sizeof attr,
                                   .config = PERF_COUNT_SW_CPU_MIGRATIONS,
                                   .inherit = 1,
                                   .disabled = 1,
                                   .enable_on_exec = 1};
    for (int i = 0; i < n; i++) {
        jobs[i].migrations =
            syscall(SYS_perf_event_open, &attr, jobs[i].pid, -1, -1, PERF_FLAG_FD_CLOEXEC);
        if (jobs[i].migrations < 0) err(1, "perf migrations");
    }
    ns start = now();
    char tokens[MAX_JOB] = {0};
    if (write(gate[1], tokens, n) != n) err(1, "release");
    close(gate[1]);
    for (int k = 0; k < n; k++) {
        int status = 0;
        struct rusage u;
        int pid = wait4(-1, &status, 0, &u);
        ns end = now();
        if (pid < 0 || status) errx(1, "failed PID %d, status %d", pid, status);
        for (int i = 0; i < n; i++)
            if (jobs[i].pid == pid) {
                jobs[i].end = end;
                jobs[i].usage = u;
            }
    }
    bpf_link__destroy(scheduler);
    if (obj) {
        ns count;
        int key = 0;
        if (bpf_map_lookup_elem(bpf_map__fd(map("unassigned")), &key, &count)) err(1, "unassigned");
        if (count) errx(1, "%llu runnable tasks without a job", count);
    }
    struct lab_slot *slots = calloc(cores, sizeof(*slots));
    if (!slots) err(1, "CPU usage");
    if (obj) {
        int lanes = bpf_map__fd(map("cpus"));
        for (int c = 0; c < cores; c++)
            if (bpf_map_lookup_elem(lanes, &ids[c], &slots[c])) err(1, "CPU totals");
    }
    printf("id\tpid\twall_ms\tuser_ms\tsys_ms\tvoluntary\tinvoluntary\tmigrations");
    for (int c = 0; c < cores; c++) printf("\tcpu%u_ms\truns%u", ids[c], ids[c]);
    puts("\twake\tpreempt\tlong_slice\tshort_slice\tloans\tbase_ns\tsetup_cpu_ms");
    for (int i = 0; i < n; i++) {
        struct job *j = &jobs[i];
        struct counters s = {0};
        ns moves;
        if (read(j->migrations, &moves, sizeof moves) != sizeof moves) err(1, "migrations");
        if (obj && bpf_map_lookup_elem(bpf_map__fd(map("totals")), &i, &s)) err(1, "stats");
        struct rusage u = j->usage, b = initial[i];
        printf("%d\t%d\t%.6f\t%.3f\t%.3f\t%ld\t%ld\t%llu", i, j->pid, (j->end - start) / 1e6,
               ms(u.ru_utime) - ms(b.ru_utime), ms(u.ru_stime) - ms(b.ru_stime),
               u.ru_nvcsw - b.ru_nvcsw, u.ru_nivcsw - b.ru_nivcsw, moves);
        ns loans = 0;
        for (int c = 0; c < cores; c++) {
            loans += slots[c].loans[i];
            printf("\t%.6f\t%llu", slots[c].runtime[i] / 1e6, slots[c].switches[i]);
        }
        printf("\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%.3f\n", s.wake, s.preempt, s.long_slice,
               s.short_slice, loans, cfg.slice, ms(b.ru_utime) + ms(b.ru_stime));
    }
    bpf_object__close(obj);
    munmap(initial, n * sizeof(*initial));
    free(slots);
    free(ids);
    CPU_FREE(mask);
}
