# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# gdb -nx -batch -x gdb_stub_linux_demo.py ./gdb_stub_linux_demo

import gdb

failures = 0


def check(ok, what):
    global failures
    failures += not ok
    print(("  ok    " if ok else "  FAIL  ") + what, flush=True)


def run(command):
    return gdb.execute(command, to_string=True)


def value(expression):
    return int(gdb.parse_and_eval(expression))


def function():
    return gdb.selected_frame().name()


run("set pagination off")
run("set confirm off")
run("set breakpoint auto-hw off")
name = gdb.current_progspace().filename
gdb.execute("target remote | " + name)
check(function() == "main", "stopped in main")
run("break work")
run("continue")
check(function().startswith("work") and value("i") == 1, "a breakpoint, and an argument")
for _ in range(40):
    if function().startswith("twice"):
        break
    run("stepi")
check(function().startswith("twice"), "steps by instruction")
run("finish")
check(function().startswith("work"), "finish")
run("continue")
check(value("i") == 2 and value("the_sample.total") == 2, "the breakpoint again")
try:
    run("x/4bx 16")
    check(False, "memory that is not there")
except gdb.MemoryError:
    check(True, "memory that is not there")
run("set var the_sample.number = 9")
run("delete")
stops = []
gdb.events.stop.connect(stops.append)
run("continue")
check(isinstance(stops[-1], gdb.SignalEvent) and stops[-1].stop_signal == "SIGSEGV", "a fault")
check(value("the_sample.total") == 30, "after all the work")
check(value("the_sample.number") == 9, "and a variable that was changed")
run("kill")
print("%d failures" % failures)
gdb.execute("quit %d" % (failures != 0))
