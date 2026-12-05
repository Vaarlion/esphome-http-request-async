/**
 * Native host unit tests for http_request_async.
 *
 * These tests run on the development machine. No ESP32 hardware required.
 *
 * Design pattern
 * ──────────────
 * MockHttpRequestAsyncComponent overrides execute_request_() to inject a
 * predefined response instead of actually making an HTTP call. It also exposes
 * pump_responses() to manually drain the response queue — simulating what
 * Component::loop() does on the device.
 *
 * The mock derives container->success from status_code, matching the real IDF
 * behaviour: 2xx/3xx → success, 4xx/5xx/0 → failure.
 *
 * Tests build a PendingRequest directly (bypassing the full Action template) to
 * stay focused on the component logic rather than the code-generation layer.
 * Action-level tests (further down) exercise play_complex() end-to-end.
 */

// The compat header must be included first so USE_ESP32 is defined and the
// FreeRTOS / ESPHome types are available before the component header.
#include "mocks/esphome_compat.h"

// Bring in the component under test (header-only portion + implementation shim)
#include "../../components/http_request_async/http_request_async.h"

// IDF mock state — controls esp_http_client_* calls made by execute_request_().
#include "idf_http_mock.h"

#include <gtest/gtest.h>

using namespace esphome::http_request_async;
using namespace esphome;

// ── Mock component ────────────────────────────────────────────────────────────

struct MockResponse {
  int status_code{200};
  std::string body;
  std::map<std::string, std::string> headers;
};

class MockHttpRequestAsyncComponent : public HttpRequestAsyncComponent {
 public:
  MockHttpRequestAsyncComponent() {
    // Bypass setup() which would try to start a FreeRTOS task.
    this->request_queue_ = xQueueCreate(8, sizeof(PendingRequest *));
    this->response_queue_ = xQueueCreate(8, sizeof(PendingRequest *));
  }

  /// Configure the next response to return.
  void set_next_response(MockResponse r) { this->next_response_ = std::move(r); }

  /// Drain request_queue_, inject mock response, post to response_queue_.
  void pump_worker() {
    PendingRequest *req = nullptr;
    while (xQueueReceive(this->request_queue_, &req, 0) == pdTRUE) {
      this->execute_request_(req);
    }
  }

 protected:
  // No worker thread here: the shutdown drain runs it inline
  void wait_for_worker_() override { this->pump_worker(); }

 public:

  /// Drain response_queue_ and fire callbacks (equivalent to loop()).
  void pump_responses() { this->loop(); }

  /// Convenience: process both queues in order.
  void tick() {
    pump_worker();
    pump_responses();
  }

  /// Body of the last request seen by execute_request_() — lets action-level
  /// tests assert on what play_complex() built, not just on the response side.
  std::string last_request_body;

 protected:
  void execute_request_(PendingRequest *req) override {
    this->last_request_body = req->body;

    auto container = std::make_shared<HttpContainer>();
    container->status_code = this->next_response_.status_code;
    // Derive success from HTTP status code — matches real IDF behaviour:
    //   2xx / 3xx → success (on_response)
    //   4xx / 5xx → failure (on_error)
    //   0 (transport error, never got a response) → failure (on_error)
    container->success = (this->next_response_.status_code >= 200 &&
                          this->next_response_.status_code < 400);
    container->response_headers_ = this->next_response_.headers;
    container->duration_ms = 42;
    container->content_length = this->next_response_.body.size();
    // Mirror the IDF body-reading path: only populate body when capture_response
    // is set, and truncate at max_response_buffer_size.
    if (req->capture_response) {
      const std::string &src = this->next_response_.body;
      container->body = src.substr(0, std::min(src.size(), req->max_response_buffer_size));
    }

    req->container = container;

    xQueueSend(this->response_queue_, &req, portMAX_DELAY);
  }

 private:
  MockResponse next_response_;
};

// ── Helper: build a minimal PendingRequest ────────────────────────────────────

static PendingRequest *make_request(
    const std::string &url = "http://example.com",
    const std::string &method = "GET",
    bool capture = true) {
  auto *req = new PendingRequest();
  req->url = url;
  req->method = method;
  req->capture_response = capture;
  req->max_response_buffer_size = 4096;
  return req;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Tests
// ═══════════════════════════════════════════════════════════════════════════════

// ── on_response fires for 2xx ─────────────────────────────────────────────────

TEST(HttpRequestAsync, OnResponseCalledOnSuccess) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, R"({"output":"true"})"});

  bool response_called = false;
  int captured_status = -1;
  std::string captured_body;

  auto *req = make_request("http://192.168.1.10/rpc/Light.GetStatus?id=0");
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    response_called = true;
    captured_status = c->status_code;
    captured_body = c->body;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(response_called);
  EXPECT_EQ(captured_status, 200);
  EXPECT_EQ(captured_body, R"({"output":"true"})");
}

// ── on_error fires for transport failure (status 0, never got HTTP response) ──

TEST(HttpRequestAsync, OnErrorCalledOnTransportFailure) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({0, ""});  // status_code=0 → success=false

  bool error_called = false;
  bool response_called = false;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);
}

// ── on_error fires for HTTP 4xx client errors ─────────────────────────────────

TEST(HttpRequestAsync, OnErrorCalledOnHttpClientError) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({404, R"({"error":"not found"})"});

  bool error_called = false;
  bool response_called = false;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);
}

// ── on_error fires for HTTP 5xx server errors ─────────────────────────────────

TEST(HttpRequestAsync, OnErrorCalledOnHttpServerError) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({500, R"({"error":"internal server error"})"});

  bool error_called = false;
  bool response_called = false;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);
}

// ── on_response fires for 3xx (unhandled redirect, not a transport error) ─────

TEST(HttpRequestAsync, OnResponseCalledOn3xxRedirect) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({301, ""});

  bool error_called = false;
  bool response_called = false;
  int captured_status = -1;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    response_called = true;
    captured_status = c->status_code;
  };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(response_called);
  EXPECT_FALSE(error_called);
  EXPECT_EQ(captured_status, 301);
}

