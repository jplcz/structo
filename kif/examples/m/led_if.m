#
# A small kobj interface in FreeBSD .m format, written for these examples.
#

INTERFACE led;

HEADER {
	#include <sys/bus.h>
}

#
# Default implementations (compiled into the generated source).
#
CODE {
	static int
	led_get_default(device_t dev)
	{
		return (0);
	}
}

/**
 * @brief Turn the LED on or off.
 *
 * @param dev	the LED controller
 * @param on	non-zero to switch on
 * @retval 0	success
 */
METHOD int set {
	device_t dev;
	int on;
};

/**
 * @brief Read the current state.
 */
METHOD int get {
	device_t dev;
} DEFAULT led_get_default;

/**
 * @brief Find a controller for a given id.
 */
STATICMETHOD int match {
	uint32_t id;
};
