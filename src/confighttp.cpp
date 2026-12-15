/**
 * @file src/confighttp.cpp
 * @brief Web UI HTTPS listener lifecycle and module shutdown.
 */
#include "confighttp.h"
#include "ai/http_stream.h"
#include "config.h"
#include "confighttp/local_auth_token.h"
#include "confighttp/devices_events.h"
#include "confighttp/panel_bind.h"
#include "confighttp/routes.h"
#include "confighttp/types.h"
#include "globals.h"
#include "image_enhancement/api.h"
#include "file_handler.h"
#include "logging.h"
#include "network.h"
#include "sparxie/runtime.h"
#include <atomic>
#include <latch>
#include <optional>
#include <thread>

using namespace std::literals;

namespace confighttp {
  void
  start() {
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    if (!local_auth_token::initialize()) {
      BOOST_LOG(error) << "Local Web UI credential initialization failed; local API requests will require another credential";
    }
    else {
      local_auth_token::start_monitor();
    }

    auto port_https = net::map_port(PORT_HTTPS);

    https_server_t server { config::nvhttp.cert, config::nvhttp.pkey };
    register_routes(server);
    ::sparxie::note_host_started();
    server.config.reuse_address = true;
    // 0.3-11: the management listener is loopback-only in a shipped build; see panel_bind.h.
    server.config.address = panel_bind::address();
    server.config.port = port_https;

    // A health check asks for several groups at once, and each handler blocks until
    // that group's probe budget. Two threads let one encoder probe stall every other
    // page. Eight keeps a slow probe from taking the whole UI without a large pool.
    server.config.thread_pool_size = 8;
    // Enforce the limit while Beast is parsing and buffering the request, before
    // individual handlers parse it. This still leaves headroom for the 10 MiB
    // base64 cover-upload endpoint.
    server.config.max_request_streambuf_size = 16 * 1024 * 1024;

    auto accept_and_run = [&](https_server_t *server,
                            const char *listener_name,
                            std::string listener_address,
                            bool required,
                            const std::shared_ptr<std::latch> &startup_latch,
                            const std::shared_ptr<std::atomic_bool> &startup_signaled) {
      const auto signal_startup = [&]() {
        if (startup_latch && startup_signaled && !startup_signaled->exchange(true)) {
          startup_latch->count_down();
        }
      };
      try {
        server->start([listener_name,
                        listener_address = std::move(listener_address),
                        startup_latch,
                        startup_signaled](unsigned short port) {
          if (startup_latch && startup_signaled && !startup_signaled->exchange(true)) {
            startup_latch->count_down();
          }
          BOOST_LOG(debug) << "Configuration UI listener ["sv << listener_name << "] ready at [https://"
                           << listener_address << ':' << port << "]"sv;
        });
        // start() also returns, without a ready call, when shutdown stopped the server before it began: whoever waits for the start must not wait on.
        signal_startup();
      }
      catch (boost::system::system_error &err) {
        signal_startup();
        // It's possible the exception gets thrown after calling server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }
        if (!required) {
          BOOST_LOG(warning) << "Optional Configuration UI listener ["sv << listener_name
                             << "] could not start on ["sv << listener_address << ':' << port_https
                             << "]: "sv << err.what();
          return;
        }
        BOOST_LOG(fatal) << "Couldn't start Configuration HTTPS server on port ["sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
      catch (std::exception &err) {
        signal_startup();
        if (shutdown_event->peek()) {
          return;
        }
        if (!required) {
          BOOST_LOG(warning) << "Optional Configuration UI listener ["sv << listener_name
                             << "] failed on ["sv << listener_address << ':' << port_https
                             << "]: "sv << err.what();
          return;
        }
        BOOST_LOG(fatal) << "Configuration HTTPS server failed to start: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    const auto listener_host = [](const std::string &address) {
      boost::system::error_code error;
      const auto parsed = boost::asio::ip::make_address(address, error);
      return error ? address : net::addr_to_url_escaped_string(parsed);
    };

    std::thread tcp {
      accept_and_run,
      &server,
      "management",
      listener_host(server.config.address),
      true,
      nullptr,
      nullptr
    };

    // Wait for any event
    shutdown_event->view();

    local_auth_token::stop_monitor();
    devices_events::shutdown();
    ai::http::shutdown_streams();
    image_enhancement::api::shutdown();
    ::sparxie::stop_art_refresh();
    server.stop();

    tcp.join();
  }
}  // namespace confighttp
