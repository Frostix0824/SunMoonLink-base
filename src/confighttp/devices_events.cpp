/**
 * @file src/confighttp/devices_events.cpp
 * @brief See src/confighttp/devices_events.h.
 *
 * Wire format is plain SSE. Every real event is one "data:" line; the keepalive
 * is a bare comment line ": ping" so a reader that only looks at "data:" can
 * never mistake it for work to do.
 */
#include "src/confighttp/devices_events.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "src/confighttp/auth.h"
#include "src/confighttp/local_auth_token.h"
#include "src/logging.h"
#include "src/network.h"

using namespace std::literals;

namespace confighttp::devices_events {
  namespace {
    /* One panel window is one subscriber; four leaves room for a second copy of
     * the app during a test without letting a leaked client hold sockets
     * forever. */
    constexpr std::size_t max_subscribers { 4 };
    /* Per-connection frame queue. An event is a dozen bytes, so eight frames
     * are a few hundred bytes; anything beyond that means the reader is gone
     * or wedged and the frame is not worth waiting for. */
    constexpr std::size_t max_queued_frames { 8 };
    constexpr auto keepalive_period { 15s };
    constexpr auto ready_frame { ": devices-stream-ready\n\n"sv };
    constexpr auto ping_frame { ": ping\n\n"sv };
    constexpr auto changed_frame { "data: {\"kind\":\"devicesChanged\"}\n\n"sv };

    struct subscriber_t {
      resp_https_t resp;
      std::atomic_bool alive { true };
      // Guards pending/writing; never held while touching the socket.
      std::mutex mu;
      std::deque<std::string> pending;
      bool writing { false };
      std::size_t dropped { 0 };
      // Per-connection keepalive deadline, so a stream that just opened still
      // waits a full period for its first ping instead of inheriting the
      // phase of an older connection.
      std::chrono::steady_clock::time_point next_ping;
    };

    std::mutex g_mu;
    std::vector<std::shared_ptr<subscriber_t>> g_subs;
    std::atomic<std::size_t> g_dropped_frames { 0 };
    std::atomic<std::size_t> g_published { 0 };

    std::thread g_keepalive;
    std::mutex g_keepalive_mu;
    std::condition_variable g_keepalive_cv;
    bool g_keepalive_stop { false };

    bool
    live(const std::shared_ptr<subscriber_t> &sub) {
      if (!sub->alive.load(std::memory_order_acquire)) return false;
      return !sub->resp->closed();
    }

    // Caller holds g_mu.
    void
    prune_dead_locked() {
      const auto before = g_subs.size();
      g_subs.erase(
        std::remove_if(g_subs.begin(), g_subs.end(), [](const std::shared_ptr<subscriber_t> &sub) {
          return !live(sub);
        }),
        g_subs.end());
      if (g_subs.size() != before) {
        BOOST_LOG(info) << "SMLDevEvents: "sv << (before - g_subs.size()) << " subscriber(s) went away, "sv
                        << g_subs.size() << " left"sv;
      }
    }

    void
    pump(const std::shared_ptr<subscriber_t> &sub);

    void
    enqueue(const std::shared_ptr<subscriber_t> &sub, std::string_view frame) {
      if (!live(sub)) return;
      {
        std::lock_guard lock { sub->mu };
        if (sub->pending.size() >= max_queued_frames) {
          sub->dropped += 1;
          const auto total = g_dropped_frames.fetch_add(1, std::memory_order_relaxed) + 1;
          BOOST_LOG(warning) << "SMLDevEvents: frame dropped, queue full (conn="sv << sub->dropped
                             << " total="sv << total << ')';
          return;
        }
        sub->pending.emplace_back(std::string { frame });
      }
      pump(sub);
    }

    /**
     * Write at most one frame, then let the completion callback write the next.
     * The caller has already left sub->mu; the socket itself is only touched
     * through the response's own executor, so no request thread ever waits on
     * it.
     */
    void
    pump(const std::shared_ptr<subscriber_t> &sub) {
      std::string frame;
      {
        std::lock_guard lock { sub->mu };
        if (sub->writing || sub->pending.empty() || !sub->alive.load(std::memory_order_acquire)) return;
        frame = std::move(sub->pending.front());
        sub->pending.pop_front();
        sub->writing = true;
      }
      try {
        *sub->resp << frame;
        sub->resp->send([sub](const web::error_code &ec) {
          if (ec) sub->alive.store(false, std::memory_order_release);
          {
            std::lock_guard lock { sub->mu };
            sub->writing = false;
          }
          if (!ec) pump(sub);
        });
      }
      catch (const std::exception &e) {
        BOOST_LOG(debug) << "SMLDevEvents: write failed: "sv << e.what();
        sub->alive.store(false, std::memory_order_release);
        std::lock_guard lock { sub->mu };
        sub->writing = false;
      }
    }

