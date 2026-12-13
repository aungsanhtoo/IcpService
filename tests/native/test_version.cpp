#include "icp.hpp"

#include <gtest/gtest.h>

TEST(CApi, VersionMatchesBuild) {
  EXPECT_STREQ(icp_version(), ICP_EXPECTED_VERSION);
  EXPECT_EQ(icp::version(), ICP_EXPECTED_VERSION);
}

TEST(CApi, LastErrorIsEmptyInitially) {
  EXPECT_STREQ(icp_last_error(), "");
}
