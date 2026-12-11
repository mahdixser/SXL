#!/usr/bin/env python3
"""Inner measurer: run ONE command, print JSON {wall_s, rss_kb, exit}.

Peak RSS via getrusage(RUSAGE_CHILDREN) - valid here because this process
runs exactly one child.
"""
import json, resource, subprocess, sys, time

cmd = sys.argv[1:]
t0 = time.perf_counter()
proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
wall = time.perf_counter() - t0
rss_kb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
print(json.dumps({"wall_s": wall, "rss_kb": rss_kb, "exit": proc.returncode,
                  "out": proc.stdout.decode(errors="replace").strip()[-400:]}))
