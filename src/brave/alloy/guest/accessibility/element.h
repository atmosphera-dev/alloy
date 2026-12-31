// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_ELEMENT_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_ELEMENT_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/values.h"
#include "ui/accessibility/ax_enums.mojom-shared.h"
#include "ui/accessibility/ax_node.h"
#include "ui/gfx/geometry/rect_f.h"

namespace alloy::guest::accessibility {
// What the app gets of an element. No |bounds|: they are not available.
base::DictValue WriteElement(const ui::AXNode& node, uint64_t generation,
                             const std::optional<gfx::RectF>& bounds);
base::ListValue WriteBounds(const gfx::RectF& bounds);

// What tells whether an element is still as it was sent: 64 bits for its bounds and 64 for
// everything else that WriteElement() writes. Both come from one description of an element,
// so what is sent is compared.
//
// Two different contents can have the same print. By chance that is one in 2^64 for each
// element that changed: at a million changes in every second, once in about 580,000 years.
// A page that knows the function can also bring it about. Either way the app keeps the old
// state of this one element, which such a page could show as well by not changing it.
// Whatever else changes in the element ends that, and so does a snapshot, for which nothing
// is compared: after Resync(), Resume(), new geometry or another document.
struct Print {
  uint64_t content = 0, bounds = 0;
  bool operator==(const Print&) const = default;
};
// Takes the prints of many elements with the same memory.
class Printer {
 public:
  Print Take(const ui::AXNode& node, uint64_t generation, const std::optional<gfx::RectF>& bounds);
  // The lists of an element that Chromium has in another form.
  struct Lists {
    std::vector<ax::mojom::State> states;
    std::vector<ax::mojom::Action> actions;
    std::vector<int> children;
  };

 private:
  std::string raw_;
  Lists lists_;
};
}  // namespace alloy::guest::accessibility
#endif
