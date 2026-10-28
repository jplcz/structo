/* A second class that implements only `read`: everything else comes from the interface defaults. */
#include <sys/param.h>
#include <sys/kobj.h>
#include <sys/bus.h>
#include "mmio_if.h"

static int
sim_rom_read(device_t dev, uint32_t off, uint8_t width, uint64_t *out)
{
	(void)dev; (void)width;
	*out = 0xC0DE0000u + off;
	return (0);
}

static kobj_method_t sim_rom_methods[] = {
	KOBJMETHOD(mmio_read, sim_rom_read),
	KOBJMETHOD_END
};

DEFINE_CLASS_0(sim_rom, sim_rom_class, sim_rom_methods, sizeof(struct device));
