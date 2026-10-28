/* Test stub: the kobj API surface the kif FreeBSD backend uses (not a working kobj). */
#ifndef STUB_SYS_KOBJ_H
#define STUB_SYS_KOBJ_H
#include <sys/param.h>
typedef int (*kobjop_t)(void);
struct kobjop_desc {
	unsigned id;
	struct { struct kobjop_desc *desc; kobjop_t func; } deflt;
};
struct kobj_ops { kobjop_t cache[1]; };
struct kobj { struct kobj_ops *ops; };
#define KOBJOPLOOKUP(OPS, OP) _m = (kobjop_t)(OPS)->cache[0]; (void)OP##_desc
kobjop_t kobj_lookup_method(kobj_class_t cls, kobjop_t *cep, struct kobjop_desc *desc);
int kobj_error_method(void);
#endif
