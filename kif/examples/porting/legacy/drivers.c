#include <stdlib.h>
#include "led.h"

static int gpio_set(led_t l, int on) { l->state = on; return 0; }
static int gpio_get(led_t l) { return l->state; }
static int gpio_match(unsigned id) { return id == 7 ? 0 : ENXIO; }

const struct led_ops gpio_led_ops = { gpio_set, gpio_get, gpio_match };

static int null_set(led_t l, int on) { (void)l; (void)on; return 0; }
static int null_match(unsigned id) { (void)id; return ENXIO; }

const struct led_ops null_led_ops = { null_set, NULL, null_match };

static led_t led_new(const struct led_ops *ops)
{
	led_t l = calloc(1, sizeof(*l));
	l->ops = ops;
	return l;
}

led_t gpio_led_new(void) { return led_new(&gpio_led_ops); }
led_t null_led_new(void) { return led_new(&null_led_ops); }
void led_free(led_t l) { free(l); }
