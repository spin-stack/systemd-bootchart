# Sourced first by the tests that change a fake /proc, $proc, while the sampler reads it. Such a
# test takes the chart's samples one at a time, rather than sleeping and hoping that on a slow
# runner the sampler kept pace (#66, #68).
#
# Each sample reads /proc/vmstat, then opens /proc/schedstat and reads it to its end, and only
# then reads /proc/pressure and the processes. Here /proc/schedstat is a FIFO, so each sample
# waits there until the test lets it go. What the test writes while a sample waits, that sample
# reads whole, and /proc/vmstat the sample after. No sample reads while the test writes. What a
# sample reads at /proc/schedstat is the text of $d/schedstat when the test lets it go.

# a sampler that never takes the sample a test waits for fails the test, rather than hang it
[ -n "$CHART_TIMEOUT" ] || CHART_TIMEOUT=60 exec timeout -v 60 sh "$0" "$@"

d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
proc=$d/proc
mkdir -p "$proc" "$d/out"

# gate DIR: DIR/schedstat becomes a FIFO for the samples to wait at; its text, what each one reads
gate() {
        mv "$1/schedstat" "$d/schedstat"
        mkfifo "$1/schedstat"
}

# chart ARGS...: starts a chart over $proc into $d/out, which end_chart ends. Over a /proc with a
# schedstat it returns once the chart's first sample is taken and its second waits.
chart() {
        held=
        [ ! -f "$proc/schedstat" ] || gate "$proc"
        ./systemd-bootchart --proc "$proc" -o "$d/out" -n 100000 "$@" &
        sampler=$!
        [ ! -p "$proc/schedstat" ] || { sample; sample; }
}

# sample: lets the waiting sample go, if one waits, and waits for the next to reach /proc/schedstat
sample() {
        [ -z "$held" ] || release fifo
        exec 3> "$proc/schedstat"
        held=1
}

# release fifo|file: the waiting sample reads its text and goes on. A new FIFO takes its place, for
# the next sample to wait at, or a file, for no sample to wait again.
release() {
        if [ $1 = fifo ]; then mkfifo "$d/next"; else cp "$d/schedstat" "$d/next"; fi
        mv "$d/next" "$proc/schedstat"
        cat "$d/schedstat" >&3
        exec 3>&-
        held=
}

# end_chart: ends the chart once the waiting sample is in it, and the one after, which reads
# /proc/vmstat as the test left it
end_chart() {
        sample
        release file
        kill -HUP $sampler
        wait $sampler || { echo "not ok - the sampler exited with $?"; exit 1; }
}