// ── on_complete always fires after on_response ────────────────────────────────

TEST(HttpRequestAsync, OnCompleteFiresAfterOnResponse) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  std::vector<std::string> call_order;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) {
    call_order.push_back("on_response");
  };
  req->on_complete_cb = [&]() { call_order.push_back("on_complete"); };

  comp.enqueue_request(req);
  comp.tick();

  ASSERT_EQ(call_order.size(), 2u);
  EXPECT_EQ(call_order[0], "on_response");
  EXPECT_EQ(call_order[1], "on_complete");
}

// ── on_complete always fires after on_error ───────────────────────────────────

TEST(HttpRequestAsync, OnCompleteFiresAfterOnError) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({0, ""});  // transport failure

  std::vector<std::string> call_order;
  auto *req = make_request();
  req->on_error_cb = [&]() { call_order.push_back("on_error"); };
  req->on_complete_cb = [&]() { call_order.push_back("on_complete"); };

  comp.enqueue_request(req);
  comp.tick();

  ASSERT_EQ(call_order.size(), 2u);
  EXPECT_EQ(call_order[0], "on_error");
  EXPECT_EQ(call_order[1], "on_complete");
}

// ── on_complete fires after on_error for HTTP errors too ─────────────────────

TEST(HttpRequestAsync, OnCompleteFiresAfterHttpError) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({500, ""});

  std::vector<std::string> call_order;
  auto *req = make_request();
  req->on_error_cb = [&]() { call_order.push_back("on_error"); };
  req->on_complete_cb = [&]() { call_order.push_back("on_complete"); };

  comp.enqueue_request(req);
  comp.tick();

  ASSERT_EQ(call_order.size(), 2u);
  EXPECT_EQ(call_order[0], "on_error");
  EXPECT_EQ(call_order[1], "on_complete");
}

// ── Response body is truncated at max_response_buffer_size ───────────────────
// The mock honours max_response_buffer_size the same way the real IDF path does.

TEST(HttpRequestAsync, BodyTruncatedAtMaxBufferSize) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "01234567890123456789"});  // 20 bytes

  std::string captured_body;
  auto *req = make_request();
  req->capture_response = true;
  req->max_response_buffer_size = 5;
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    captured_body = c->body;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(captured_body, "01234");           // exactly 5 bytes
  EXPECT_EQ(captured_body.size(), 5u);
}

// ── capture_response: false leaves body empty regardless of server payload ────

TEST(HttpRequestAsync, NoCaptureResponseLeavesBodyEmpty) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "this should not appear"});

  std::string captured_body = "sentinel";
  auto *req = make_request("http://example.com", "GET", /*capture=*/false);
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    captured_body = c->body;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(captured_body, "");
}

// ── Response header collection is case-insensitive ────────────────────────────

TEST(HttpRequestAsync, ResponseHeaderLookupIsCaseInsensitive) {
  auto container = std::make_shared<HttpContainer>();
  container->response_headers_["content-type"] = "application/json";

  EXPECT_EQ(container->get_response_header("Content-Type"), "application/json");
  EXPECT_EQ(container->get_response_header("content-type"), "application/json");
  EXPECT_EQ(container->get_response_header("CONTENT-TYPE"), "application/json");
  EXPECT_EQ(container->get_response_header("X-Missing"), "");
}

// ── Multiple requests are processed in order; each goes to the right callback ─

TEST(HttpRequestAsync, MultipleRequestsProcessedInOrder) {
  MockHttpRequestAsyncComponent comp;

  struct Record { std::string cb; int status; };
  std::vector<Record> records;

  // 200 → on_response, 404 and 500 → on_error
  for (int code : {200, 404, 500}) {
    comp.set_next_response({code, ""});
    auto *req = make_request();
    req->on_response_cb = [&, code](std::shared_ptr<HttpContainer> c) {
      records.push_back({"on_response", c->status_code});
    };
    req->on_error_cb = [&, code]() {
      records.push_back({"on_error", code});
    };
    comp.enqueue_request(req);
    comp.tick();
  }

  ASSERT_EQ(records.size(), 3u);
  EXPECT_EQ(records[0].cb, "on_response"); EXPECT_EQ(records[0].status, 200);
  EXPECT_EQ(records[1].cb, "on_error");    EXPECT_EQ(records[1].status, 404);
  EXPECT_EQ(records[2].cb, "on_error");    EXPECT_EQ(records[2].status, 500);
}

// ── Not connected: on_error fires, not on_response ───────────────────────────

TEST(HttpRequestAsync, OnErrorWhenNotConnected) {
  network::g_is_connected = false;

  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  bool error_called = false;
  bool response_called = false;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);

  network::g_is_connected = true;
}

// ── Duration is populated ─────────────────────────────────────────────────────

TEST(HttpRequestAsync, DurationIsReported) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  uint32_t duration = 0;
  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    duration = c->duration_ms;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(duration, 42u);
}

// ── Collected response headers are accessible via get_response_header() ───────
//
// Verifies the full round-trip: header set in mock response → accessible in
// on_response callback → get_response_header() returns it case-insensitively.
// The mock populates container->response_headers_ directly; in the real IDF
// path the event handler does this after filtering against lower_case_collect_headers.

TEST(HttpRequestAsync, CollectedResponseHeaderAccessibleInCallback) {
  MockHttpRequestAsyncComponent comp;
  MockResponse resp;
  resp.status_code = 200;
  resp.body = "ok";
  resp.headers = {{"content-type", "application/json"}, {"x-request-id", "abc-123"}};
  comp.set_next_response(resp);

  std::string captured_ct;
  std::string captured_rid;
  std::string captured_missing;

  auto *req = make_request();
  req->lower_case_collect_headers = {"content-type", "x-request-id"};
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    // Case-insensitive lookups — all three casings must return the same value.
    captured_ct      = c->get_response_header("Content-Type");
    captured_rid     = c->get_response_header("X-Request-Id");
    captured_missing = c->get_response_header("X-Not-Present");
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(captured_ct, "application/json");
  EXPECT_EQ(captured_rid, "abc-123");
  EXPECT_EQ(captured_missing, "");           // absent header → empty string
}

