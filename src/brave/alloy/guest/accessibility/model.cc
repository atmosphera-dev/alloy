// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/model.h"
#include <cmath>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
namespace alloy::guest::accessibility {
namespace {
bool Counter(const base::DictValue& value, const char* name, uint64_t* output) {
  const auto* text = value.FindString(name);
  return text && base::StringToUint64(*text, output);
}
bool Text(const base::DictValue& value, const char* name) {
  const auto* text = value.FindString(name);
  return text && base::IsStringUTF8(*text);
}
bool TextList(const base::DictValue& value, const char* name) {
  const auto* values = value.FindList(name);
  if (!values) return false;
  for (const auto& text : *values) if (!text.is_string() || !base::IsStringUTF8(text.GetString())) return false;
  return true;
}
bool Attributes(const base::DictValue& data) {
  for (const auto [key, value] : data) {
    if (!base::IsStringUTF8(key)) return false;
    if (value.is_bool() || value.is_int()) continue;
    if (value.is_double() && std::isfinite(value.GetDouble())) continue;
    if (value.is_string() && base::IsStringUTF8(value.GetString())) continue;
    if (!value.is_list()) return false;
    bool integers = true, strings = true;
    for (const auto& item : value.GetList()) {
      integers &= item.is_int();
      strings &= item.is_string() && base::IsStringUTF8(item.GetString());
    }
    if (!integers && !strings) return false;
  }
  return true;
}
// The four numbers of a rectangle from |first| on.
bool Bounds(const base::ListValue& values, size_t first) {
  if (first + 4 > values.size()) return false;
  for (size_t i = 0; i < 4; ++i) {
    const auto& value = values[first + i];
    if (!value.is_double() && !value.is_int()) return false;
    if (!std::isfinite(value.GetDouble()) || (i >= 2 && value.GetDouble() < 0)) return false;
  }
  return true;
}
bool Numbers(const base::ListValue& ids) {
  for (const auto& id : ids) if (!id.is_int() || id.GetInt() == 0) return false;
  return true;
}
bool ValidTreeData(const base::DictValue& tree) {
  uint64_t generation = 0;
  const auto* id = tree.FindString("id");
  const auto root = tree.FindInt("root");
  return id && !id->empty() && base::IsStringUTF8(*id) && tree.FindList("nodes") &&
      root && *root != 0 && tree.FindInt("focus") &&
      Counter(tree, "generation", &generation) && generation &&
      Text(tree, "parent") && Text(tree, "focused_tree") && tree.FindBool("loaded");
}
bool ValidElement(const base::DictValue& node) {
  uint64_t generation = 0;
  const auto id = node.FindInt("id");
  const auto* children = node.FindList("children");
  const auto* bounds = node.FindList("bounds");
  return id && *id != 0 && children && Numbers(*children) &&
      Counter(node, "generation", &generation) && generation &&
      Text(node, "role") && Text(node, "name") && Text(node, "value") &&
      Text(node, "description") && Text(node, "child_tree") &&
      TextList(node, "states") && TextList(node, "actions") &&
      node.FindBool("ignored") && node.FindBool("bounds_available") &&
      bounds && bounds->size() == 4 && Bounds(*bounds, 0) && node.FindDict("attributes") &&
      Attributes(*node.FindDict("attributes"));
}
}
std::optional<Model::Placed> Model::Put(base::Value element, Tree* into) {
  if (!element.is_dict() || !ValidElement(element.GetDict())) return std::nullopt;
  auto value = std::move(element).TakeDict();
  const int id = *value.FindInt("id");
  if (const auto& child = *value.FindString("child_tree"); child.empty()) into->hosted.erase(id);
  else into->hosted.insert_or_assign(id, child);
  std::vector<int> children;
  for (const auto& child : *value.FindList("children")) children.push_back(child.GetInt());
  const auto [place, added] = into->elements.try_emplace(id);
  const bool same_children = !added && place->second.children == children;
  place->second.value = std::move(value); place->second.children = std::move(children);
  return Placed{id, !added, same_children};
}
// Each element hangs in the tree, in one place, and none is missing.
bool Model::IsComplete(Tree* tree) {
  const uint64_t walk = ++tree->walks;
  size_t visited = 0;
  std::vector<int> work{*tree->data.FindInt("root")};
  while (!work.empty()) {
    const auto found = tree->elements.find(work.back()); work.pop_back();
    if (found == tree->elements.end() || found->second.walk == walk) return false;
    found->second.walk = walk; ++visited;
    work.insert(work.end(), found->second.children.begin(), found->second.children.end());
  }
  return visited == tree->elements.size();
}
bool Model::Replace(base::DictValue tree, Tree* into) {
  auto nodes = std::move(*tree.FindList("nodes"));
  tree.Remove("nodes");
  *into = {}; into->data = std::move(tree);
  into->elements.reserve(nodes.size());
  for (auto& node : nodes)
    if (const auto placed = Put(std::move(node), into); !placed || placed->had) return false;
  return IsComplete(into);
}
// In the order in which the documentation tells an app to do it.
bool Model::Change(base::DictValue tree, Tree* into, UnseenChanges* unseen) {
  const auto name = *tree.FindString("id");
  const auto* removed = tree.FindList("removed_nodes");
  const auto* moved = tree.FindList("moved");
  if (!removed || !Numbers(*removed) || !moved || moved->size() % 5 ||
      *tree.FindString("generation") != *into->data.FindString("generation")) return false;
  // Only another structure can make a complete tree incomplete.
  bool restructured = !removed->empty() || tree.FindInt("root") != into->data.FindInt("root");
  for (const auto& id : *removed) {
    if (!into->elements.erase(id.GetInt())) return false;
    into->hosted.erase(id.GetInt());
    if (unseen) unseen->ElementChanged(name, id.GetInt(), /*had=*/true, /*content=*/true);
  }
  std::set<int> changed;
  for (auto& node : *tree.FindList("nodes")) {
    const auto placed = Put(std::move(node), into);
    if (!placed || !changed.insert(placed->id).second) return false;
    restructured |= !placed->same_children;
    if (unseen) unseen->ElementChanged(name, placed->id, placed->had, /*content=*/true);
  }
  for (size_t i = 0; i < moved->size(); i += 5) {
    const auto& id = (*moved)[i];
    const auto found = id.is_int() ? into->elements.find(id.GetInt()) : into->elements.end();
    if (found == into->elements.end() || !Bounds(*moved, i + 1)) return false;
    base::ListValue bounds;
    for (size_t j = 1; j <= 4; ++j) bounds.Append((*moved)[i + j].Clone());
    found->second.value.Set("bounds", std::move(bounds));
    if (unseen) unseen->ElementChanged(name, found->first, /*had=*/true, /*content=*/false);
  }
  for (const char* field : {"partial", "removed_nodes", "moved", "nodes"}) tree.Remove(field);
  into->data = std::move(tree);
  return !restructured || IsComplete(into);
}
bool AllParentsEnd(const std::vector<std::string>& ids,
                   base::FunctionRef<const std::string*(const std::string&)> parent) {
  std::set<std::string> ended;
  for (const auto& id : ids) {
    std::set<std::string> way;
    for (const auto* next = &id; next && !ended.contains(*next); next = parent(*next))
      if (!way.insert(*next).second) return false;
    ended.merge(way);
  }
  return true;
}
Model::Result Model::Apply(const base::DictValue& update) {
  auto copy = update.Clone();
  return Adopt(copy);
}
Model::Result Model::Adopt(base::DictValue& update, UnseenChanges* unseen) {
  uint64_t sequence = 0, geometry = 0, document = 0, time = 0;
  auto snapshot = update.FindBool("snapshot");
  auto* changed = update.FindList("trees");
  auto scale = update.FindDouble("scale");
  if (!Counter(update, "sequence", &sequence) || !sequence ||
      !Counter(update, "geometry", &geometry) || !geometry ||
      !Counter(update, "document", &document) || !Counter(update, "capture_us", &time) ||
      !Text(update, "root_tree") ||
      !update.FindBool("view_focused") ||
      !snapshot || !changed || !scale || !std::isfinite(*scale) || *scale <= 0 ||
      !update.FindList("events")) return Refuse();
  if (sequence <= sequence_) return Result::kOld;
  if (!*snapshot && (!ready_ || sequence != sequence_ + 1)) return Refuse();
  // From here on the trees change in place. Nobody sees them before all is done, and
  // Refuse() leaves none of them.
  if (*snapshot) trees_.clear();
  if (const auto* removed = update.FindList("removed")) for (const auto& id : *removed) {
    if (!id.is_string()) return Refuse();
    if (trees_.erase(id.GetString()) && unseen) unseen->TreeReplaced(id.GetString(), /*had=*/true);
  }
  std::set<std::string> ids;
  for (auto& item : *changed) {
    if (!item.is_dict() || !ValidTreeData(item.GetDict())) return Refuse();
    auto tree = std::move(item).TakeDict();
    const auto id = *tree.FindString("id");
    if (!ids.insert(id).second) return Refuse();
    const auto* partial = tree.Find("partial");
    const auto held = trees_.find(id);
    if (partial && (!partial->is_bool() || !partial->GetBool() || *snapshot || held == trees_.end())) return Refuse();
    if (unseen && partial) unseen->TreeChanged(id);
    else if (unseen) unseen->TreeReplaced(id, held != trees_.end());
    auto& into = partial ? held->second : trees_[id];
    if (!(partial ? Change(std::move(tree), &into, unseen) : Replace(std::move(tree), &into))) return Refuse();
    if (const int focus = *into.data.FindInt("focus"); focus && !into.elements.contains(focus)) return Refuse();
  }
  // An unchanged tree can contradict a changed one, so all relations count.
  std::map<std::string, size_t> hosts;
  std::vector<std::string> all;
  for (const auto& [id, tree] : trees_) {
    all.push_back(id);
    for (const auto& [element, child] : tree.hosted) {
      const auto found = trees_.find(child);
      if (found != trees_.end() &&
          (*found->second.data.FindString("parent") != id || ++hosts[child] != 1)) return Refuse();
    }
  }
  if (!AllParentsEnd(all, [&](const std::string& id) {
        const auto* parent = trees_.at(id).data.FindString("parent");
        return trees_.contains(*parent) ? parent : nullptr;
      })) return Refuse();
  sequence_ = sequence; ready_ = true;
  return Result::kApplied;
}
Model::Result Model::Refuse() { Clear(); return Result::kResync; }
void Model::Clear() { ready_ = false; trees_.clear(); }
base::DictValue Model::Snapshot(const base::DictValue& context) const {
  std::vector<std::string> ids;
  for (const auto& [id, tree] : trees_) ids.push_back(id);
  auto result = Delta(context, ids);
  result.Set("snapshot", true);
  result.Remove("removed");
  return result;
}
base::DictValue Model::Delta(const base::DictValue& context, const std::vector<std::string>& ids) const {
  base::DictValue result;
  for (const auto [key, value] : context) if (key != "trees") result.Set(key, value.Clone());
  base::ListValue trees;
  for (const auto& id : ids) trees.Append(Whole(trees_.at(id)));
  result.Set("trees", std::move(trees));
  return result;
}
base::DictValue Model::Difference(const base::DictValue& context, const UnseenChanges& unseen) const {
  auto result = Delta(context, {});
  base::ListValue removed, trees;
  for (const auto& [id, changes] : unseen.trees()) {
    const auto tree = trees_.find(id);
    if (tree != trees_.end()) trees.Append(changes.whole ? Whole(tree->second) : Partial(tree->second, changes.elements));
    else if (changes.had) removed.Append(id);
  }
  result.Set("removed", std::move(removed));
  result.Set("trees", std::move(trees));
  return result;
}
base::DictValue Model::Partial(const Tree& tree, const std::map<int, UnseenChanges::Element>& elements) {
  base::ListValue nodes, removed, moved;
  for (const auto& [id, change] : elements) {
    const auto element = tree.elements.find(id);
    if (element == tree.elements.end()) {
      if (change.had) removed.Append(id);
    } else if (change.content) {
      nodes.Append(element->second.value.Clone());
    } else {
      moved.Append(id);
      for (const auto& number : *element->second.value.FindList("bounds")) moved.Append(number.Clone());
    }
  }
  auto result = tree.data.Clone();
  result.Set("partial", true);
  result.Set("removed_nodes", std::move(removed));
  result.Set("nodes", std::move(nodes));
  result.Set("moved", std::move(moved));
  return result;
}
// In the order in which the guest writes a whole tree.
base::DictValue Model::Whole(const Tree& tree) {
  auto result = tree.data.Clone();
  base::ListValue nodes;
  std::vector<int> work{*tree.data.FindInt("root")};
  while (!work.empty()) {
    const auto& node = tree.elements.at(work.back()); work.pop_back();
    work.insert(work.end(), node.children.begin(), node.children.end());
    nodes.Append(node.value.Clone());
  }
  result.Set("nodes", std::move(nodes));
  return result;
}
UpdateParts::Result UpdateParts::Add(uint64_t sequence, uint64_t total,
    uint64_t offset, const std::string& part, std::string* complete) {
  if (!complete || !sequence || !total || part.empty() || total > partial_.max_size() ||
      offset > total || part.size() > total - offset ||
      (!offset && !partial_.empty())) { Clear(); return Result::kResync; }
  if (!offset) { sequence_ = sequence; total_ = total; }
  if (sequence != sequence_ || total != total_ || offset != partial_.size()) {
    Clear(); return Result::kResync;
  }
  partial_ += part;
  if (partial_.size() < total_) return Result::kPending;
  *complete = std::move(partial_); Clear();
  return Result::kReady;
}
void UpdateParts::Clear() { partial_.clear(); sequence_ = total_ = 0; }
}  // namespace alloy::guest::accessibility
