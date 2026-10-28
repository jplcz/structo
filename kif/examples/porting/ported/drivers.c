#include <stdlib.h>
#include "led.h"

/* AFTER, step 3: the object starts with struct kobj instead of an ops pointer. */
struct led {
	struct kobj kobj;
	int state;
};

/* Implementations are the legacy functions, unchanged (the match signature gains the class argument). */
static int gpio_set(led_t l, int on) { l->state = on; return 0; }
static int gpio_get(led_t l) { return l->state; }
static int gpio_match(kobj_class_t cls, uint32_t id) { (void)cls; return id == 7 ? 0 : ENXIO; }

/* AFTER, step 4: the ops table becomes a kobj method table. */
static kobj_method_t gpio_methods[] = {
	KOBJMETHOD(led_set, gpio_set),
	KOBJMETHOD(led_get, gpio_get),
	KOBJMETHOD(led_match, gpio_match),
	KOBJMETHOD_END
};
DEFINE_CLASS_0(gpio_led, gpio_led_class, gpio_methods, sizeof(struct led));

static int null_set(led_t l, int on) { (void)l; (void)on; return 0; }
static int null_match(kobj_class_t cls, uint32_t id) { (void)cls; (void)id; return ENXIO; }

/* No 'get': the NULL check is gone, the interface default answers. */
static kobj_method_t null_methods[] = {
	KOBJMETHOD(led_set, null_set),
	KOBJMETHOD(led_match, null_match),
	KOBJMETHOD_END
};
DEFINE_CLASS_0(null_led, null_led_class, null_methods, sizeof(struct led));

led_t gpio_led_new(void) { return (led_t)kobj_create(&gpio_led_class, M_KOBJ, M_WAITOK); }
led_t null_led_new(void) { return (led_t)kobj_create(&null_led_class, M_KOBJ, M_WAITOK); }
void led_free(led_t l) { kobj_delete((kobj_t)l, M_KOBJ); }