// ── Request queue overflow fires on_error immediately ────────────────────────
//
// The request queue has a fixed depth of QUEUE_DEPTH (8). When it is full,
// enqueue_request() must fire on_error synchronously and delete the request —
// the automation must not stall waiting for a slot that will never open.

TEST(HttpRequestAsync, QueueFullDropsRequestWithOnError) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  int error_count    = 0;
  int response_count = 0;

  // Fill the queue to capacity without draining (pump_worker is NOT called).
  for (int i = 0; i < 8; i++) {
    auto *req = make_request();
    req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_count++; };
    req->on_error_cb    = [&]() { error_count++; };
    comp.enqueue_request(req);
  }
  EXPECT_EQ(error_count, 0);    // all 8 fit
  EXPECT_EQ(response_count, 0); // nothing processed yet

  // 9th request: queue is full → on_error fires synchronously, no on_response.
  bool ninth_error    = false;
  bool ninth_response = false;
  auto *req9 = make_request();
  req9->on_error_cb    = [&]() { ninth_error = true; };
  req9->on_response_cb = [&](std::shared_ptr<HttpContainer>) { ninth_response = true; };
  comp.enqueue_request(req9);

  EXPECT_TRUE(ninth_error);
  EXPECT_FALSE(ninth_response);

  // Drain the 8 enqueued requests to avoid leaking PendingRequest objects.
  comp.pump_worker();
  comp.pump_responses();
}

// ── Multiple requests enqueued at once; all processed in one pump ─────────────
//
// This simulates the multi-worker scenario: N requests are enqueued without
// any processing in between, then pump_worker() drains them all at once
// (as N concurrent worker tasks would), then pump_responses() fires all
// callbacks. Validates the foundation that multi-worker concurrency relies on.

TEST(HttpRequestAsync, ConcurrentEnqueueAndDrain) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  const int N = 4;
  int callbacks_fired = 0;

  for (int i = 0; i < N; i++) {
    auto *req = make_request();
    req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { callbacks_fired++; };
    comp.enqueue_request(req);
  }

  // Drain all N in one shot — no tick() between enqueues.
  comp.pump_worker();
  comp.pump_responses();

  EXPECT_EQ(callbacks_fired, N);
}

// ── Null callbacks do not crash loop() ───────────────────────────────────────
//
// A user who writes an HTTP action with no on_response and no on_error gets
// null std::function objects in the PendingRequest. loop() guards each with
// if (req->on_...) — removing any one of those guards would silently become
// a call through a null std::function (UB / crash).

TEST(HttpRequestAsync, NullCallbacksDoNotCrashLoop) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  auto *req = make_request();
  // All callbacks left as default-constructed (null) std::functions.
  comp.enqueue_request(req);
  comp.tick();  // must not crash or invoke UB
}

// ── Null callbacks do not crash enqueue_request() on network-down ─────────────

TEST(HttpRequestAsync, NullCallbacksDoNotCrashOnNetworkDown) {
  network::g_is_connected = false;

  MockHttpRequestAsyncComponent comp;
  auto *req = make_request();
  // on_error_cb and on_complete_cb are null — enqueue_request() must guard
  // both before calling them in the network-down fast-path.
  comp.enqueue_request(req);  // must not crash

  network::g_is_connected = true;
}

// ── content_length reflects the received payload size ────────────────────────
//
// For Content-Length responses: set from the header value by the IDF path.
// For chunked responses: set from body.size() after the read loop (IDF fix).
// The mock sets content_length = body.size() in both cases, so this test covers
// the contract that the callback always sees a non-zero content_length when the
// body was captured — regardless of transfer encoding.
//
// Hardware verification: test_chunked_content_length in hardware_test.yaml
// exercises the real IDF path with a genuine chunked response.

TEST(HttpRequestAsync, ContentLengthMatchesResponseBodySize) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "hello world"});  // 11 bytes

  size_t captured_content_length = 0;
  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    captured_content_length = c->content_length;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(captured_content_length, 11u);
}

// ── is_running() follows the request lifecycle ────────────────────────────────
//
// is_running() must be:
//   false  → before play_complex() is called
//   true   → after play_complex() returns (request enqueued but not dispatched)
//   true   → after worker processes request (response in queue, loop() not yet run)
//   false  → after loop() fires on_complete_cb
//
// ESPHome's automation engine uses is_running() to gate re-entry for scripts
// with mode: single. An incorrect value would cause either a stalled script or
// overlapping concurrent executions.

TEST(HttpRequestAsync, IsRunningFollowsRequestLifecycle) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  EXPECT_FALSE(action.is_running());   // idle

  action.play_complex();
  EXPECT_TRUE(action.is_running());    // enqueued, awaiting response

  comp.pump_worker();
  EXPECT_TRUE(action.is_running());    // response in queue, loop() not yet called

  comp.pump_responses();
  EXPECT_FALSE(action.is_running());   // on_complete_cb fired: play_next_() decremented num_running_
}

// ── is_running() counts overlapping invocations (mode: parallel / queued) ────

TEST(HttpRequestAsync, IsRunningStaysTrueUntilEveryInvocationCompletes) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  action.play_complex();
  comp.pump_worker();     // first response queued
  action.play_complex();  // second request still waiting for the worker

  comp.pump_responses();
  EXPECT_TRUE(action.is_running());   // first completed, second in flight

  comp.tick();
  EXPECT_FALSE(action.is_running());
}

// ── MockNextAction ────────────────────────────────────────────────────────────
//
// Simulates an async action chained after the HTTP action (e.g. a second HTTP
// request, a delay, or a script.execute). It stays "running" until finish() is
// called explicitly, so the test can verify that is_running() on the HTTP
// action propagates through the chain.

class MockNextAction : public esphome::Action<> {
 public:
  void play() override {}  // required pure-virtual stub; never called directly

