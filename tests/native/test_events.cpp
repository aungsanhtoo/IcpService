// Phase 4, task 1: events. icp_server_publish, icp_client_subscribe / unsubscribe, order,
// topics, slow subscribers (bounded queues, drop counts), callbacks that unsubscribe,
// destroy while a callback runs, reconnect, and clients that did not announce events.

#include "icpservice.h"
#include "transport/client.hpp"
#include "transport/endpoint.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

// Collects the events one subscription receives.
struct Inbox {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::string> data;   // payloads as text
  std::uint64_t dropped = 0;
  std::string topic;

  static void on_event(const char* topic, const uint8_t* data, size_t len, uint64_t dropped, void* user) {
    auto* self = static_cast<Inbox*>(user);
    std::lock_guard lock(self->mutex);
    self->topic = topic;
    self->data.emplace_back(reinterpret_cast<const char*>(data), len);
    self->dropped += dropped;
    self->cv.notify_all();
  }
  // Waits until 'n' events arrived (5 s at most).
  bool wait_for(std::size_t n, std::chrono::milliseconds limit = 5s) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, limit, [&] { return data.size() >= n; });
  }
  std::size_t size() {
    std::lock_guard lock(mutex);
    return data.size();
  }
};

int publish(icp_server* server, const char* topic, const std::string& text) {
  return icp_server_publish(server, topic, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

class Events : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server_), ICP_OK);
    ASSERT_EQ(icp_server_start(server_, 2), ICP_OK);
    endpoint_ = icp_server_endpoint(server_);
  }
  void TearDown() override {
    for (auto* c : clients_) icp_client_destroy(c);
    if (server_) icp_server_destroy(server_);
  }
  icp_client* connect() {
    icp_client* c = nullptr;
    EXPECT_EQ(icp_client_connect(endpoint_.c_str(), nullptr, 5000, &c), ICP_OK);
    clients_.push_back(c);
    return c;
  }

  icp_server* server_ = nullptr;
  std::string endpoint_;
  std::vector<icp_client*> clients_;
};

TEST_F(Events, PublishReachesEverySubscriberInOrder) {
  Inbox a, b, other;
  ASSERT_EQ(icp_client_subscribe(connect(), "temp", Inbox::on_event, &a), ICP_OK);
  ASSERT_EQ(icp_client_subscribe(connect(), "temp", Inbox::on_event, &b), ICP_OK);
  ASSERT_EQ(icp_client_subscribe(connect(), "other", Inbox::on_event, &other), ICP_OK);
  for (int i = 0; i < 100; ++i) ASSERT_EQ(publish(server_, "temp", std::to_string(i)), ICP_OK);
  for (Inbox* box : {&a, &b}) {
    ASSERT_TRUE(box->wait_for(100));
    for (int i = 0; i < 100; ++i) EXPECT_EQ(box->data[i], std::to_string(i));
    EXPECT_EQ(box->topic, "temp");
    EXPECT_EQ(box->dropped, 0u);
  }
  ASSERT_EQ(publish(server_, "other", "x"), ICP_OK);   // events of one connection stay in order
  ASSERT_TRUE(other.wait_for(1));
  EXPECT_EQ(other.data, std::vector<std::string>{"x"});
}

TEST_F(Events, OneClientSeveralTopics) {
  icp_client* c = connect();
  Inbox temp, pressure;
  ASSERT_EQ(icp_client_subscribe(c, "temp", Inbox::on_event, &temp), ICP_OK);
  ASSERT_EQ(icp_client_subscribe(c, "pressure", Inbox::on_event, &pressure), ICP_OK);
  ASSERT_EQ(publish(server_, "temp", "21.5"), ICP_OK);
  ASSERT_EQ(publish(server_, "pressure", "1013"), ICP_OK);
  ASSERT_TRUE(temp.wait_for(1));
  ASSERT_TRUE(pressure.wait_for(1));
  EXPECT_EQ(temp.data[0], "21.5");
  EXPECT_EQ(pressure.data[0], "1013");
}

