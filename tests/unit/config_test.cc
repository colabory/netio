#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "netio/base/config.h"

namespace netio {
namespace {

TEST(ConfigTest, LoadTextParsesSectionsCommentsAndPairs) {
  const char* kText = R"(
# comment
; another comment

[server]
workers = 4
listen = "127.0.0.1:9000"

[connection]
write_high_watermark = 1048576
backpressure_policy = reject

[obs]
metrics_enabled = true
tracing_sample_rate = 0.01
)";
  Config cfg;
  ASSERT_TRUE(cfg.LoadText(kText).ok());
  EXPECT_EQ(cfg.GetInt("server.workers").value(), 4);
  EXPECT_EQ(cfg.GetString("server.listen").value(), "127.0.0.1:9000");
  EXPECT_EQ(cfg.GetInt("connection.write_high_watermark").value(), 1048576);
  EXPECT_EQ(cfg.GetString("connection.backpressure_policy").value(), "reject");
  EXPECT_TRUE(cfg.GetBool("obs.metrics_enabled").value());
  EXPECT_DOUBLE_EQ(cfg.GetDouble("obs.tracing_sample_rate").value(), 0.01);
}

TEST(ConfigTest, FullKeysWithoutSectionWork) {
  Config cfg;
  ASSERT_TRUE(cfg.LoadText("server.workers = 8\n").ok());
  EXPECT_EQ(cfg.GetInt("server.workers").value(), 8);
}

TEST(ConfigTest, InvalidLineRejected) {
  Config cfg;
  const auto r = cfg.LoadText("this line has no equals\n");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(ConfigTest, MissingAndMalformedValuesReturnErrors) {
  Config cfg;
  ASSERT_TRUE(cfg.LoadText("a = 42\nb = notanumber\nc = maybe\n").ok());
  EXPECT_FALSE(cfg.GetInt("missing").ok());
  EXPECT_FALSE(cfg.GetInt("b").ok());
  EXPECT_EQ(cfg.GetInt("b").error().code, ErrorCode::kInvalidArgument);
  EXPECT_FALSE(cfg.GetBool("c").ok());
  EXPECT_TRUE(cfg.Contains("a"));
  EXPECT_FALSE(cfg.Contains("missing"));
}

TEST(ConfigTest, BoolVariants) {
  Config cfg;
  ASSERT_TRUE(cfg.LoadText("t1 = true\nt2 = 1\nt3 = YES\nt4 = on\nf1 = false\nf2 = 0\n"
                           "f3 = no\nf4 = OFF\n")
                  .ok());
  EXPECT_TRUE(cfg.GetBool("t1").value());
  EXPECT_TRUE(cfg.GetBool("t2").value());
  EXPECT_TRUE(cfg.GetBool("t3").value());
  EXPECT_TRUE(cfg.GetBool("t4").value());
  EXPECT_FALSE(cfg.GetBool("f1").value());
  EXPECT_FALSE(cfg.GetBool("f2").value());
  EXPECT_FALSE(cfg.GetBool("f3").value());
  EXPECT_FALSE(cfg.GetBool("f4").value());
}

TEST(ConfigTest, EnvOverridesFileButNotExplicitSet) {
  Config cfg;
  ASSERT_TRUE(cfg.LoadText("[server]\nworkers = 4\n").ok());
  cfg.EnableEnvOverrides(true);
  ::setenv("NETIO_SERVER_WORKERS", "8", 1);
  EXPECT_EQ(cfg.GetInt("server.workers").value(), 8);  // 环境变量 > 文件

  cfg.Set("server.workers", "16");
  EXPECT_EQ(cfg.GetInt("server.workers").value(), 16);  // 显式 Set > 环境变量

  Config cfg2;
  ASSERT_TRUE(cfg2.LoadText("[server]\nworkers = 4\n").ok());
  EXPECT_EQ(cfg2.GetInt("server.workers").value(), 4);  // 默认不读环境变量
  ::unsetenv("NETIO_SERVER_WORKERS");
}

TEST(ConfigTest, GetOrReturnsDefaultWhenMissing) {
  Config cfg;
  cfg.Set("x", "7");
  EXPECT_EQ(cfg.GetOr<std::int64_t>("x", 0), 7);
  EXPECT_EQ(cfg.GetOr<std::int64_t>("missing", 99), 99);
  EXPECT_EQ(cfg.GetOr<std::string>("missing", "fallback"), "fallback");
  EXPECT_TRUE(cfg.GetOr<bool>("missing", true));
  EXPECT_DOUBLE_EQ(cfg.GetOr<double>("missing", 1.5), 1.5);
}

TEST(ConfigTest, WatchAndUpdateTriggersCallbacks) {
  Config cfg;
  cfg.Set("log.level", "info");
  std::vector<std::string> seen;
  cfg.Watch("log.level", [&](const std::string& v) { seen.push_back("a:" + v); });
  cfg.Watch("log.level", [&](const std::string& v) { seen.push_back("b:" + v); });
  cfg.Watch("other.key", [&](const std::string& v) { seen.push_back("other:" + v); });

  cfg.Update("log.level", "debug");
  EXPECT_EQ(cfg.GetString("log.level").value(), "debug");
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[0], "a:debug");
  EXPECT_EQ(seen[1], "b:debug");

  cfg.Update("other.key", "x");
  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[2], "other:x");
}

TEST(ConfigTest, LoadFileReadsAndMissingFileFails) {
  const std::string path = "/tmp/netio_config_test.conf";
  {
    std::ofstream out(path);
    out << "[server]\nworkers = 3\n";
  }
  Config cfg;
  ASSERT_TRUE(cfg.LoadFile(path).ok());
  EXPECT_EQ(cfg.GetInt("server.workers").value(), 3);

  Config missing;
  const auto r = missing.LoadFile("/tmp/netio_config_no_such_file.conf");
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kSystemError);
}

}  // namespace
}  // namespace netio
