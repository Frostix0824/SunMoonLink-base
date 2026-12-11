/**
 * @file src/confighttp/devices_events.h
 * @brief Fact-only push channel for the local panel's device list.
 *
 * 0.2-20 rework: the panel used to poll GET /api/clients/list every five
 * seconds. That polling is gone. core now pushes one event - literally
 * {"kind":"devicesChanged"} - on the three places where the trust list
 * changes (a peer's pair request was accepted, /sml/unpair removed an entry,
 * POST /api/clients/remove removed an entry). The payload carries no address,
 * name, certificate or count; the panel re-reads the list itself once.
 */
#pragma once

#include "src/confighttp/types.h"

namespace confighttp::devices_events {
  /** GET /api/clients/events: text/event-stream, loopback + local token only. */
  void
  register_routes(https_server_t &server);

  /**
   * @brief Push {"kind":"devicesChanged"} to every subscriber.
   *
   * Never blocks the caller: a frame is queued per connection (bounded at
   * eight) and written by the connection's own executor. A full queue drops
   * the frame and bumps a counter instead of waiting for a socket.
   */
  void
  publish_devices_changed();

  /** Join the keepalive thread, drop every subscriber (Web UI shutdown). */
  void
  shutdown();
}  // namespace confighttp::devices_events
