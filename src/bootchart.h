#pragma once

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

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "list.h"

#define MAXCPUS        512
#define MAXPIDS    4194304

struct block_stat_struct {
        /* /proc/vmstat pgpgin & pgpgout */
        int bi;
        int bo;
};

/* per process, per sample data we will log */
struct ps_sched_struct {
        /* /proc/<n>/schedstat fields 1 & 2 */
        double runtime;
        double waittime;
        /* /proc/<n>/io read_bytes & write_bytes: what the process had the block layer read for
         * it, and the bytes it dirtied, since it started */
        uint64_t read_bytes;
        uint64_t write_bytes;
        int pss;
        struct list_sample_data *sampledata;
        struct ps_sched_struct *next;
        struct ps_sched_struct *prev;
        struct ps_sched_struct *cross; /* cross pointer */
        struct ps_struct *ps_new;
};

enum {
        PRESSURE_CPU,
        PRESSURE_IO,
        PRESSURE_MEMORY,
        _PRESSURE_MAX,
};

enum {
        PRESSURE_SOME,
        PRESSURE_FULL,
};

struct list_sample_data {
        double runtime[MAXCPUS];
        double waittime[MAXCPUS];
        double sampletime;
        /* /proc/pressure/{cpu,io,memory} some and full totals, in microseconds */
        uint64_t pressure[_PRESSURE_MAX][2];
        int entropy_avail;
        struct block_stat_struct blockstat;
        LIST_FIELDS(struct list_sample_data, link); /* DLL */
        int counter;
};

/* a thread of a process, other than its main one */
struct ps_thread {
        int tid;
        int schedstat;
        bool seen;
        /* its schedstat as last read */
        long long runtime;
        long long waittime;
};

/* process info */
struct ps_struct {
        struct ps_struct *next_ps;      /* SLL pointer */
        struct ps_struct *next_running; /* currently running */
        struct ps_struct *parent;       /* ppid ref */
        struct ps_struct *children;     /* children */
        struct ps_struct *next;         /* siblings */

        /* must match - otherwise it's a new process with same PID */
        char name[256];
        int pid;
        int ppid;
        char *cgroup;

        /* files kept open from one sample to the next */
        int schedstat;
        int comm;
        int io;
        bool no_io;
        /* its io was read: what it read and wrote is otherwise unknown, not 0, as on a kernel
         * without CONFIG_TASK_IO_ACCOUNTING or for another user's process to a sampler that is
         * not root */
        bool io_read;
        int cgroup_fd;
        struct ps_thread *threads;
        size_t n_threads, n_threads_allocated;
        FILE *smaps;

        /* what its threads that exited had run, as last read: an exited thread's schedstat
         * goes with it, and what it ran stays the process's */
        long long exited_runtime;
        long long exited_waittime;

        /* used to garbage collect running process list*/
        bool still_running;

        /* pointers to first/last seen timestamps */
        struct ps_sched_struct *first;
        struct ps_sched_struct *last;

        /* it started after the first sample that saw any process */
        bool born_in_chart;

        /* its start, in clock ticks since boot, when its stat says */
        unsigned long long start;

        /* largest PSS size found */
        int pss_max;

        /* for drawing connection lines later */
        double pos_x;
        double pos_y;

        struct ps_sched_struct *sample;
};

extern bool arg_relative;
extern bool arg_filter;
extern bool arg_show_cmdline;
extern bool arg_show_cgroup;
extern bool arg_pss;
extern bool arg_entropy;
extern bool arg_percpu;
extern bool arg_initcall;
extern int  arg_samples_len;
extern double arg_hz;
extern double arg_scale_x;
extern double arg_scale_y;

extern char arg_output_path[PATH_MAX];
extern char arg_init_path[PATH_MAX];
extern char arg_proc_path[PATH_MAX];
