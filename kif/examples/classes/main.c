/* Drives both classes only through the generated MMIO_*() wrappers. */
#include <stdio.h>
#include <sys/param.h>
#include <sys/kobj.h>
#include <sys/bus.h>
#include "mmio_if.h"

extern struct kobj_class sim_uart_class, sim_rom_class;
const char *sim_uart_output(device_t dev, size_t *len);

int
main(void)
{
	device_t uart = (device_t)kobj_create(&sim_uart_class, M_KOBJ, M_WAITOK);
	device_t rom = (device_t)kobj_create(&sim_rom_class, M_KOBJ, M_WAITOK);
	uint64_t v = 0;
	size_t n;
	const char *p;
	const char *msg = "hi";
	int i;

	printf("match uart: %d (0 = this class drives id 0x11)\n", MMIO_MATCH(&sim_uart_class, 0x11));
	printf("match rom:  %d (ENXIO: not implemented, no default)\n", MMIO_MATCH(&sim_rom_class, 0x11));

	for (i = 0; msg[i] != '\0'; i++)
		MMIO_WRITE(uart, 0x00, 1, (uint64_t)msg[i]);
	MMIO_READ(uart, 0x04, 4, &v);
	p = sim_uart_output(uart, &n);
	printf("uart status=%llu output=%.*s\n", (unsigned long long)v, (int)n, p);
	printf("uart write to status: %d (EROFS from the class)\n", MMIO_WRITE(uart, 0x04, 4, 1));
	MMIO_RESET(uart);
	p = sim_uart_output(uart, &n);
	printf("uart after reset: %zu bytes\n", n);

	MMIO_READ(rom, 0x10, 4, &v);
	printf("rom read 0x10 = 0x%llx\n", (unsigned long long)v);
	printf("rom write: %d (default mmio_write_unsupported)\n", MMIO_WRITE(rom, 0, 4, 1));
	MMIO_RESET(rom);	/* default no-op */

	kobj_delete((kobj_t)uart, M_KOBJ);
	kobj_delete((kobj_t)rom, M_KOBJ);
	return (0);
}
