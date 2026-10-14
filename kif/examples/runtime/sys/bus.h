/* Minimal stand-in for FreeBSD <sys/bus.h>: a device is a kobj. */
#ifndef MINI_SYS_BUS_H
#define MINI_SYS_BUS_H
#include <sys/param.h>
#include <sys/kobj.h>

struct device {
	struct kobj kobj;
};
#endif
