/* AFTER, step 2: the dispatch helpers are generated; this header only declares the classes and constructors. */
#ifndef LED_H
#define LED_H
#include <sys/param.h>
#include <sys/kobj.h>
#include "led_if.h"	/* LED_SET(), LED_GET(), LED_MATCH(): same names the call sites already use */

extern struct kobj_class gpio_led_class, null_led_class;
#define GPIO_LED_CLASS (&gpio_led_class)

led_t gpio_led_new(void);
led_t null_led_new(void);
void led_free(led_t l);
#endif
