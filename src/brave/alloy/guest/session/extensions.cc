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
bool AttachExtensionSink(ExtensionSinks& sinks, uint64_t view, Feature feature,
                         std::shared_ptr<ExtensionSink> sink) {
  auto& slot = sinks[{view, feature}];
  if (slot && !sink->Replaces(slot.get())) return false;
  slot = std::move(sink);
  return true;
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

namespace {
char GuardBit(bool value) {
  return value ? '1' : '0';
}
}  // namespace

bool PackGuardTrafficSettings(const GuardTrafficSettings& settings,
                              std::string* payload) {
  std::string value;
  for (const auto& state : settings) {
    value += {GuardBit(state.enabled), GuardBit(state.managed),
              GuardBit(state.user_modifiable)};
  }
  *payload = std::move(value);
  return true;
}

bool UnpackGuardTrafficSettings(const std::string& payload,
                                GuardTrafficSettings* settings) {
  GuardTrafficSettings value;
  constexpr size_t kStateWidth = 3;
  if (payload.size() != value.size() * kStateWidth ||
      payload.find_first_not_of("01") != std::string::npos) {
    return false;
  }
  for (size_t index = 0; index < value.size(); ++index) {
    const size_t offset = index * kStateWidth;
    value[index] = {payload[offset] == '1', payload[offset + 1] == '1',
                    payload[offset + 2] == '1'};
  }
  *settings = value;
  return true;
}

bool PackGuardBlockEvent(const GuardBlockEvent& event, std::string* payload) {
  return PackFields(
      {std::to_string(event.subscription), std::to_string(event.delivery),
       std::to_string(event.traffic_class), std::to_string(event.reason),
       event.url_or_host, event.entry_point, std::to_string(event.dropped_before),
       std::to_string(event.view_id), std::to_string(event.document_id)},
      payload);
}

bool UnpackGuardBlockEvent(const std::string& payload, GuardBlockEvent* event) {
  std::vector<std::string> fields;
  GuardBlockEvent value;
  uint64_t traffic_class = 0, reason = 0, dropped = 0;
  if (!UnpackFields(payload, 9, &fields) ||
      !ParseUnsigned(fields[0], &value.subscription) || !value.subscription ||
      !ParseUnsigned(fields[1], &value.delivery) || !value.delivery ||
      !ParseUnsigned(fields[2], &traffic_class) ||
      traffic_class > kGuardUnknownTrafficClass ||
      !ParseUnsigned(fields[3], &reason) || reason > kGuardOtherBlockReason ||
      !ParseUnsigned(fields[6], &dropped) ||
      dropped > std::numeric_limits<uint32_t>::max() ||
      !ParseUnsigned(fields[7], &value.view_id) ||
      !ParseUnsigned(fields[8], &value.document_id)) {
    return false;
  }
  value.traffic_class = static_cast<uint32_t>(traffic_class);
  value.reason = static_cast<uint32_t>(reason);
  value.url_or_host = std::move(fields[4]);
  value.entry_point = std::move(fields[5]);
  value.dropped_before = static_cast<uint32_t>(dropped);
  *event = std::move(value);
  return true;
}

bool PackGuardParentalPolicy(const GuardParentalPolicy& policy,
                             std::string* payload) {
  std::string hosts;
  return !(policy.denied_classes & ~kGuardDenyClassMask) &&
         PackFields(policy.denied_hosts, &hosts) &&
         PackFields({std::to_string(policy.denied_classes),
                     std::to_string(policy.denied_hosts.size()),
                     std::move(hosts)},
                    payload);
}

bool UnpackGuardParentalPolicy(const std::string& payload,
                               GuardParentalPolicy* policy) {
  std::vector<std::string> fields;
  GuardParentalPolicy value;
  uint64_t mask = 0, count = 0;
  if (!UnpackFields(payload, 3, &fields) || !ParseUnsigned(fields[0], &mask) ||
      mask > kGuardDenyClassMask || !ParseUnsigned(fields[1], &count) ||
      count > fields[2].size() / 4 ||
      !UnpackFields(fields[2], static_cast<size_t>(count), &value.denied_hosts)) {
    return false;
  }
  value.denied_classes = static_cast<uint32_t>(mask);
  *policy = std::move(value);
  return true;
}

namespace {

void AppendReadiness(std::vector<std::string>& fields,
                     const status::ProviderReadiness& value) {
  fields.push_back(std::to_string(static_cast<unsigned>(value.state)));
  fields.push_back(std::to_string(value.generation));
  fields.push_back(value.version.value_or(""));
}

bool ReadProvider(const std::vector<std::string>& fields,
                  size_t offset,
                  status::ProviderReadiness* result) {
  uint64_t state = 0;
  if (!ParseUnsigned(fields[offset], &state) ||
      state > static_cast<unsigned>(status::DataState::kFailed) ||
      !ParseUnsigned(fields[offset + 1], &result->generation))
    return false;
  result->state = static_cast<status::DataState>(state);
  if (!fields[offset + 2].empty())
    result->version = fields[offset + 2];
  return true;
}

constexpr size_t kReadinessHeaderFields = 2;
constexpr size_t kProviderFields = 3;
constexpr size_t kDictionaryFields = 1 + kProviderFields;

}  // namespace

bool PackStatusReadiness(uint64_t subscription,
                         const status::DataReadinessSnapshot& data,
                         std::string* payload) {
  std::vector<std::string> fields;
  for (const auto& value : data.providers)
    AppendReadiness(fields, value);
  for (const auto& [language, value] : data.dictionaries) {
    fields.push_back(language);
    AppendReadiness(fields, value);
  }
  std::string body;
  return PackFields(fields, &body) &&
         PackFields({std::to_string(subscription),
                     std::to_string(data.dictionaries.size()), std::move(body)},
                    payload);
}

bool UnpackStatusReadiness(const std::string& payload,
                           uint64_t* subscription,
                           status::DataReadinessSnapshot* data) {
  std::vector<std::string> header;
  uint64_t id = 0;
  uint64_t count = 0;
  if (!UnpackFields(payload, kReadinessHeaderFields + 1, &header) ||
      !ParseUnsigned(header[0], &id) || !ParseUnsigned(header[1], &count) ||
      count > header[2].size() / (4 * kDictionaryFields)) {
    return false;
  }
  status::DataReadinessSnapshot value;
  std::vector<std::string> fields;
  if (!UnpackFields(header[2],
                    value.providers.size() * kProviderFields +
                        count * kDictionaryFields,
                    &fields))
    return false;
  size_t offset = 0;
  for (auto& provider : value.providers) {
    if (!ReadProvider(fields, offset, &provider))
      return false;
    offset += kProviderFields;
  }
  for (; offset < fields.size(); offset += kDictionaryFields) {
    status::ProviderReadiness dictionary;
    if (fields[offset].empty() ||
        !ReadProvider(fields, offset + 1, &dictionary) ||
        !value.dictionaries.emplace(fields[offset], std::move(dictionary)).second)
      return false;
  }
  *subscription = id;
  *data = std::move(value);
  return true;
}

bool PackStatusProtection(StatusProtection data, std::string* payload) {
  if (data.adblock_mode > 2 || data.fingerprint_mode > 2 ||
      data.cookie_blocking > 2 || data.embedded_state_scope > 2)
    return false;
  *payload = {GuardBit(data.shields_enabled), char('0' + data.adblock_mode),
              char('0' + data.fingerprint_mode), GuardBit(data.noscript_enabled),
              char('0' + data.cookie_blocking), GuardBit(data.adblock_data_ready),
              GuardBit(data.custom_filters_active),
              char('0' + data.embedded_state_scope)};
  return true;
}

bool UnpackStatusProtection(const std::string& payload, StatusProtection* data) {
  constexpr std::string_view limits = "12212112";
  if (payload.size() != limits.size())
    return false;
  for (size_t i = 0; i < limits.size(); ++i) {
    if (payload[i] < '0' || payload[i] > limits[i])
      return false;
  }
  *data = {payload[0] == '1', static_cast<uint8_t>(payload[1] - '0'),
           static_cast<uint8_t>(payload[2] - '0'), payload[3] == '1',
           static_cast<uint8_t>(payload[4] - '0'), payload[5] == '1',
           payload[6] == '1', static_cast<uint8_t>(payload[7] - '0')};
  return true;
}

std::optional<uint64_t> StatusSubscription::Replace(bool bound) {
  if (!next_)
    return std::nullopt;
  current_ = bound ? next_++ : 0;
  return current_;
}

bool StatusSubscription::Matches(uint64_t id) const {
  return id && id == current_;
}

void StatusSubscription::Retire() {
  current_ = 0;
  next_ = 0;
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
