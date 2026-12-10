/**
 * @file src/sml/session_control.cpp
 * @brief 0.2-11: single-controller token, see session_control.h.
 */
#include "src/sml/session_control.h"

#include <algorithm>
#include <chrono>
#include <mutex>

#include "src/log_text.h"
#include "src/logging.h"

using namespace std::literals;

namespace sml::session_control {
  namespace {
    std::mutex holder_mutex;
    std::string holder_uuid_value;
    std::string holder_name_value;
    std::chrono::steady_clock::time_point holder_since_value;

    std::string
    masked(const std::string &uuid) {
      const auto visible = std::min<std::size_t>(uuid.size(), 8);
      return uuid.empty() ? std::string { "-" } : std::string { uuid.substr(0, visible) } + "...";
    }
  }  // namespace

  answer_t
  claim(const std::string &uuid, const std::string &name) {
    answer_t out;
    if (uuid.empty()) {
      out.reason = "no_identity"sv;
      return out;
    }

    std::lock_guard lock { holder_mutex };
    if (!holder_uuid_value.empty() && holder_uuid_value != uuid) {
      out.reason = "occupied"sv;
      out.holder_name = holder_name_value;
      return out;
    }

    holder_uuid_value = uuid;
    holder_name_value = name;
    holder_since_value = std::chrono::steady_clock::now();
    out.ok = true;
    out.holder_name = name;
    BOOST_LOG(info) << "SmlControl: claim accepted [client="sv << masked(uuid) << ", name="sv
                    << logging::quoted_name(name) << ']';
    return out;
  }

  answer_t
  release(const std::string &uuid) {
    answer_t out;
    std::lock_guard lock { holder_mutex };
    if (uuid.empty() || holder_uuid_value != uuid) {
      out.reason = "not_controller"sv;
      out.holder_name = holder_name_value;
      return out;
    }

    BOOST_LOG(info) << "SmlControl: release [client="sv << masked(uuid) << ", name="sv
                    << logging::quoted_name(holder_name_value) << ']';
    holder_uuid_value.clear();
    holder_name_value.clear();
    out.ok = true;
    return out;
  }

  void
  forget_session(const std::string &uuid) {
    if (uuid.empty()) {
      return;
    }
    std::lock_guard lock { holder_mutex };
    if (holder_uuid_value != uuid) {
      return;
    }
    BOOST_LOG(info) << "SmlControl: session gone, control cleared [client="sv << masked(uuid)
                    << ", name="sv << logging::quoted_name(holder_name_value) << ']';
    holder_uuid_value.clear();
    holder_name_value.clear();
  }

  std::string
  holder_uuid() {
    std::lock_guard lock { holder_mutex };
    return holder_uuid_value;
  }

  double
  holder_idle_seconds() {
    std::lock_guard lock { holder_mutex };
    if (holder_uuid_value.empty()) {
      return 0.0;
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - holder_since_value).count();
  }
}  // namespace sml::session_control