  // Override play_complex() to simulate an async action in progress.
  // Intentionally does NOT call play_next_() — the action stays running until
  // finish() is called.
  void play_complex() override { this->num_running_++; }

  // Simulate this action completing and advancing any further chain.
  void finish() { this->play_next_(); }
};

// ── is_running() propagates through chained actions (mode:single) ─────────────
//
// When on_complete_cb fires it advances the chain (play_next_tuple_). If a
// chained action is still running, is_running() on the HTTP action must return
// true. Without is_running_next_() this is false — the automation engine sees
// the script as idle and allows re-entry while the next step executes.

TEST(HttpRequestAsync, IsRunningPropagatesIntoChainedActions) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  MockNextAction next_action;
  action.set_next(&next_action);

  action.play_complex();
  EXPECT_TRUE(action.is_running());   // HTTP request in flight

  comp.pump_worker();
  comp.pump_responses();
  // on_complete_cb fired: play_next_() → next_action.play_complex()
  EXPECT_TRUE(next_action.is_running());   // chained action is now running
  EXPECT_TRUE(action.is_running());        // must propagate via is_running_next_()

  next_action.finish();
  EXPECT_FALSE(action.is_running());       // chain fully complete
}

// ── stop() clears is_running() and prevents stale callbacks ──────────────────
//
// When stop_complex() is called (the real ESPHome calling convention used by
// the automation engine to abort a script), is_running() must return false
// immediately. Callbacks that arrive later via the response queue must be
// no-ops.

TEST(HttpRequestAsync, StopClearsIsRunningAndSuppressesCallbacks) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  action.play_complex();
  EXPECT_TRUE(action.is_running());

  action.stop_complex();               // real ESPHome calling convention
  EXPECT_FALSE(action.is_running());   // num_running_ = 0

  // The request is still in flight; its on_complete_cb must not resume the chain.
  comp.pump_worker();
  comp.pump_responses();

  EXPECT_FALSE(action.is_running());
}

// ── stop() suppresses every in-flight invocation ─────────────────────────────
//
// With mode: parallel / queued several requests of one action can be in flight
// when the script is stopped; none of them may fire a trigger or resume the chain.

TEST(HttpRequestAsync, StopSuppressesEveryInFlightRequest) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));
  int responses = 0;
  action.get_response_trigger_no_body()->add_callback([&](std::shared_ptr<HttpContainer>) { responses++; });
  MockNextAction next_action;
  action.set_next(&next_action);

  action.play_complex();
  action.play_complex();
  action.stop_complex();
  comp.tick();

  EXPECT_EQ(responses, 0);
  EXPECT_FALSE(next_action.is_running());
}

TEST(HttpRequestAsync, RequestStartedAfterStopStillCompletes) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "ok"});

  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));
  int responses = 0;
  action.get_response_trigger_no_body()->add_callback([&](std::shared_ptr<HttpContainer>) { responses++; });

  action.play_complex();
  action.stop_complex();
  action.play_complex();  // mode: restart
  comp.tick();

  EXPECT_EQ(responses, 1);
  EXPECT_FALSE(action.is_running());
}

// ═══════════════════════════════════════════════════════════════════════════════
// IDF-level redirect tests
// ═══════════════════════════════════════════════════════════════════════════════
//
// These tests use the REAL execute_request_() from http_request_async_idf.cpp.
// All esp_http_client_* calls go through idf_http_mock.cpp whose behaviour is
// controlled via g_idf_mock.  This catches regressions in the redirect-following
// loop that the higher-level mock tests (MockHttpRequestAsyncComponent) cannot —
// because that mock bypasses execute_request_() entirely.
//
// Hardware test 9/12 in hardware_test.yaml remains the authoritative test for
// a real network + real IDF client; these tests cover the logic layer only.

/// Test component that uses the real execute_request_() from the IDF file.
/// Queues are created directly in the constructor, bypassing setup() which would
/// try to start FreeRTOS worker tasks.
class IdfMockHttpRequestAsyncComponent : public HttpRequestAsyncComponent {
 public:
  IdfMockHttpRequestAsyncComponent() {
    this->request_queue_ = xQueueCreate(8, sizeof(PendingRequest *));
    this->response_queue_ = xQueueCreate(8, sizeof(PendingRequest *));
    // Apply defaults that match a typical YAML configuration.
    this->set_follow_redirects(true);
    this->set_redirect_limit(3);
    this->set_useragent("ESPHome");
    this->set_timeout(4500);
    this->set_buffer_size_rx(512);
    this->set_buffer_size_tx(512);
  }

  void pump_worker() {
    PendingRequest *req = nullptr;
    while (xQueueReceive(this->request_queue_, &req, 0) == pdTRUE) {
      this->execute_request_(req);
    }
  }

 protected:
  // No worker thread here: the shutdown drain runs it inline
  void wait_for_worker_() override { this->pump_worker(); }

 public:

  void pump_responses() { this->loop(); }
  void tick() { pump_worker(); pump_responses(); }
};

// ── The https scheme is matched case-insensitively ──────────────────────────
//
// esp_http_client accepts "HTTPS://" and speaks TLS; without the CA attached the
// handshake then fails certificate verification.

TEST(HttpRequestAsync, IdfUpperCaseHttpsSchemeGetsCaCertificate) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  comp.set_ca_certificate("PEM");

  comp.enqueue_request(make_request("HTTPS://example.com/"));
  comp.tick();

  ASSERT_NE(g_idf_mock.last_init_cert_pem, nullptr);
  EXPECT_STREQ(g_idf_mock.last_init_cert_pem, "PEM");
}

TEST(HttpRequestAsync, IdfHttpsInQueryDoesNotMakeUrlSecure) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  comp.set_ca_certificate("PEM");

  comp.enqueue_request(make_request("http://example.com/?next=https://other/"));
  comp.tick();

  EXPECT_EQ(g_idf_mock.last_init_cert_pem, nullptr);
}

// ── Per-request timeout ──────────────────────────────────────────────────────

TEST(HttpRequestAsync, IdfActionTimeoutOverridesComponentTimeout) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));
  action.set_timeout(TemplatableValue<uint32_t>(1234));

  action.play_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.last_init_timeout_ms, 1234);
}

