/**
 * @file src/sml/session_control.h
 * @brief 0.2-11: which client may drive the running session.
 *
 * Exactly one paired client holds the control token at a time. A claim is
 * accepted only when nobody holds it; the token is never taken over silently.
 * The token is cleared by the session lifecycle itself (a disconnect clears
 * it), so nothing here is periodic and no client has to poll.
 *
 * The token is advisory: the client's own input path honours it. A modified
 * client could ignore it — accepted trade-off for a self-hosted LAN (README).
 */
#pragma once

#include <string>

namespace sml::session_control {
  struct answer_t {
    bool ok { false };
    std::string reason;       ///< "occupied" / "not_controller" when ok is false
    std::string holder_name;  ///< name of the client that holds the token
  };

  /**
   * @brief Ask for the control token.
   * @return ok when nobody holds it (or this client already holds it);
   *         otherwise reason "occupied" and the holder's name.
   */
  answer_t
  claim(const std::string &uuid, const std::string &name);

  /**
   * @brief Give the token back. Only the holder can, everyone else gets
   *        reason "not_controller".
   */
  answer_t
  release(const std::string &uuid);

  /**
   * @brief A session of @p uuid ended: drop the token if that client held it.
   *        Called from the session lifecycle, never from a timer.
   */
  void
  forget_session(const std::string &uuid);

  /// UUID of the client that currently holds the token; empty when nobody does.
  std::string
  holder_uuid();

  /**
   * @brief Seconds since the current holder claimed. Only consulted on a claim
   *        to decide whether a token whose session never showed up is abandoned.
   *        Nothing calls this on a timer.
   */
  double
  holder_idle_seconds();
}  // namespace sml::session_control