    void
    keepalive_loop() {
      using clock = std::chrono::steady_clock;
      std::unique_lock lock { g_keepalive_mu };
      while (!g_keepalive_stop) {
        if (g_keepalive_cv.wait_for(lock, 1s, [] { return g_keepalive_stop; })) break;
        lock.unlock();
        const auto now = clock::now();
        std::vector<std::shared_ptr<subscriber_t>> due;
        {
          std::lock_guard gate { g_mu };
          prune_dead_locked();
          for (auto &sub : g_subs) {
            if (sub->next_ping <= now) {
              sub->next_ping = now + keepalive_period;
              due.push_back(sub);
            }
          }
        }
        for (auto &sub : due) enqueue(sub, ping_frame);
        lock.lock();
      }
    }

    void
    start_keepalive_once() {
      std::lock_guard lock { g_keepalive_mu };
      if (g_keepalive.joinable() || g_keepalive_stop) return;
      g_keepalive = std::thread { keepalive_loop };
    }

    void
    handle_events(resp_https_t response, req_https_t request) {
      const auto peer = request->remote_endpoint().address();
      const bool forwarded = request->header.find("x-forwarded-for") != request->header.end() ||
                             request->header.find("forwarded") != request->header.end() ||
                             request->header.find("x-real-ip") != request->header.end();
      if (!peer.is_loopback() || forwarded) {
        BOOST_LOG(warning) << "SMLDevEvents: refused a request from ["sv
                           << net::addr_to_normalized_string(peer) << ']';
        response->write(web::StatusCode::forbidden,
          R"({"error":"The events route is available only on this machine"})",
          { { "Content-Type", "application/json" } });
        return;
      }

      // Same browser/local-token policy as every other Web UI route.
      if (!authenticate(response, request)) return;

      // A wrong or missing token must not open a stream: answer 401 and stop.
      const auto token_range = request->header.equal_range(std::string { local_auth_token::header_name });
      if (token_range.first == token_range.second ||
          std::next(token_range.first) != token_range.second ||
          !local_auth_token::matches(token_range.first->second)) {
        BOOST_LOG(warning) << "SMLDevEvents: local token missing or wrong"sv;
        response->write(web::StatusCode::unauthorized,
          R"({"error":"The local token is required"})",
          { { "Content-Type", "application/json" } });
        return;
      }

      {
        std::lock_guard lock { g_mu };
        prune_dead_locked();
        if (g_subs.size() >= max_subscribers) {
          BOOST_LOG(warning) << "SMLDevEvents: too many subscribers ("sv << g_subs.size()
                             << "/"sv << max_subscribers << ')';
          response->write(web::StatusCode::too_many_requests,
            R"({"error":"too_many_event_streams"})",
            { { "Content-Type", "application/json" } });
          return;
        }
      }

      const auto sub = std::make_shared<subscriber_t>();
      sub->resp = std::move(response);
      sub->resp->close_connection_after_response = true;
      sub->next_ping = std::chrono::steady_clock::now() + keepalive_period;

      web::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "text/event-stream");
      headers.emplace("Cache-Control", "no-cache");
      headers.emplace("Connection", "keep-alive");
      headers.emplace("X-Accel-Buffering", "no");
      sub->resp->write(headers);
      sub->resp->send();

      {
        std::lock_guard lock { g_mu };
        g_subs.push_back(sub);
        BOOST_LOG(info) << "SMLDevEvents: panel subscribed ("sv << g_subs.size() << "/"sv
                        << max_subscribers << ')';
      }
      enqueue(sub, ready_frame);
      start_keepalive_once();
    }
  }  // namespace

  void
  register_routes(https_server_t &server) {
    server.resource["^/api/clients/events$"]["GET"] = handle_events;
  }

  void
  publish_devices_changed() {
    std::vector<std::shared_ptr<subscriber_t>> snapshot;
    {
      std::lock_guard lock { g_mu };
      prune_dead_locked();
      snapshot = g_subs;
    }
    if (snapshot.empty()) return;
    g_published.fetch_add(1, std::memory_order_relaxed);
    for (auto &sub : snapshot) enqueue(sub, changed_frame);
  }

  void
  shutdown() {
    {
      std::lock_guard lock { g_keepalive_mu };
      g_keepalive_stop = true;
      g_keepalive_cv.notify_all();
    }
    if (g_keepalive.joinable()) g_keepalive.join();
    std::lock_guard lock { g_mu };
    g_subs.clear();
    BOOST_LOG(info) << "SMLDevEvents: stopped, published="sv << g_published.load()
                    << " dropped="sv << g_dropped_frames.load();
  }
}  // namespace confighttp::devices_events