TEST(HttpRequestAsync, IdfComponentTimeoutUsedWithoutActionTimeout) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  action.play_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.last_init_timeout_ms, 4500);
}

// ── script.stop cancels the transfer, not only the triggers ─────────────────

TEST(HttpRequestAsync, IdfRequestStoppedWhileQueuedIsNeverSent) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));

  action.play_complex();
  action.stop_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.open_call_count, 0);
  EXPECT_FALSE(action.is_running());
}

TEST(HttpRequestAsync, IdfStopBetweenRedirectHopsAbortsTheChain) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302, 302, 302, 200});

  IdfMockHttpRequestAsyncComponent comp;
  comp.set_redirect_limit(5);
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com/redirect?n=3"));
  action.set_method(TemplatableValue<const char *>("GET"));
  g_idf_mock.on_fetch_headers = [&action]() { action.stop_complex(); };

  action.play_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.open_call_count, 1);
  EXPECT_EQ(g_idf_mock.close_call_count, 1);
  EXPECT_FALSE(action.is_running());
}

TEST(HttpRequestAsync, IdfStopDuringBodyReadStopsReading) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});
  g_idf_mock.response_body = std::string(4096, 'x');
  g_idf_mock.hdr_len = 4096;

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com/bytes"));
  action.set_method(TemplatableValue<const char *>("GET"));
  action.set_capture_response(true);
  action.set_max_response_buffer_size(8192);
  g_idf_mock.on_read = [&action]() { action.stop_complex(); };

  action.play_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.read_call_count, 1);
  EXPECT_EQ(g_idf_mock.close_call_count, 1);
  EXPECT_FALSE(action.is_running());
}

TEST(HttpRequestAsync, IdfRequestAfterStopIsSentNormally) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200, 200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));
  bool response_called = false;
  action.get_response_trigger_no_body()->add_callback(
      [&response_called](std::shared_ptr<HttpContainer>) { response_called = true; });

  action.play_complex();
  action.stop_complex();
  action.play_complex();
  comp.tick();

  EXPECT_EQ(g_idf_mock.open_call_count, 1);
  EXPECT_TRUE(response_called);
  EXPECT_FALSE(action.is_running());
}

// ── Shutdown ─────────────────────────────────────────────────────────────────
//
// loop() no longer runs once a reboot starts, so requests made from on_shutdown
// must complete inside the call that makes them.

TEST(HttpRequestAsync, IdfRequestMadeDuringShutdownCompletesAtOnce) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com/offline"));
  action.set_method(TemplatableValue<const char *>("POST"));
  int status = 0;
  action.get_response_trigger_no_body()->add_callback(
      [&status](std::shared_ptr<HttpContainer> c) { status = c->status_code; });

  comp.on_safe_shutdown();
  comp.on_shutdown();
  action.play_complex();

  EXPECT_EQ(status, 200);
  EXPECT_FALSE(action.is_running());
}

TEST(HttpRequestAsync, IdfSafeShutdownDropsEarlierRequests) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> before(&comp);
  before.set_url(TemplatableValue<std::string>("http://example.com/before"));
  before.set_method(TemplatableValue<const char *>("GET"));
  bool before_fired = false;
  before.get_response_trigger_no_body()->add_callback(
      [&before_fired](std::shared_ptr<HttpContainer>) { before_fired = true; });
  before.get_error_trigger()->add_callback([&before_fired]() { before_fired = true; });

  HttpRequestAsyncSendAction<> during(&comp);
  during.set_url(TemplatableValue<std::string>("http://example.com/during"));
  during.set_method(TemplatableValue<const char *>("GET"));
  bool during_fired = false;
  during.get_response_trigger_no_body()->add_callback(
      [&during_fired](std::shared_ptr<HttpContainer>) { during_fired = true; });

  before.play_complex();
  comp.on_safe_shutdown();
  comp.on_shutdown();
  during.play_complex();

  EXPECT_EQ(g_idf_mock.open_call_count, 1);
  EXPECT_FALSE(before_fired);
  EXPECT_FALSE(before.is_running());
  EXPECT_TRUE(during_fired);
}

TEST(HttpRequestAsync, IdfForcedRebootFinishesOutstandingRequests) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({200});

  IdfMockHttpRequestAsyncComponent comp;
  HttpRequestAsyncSendAction<> action(&comp);
  action.set_url(TemplatableValue<std::string>("http://example.com"));
  action.set_method(TemplatableValue<const char *>("GET"));
  bool fired = false;
  action.get_response_trigger_no_body()->add_callback([&fired](std::shared_ptr<HttpContainer>) { fired = true; });

  action.play_complex();
  // App::reboot() calls only on_shutdown()
  comp.on_shutdown();

  EXPECT_TRUE(fired);
  EXPECT_FALSE(action.is_running());
}

// ── The worker stays off the loop's core ────────────────────────────────────
//
// ESPHome pins loopTask (priority 1) to core 1 on dual-core chips; a worker at a
// higher priority there preempts the loop for the whole TLS handshake.

TEST(HttpRequestAsync, WorkerTasksArePinnedToCoreZero) {
  g_last_task_core = -1;
  HttpRequestAsyncComponent comp;
  comp.set_task_count(2);
  comp.setup();
  EXPECT_FALSE(comp.is_failed());
  EXPECT_EQ(g_last_task_core, 0);
}

// ── 302×3 chain resolves to the final 200 ────────────────────────────────────
//
// Mirrors hardware test 9/12 (/redirect?n=3 → /fast).
// Verifies that three redirect hops are followed and on_response fires with
// the final status code, not the intermediate 302.

