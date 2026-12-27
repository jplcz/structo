# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Run by GDB (see run.sh) on the kernel and the core file that scripts/crash_dump.py has made of its crash dump.

import gdb

failures = 0


def check(ok, what):
    global failures
    failures += not ok
    print(("  ok    " if ok else "  FAIL  ") + what, flush=True)


trace = gdb.execute("backtrace", to_string=True)
print(trace)
places = [trace.find(name) for name in ("inner (", "middle (", "outer (", "kernel_main (")]
check(places[0] >= 0 and places == sorted(places), "the calls that led to the crash")
frame = gdb.selected_frame()
while frame is not None and "middle" not in (frame.name() or ""):
    frame = frame.older()
check(frame is not None, "a frame further up")
check(int(gdb.parse_and_eval("'(anonymous namespace)::depth'")) == 41, "a variable")
check(len(gdb.selected_inferior().threads()) == 2, "two CPUs")
gdb.execute("thread 2")
check("second_main" in gdb.execute("backtrace", to_string=True), "what the other CPU did")
print("%d failures" % failures)
gdb.execute("quit %d" % (failures != 0))
