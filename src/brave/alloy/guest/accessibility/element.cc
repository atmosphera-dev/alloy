// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/element.h"

#include <bit>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/hash/hash.h"
#include "base/strings/string_number_conversions.h"
#include "ui/accessibility/ax_enum_util.h"
#include "ui/accessibility/ax_node_data.h"

namespace alloy::guest::accessibility {
namespace {
// The values whose bits are set, from |first| on.
template <typename Enum>
void Collect(uint64_t bits, int first, std::vector<Enum>* values) {
  values->clear();
  bits &= (uint64_t{2} << static_cast<int>(Enum::kMaxValue)) - (uint64_t{1} << first);
  for (; bits; bits &= bits - 1) values->push_back(static_cast<Enum>(std::countr_zero(bits)));
}
// The one list of what is sent, all but the bounds. |out| writes it or takes its print. A
// name is a text of Alloy, or an enum of Chromium that has one.
template <typename Out>
void Describe(const ui::AXNode& node, uint64_t generation, bool bounds_available,
              Printer::Lists& lists, Out& out) {
  using Text = ax::mojom::StringAttribute;
  const auto& data = node.data();
  out.Value("id", node.id());
  out.Value("generation", generation);
  out.Value("role", data.role);
  out.Value("name", data.GetStringAttribute(Text::kName));
  out.Value("value", data.GetStringAttribute(Text::kValue));
  out.Value("description", data.GetStringAttribute(Text::kDescription));
  out.Value("child_tree", data.GetStringAttribute(Text::kChildTreeId));
  out.Value("ignored", node.IsIgnored());
  out.Value("bounds_available", bounds_available);
  Collect(data.state.value(), 0, &lists.states);
  out.Value("states", lists.states);
  Collect(data.actions, 1, &lists.actions);
  out.Value("actions", lists.actions);
  lists.children.clear();
  for (const ui::AXNode* child : node.children()) lists.children.push_back(child->id());
  out.Value("children", lists.children);
  out.Open("attributes");
  for (const auto& [attribute, value] : data.string_attributes) out.Value(attribute, value);
  for (const auto& [attribute, value] : data.int_attributes) out.Value(attribute, value);
  for (const auto& [attribute, value] : data.float_attributes) out.Value(attribute, value);
  data.bool_attributes.ForEach([&out](ax::mojom::BoolAttribute attribute, bool value) { out.Value(attribute, value); });
  for (const auto& [attribute, values] : data.intlist_attributes) out.Value(attribute, values);
  for (const auto& [attribute, values] : data.stringlist_attributes) out.Value(attribute, values);
  out.Close();
}

class Writer {
 public:
  template <typename Name, typename T>
  void Value(Name name, const T& value) { into_->Set(Text(name), Written(value)); }
  void Open(const char* name) { into_ = &whole_.Set(name, base::DictValue())->GetDict(); }
  void Close() { into_ = &whole_; }
  base::DictValue Finish() { return std::move(whole_); }

 private:
  static std::string_view Text(const char* name) { return name; }
  template <typename Enum> requires std::is_enum_v<Enum>
  static std::string_view Text(Enum name) { return ui::ToString(name); }
  static base::Value Written(uint64_t value) { return base::Value(base::NumberToString(value)); }
  template <typename T>
  static base::Value Written(const T& value) {
    if constexpr (std::is_enum_v<T>) return base::Value(ui::ToString(value));
    else return base::Value(value);
  }
  template <typename T>
  static base::Value Written(const std::vector<T>& values) {
    base::ListValue list;
    for (const auto& value : values) list.Append(Written(value));
    return base::Value(std::move(list));
  }
  base::DictValue whole_;
  base::DictValue* into_ = &whole_;
};

// The fields are always the same ones in the same order, so they need no names. An attribute
// goes in with its kind and number, and each text and list with its length, so none can be
// taken for another.
class Digest {
 public:
  explicit Digest(std::string& raw) : raw_(raw) {}
  template <typename Name, typename T>
  void Value(Name name, const T& value) {
    if constexpr (std::is_enum_v<Name>) Add(uint64_t{Kind(name)} << 32 | static_cast<uint32_t>(name));
    Add(value);
  }
  void Open(const char*) {}
  void Close() {}
  uint64_t Finish() const { return base::FastHash(std::string_view(raw_).substr(0, size_)); }

 private:
  static constexpr uint32_t Kind(ax::mojom::StringAttribute) { return 1; }
  static constexpr uint32_t Kind(ax::mojom::IntAttribute) { return 2; }
  static constexpr uint32_t Kind(ax::mojom::FloatAttribute) { return 3; }
  static constexpr uint32_t Kind(ax::mojom::BoolAttribute) { return 4; }
  static constexpr uint32_t Kind(ax::mojom::IntListAttribute) { return 5; }
  static constexpr uint32_t Kind(ax::mojom::StringListAttribute) { return 6; }
  void Add(uint64_t value) { std::memcpy(Room(sizeof(value)), &value, sizeof(value)); }
  void Add(int value) { Add(static_cast<uint64_t>(value)); }
  void Add(bool value) { Add(uint64_t{value}); }
  void Add(float value) { Add(uint64_t{std::bit_cast<uint32_t>(value)}); }
  template <typename Enum> requires std::is_enum_v<Enum>
  void Add(Enum value) { Add(static_cast<uint64_t>(value)); }
  void Add(const std::string& text) {
    Add(uint64_t{text.size()});
    if (!text.empty()) std::memcpy(Room(text.size()), text.data(), text.size());
  }
  template <typename T>
  void Add(const std::vector<T>& values) {
    Add(uint64_t{values.size()});
    for (const auto& value : values) Add(value);
  }
  char* Room(size_t size) {
    if (raw_.size() - size_ < size) raw_.resize(2 * raw_.size() + size);
    char* place = raw_.data() + size_;
    size_ += size;
    return place;
  }
  std::string& raw_;  // Only the first |size_| bytes count.
  size_t size_ = 0;
};
}  // namespace

base::ListValue WriteBounds(const gfx::RectF& bounds) {
  base::ListValue result;
  result.Append(bounds.x()); result.Append(bounds.y());
  result.Append(bounds.width()); result.Append(bounds.height());
  return result;
}
base::DictValue WriteElement(const ui::AXNode& node, uint64_t generation,
                             const std::optional<gfx::RectF>& bounds) {
  Writer writer;
  Printer::Lists lists;
  Describe(node, generation, bounds.has_value(), lists, writer);
  auto element = writer.Finish();
  element.Set("bounds", WriteBounds(bounds.value_or(gfx::RectF())));
  return element;
}
Print Printer::Take(const ui::AXNode& node, uint64_t generation, const std::optional<gfx::RectF>& bounds) {
  Digest digest(raw_);
  Describe(node, generation, bounds.has_value(), lists_, digest);
  const auto place = bounds.value_or(gfx::RectF());
  const float values[] = {place.x(), place.y(), place.width(), place.height()};
  return {digest.Finish(), base::FastHash(std::string_view(reinterpret_cast<const char*>(values), sizeof(values)))};
}
}  // namespace alloy::guest::accessibility
