# systemd-bootchart

A boot chart that answers who ran, who waited and who read from disk while a Linux system booted,
process by process and unit by unit, as an SVG to look at and a JSON to compare boots with.

It started as a fork of [systemd/systemd-bootchart](https://github.com/systemd/systemd-bootchart)
at its main of December 2025 (release 235 and later), to chart the boot of
[spin-stack/machine](https://github.com/spin-stack/machine): a one-vCPU VM that reaches its first
login in under a second. On that boot the upstream chart named most of systemd's processes "9",
labelled every one with the cgroup "(null)", dropped the short-lived ones, and drew no disk or
pressure per process. What follows is what changed to fix that.

A real chart: [machine v20261214.01's boot](https://github.com/spin-stack/machine/blob/main/docs/releases/v20261214.01-bootchart.svg).

## Install

Each [release](https://github.com/spin-stack/systemd-bootchart/releases) has a static binary for
amd64 and arm64. It runs on any Linux, whatever its libc, with nothing to build. For arm64,
replace `amd64` below; for a given release, replace `latest/download` with `download/<tag>`.

```sh
curl -LO https://github.com/spin-stack/systemd-bootchart/releases/latest/download/systemd-bootchart-linux-amd64
curl -LO https://github.com/spin-stack/systemd-bootchart/releases/latest/download/SHA256SUMS
sha256sum --ignore-missing -c SHA256SUMS
chmod +x systemd-bootchart-linux-amd64
```

The binary reads its configuration from `/etc/systemd/bootchart.conf` and execs
`/usr/lib/systemd/systemd` as init. For other paths, [build from source](#build-from-source).

To try a pull request or a commit of main before it is released, download the binary its Release
run built, from the run's page under Artifacts or with:

```sh
gh run download --repo spin-stack/systemd-bootchart <run id> -n systemd-bootchart-linux-amd64
```

## Use

Chart a boot by making the sampler PID 1. Install it where the kernel can run it as init, and
label each process with its unit, which is off by default:

```sh
sudo install -m 0755 systemd-bootchart-linux-amd64 /usr/lib/systemd/systemd-bootchart
printf '[Bootchart]\nControlGroup=yes\n' | sudo tee /etc/systemd/bootchart.conf
```

Then boot with this on the kernel command line. It forks the sampler, execs systemd, and samples
until the configured number of samples:

```
init=/usr/lib/systemd/systemd-bootchart initcall_debug printk.time=y
```

Chart a running system from now on, with no reboot (`-c` labels each process with its unit):

```sh
sudo ./systemd-bootchart-linux-amd64 -r -c -f 50 -n 500 -o .
```

Each run writes `bootchart-DATE.svg` and `bootchart-DATE.json`. The options are in
`systemd-bootchart(1)` and the configuration in `bootchart.conf(5)`.

The kernel needs `CONFIG_SCHEDSTATS`. `CONFIG_TASK_IO_ACCOUNTING` adds each process's disk reads
and writes, and `CONFIG_PSI` adds the pressure graphs. Without the first the chart says it does
not know the disk amounts and the JSON writes them as null; without the second, or with `psi=0`
on the command line, the pressure graphs are left out.

## What is different from upstream

Upstream is [systemd/systemd-bootchart](https://github.com/systemd/systemd-bootchart) at
e6852ff, its main today. None of these changes are in it.

**Who each process is**

| | upstream | here |
|---|---|---|
| Name | Read from `/proc/PID/sched`, and again only every Hz/4 samples (250 ms at 200 Hz). systemd execs its executor through `/dev/fd/9`, so journald, logind, udevd and every executor were charted as "9". | The comm, read again whenever the process runs. One that exits while still named "9" is named by its `exe`. |
| Unit | Read once, before systemd moves the process out of `init.scope`, through a cgroup library that gave up before `/sys/fs/cgroup` was mounted. Every label read "(null)". | Read from `/proc/PID/cgroup` (v2, or systemd's v1 hierarchy) whenever the process runs. Labelled with its unit, without " (deleted)" once a oneshot's cgroup is gone. |
| A comm with a space | The parent pid was read as the fourth word of `/proc/PID/stat`, so "Web Content" was never sampled. | Read after the last `)`. |

**What the chart shows**

| | upstream | here |
|---|---|---|
| Short-lived processes | A process seen in one sample, or with under 1 ms of CPU, was dropped. On machine's boot that was 62 processes, most of systemd's work. | Every process that ran while the chart did is drawn. |
| Disk | Two system-wide graphs, smoothed over 250 ms. | Each interval drawn on its own. Each process's bytes read and written, a strip under its bar, a top-IO table and a sum by unit. |
| Waiting | "CPU wait" summed every task's run delay, so two waiting tasks counted twice and one vCPU sat at its ceiling. | CPU, IO and memory pressure from `/proc/pressure`. Each process's run delay in its label and the tables, with its threads counted right. |
| Amounts | A process already running when the chart began was labelled with everything since it started. | What each process did while the chart ran, the same amount its bars draw. |
| By unit | | A table of CPU, wait and disk by unit. |
| Before `/proc` is mounted | The first sample counted everything since the kernel started, so the CPU graphs began with a full bar and the IO graphs with a ramp. | Counting starts at the first counters `/proc` gives. |
| Layout | Font sizes without a unit, which browsers ignore, and about 400 px of blank page. | Sizes in px, and the page ends with the chart. |
| Header | | What sampling cost, in total and per sample. |

**Numbers**

| | upstream | here |
|---|---|---|
| JSON | | `bootchart-DATE.json` beside each SVG: the system's counters per sample, and each process's name, unit, CPU, wait, disk and memory. Two boots are compared by numbers. |
| Cost of a sample | Opened and closed every file it read under `/proc` on every sample. | Keeps them open and reads them again: p50 3975 to 2617 µs a sample on a host with about 490 processes ([#16](https://github.com/spin-stack/systemd-bootchart/issues/16)). CI fails if a file is opened twice. |

**Fixed along the way:** an overflow on an initcall without an offset
([#14](https://github.com/spin-stack/systemd-bootchart/issues/14)), and `make check` never ending on a host up for days
([#13](https://github.com/spin-stack/systemd-bootchart/issues/13)).

## Build from source

```sh
./autogen.sh
./configure --prefix=/usr --sysconfdir=/etc --without-libsystemd --disable-man
make
make check
```

It needs autoconf, automake, libtool, pkg-config, a C compiler and make; the man pages also need
xsltproc and docbook-xsl, which `--disable-man` skips. `--prefix=/usr --sysconfdir=/etc` gives the
paths the release binary has. `--without-libsystemd` writes the chart to files only. With libsystemd it can also log to the
journal. Tests run the sampler over a directory laid out as `/proc` (`--proc`), so most need no
particular kernel. CI runs them under ASan and UBSan with gcc and clang.

## License

LGPL-2.1-or-later (`LICENSE.LGPL2.1`), as upstream.
