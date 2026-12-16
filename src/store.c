/***
  This file is part of systemd.

  Copyright (C) 2009-2013 Intel Corporation

  Authors:
    Auke Kok <auke-jan.h.kok@intel.com>

  systemd is free software; you can redistribute it and/or modify it
  under the terms of the GNU Lesser General Public License as published by
  the Free Software Foundation; either version 2.1 of the License, or
  (at your option) any later version.

  systemd is distributed in the hope that it will be useful, but
  WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public License
  along with systemd; If not, see <http://www.gnu.org/licenses/>.
 ***/

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "alloc-util.h"
#include "bootchart.h"
#include "def.h"
#include "dirent-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "formats-util.h"
#include "log.h"
#include "parse-util.h"
#include "stdio-util.h"
#include "store.h"
#include "string-util.h"
#include "strxcpyx.h"
#include "time-util.h"

/*
 * Alloc a static 4k buffer for stdio - primarily used to increase
 * PSS buffering from the default 1k stdin buffer to reduce
 * read() overhead.
 */
static char smaps_buf[4096];

double gettime_ns(void) {
        struct timespec n;

        clock_gettime(clock_boottime_or_monotonic(), &n);

        return (n.tv_sec + (n.tv_nsec / (double) NSEC_PER_SEC));
}

static char *bufgetline(char *buf) {
        char *c;

        if (!buf)
                return NULL;

        c = strchr(buf, '\n');
        if (c)
                c++;

        return c;
}

/* Descriptors kept from one sample to the next. A process's own schedstat, and its smaps with -p,
 * are needed: the sampler keeps them as it always has, and a kept schedstat that fails with ESRCH
 * says its pid is another process's now, as the start in its stat does for one opened later. Only
 * once an open finds the limit reached with nothing cached does the sampler keep one fewer, from
 * then on, and read and close the ones beyond, so that a limit below one per process still lets
 * every process be read. Its comm, io, cgroup and its threads' schedstat are a cache that makes a sample cheaper, and may never cost a needed
 * open: it grows only while it leaves room below the limit for the needed ones and 128 more, and
 * an open that finds no descriptor closes the whole cache and halves how large it may grow. */
static unsigned n_needed, max_needed = UINT_MAX, n_cached, max_cached, fd_limit;
static struct ps_struct *kept_ps_first;

static void kept_init(struct ps_struct *ps_first) {
        struct rlimit rl;

        if (kept_ps_first)
                return;
        kept_ps_first = ps_first;
        if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
                return;
        fd_limit = MIN(rl.rlim_cur, (rlim_t) UINT_MAX);
        max_cached = fd_limit;
}

static bool needed_has_room(void) {
        return n_needed < max_needed;
}

static bool cache_has_room(void) {
        return n_cached < max_cached && n_needed + n_cached + 128 < fd_limit;
}

static int cached_close(int fd) {
        if (fd >= 0) {
                close(fd);
                n_cached--;
        }
        return -1;
}

static int needed_close(int fd) {
        if (fd >= 0) {
                close(fd);
                n_needed--;
        }
        return -1;
}

static FILE *needed_fclose(FILE *f) {
        if (f) {
                fclose(f);
                n_needed--;
        }
        return NULL;
}

static void cache_close_all(void) {
        struct ps_struct *ps;
        size_t i;

        for (ps = kept_ps_first->next_ps; ps; ps = ps->next_ps) {
                ps->comm = cached_close(ps->comm);
                ps->io = cached_close(ps->io);
                ps->cgroup_fd = cached_close(ps->cgroup_fd);
                for (i = 0; i < ps->n_threads; i++)
                        ps->threads[i].schedstat = cached_close(ps->threads[i].schedstat);
        }
}

/* the needed files past max_needed, the last ones kept, are closed: their processes are read and
 * closed from now on. Returns how many it closed. */
static unsigned needed_close_beyond(void) {
        struct ps_struct *ps;
        unsigned n = 0, before = n_needed;

        for (ps = kept_ps_first->next_ps; ps; ps = ps->next_ps) {
                if (ps->schedstat >= 0 && ++n > max_needed)
                        ps->schedstat = needed_close(ps->schedstat);
                if (ps->smaps && ++n > max_needed)
                        ps->smaps = needed_fclose(ps->smaps);
        }
        return before - n_needed;
}

