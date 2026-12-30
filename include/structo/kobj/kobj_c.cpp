// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// Implementation of the drop-in <sys/kobj.h> (compat/sys/kobj.h). Compile this file once into your program or
// library (CMake: target jplcz_structo_kobj_c); see docs/kobj-runtime.md. All memory comes from reloco allocators.

#include <errno.h>
#include <string.h>

#include <new>

#include <reloco/allocator.hpp>
#include <reloco/default_allocator.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mutex.hpp>

#include "compat/sys/kobj.h"

// This file implements the C ABI of compat/sys/kobj.h: raw pointers whose validity only the C caller can promise, so
// each function is unsafe (Rust's `unsafe extern "C" fn`) and says what it relies on. The checked C++ API is in the
// header.

namespace {

constexpr std::size_t block_align = 16;

// Bookkeeping stored in front of every block we allocate, so it can be freed through the same allocator.
struct holder {
    bool is_c;
    std::size_t total;
    reloco::allocator_ref ref;
    structo_allocator c;
};
constexpr std::size_t prefix = (sizeof(holder) + block_align - 1) / block_align * block_align;

kobjop_desc null_desc;
kobj_method_t null_method{&null_desc, nullptr};  // never equals a real descriptor, so a cache miss

reloco::mutex g_lock;  // guards class compilation and descriptor id assignment; never held across an allocator call
unsigned g_next_id = 1;


// Allocates `payload` zeroed bytes behind a holder; returns the payload or nullptr.
RELOCO_UNSAFE("the block is carved from raw memory: a holder is placed in front of the payload it returns")
void *alloc_with(const holder &src, std::size_t payload) noexcept {
  RELOCO_UNSAFE("the block is carved from raw memory: a holder is placed in front of the payload it returns") {
    const auto whole = reloco::checked_add<std::size_t>(prefix, payload);
    if (!whole)
        return nullptr;
    const std::size_t total = *whole;
    unsigned char *base = nullptr;
    if (src.is_c) {
        if (!src.c.alloc)
            return nullptr;
        base = static_cast<unsigned char *>(src.c.alloc(src.c.ctx, total, block_align));
    } else {
        auto r = src.ref.allocate(total, block_align);
        if (r)
            base = static_cast<unsigned char *>(r->ptr);
    }
    if (!base)
        return nullptr;
    memset(base, 0, total);
    holder *h = new (base) holder(src);
    h->total = total;
    return base + prefix;
  }
}

RELOCO_UNSAFE("payload came from alloc_with, which placed its holder in front of it")
void free_block(void *payload) noexcept {
  RELOCO_UNSAFE("payload came from alloc_with, which placed its holder in front of it") {
    unsigned char *base = static_cast<unsigned char *>(payload) - prefix;
    const holder h = *reinterpret_cast<holder *>(base);
    if (h.is_c) {
        if (h.c.free)
            h.c.free(h.c.ctx, base, h.total);
    } else {
        h.ref.deallocate(base, h.total);
    }
  }
}

holder from_ref(reloco::allocator_ref a RELOCO_LIFETIMEBOUND) noexcept { return holder{false, 0, a, {}}; }
RELOCO_UNSAFE("a is null or points at a structo_allocator the caller keeps alive")
holder from_c(const structo_allocator *a) noexcept {
  RELOCO_UNSAFE("a is null or points at a structo_allocator the caller keeps alive") {
    if (!a)
        return from_ref(reloco::default_allocator());
    return holder{true, 0, {}, *a};
  }
}

RELOCO_UNSAFE("cls is a kobj class: a method table ending in a null desc, base classes ending in null")
kobj_method_t *find_method(kobj_class_t cls, kobjop_desc_t desc) noexcept {
  RELOCO_UNSAFE("cls is a kobj class: a method table ending in a null desc, base classes ending in null") {
    for (kobj_method_t *m = cls->methods; m && m->desc; ++m)
        if (m->desc == desc)
            return m;
    if (cls->baseclasses)
        for (kobj_class_t *b = cls->baseclasses; *b; ++b)
            if (kobj_method_t *m = find_method(*b, desc))
                return m;
    return nullptr;
  }
}

RELOCO_UNSAFE("cls is a kobj class (see find_method); g_lock is held")
void register_ids(kobj_class_t cls) noexcept {
  RELOCO_UNSAFE("cls is a kobj class (see find_method); g_lock is held") { // g_lock held
    for (kobj_method_t *m = cls->methods; m && m->desc; ++m)
        if (m->desc->id == 0)
            m->desc->id = g_next_id++;
    if (cls->baseclasses)
        for (kobj_class_t *b = cls->baseclasses; *b; ++b)
            register_ids(*b);
  }
}

RELOCO_UNSAFE("ops is a block of sizeof(kobj_ops) the class keeps; g_lock is held")
void fill(kobj_class_t cls, kobj_ops_t ops) noexcept {
  RELOCO_UNSAFE("ops is a block of sizeof(kobj_ops) the class keeps; g_lock is held") {
    for (auto &e : ops->cache)
        e = &null_method;
    ops->cls = cls;
    register_ids(cls);
    __atomic_store_n(&cls->ops, ops, __ATOMIC_RELEASE);  // pairs with the unlocked check in compile()
  }
}

// The allocator is user code (it may take its own locks, or call back into kobj), so it never runs under g_lock:
// allocate first, then publish under the lock; if another thread compiled the class meanwhile, free our block.
RELOCO_UNSAFE("cls is a kobj class that lives as long as anything compiled for it")
int compile(kobj_class_t cls, const holder &a) noexcept {
  RELOCO_UNSAFE("cls is a kobj class that lives as long as anything compiled for it") {
    if (__atomic_load_n(&cls->ops, __ATOMIC_ACQUIRE))
        return 0;
    void *p = alloc_with(a, sizeof(kobj_ops));
    if (!p)
        return ENOMEM;
    g_lock.lock();
    const bool won = !cls->ops;
    if (won)
        fill(cls, static_cast<kobj_ops_t>(p));
    g_lock.unlock();
    if (!won)
        free_block(p);
    return 0;
  }
}

RELOCO_UNSAFE("cls is a kobj class (see compile); the block returned is freed with structo_kobj_destroy")
kobj_t create_with(kobj_class_t cls, const holder &a) noexcept {
  RELOCO_UNSAFE("cls is a kobj class (see compile); the block returned is freed with structo_kobj_destroy") {
    if (!cls || cls->size < sizeof(struct kobj) || compile(cls, a) != 0)
        return nullptr;
    void *p = alloc_with(a, cls->size);
    if (!p)
        return nullptr;
    kobj_t obj = static_cast<kobj_t>(p);
    obj->ops = cls->ops;
    __atomic_fetch_add(&cls->refs, 1u, __ATOMIC_RELAXED);
    return obj;
  }
}

RELOCO_UNSAFE("obj is a live kobj whose ops, when set, belong to a class still compiled")
void unbind(kobj_t obj) noexcept {
  RELOCO_UNSAFE("obj is a live kobj whose ops, when set, belong to a class still compiled") {
    if (obj->ops) {
        __atomic_fetch_sub(&obj->ops->cls->refs, 1u, __ATOMIC_RELAXED);
        obj->ops = nullptr;
    }
  }
}

}  // namespace

