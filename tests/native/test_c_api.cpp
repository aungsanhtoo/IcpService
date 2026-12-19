// Phase 1, task 1: checks on the C interface itself.

#include "icpservice.h"

#include <gtest/gtest.h>

#include <string>

extern "C" {
size_t icp_test_c_export_count(void);
size_t icp_test_c_param_desc_size(void);
size_t icp_test_c_method_desc_size(void);
size_t icp_test_c_tls_config_size(void);
int icp_test_c_status_internal(void);
}

TEST(CApi, HeaderCompilesAsC) {
  EXPECT_EQ(icp_test_c_export_count(), 52u);
  EXPECT_EQ(icp_test_c_status_internal(), ICP_ERR_INTERNAL);
}

TEST(CApi, StructLayoutIsTheSameInCAndCpp) {
  // The bindings mirror these structs; C and C++ must agree, and the sizes are fixed for x64.
  EXPECT_EQ(icp_test_c_param_desc_size(), sizeof(icp_param_desc));
  EXPECT_EQ(icp_test_c_method_desc_size(), sizeof(icp_method_desc));
  EXPECT_EQ(icp_test_c_tls_config_size(), sizeof(icp_tls_config));
  EXPECT_EQ(sizeof(icp_tls_config), 56u);   // C# and Python declare the same layout
  static_assert(sizeof(void*) == 8, "x64 only");
  EXPECT_EQ(sizeof(icp_param_desc), 48u);
  EXPECT_EQ(sizeof(icp_method_desc), 88u);
}

TEST(CApi, NullOutputPointersAreCleared) {
  icp_client* client = reinterpret_cast<icp_client*>(1);
  EXPECT_NE(icp_client_connect("tcp://127.0.0.1:1", nullptr, 10, &client), ICP_OK);
  EXPECT_EQ(client, nullptr);
  EXPECT_STRNE(icp_last_error(), "");
}

TEST(CApi, FreeingNullIsAllowed) {
  icp_buffer_free(nullptr);
  icp_server_destroy(nullptr);
  icp_client_destroy(nullptr);
}

TEST(CApi, ConfigureIsReservedForPhase5) {
  EXPECT_EQ(icp_configure("peers.yaml"), ICP_ERR_STATE);
}
