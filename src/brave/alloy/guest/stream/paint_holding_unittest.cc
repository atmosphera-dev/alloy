// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "base/command_line.h"
#include "base/test/scoped_command_line.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "components/input/input_router.h"
#include "components/input/render_input_router.h"
#include "content/browser/renderer_host/render_widget_host_impl.h"
#include "content/public/browser/render_frame_host.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/input/web_mouse_event.h"
#include "third_party/blink/public/common/switches.h"
#include "ui/events/base_event_utils.h"
#include "url/gurl.h"

namespace alloy::guest::stream {
namespace {
using Result = blink::mojom::InputEventResultState;

// The first input of a page whose first picture is still held back.
class GuestPaintHolding : public ChromeRenderViewHostTestHarness {
 protected:
  content::RenderWidgetHostImpl* NewPage() {
    NavigateAndCommit(GURL("https://paint-holding.test/"));
    auto* widget = content::RenderWidgetHostImpl::From(main_rfh()->GetRenderWidgetHost());
    // As it is right after a navigation, whatever the test view has painted.
    widget->input_router()->MakeInactiveForTesting();
    widget->InitializePaintHolding(/*active=*/true);
    return widget;
  }
  static bool Dropped(content::RenderWidgetHostImpl* widget) {
    const blink::WebMouseEvent press(blink::WebInputEvent::Type::kMouseDown, 0,
                                     ui::EventTimeForNow());
    return widget->GetRenderInputRouter()->FilterInputEvent(press, {}) == Result::kNoConsumerExists;
  }
};

TEST_F(GuestPaintHolding, ARegularViewDropsInputUntilThePaintHoldingEnds) {
  auto* widget = NewPage();
  EXPECT_TRUE(Dropped(widget));
  widget->InitializePaintHolding(/*active=*/false);
  EXPECT_FALSE(Dropped(widget));
}
TEST_F(GuestPaintHolding, AGuestViewKeepsItsInput) {
  base::test::ScopedCommandLine guest;
  guest.GetProcessCommandLine()->AppendSwitch(blink::switches::kAllowPreCommitInput);
  EXPECT_FALSE(Dropped(NewPage()));
}
}  // namespace
}  // namespace alloy::guest::stream
