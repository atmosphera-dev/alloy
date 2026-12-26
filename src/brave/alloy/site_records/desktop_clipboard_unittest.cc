// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "ui/base/clipboard/alloy_desktop_clipboard.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/no_destructor.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/base/clipboard/clipboard.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/data_transfer_policy/data_transfer_endpoint.h"
#include "ui/base/ime/input_method.h"
#include "ui/display/types/native_display_delegate.h"
#include "ui/ozone/public/ozone_platform.h"
#include "ui/ozone/public/platform_screen.h"
#include "ui/ozone/public/system_input_injector.h"
#include "ui/platform_window/platform_window.h"
#include "ui/platform_window/platform_window_init_properties.h"
#include "url/gurl.h"

namespace ui {
namespace {

// The desktop: it keeps whatever it is offered.
class Desktop final : public PlatformClipboard {
 public:
  void OfferClipboardData(ClipboardBuffer buffer, const DataMap& data) override {
    offered[buffer] = data;
  }
  void RequestClipboardData(ClipboardBuffer buffer, const std::string& type,
                            RequestDataClosure done) override {
    const auto found = offered[buffer].find(type);
    std::move(done).Run(found == offered[buffer].end() ? nullptr : found->second);
  }
  void GetAvailableMimeTypes(ClipboardBuffer buffer, GetMimeTypesClosure done) override {
    std::vector<std::string> types;
    for (const auto& [type, data] : offered[buffer]) types.push_back(type);
    std::move(done).Run(types);
  }
  void IsSelectionOwner(ClipboardBuffer, IsSelectionOwnerClosure done) override {
    std::move(done).Run(owned);
  }
  void SetClipboardDataChangedCallback(ClipboardDataChangedCallback) override {}
  bool IsSelectionBufferAvailable() const override { return true; }

  // False once another program has copied something.
  bool owned = true;
  std::map<ClipboardBuffer, DataMap> offered;
};

class Platform final : public OzonePlatform {
 public:
  // Chromium allows one platform for each process.
  static Desktop& NewDesktop() {
    static base::NoDestructor<Platform> platform;
    platform->desktop_ = std::make_unique<Desktop>();
    return *platform->desktop_;
  }
  PlatformClipboard* GetPlatformClipboard() override { return desktop_.get(); }

  SurfaceFactoryOzone* GetSurfaceFactoryOzone() override { return nullptr; }
  OverlayManagerOzone* GetOverlayManager() override { return nullptr; }
  CursorFactory* GetCursorFactory() override { return nullptr; }
  InputController* GetInputController() override { return nullptr; }
  GpuPlatformSupportHost* GetGpuPlatformSupportHost() override { return nullptr; }
  std::unique_ptr<SystemInputInjector> CreateSystemInputInjector() override { return nullptr; }
  std::unique_ptr<PlatformWindow> CreatePlatformWindow(PlatformWindowDelegate*,
                                                       PlatformWindowInitProperties) override {
    return nullptr;
  }
  std::unique_ptr<display::NativeDisplayDelegate> CreateNativeDisplayDelegate() override {
    return nullptr;
  }
  std::unique_ptr<PlatformScreen> CreateScreen() override { return nullptr; }
  void InitScreen(PlatformScreen*) override {}
  std::unique_ptr<InputMethod> CreateInputMethod(ImeKeyEventDispatcher*,
                                                 gfx::AcceleratedWidget) override {
    return nullptr;
  }
  bool IsWindowCompositingSupported() const override { return false; }

 private:
  bool InitializeUI(const InitParams&) override { return true; }
  void InitializeGPU(const InitParams&) override {}
  std::unique_ptr<Desktop> desktop_;
};

class DesktopClipboardTest : public testing::Test {
 protected:
  void SetUp() override { Clipboard::DestroyClipboardForCurrentThread(); }
  void TearDown() override { Clipboard::DestroyClipboardForCurrentThread(); }
  // What a page's ClipboardHost does with a selection that has an image.
  static void Copy(const char* page) {
    ScopedClipboardWriter writer(ClipboardBuffer::kCopyPaste,
                                 std::make_unique<DataTransferEndpoint>(GURL(page)));
    writer.WriteText(u"copied");
    writer.WriteHTML(u"<b>copied</b>", std::string());
    SkBitmap image;
    image.allocN32Pixels(2, 2);
    image.eraseColor(SK_ColorBLUE);
    writer.WriteImage(image);
  }
  static std::u16string Text() {
    base::test::TestFuture<std::u16string> text;
    Clipboard::GetForCurrentThread()->ReadText(ClipboardBuffer::kCopyPaste, std::nullopt,
                                               text.GetCallback());
    return text.Get();
  }
  static std::optional<DataTransferEndpoint> Source() {
    base::test::TestFuture<std::optional<DataTransferEndpoint>> source;
    Clipboard::GetForCurrentThread()->GetSource(ClipboardBuffer::kCopyPaste, source.GetCallback());
    return source.Get();
  }

  base::test::TaskEnvironment tasks_;
  Desktop& desktop_ = Platform::NewDesktop();
};

TEST_F(DesktopClipboardTest, TheAddressOfTheCopiedPageStaysInTheApp) {
  Copy("https://visited.test/private?query");
  ASSERT_EQ(2u, desktop_.offered.size());
  for (const auto& [buffer, data] : desktop_.offered) {
    EXPECT_TRUE(data.contains(kMimeTypePlainText));
    for (const auto& [type, bytes] : data) {
      EXPECT_NE(kMimeTypeSourceUrl, type);
      EXPECT_EQ(std::string::npos, std::string(bytes->begin(), bytes->end()).find("visited.test")) << type;
    }
  }
  const auto& copied = desktop_.offered[ClipboardBuffer::kCopyPaste];
  EXPECT_TRUE(copied.contains(kMimeTypeHtml));
  EXPECT_TRUE(copied.contains(kMimeTypePng));
  // A paste inside the app still knows where the content comes from.
  EXPECT_EQ(u"copied", Text());
  ASSERT_TRUE(Source());
  EXPECT_EQ(GURL("https://visited.test/private?query"), *Source()->GetURL());
}

TEST_F(DesktopClipboardTest, TheAddressEndsWithTheNextCopyOfAnotherProgram) {
  Copy("https://visited.test/");
  desktop_.owned = false;
  desktop_.offered[ClipboardBuffer::kCopyPaste] = {{kMimeTypePlainText,
      base::MakeRefCounted<base::RefCountedBytes>(std::vector<uint8_t>{'n', 'e', 'w'})}};
  EXPECT_EQ(u"new", Text());
  EXPECT_FALSE(Source());
}

TEST(AlloyDesktopClipboardDataTest, OnlyTheAddressIsLeftOut) {
  const auto bytes = base::MakeRefCounted<base::RefCountedBytes>(std::vector<uint8_t>{'x'});
  const PlatformClipboard::DataMap content = {{kMimeTypePlainText, bytes}, {kMimeTypeUriList, bytes},
                                              {kMimeTypeMozillaUrl, bytes}};
  auto copied = content;
  EXPECT_EQ(content, AlloyDesktopClipboardData(copied));
  copied[kMimeTypeSourceUrl] = bytes;
  EXPECT_EQ(content, AlloyDesktopClipboardData(copied));
  EXPECT_TRUE(AlloyDesktopClipboardData({}).empty());
}

}  // namespace
}  // namespace ui
