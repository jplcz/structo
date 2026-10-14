/*
 * A classic FreeBSD-style C driver implementing the kif interface `mmio` (mmio_if.kif).
 * Build: kifc --freebsd gen mmio_if.kif, then compile this file with -Igen.
 */
#include <string.h>
#include <sys/param.h>
#include <sys/kobj.h>
#include <sys/bus.h>
#include "mmio_if.h"	/* generated: MMIO_READ()/MMIO_WRITE()/..., mmio_read_desc, ... */

#define UART_DATA	0x00	/* write: queue a byte; read: last byte */
#define UART_STATUS	0x04	/* read only: bit0 = TX ready */
#define UART_ID		0x0011

/* The object. The first member is the base device (and so a struct kobj): wrappers find the class through it. */
struct sim_uart_softc {
	struct device	dev;
	char		tx[64];
	size_t		ntx;
};

static int
sim_uart_read(device_t dev, uint32_t off, uint8_t width, uint64_t *out)
{
	struct sim_uart_softc *sc = (struct sim_uart_softc *)dev;

	(void)width;
	switch (off) {
	case UART_DATA:
		*out = sc->ntx ? (uint8_t)sc->tx[sc->ntx - 1] : 0;
		return (0);
	case UART_STATUS:
		*out = sc->ntx < sizeof(sc->tx);
		return (0);
	}
	return (EINVAL);
}

static int
sim_uart_write(device_t dev, uint32_t off, uint8_t width, uint64_t value)
{
	struct sim_uart_softc *sc = (struct sim_uart_softc *)dev;

	(void)width;
	if (off != UART_DATA)
		return (EROFS);
	if (sc->ntx == sizeof(sc->tx))
		return (ENOSPC);
	sc->tx[sc->ntx++] = (char)value;
	return (0);
}

static void
sim_uart_reset(device_t dev)
{
	struct sim_uart_softc *sc = (struct sim_uart_softc *)dev;

	sc->ntx = 0;
}

/* Static (class-level) method: no object yet, so it receives the class. */
static int
sim_uart_match(kobj_class_t cls, uint32_t id)
{
	(void)cls;
	return (id == UART_ID ? 0 : ENXIO);
}

/* Implemented methods. mmio_write/mmio_reset would fall back to the interface defaults if omitted. */
static kobj_method_t sim_uart_methods[] = {
	KOBJMETHOD(mmio_read, sim_uart_read),
	KOBJMETHOD(mmio_write, sim_uart_write),
	KOBJMETHOD(mmio_reset, sim_uart_reset),
	KOBJMETHOD(mmio_match, sim_uart_match),
	KOBJMETHOD_END
};

DEFINE_CLASS_0(sim_uart, sim_uart_class, sim_uart_methods, sizeof(struct sim_uart_softc));

const char *
sim_uart_output(device_t dev, size_t *len)
{
	struct sim_uart_softc *sc = (struct sim_uart_softc *)dev;

	*len = sc->ntx;
	return (sc->tx);
}