extern "C" {

RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") int kobj_error_method(void) { return ENXIO; }

RELOCO_UNSAFE("C ABI: cls and desc are valid kobj data, cep null or a cache slot of the caller")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
kobjop_t kobj_lookup_method(kobj_class_t cls, kobj_method_t **cep, kobjop_desc_t desc) {
  RELOCO_UNSAFE("C ABI: cls and desc are valid kobj data, cep null or a cache slot of the caller") {
    kobj_method_t *m = find_method(cls, desc);
    if (!m)
        m = &desc->deflt;  // the interface default (kobj_error_method when the .kif/.m has none)
    if (cep)
        __atomic_store_n(cep, m, __ATOMIC_RELAXED);
    return m->func;
  }
}

RELOCO_UNSAFE("C ABI: cls is a kobj class (see compile)")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") int kobj_class_compile(kobj_class_t cls) {
  RELOCO_UNSAFE("C ABI: cls is a kobj class (see compile)") {
    return compile(cls, from_ref(reloco::default_allocator()));
  }
}

RELOCO_UNSAFE("C ABI: cls is a kobj class, a null or a live structo_allocator")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
int structo_kobj_class_compile(kobj_class_t cls, const structo_allocator *a) {
  RELOCO_UNSAFE("C ABI: cls is a kobj class, a null or a live structo_allocator") { return compile(cls, from_c(a)); }
}

