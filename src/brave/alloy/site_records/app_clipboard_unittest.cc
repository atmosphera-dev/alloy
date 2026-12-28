// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "ui/ozone/public/alloy_app_clipboard.h"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/memory/raw_ref.h"
#include "base/strings/string_view_util.h"
#include "base/test/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace ui {
namespace {

constexpr auto kCopy = ClipboardBuffer::kCopyPaste;
constexpr auto kSelection = ClipboardBuffer::kSelection;

PlatformClipboard::Data Bytes(const std::string& text) {
  return base::MakeRefCounted<base::RefCountedBytes>(
      std::vector<uint8_t>(text.begin(), text.end()));
}

struct Desktop {
  std::map<ClipboardBuffer, std::map<std::string, std::string>> has;
  std::vector<std::pair<ClipboardBuffer, size_t>> copies;
};

class App final : public AlloyAppClipboard::App {
 public:
  explicit App(Desktop& desktop) : desktop_(desktop) {}
  void OnCopy(ClipboardBuffer buffer,
              const PlatformClipboard::DataMap& data) override {
    desktop_->copies.emplace_back(buffer, data.size());
  }
  std::vector<std::string> GetTypes(ClipboardBuffer buffer) override {
    std::vector<std::string> types;
    for (const auto& [type, _] : desktop_->has[buffer]) {
      types.push_back(type);
    }
    return types;
  }
  void Read(ClipboardBuffer buffer, const std::string& type,
            PlatformClipboard::RequestDataClosure callback) override {
    const auto& has = desktop_->has[buffer];
    auto found = has.find(type);
    std::move(callback).Run(found == has.end() ? nullptr : Bytes(found->second));
  }

 private:
  const raw_ref<Desktop> desktop_;
};

class AppClipboardTest : public testing::Test {
 public:
  AppClipboardTest() {
    clipboard_.SetClipboardDataChangedCallback(base::BindLambdaForTesting(
        [this](ClipboardBuffer buffer) { ++changes_[buffer]; }));
  }
  bool FromPage(ClipboardBuffer buffer) {
    bool result = false;
    clipboard_.IsSelectionOwner(
        buffer, base::BindLambdaForTesting([&](bool own) { result = own; }));
    return result;
  }
  std::vector<std::string> Types(ClipboardBuffer buffer) {
    std::vector<std::string> result;
    clipboard_.GetAvailableMimeTypes(
        buffer, base::BindLambdaForTesting(
                    [&](const std::vector<std::string>& types) { result = types; }));
    return result;
  }
  std::string Read(ClipboardBuffer buffer) {
    std::string result = "no answer";
    clipboard_.RequestClipboardData(
        buffer, "text/plain",
        base::BindLambdaForTesting([&](const PlatformClipboard::Data& data) {
          result = data ? std::string(base::as_string_view(*data)) : "nothing";
        }));
    return result;
  }

 protected:
  Desktop desktop_;
  AlloyAppClipboard clipboard_;
  std::map<ClipboardBuffer, int> changes_;
};

TEST_F(AppClipboardTest, CopiesStayInsideWithoutAnApp) {
  EXPECT_FALSE(clipboard_.Changed(kCopy));
  clipboard_.OfferClipboardData(kCopy, {{"text/plain", Bytes("page")}});
  EXPECT_TRUE(FromPage(kCopy));
  EXPECT_EQ(1, changes_[kCopy]);
  EXPECT_EQ("nothing", Read(kCopy));
  EXPECT_TRUE(Types(kCopy).empty());
}

TEST_F(AppClipboardTest, TheLatestCopyCountsInEachBuffer) {
  desktop_.has[kCopy]["text/plain"] = "desktop";
  clipboard_.SetApp(std::make_unique<App>(desktop_));
  EXPECT_FALSE(FromPage(kCopy));
  EXPECT_FALSE(FromPage(kSelection));
  EXPECT_EQ("desktop", Read(kCopy));
  EXPECT_EQ("nothing", Read(kSelection));
  EXPECT_EQ(std::vector<std::string>{"text/plain"}, Types(kCopy));

  clipboard_.OfferClipboardData(kCopy, {{"text/plain", Bytes("page")}});
  EXPECT_TRUE(FromPage(kCopy));
  EXPECT_FALSE(FromPage(kSelection));
  ASSERT_EQ(1u, desktop_.copies.size());
  EXPECT_EQ(std::make_pair(kCopy, size_t{1}), desktop_.copies[0]);

  const int before = changes_[kCopy];
  EXPECT_TRUE(clipboard_.Changed(kCopy));
  EXPECT_FALSE(FromPage(kCopy));
  EXPECT_EQ(before + 1, changes_[kCopy]);
}

TEST_F(AppClipboardTest, NothingStaysWhenTheAppGoes) {
  desktop_.has[kCopy]["text/plain"] = "desktop";
  clipboard_.SetApp(std::make_unique<App>(desktop_));
  clipboard_.OfferClipboardData(kSelection, {{"text/plain", Bytes("page")}});
  clipboard_.SetApp(nullptr);
  EXPECT_FALSE(FromPage(kCopy));
  EXPECT_FALSE(FromPage(kSelection));
  EXPECT_EQ("nothing", Read(kCopy));
  EXPECT_EQ(2, changes_[kCopy]);
}

}  // namespace
}  // namespace ui