/* openat, and when the sampler is out of descriptors, again once the cache has let go of its own,
 * or, with nothing cached, once one needed file fewer is kept */
static int open_needed(int dirfd, const char *path, int flags) {
        for (;;) {
                int fd = openat(dirfd, path, flags|O_CLOEXEC);

                if (fd >= 0 || (errno != EMFILE && errno != ENFILE))
                        return fd;
                if (n_cached > 0) {
                        max_cached = n_cached / 2;
                        cache_close_all();
                } else {
                        if (n_needed > 0)
                                max_needed = n_needed - 1;
                        if (needed_close_beyond() == 0)
                                return fd;
                }
        }
}

/* Reads PATH under DIRFD into BUF, NUL-terminated, and returns its length. The file is opened once
 * and kept in *FD while the cache has room, then read again with pread, since opening and closing
 * a file of /proc cost more than reading it; without room it is opened and closed as before. A
 * kept file whose task has gone (ESRCH) is opened again once: a thread that exited leaves its TID
 * to a new one. Other errors, as reading another user's io, are checked on each read and stay. */
static ssize_t cached_read(int dirfd, const char *path, int *fd, char *buf, size_t size) {
        _cleanup_close_ int once = -1;
        bool reopened = false;
        ssize_t n;

        for (;;) {
                int f = *fd;

                if (f < 0) {
                        f = open_needed(dirfd, path, O_RDONLY);
                        if (f < 0)
                                return -errno;
                        if (cache_has_room()) {
                                *fd = f;
                                n_cached++;
                        } else {
                                once = f;
                                reopened = true;
                        }
                }

                n = pread(f, buf, size - 1, 0);
                if (n >= 0)
                        break;
                if (reopened || errno != ESRCH)
                        return -errno;
                *fd = cached_close(*fd);
                reopened = true;
        }

        buf[n] = '\0';
        return n;
}

/* Reads the file NAME in the process's directory, NUL-terminated, and returns its length. */
static ssize_t pid_read(int procfd, int pid, const char *name, char *buf, size_t size) {
        char path[64];
        _cleanup_close_ int fd = -1;
        ssize_t n;

        xsprintf(path, "%d/%s", pid, name);
        fd = open_needed(procfd, path, O_RDONLY);
        if (fd < 0)
                return -errno;

        n = read(fd, buf, size - 1);
        if (n < 0)
                return -errno;

        buf[n] = '\0';
        return n;
}

/* The process's parent and its start, in clock ticks since boot, from its stat, after the comm in
 * parentheses, which can hold spaces and parentheses of its own, so after the last ')'. Returns
 * how many it read: a --proc fixture's stat may end before the start. */
static int pid_read_stat(int procfd, int pid, int *ppid, unsigned long long *start) {
        char buf[1024], *m;

        if (pid_read(procfd, pid, "stat", buf, sizeof(buf)) <= 0)
                return 0;
        m = strrchr(buf, ')');
        return m ? sscanf(m + 1, " %*c %i %*s %*s %*s %*s %*s %*s %*s %*s %*s"
                          " %*s %*s %*s %*s %*s %*s %*s %*s %llu", ppid, start) : 0;
}

/* The process listed under the record's pid started when the record's did, or its stat does not
 * say otherwise. */
static bool pid_same_start(int procfd, struct ps_struct *ps) {
        unsigned long long start = ps->start;
        int ppid;

        (void) pid_read_stat(procfd, ps->pid, &ppid, &start);
        return start == ps->start;
}

/* The process's cgroup: systemd's own "name=systemd" hierarchy's path on a v1 or hybrid
 * hierarchy, and otherwise the cgroup v2 path, from the "0::" line of /proc/PID/cgroup.
 * Until systemd mounts its hierarchy the kernel lists neither line, and every process is still
 * in that hierarchy's root. A kernel thread first read then may never run again to be read
 * again, so the root is "/" here too: otherwise one boot's kernel threads land under "/" and
 * another's under no unit, by when the sampler first saw them. */