RELOCO_UNSAFE("C ABI: ops is static storage the class keeps")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
void kobj_class_compile_static(kobj_class_t cls, kobj_ops_t ops) {
  RELOCO_UNSAFE("C ABI: ops is static storage the class keeps") {
    g_lock.lock();
    if (!cls->ops)
        fill(cls, ops);
    g_lock.unlock();
  }
}

RELOCO_UNSAFE("C ABI: cls is a kobj class with no live instances")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") void kobj_class_free(kobj_class_t cls) {
  RELOCO_UNSAFE("C ABI: cls is a kobj class with no live instances") {
    void *dead = nullptr;
    g_lock.lock();
    if (cls->ops && __atomic_load_n(&cls->refs, __ATOMIC_RELAXED) == 0) {
        dead = cls->ops;  // only valid for caches made by kobj_class_compile (static ones are never freed here)
        cls->ops = nullptr;
    }
    g_lock.unlock();
    if (dead)
        free_block(dead);  // outside the lock: the allocator is user code
  }
}

RELOCO_UNSAFE("C ABI: obj points at cls->size bytes the caller owns")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") void kobj_init(kobj_t obj, kobj_class_t cls) {
  RELOCO_UNSAFE("C ABI: obj points at cls->size bytes the caller owns") {
    if (kobj_class_compile(cls) != 0)
        return;
    obj->ops = cls->ops;
    __atomic_fetch_add(&cls->refs, 1u, __ATOMIC_RELAXED);
  }
}

RELOCO_UNSAFE("C ABI: as kobj_init")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
void kobj_init_static(kobj_t obj, kobj_class_t cls) {
  RELOCO_UNSAFE("C ABI: as kobj_init") { kobj_init(obj, cls); }
}

RELOCO_UNSAFE("C ABI: cls is a kobj class")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
kobj_t kobj_create(kobj_class_t cls, struct malloc_type *, int) {
  RELOCO_UNSAFE("C ABI: cls is a kobj class") { return create_with(cls, from_ref(reloco::default_allocator())); }
}

RELOCO_UNSAFE("C ABI: cls is a kobj class, a null or a live structo_allocator")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
kobj_t structo_kobj_create(kobj_class_t cls, const structo_allocator *a) {
  RELOCO_UNSAFE("C ABI: cls is a kobj class, a null or a live structo_allocator") {
    return create_with(cls, from_c(a));
  }
}

RELOCO_UNSAFE("C ABI: obj came from kobj_create and is not used after")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo")
void kobj_delete(kobj_t obj, struct malloc_type *) {
  RELOCO_UNSAFE("C ABI: obj came from kobj_create and is not used after") { structo_kobj_destroy(obj); }
}

RELOCO_UNSAFE("C ABI: obj was set up by kobj_init")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") void kobj_uninit(kobj_t obj) {
  RELOCO_UNSAFE("C ABI: obj was set up by kobj_init") { unbind(obj); }
}

RELOCO_UNSAFE("C ABI: obj is null or came from a create and is not used after")
RELOCO_UNSAFE_ATTR("FreeBSD's kobj C API, defined once, by structo") void structo_kobj_destroy(kobj_t obj) {
  RELOCO_UNSAFE("C ABI: obj is null or came from a create and is not used after") {
    if (!obj)
        return;
    unbind(obj);
    free_block(obj);
  }
}

}  // extern "C"

namespace structo::kobj {

RELOCO_UNSAFE("cls is a kobj class; destroy the object with unsafe_destroy")
::kobj_t unsafe_create(::kobj_class_t cls, reloco::allocator_ref alloc) noexcept {
  RELOCO_UNSAFE("cls is a kobj class; destroy the object with unsafe_destroy") {
    return create_with(cls, from_ref(alloc));
  }
}

RELOCO_UNSAFE("cls is a kobj class that outlives its compiled cache")
int unsafe_class_compile(::kobj_class_t cls, reloco::allocator_ref alloc) noexcept {
  RELOCO_UNSAFE("cls is a kobj class that outlives its compiled cache") { return compile(cls, from_ref(alloc)); }
}

RELOCO_UNSAFE("obj came from unsafe_create and is not used after")
void unsafe_destroy(::kobj_t obj) noexcept {
  RELOCO_UNSAFE("obj came from unsafe_create and is not used after") { structo_kobj_destroy(obj); }
}

}  // namespace structo::kobj

