/**
 * @file src/confighttp/clients.cpp
 * @brief Web UI clients handlers and routes.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

#include "clients.h"
#include "client_sessions.h"
#include "pair_link.h"
#include "src/config.h"
#include "src/confighttp/auth.h"
#include "src/confighttp/common.h"
#include "src/confighttp/devices_events.h"
#include "src/confighttp/local_auth_token.h"
#include "src/confighttp/pairing.h"
#include "src/crypto.h"
#include "src/display_device/color_profile.h"
#include "src/hdr/client_display_capabilities.h"
#include "src/logging.h"
#include "src/network.h"
#include "src/nvhttp.h"
#include "src/nvhttp/pairing.h"
#include "src/process.h"
#include "src/public_address.h"
#include "src/rtsp.h"
#include "src/stream.h"
#include "src/utility.h"
#include "src/webhook/webhook.h"
#include <boost/property_tree/json_parser.hpp>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <set>
#include <sstream>
#ifdef _WIN32
  #include "src/platform/windows/display_device/color_profile.h"
#endif

using namespace std::literals;
using json = nlohmann::json;

namespace confighttp::clients {
  namespace pt = boost::property_tree;

  using namespace confighttp;

  namespace {
    void
    saveClients(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;
      if (!authenticate(response, request)) return;

      print_req(request);

      nlohmann::json output {
        { "status", false },
      };

      try {
        std::stringstream body;
        body << request->content.rdbuf();
        const auto input = nlohmann::json::parse(body.str());
        if (!input.is_object()) {
          throw std::invalid_argument("clients must be a serialized JSON array");
        }
        const auto clients_it = input.find("clients");
        if (clients_it == input.end() || !clients_it->is_string()) {
          throw std::invalid_argument("clients must be a serialized JSON array");
        }

        const auto serialized_clients = clients_it->get<std::string>();
        constexpr std::size_t max_clients_config_size { 1024 * 1024 };
        if (serialized_clients.size() > max_clients_config_size) {
          throw std::invalid_argument("clients configuration is too large");
        }

        const auto clients = nlohmann::json::parse(serialized_clients);
        if (!clients.is_array()) {
          throw std::invalid_argument("clients must contain a JSON array");
        }
        if (clients.size() > 1024) {
          throw std::invalid_argument("too many client settings");
        }

        std::set<std::string> uuids;
        for (const auto &client : clients) {
          if (!client.is_object()) {
            throw std::invalid_argument("each client setting must be an object");
          }

          if (const auto uuid_it = client.find("uuid"); uuid_it != client.end()) {
            if (!uuid_it->is_string() || uuid_it->get_ref<const std::string &>().size() > 128) {
              throw std::invalid_argument("client uuid must be a string of at most 128 bytes");
            }
            const auto &uuid = uuid_it->get_ref<const std::string &>();
            if (!uuid.empty() && !uuids.insert(uuid).second) {
              throw std::invalid_argument("client uuid must be unique");
            }
          }

          if (const auto name_it = client.find("name"); name_it != client.end() &&
                                                        (!name_it->is_string() || name_it->get_ref<const std::string &>().size() > 256)) {
            throw std::invalid_argument("client name must be a string of at most 256 bytes");
          }

          if (const auto profile_it = client.find("hdrProfile"); profile_it != client.end()) {
            if (!profile_it->is_string()) {
              throw std::invalid_argument("HDR profile must be a string");
            }
            const auto &profile = profile_it->get_ref<const std::string &>();
            if (!profile.empty() && !display_device::color_profile::is_valid_profile_basename(profile)) {
              throw std::invalid_argument("HDR profile must be an installed .icc or .icm filename");
            }
          }

          const auto brightness_mode = client.value("hdrBrightnessMode", "auto");
          if (brightness_mode != "auto" && brightness_mode != "manual") {
            throw std::invalid_argument("HDR brightness mode must be auto or manual");
          }
          if (brightness_mode == "manual") {
            const auto read_brightness = [&](const char *field) -> float {
              const auto value = client.find(field);
              if (value == client.end() || !value->is_number()) {
                throw std::invalid_argument(std::string { "manual HDR brightness requires numeric " } + field);
              }
              const float number = value->get<float>();
              if (!std::isfinite(number)) {
                throw std::invalid_argument(std::string { field } + " must be finite");
              }
              return number;
            };

            const auto validated = hdr::validate_client_display_capabilities(
              read_brightness("hdrBrightnessMaxNits"),
              read_brightness("hdrBrightnessMinNits"),
              read_brightness("hdrBrightnessMaxFullFrameNits"));
            if (!validated.capabilities.reported) {
              throw std::invalid_argument(validated.fallback_reason);
            }
          }
        }

        if (!config::save_clients_config(serialized_clients)) {
          output["error"] = "failed to persist client settings";
        }
        else {
          output["status"] = true;
        }
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "SaveClients: "sv << e.what();
        output["error"] = e.what();
      }

      send_response(response, output);
    }

    /**
     * POST /api/clients/import: adds one client certificate to this host's
     * trust list.
     *
     * A paired certificate is the whole of a client's identity here, so this
     * route is reachable only from this machine. The local token is issued to
     * this machine's panel and means nothing elsewhere; the peer address and
     * the forwarding headers are checked as well, because a reverse proxy on
     * this machine keeps a loopback peer address while it forwards a request
     * from another machine.
     */
    void
    importClient(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;

      // The local token is issued to this machine's panel and means nothing elsewhere; the peer address and the forwarding headers are checked as well, because a reverse proxy on
      // this machine keeps a loopback peer address while it forwards a request from another machine. The network layer answers first, so a remote caller never learns whether its
      // credentials would have passed.
      const auto peer = request->remote_endpoint().address();
      const bool forwarded = request->header.find("x-forwarded-for") != request->header.end() ||
                             request->header.find("forwarded") != request->header.end() ||
                             request->header.find("x-real-ip") != request->header.end();
      if (!peer.is_loopback() || forwarded) {
        BOOST_LOG(warning) << "ImportClient: refused a request from ["sv << net::addr_to_normalized_string(peer) << ']';
        write_json_error(std::move(response), web::StatusCode::forbidden, "The import route is available only on this machine");
        return;
      }

      if (!authenticate(response, request)) return;

      print_req(request);

      const auto token_range = request->header.equal_range(std::string { local_auth_token::header_name });
      if (token_range.first == token_range.second ||
          std::next(token_range.first) != token_range.second ||
          !local_auth_token::matches(token_range.first->second)) {
        BOOST_LOG(warning) << "ImportClient: local token missing or wrong"sv;
        write_json_error(std::move(response), web::StatusCode::forbidden, "The local token is required");
        return;
      }

      nlohmann::json output {
        { "status", false },
      };

      try {
        std::stringstream body;
        body << request->content.rdbuf();
        const auto input = nlohmann::json::parse(body.str());
        if (!input.is_object()) {
          throw std::invalid_argument("name and cert are required");
        }

        // 0.3-45 B1: importing a client certificate into the trust store now
        // requires the same pairing password as POST /sml/pair. Same PBKDF2
        // verifier, same per-peer limiter bucket, same 401/429 semantics. The
        // gate runs before any certificate parsing or trust-store write, so a
        // missing/wrong password writes nothing.
        if (!input.contains("password") || !input["password"].is_string() ||
            input["password"].get<std::string>().empty()) {
          write_json_error(std::move(response), web::StatusCode::unauthorized, "password required");
          return;
        }
        {
          const auto password = input["password"].get<std::string>();
          const auto peer_key = net::addr_to_normalized_string(peer);
          const auto gate = nvhttp::pairing::check_pairing_password(password, peer_key);
          if (gate.result == nvhttp::pairing::pair_password_result_e::locked) {
            nlohmann::json locked;
            locked["error"] = "locked";
            locked["retry_after"] = gate.retry_after;
            web::CaseInsensitiveMultimap headers;
            headers.emplace("Content-Type", "application/json");
            response->write(web::StatusCode::too_many_requests, locked.dump(), headers);
            return;
          }
          if (gate.result == nvhttp::pairing::pair_password_result_e::no_secret) {
            write_json_error(std::move(response), web::StatusCode::unauthorized, "no_secret");
            return;
          }
          if (gate.result != nvhttp::pairing::pair_password_result_e::ok) {
            write_json_error(std::move(response), web::StatusCode::unauthorized, "bad_password");
            return;
          }
          nvhttp::pairing::clear_pairing_password_failures(peer_key);
        }

        std::string name { "SunMoonLink" };
        if (const auto name_it = input.find("name"); name_it != input.end()) {
          if (!name_it->is_string()) {
            throw std::invalid_argument("name must be a string of at most 256 bytes");
          }
          name = name_it->get<std::string>();
          if (name.size() > 256) {
            throw std::invalid_argument("name must be a string of at most 256 bytes");
          }
        }

        const auto cert_it = input.find("cert");
        if (cert_it == input.end() || !cert_it->is_string()) {
          throw std::invalid_argument("cert must be a PEM certificate string");
        }
        const auto cert = cert_it->get<std::string>();
        constexpr std::size_t max_cert_size { 8 * 1024 };
        if (cert.size() > max_cert_size) {
          throw std::invalid_argument("cert must be at most 8 KB");
        }

        auto parsed = crypto::x509(cert);
        if (!parsed) {
          throw std::invalid_argument("cert is not a PEM certificate");
        }

        // Store the canonical PEM encoding, so the same certificate is one
        // entry whatever line endings or wrapping its PEM arrived with.
        auto canonical_cert = crypto::pem(parsed);
        output["uuid"] = nvhttp::pairing::add_authorized_client(name, std::move(canonical_cert), client_family::record_t {});
        // Hot-rebuild the TLS client-trust chain so the imported certificate is
        // accepted on the very next handshake, without restarting the service.
        nvhttp::pairing::reload_authorized_clients();
        output["status"] = true;
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "ImportClient: "sv << e.what();
        output["error"] = e.what();
      }

      send_response(response, output);
    }

    /**
     * @brief 0.2-09b: the local panel pushes the pairing-password digest and
     *        this machine's device name here.
     *
     * Same gate as the certificate import: this machine only (loopback peer,
     * no forwarding headers) plus the local token. 0.3-45: the body carries a
     * PBKDF2 verifier (salt/iter/verifier); once a verifier exists the current
     * password is required to replace it (B2). The plaintext password is never
     * persisted by the core — only the salt and the derived verifier.
     */
    void
    setPairingSecret(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;

      const auto peer = request->remote_endpoint().address();
      const bool forwarded = request->header.find("x-forwarded-for") != request->header.end() ||
                             request->header.find("forwarded") != request->header.end() ||
                             request->header.find("x-real-ip") != request->header.end();
      if (!peer.is_loopback() || forwarded) {
        BOOST_LOG(warning) << "SetPairingSecret: refused a request from ["sv << net::addr_to_normalized_string(peer) << ']';
        write_json_error(std::move(response), web::StatusCode::forbidden, "This route is available only on this machine");
        return;
      }

      if (!authenticate(response, request)) return;

      print_req(request);

      const auto token_range = request->header.equal_range(std::string { local_auth_token::header_name });
      if (token_range.first == token_range.second ||
          std::next(token_range.first) != token_range.second ||
          !local_auth_token::matches(token_range.first->second)) {
        BOOST_LOG(warning) << "SetPairingSecret: local token missing or wrong"sv;
        write_json_error(std::move(response), web::StatusCode::forbidden, "The local token is required");
        return;
      }

      nlohmann::json output {
        { "status", false },
      };

      try {
        std::stringstream body;
        body << request->content.rdbuf();
        const auto input = nlohmann::json::parse(body.str());
        if (!input.is_object()) {
          throw std::invalid_argument("salt, iter, verifier and device_name are required");
        }

        // 0.3-45 B2: once a verifier exists, replacing the pairing credential
        // requires the current password. Bootstrap (no verifier yet) is allowed
        // once so a fresh install or a legacy-hash migration can push the first
        // PBKDF2 verifier. A failed gate writes nothing and returns 401.
        const bool has_verifier = nvhttp::pairing::has_pairing_verifier();
        if (has_verifier) {
          if (!input.contains("current_password") || !input["current_password"].is_string() ||
              input["current_password"].get<std::string>().empty()) {
            write_json_error(std::move(response), web::StatusCode::unauthorized, "current_password required");
            return;
          }
          const auto current_password = input["current_password"].get<std::string>();
          if (!nvhttp::pairing::verify_pairing_password_now(current_password)) {
            BOOST_LOG(warning) << "SetPairingSecret: current password rejected"sv;
            write_json_error(std::move(response), web::StatusCode::unauthorized, "bad_current_password");
            return;
          }
        }

        const auto salt_it = input.find("salt");
        if (salt_it == input.end() || !salt_it->is_string()) {
          throw std::invalid_argument("salt must be a 32-character lowercase hex string");
        }
        const auto salt_hex = salt_it->get<std::string>();

        const auto iter_it = input.find("iter");
        if (iter_it == input.end() || !iter_it->is_number_integer()) {
          throw std::invalid_argument("iter must be an integer >= 100000");
        }
        const int iter = iter_it->get<int>();

        const auto verifier_it = input.find("verifier");
        if (verifier_it == input.end() || !verifier_it->is_string()) {
          throw std::invalid_argument("verifier must be a 64-character lowercase hex string");
        }
        const auto verifier_hex = verifier_it->get<std::string>();

        std::string device_name { "SunMoonLink" };
        if (const auto name_it = input.find("device_name"); name_it != input.end()) {
          if (!name_it->is_string()) {
            throw std::invalid_argument("device_name must be a string of at most 64 bytes");
          }
          device_name = name_it->get<std::string>();
          if (device_name.size() > 64) {
            throw std::invalid_argument("device_name must be a string of at most 64 bytes");
          }
        }

        if (!nvhttp::pairing::set_sml_pairing_verifier(salt_hex, iter, verifier_hex, device_name)) {
          throw std::invalid_argument("invalid PBKDF2 verifier material");
        }

        BOOST_LOG(info) << "SetPairingSecret: pairing verifier updated, device name ["sv << device_name << ']';
        output["status"] = true;
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "SetPairingSecret: "sv << e.what();
        output["error"] = e.what();
      }

      send_response(response, output);
    }

    /**
     * @brief 0.2-09b: peers that paired into this machine, so the local panel
     *        can create the missing cards. Same gate as import / pairing-secret.
     */
    void
    getSmlPeers(resp_https_t response, req_https_t request) {
      const auto peer = request->remote_endpoint().address();
      const bool forwarded = request->header.find("x-forwarded-for") != request->header.end() ||
                             request->header.find("forwarded") != request->header.end() ||
                             request->header.find("x-real-ip") != request->header.end();
      if (!peer.is_loopback() || forwarded) {
        BOOST_LOG(warning) << "GetSmlPeers: refused a request from ["sv << net::addr_to_normalized_string(peer) << ']';
        write_json_error(std::move(response), web::StatusCode::forbidden, "This route is available only on this machine");
        return;
      }
      if (!authenticate(response, request)) return;

      const auto token_range = request->header.equal_range(std::string { local_auth_token::header_name });
      if (token_range.first == token_range.second ||
          std::next(token_range.first) != token_range.second ||
          !local_auth_token::matches(token_range.first->second)) {
        BOOST_LOG(warning) << "GetSmlPeers: local token missing or wrong"sv;
        write_json_error(std::move(response), web::StatusCode::forbidden, "The local token is required");
        return;
      }

      nlohmann::json output {
        { "status", true },
        { "peers", nlohmann::json::parse(nvhttp::pairing::sml_peers_json()) },
      };
      send_response(response, output);
    }

    /**
     * @brief 0.2-11: takes one client certificate off this host's trust list.
     *
     * Same gate as the certificate import: this machine only (loopback peer,
     * no forwarding headers) plus the local token. The trust chain is rebuilt
     * by unpair_client() -> reload_authorized_clients(), so the peer's next
     * handshake is refused without restarting the service. The peer record the
     * local panel builds cards from is dropped as well, otherwise the next
     * refresh would put the deleted card back.
     */
    void
    removeClient(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;

      const auto peer = request->remote_endpoint().address();
      const bool forwarded = request->header.find("x-forwarded-for") != request->header.end() ||
                             request->header.find("forwarded") != request->header.end() ||
                             request->header.find("x-real-ip") != request->header.end();
      if (!peer.is_loopback() || forwarded) {
        BOOST_LOG(warning) << "RemoveClient: refused a request from ["sv << net::addr_to_normalized_string(peer) << ']';
        write_json_error(std::move(response), web::StatusCode::forbidden, "The remove route is available only on this machine");
        return;
      }

      if (!authenticate(response, request)) return;

      print_req(request);

      const auto token_range = request->header.equal_range(std::string { local_auth_token::header_name });
      if (token_range.first == token_range.second ||
          std::next(token_range.first) != token_range.second ||
          !local_auth_token::matches(token_range.first->second)) {
        BOOST_LOG(warning) << "RemoveClient: local token missing or wrong"sv;
        write_json_error(std::move(response), web::StatusCode::forbidden, "The local token is required");
        return;
      }

      nlohmann::json output {
        { "status", false },
      };

      try {
        std::stringstream body;
        body << request->content.rdbuf();
        constexpr std::size_t max_body_size { 1024 };
        const auto body_text = body.str();
        if (body_text.size() > max_body_size) {
          throw std::invalid_argument("request body is too large");
        }
        const auto input = nlohmann::json::parse(body_text);
        if (!input.is_object()) {
          throw std::invalid_argument("uuid or name is required");
        }

        std::string uuid = input.value("uuid", std::string {});
        std::string name = input.value("name", std::string {});
        const std::string ip = input.value("ip", std::string {});
        if (uuid.size() > 64) {
          throw std::invalid_argument("uuid must be at most 64 bytes");
        }
        if (name.size() > 256) {
          throw std::invalid_argument("name must be at most 256 bytes");
        }
        if (ip.size() > 64) {
          throw std::invalid_argument("ip must be at most 64 bytes");
        }

        const auto known = nvhttp::get_all_clients();
        if (uuid.empty()) {
          if (name.empty()) {
            throw std::invalid_argument("uuid or name is required");
          }
          const auto match = std::find_if(known.begin(), known.end(), [&](const auto &client) {
            return client.is_object() && client.value("name", std::string {}) == name;
          });
          if (match == known.end()) {
            output["error"] = "client not found";
            send_response(response, output);
            return;
          }
          uuid = match->value("uuid", std::string {});
        }
        else {
          const auto match = std::find_if(known.begin(), known.end(), [&](const auto &client) {
            return client.is_object() && client.value("uuid", std::string {}) == uuid;
          });
          if (match != known.end()) {
            name = match->value("name", std::string {});
          }
        }

        const bool removed = nvhttp::unpair_client(uuid);
        if (removed) {
          rtsp_stream::terminate_client_sessions(uuid);
          nvhttp::pairing::forget_sml_peer(name, ip);
          BOOST_LOG(info) << "RemoveClient: removed [name="sv << name.c_str() << ']';
          // 0.2-20: the local panel hears about the deletion instead of polling
          // for it. The push is a queue append, not a socket wait.
          devices_events::publish_devices_changed();
        }
        output["uuid"] = uuid;
        output["status"] = removed;
        if (!removed) {
          output["error"] = "client not found";
        }
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "RemoveClient: "sv << e.what();
        output["error"] = e.what();
      }

      send_response(response, output);
    }

    void
    savePin(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;
      if (!authenticate(response, request)) return;

      print_req(request);

      std::stringstream ss;
      ss << request->content.rdbuf();

      pt::ptree inputTree, outputTree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;
        pt::write_json(data, outputTree);
        response->write(data.str());
      });

      try {
        pt::read_json(ss, inputTree);
        confighttp::pairing::pin_request_t pin_request;
        pin_request.pin = inputTree.get<std::string>("pin");
        pin_request.name = inputTree.get<std::string>("name");
        if (inputTree.count("id") > 0) {
          pin_request.id = inputTree.get<std::string>("id");
        }

        const auto validation_error = confighttp::pairing::validate_pin_request(pin_request);
        if (!validation_error.empty()) {
          outputTree.put("status", false);
          outputTree.put("error", validation_error);
          return;
        }

        const bool pin_result = pin_request.id.empty() ?
                                  nvhttp::pin(pin_request.pin, pin_request.name) :
                                  nvhttp::pin_for_pending_request(pin_request.id, pin_request.pin, pin_request.name);
        outputTree.put("status", pin_result);
        if (!pin_result && !pin_request.id.empty()) {
          outputTree.put("error", "Pending pairing request not found or PIN rejected");
        }

        try {
          webhook::send_event_async(webhook::event_t {
            .type = pin_result ? webhook::event_type_t::CONFIG_PIN_SUCCESS : webhook::event_type_t::CONFIG_PIN_FAILED,
            .timestamp = webhook::get_current_timestamp(),
            .client_name = pin_request.name,
            .client_ip = net::addr_to_normalized_string(request->remote_endpoint().address()),
            .server_ip = net::addr_to_normalized_string(request->local_endpoint().address()) });
        }
        catch (...) {
          BOOST_LOG(error) << "Webhook pairing event construction failed"sv;
        }
      }
      catch (std::exception &e) {
        BOOST_LOG(warning) << "SavePin: "sv << e.what();
        outputTree.put("status", false);
        outputTree.put("error", e.what());

        try {
          webhook::send_event_async(webhook::event_t {
            .type = webhook::event_type_t::CONFIG_PIN_FAILED,
            .timestamp = webhook::get_current_timestamp(),
            .client_ip = net::addr_to_normalized_string(request->remote_endpoint().address()),
            .server_ip = net::addr_to_normalized_string(request->local_endpoint().address()),
            .extra_data = { { "error", "invalid_request" } } });
        }
        catch (...) {
          BOOST_LOG(error) << "Webhook pairing failure event construction failed"sv;
        }
        return;
      }
    }

    void
    getQrPairStatus(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

      print_req(request);

      nlohmann::json j;
      j["status"] = nvhttp::get_qr_pair_status();

      std::string content = j.dump();
      web::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      response->write(web::StatusCode::ok, content, headers);
    }

    void
    generateQrPairInfo(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

      print_req(request);

      pt::ptree outputTree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;
        pt::write_json(data, outputTree);
        response->write(data.str());
      });

      // Generate a random 4-digit PIN using OpenSSL CSPRNG
      const auto random_bytes = crypto::rand(sizeof(std::uint16_t));
      if (random_bytes.size() != sizeof(std::uint16_t)) {
        outputTree.put("status", false);
        outputTree.put("error", "Failed to generate pairing PIN");
        return;
      }
      std::uint16_t random_val;
      std::memcpy(&random_val, random_bytes.data(), sizeof(random_val));
      int pin_num = random_val % 10000;
      char pin_buf[5];
      std::snprintf(pin_buf, sizeof(pin_buf), "%04d", pin_num);
      std::string pin(pin_buf);

      // Set the preset PIN in nvhttp (valid for 120 seconds)
      std::string server_name = config::nvhttp.sunshine_name;
      if (!nvhttp::set_preset_pin(pin, server_name, 120)) {
        outputTree.put("status", false);
        outputTree.put("error", "Failed to set preset PIN");
        return;
      }

      // The link the client scans. The port is the GameStream HTTP port (the
      // configured base port), not the port of this Web UI request.
      pair_link::request_t link;
      link.socket_address = net::addr_to_normalized_string(request->local_endpoint().address());
      if (const auto host_header = request->header.find("host"); host_header != request->header.end()) {
        link.host_header = host_header->second;
      }
      link.http_port = net::map_port(nvhttp::PORT_HTTP);
      const auto endpoints = public_address::effective_endpoints(config::nvhttp.external_endpoints, config::nvhttp.external_ip);
      if (!endpoints.endpoints.empty()) {
        const auto &first = endpoints.endpoints.front();
        link.external_host = first.host;
        link.external_port = first.port;
      }
      try {
        for (const auto &address : net::local_addresses()) link.interface_addresses.push_back(address.address);
      }
      catch (const std::exception &error) {
        BOOST_LOG(warning) << "QR pair: unable to list local addresses: "sv << error.what();
      }
      link.default_route_address = pair_link::default_route_address();

      const auto target = pair_link::select_target(link);
      const auto url = pair_link::pair_url(target, pin, server_name);
      if (url.empty()) {
        nvhttp::clear_preset_pin();
        outputTree.put("status", false);
        outputTree.put("error", "No reachable address for the pairing link");
        BOOST_LOG(warning) << "QR pair: no reachable address (socket "sv << link.socket_address << ")"sv;
        return;
      }

      BOOST_LOG(info) << "QR pair: host "sv << target.host << " port "sv << target.port;
      outputTree.put("status", true);
      outputTree.put("pin", pin);
      outputTree.put("host", target.host);
      outputTree.put("port", target.port);
      outputTree.put("name", server_name);
      outputTree.put("url", url);
      outputTree.put("expires_in", 120);
    }

    void
    cancelQrPair(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

      print_req(request);

      nvhttp::clear_preset_pin();

      pt::ptree outputTree;
      outputTree.put("status", true);

      std::ostringstream data;
      pt::write_json(data, outputTree);
      response->write(data.str());
    }

    void
    unpairAll(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

      print_req(request);

      pt::ptree outputTree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;
        pt::write_json(data, outputTree);
        response->write(data.str());
      });
      // the same as unpairing one client: end its sessions before the pairing goes
      terminate_sessions_of_all(nvhttp::get_all_clients(), [](const std::string &uuid) {
        rtsp_stream::terminate_client_sessions(uuid);
      });
      nvhttp::erase_all_clients();
      proc::proc.terminate();
      outputTree.put("status", true);
    }

    void
    unpair(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;
      if (!authenticate(response, request)) return;

      print_req(request);

      std::stringstream ss;
      ss << request->content.rdbuf();

      pt::ptree inputTree, outputTree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;
        pt::write_json(data, outputTree);
        response->write(data.str());
      });

      try {
        pt::read_json(ss, inputTree);
        std::string uuid = inputTree.get<std::string>("uuid");

        // Validate UUID format (hex + hyphens, reasonable length)
        if (uuid.empty() || uuid.size() > 64) {
          outputTree.put("status", false);
          outputTree.put("error", "Invalid client UUID");
          return;
        }

        const bool removed = nvhttp::unpair_client(uuid);
        outputTree.put("status", removed);
        if (removed) rtsp_stream::terminate_client_sessions(uuid);

        if (removed && nvhttp::get_all_clients().empty()) {
          proc::proc.terminate();
        }
      }
      catch (std::exception &e) {
        BOOST_LOG(warning) << "Unpair: "sv << e.what();
        outputTree.put("status", false);
        outputTree.put("error", e.what());
        return;
      }
    }

    void
    updateClient(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;
      if (!authenticate(response, request)) return;
      json output { { "status", false } };
      try {
        const auto input = json::parse(request->content.string());
        if (!input.is_object() || !input.contains("uuid") || !input["uuid"].is_string() ||
            !input.contains("enabled") || !input["enabled"].is_boolean()) {
          throw std::invalid_argument("uuid and a boolean enabled value are required");
        }
        const auto uuid = input["uuid"].get<std::string>();
        if (uuid.empty() || uuid.size() > 64) throw std::invalid_argument("Invalid client UUID");
        const bool enabled = input["enabled"].get<bool>();
        if (!nvhttp::set_client_enabled(uuid, enabled)) {
          output["error"] = "Client not found or permission could not be saved";
        }
        else {
          if (!enabled) rtsp_stream::terminate_client_sessions(uuid);
          output["status"] = true;
          output["enabled"] = enabled;
        }
      }
      catch (const std::exception &error) {
        output["error"] = error.what();
      }
      send_response(response, output);
    }

    void
    renameClient(resp_https_t response, req_https_t request) {
      if (!check_content_type(response, request, "application/json")) return;
      if (!authenticate(response, request)) return;

      print_req(request);

      pt::ptree inputTree, outputTree;

      auto g = util::fail_guard([&]() {
        std::ostringstream data;
        pt::write_json(data, outputTree);
        response->write(data.str());
      });

      try {
        std::stringstream ss;
        ss << request->content.rdbuf();
        pt::read_json(ss, inputTree);

        std::string uuid = inputTree.get<std::string>("uuid");
        std::string new_name = inputTree.get<std::string>("name");

        if (new_name.empty()) {
          outputTree.put("status", false);
          outputTree.put("error", "Name cannot be empty");
          return;
        }

        bool result = nvhttp::rename_client(uuid, new_name);
        outputTree.put("status", result);
        if (!result) {
          outputTree.put("error", "Client not found");
        }
      }
      catch (std::exception &e) {
        BOOST_LOG(warning) << "Rename client: "sv << e.what();
        outputTree.put("status", false);
        outputTree.put("error", e.what());
      }
    }

    void
    listClients(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

      print_req(request);
      nlohmann::json named_certs = nvhttp::get_all_clients();
      const auto sessions = stream::session::get_all_sessions_info();
      for (auto &client : named_certs) {
        if (!client.is_object()) continue;
        const auto uuid = client.value("uuid", std::string {});
        const auto name = client.value("name", std::string {});
        client["streaming"] = false;
        const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto &candidate) {
          return (!uuid.empty() && candidate.client_uuid == uuid) ||
                 (uuid.empty() && !name.empty() && candidate.client_name == name);
        });
        if (session == sessions.end()) continue;

        client["streaming"] = true;

        client["hdrBrightnessRuntime"] = {
          { "active", true },
          { "reported", session->hdr_brightness_reported },
          { "source", session->hdr_brightness_source },
          { "maxNits", session->hdr_max_nits },
          { "minNits", session->hdr_min_nits },
          { "maxFullFrameNits", session->hdr_max_full_frame_nits },
        };
      }
      nlohmann::json output_tree;
      output_tree["named_certs"] = named_certs;
      output_tree["status"] = "true";
      send_response(response, output_tree);
    }

    void
    listColorProfiles(resp_https_t response, req_https_t request) {
      if (!authenticate(response, request)) return;

#ifdef _WIN32
      const auto windows_directory = []() -> std::filesystem::path {
        if (const char *windir = std::getenv("WINDIR"); windir && *windir) {
          return windir;
        }
        return R"(C:\Windows)";
      }();
      const auto color_directory = windows_directory / "System32" / "spool" / "drivers" / "color";

      std::error_code error;
      std::vector<std::string> profiles;
      std::filesystem::directory_iterator entry { color_directory, std::filesystem::directory_options::skip_permission_denied, error };
      const std::filesystem::directory_iterator end;
      while (!error && entry != end) {
        std::error_code entry_error;
        if (entry->is_regular_file(entry_error) && !entry_error) {
          const auto utf8_name = entry->path().filename().u8string();
          const std::string profile_name {
            reinterpret_cast<const char *>(utf8_name.data()),
            utf8_name.size()
          };
          if (display_device::color_profile::is_valid_profile_basename(profile_name)) {
            profiles.push_back(profile_name);
          }
        }
        entry.increment(error);
      }

      if (error) {
        send_response(response, nlohmann::json {
                                  { "status", false },
                                  { "supported", true },
                                  { "profiles", nlohmann::json::array() },
                                  { "error", "failed to enumerate installed color profiles" },
                                });
        return;
      }

      std::sort(profiles.begin(), profiles.end());
      send_response(response, nlohmann::json {
                                { "status", true },
                                { "supported", true },
                                { "profiles", profiles },
                              });
#else
      send_response(response, nlohmann::json {
                                { "status", true },
                                { "supported", false },
                                { "profiles", nlohmann::json::array() },
                              });
#endif
    }

  }  // namespace

  void
  register_routes(https_server_t &server) {
    server.resource["^/api/pin$"]["POST"] = savePin;
    server.resource["^/api/pairing/pin$"]["POST"] = savePin;
    server.resource["^/api/qr-pair$"]["POST"] = generateQrPairInfo;
    server.resource["^/api/qr-pair/cancel$"]["POST"] = cancelQrPair;
    server.resource["^/api/qr-pair$"]["GET"] = getQrPairStatus;
    server.resource["^/api/clients/unpair-all$"]["POST"] = unpairAll;
    server.resource["^/api/clients/list$"]["GET"] = listClients;
    server.resource["^/api/clients/list$"]["POST"] = saveClients;
    server.resource["^/api/clients/import$"]["POST"] = importClient;
    // 0.2-11: local panel deletes one device; the peer's certificate leaves this
    // host's trust list and its next handshake is refused (loopback + token).
    server.resource["^/api/clients/remove$"]["POST"] = removeClient;
    // 0.2-09b: local panel pushes the pairing-password digest (loopback + token).
    server.resource["^/api/sml/pairing-secret$"]["POST"] = setPairingSecret;
    server.resource["^/api/sml/peers$"]["GET"] = getSmlPeers;
    server.resource["^/api/color-profiles$"]["GET"] = listColorProfiles;
    server.resource["^/api/clients/unpair$"]["POST"] = unpair;
    server.resource["^/api/clients/rename$"]["POST"] = renameClient;
    server.resource["^/api/clients/update$"]["POST"] = updateClient;
  }

}  // namespace confighttp::clients
