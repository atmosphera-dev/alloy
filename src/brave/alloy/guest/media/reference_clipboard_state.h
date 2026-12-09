// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_STATE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_STATE_H_

#include <cstdint>
#include <vector>

namespace alloy::reference {

class ClipboardCopyOrder {
 public:
  uint64_t BeginCopy() { return ++begun_; }
  bool CanPublish(uint64_t order) const { return order > published_; }
  void Published(uint64_t order) { published_ = order; }

 private:
  uint64_t begun_ = 0, published_ = 0;
};

template <typename Outgoing, typename Source>
void DetachClipboardSourceTransfers(std::vector<Outgoing>& writes, Source source) {
  for (auto& out : writes) if (out.source == source) out.source = nullptr;
}

template <typename Outgoing, typename Source>
void CancelClipboardSourceTransfers(std::vector<Outgoing>& writes, Source source,
                                    bool completed) {
  if (completed) DetachClipboardSourceTransfers(writes, source);
  else std::erase_if(writes, [source](const Outgoing& out) { return out.source == source; });
}

}  // namespace alloy::reference
#endif  // BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_CLIPBOARD_STATE_H_