static char *pid_cgroup(int procfd, struct ps_struct *ps) {
        char buf[4096], name[64];
        char *line, *path = NULL, *deleted;

        xsprintf(name, "%d/cgroup", ps->pid);
        if (cached_read(procfd, name, &ps->cgroup_fd, buf, sizeof(buf)) < 0)
                return NULL;

        for (line = buf; line && *line; line = bufgetline(line)) {
                char *p = strstr(line, ":name=systemd:");

                if (p && p < strchrnul(line, '\n')) {
                        path = p + strlen(":name=systemd:");
                        break;
                }

                if (startswith(line, "0::"))
                        path = line + 3;
        }

        if (!path)
                return strdup("/");

        path[strcspn(path, "\n")] = '\0';

        /* the kernel marks a cgroup removed since, which is the unit that ran all the same */
        deleted = endswith(path, " (deleted)");
        if (deleted)
                *deleted = '\0';

        return strdup(path);
}

/* Reads what names the process: its comm, its command line with --cmdline, and its cgroup with
 * --control-group. All three change while a process lives, and in a boot they change early:
 * systemd's executor is exec'd through a file descriptor, so the kernel names it after the
 * descriptor ("9") until it execs the service, and the service's cgroup is the init.scope it
 * was forked in until it moves itself into its unit's. So they are read again on every sample
 * in which the process ran, which is when an exec or a move can have happened. */
static void pid_read_identity(int procfd, struct ps_struct *ps) {
        char comm[64], name[64];

        xsprintf(name, "%d/comm", ps->pid);
        if (cached_read(procfd, name, &ps->comm, comm, sizeof(comm)) > 0)
                strscpy(ps->name, sizeof(ps->name), truncate_nl(comm));

        /* A comm of digits is the descriptor an fexecve ran ("/dev/fd/9"), and an executor
         * that exits before the next sample keeps it. Its exe link names the binary it was. */
        if (ps->name[0] && ps->name[strspn(ps->name, "0123456789")] == '\0') {
                char path[64], exe[PATH_MAX];
                ssize_t n;

                xsprintf(path, "%d/exe", ps->pid);
                n = readlinkat(procfd, path, exe, sizeof(exe) - 1);
                if (n > 0) {
                        exe[n] = '\0';
                        strscpy(ps->name, sizeof(ps->name), basename(exe));
                }
        }

        /* its arguments, each ended by a NUL; a kernel thread has none and keeps its comm */
        if (arg_show_cmdline) {
                char cmdline[sizeof(ps->name)];
                ssize_t n = pid_read(procfd, ps->pid, "cmdline", cmdline, sizeof(cmdline));

                if (n > 0) {
                        for (ssize_t i = 0; i < n; i++)
                                if (cmdline[i] == '\0')
                                        cmdline[i] = ' ';
                        strscpy(ps->name, sizeof(ps->name), cmdline);
                }
        }

        if (arg_show_cgroup) {
                char *cgroup = pid_cgroup(procfd, ps);

                if (cgroup) {
                        free(ps->cgroup);
                        ps->cgroup = cgroup;
                }
        }
}

/* The process's read_bytes and write_bytes from /proc/PID/io; the sample keeps the last values
 * when it cannot be read. A process whose io does not exist is not asked again: on a kernel
 * without CONFIG_TASK_IO_ACCOUNTING none does. Nor is one already running when the chart began
 * whose io is first read after its first sample: what it read and wrote before the chart cannot
 * be told from what it did in it, so it is unknown, never counted from 0 (#101). */
static void pid_read_io(int procfd, struct ps_struct *ps, struct ps_sched_struct *sample) {
        char buf[512], name[64];
        char *line;
        ssize_t n;

        if (ps->no_io)
                return;

        xsprintf(name, "%d/io", ps->pid);
        n = cached_read(procfd, name, &ps->io, buf, sizeof(buf));
        ps->no_io = n == -ENOENT;
        if (n <= 0)
                return;
        if (!ps->io_read && !ps->born_in_chart && sample->prev != ps->first) {
                ps->no_io = true;
                return;
        }
        ps->io_read = true;

        for (line = buf; line && *line; line = bufgetline(line)) {
                const char *v;

                if ((v = startswith(line, "read_bytes: ")))
                        sample->read_bytes = strtoull(v, NULL, 10);
                else if ((v = startswith(line, "write_bytes: ")))
                        sample->write_bytes = strtoull(v, NULL, 10);
        }
}

