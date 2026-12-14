// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/extensions.h"

#include <charconv>
#include <limits>
#include <utility>

namespace alloy::guest {
bool ExtensionReplies::Add(uint64_t id, Pending pending) {
  if (!id || pending_.contains(id)) {
    if (pending.completion) pending.completion(ProviderResult::kFailed, 0, {});
    return false;
  }
  pending_.emplace(id, std::move(pending));
  return true;
}
ExtensionReplies::Match ExtensionReplies::Take(uint64_t id, Owner owner,
                                               Feature feature, Pending* pending) {
  auto found = pending_.find(id);
  if (found == pending_.end()) return Match::kUnknown;
  if (found->second.owner != owner || found->second.feature != feature)
    return Match::kInvalid;
  *pending = std::move(found->second);
  pending_.erase(found);
  return Match::kReady;
}
ProviderResult SettleExtensionReply(const ExtensionReplies::Pending& pending,
                                    ProviderResult result, bool owner_current,
                                    bool view_live) {
  const bool current = pending.view_scoped ? view_live : owner_current;
  return current || result == ProviderResult::kRetired ? result
                                                       : ProviderResult::kCancelled;
}
void ExtensionReplies::Cancel() {
  auto pending = std::move(pending_);
  pending_.clear();
  for (auto& [id, value] : pending)
    if (value.completion) value.completion(ProviderResult::kCancelled, 0, {});
}
bool ParseUnsigned(const std::string& text, uint64_t* value) {
  if (text.empty()) return false;
  auto parsed = std::from_chars(text.data(), text.data() + text.size(), *value);
  return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
}
bool ParseSigned(const std::string& text, int64_t* value) {
  if (text.empty()) return false;
  auto parsed = std::from_chars(text.data(), text.data() + text.size(), *value);
  return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
}
bool DetachExtensionSink(ExtensionSinks& sinks, uint64_t view, Feature feature,
                         const ExtensionSink* sink) {
  const auto found = sinks.find({view, feature});
  if (!sink || found == sinks.end() || found->second.get() != sink) return false;
  sinks.erase(found);
  return true;
}
ViewEnd ViewEndForCancelReason(std::string_view reason) {
  // Only a lost guest connection is a disconnect; every other cancel is the
  // view (or its session) closing.
  return reason == "failed" ? ViewEnd::kDisconnected : ViewEnd::kClosed;
}

bool PackExtension(const ExtensionRequest& request, std::string* payload) {
  return PackFields({std::to_string(static_cast<int>(request.feature)),
                     std::to_string(request.id), request.operation,
                     request.payload}, payload);
}
bool FitsExtensionEnvelope(Feature feature,
                           std::string_view operation,
                           const std::string& payload) {
  std::string framed;
  return PackExtension(
      {feature, std::numeric_limits<uint64_t>::max(), std::string(operation),
       payload},
      &framed);
}
bool UnpackExtension(const std::string& payload, ExtensionRequest* request) {
  std::vector<std::string> fields;
  uint64_t feature = 0, id = 0;
  if (!UnpackFields(payload, 4, &fields) ||
      !ParseUnsigned(fields[0], &feature) || feature >= kFeatureNames.size() ||
      !ParseUnsigned(fields[1], &id) || fields[2].empty())
    return false;
  *request = {static_cast<Feature>(feature), id, std::move(fields[2]),
              std::move(fields[3])};
  return true;
}
bool MatchesResourcePair(const stream::Resource& resource,
                         Owner owner,
                         const ExtensionRequest& call,
                         size_t expected_handles) {
  ExtensionRequest pairing;
  return resource.envelope.owner == owner &&
         resource.handles.size() == expected_handles &&
         UnpackExtension(resource.envelope.payload, &pairing) &&
         pairing.feature == call.feature && pairing.id == call.id &&
         pairing.operation == call.operation && pairing.payload.empty();
}
bool PackExtensionReply(const ExtensionResponse& response, std::string* payload) {
  return PackFields({std::to_string(static_cast<int>(response.feature)),
                     std::to_string(response.id),
                     std::to_string(static_cast<int>(response.result)),
                     std::to_string(response.completed_us), response.payload}, payload);
}
bool UnpackExtensionReply(const std::string& payload, ExtensionResponse* response) {
  std::vector<std::string> fields;
  uint64_t feature = 0, id = 0, result = 0, time = 0;
  if (!UnpackFields(payload, 5, &fields) ||
      !ParseUnsigned(fields[0], &feature) || feature >= kFeatureNames.size() ||
      !ParseUnsigned(fields[1], &id) || !id ||
      !ParseUnsigned(fields[2], &result) || result > static_cast<uint64_t>(ProviderResult::kRetired) ||
      !ParseUnsigned(fields[3], &time)) return false;
  *response = {static_cast<Feature>(feature), id, static_cast<ProviderResult>(result),
               time, std::move(fields[4])};
  return true;
}
}  // namespace alloy::guest
