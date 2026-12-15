#pragma once

#include <memory>
#include <string>

#include <openssl/x509.h>

#include "src/client_family.h"
#include "src/nvhttp.h"

namespace nvhttp::pairing {

  using resp_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Response>;
  using req_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Request>;
  using resp_http_t = std::shared_ptr<typename web::ServerBase<web::HTTP>::Response>;
  using req_http_t = std::shared_ptr<typename web::ServerBase<web::HTTP>::Request>;

  void
  set_credentials(const std::string &pkey, const std::string &cert);

  /**
   * @brief Adds a client certificate to the trust list, or keeps the entry a
   * certificate already there has, and returns that entry's UUID.
   *
   * The entry keeps its UUID and its per-client settings when the certificate
   * is already paired; only the name and the family observation are updated.
   */
  std::string
  add_authorized_client(const std::string &name, std::string &&cert, client_family::record_t family);

  /**
   * @brief Rebuilds the runtime TLS client-trust chain from the in-memory
   *        client list (enabled entries only).
   *
   * Used after a trust-list change that does not go through the pairing
   * handshake (POST /api/clients/import, enable/disable, unpair, erase-all).
   * The TLS verify callback reads this chain on every new handshake, so the
   * change takes effect immediately without restarting the service.
   */
  void
  reload_authorized_clients();

  void
  load_state();

  std::string
  client_uuid_for_cert(const X509 *cert);

  const char *
  verify_client_certificate(X509 *cert, bool close_verify_safe);

  void
  pair_https(resp_https_t response, req_https_t request);

  void
  pair_http(resp_http_t response, req_http_t request);

  /**
   * @brief 0.3-45: PBKDF2 verifier state shared by POST /sml/pair and
   *        POST /api/clients/import. Both paths verify against the same
   *        salt/iter/verifier and share the same per-peer failure bucket
   *        (five wrong passwords -> 60 s lock).
   */
  enum class pair_password_result_e { ok, bad_password, locked, no_secret };

  struct pair_password_check_t {
    pair_password_result_e result { pair_password_result_e::bad_password };
    int retry_after { 0 };
  };

  /// Verify a password and record a failure on the shared limiter bucket.
  pair_password_check_t
  check_pairing_password(const std::string &password, const std::string &peer_key);

  /// Clear the failure bucket for a peer after a successful pair/import.
  void
  clear_pairing_password_failures(const std::string &peer_key);

  /// True once a PBKDF2 verifier has been stored (B2 change gate).
  bool
  has_pairing_verifier();

  /// Pure constant-time verification without failure counting (B2 gate).
  bool
  verify_pairing_password_now(const std::string &password);

  /**
   * @brief 0.3-45: stores the PBKDF2 verifier (salt/iter/verifier hex) and
   *        this machine's device name in the core state file, clearing any
   *        legacy unsalted hash.
   * @return false when the material is malformed or the state cannot be saved.
   */
  bool
  set_sml_pairing_verifier(const std::string &salt_hex, int iter, const std::string &verifier_hex, const std::string &device_name);

  /**
   * @brief 0.2-09b: certificate exchange route served without a paired
   *        certificate (POST /sml/pair on 47984).
   */
  void
  sml_pair_https(resp_https_t response, req_https_t request);

  /**
   * @brief 0.2-20: symmetric delete. POST /sml/unpair on 47984. The caller's
   *        own client certificate identifies the trust-list entry to remove;
   *        a certificate that is not in the list answers 403 not_paired.
   */
  void
  sml_unpair_https(resp_https_t response, req_https_t request);

  /**
   * @brief 0.2-27: authoritative mTLS peer verdict. GET /sml/peercheck on
   *        47984. Reached through allow_unpaired on purpose: a certificate
   *        deleted from named_devices no longer verifies at the TLS gate, and
   *        the answer must still be an explicit HTTP 403 with an XML
   *        <status>403</status> body instead of a handshake failure / 500.
   *        A certificate present and enabled in the trust list answers 200.
   */
  void
  sml_peercheck_https(resp_https_t response, req_https_t request);

  /**
   * @brief 0.2-09b: JSON array of peers that paired into this machine
   *        ([{ip, name, at}]) so the local panel can add their cards.
   */
  std::string
  sml_peers_json();

  /**
   * @brief 0.2-11: drop the peer record of a device that was just removed
   *        from this host's trust list.
   *
   * The local panel creates the missing cards from this list, so a stale
   * record would bring a deleted card back on the next refresh. Matched by
   * reported name or by the socket address the peer paired from; an empty
   * value never matches.
   */
  void
  forget_sml_peer(const std::string &name, const std::string &ip);

}  // namespace nvhttp::pairing
