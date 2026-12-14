// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "third_party/blink/renderer/modules/mediastream/alloy_requested_devices.h"

#include <string>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace blink {
namespace {

// Valid media device IDs: 64 lowercase hex characters.
constexpr char kFirst[] =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr char kSecond[] =
    "1111111111111111111111111111111111111111111111111111111111111111";

TEST(AlloyRequestedDevicesTest, ExactValuesWinOverIdealOnes) {
  EXPECT_EQ((AlloyRequestedDevices{{kFirst}, true}),
            AlloyRequestedDevicesFor({kFirst}, {kSecond}));
  EXPECT_EQ((AlloyRequestedDevices{{kSecond, kFirst}, false}),
            AlloyRequestedDevicesFor({}, {kSecond, kFirst}));
  EXPECT_EQ(AlloyRequestedDevices(), AlloyRequestedDevicesFor({}, {}));
}

// A page may name any string; the browser rejects a message carrying an
// invalid device ID, so only valid ones are sent.
TEST(AlloyRequestedDevicesTest, KeepsOnlyValidDeviceIds) {
  EXPECT_EQ((AlloyRequestedDevices{{kFirst}, true}),
            AlloyRequestedDevicesFor({"not-a-device", kFirst}, {}));
  EXPECT_EQ((AlloyRequestedDevices{{}, true}),
            AlloyRequestedDevicesFor({"not-a-device"}, {kFirst}));
  EXPECT_EQ((AlloyRequestedDevices{{"default"}, false}),
            AlloyRequestedDevicesFor({}, {"default", std::string(64, 'G')}));
  const std::vector<std::string> many(kAlloyMaxRequestedDeviceIds + 5,
                                      kFirst);
  EXPECT_EQ(kAlloyMaxRequestedDeviceIds,
            AlloyRequestedDevicesFor({}, many).ids.size());
}

}  // namespace
}  // namespace blink