const char *ps_unit(const struct ps_struct *ps) {
        const char *p, *slash;

        if (!ps->cgroup)
                return NULL;

        /* The slices above a unit say where it was placed, not what it is:
         * /system.slice/systemd-journald.service is systemd-journald.service, and
         * /user.slice/user-0.slice/user@0.service/init.scope is user@0.service/init.scope. */
        p = ps->cgroup;
        while (*p == '/')
                p++;
        while ((slash = strchr(p, '/'))) {
                if (slash - p < 6 || strncmp(slash - 6, ".slice", 6) != 0)
                        break;
                p = slash + 1;
        }

        return *p ? p : ps->cgroup;
}

void ps_close_files(struct ps_struct *ps) {
        size_t i;

        ps->schedstat = needed_close(ps->schedstat);
        ps->comm = cached_close(ps->comm);
        ps->io = cached_close(ps->io);
        ps->cgroup_fd = cached_close(ps->cgroup_fd);
        for (i = 0; i < ps->n_threads; i++)
                cached_close(ps->threads[i].schedstat);
        ps->threads = mfree(ps->threads);
        ps->n_threads = ps->n_threads_allocated = 0;
        ps->smaps = needed_fclose(ps->smaps);
}

/* A task's run and wait time, in ns, from its schedstat: the first two of its numbers. A text
 * that does not start with two numbers is no reading. */
static bool schedstat_parse(const char *buf, long long *rt, long long *wt) {
        return sscanf(buf, "%lld %lld", rt, wt) == 2;
}

/* Reads the schedstat of the process's thread TID, opened once and kept, into its record. A read
 * that fails keeps the values last read. */
static int thread_read_schedstat(int taskfd, struct ps_struct *ps, int tid) {
        struct ps_thread *t = NULL;
        char name[64], buf[256];
        long long rt, wt;
        size_t i;

        for (i = 0; i < ps->n_threads; i++)
                if (ps->threads[i].tid == tid) {
                        t = &ps->threads[i];
                        break;
                }

        if (!t) {
                if (!GREEDY_REALLOC(ps->threads, ps->n_threads_allocated, ps->n_threads + 1))
                        return -ENOMEM;
                t = &ps->threads[ps->n_threads++];
                *t = (struct ps_thread) { .tid = tid, .schedstat = -1 };
        }

        t->seen = true;
        xsprintf(name, "%d/schedstat", tid);
        if (cached_read(taskfd, name, &t->schedstat, buf, sizeof(buf)) <= 0 ||
            !schedstat_parse(buf, &rt, &wt))
                return 0;

        /* A thread's counters only grow: lower ones are a new thread's, which took the TID of
         * one that exited since the last sample. */
        if (rt < t->runtime || wt < t->waittime) {
                ps->exited_runtime += t->runtime;
                ps->exited_waittime += t->waittime;
        }
        t->runtime = rt;
        t->waittime = wt;
        return 0;
}

/* Adds the process's threads to SAMPLE: each live one as last read, and what the exited ones had
 * run. Each thread gone since the last sample has its schedstat closed and joins the exited. */
static void threads_add(struct ps_struct *ps, struct ps_sched_struct *sample) {
        size_t i, n = 0;

        for (i = 0; i < ps->n_threads; i++) {
                struct ps_thread *t = &ps->threads[i];

                if (!t->seen) {
                        ps->exited_runtime += t->runtime;
                        ps->exited_waittime += t->waittime;
                        cached_close(t->schedstat);
                        continue;
                }
                t->seen = false;
                sample->runtime += t->runtime;
                sample->waittime += t->waittime;
                ps->threads[n++] = *t;
        }
        ps->n_threads = n;
        sample->runtime += ps->exited_runtime;
        sample->waittime += ps->exited_waittime;
}

/* The sample a process's amounts count from. One that started while the chart ran did all it
 * did in the chart, counted from the zero sample it starts with. One already running when the
 * chart began brings counters from before it, as a boot's kworker brings its CPU from before
 * PID 1: its amounts count from the first sample that read them, as its bars are drawn. */
static const struct ps_sched_struct *ps_counted_from(const struct ps_struct *ps) {
        return ps->born_in_chart || !ps->first->next ? ps->first : ps->first->next;
}

/* A process one of whose threads execs takes that thread's counters for its main one's, which go,
 * so it can count less than when the chart first read it; it then did nothing the chart can tell,
 * not less than nothing. */