TEST_F(Events, Errors) {
  icp_client* c = connect();
  Inbox box;
  EXPECT_EQ(publish(server_, "nobody", "x"), ICP_OK);   // no subscribers: nothing to do
  EXPECT_EQ(publish(server_, "", "x"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(publish(server_, std::string(256, 't').c_str(), "x"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_publish(nullptr, "t", nullptr, 0), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_subscribe(c, "", Inbox::on_event, &box), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_subscribe(c, "t", nullptr, &box), ICP_ERR_INVALID_ARG);
  ASSERT_EQ(icp_client_subscribe(c, "t", Inbox::on_event, &box), ICP_OK);
  EXPECT_EQ(icp_client_subscribe(c, "t", Inbox::on_event, &box), ICP_ERR_STATE);   // once per topic
  EXPECT_EQ(icp_client_unsubscribe(c, "never"), ICP_ERR_NOT_FOUND);
  EXPECT_EQ(icp_client_unsubscribe(connect(), "t"), ICP_ERR_NOT_FOUND);   // a client that never subscribed

  icp_server* idle = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &idle), ICP_OK);
  EXPECT_EQ(publish(idle, "t", "x"), ICP_ERR_STATE);   // not started
  icp_server_destroy(idle);
}

TEST_F(Events, UnsubscribeStopsTheCallback) {
  icp_client* c = connect();
  Inbox box;
  ASSERT_EQ(icp_client_subscribe(c, "t", Inbox::on_event, &box), ICP_OK);
  ASSERT_EQ(publish(server_, "t", "1"), ICP_OK);
  ASSERT_TRUE(box.wait_for(1));
  ASSERT_EQ(icp_client_unsubscribe(c, "t"), ICP_OK);
  for (int i = 0; i < 50; ++i) ASSERT_EQ(publish(server_, "t", "late"), ICP_OK);
  // A marker on another topic of the same connection: once it arrived, so would have "late".
  Inbox marker;
  ASSERT_EQ(icp_client_subscribe(c, "marker", Inbox::on_event, &marker), ICP_OK);
  ASSERT_EQ(publish(server_, "marker", "m"), ICP_OK);
  ASSERT_TRUE(marker.wait_for(1));
  EXPECT_EQ(box.size(), 1u);
  // Subscribing again works.
  ASSERT_EQ(icp_client_subscribe(c, "t", Inbox::on_event, &box), ICP_OK);
  ASSERT_EQ(publish(server_, "t", "2"), ICP_OK);
  ASSERT_TRUE(box.wait_for(2));
  EXPECT_EQ(box.data[1], "2");
}

struct SelfUnsubscribe {
  icp_client* client = nullptr;
  std::atomic<int> calls{0};
  std::atomic<int> status{-1};
  static void on_event(const char* topic, const uint8_t*, size_t, uint64_t, void* user) {
    auto* self = static_cast<SelfUnsubscribe*>(user);
    if (++self->calls == 1) self->status = icp_client_unsubscribe(self->client, topic);
  }
};

TEST_F(Events, CallbackMayUnsubscribe) {
  SelfUnsubscribe s;
  s.client = connect();
  ASSERT_EQ(icp_client_subscribe(s.client, "t", SelfUnsubscribe::on_event, &s), ICP_OK);
  for (int i = 0; i < 20; ++i) ASSERT_EQ(publish(server_, "t", "x"), ICP_OK);
  const auto until = Clock::now() + 5s;
  while (s.status == -1 && Clock::now() < until) std::this_thread::sleep_for(5ms);
  EXPECT_EQ(s.status, ICP_OK);
  Inbox marker;   // after the marker, no more calls of the unsubscribed callback
  ASSERT_EQ(icp_client_subscribe(s.client, "marker", Inbox::on_event, &marker), ICP_OK);
  ASSERT_EQ(publish(server_, "marker", "m"), ICP_OK);
  ASSERT_TRUE(marker.wait_for(1));
  EXPECT_EQ(s.calls, 1);
}

struct Slow {
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  static void on_event(const char*, const uint8_t*, size_t, uint64_t, void* user) {
    auto* self = static_cast<Slow*>(user);
    self->started = true;
    std::this_thread::sleep_for(300ms);
    self->finished = true;
  }
};

TEST_F(Events, DestroyWaitsForARunningCallback) {
  icp_client* c = nullptr;
  ASSERT_EQ(icp_client_connect(endpoint_.c_str(), nullptr, 5000, &c), ICP_OK);
  auto* slow = new Slow;
  ASSERT_EQ(icp_client_subscribe(c, "t", Slow::on_event, slow), ICP_OK);
  ASSERT_EQ(publish(server_, "t", "x"), ICP_OK);
  const auto until = Clock::now() + 5s;
  while (!slow->started && Clock::now() < until) std::this_thread::sleep_for(1ms);
  ASSERT_TRUE(slow->started);
  icp_client_destroy(c);
  EXPECT_TRUE(slow->finished);   // destroy returned only after the callback
  delete slow;                   // safe: the callback never runs again
  ASSERT_EQ(publish(server_, "t", "after"), ICP_OK);
}

// Blocks the first event's callback until released, then counts.
struct Gate {
  std::mutex mutex;
  std::condition_variable cv;
  bool open = false;
  std::vector<int> seen;
  std::uint64_t dropped = 0;
  static void on_event(const char*, const uint8_t* data, size_t len, uint64_t dropped, void* user) {
    auto* self = static_cast<Gate*>(user);
    std::unique_lock lock(self->mutex);
    self->cv.wait(lock, [&] { return self->open; });
    self->seen.push_back(std::stoi(std::string(reinterpret_cast<const char*>(data), len)));
    self->dropped += dropped;
    self->cv.notify_all();
  }
};

TEST_F(Events, SlowSubscriberLosesTheOldestAndIsTold) {
  icp_client* c = connect();
  Gate gate;
  ASSERT_EQ(icp_client_subscribe(c, "t", Gate::on_event, &gate), ICP_OK);
  constexpr int kEvents = 5000;
  for (int i = 0; i < kEvents; ++i) ASSERT_EQ(publish(server_, "t", std::to_string(i)), ICP_OK);   // never blocks
  // Every event is either delivered or counted as dropped; the newest always arrives.
  std::this_thread::sleep_for(200ms);   // let the I/O threads deliver what they will
  {
    std::unique_lock lock(gate.mutex);
    gate.open = true;
    gate.cv.notify_all();
    ASSERT_TRUE(gate.cv.wait_for(lock, 10s, [&] { return !gate.seen.empty() && gate.seen.back() == kEvents - 1; }));
    EXPECT_EQ(gate.seen.size() + gate.dropped, static_cast<std::size_t>(kEvents));
    EXPECT_GT(gate.dropped, 0u);
    EXPECT_LE(gate.seen.size(), 2001u);   // at most the server's and the client's queue, and one running
    for (std::size_t i = 1; i < gate.seen.size(); ++i) EXPECT_LT(gate.seen[i - 1], gate.seen[i]);   // in order
  }
}

TEST_F(Events, SubscriptionComesBackAfterTheServerRestarts) {
  icp_client* c = connect();
  Inbox box;
  ASSERT_EQ(icp_client_subscribe(c, "t", Inbox::on_event, &box), ICP_OK);
  ASSERT_EQ(icp_server_stop(server_), ICP_OK);
  icp_server_destroy(server_);
  server_ = nullptr;
  ASSERT_EQ(icp_server_create(endpoint_.c_str(), nullptr, &server_), ICP_OK);   // the same port
  ASSERT_EQ(icp_server_start(server_, 2), ICP_OK);
  // The client reconnects and subscribes again by itself; publish until it is back.
  const auto until = Clock::now() + 15s;
  while (box.size() == 0 && Clock::now() < until) {
    ASSERT_EQ(publish(server_, "t", "back"), ICP_OK);
    std::this_thread::sleep_for(50ms);
  }
  ASSERT_GE(box.size(), 1u);
  EXPECT_EQ(box.data[0], "back");
}

TEST_F(Events, ClientWithoutEventsCannotSubscribe) {
  icp::transport::ClientOptions options;
  options.events = false;   // like a client of version 1.0.0-rc.1
  auto client = icp::transport::Client::connect(*icp::transport::parse_endpoint(endpoint_), options, 5s);
  const std::string topic = "t";
  const auto r = client->call("#sub", {reinterpret_cast<const uint8_t*>(topic.data()), topic.size()}, 5s);
  EXPECT_EQ(r.status, ICP_ERR_STATE) << r.error;
  EXPECT_NE(r.error.find("did not announce events"), std::string::npos) << r.error;
  EXPECT_EQ(publish(server_, "t", "x"), ICP_OK);   // nothing is sent to it
  client->close();
}

}  // namespace
