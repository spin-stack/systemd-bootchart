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

#include <dirent.h>

#include "bootchart.h"

double gettime_ns(void);
void log_uptime(void);
const char *ps_unit(const struct ps_struct *ps);
void ps_close_files(struct ps_struct *ps);
double ps_cpu_ns(const struct ps_struct *ps);
double ps_wait_ns(const struct ps_struct *ps);
uint64_t ps_read_bytes(const struct ps_struct *ps);
uint64_t ps_write_bytes(const struct ps_struct *ps);
bool io_counted(void);
int log_sample(DIR *proc,
               int sample,
               struct ps_struct *ps_first,
               struct list_sample_data **ptr,
               int *pscount,
               int *cpus);
