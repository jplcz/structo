/* Hand-written support code: mmio_if.kif names mmio_write_unsupported as a default but only declares it. */
#include <sys/param.h>
#include <sys/kobj.h>
#include <sys/bus.h>
#include "mmio_if.h"

int
mmio_write_unsupported(device_t dev, uint32_t off, uint8_t width, uint64_t value)
{
	(void)dev; (void)off; (void)width; (void)value;
	return (EROFS);
}
