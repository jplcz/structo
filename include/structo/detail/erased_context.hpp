// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file erased_context.hpp
 * @brief The typed object behind a type-erased handle (`uart_ref`, `timer_ref`, ...), for the handle's table
 * entries only.
 *
 * A handle is Rust's `&dyn Trait`: a context pointer (`reloco::value_ptr<void>`) and a table of entries
 * (`reloco::static_ptr<const vtable>`, built from `s_vtbl<Backend>`). The handle's constructor stores both from
 * one `Backend &` it borrows (`RELOCO_LIFETIMEBOUND`), and only the entries of `s_vtbl<Backend>` receive that
 * context, so an entry may take the context back as a `Backend &`: that is `erased_as`. Not for other callers.
 */

#include <reloco/lifetime.hpp>

namespace structo::detail {

/** @brief In an entry of `s_vtbl<Backend>`: the `Backend` its handle was bound to. */
template <typename Backend> [[nodiscard]] Backend &erased_as(void *ctx RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("a handle stores ctx and the table of Backend's entries together, from one Backend & its "
                "constructor borrows; only those entries receive ctx") {
    return *static_cast<Backend *>(ctx);
  }
}

/** @brief `erased_as` for a handle that binds a `const Backend &`. */
template <typename Backend> [[nodiscard]] const Backend &erased_as(const void *ctx RELOCO_LIFETIMEBOUND) noexcept {
  RELOCO_UNSAFE("a handle stores ctx and the table of Backend's entries together, from one Backend & its "
                "constructor borrows; only those entries receive ctx") {
    return *static_cast<const Backend *>(ctx);
  }
}

} // namespace structo::detail