static double since(double last, double from) {
        return last > from ? last - from : 0;
}

double ps_cpu_ns(const struct ps_struct *ps) {
        return since(ps->last->runtime, ps_counted_from(ps)->runtime);
}

double ps_wait_ns(const struct ps_struct *ps) {
        return since(ps->last->waittime, ps_counted_from(ps)->waittime);
}

uint64_t ps_read_bytes(const struct ps_struct *ps) {
        uint64_t last = ps->last->read_bytes, from = ps_counted_from(ps)->read_bytes;

        return last > from ? last - from : 0;
}

uint64_t ps_write_bytes(const struct ps_struct *ps) {
        uint64_t last = ps->last->write_bytes, from = ps_counted_from(ps)->write_bytes;

        return last > from ? last - from : 0;
}

static void garbage_collect_dead_processes(struct ps_struct *ps_first) {
        struct ps_struct *ps;
        struct ps_struct *ps_next;

        ps = ps_first;
        while ((ps_next = ps->next_running)) {
                if (!ps_next->still_running) {
                        ps_close_files(ps_next);

                        ps->next_running = ps_next->next_running;
                } else {
                        ps = ps_next;
                }
                /* this resets the flag for both running and dead processes*/
                ps_next->still_running = false;
        }
}


static const char *const pressure_files[_PRESSURE_MAX] = {
        [PRESSURE_CPU] = "pressure/cpu",
        [PRESSURE_IO] = "pressure/io",
        [PRESSURE_MEMORY] = "pressure/memory",
};

/* The stall totals in /proc/pressure: microseconds in which some task, or every task ("full"),
 * waited for the resource. A kernel without CONFIG_PSI, or booted with psi=0, has none and the
 * totals stay zero. */
static void read_pressure(int procfd, struct list_sample_data *sampledata) {
        static int fds[_PRESSURE_MAX] = { -1, -1, -1 };
        int i;

        for (i = 0; i < _PRESSURE_MAX; i++) {
                char buf[256];
                char *line;
                ssize_t n;

                if (fds[i] < 0) {
                        fds[i] = openat(procfd, pressure_files[i], O_RDONLY|O_CLOEXEC);
                        if (fds[i] < 0)
                                continue;
                }

                n = pread(fds[i], buf, sizeof(buf) - 1, 0);
                if (n <= 0)
                        continue;
                buf[n] = '\0';

                for (line = buf; line && *line; line = bufgetline(line)) {
                        const char *total = strstr(line, "total=");
                        int which;

                        if (!total)
                                continue;
                        if (startswith(line, "some "))
                                which = PRESSURE_SOME;
                        else if (startswith(line, "full "))
                                which = PRESSURE_FULL;
                        else
                                continue;
                        sampledata->pressure[i][which] = strtoull(total + strlen("total="), NULL, 10);
                }
        }
}

static int pid_compare(const void *a, const void *b) {
        int x = *(const int *) a, y = *(const int *) b;

        return (x > y) - (x < y);
}

/* The pids in the proc directory, ascending. The process tree is built in the order processes
 * are first seen and needs a parent seen before the processes it forked, which /proc's own order
 * gives and a directory standing in for it with --proc need not. */
static int read_pids(DIR *proc, int **pids, size_t *allocated) {
        struct dirent *ent;
        int n = 0;

        while ((ent = readdir(proc)) != NULL) {
                int pid;

                if ((ent->d_name[0] < '0') || (ent->d_name[0] > '9'))
                        continue;

                pid = atoi(ent->d_name);
                if (pid >= MAXPIDS)
                        continue;

                if (!GREEDY_REALLOC(*pids, *allocated, n + 1))
                        return log_oom();
                (*pids)[n++] = pid;
        }

        if (n > 0)
                qsort(*pids, n, sizeof(int), pid_compare);
        return n;
}

