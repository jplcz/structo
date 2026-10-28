# runtime

C stand-ins for the FreeBSD headers `sys/param.h` and `sys/bus.h` (`device_t`, `struct device`) so the C examples in
`../classes` and `../porting` build on Linux. `sys/kobj.h` is not here: it is structo's drop-in replacement in
`include/structo/kobj/compat` (implemented by `include/structo/kobj/kobj_c.cpp`). Do not use these stand-ins outside the examples.
