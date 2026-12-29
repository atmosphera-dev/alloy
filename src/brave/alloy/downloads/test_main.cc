// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <memory>

#include "base/check.h"
#include "base/files/scoped_temp_dir.h"
#include "base/memory/raw_ptr.h"
#include "base/test/launcher/unit_test_launcher.h"
#include "components/test/components_test_suite.h"
#include "content/public/common/content_client.h"
#include "content/public/test/test_content_browser_client.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {
// Verification builds demand a log of what the guard denies for every network context,
// also for the one that Chromium's tests make. Other builds ignore the path.
class BrowserClient final : public content::TestContentBrowserClient {
 public:
  explicit BrowserClient(const base::FilePath& log) : log_(log) {}
  bool ConfigureNetworkContextParams(content::BrowserContext* context, bool in_memory,
      const base::FilePath& partition, network::mojom::NetworkContextParams* params,
      cert_verifier::mojom::CertVerifierCreationParams* verifier) override {
    const bool result = TestContentBrowserClient::ConfigureNetworkContextParams(
        context, in_memory, partition, params, verifier);
    params->alloy_guard_log_path = log_;
    return result;
  }

 private:
  const base::FilePath log_;
};

// Comes after the listener of Chromium's suite, which sets the usual client for each test.
class GuardLog final : public testing::EmptyTestEventListener {
 public:
  void OnTestStart(const testing::TestInfo&) override {
    CHECK(directory_.CreateUniqueTempDir());
    client_ = std::make_unique<BrowserClient>(directory_.GetPath().AppendASCII("guard.log"));
    usual_ = content::SetBrowserClientForTesting(client_.get());
  }
  void OnTestEnd(const testing::TestInfo&) override {
    content::SetBrowserClientForTesting(usual_);
    usual_ = nullptr;
    client_.reset();
    CHECK(directory_.Delete());
  }

 private:
  base::ScopedTempDir directory_;
  std::unique_ptr<BrowserClient> client_;
  raw_ptr<content::ContentBrowserClient> usual_ = nullptr;
};
}  // namespace

int main(int argc, char** argv) {
  auto run = GetLaunchCallback(argc, argv);
  testing::UnitTest::GetInstance()->listeners().Append(new GuardLog);
  return base::LaunchUnitTests(argc, argv, std::move(run));
}
