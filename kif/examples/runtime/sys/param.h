/* Minimal stand-in for FreeBSD <sys/param.h>, for running the kif examples on Linux. */
#ifndef MINI_SYS_PARAM_H
#define MINI_SYS_PARAM_H
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct device *device_t;
#endif
