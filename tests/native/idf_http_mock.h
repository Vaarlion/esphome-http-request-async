#pragma once
/**
 * Controllable state for the esp_http_client mock.
 *
 * Set up g_idf_mock before calling tick(), then inspect it afterwards to verify
 * that execute_request_() made the right IDF calls.  Always call reset() at the
 * start of each test that uses IdfMockHttpRequestAsyncComponent.
 *
 * Design rules:
 *   - status_codes is a queue: one code consumed per get_status_code() call,
 *     which corresponds to one fetch_headers() / redirect hop.
 *   - response_headers are fired on every fetch_headers() call (including
 *     redirect hops).  The component clears container->response_headers_ before
 *     each redirect, so only headers from the *last* hop are visible in on_response.
 *   - response_body is readable via esp_http_client_read() on the final hop only
 *     (the mock resets the read position on each open()).
 */

#include <functional>
#include <initializer_list>
#include <map>
#include <queue>
#include <string>

#include "mocks/esp_http_client.h"  // for esp_http_client_method_t

struct IdfHttpMockState {
  // ── Response sequence ─────────────────────────────────────────────────────
  std::queue<int>  status_codes;  ///< One code consumed per get_status_code() call.
  int64_t          hdr_len{0};    ///< Value returned by fetch_headers() (Content-Length; -1=chunked).
  std::string      response_body; ///< Body returned by read() on the final hop.

  /// Headers fired by the event handler on every fetch_headers() call.
  /// key: header name in the casing the server would send (any case is matched).
  std::map<std::string, std::string> response_headers;

  // ── Redirect control ──────────────────────────────────────────────────────
  bool redirection_has_location{true}; ///< false → set_redirection() returns ESP_FAIL.
  bool open_fails{false};              ///< true  → open() returns ESP_FAIL.

  // ── Write control ─────────────────────────────────────────────────────────
  /// Controls what esp_http_client_write() returns:
  ///   0 = normal (returns len — all bytes written)
  ///   1 = stall   (returns 0 — the partial-write / non-blocking retry signal)
  ///   2 = error   (returns -1)
  int write_failure_mode{0};

  // ── Call tracking ─────────────────────────────────────────────────────────
  int  open_call_count{0};
  int  close_call_count{0};
  int  fetch_headers_call_count{0};
  int  set_redirection_call_count{0};
  int  set_method_call_count{0};
  int  write_call_count{0};
  int  read_call_count{0};

  // ── Hooks ─────────────────────────────────────────────────────────────────
  /// Run inside fetch_headers() / read(), standing in for the main loop acting while the worker waits.
  std::function<void()> on_fetch_headers;
  std::function<void()> on_read;
  esp_http_client_method_t last_set_method{HTTP_METHOD_GET};
  int  last_open_write_len{0}; ///< write_len arg passed to the most recent open().
  const char *last_init_cert_pem{nullptr}; ///< cert_pem passed to the most recent init().
  int  last_init_timeout_ms{0};          ///< timeout_ms passed to the most recent init().

  // ── Helpers ───────────────────────────────────────────────────────────────

  void reset() {
    while (!status_codes.empty())
      status_codes.pop();
    hdr_len = 0;
    response_body.clear();
    response_headers.clear();
    redirection_has_location = true;
    open_fails = false;
    write_failure_mode = 0;
    open_call_count = 0;
    close_call_count = 0;
    fetch_headers_call_count = 0;
    set_redirection_call_count = 0;
    set_method_call_count = 0;
    write_call_count = 0;
    read_call_count = 0;
    on_fetch_headers = nullptr;
    on_read = nullptr;
    last_set_method = HTTP_METHOD_GET;
    last_open_write_len = 0;
    last_init_cert_pem = nullptr;
    last_init_timeout_ms = 0;
  }

  void push_statuses(std::initializer_list<int> codes) {
    for (int c : codes)
      status_codes.push(c);
  }
};

/// Singleton — defined in idf_http_mock.cpp; include this header to access it.
extern IdfHttpMockState g_idf_mock;