int log_sample(DIR *proc,
               int sample,
               struct ps_struct *ps_first,
               struct list_sample_data **ptr,
               int *pscount,
               int *cpus) {

        static int vmstat = -1;
        _cleanup_free_ char *buf_schedstat = NULL;
        _cleanup_fclose_ FILE *f_schedstat = NULL;
        char buf[4096];
        char key[256];
        char val[256];
        long long rt, wt;
        char *m;
        int r;
        int c;
        int p;
        static int e_fd = -1;
        ssize_t s;
        ssize_t n;
        struct dirent *ent;
        int fd;
        struct list_sample_data *sampledata;
        struct ps_sched_struct *ps_prev = NULL;
        int procfd;
        int taskfd = -1;
        static int *pids = NULL;
        /* the time of the first sample that saw processes: as PID 1, the sampler starts before
         * /proc is mounted */
        static bool chart_started = false;
        static double chart_start;
        static size_t pids_allocated = 0;
        int n_pids, i;

        sampledata = *ptr;

        procfd = dirfd(proc);
        if (procfd < 0)
                return -errno;

        kept_init(ps_first);

        if (vmstat < 0) {
                /* block stuff */
                vmstat = openat(procfd, "vmstat", O_RDONLY|O_CLOEXEC);
                if (vmstat < 0)
                        return log_error_errno(errno, "Failed to open /proc/vmstat: %m");
        }

        n = pread(vmstat, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
                vmstat = safe_close(vmstat);
                if (n < 0)
                        return -errno;
                return -ENODATA;
        }

        buf[n] = '\0';

        m = buf;
        while (m) {
                if (sscanf(m, "%s %s", key, val) < 2)
                        goto vmstat_next;
                if (streq(key, "pgpgin"))
                        sampledata->blockstat.bi = atoi(val);
                if (streq(key, "pgpgout")) {
                        sampledata->blockstat.bo = atoi(val);
                        break;
                }
vmstat_next:
                m = bufgetline(m);
                if (!m)
                        break;
        }

        /* Parse "/proc/schedstat" for overall CPU utilization */
        fd = openat(procfd, "schedstat", O_RDONLY|O_CLOEXEC);
        if (fd < 0)
                return log_error_errno(errno, "Unable to open schedstat: %m");
        f_schedstat = fdopen(fd, "re");
        if (!f_schedstat) {
                safe_close(fd);
                return log_error_errno(errno, "Unable to open schedstat: %m");
        }
        r = read_full_stream(f_schedstat, &buf_schedstat, NULL);
        if (r < 0)
                return log_error_errno(r, "Unable to read schedstat: %m");

        m = buf_schedstat;
        while (m) {
                if (sscanf(m, "%255s %*s %*s %*s %*s %*s %*s %lld %lld", key, &rt, &wt) < 3 ||
                    !strstr(key, "cpu") || safe_atoi(key + 3, &c) < 0 || c < 0 || c >= MAXCPUS)
                        goto schedstat_next;

                sampledata->runtime[c] = rt;
                sampledata->waittime[c] = wt;
                *cpus = MAX(*cpus, c + 1);
schedstat_next:
                m = bufgetline(m);
                if (!m)
                        break;
        }

        read_pressure(procfd, sampledata);

        if (arg_entropy) {
                if (e_fd < 0) {
                        e_fd = openat(procfd, "sys/kernel/random/entropy_avail", O_RDONLY|O_CLOEXEC);
                        if (e_fd < 0)
                                return log_error_errno(errno, "Failed to open /proc/sys/kernel/random/entropy_avail: %m");
                }

                n = pread(e_fd, buf, sizeof(buf) - 1, 0);
                if (n <= 0) {
                        e_fd = safe_close(e_fd);
                } else {
                        buf[n] = '\0';
                        sampledata->entropy_avail = atoi(buf);
                }
        }

        r = read_pids(proc, &pids, &pids_allocated);
        if (r < 0)
                return r;
        n_pids = r;

        for (i = 0; i < n_pids; i++) {
                char filename[PATH_MAX];
                int pid = pids[i];
                struct ps_struct *ps;
                struct stat task_st;
                _cleanup_close_ int schedstat_once = -1;
                _cleanup_fclose_ FILE *smaps_once = NULL;
                FILE *smaps;
                int schedstat;

                ps = ps_first;
                while (ps->next_running) {
                        ps = ps->next_running;
                        if (ps->pid == pid)
                                break;
                }

                /* end of our LL? then append a new record, once its stat says its parent */
                if (ps->pid != pid) {
                        struct ps_struct *parent, **ps_next;
                        unsigned long long start = 0;
                        int k;

                        k = pid_read_stat(procfd, pid, &p, &start);
                        if (k < 1)
                                continue;

                        /* find the insertion point for the last item */
                        ps_next = &ps->next_ps;
                        while (*ps_next) {
                                ps_next = &(*ps_next)->next_ps;
                        }

                        assert(!*ps_next);
                        assert(!ps->next_running);
                        *ps_next = ps->next_running = new0(struct ps_struct, 1);
                        if (!*ps_next)
                                return log_oom();

                        ps = *ps_next;
                        ps->pid = pid;
                        /* Started after the chart's first sample. A process first read later
                         * may have run before it, when its first read failed: its start time,
                         * in clock ticks since boot, says, and a start in the tick the chart
                         * began in counts as in it. A stat without one, as a --proc fixture's,
                         * is taken by when it was first read. */
                        ps->born_in_chart = chart_started &&
                                !(k == 2 && start + 1 <= chart_start * sysconf(_SC_CLK_TCK));
                        ps->start = start;
                        ps->schedstat = ps->comm = ps->io = ps->cgroup_fd = -1;

                        ps->sample = new0(struct ps_sched_struct, 1);
                        if (!ps->sample)
                                return log_oom();

                        ps->sample->sampledata = sampledata;

                        (*pscount)++;

                        /* mark our first sample */
                        ps->first = ps->last = ps->sample;
                        ps->ppid = p;

                        /*
                         * setup child pointers
                         *
                         * these are used to paint the tree coherently later
                         * each parent has a LL of children, and a LL of siblings
                         *
                         * The first process recorded is the root, pid 1 when /proc lists it. Each
                         * other hangs from its parent if recorded before it, else from the root.
                         */
                        if (ps != ps_first->next_ps) {
                                /* kthreadd has ppid=0, which breaks our tree ordering */
                                if (ps->ppid == 0)
                                        ps->ppid = 1;

                                parent = ps_first->next_ps;
                                while (parent->next_ps != ps && parent->pid != ps->ppid)
                                        parent = parent->next_ps;

                                if (parent->pid != ps->ppid) {
                                        /* orphan */
                                        parent = ps_first->next_ps;
                                        ps->ppid = parent->pid;
                                }

                                ps->parent = parent;

                                /*
                                 * append ourselves to the list of children
                                 * TODO: consider if prepending is OK for efficiency here.
                                 */
                                {
                                        struct ps_struct **children = &parent->children;
                                        while (*children)
                                                children = &(*children)->next;
                                        *children = ps;
                                }
                        }
                }
                /* else -> found pid, append data in ps */

                /* listed, it lives: a read that fails for a sample does not make it a new one */
                ps->still_running = true;

                /* below here is all continuous logging parts - we get here on every
                 * iteration */

                /* rt, wt */
                schedstat = ps->schedstat;
                if (schedstat < 0) {
                        sprintf(filename, "%d/schedstat", pid);
                        schedstat = schedstat_once = open_needed(procfd, filename, O_RDONLY);
                        if (schedstat < 0)
                                continue;
                        /* Opened now, it reads whichever process has the pid now. A record made in
                         * an earlier sample is that process only if its stat says the record's
                         * start; if not, the record ends, and the next sample starts the new
                         * process's own. */
                        if (ps->first->sampledata != sampledata && !pid_same_start(procfd, ps)) {
                                ps->still_running = false;
                                continue;
                        }
                        if (needed_has_room()) {
                                ps->schedstat = schedstat;
                                schedstat_once = -1;
                                n_needed++;
                        }
                }

                s = pread(schedstat, buf, sizeof(buf) - 1, 0);
                if (s < 0 && errno == ESRCH) {
                        /* the process this was opened for is gone, and the pid listed is
                         * another's: a schedstat kept since an earlier sample says so. The record
                         * ends as above. */
                        ps->still_running = false;
                        continue;
                }
                if (s <= 0)
                        continue;

                buf[s] = '\0';

                if (!schedstat_parse(buf, &rt, &wt))
                        continue;

                ps->sample->next = new0(struct ps_sched_struct, 1);
                if (!ps->sample->next)
                        return log_oom();

                ps->sample->next->prev = ps->sample;
                ps->sample = ps->sample->next;
                ps->last = ps->sample;
                ps->sample->runtime = rt;
                ps->sample->waittime = wt;
                ps->sample->sampledata = sampledata;
                ps->sample->ps_new = ps;
                if (ps_prev)
                        ps_prev->cross = ps->sample;

                ps_prev = ps->sample;

                /* Take into account CPU runtime/waittime spent in non-main threads of the process
                 * by parsing "/proc/[pid]/task/[tid]/schedstat" for all [tid] != [pid]
                 * See https://github.com/systemd/systemd/issues/139
                 */

                /* Browse directory "/proc/[pid]/task" to know the thread ids of process [pid],
                 * when it has threads: procfs counts them in the directory's link count, two
                 * and one a thread. Most of a boot's processes have one, and listing their task
                 * directories took most of the sampler's time. */
                snprintf(filename, sizeof(filename), PID_FMT "/task", pid);
                if (fstatat(procfd, filename, &task_st, 0) == 0 && task_st.st_nlink <= 3)
                        taskfd = -1;
                else {
                        taskfd = open_needed(procfd, filename, O_RDONLY|O_DIRECTORY);
                        /* threads it could not list have not gone: they stay as last read */
                        if (taskfd < 0)
                                for (size_t t = 0; t < ps->n_threads; t++)
                                        ps->threads[t].seen = true;
                }
                if (taskfd >= 0) {
                        _cleanup_closedir_ DIR *taskdir = NULL;

                        taskdir = fdopendir(taskfd);
                        if (!taskdir) {
                                safe_close(taskfd);
                                return -errno;
                        }
                        FOREACH_DIRENT(ent, taskdir, break) {
                                int tid = -1;

                                if ((ent->d_name[0] < '0') || (ent->d_name[0] > '9'))
                                        continue;

                                /* Skip main thread as it was already accounted */
                                r = safe_atoi(ent->d_name, &tid);
                                if (r < 0 || tid == pid)
                                        continue;

                                if (thread_read_schedstat(taskfd, ps, tid) < 0)
                                        return log_oom();
                        }
                }

                threads_add(ps, ps->sample);

                /* A process reads, writes, execs and moves only while it runs, so what it did
                 * since the last sample is read only when it ran since. */
                ps->sample->read_bytes = ps->sample->prev->read_bytes;
                ps->sample->write_bytes = ps->sample->prev->write_bytes;
                if (ps->sample->prev == ps->first ||
                    ps->sample->runtime > ps->sample->prev->runtime) {
                        pid_read_identity(procfd, ps);
                        pid_read_io(procfd, ps, ps->sample);
                }

                if (!arg_pss)
                        continue;

                /* Pss */
                smaps = ps->smaps;
                if (!smaps) {
                        /* smaps_rollup was introduced in kernel 4.14 */
                        sprintf(filename, "%d/smaps_rollup", pid);
                        fd = open_needed(procfd, filename, O_RDONLY);
                        if (fd < 0) {
                                sprintf(filename, "%d/smaps", pid);
                                /* If we can't open smaps_rollup, try with smaps */
                                fd = open_needed(procfd, filename, O_RDONLY);
                        }
                        if (fd < 0)
                                continue;
                        smaps = fdopen(fd, "re");
                        if (!smaps) {
                                close(fd);
                                continue;
                        }
                        setvbuf(smaps, smaps_buf, _IOFBF, sizeof(smaps_buf));
                        if (needed_has_room()) {
                                ps->smaps = smaps;
                                n_needed++;
                        } else
                                smaps_once = smaps;
                } else {
                        rewind(smaps);
                }

                /* Sum all 'Pss:' lines (this is needed when we are not
                 * reading smaps_rollup).
                 * When reading smaps_rollup, only one 'Pss:' entry will be
                 * present.
                 */
                ps->sample->pss = 0;
                while (fgets(buf, sizeof(buf), smaps) != NULL) {
                        if(strncmp(buf, "Pss:", 4) == 0) {
                                /* read the Pss line */
                                ps->sample->pss += atoi(buf + 4);
                        }
                }

                if (ps->sample->pss > ps->pss_max)
                        ps->pss_max = ps->sample->pss;
        }

        garbage_collect_dead_processes(ps_first);
        if (ps_first->next_ps && !chart_started) {
                chart_start = sampledata->sampletime;
                chart_started = true;
        }

        return 0;
}
