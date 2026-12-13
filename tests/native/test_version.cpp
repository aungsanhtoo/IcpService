#include "icp.hpp"

#include <gtest/gtest.h>

#include <thread>

TEST(CApi, VersionMatchesBuild) {
  EXPECT_STREQ(icp_version(), ICP_EXPECTED_VERSION);
  EXPECT_EQ(icp::version(), ICP_EXPECTED_VERSION);
}

TEST(CApi, LastErrorIsEmptyInitially) {
  // On a new thread: the last error is per thread, and earlier tests may have set it
  // on the main thread.
  std::thread([] { EXPECT_STREQ(icp_last_error(), ""); }).join();
}
