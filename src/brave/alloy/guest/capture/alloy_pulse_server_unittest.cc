// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <optional>
#include <string>
#include <vector>

#include "base/containers/flat_map.h"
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
        [this](const base::FilePath& path) {
          return paths_.contains(path) || configs_.contains(path);
        },
        [this](const base::FilePath& path, std::string* contents)
            -> base::FilePath {
          const auto config = configs_.find(path);
          if (config == configs_.end()) {
            return {};
          }
          *contents = config->second;
          return path;
        },
        [this](const base::FilePath& directory) {
          std::vector<base::FilePath> files;
          for (auto entry = configs_.rbegin(); entry != configs_.rend(); ++entry) {
            if (entry->first.DirName() == directory) {
              files.push_back(entry->first);
            }
          }
          return files;
        });
  }

  TestEnvironment environment_;
  base::flat_set<base::FilePath> paths_;
  base::flat_map<base::FilePath, std::string> configs_;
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
  configs_.emplace(base::FilePath("/config/pulse/client.conf"),
                   "default-server = tcp:server.invalid\n");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, HomeDefaultClientConfig) {
  environment_.values["HOME"] = "/home/client";
  configs_.emplace(base::FilePath("/home/client/.config/pulse/client.conf"),
                   "default-server = tcp:server.invalid\n");
  EXPECT_TRUE(HasServer());
  environment_.values["XDG_CONFIG_HOME"] = "";
  EXPECT_TRUE(HasServer());
  environment_.values["XDG_CONFIG_HOME"] = "/other";
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, HomeLegacyClientConfig) {
  environment_.values["HOME"] = "/home/client";
  environment_.values["XDG_CONFIG_HOME"] = "/other";
  configs_.emplace(base::FilePath("/home/client/.pulse/client.conf"),
                   "default-server = tcp:server.invalid\n");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, SystemConfigWithActiveServer) {
  auto& config = configs_[base::FilePath("/etc/pulse/client.conf")];
  config = "; default-server = tcp:example.invalid\n"
           "  # default-server = tcp:example.invalid\n"
           "autospawn = no\n"
           "default-server = # empty setting\n"
           "other-default-server = tcp:example.invalid\n";
  EXPECT_FALSE(HasServer());
  config += "\tdefault-server \t= tcp:server.invalid ; endpoint\r\n";
  EXPECT_TRUE(HasServer());
  config += "default-server = ; unset\n";
  EXPECT_FALSE(HasServer());
}

TEST_F(HasReachablePulseServerTest, SystemFragmentsInLexicalOrder) {
  configs_.emplace(base::FilePath("/etc/pulse/client.conf"),
                   "# default-server = tcp:ignored.invalid\n");
  configs_.emplace(base::FilePath("/etc/pulse/client.conf.d/10-comment.conf"),
                   "; default-server = tcp:ignored.invalid\n");
  configs_.emplace(base::FilePath("/etc/pulse/client.conf.d/20-empty.conf"), "");
  configs_.emplace(base::FilePath("/etc/pulse/client.conf.d/99-ignored.bak"),
                   "default-server = tcp:ignored.invalid\n");
  EXPECT_FALSE(HasServer());
  configs_.emplace(base::FilePath("/etc/pulse/client.conf.d/30-server.conf"),
                   "default-server = tcp:server.invalid\n");
  EXPECT_TRUE(HasServer());
  configs_.emplace(base::FilePath("/etc/pulse/client.conf.d/40-unset.conf"),
                   "default-server = ; unset\n");
  EXPECT_FALSE(HasServer());
}

TEST_F(HasReachablePulseServerTest, UserFragmentsWithRelativeInclude) {
  environment_.values["XDG_CONFIG_HOME"] = "/config";
  configs_.emplace(base::FilePath("/config/pulse/client.conf"), "");
  configs_.emplace(base::FilePath("/config/pulse/client.conf.d/10-endpoint.conf"),
                   "  .include choice.inc # relative to this fragment\n");
  auto& include =
      configs_[base::FilePath("/config/pulse/client.conf.d/choice.inc")];
  include = "; default-server = tcp:ignored.invalid\n";
  EXPECT_FALSE(HasServer());
  include = ".include choice.inc\n"
            ".include /endpoints/site.inc\n";
  configs_.emplace(base::FilePath("/endpoints/site.inc"),
                   "default-server = tcp:server.invalid\n");
  EXPECT_TRUE(HasServer());
}

TEST_F(HasReachablePulseServerTest, CommentOnlyUserConfig) {
  environment_.values["HOME"] = "/home/client";
  configs_.emplace(base::FilePath("/home/client/.config/pulse/client.conf"),
                   "# default-server = tcp:ignored.invalid\n");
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
