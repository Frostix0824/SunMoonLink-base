/**
 * @file src/confighttp/panel_bind.h
 * @brief Where the management listener (47990) listens — 0.3-11 policy in one place.
 *
 * A shipped package answers the management API on 127.0.0.1 and nowhere else. The panel and the
 * client-side tooling talk to it over loopback with `X-Sunshine-Local-Token`; remote management is
 * not a capability of the release build. `sml_web_bind` therefore does not exist for a shipped
 * binary: the key is dropped while parsing and the listener only reports that it was ignored.
 *
 * A development build (`-DSML_DEV_BUILD=ON`, run with `SML_DEV=1`) honours the key so the
 * management surface can be exercised from another machine, and every non-loopback value is
 * announced at warning level instead of quietly opening up.
 *
 * The development gate is compile-time on purpose: no environment variable, config key or
 * command-line flag inside a shipped package can reach it.
 */
#pragma once

#include "src/config.h"
#include "src/logging.h"

#include <string>
#include <string_view>

namespace confighttp::panel_bind {
  using namespace std::literals;

  inline constexpr std::string_view loopback_v4 { "127.0.0.1" };

  inline bool
  address_is_loopback(const std::string_view address) {
    return address == loopback_v4 || address == "::1"sv;
  }

  /// True only in a developer build that was started with SML_DEV=1.
  inline bool
  dev_mode() {
#ifdef SML_DEV_BUILD
    const char *dev = std::getenv("SML_DEV");
    return dev != nullptr && *dev != '\0' && std::string_view { dev } != "0"sv;
#else
    return false;
#endif
  }

  /// The address the management listener binds to, logging the decision once at startup.
  inline std::string
  address() {
#ifdef SML_DEV_BUILD
    if (dev_mode() && !config::sunshine.sml_web_bind.empty()) {
      const std::string &configured = config::sunshine.sml_web_bind;
      if (address_is_loopback(configured)) {
        BOOST_LOG(info) << "SML_DEV=1: management listener on the configured loopback address ["sv << configured << ']';
        return configured;
      }
      BOOST_LOG(warning) << "SML_DEV=1: management listener binds ["sv << configured
                         << "] — the management API is reachable from the local network"sv;
      return configured;
    }
#endif
    // Shipped behaviour, and the development default: loopback only.
    if (config::sunshine.sml_web_bind_ignored) {
      BOOST_LOG(info) << "sml_web_bind is ignored in this build: the management listener stays on 127.0.0.1"sv;
    }
#ifdef SML_DEV_BUILD
    if (!dev_mode() && !config::sunshine.sml_web_bind.empty()) {
      BOOST_LOG(info) << "sml_web_bind is only honoured with SML_DEV=1: the management listener stays on 127.0.0.1"sv;
    }
#endif
    return std::string { loopback_v4 };
  }
}  // namespace confighttp::panel_bind
