# systemd-bootchart

systemd-bootchart samples a Linux system while it boots and draws who ran, who waited for a CPU,
and who read from or wrote to disk, process by process and unit by unit. Each run writes an SVG
to look at and a JSON file to compare two boots by numbers. It runs as PID 1 before systemd, or as
a command on a system that is already up.

This repository continues [systemd/systemd-bootchart](https://github.com/systemd/systemd-bootchart)
from e6852ff (v235-8, December 2025), the last commit there. It began as a way to chart the boot of
[spin-stack/machine](https://github.com/spin-stack/machine), a one-vCPU VM that reaches its first
login in under a second. On that boot the upstream chart named most of systemd's processes "9",
labelled every process's cgroup "(null)", and dropped the short-lived processes that do most of
systemd's work. [Differences from upstream](#differences-from-upstream-systemd-bootchart) lists what
changed.

An example: [the boot of machine v20261214.01](https://github.com/spin-stack/machine/blob/main/docs/releases/v20261214.01-bootchart.svg).

The two charts below show one boot. An Ubuntu 24.04 container with one CPU boots systemd 255, and
upstream e6852ff and this repository sample it side by side from the same instant, both with
`-r -c -f 50 -n 75 -x 600`: 1.5 s at 50 samples a second. Each chart leaves out its header, which
names the host.

Upstream names the processes that systemd starts through `/dev/fd/8` "8", labels every unit
"(null)", and averages disk writes over 250 ms:

![The boot charted by upstream systemd-bootchart](docs/boot-upstream.png)

This repository names them, labels their units, and adds pressure graphs, disk amounts per
process, and a table by unit:

![The same boot charted by this repository](docs/boot-this-repo.png)

The two samplers take their samples at different moments, so each one misses a few processes that
live less than 20 ms. Upstream caught four of systemd's generators, which this repository missed.

## Install

### Download a release binary

Each [release](https://github.com/spin-stack/systemd-bootchart/releases) has a static binary for
amd64 and arm64. It needs no libc or library from the system it runs on.

```sh
curl -LO https://github.com/spin-stack/systemd-bootchart/releases/latest/download/systemd-bootchart-linux-amd64
curl -LO https://github.com/spin-stack/systemd-bootchart/releases/latest/download/SHA256SUMS
sha256sum --ignore-missing -c SHA256SUMS
chmod +x systemd-bootchart-linux-amd64
```

For arm64, replace `amd64` with `arm64`. For a given release, replace `latest/download` with
`download/<tag>`.

The release binary reads its configuration from `/etc/systemd/bootchart.conf` and execs
`/usr/lib/systemd/systemd` as init. For other paths, build from source.

Every push to main and every pull request also builds these binaries. To try one before it is
released, download it from the Release run's page under **Artifacts**, or with:

```sh
gh run download --repo spin-stack/systemd-bootchart <run id> -n systemd-bootchart-linux-amd64
```

### Build from source

The build needs autoconf, automake, libtool, pkg-config, a C compiler, and make. The man pages
also need xsltproc and docbook-xsl. `--disable-man` skips them.

```sh
./autogen.sh
./configure --prefix=/usr --sysconfdir=/etc --without-libsystemd --disable-man
make
sudo make install
```

`--prefix=/usr --sysconfdir=/etc` gives the paths the release binary has. Without
`--without-libsystemd`, the build links libsystemd and can also log to the journal.

## Chart a boot

The kernel starts the sampler as PID 1. The sampler forks, execs systemd as the real init, and
samples until it has taken the configured number of samples.

1. Install the release binary where the kernel can run it as init. `sudo make install` already
   put a source build there.

   ```sh
   sudo install -m 0755 systemd-bootchart-linux-amd64 /usr/lib/systemd/systemd-bootchart
   ```

2. Turn on unit labels, which are off by default:

   ```sh
   printf '[Bootchart]\nControlGroup=yes\n' | sudo tee /etc/systemd/bootchart.conf
   ```

3. Boot with this on the kernel command line:

   ```
   init=/usr/lib/systemd/systemd-bootchart initcall_debug printk.time=y
   ```

The chart is written to `/run/log` unless `Output=` says otherwise. `initcall_debug` adds the
kernel's initcalls to the chart.

## Chart a running system

To chart from now on, without a reboot, run the sampler as a command. `-r` starts the clock at
zero, and `-c` labels each process with its unit:

```sh
sudo ./systemd-bootchart-linux-amd64 -r -c -f 50 -n 500 -o .
```

It samples 50 times a second for 10 seconds. Run it as root to read every process's disk
amounts. `systemd-bootchart(1)` lists the options and `bootchart.conf(5)` the configuration keys.
The release binary ships without them. `--help` lists the options, and `man/` holds their sources.

## Read the chart

Each run writes `bootchart-DATE.svg` and `bootchart-DATE.json`. The SVG has these parts:

- A header with the host, the kernel command line, and what sampling cost the system, in total
  and per sample.
- The disk read and write graphs, one bar per sampling interval, on one scale.
- The CPU graph, and with `--per-cpu` one graph per CPU.
- The CPU, IO, and memory pressure graphs from `/proc/pressure`.
- One bar per process: CPU used in blue, waiting for a CPU in yellow, and reading or writing in an
  orange strip under the bar. A dashed line joins a process to its parent. The label gives the
  process's CPU time, wait time, and disk amounts while the chart ran, and its unit with `-c`.
- Tables of the top processes by CPU and by disk I/O, and with `-c` of the units by CPU.
- With `-e`, the entropy pool. With `-p`, a memory (Pss) graph and a table of the top processes by
  Pss.

The JSON has the system's counters at every sample and each process's name, unit, CPU, wait, disk,
and memory. `src/json.c` documents its layout.

The kernel needs `CONFIG_SCHEDSTATS`. `CONFIG_TASK_IO_ACCOUNTING` adds each process's disk reads
and writes. Without it, the chart says that it does not know them, and the JSON writes them as
`null`. So it does for one process whose io cannot be read, as another user's when the chart does
not run as root, and the chart gives no disk sum for that process's unit. `CONFIG_PSI` adds the
pressure graphs. Without it, or with `psi=0` on the kernel command line, the chart has no pressure
graphs.

## Differences from upstream systemd-bootchart

Upstream is e6852ff. None of these changes are in it. Since then, this repository added 1538 lines
and deleted 5624 under `src/`.

### Fixes

- A process's name is its current comm, read again whenever it runs. Upstream read it every 250 ms
  at 200 Hz, so services that systemd starts through `/dev/fd/9` were all named "9".
- A process's unit is read from `/proc/PID/cgroup` whenever it runs. Upstream read it once, before
  systemd moved the process, and labelled every process "(null)" on cgroup v2.
- A comm with a space, such as "Web Content", no longer hides the process's parent.
- The first sample no longer counts everything since the kernel started, which drew a full CPU bar
  and a disk ramp at the start of each boot chart.
- A process's amounts are what it did while the chart ran, which is what its bars draw
  ([#15](https://github.com/spin-stack/systemd-bootchart/issues/15),
  [#43](https://github.com/spin-stack/systemd-bootchart/issues/43)).
- A process keeps the CPU time of its threads that exit
  ([#21](https://github.com/spin-stack/systemd-bootchart/issues/21)).
- `Samples=0`, `-n 0`, and `Frequency=0` no longer crash the sampler or exit PID 1 before init
  starts ([#34](https://github.com/spin-stack/systemd-bootchart/issues/34),
  [#35](https://github.com/spin-stack/systemd-bootchart/issues/35)).
- A bad line, an unreadable drop-in, or a line longer than `LINE_MAX` in `bootchart.conf` affects
  only itself, not the files after it
  ([#33](https://github.com/spin-stack/systemd-bootchart/issues/33),
  [#52](https://github.com/spin-stack/systemd-bootchart/issues/52),
  [#59](https://github.com/spin-stack/systemd-bootchart/issues/59)).
- A chart in which no process was sampled, a SIGHUP before the first sample, and a file
  descriptor limit below one per process all end in a chart, not a crash or an empty one
  ([#60](https://github.com/spin-stack/systemd-bootchart/issues/60),
  [#63](https://github.com/spin-stack/systemd-bootchart/issues/63),
  [#69](https://github.com/spin-stack/systemd-bootchart/issues/69)).
- An initcall name without an offset no longer reads past its end
  ([#14](https://github.com/spin-stack/systemd-bootchart/issues/14)).
- Font sizes have a unit, so browsers apply them, and the page ends where the chart does.

### New behavior

- Every process that used CPU time while the chart ran is drawn. Upstream dropped processes seen
  in one sample or with under 1 ms of CPU.
- Each process's disk reads and writes, in its label, a strip under its bar, and a table.
- CPU, IO, and memory pressure graphs. They replace upstream's CPU wait graph, which summed every
  task's run delay and sat at its ceiling on one vCPU. Each process's wait time is in its label.
- With `-c`, a table of CPU, wait, and disk by unit.
- The disk graphs draw each sampling interval on its own. Upstream averaged over 250 ms.
- `bootchart-DATE.json` beside each SVG.
- The header says what sampling cost. A sample keeps its `/proc` files open between samples.
  On a host with about 490 processes, that took this repository's median cost per sample from
  3975 µs to 2617 µs ([#18](https://github.com/spin-stack/systemd-bootchart/pull/18)).
- `--proc=PATH` samples a directory laid out as `/proc`, which is how the tests run.
- The configuration parser no longer carries its own hashmap and string-vector code.

### Testing and CI

- Upstream has one test, which runs the sampler four times and checks the exit code. Here,
  `make check` runs 26 tests. Most build a fake `/proc`, run the sampler over it, and check the
  SVG and the JSON.
- CI builds and tests with gcc and clang under ASan and UBSan, as upstream does, and prints the
  logs of the tests that fail.
- CI fails if a sample opens a `/proc` file twice, or if a sample costs more than a set ceiling.
- CI fails a pull request whose area grows without a `Grows:` trailer that says why
  (`.github/growth`).

### Distribution

- Static binaries for amd64 and arm64 on each release, and for every push to main and every pull
  request. Upstream releases source tarballs only.

## Contribute

Report bugs in [the issue tracker](https://github.com/spin-stack/systemd-bootchart/issues), which
also lists the open work. A fix comes with a test that fails without it.

To run the tests as CI does:

```sh
./autogen.sh
./configure --without-libsystemd --disable-man \
	CFLAGS='-fno-omit-frame-pointer -fsanitize=undefined,address -ggdb3 -Og'
make
make check
```

Most tests need no particular kernel. A test skips when the host lacks what it needs: `strace`,
`git` and `python3`, a C compiler, unprivileged user namespaces, 200 processes to sample, or an
uptime under an hour. In CI, a skip of `tests/chart-start`, `tests/conf`, `tests/fd-limit`,
`tests/hup-first`, `tests/opens`, or `tests/reused-pid` is a failure.
Each test leaves its log in `tests/<name>.log`.

Before opening a pull request, run `.github/growth origin/main HEAD`. If an area grows, add a
`Grows: <area> <code|tests> <lines> <why>` trailer to a commit.

## License

LGPL-2.1-or-later (`LICENSE.LGPL2.1`), as upstream.
