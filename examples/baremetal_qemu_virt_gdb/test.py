# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Run by GDB (see run.sh): debugs the test kernel and checks what it sees.

import os
import signal
import threading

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


def fails(command):
    try:
        run(command)
    except gdb.error:
        return True
    return False


def interrupt_in(seconds):
    threading.Timer(seconds, lambda: os.kill(os.getpid(), signal.SIGINT)).start()


hits = []
gdb.events.stop.connect(lambda e: hits.extend(getattr(e, "breakpoints", [])))
arch = gdb.selected_inferior().architecture().name()
riscv = arch.startswith("riscv")
x86 = arch.startswith("i386")
# Without a way to step in the CPU, GDB lets it run to a breakpoint, and the others too.
alone = not riscv and (not arch.startswith("arm") or "GNU/Linux" in run("show osabi"))

if not value("started"):  # GDB came before the kernel was ready for it, and stopped it
    run("continue")
check(gdb.selected_frame().older() is not None and "kernel_main" in run("backtrace"), "stopped in kernel_main")

run("break work")
run("continue")
check(function().startswith("work") and value("i") == 1, "a breakpoint, and an argument")
run("continue")
check(value("i") == 2 and value("the_sample.total") == 2, "the breakpoint again")

run("delete")

threads = gdb.selected_inferior().threads()
check(len(threads) == 2, "two CPUs")
check("CPU 1" in run("info threads"), "and their names")
run("thread 2")
check("second_loop" in run("backtrace"), "the other CPU's registers")
ticks = value("second_ticks")
run("stepi")
run("stepi")
check("second_loop" in run("backtrace"), "the other CPU steps")
check(not alone or value("second_ticks") - ticks <= 1, "by itself")
run("break work")
run("continue")
check(function().startswith("work") and gdb.selected_thread().num == 1, "and back to the first")
run("delete")

line = gdb.selected_frame().find_sal().line
for _ in range(2):  # the prologue may be a line of its own
    if function().startswith("work"):
        run("step")
check(function().startswith("twice"), "step into a function")
run("finish")
run("next")
check(function().startswith("work") and gdb.selected_frame().find_sal().line > line, "finish and next")

if riscv:
    run("break work")
    run("continue")
    run("delete")
    run("set can-use-hw-watchpoints 0")  # GDB cannot tell that the kernel has none: it steps instead
run("watch the_sample.total")
before = value("the_sample.total")
run("continue")
check(value("the_sample.total") != before, "a watchpoint")
run("delete")
if not riscv:
    run("hbreak twice")
    run("continue")
    check(function().startswith("twice"), "a breakpoint in a register")
    run("delete")
    run("awatch the_sample.total" if x86 else "rwatch the_sample.total")  # an x86 cannot watch reads alone
    run("continue")
    kind = gdb.BP_ACCESS_WATCHPOINT if x86 else gdb.BP_READ_WATCHPOINT
    check(function().startswith("work") and hits[-1].type == kind, "a watchpoint for reads")
    run("delete")

run("break board::atomic_add")
run("continue")
before = value("counter")
for _ in range(3 if x86 else 12):  # on, but not into the stub's own poll()
    run("stepi")
check(value("counter") == before + 1, "stepi over an exclusive pair")
run("delete")

nowhere = "0x01000000" if riscv else "0x50000000" if x86 else "0x3f000000"
check(fails("x/4bx " + nowhere) and fails("set var *(int *)%s = 1" % nowhere), "memory that is not there")
check(value("the_sample.number") == 7, "which does no harm")
run("set var the_sample.number = 9")
check(value("the_sample.number") == 9, "writes a variable")
check("the first" in run("monitor cpu"), "a monitor command")

interrupt_in(1)
check("a thousand more" in run("continue"), "Ctrl-C, and the kernel's console")
ticks = value("second_ticks")
interrupt_in(0.5)
run("continue")
check(value("second_ticks") != ticks, "both CPUs go on")

run("detach")
run("target " + os.environ["GDB_TARGET"])
check(value("the_sample.number") == 9, "detach, and attach again")
run("set var finished = true")
run("detach")
print("%d failures" % failures)
gdb.execute("quit %d" % (failures != 0))
