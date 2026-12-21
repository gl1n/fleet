"""Sweep the shard count using Fleet's actual optimized registry and I/O hooks."""

import argparse
import csv
import itertools
import random
import resource
import shutil
import statistics
import subprocess
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CASES = ("lookup", "same_fd", "socket_close", "send_recv", "ping_pong")


def positive(text):
    n = int(text)
    if n < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return n


def build(shards, directory):
    flag = f"--per_file_copt=src/fd_registry[.]cpp$@-DFLEET_FD_SHARDS={shards}"
    binary = directory / f"bench-{shards}"
    subprocess.run(
        ["bazel", "build", "-c", "opt", "--noshow_progress", "--lockfile_mode=error",
         flag, "//benchmarks:fd_registry_bench"],
        cwd=ROOT, check=True,
    )
    shutil.copy2(ROOT / "bazel-bin/benchmarks/fd_registry_bench", binary)
    return binary


def sample(binary, shards, threads, ms):
    output = subprocess.check_output(
        [binary, str(threads), str(ms)], text=True, timeout=30 + len(CASES) * ms / 500
    )
    rows = list(csv.reader(output.splitlines()))
    if [r[2] for r in rows] != list(CASES):
        raise RuntimeError(f"unexpected output: {output}")
    for n, workers, name, count, seconds in rows:
        if int(n) != shards or int(workers) != threads:
            raise RuntimeError(f"expected N={shards}, threads={threads}, got {n}, {workers}")
        yield name, int(count), float(seconds)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shards", nargs="+", type=positive, default=[1, 2, 4, 8, 16, 32, 64, 128, 256])
    parser.add_argument("--threads", nargs="+", type=positive, default=[1, 2, 4, 6])
    parser.add_argument("--runs", type=positive, default=5)
    parser.add_argument("--ms", type=positive, default=150, help="milliseconds per case")
    parser.add_argument("--csv", type=Path, help="save individual measurements")
    args = parser.parse_args()
    # 128 socket pairs, one epoll fd, one eventfd and a transient socket per worker.
    required = 3 + 259 * max(args.threads)
    limit = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
    if limit != resource.RLIM_INFINITY and limit < required:
        parser.error(f"ulimit -n is {limit}, need at least {required} open files or fewer threads")

    # Build before timing. Rotate configurations between rounds to spread out machine load.
    samples = defaultdict(list)
    rng = random.Random(42)
    with tempfile.TemporaryDirectory(prefix="fleet-shards-") as temp:
        binaries = {n: build(n, Path(temp)) for n in dict.fromkeys(args.shards)}
        jobs = list(itertools.product(binaries, dict.fromkeys(args.threads)))
        for run in range(args.runs + 1):
            rng.shuffle(jobs)
            label = f"run {run}/{args.runs}" if run else "warmup"
            print(label, file=sys.stderr, flush=True)
            for n, workers in jobs:
                ms = args.ms if run else min(25, args.ms)
                for case, count, seconds in sample(binaries[n], n, workers, ms):
                    if run:
                        samples[workers, n, case].append((count, seconds))

    if args.csv:
        with args.csv.open("w", newline="") as f:
            writer = csv.writer(f)
            writer.writerow(["threads", "shards", "case", "run", "operations", "seconds", "ops_per_sec"])
            for (workers, n, case), rows in sorted(samples.items()):
                for i, (count, seconds) in enumerate(rows, 1):
                    writer.writerow([workers, n, case, i, count, seconds, round(count / seconds, 2)])

    print("Median total throughput (million operations/s)")
    print(f"{'threads':>7} {'shards':>7}", *(f"{c:>13}" for c in CASES))
    for n, workers in sorted(jobs, key=lambda job: (job[1], job[0])):
        values = []
        for case in CASES:
            rates = [count / seconds for count, seconds in samples[workers, n, case]]
            values.append(f"{statistics.median(rates) / 1e6:13.3f}")
        print(f"{workers:7} {n:7}", *values)


if __name__ == "__main__":
    main()
