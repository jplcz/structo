/* BEFORE: a hand-written ops table and dispatch helpers. */
#ifndef LED_H
#define LED_H
#include <errno.h>
#include <stddef.h>

struct led;
typedef struct led *led_t;

struct led_ops {
	int (*set)(led_t l, int on);
	int (*get)(led_t l);		/* optional: NULL means "not supported" */
	int (*match)(unsigned id);	/* no object: class-level */
};

struct led {
	const struct led_ops *ops;	/* every dispatch goes through this pointer */
	int state;
};

/* Dispatch helpers: NULL checks for optional members live here, by hand, at every call. */
static inline int LED_SET(led_t l, int on) { return l->ops->set(l, on); }
static inline int LED_GET(led_t l) { return l->ops->get ? l->ops->get(l) : 0; }
static inline int LED_MATCH(const struct led_ops *ops, unsigned id) { return ops->match(id); }

extern const struct led_ops gpio_led_ops, null_led_ops;
#define GPIO_LED_CLASS (&gpio_led_ops)

led_t gpio_led_new(void);
led_t null_led_new(void);
void led_free(led_t l);
#endif
