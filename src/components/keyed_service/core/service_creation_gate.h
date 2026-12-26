// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef COMPONENTS_KEYED_SERVICE_CORE_SERVICE_CREATION_GATE_H_
#define COMPONENTS_KEYED_SERVICE_CORE_SERVICE_CREATION_GATE_H_

#include "base/functional/callback.h"
#include "base/supports_user_data.h"
#include "components/keyed_service/core/keyed_service_export.h"

// Immutable lifecycle input supplied by the owner of a native context/key.
// Factories do not know the consumer, its keys, or how admission is decided.
// It gates new construction; already-created services remain available for
// in-flight native construction/teardown, whose external operations are gated
// by their original owners separately.
class KEYED_SERVICE_EXPORT ServiceCreationGate final : public base::SupportsUserData::Data {
 public:
  using Callback = base::RepeatingCallback<bool()>;
  static void Attach(base::SupportsUserData& context, Callback callback, Callback files_open = {});
  // May a service of this context be built? Yes for as long as the context lives.
  static bool Allows(const base::SupportsUserData& context);
  static bool Allows(const Callback& callback);
  // May a page of this context still get something new from outside it: start a
  // program, a permission, a capture, a native grant? No as soon as damage has closed
  // the files of its profile, although its services go on until its pages have ended.
  // Never waits, so any check on browser UI may ask.
  static bool AllowsNewGrants(const base::SupportsUserData& context);
 private:
  ServiceCreationGate(Callback callback, Callback files_open);
  const Callback callback_;
  // Empty for a context without files of its own.
  const Callback files_open_;
};
#endif
