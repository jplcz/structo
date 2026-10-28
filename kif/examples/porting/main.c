/* Shared by legacy/ and ported/: the call sites do not change when the driver moves to kif. */
#include <stdio.h>
#include "led.h"

int
main(void)
{
	led_t gpio = gpio_led_new();
	led_t null = null_led_new();

	printf("match gpio 7: %d\n", LED_MATCH(GPIO_LED_CLASS, 7));
	printf("match gpio 9: %d\n", LED_MATCH(GPIO_LED_CLASS, 9));
	LED_SET(gpio, 1);
	printf("gpio get: %d\n", LED_GET(gpio));
	LED_SET(null, 1);
	printf("null get: %d (no get implemented: default)\n", LED_GET(null));
	led_free(gpio);
	led_free(null);
	return (0);
}
