// Objects from reloco allocators (C++) and from C callbacks, through the drop-in <sys/kobj.h>.
#include <cstdio>
#include <cstdlib>
#include <sys/bus.h>

#include <reloco/default_allocator.hpp>

static int ping(kobj_t) { return 1; }
static struct kobjop_desc ping_desc = {0, {&ping_desc, (kobjop_t)kobj_error_method}};
static kobj_method_t methods[] = {{&ping_desc, (kobjop_t)ping}, {nullptr, nullptr}};
static struct kobj_class cls = {"ping", methods, sizeof(struct kobj), nullptr, 0, nullptr};

static int calls;
static void *c_alloc(void *, size_t size, size_t) { ++calls; return std::calloc(1, size); }
static void c_free(void *, void *p, size_t) { --calls; std::free(p); }

int main()
{
  // 1. reloco allocator_ref (any allocator; here the process default). The owner frees through it.
  {
    auto o = structo::kobj::create_owned(&cls, reloco::default_allocator());
    std::printf("reloco allocator: object %s\n", o ? "created" : "FAILED");
  }  // freed here

  // 2. C callbacks: the same allocator is remembered inside the block and used to free it.
  structo_allocator a = {c_alloc, c_free, nullptr};
  kobj_t p = structo_kobj_create(&cls, &a);
  std::printf("C allocator: live blocks=%d\n", calls);
  structo_kobj_destroy(p);
  std::printf("C allocator after destroy: live blocks=%d\n", calls);
  return 0;
}