TEST(HttpRequestAsync, IdfRedirectChainFollowed) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302, 302, 302, 200});

  IdfMockHttpRequestAsyncComponent comp;
  comp.set_redirect_limit(5);

  bool response_called = false;
  bool error_called    = false;
  int  final_status    = -1;

  auto *req = make_request("http://example.com/redirect?n=3");
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    response_called = true;
    final_status    = c->status_code;
  };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(response_called);
  EXPECT_FALSE(error_called);
  EXPECT_EQ(final_status, 200);
  // Each redirect hop calls set_redirection() once.
  EXPECT_EQ(g_idf_mock.set_redirection_call_count, 3);
  // 3 redirect hops + 1 final response = 4 open() calls.
  EXPECT_EQ(g_idf_mock.open_call_count, 4);
  // close() inside each redirect branch (3×) + close() at end of function (1×).
  EXPECT_EQ(g_idf_mock.close_call_count, 4);
}

// ── Redirect limit is enforced ────────────────────────────────────────────────
//
// With redirect_limit = 3 and 5 consecutive 302 responses, the component must
// stop after 3 hops and surface the 4th 302 as the final response (on_response,
// not on_error).

TEST(HttpRequestAsync, IdfRedirectLimitEnforced) {
  g_idf_mock.reset();
  // Five 302s: the component follows 3, then stops at the 4th.
  g_idf_mock.push_statuses({302, 302, 302, 302, 302});

  IdfMockHttpRequestAsyncComponent comp;  // redirect_limit defaults to 3

  bool response_called = false;
  bool error_called    = false;
  int  final_status    = -1;

  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    response_called = true;
    final_status    = c->status_code;
  };
  req->on_error_cb = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  // 3xx is still a "success" (on_response, not on_error) even when the limit
  // is reached — the caller's YAML can inspect status_code if needed.
  EXPECT_TRUE(response_called);
  EXPECT_FALSE(error_called);
  EXPECT_EQ(final_status, 302);
  EXPECT_EQ(g_idf_mock.set_redirection_call_count, 3);
}

// ── Redirect is not followed when follow_redirects: false ────────────────────

TEST(HttpRequestAsync, IdfRedirectNotFollowedWhenDisabled) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302});

  IdfMockHttpRequestAsyncComponent comp;
  comp.set_follow_redirects(false);

  int final_status = -1;
  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    final_status = c->status_code;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(final_status, 302);
  EXPECT_EQ(g_idf_mock.set_redirection_call_count, 0);
  EXPECT_EQ(g_idf_mock.open_call_count, 1);
}

// ── Redirect stops when the Location header is absent ────────────────────────
//
// esp_http_client_set_redirection() returns ESP_FAIL when there is no Location
// header.  The component must treat the redirect response as final.

TEST(HttpRequestAsync, IdfRedirectStopsOnMissingLocation) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302});
  g_idf_mock.redirection_has_location = false;

  IdfMockHttpRequestAsyncComponent comp;

  int final_status = -1;
  auto *req = make_request();
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    final_status = c->status_code;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(final_status, 302);
  // set_redirection() was called (we tried), but it failed → stopped.
  EXPECT_EQ(g_idf_mock.set_redirection_call_count, 1);
  // Only one open() (the original request); no successful redirect to re-open.
  EXPECT_EQ(g_idf_mock.open_call_count, 1);
}

// ── 302 switches method to GET and drops the request body ────────────────────
//
// Per RFC 9110 §15.4.3, a 302 redirect from POST should be re-sent as GET
// with no body.  esp_http_client_set_redirection() handles the method switch;
// the component must zero the body length for the follow-up open() call.

TEST(HttpRequestAsync, IdfRedirect302SwitchesToGetDropsBody) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302, 200});

  IdfMockHttpRequestAsyncComponent comp;

  int final_status = -1;
  auto *req = make_request("http://example.com/submit", "POST");
  req->body = "key=value";  // 9 bytes
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    final_status = c->status_code;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(final_status, 200);
  // The first open() carries the POST body (9 bytes); the second carries nothing.
  EXPECT_EQ(g_idf_mock.open_call_count, 2);
  EXPECT_EQ(g_idf_mock.last_open_write_len, 0);
  // set_method() is NOT called for 302 — set_redirection() already switches to
  // GET internally in IDF.  The component only restores the method for 307/308.
  EXPECT_EQ(g_idf_mock.set_method_call_count, 0);
}

// ── 307 preserves the original method and body ───────────────────────────────
//
// Per RFC 9110 §15.4.8, a 307 redirect must not change the request method.
// The component must call esp_http_client_set_method() to restore the method
// after set_redirection() internally switches to GET.

TEST(HttpRequestAsync, IdfRedirect307PreservesMethod) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({307, 200});

  IdfMockHttpRequestAsyncComponent comp;

  int final_status = -1;
  auto *req = make_request("http://example.com/submit", "POST");
  req->body = "key=value";  // 9 bytes
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    final_status = c->status_code;
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(final_status, 200);
  EXPECT_EQ(g_idf_mock.open_call_count, 2);
  // Body is preserved on the second hop: write_len == 9.
  EXPECT_EQ(g_idf_mock.last_open_write_len, 9);
  // set_method() must be called once to restore POST (set_redirection switches to GET).
  EXPECT_EQ(g_idf_mock.set_method_call_count, 1);
  EXPECT_EQ(g_idf_mock.last_set_method, HTTP_METHOD_POST);
}

// ── Headers from redirect hops are cleared; only final-response headers survive ─
//
// The component calls container->response_headers_.clear() before following each
// redirect.  Headers fired during intermediate hops must not bleed into the
// on_response callback.

TEST(HttpRequestAsync, IdfRedirectClearsIntermediateHeaders) {
  g_idf_mock.reset();
  g_idf_mock.push_statuses({302, 200});
  // The mock fires these headers on every fetch_headers() call (both the 302 hop
  // and the 200 hop).  The component clears them between hops, so the final
  // on_response should still see them — collected fresh from the 200 response.
  g_idf_mock.response_headers = {{"x-final-server", "prod"}};

  IdfMockHttpRequestAsyncComponent comp;

  std::string captured_header;
  auto *req = make_request();
  req->lower_case_collect_headers = {"x-final-server"};
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    captured_header = c->get_response_header("x-final-server");
  };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_EQ(captured_header, "prod");
}

