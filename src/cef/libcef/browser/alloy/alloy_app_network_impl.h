// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_LIBCEF_BROWSER_ALLOY_APP_NETWORK_IMPL_H_
#define ALLOY_LIBCEF_BROWSER_ALLOY_APP_NETWORK_IMPL_H_
#pragma once

#include <memory>

#include "cef/include/alloy/alloy_app_network.h"
#include "cef/libcef/browser/thread_util.h"

namespace alloy {

class AppRequest;

class AlloyAppRequestImpl final : public AlloyAppRequest {
 public:
  explicit AlloyAppRequestImpl(std::unique_ptr<AppRequest> request);
  ~AlloyAppRequestImpl() override;
  void Cancel() override;

 private:
  std::unique_ptr<AppRequest> request_;
  IMPLEMENT_REFCOUNTING_DELETE_ON_UIT(AlloyAppRequestImpl);
};

}  // namespace alloy

#endif  // ALLOY_LIBCEF_BROWSER_ALLOY_APP_NETWORK_IMPL_H_
