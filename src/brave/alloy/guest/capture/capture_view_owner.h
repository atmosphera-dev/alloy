// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_VIEW_OWNER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_VIEW_OWNER_H_

#include <memory>
#include <optional>
#include <set>

#include "base/callback_list.h"
#include "base/sequence_checker.h"
#include "brave/alloy/guest/session/view_referee.h"

namespace alloy::capture {

// One instance on UI per exact browser view, shared by all capture kinds.
// Neither a provider binding nor a picture epoch can mint a capture identity.
class CaptureViewOwner {
 public:
  using Document = uint64_t;
  struct Admission {
    guest::Owner owner;
    guest::ViewReferee::Ticket ticket;
  };

  CaptureViewOwner(uint64_t view, std::shared_ptr<guest::ViewReferee> referee);
  ~CaptureViewOwner();

  uint64_t view_id() const { return view_; }
  Document OpenDocument();
  bool IsLive(Document document) const;
  std::optional<Admission> Admit(Document document,
                                 guest::ViewReferee::Effect end);
  void RetireDocument(Document document);
  base::CallbackListSubscription ObserveDocumentRetirement(
      base::RepeatingCallback<void(Document)> callback);
  // The view is closing. Every capture kind ends with the view-closed reason
  // before any of its documents retire, and nothing new is admitted.
  void CloseView();
  base::CallbackListSubscription ObserveViewClosed(
      base::RepeatingClosure callback);
  // Decision (f): the view's catalog generation, advanced by every accepted
  // catalog of any kind (the app's SetDevices). A request reports the
  // generation its candidates were resolved against.
  uint64_t catalog_generation() const;
  void AdvanceCatalogGeneration();

  guest::ViewReferee& referee() const { return *referee_; }

 private:
  const uint64_t view_;
  const std::shared_ptr<guest::ViewReferee> referee_;
  std::set<Document> documents_;
  Document next_document_ = 0;
  uint64_t next_capture_ = 0;
  uint64_t catalog_generation_ = 0;
  base::RepeatingCallbackList<void(Document)> document_retired_;
  base::RepeatingClosureList view_closed_;
  bool closed_ = false;
  SEQUENCE_CHECKER(sequence_checker_);
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_VIEW_OWNER_H_