// ── Header collection folds the wire casing ───────────────────────────────────
//
// Servers send whatever casing they like ("Content-Type", "SERVER"), while
// collect_headers is lower-cased at codegen time. The event handler compares
// case-insensitively instead of folding every incoming key onto the heap, so
// this pins the behaviour that comparison — not allocation — provides.

TEST(HttpRequestAsync, IdfCollectedHeadersMatchServerCasing) {
  g_idf_mock.reset();
  g_idf_mock.response_headers = {
      {"Content-Type", "application/json"},
      {"X-Request-ID", "abc-123"},
      {"SERVER", "nginx"},
  };

  IdfMockHttpRequestAsyncComponent comp;

  std::string ct, rid, uncollected, absent;
  auto *req = make_request();
  req->lower_case_collect_headers = {"content-type", "x-request-id"};
  req->on_response_cb = [&](std::shared_ptr<HttpContainer> c) {
    ct          = c->get_response_header("Content-Type");
    rid         = c->get_response_header("x-request-id");
    uncollected = c->get_response_header("server");
    absent      = c->get_response_header("x-nope");
  };

  comp.enqueue_request(req);
  comp.tick();

  // Matched despite the server's casing, and retrievable by any casing.
  EXPECT_EQ(ct, "application/json");
  EXPECT_EQ(rid, "abc-123");
  // Sent by the server but not requested — must not be stored.
  EXPECT_EQ(uncollected, "");
  EXPECT_EQ(absent, "");
}

// ── Response queue overflow does not permanently stall the automation ─────────
//
// Regression test for: if the main loop is blocked long enough for QUEUE_DEPTH
// (8) responses to pile up, the worker's subsequent xQueueSend to the response
// queue would fail (old code used pdMS_TO_TICKS(100)), req was deleted without
// calling on_complete_cb — permanently stalling the automation until reboot.
// No recovery mechanism existed.
//
// Fix: use portMAX_DELAY. The worker blocks until loop() drains at least one
// slot.  In the mock, portMAX_DELAY sends always succeed (simulating eventual
// unblock by the scheduler), so every on_complete_cb fires regardless of how
// full the response queue is.
//
// Uses IdfMockHttpRequestAsyncComponent (real execute_request_()) so the
// xQueueSend timeout in the production code is what is actually under test.
// The mock's xQueueSend enforces the depth cap for all *finite* timeouts;
// only portMAX_DELAY is allowed to exceed it.

TEST(HttpRequestAsync, IdfResponseQueueFullDoesNotStallAutomation) {
  g_idf_mock.reset();
  // status_codes queue is empty → esp_http_client_get_status_code() returns 200
  // by default for all requests.

  IdfMockHttpRequestAsyncComponent comp;

  const int QUEUE_CAP = 8;
  int complete_count = 0;

  // Step 1: Fill the response queue to capacity without draining the main loop.
  for (int i = 0; i < QUEUE_CAP; i++) {
    auto *req = make_request();
    req->on_complete_cb = [&]() { complete_count++; };
    comp.enqueue_request(req);
  }
  comp.pump_worker();            // Processes all 8; response queue is now full.
  ASSERT_EQ(complete_count, 0); // loop() not called yet — no callbacks fired.

  // Step 2: Enqueue and process one more request while the response queue is full.
  // With portMAX_DELAY: the send "blocks until a slot opens" (mock: always succeeds).
  // With the old pdMS_TO_TICKS(100): the mock enforces the depth cap for finite
  // timeouts, the send fails, req is deleted, and on_complete_cb is never called.
  {
    auto *req = make_request();
    req->on_complete_cb = [&]() { complete_count++; };
    comp.enqueue_request(req);
    comp.pump_worker();
  }

  // Step 3: Drain all responses — every on_complete_cb must have fired.
  comp.pump_responses();
  EXPECT_EQ(complete_count, QUEUE_CAP + 1);
}

// ── Write loop: zero-return stall fires on_error ──────────────────────────────
//
// Regression test for: if esp_http_client_write() returns 0 (no bytes written,
// no error), the write loop was `while (remaining > 0)` with `if (written < 0)
// break` — a 0 return never advanced the offset and never broke out, hanging
// forever.
//
// Fix: treat written <= 0 as an error (ESP_FAIL).  On the blocking IDF HTTP
// client, returning 0 with remaining > 0 is a stall/closed-connection condition
// and should never be retried.
//
// The test itself would hang (timeout) with the old code, so its completion is
// also an implicit assertion.

TEST(HttpRequestAsync, IdfWriteZeroReturnTriggersOnError) {
  g_idf_mock.reset();
  g_idf_mock.write_failure_mode = 1;  // write() returns 0 — the stall signal

  IdfMockHttpRequestAsyncComponent comp;

  bool error_called    = false;
  bool response_called = false;

  auto *req = make_request("http://example.com/submit", "POST");
  req->body = "key=value";  // non-empty body: write loop is entered
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb    = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();  // hangs forever on unfixed code; completes in O(1) with the fix

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);
  // write() must be called exactly once: the loop exits immediately on the
  // first 0 return instead of spinning endlessly.
  EXPECT_EQ(g_idf_mock.write_call_count, 1);
}

// ── Write loop: negative return also fires on_error ───────────────────────────
//
// Belt-and-suspenders: the existing negative-return path has always worked
// (written < 0 was already an error), but there was no dedicated test for it.
// This pins the behaviour explicitly so any refactor of the write loop will
// catch a regression here before it reaches hardware.

TEST(HttpRequestAsync, IdfWriteNegativeReturnTriggersOnError) {
  g_idf_mock.reset();
  g_idf_mock.write_failure_mode = 2;  // write() returns -1 — hard error

  IdfMockHttpRequestAsyncComponent comp;

  bool error_called    = false;
  bool response_called = false;

  auto *req = make_request("http://example.com/submit", "POST");
  req->body = "key=value";
  req->on_response_cb = [&](std::shared_ptr<HttpContainer>) { response_called = true; };
  req->on_error_cb    = [&]() { error_called = true; };

  comp.enqueue_request(req);
  comp.tick();

  EXPECT_TRUE(error_called);
  EXPECT_FALSE(response_called);
  EXPECT_EQ(g_idf_mock.write_call_count, 1);
}

