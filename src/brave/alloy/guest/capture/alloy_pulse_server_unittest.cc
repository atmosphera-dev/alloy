// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <optional>
#include <string>

#include "base/containers/flat_set.h"
#include "base/environment.h"
#include "base/files/file_path.h"
#include "media/audio/linux/alloy_pulse_server.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace media {
namespace {

class TestEnvironment final : public base::Environment {
 public:
  std::optional<std::string> GetVar(base::cstring_view name) override {
    const auto entry = values.find(name.c_str());
    if (entry == values.end()) {
      return std::nullopt;
    }
    return entry->second;
  }

  base::EnvironmentMap values;
};

class HasReachablePulseServerTest : public testing::Test {
 protected:
  bool HasServer() {
    return HasReachablePulseServer(
        environment_,
        [this](const base::FilePath& path) { return paths_.contains(path); },
        [this](const base::FilePath& path, std::string* contents) {
          EXPECT_EQ(path, base::FilePath("/etc/pulse/client.conf"));
          if (!system_config_) {
            return false;
          }
          *contents = *system_config_;
          return true;
        });
  }

  TestEnvironment environment_;
  base::flat_set<base::FilePath> paths_;
  std::optional<std::string> system_config_;
};

TEST_F(HasReachablePulseServerTest, NoEndpoint) {
  EXPECT_FALSE(HasServer());
  environment_.values = {
      {"PULSE_SERVER", ""},
      {"PULSE_CLIENTCONFIG", ""},
      {"PULSE_RUNTIME_PATH", "/pulse-runtime"},
      {"XDG_RUNTIME_DIR", "/runtime"},
      {"XDG_CONFIG_HOME", "/config"},
  };
  EXPECT_FALSE(HasServer());
}

TEST_F(HasReachablePulseServerTest, ExplicitServer) {
  environment_.values["PULSE_SERVER"] = "unix:/custom/pulse/native";
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, ExplicitClientConfig) {
  environment_.values["PULSE_CLIENTCONFIG"] = "/custom/client.conf";
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, PulseRuntimeSocket) {
  environment_.values["PULSE_RUNTIME_PATH"] = "/pulse-runtime";
  paths_.emplace("/pulse-runtime/native");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, XdgRuntimeSocketAppearingLater) {
  environment_.values["XDG_RUNTIME_DIR"] = "/runtime";
  EXPECT_FALSE(HasServer());
  paths_.emplace("/runtime/pulse/native");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, XdgClientConfig) {
  environment_.values["XDG_CONFIG_HOME"] = "/config";
  paths_.emplace("/config/pulse/client.conf");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, HomeDefaultClientConfig) {
  environment_.values["HOME"] = "/home/client";
  paths_.emplace("/home/client/.config/pulse/client.conf");
  EXPECT_TRUE(HasServer());
  environment_.values["XDG_CONFIG_HOME"] = "";
  EXPECT_TRUE(HasServer());
  environment_.values["XDG_CONFIG_HOME"] = "/other";
  EXPECT_FALSE(HasServer());
}

TEST_F(HasReachablePulseServerTest, HomeLegacyClientConfig) {
  environment_.values["HOME"] = "/home/client";
  paths_.emplace("/home/client/.pulse/client.conf");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, SystemConfigWithActiveServer) {
  system_config_ = "; default-server = tcp:example.invalid\n"
                   "  # default-server = tcp:example.invalid\n"
                   "autospawn = no\n"
                   "default-server = # empty setting\n"
                   "other-default-server = tcp:example.invalid\n";
  EXPECT_FALSE(HasServer());
  *system_config_ += "\tdefault-server \t= tcp:server.invalid ; endpoint\r\n";
  EXPECT_TRUE(HasServer());
  *system_config_ += "default-server = ; unset\n";
  EXPECT_FALSE(HasServer());
}

TEST_F(HasReachablePulseServerTest, SystemSockets) {
  paths_.emplace("/run/pulse/native");
  EXPECT_TRUE(HasServer());
  paths_.clear();
  paths_.emplace("/var/run/pulse/native");
  EXPECT_TRUE(HasServer());
}

}  // namespace
}  // namespace media
