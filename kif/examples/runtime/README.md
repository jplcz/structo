# runtime

A tiny C-only stand-in for FreeBSD's kobj (`sys/kobj.h`, `sys/param.h`, `sys/bus.h`, `kobj_mini.c`) so the C examples in
`../classes` and `../porting` run on Linux. It keeps the names the generated code and drivers use but is not a
real kobj: no method cache, no base classes, no class compilation. Do not use it outside the examples.