// ═══════════════════════════════════════════════════════════════════════════════
// Nested action: reference types in Ts...
// ═══════════════════════════════════════════════════════════════════════════════
//
// An action nested inside the on_response of a capture_response request is
// generated with Ts... = (std::shared_ptr<HttpContainer>, std::string &): the
// outer body arrives as a non-const reference. These are primarily COMPILE-TIME
// guards — a non-mutable lambda in play_complex() makes the captured copies
// const and the translation unit does not build.
//
// The runtime assertions pin the ownership rule: args_tuple holds decayed
// copies, so what reaches the triggers and the automation chain is the closure's
// own copy, never the outer callback's stack frame.

using NestedAction = HttpRequestAsyncSendAction<std::shared_ptr<HttpContainer>, std::string &>;
using NestedStr = TemplatableValue<std::string, std::shared_ptr<HttpContainer>, std::string &>;
using NestedMethod = TemplatableValue<const char *, std::shared_ptr<HttpContainer>, std::string &>;

// Stands in for a further action chained after the nested HTTP action, with the
// same reference-carrying Ts...
class MockChainedRefAction : public esphome::Action<std::shared_ptr<HttpContainer>, std::string &> {
 public:
  void play(const std::shared_ptr<HttpContainer> &container, std::string &body) override {
    this->played = true;
    this->seen_body = body;
    body += "-touched";  // the target is the closure's copy, so this is safe
  }

  bool played{false};
  std::string seen_body;
};

// ── json: dict form nested in on_response ─────────────────────────────────────

TEST(HttpRequestAsync, NestedActionJsonDictWithReferenceInTs) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "inner-response"});

  NestedAction action(&comp);
  action.set_url(NestedStr("http://example.com/inner"));
  action.set_method(NestedMethod("POST"));
  action.set_capture_response(true);
  action.set_max_response_buffer_size(4096);

  // value() is invoked with Ts..., so with the outer body as std::string &.
  action.init_json(1);
  action.add_json(
      "echo", NestedStr(std::function<std::string(std::shared_ptr<HttpContainer>, std::string &)>(
                  [](std::shared_ptr<HttpContainer>, std::string &outer) { return outer; })));

  std::string trigger_saw_outer;
  std::string trigger_saw_inner;
  action.get_response_trigger()->add_callback(
      [&](std::shared_ptr<HttpContainer> inner_container, std::string &inner_body,
          std::shared_ptr<HttpContainer> outer_container, std::string &outer_body) {
        trigger_saw_inner = inner_body;
        trigger_saw_outer = outer_body;
      });

  MockChainedRefAction chained;
  action.set_next(&chained);

  // The outer on_response arguments. `outer_body` is a local on purpose — in the
  // component it is a local of on_response_cb, dead before the inner response.
  auto outer_container = std::make_shared<HttpContainer>();
  std::string outer_body = "outer-value";

  action.play_complex(outer_container, outer_body);

  comp.pump_worker();
  EXPECT_EQ(comp.last_request_body, R"({"echo":"outer-value"})");

  // The callbacks hold a copy, so this must not reach them.
  outer_body = "mutated-after-enqueue";

  comp.pump_responses();

  EXPECT_EQ(trigger_saw_inner, "inner-response");
  EXPECT_EQ(trigger_saw_outer, "outer-value");

  EXPECT_TRUE(chained.played);
  EXPECT_EQ(chained.seen_body, "outer-value");

  EXPECT_EQ(outer_body, "mutated-after-enqueue");  // never written through
  EXPECT_FALSE(action.is_running());
}

// ── json: lambda form nested in on_response ───────────────────────────────────

TEST(HttpRequestAsync, NestedActionJsonLambdaWithReferenceInTs) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({200, "inner-response"});

  NestedAction action(&comp);
  action.set_url(NestedStr("http://example.com/inner"));
  action.set_method(NestedMethod("POST"));
  action.set_capture_response(false);

  // json_func_ receives Ts... followed by the JsonObject root.
  std::string json_func_saw;
  action.set_json([&json_func_saw](std::shared_ptr<HttpContainer> outer_container,
                                   std::string &outer_body, JsonObject root) {
    json_func_saw = outer_body;
    root["echo"] = outer_body;
  });

  bool response_fired = false;
  action.get_response_trigger_no_body()->add_callback(
      [&](std::shared_ptr<HttpContainer>, std::shared_ptr<HttpContainer>, std::string &) {
        response_fired = true;
      });

  auto outer_container = std::make_shared<HttpContainer>();
  std::string outer_body = "outer-value";

  action.play_complex(outer_container, outer_body);
  comp.tick();

  EXPECT_EQ(json_func_saw, "outer-value");
  EXPECT_EQ(comp.last_request_body, R"({"echo":"outer-value"})");
  EXPECT_TRUE(response_fired);
}

// ── on_error path with a reference in Ts... ───────────────────────────────────
//
// on_error_cb captures args_tuple too. A 5xx response is enough to reach it.

TEST(HttpRequestAsync, NestedActionOnErrorWithReferenceInTs) {
  MockHttpRequestAsyncComponent comp;
  comp.set_next_response({500, ""});

  NestedAction action(&comp);
  action.set_url(NestedStr("http://example.com/inner"));
  action.set_method(NestedMethod("GET"));

  std::string error_saw_outer;
  action.get_error_trigger()->add_callback(
      [&](std::shared_ptr<HttpContainer>, std::string &outer_body) { error_saw_outer = outer_body; });

  auto outer_container = std::make_shared<HttpContainer>();
  std::string outer_body = "outer-value";

  action.play_complex(outer_container, outer_body);
  comp.tick();

  EXPECT_EQ(error_saw_outer, "outer-value");
  EXPECT_FALSE(action.is_running());  // on_complete_cb still ran after on_error
}

// ── Entry point ───────────────────────────────────────────────────────────────

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
