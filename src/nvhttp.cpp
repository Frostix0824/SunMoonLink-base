/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// lib includes
#include "src/http/server.h"
#include "src/log_text.h"
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/atomic.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <nlohmann/json.hpp>
#include <openssl/ssl.h>

// local includes
#include "ai/http_stream.h"
#include "ai/proxy.h"
#include "build_info.h"
#include "client_fingerprint.h"
#include "client_interface.h"
#include "config.h"
#include "confighttp.h"
#include "display_device/parsed_config.h"
#include "display_device/session.h"
#include "display_device/vdd_capability.h"
#include "file_handler.h"
#include "file_mapping/file_mapping_http.h"
#include "file_mapping/service.h"
#include "globals.h"
#include "hdr/session_target.h"
#include "http_util.h"
#include "httpcommon.h"
#include "confighttp/local_auth_token.h"
#include "image_enhancement/nr_defaults.h"
#include "launch_splash/launch_splash.h"
#include "logging.h"
#include "network.h"
#include "network_reachability.h"
#include "nvhttp.h"
#include "nvhttp/abr_api.h"
#include "nvhttp/ai_api.h"
#include "nvhttp/apps.h"
#include "nvhttp/clipboard_api.h"
#include "nvhttp/display_control.h"
#include "nvhttp/display_scale.h"
#include "nvhttp/dynamic_params.h"
#include "nvhttp/network_probe.h"
#include "nvhttp/pairing.h"
#include "nvhttp/sessions.h"
#include "nvhttp_stream_start.h"
#include "platform/common.h"
#include "platform/run_command.h"
#include "process.h"
#include "remote_usb/reverse_tunnel_service.h"
#include "rtsp.h"
#include "sml/session_control.h"
#include "sml/vdd_extend.h"
#include "startup_gate.h"
#include "stream.h"
#include "touch_keyboard_session.h"
#include "tray/system_tray.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"
#include "webhook/webhook.h"

using json = nlohmann::json;

using namespace std::literals;
namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Sunshine. Moonlight-qt will report Malformed XML (missing root element)."sv;

  namespace pt = boost::property_tree;

  static const std::unordered_set<std::string> blocked_paths = {
    "/", "/index.html", "/index.htm", "/index",
    "/favicon.ico", "/favicon.png", "/favicon.svg"
  };

  boost::atomic<uint32_t> session_id_counter { 0 };
  using https_server_t = web::Server<SunshineHTTPS>;
  using http_server_t = web::Server<web::HTTP>;

  using args_t = web::CaseInsensitiveMultimap;
  using resp_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Response>;
  using req_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Request>;
  using resp_http_t = std::shared_ptr<typename web::ServerBase<web::HTTP>::Response>;
  using req_http_t = std::shared_ptr<typename web::ServerBase<web::HTTP>::Request>;

  // Get the client certificate UUID authenticated on this request's TLS connection.
  std::string
  get_client_cert_uuid_from_request(req_https_t request) {
    return request ? request->client_uuid : std::string {};
  }

  std::string
  get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != NULL) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  std::optional<std::string_view>
  find_arg(const args_t &args, const char *name) {
    const auto it = args.find(name);
    return it == args.end() ? std::nullopt : std::make_optional<std::string_view>(it->second);
  }

  client_family::observation_t
  make_family_observation(const args_t &args, const args_t &headers) {
    client_family::observation_t observation;
    observation.now = client_family::unix_now();
    for (const auto &[name, value] : headers) {
      client_family::add_header(observation, name, value);
    }
    for (const auto &[name, value] : args) {
      client_family::add_query(observation, name, value);
    }
    return observation;
  }

  // VoidLink is the phone and tablet client: when the request does not say whether the client is a touch device,
  // this family answers for Sparxie's automatic Endfield input (SUNSHINE_CLIENT_TOUCH).
  bool
  request_is_touch_family(const args_t &args, const args_t &headers) {
    return client_family::identify(make_family_observation(args, headers)).family == client_family::family_e::voidlink;
  }

  // /launch and /resume carry no device name in the standard exchange, so a session that came without one takes the
  // name stored with the paired certificate that authenticated it.
  void
  resolve_session_client_name(rtsp_stream::launch_session_t &session) {
    if (session.client_cert_uuid.empty()) {
      return;
    }
    const auto paired = find_paired_client(session.client_cert_uuid);
    session.client_name = client_family::session_client_name(session.client_name, paired ? std::string_view { paired->name } : std::string_view {});
  }

#ifdef _WIN32
  int
  prepare_touch_keyboard(rtsp_stream::launch_session_t &session) {
    int intent = session.touch_keyboard;
    if (intent < 0 && config::get_client_touch_keyboard_enabled(session.client_cert_uuid)) {
      intent = 1;
    }
    const bool touch_client = intent == 1 || (session.touch_keyboard < 0 && session.touch_family);
    session.env["SUNSHINE_CLIENT_TOUCH"] = touch_client ? "true" : "false";
    return intent;
  }
#endif

  std::shared_ptr<rtsp_stream::launch_session_t>
  make_launch_session(bool host_audio, const args_t &args) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

    launch_session->host_audio = host_audio;
    std::stringstream mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) launch_session->width = atoi(segment.c_str());
      if (x == 1) launch_session->height = atoi(segment.c_str());
      if (x == 2) launch_session->fps = atoi(segment.c_str());
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->client_name = (get_arg(args, "clientname", "unknown"));
    launch_session->appid = util::from_view(get_arg(args, "appid", "unknown"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
    if (launch_session->enable_hdr) {
      if (const auto app_rtx_hdr = proc::proc.get_app_rtx_hdr_config(launch_session->appid); app_rtx_hdr && app_rtx_hdr->enabled) {
        launch_session->hdr_backend = image_enhancement::manager().acquire_selected(image_enhancement::backend_capability_e::hdr);
        if (launch_session->hdr_backend && launch_session->hdr_backend->id == image_enhancement::NVIDIA_RTX_VIDEO_BACKEND) {
          launch_session->synthetic_hdr = *app_rtx_hdr;
        }
      }
    }
    if (const auto defaults = image_enhancement::load_nr_defaults()) {
      const auto &f = defaults->filter;
      launch_session->dlssnr_params.intensity = f.nr_intensity;
      launch_session->dlssnr_params.style = f.nr_style;
      launch_session->dlssnr_params.skin_structure_strength = f.nr_skin_structure_strength;
      launch_session->dlssnr_params.auto_mask = f.nr_auto_mask;
      launch_session->dlssnr_params.ui_correction = f.nr_ui_correction;
      launch_session->dlssnr_params.motion_quality = f.nr_motion_quality;
      launch_session->dlssnr_scale_percent = f.nr_scale_percent;
    }
    const auto app_nr = proc::proc.get_app_dlssnr_config(launch_session->appid);
    if (app_nr) launch_session->dlssnr_params = *app_nr;
    // App Off opts out. Both Auto and On require the global switch, including on resume.
    launch_session->dlssnr_params.enabled = !app_nr || app_nr->enabled;
    if (launch_session->dlssnr_params.enabled) {
      launch_session->dlssnr_backend = image_enhancement::manager().acquire_selected(image_enhancement::backend_capability_e::nr);
    }
    launch_session->use_vdd = util::from_view(get_arg(args, "useVdd", "0"));
    launch_session->custom_screen_mode = util::from_view(get_arg(args, "customScreenMode", "-1"));
    // Client-declared touch-keyboard intent (Sunshine protocol extension).
    // -1 undeclared: fall back to the per-client server profile; 0 and 1
    // request that the GUI suppress or enable auto-invoke for the session.
    launch_session->touch_keyboard = util::from_view(get_arg(args, "touchKeyboard", "-1"));
    // Client-declared controller emulation type (Sunshine protocol extension
    // carried on the /launch and /resume query string). Values outside the
    // host vocabulary are ignored with a warning and treated as undeclared.
    {
      auto declared_gamepad = get_arg(args, "gamepad", "");
      if (!declared_gamepad.empty() &&
          declared_gamepad != "auto"sv && declared_gamepad != "x360"sv &&
          declared_gamepad != "ds4"sv && declared_gamepad != "ds5"sv) {
        BOOST_LOG(warning) << "Ignoring unknown client gamepad preference: "sv << declared_gamepad;
        declared_gamepad.clear();
      }
      launch_session->client_gamepad = declared_gamepad;
      if (!declared_gamepad.empty()) {
        BOOST_LOG(info) << "Client declared gamepad preference: "sv << declared_gamepad;
      }
    }
    const auto hdr_capabilities = hdr::parse_client_display_capabilities(
      find_arg(args, "maxBrightness"),
      find_arg(args, "minBrightness"),
      find_arg(args, "maxAverageBrightness"));
    launch_session->reported_hdr_capabilities = hdr_capabilities.capabilities;
    launch_session->hdr_capabilities = hdr_capabilities.capabilities;
    launch_session->hdr_target_source = hdr_capabilities.capabilities.reported ?
                                          hdr::target_source_e::client_report :
                                          hdr::target_source_e::safe_defaults;
    if (!hdr_capabilities.fallback_reason.empty()) {
      BOOST_LOG(warning) << hdr_capabilities.fallback_reason << "; using safe HDR luminance defaults";
    }

    // Get display_name from query parameter if provided
    std::string display_name = get_arg(args, "display_name", "");
    if (!display_name.empty()) {
      launch_session->env["SUNSHINE_CLIENT_DISPLAY_NAME"] = display_name;
      BOOST_LOG(info) << "Launch session will use specified display: " << display_name;
    }

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key, false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    const auto random_data = crypto::rand(8 + sizeof(launch_session->control_connect_data));
    if (random_data.size() != 8 + sizeof(launch_session->control_connect_data)) {
      BOOST_LOG(error) << "Failed to generate launch session random data"sv;
      return {};
    }
    launch_session->av_ping_payload = util::hex_vec(random_data.substr(0, 8));
    std::memcpy(
      &launch_session->control_connect_data,
      random_data.data() + 8,
      sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>(util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));

    // set auto enable sops
    launch_session->enable_sops = "1";

    launch_session->env["SUNSHINE_CLIENT_ID"] = std::to_string(launch_session->id);
    launch_session->env["SUNSHINE_CLIENT_UNIQUE_ID"] = launch_session->unique_id;
    launch_session->env["SUNSHINE_CLIENT_NAME"] = launch_session->client_name;
    launch_session->env["SUNSHINE_CLIENT_WIDTH"] = std::to_string(launch_session->width);
    launch_session->env["SUNSHINE_CLIENT_HEIGHT"] = std::to_string(launch_session->height);
    launch_session->env["SUNSHINE_CLIENT_FPS"] = std::to_string(launch_session->fps);
    launch_session->env["SUNSHINE_CLIENT_HDR"] = launch_session->enable_hdr ? "true" : "false";
    launch_session->sync_hdr_environment();
    launch_session->env["SUNSHINE_CLIENT_GCMAP"] = std::to_string(launch_session->gcmap);
    launch_session->env["SUNSHINE_CLIENT_HOST_AUDIO"] = launch_session->host_audio ? "true" : "false";
    launch_session->env["SUNSHINE_CLIENT_ENABLE_SOPS"] = launch_session->enable_sops ? "true" : "false";
    launch_session->env["SUNSHINE_CLIENT_ENABLE_MIC"] = launch_session->enable_mic ? "true" : "false";
    launch_session->env["SUNSHINE_CLIENT_USE_VDD"] = launch_session->use_vdd ? "true" : "false";
    launch_session->env["SUNSHINE_CLIENT_CUSTOM_SCREEN_MODE"] = std::to_string(launch_session->custom_screen_mode);
    int channelCount = launch_session->surround_info & (65535);
    switch (channelCount) {
      case 2:
        launch_session->env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "2.0";
        break;
      case 6:
        launch_session->env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "5.1";
        break;
      case 8:
        launch_session->env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "7.1";
        break;
      case 12:
        launch_session->env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "7.1.4";
        break;
    }

    return launch_session;
  }

  bool
  register_launch_ticket(pt::ptree &tree,
    const std::shared_ptr<rtsp_stream::launch_session_t> &launch_session,
    std::string_view result_node) {
    const auto result = rtsp_stream::launch_session_raise(launch_session);
    if (result == rtsp_stream::launch_ticket_register_e::denied) {
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Client disabled or unpaired");
      tree.put(std::string { "root." } + std::string { result_node }, 0);
      return false;
    }
    if (result == rtsp_stream::launch_ticket_register_e::accepted ||
        result == rtsp_stream::launch_ticket_register_e::replaced) {
      return true;
    }

    const auto busy = result == rtsp_stream::launch_ticket_register_e::client_busy;
    tree.put("root.<xmlattr>.status_code", busy ? 409 : 503);
    tree.put("root.<xmlattr>.status_message",
      busy ? "A streaming handshake is already in progress for this client" :
             "The host has no capacity for another pending streaming handshake");
    tree.put(std::string { "root." } + std::string { result_node }, 0);
    BOOST_LOG(warning) << "Unable to register RTSP launch ticket for client "sv
                       << logging::quoted_name(launch_session->client_name) << ": result="sv << static_cast<int>(result);
    return false;
  }

  template <class T>
  struct tunnel;

  template <>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;
  };

  template <>
  struct tunnel<web::HTTP> {
    static auto constexpr to_string = "NONE"sv;
  };

  template <class T>
  void
  print_req(std::shared_ptr<typename web::ServerBase<T>::Request> request) {
    auto debug_flag = debug.open_record();
    auto verbose_flag = verbose.open_record();
    if (!debug_flag && !verbose_flag) {
      return;
    }
    std::ostringstream log_stream;
    log_stream << "Request - Protocol: " << tunnel<T>::to_string
               << ", IP: " << request->remote_endpoint().address().to_string()
               << ", PORT: " << request->remote_endpoint().port()
               << ", METHOD: " << request->method
               << ", PATH: " << request->path;

    if (verbose_flag) {
      // Headers stay disabled because authentication and proxy headers may
      // contain credentials. Query values are limited to protocol fields that
      // are useful for launch diagnostics and are not client credentials.
      /*
      // Headers
      if (!request->header.empty()) {
        log_stream << ", HEADERS: ";
        bool first = true;
        for (auto &[name, val] : request->header) {
          if (!first) log_stream << ", ";
          log_stream << name << "=" << val;
          first = false;
        }
      }
      */

      static constexpr std::array safe_query_parameters {
        "appid"sv,
        "clientname"sv,
        "continuousAudio"sv,
        "corever"sv,
        "customScreenMode"sv,
        "display_name"sv,
        "gamepad"sv,
        "gcmap"sv,
        "hdrMode"sv,
        "localAudioPlayMode"sv,
        "mode"sv,
        "sops"sv,
        "surroundAudioInfo"sv,
        "surroundParams"sv,
        "touchKeyboard"sv,
        "uniqueid"sv,
        "useVdd"sv,
      };
      auto query_params = request->parse_query_string();
      http_util::append_allowed_request_log_fields(
        log_stream,
        ", PARAMS: "sv,
        query_params,
        safe_query_parameters,
        "&"sv);
    }
    BOOST_LOG(debug) << log_stream.str();
  }

  template <class T>
  void
  print_request_ip(std::shared_ptr<typename web::ServerBase<T>::Request> request, const std::string &message) {
    BOOST_LOG(info) << message << " from IP: " << request->remote_endpoint().address().to_string() << ", Port: " << request->remote_endpoint().port();
  }

  template <class T>
  void
  print_request_warning_ip(std::shared_ptr<typename web::ServerBase<T>::Request> request, const std::string &message) {
    // Query strings may contain launch keys, so warnings only include routing context.
    BOOST_LOG(warning) << message << " from IP: " << request->remote_endpoint().address().to_string() << ", Port: " << request->remote_endpoint().port();
  }

  template <class T>
  void
  not_found(std::shared_ptr<typename web::ServerBase<T>::Response> response, std::shared_ptr<typename web::ServerBase<T>::Request> request) {
    print_req<T>(request);

    // Security hardening: Return 444 for root paths to prevent probing
    if (blocked_paths.count(request->path)) {
      response->close_connection_after_response = true;
      response->write(static_cast<web::StatusCode>(444));
      return;
    }

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(web::StatusCode::not_found, data.str());
    response->close_connection_after_response = true;
  }

  template <class T>
  void
  serverinfo(std::shared_ptr<typename web::ServerBase<T>::Response> response, std::shared_ptr<typename web::ServerBase<T>::Request> request) {
    print_req<T>(request);

    // the codec support below is what the encoder probe found: the probe is still running for a short time after the port opens
    if (!startup::probe_gate().wait_for(startup::request_wait_bound)) {
      pt::ptree starting;
      starting.put("root.<xmlattr>.status_code", 503);
      starting.put("root.<xmlattr>.status_message", startup::starting_message());
      std::ostringstream data;
      pt::write_xml(data, starting);
      response->write(data.str());
      response->close_connection_after_response = true;
      return;
    }

    // A paired serverinfo poll may carry the same user agent as pairing. Use
    // it to enrich the family record without moving last_seen; only an
    // actual family/version/OS change is persisted.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      const auto client_uuid = request->client_uuid;
      if (!client_uuid.empty()) {
        auto observation = make_family_observation(request->parse_query_string(), request->header);
        observation.now = 0;
        observe_client_family(client_uuid, observation);
      }
    }

    int pair_status = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      auto args = request->parse_query_string();
      auto clientID = args.find("uniqueid"s);

      if (clientID != std::end(args)) {
        pair_status = 1;
      }
    }

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.SunshineVersion", std::string { build_info::product_name() } + " " + build_info::version());
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
    tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));
    }
    else {
      tree.put("root.mac", "00:00:00:00:00:00");
    }

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    }
    else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    uint32_t codec_mode_flags = SCM_H264;
    if (video::last_encoder_probe_supported_yuv444_for_codec[0]) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if (video::active_hevc_mode >= 3) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT10_444;
      }
    }
    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if (video::active_av1_mode >= 3) {
      codec_mode_flags |= SCM_AV1_MAIN10;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH10_444;
      }
    }
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);
    auto current_appid = proc::proc.running();
    tree.put("root.PairStatus", pair_status);
    tree.put("root.currentgame", current_appid);
    tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");
    tree.put("root.appListEtag", proc::proc.get_apps_etag());
    client_interface::append_serverinfo(tree, pair_status == 1);
    // AI capability: inform client if AI proxy is available
    tree.put("root.AiCapability", ai::isAiEnabled() ? 1 : 0);

#ifdef _WIN32
    tree.put("root.VddCapabilityVersion", display_device::vdd_capability::capability_version);
#else
    tree.put("root.VddCapabilityVersion", 0);
#endif

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
  }

  void
  launch(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    print_request_ip<SunshineHTTPS>(request, "Launch request");

    const auto launch_begin = std::chrono::steady_clock::now();
    pt::ptree tree;
    bool need_to_restore_display_state { false };
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      if (need_to_restore_display_state) {
        display_device::session_t::get().restore_state();
      }
    });

    // a stream needs the encoder probe and the input devices; both finish within seconds of the start
    if (!startup::await_stream_ready()) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", startup::starting_message());
      return;
    }

    // 虚拟屏残留（设备没收回禁用态）时绝不开始采集：否则编出去的是多一块屏的错误桌面。
    // 客户端拿到 503 + 这句话直接显示，UI 侧按「虚拟屏未能恢复，请跑修复」处理。
    {
      const auto vdd_block { sml::vdd_extend::session_block_reason() };
      if (!vdd_block.empty()) {
        BOOST_LOG(error) << "[VDD] 拒绝开始会话（采集未启动）："sv << vdd_block;
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", vdd_block);
        return;
      }
    }

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args) ||
      args.find("appid"s) == std::end(args)) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }

    auto appid = util::from_view(get_arg(args, "appid"));

    auto current_appid = proc::proc.running();
    if (current_appid > 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "An app is already running on this host");

      return;
    }

    // Early validation of AppID to prevent starting VDD or other expensive operations
    // if the requested app does not exist.
    if (proc::proc.get_app_name(appid).empty()) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "App not found");
      BOOST_LOG(error) << "Launch couldn't find app with ID ["sv << appid << ']';
      return;
    }

    // The launch is accepted: the Panel hears about it now, before the display and encoder setup (seconds), so its window is ready when the display is.
    // Whatever ends this request without the app taking the announcement over withdraws it.
    bool splash_announced = false;
    if (appid > 0) {
      const auto &apps = proc::proc.get_apps();
      const auto app = std::find_if(apps.begin(), apps.end(), [&](const auto &candidate) { return candidate.id == std::to_string(appid); });
      splash_announced = app != apps.end() && launch_splash::announce(*app);
    }
    auto withdraw_splash = util::fail_guard([&]() {
      if (splash_announced) {
        launch_splash::cancel_announced();
      }
    });

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    const auto launch_session = make_launch_session(host_audio, args);
    if (!launch_session) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 500);
      tree.put("root.<xmlattr>.status_message", "Failed to generate launch session credentials");
      return;
    }
    const rtsp_stream::launch_preparation_guard_t launch_preparation;
    launch_session->rtsp_peer_address = net::addr_to_normalized_string(request->remote_endpoint().address());
    const auto fingerprint_match = client_fingerprint::match_client(args);
    launch_session->highly_suspected_unknown_client = fingerprint_match.suspicious;

    // Store the stable client certificate UUID in the launch environment.
    std::string client_cert_uuid = get_client_cert_uuid_from_request(request);
    if (!client_cert_uuid.empty()) {
      launch_session->client_cert_uuid = client_cert_uuid;
      launch_session->env["SUNSHINE_CLIENT_CERT_UUID"] = client_cert_uuid;
      resolve_session_client_name(*launch_session);
      observe_client_family(client_cert_uuid, make_family_observation(args, request->header));
    }
    launch_session->touch_family = request_is_touch_family(args, request->header);
#ifdef _WIN32
    const auto touch_keyboard_intent = prepare_touch_keyboard(*launch_session);
#endif
    hdr::resolve_session_target(*launch_session);
    if (launch_session->highly_suspected_unknown_client) {
      BOOST_LOG(warning) << "Launch request highly resembles a known unauthorized client fork"
                         << " [client_uuid=" << client_cert_uuid
                         << ", client_name=" << logging::quoted_name(launch_session->client_name)
                         << ", rule_id=" << fingerprint_match.rule_id
                         << ", rule_revision=" << fingerprint_match.revision
                         << ", rule_source=" << fingerprint_match.source << ']';
    }

    if (rtsp_stream::session_count() == 0) {
      // We want to prepare display only if there are no active sessions at
      // the moment. This should to be done before probing encoders as it could
      // change display device's state.
      // The display should be restored by the fail guard in case something happens.
      need_to_restore_display_state = true;

      if (!stream_start::prepare_display_and_probe_encoders(tree, *launch_session, true)) {
        tree.put("root.gamesession", 0);

        return;
      }
    }
    const auto launch_prepared = std::chrono::steady_clock::now();
    if (splash_announced) {
      launch_splash::display_ready();
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

#ifdef _WIN32
    launch_session->touch_keyboard_lease = touch_kb::acquire(touch_keyboard_intent);
    if (display_device::resolve_display_intent(config::video, *launch_session).target ==
        display_device::display_intent_t::target_e::vdd) {
      launch_session->nvidia_vsync_lease = nvprefs_instance.acquire_vsync();
    }
#endif

    if (appid > 0) {
      auto err = proc::proc.execute(appid, launch_session);
      if (err) {
        tree.put("root.<xmlattr>.status_code", err);
        tree.put("root.<xmlattr>.status_message", "Failed to start the specified application");
        tree.put("root.gamesession", 0);

        return;
      }
    }

    {
      const auto launch_started = std::chrono::steady_clock::now();
      const auto millis = [](std::chrono::steady_clock::duration d) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
      };
      BOOST_LOG(info) << "Launch timing: display and encoder setup "sv << millis(launch_prepared - launch_begin)
                      << " ms, application start "sv << millis(launch_started - launch_prepared)
                      << " ms, total before the answer "sv << millis(launch_started - launch_begin) << " ms"sv;
    }
    if (!register_launch_ticket(tree, launch_session, "gamesession")) {
      // The application was started solely for this launch request. Roll it
      // back if the bounded ticket registry cannot publish the handshake.
      if (appid > 0 && proc::proc.running() == appid) {
        proc::proc.terminate();
      }
      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.sessionUrl0", launch_session->rtsp_url_scheme +
                                   net::addr_to_url_escaped_string(request->local_endpoint().address()) + ':' +
                                   std::to_string(net::map_port(rtsp_stream::RTSP_SETUP_PORT)));
    tree.put("root.gamesession", 1);

    reachability::observe_client(
      net::addr_to_normalized_string(request->remote_endpoint().address()),
      reachability::now_epoch_seconds());

    try {
      std::map<std::string, std::string> extra_data {
        { "resolution", std::to_string(launch_session->width) + "x" + std::to_string(launch_session->height) },
        { "fps", std::to_string(launch_session->fps) },
        { "host_audio", launch_session->host_audio ? "true" : "false" }
      };
      if (launch_session->highly_suspected_unknown_client) {
        extra_data.emplace(
          "client_integrity_warning",
          client_fingerprint::suspicious_client_code);
      }
      webhook::send_event_async(webhook::event_t {
        .type = webhook::event_type_t::NV_APP_LAUNCH,
        .timestamp = webhook::get_current_timestamp(),
        .client_name = launch_session->client_name,
        .client_ip = net::addr_to_normalized_string(request->remote_endpoint().address()),
        .server_ip = net::addr_to_normalized_string(request->local_endpoint().address()),
        .app_name = proc::proc.get_app_name(appid),
        .app_id = appid,
        .session_id = std::to_string(launch_session->id),
        .extra_data = std::move(extra_data) });
    }
    catch (...) {
      BOOST_LOG(error) << "Webhook launch event construction failed"sv;
    }

    // Stream was started successfully, we will restore the state when the app or session terminates
    need_to_restore_display_state = false;
  }

  void
  resume(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    print_request_ip<SunshineHTTPS>(request, "Resume request");

    // If the system is in Away Mode, exit it now since we're resuming a session
    if (platf::is_away_mode_active()) {
      BOOST_LOG(info) << "Exiting Away Mode due to incoming resume request"sv;
      platf::exit_away_mode();
    }

    pt::ptree tree;
    bool need_to_restore_display_state { false };
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      if (need_to_restore_display_state) {
        display_device::session_t::get().restore_state();
      }
    });

    if (!startup::await_stream_ready()) {
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", startup::starting_message());
      return;
    }

    auto current_appid = proc::proc.running();
    if (current_appid == 0) {
      tree.put("root.resume", 0);
      stream_start::set_sunshine_error(
        tree,
        503,
        "There is no running app to resume. Start the app again from the client.",
        "NO_APP_TO_RESUME",
        "The previous session is no longer active or was already stopped.",
        "relaunch_app_from_client",
        "session",
        "resume",
        true);

      return;
    }

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.
    // A session whose ticket is published but whose RTSP handshake is not done yet (or whose launch is still being
    // prepared) is not in session_count() yet, but it owns the display: preparing it again here destroys the virtual display
    // that client is about to capture (a second client's resume did exactly that on 2026-11-12 15:10).
    const bool session_starting { rtsp_stream::session_starting_or_active() && rtsp_stream::session_count() == 0 };
    const bool no_active_sessions { rtsp_stream::session_count() == 0 && !session_starting };
    if (session_starting) {
      BOOST_LOG(info) << "Resume while another session is starting: keeping its display and encoder setup"sv;
    }
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
    // Resume requests need not include an appid. Resolve per-app enhancement
    // settings against the running app rather than treating it as Auto.
    if (args.find("appid"s) == std::end(args)) {
      args.emplace("appid", std::to_string(current_appid));
    }
    const auto launch_session = make_launch_session(host_audio, args);
    if (!launch_session) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 500);
      tree.put("root.<xmlattr>.status_message", "Failed to generate launch session credentials");
      return;
    }
    const rtsp_stream::launch_preparation_guard_t launch_preparation;
    if (launch_session->width <= 0 || launch_session->height <= 0 || launch_session->fps <= 0) {
      BOOST_LOG(warning) << "Resume request has no usable mode; keeping the current display resolution and refresh rate for compatibility. "sv
                            "Update Moonlight-Switch to a version that sends mode on Resume when one is available."sv;
    }
    launch_session->rtsp_peer_address = net::addr_to_normalized_string(request->remote_endpoint().address());
    const auto fingerprint_match = client_fingerprint::match_client(args);
    launch_session->highly_suspected_unknown_client = fingerprint_match.suspicious;

    // Get client certificate UUID (stable client identifier) and store it in env
    std::string client_cert_uuid = get_client_cert_uuid_from_request(request);
    if (!client_cert_uuid.empty()) {
      launch_session->client_cert_uuid = client_cert_uuid;
      launch_session->env["SUNSHINE_CLIENT_CERT_UUID"] = client_cert_uuid;
      resolve_session_client_name(*launch_session);
      observe_client_family(client_cert_uuid, make_family_observation(args, request->header));
    }
    launch_session->touch_family = request_is_touch_family(args, request->header);
#ifdef _WIN32
    const auto touch_keyboard_intent = prepare_touch_keyboard(*launch_session);
#endif
    hdr::resolve_session_target(*launch_session);
    if (launch_session->highly_suspected_unknown_client) {
      BOOST_LOG(warning) << "Resume request highly resembles a known unauthorized client fork"
                         << " [client_uuid=" << client_cert_uuid
                         << ", client_name=" << logging::quoted_name(launch_session->client_name)
                         << ", rule_id=" << fingerprint_match.rule_id
                         << ", rule_revision=" << fingerprint_match.revision
                         << ", rule_source=" << fingerprint_match.source << ']';
    }

    if (no_active_sessions) {
      // Prepare before publishing the ticket so the handshake expiration
      // window starts only when the host is ready to accept RTSP.
      if (!stream_start::prepare_display_and_probe_encoders(tree, *launch_session, false)) {
        tree.put("root.resume", 0);
        return;
      }
      need_to_restore_display_state = true;
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.resume", 0);

      return;
    }

#ifdef _WIN32
    launch_session->touch_keyboard_lease = touch_kb::acquire(touch_keyboard_intent);
    if (display_device::resolve_display_intent(config::video, *launch_session).target ==
        display_device::display_intent_t::target_e::vdd) {
      launch_session->nvidia_vsync_lease = nvprefs_instance.acquire_vsync();
    }
#endif

    if (!register_launch_ticket(tree, launch_session, "resume")) {
      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.sessionUrl0", launch_session->rtsp_url_scheme +
                                   net::addr_to_url_escaped_string(request->local_endpoint().address()) + ':' +
                                   std::to_string(net::map_port(rtsp_stream::RTSP_SETUP_PORT)));
    tree.put("root.resume", 1);
    // The app already runs. The Panel shows the launch splash only if the game's window is still missing a moment after this.
    if (const auto running_app = proc::proc.running(); running_app > 0 && !proc::proc.get_app_cmd(running_app).empty()) {
      const auto &apps = proc::proc.get_apps();
      const auto app = std::find_if(apps.begin(), apps.end(), [&](const auto &candidate) { return candidate.id == std::to_string(running_app); });
      if (app != apps.end() && launch_splash::begin(*app, launch_splash::kind_e::resume)) {
        if (const auto pid = proc::proc.get_running_pid()) {
          launch_splash::note_started(static_cast<std::uint32_t>(*pid), true);
        }
      }
    }
    reachability::observe_client(
      net::addr_to_normalized_string(request->remote_endpoint().address()),
      reachability::now_epoch_seconds());
    need_to_restore_display_state = false;

    try {
      const auto app_id = proc::proc.running();
      std::map<std::string, std::string> extra_data {
        { "resolution", std::to_string(launch_session->width) + "x" + std::to_string(launch_session->height) },
        { "fps", std::to_string(launch_session->fps) },
        { "host_audio", launch_session->host_audio ? "true" : "false" }
      };
      if (launch_session->highly_suspected_unknown_client) {
        extra_data.emplace(
          "client_integrity_warning",
          client_fingerprint::suspicious_client_code);
      }
      webhook::send_event_async(webhook::event_t {
        .type = webhook::event_type_t::NV_APP_RESUME,
        .timestamp = webhook::get_current_timestamp(),
        .client_name = launch_session->client_name,
        .client_ip = net::addr_to_normalized_string(request->remote_endpoint().address()),
        .server_ip = net::addr_to_normalized_string(request->local_endpoint().address()),
        .app_name = proc::proc.get_app_name(app_id),
        .app_id = app_id,
        .session_id = std::to_string(launch_session->id),
        .extra_data = std::move(extra_data) });
    }
    catch (...) {
      BOOST_LOG(error) << "Webhook resume event construction failed"sv;
    }
  }

  void
  cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    print_request_ip<SunshineHTTPS>(request, "Cancel request");

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    const auto client_cert_uuid = get_client_cert_uuid_from_request(request);
    if (client_cert_uuid.empty()) {
      tree.put("root.cancel", 0);
      tree.put("root.<xmlattr>.status_code", 401);
      tree.put("root.<xmlattr>.status_message", "Unable to identify the authenticated client");
      return;
    }

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    // GameStream 的 /cancel 表示退出当前应用，而普通断开由 RTSP/控制通道处理。
    // 清理可能需要等待编码器和应用退出，不能阻塞 NVHTTP 工作线程。
    stream::session::request_global_cancel("Global app cancel"sv);
  }

  void
  sleep(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    bool success = true;
    switch (config::nvhttp.sleep_mode) {
      case config::SLEEP_MODE_HIBERNATE:
        BOOST_LOG(info) << "Sleep command: hibernate (S4)"sv;
        success = platf::system_hibernate();
        break;
      case config::SLEEP_MODE_AWAY:
        BOOST_LOG(info) << "Sleep command: away mode (display off)"sv;
        platf::enter_away_mode();
        break;
      case config::SLEEP_MODE_SUSPEND:
      default:
        BOOST_LOG(info) << "Sleep command: suspend (S3)"sv;
        success = platf::system_sleep();
        break;
    }

    if (!success) {
      BOOST_LOG(warning) << "Sleep command failed"sv;
    }

    pt::ptree tree;
    tree.put("root.pcsleep", success ? 1 : 0);
    tree.put("root.<xmlattr>.status_code", success ? 200 : 500);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  void
  setup(const std::string &pkey, const std::string &cert) {
    pairing::set_credentials(pkey, cert);
  }

  void
  start() {
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];
    bool close_verify_safe = config::sunshine.flags[config::flag::CLOSE_VERIFY_SAFE];
    if (close_verify_safe) {
      BOOST_LOG(warning) << "SSL close safe verify: " << close_verify_safe;
    }

    if (!clean_slate) {
      pairing::load_state();
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    auto bind_address = net::get_bind_address(address_family);
    auto is_client_paired = [](std::string_view client_uuid) {
      if (client_uuid.empty()) {
        return false;
      }

      const auto clients = nvhttp::get_all_clients();
      for (const auto &client : clients) {
        if (client.value("enabled", true) && client.contains("uuid") && client["uuid"].is_string() && std::string_view { client["uuid"].get_ref<const std::string &>() } == client_uuid) {
          return true;
        }
      }
      return false;
    };

    file_mapping::service_t file_mapping_service;
    file_mapping::service_t::config_t file_mapping_config;
    file_mapping_config.bind_address = bind_address.empty() ? "0.0.0.0" : bind_address;
    file_mapping_config.port = config::nvhttp.file_mapping_port;
    file_mapping_config.certificate_file = config::nvhttp.cert;
    file_mapping_config.private_key_file = config::nvhttp.pkey;
    file_mapping_config.mappings_json = config::nvhttp.file_mappings;
    file_mapping_config.authorize_client = is_client_paired;
    file_mapping_service.start(std::move(file_mapping_config));

    // USB forwarding requires explicit host opt-in. Credentials are generated
    // per service lifetime and delivered only over the paired HTTPS connection.
    remote_usb::reverse_tunnel_service reverse_tunnel_service;
    std::string usb_forwarding_token;
    bool usb_forwarding_available = false;
    if (config::nvhttp.usb_forwarding_enabled) {
      const auto token_bytes = crypto::rand(32);
      if (token_bytes.size() == 32) {
        usb_forwarding_token = util::hex_vec(token_bytes);
        remote_usb::reverse_tunnel_config tunnel_config;
        tunnel_config.bind_address = bind_address.empty() ? "0.0.0.0" : bind_address;
        // Resolve after the main port has been parsed. Its validated range
        // reserves +21 for RTSP, so +7 cannot overflow a uint16_t.
        tunnel_config.port = config::nvhttp.usb_forwarding_port != 0 ? config::nvhttp.usb_forwarding_port : net::map_port(7);
        tunnel_config.session_token = usb_forwarding_token;
        tunnel_config.certificate_file = config::nvhttp.cert;
        tunnel_config.private_key_file = config::nvhttp.pkey;
        tunnel_config.verify_client_cert = [](X509 *cert) {
          return pairing::verify_client_certificate(cert, false) == nullptr;
        };
        // Optional USB forwarding must never claim a core TCP listener first.
        const auto tunnel_port = tunnel_config.port;
        const bool reserved_port = tunnel_port == port_http || tunnel_port == port_https ||
                                   tunnel_port == net::map_port(confighttp::PORT_HTTPS) ||
                                   tunnel_port == net::map_port(rtsp_stream::RTSP_SETUP_PORT);
        if (!reserved_port) {
          usb_forwarding_available = reverse_tunnel_service.start(std::move(tunnel_config));
        }
        else {
          BOOST_LOG(warning) << "Remote USB forwarding port conflicts with a core TCP listener";
        }
      }
      if (!usb_forwarding_available) {
        usb_forwarding_token.clear();
        BOOST_LOG(warning) << "Remote USB forwarding unavailable";
      }
    }

    network_probe::service_t network_probe_service;
    https_server_t https_server { config::nvhttp.cert, config::nvhttp.pkey };
    http_server_t http_server;

    // Verify certificates after establishing connection
    https_server.verify = [close_verify_safe](SSL *ssl) {
      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        BOOST_LOG(info) << "SSL client unknown -- denied"sv;
        return 0;
      }

      int verified = 0;

      auto fg = util::fail_guard([&]() {
        char subject_name[256];

        X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << subject_name << " -- "sv << (verified ? "verified"sv : "denied"sv);
      });

      const char *err_str = pairing::verify_client_certificate(x509.get(), close_verify_safe);
      if (err_str) {
        BOOST_LOG(warning) << "SSL Verification error :: "sv << err_str;

        return verified;
      }

      verified = 1;

      return verified;
    };

    https_server.identify = [](X509 *cert) { return pairing::client_uuid_for_cert(cert); };

    // 0.2-09b: exactly one route may be served without a paired certificate —
    // the certificate exchange. Comparison is byte-exact, so "/sml/pair/",
    // "/SML/PAIR", percent-encoded or path-traversal variants never match.
    // 0.2-20: /sml/unpair joins it for the opposite direction: a machine whose
    // certificate was already deleted must still get 403 not_paired instead of
    // a handshake failure. The handler removes nothing unless the presented
    // certificate matches a stored entry.
    // 0.2-27: GET /sml/peercheck joins it so a deleted certificate reaches the
    // handler and gets an explicit 403 XML <status>403</status> instead of the
    // TLS gate's HTTP-200-with-XML-401 shape (which the client could not tell
    // apart from a healthy /serverinfo 200).
    https_server.allow_unpaired = [](const std::string &method, const std::string &path) {
      return (method == "POST" && (path == "/sml/pair" || path == "/sml/unpair")) ||
             (method == "GET" && path == "/sml/peercheck");
    };

    https_server.on_verify_failed = [](resp_https_t resp, req_https_t req) {
      // 0.2-09b: the refusal body keeps an empty query attribute — the path of a
      // rejected request is never echoed back — and every refusal leaves one
      // log line (event driven, no periodic sweep).
      BOOST_LOG(warning) << "Pairing gate refused a request from ["sv
                         << net::addr_to_normalized_string(req->remote_endpoint().address())
                         << "] path="sv << req->path;
      pt::ptree tree;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        resp->write(data.str());
        resp->close_connection_after_response = true;
      });

      tree.put("root.<xmlattr>.status_code"s, 401);
      tree.put("root.<xmlattr>.query"s, ""s);
      tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    https_server.resource["^/serverinfo$"]["GET"] = serverinfo<SunshineHTTPS>;
    // 0.2-02: read-only outlet for this host's own client.crt (public key PEM).
    // No token is needed (the cert is public), but the caller must be a paired client:
    // the TLS layer only relaxes chain verification for the pairing handshake, so the
    // handler checks the cached peer uuid explicitly (same pattern as the USB route).
    // Only the file named by sml_client_cert is ever read; the private key is never touched.
    // Missing config / missing file / empty file all answer 404, never 500.
    https_server.resource["^/sml/client-cert$"]["GET"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      const web::CaseInsensitiveMultimap headers {
        { "Content-Type", "text/plain; charset=utf-8" },
        { "Cache-Control", "no-store" },
      };
      const std::string &cert_path = config::nvhttp.sml_client_cert;
      if (cert_path.empty()) {
        resp->write(web::StatusCode::not_found, "sml_client_cert is not configured", headers);
        return;
      }
      std::ifstream in(cert_path, std::ios::binary);
      if (!in) {
        BOOST_LOG(warning) << "SmlClientCert: file not readable: "sv << cert_path;
        resp->write(web::StatusCode::not_found, "client certificate not found", headers);
        return;
      }
      std::string pem((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (pem.empty()) {
        resp->write(web::StatusCode::not_found, "client certificate is empty", headers);
        return;
      }
      resp->write(web::StatusCode::ok, pem, headers);
    };
    https_server.resource["^/pair$"]["GET"] = pairing::pair_https;
    // 0.2-09b: certificate exchange (password in the body, see pairing.cpp).
    https_server.resource["^/sml/pair$"]["POST"] = pairing::sml_pair_https;
    // 0.2-20: symmetric delete, certificate-identified (see pairing.cpp).
    https_server.resource["^/sml/unpair$"]["POST"] = pairing::sml_unpair_https;
    // 0.2-27: authoritative mTLS peer verdict for the deleted-party card.
    // 200 when the presented cert is in the trust list; explicit 403 XML
    // <status>403</status> when it is missing/deleted/disabled (see pairing.cpp).
    https_server.resource["^/sml/peercheck$"]["GET"] = pairing::sml_peercheck_https;
    // 0.2-11: one client drives at a time. Any paired client may reach this —
    // the TLS layer already requires a certificate in this host's trust list,
    // and there is no extra allowlist. Body is tiny:
    //   { "uuid": "<caller uuid>", "action": "claim" | "release" }
    // The identity is the certificate on this connection; a body uuid that
    // disagrees with it is refused instead of believed.
    https_server.resource["^/sml/session/claim$"]["POST"] =
      [](resp_https_t resp, req_https_t req) {
        const web::CaseInsensitiveMultimap json_headers {
          { "Content-Type", "application/json" },
          { "Cache-Control", "no-store" },
        };
        const auto caller = get_client_cert_uuid_from_request(req);
        if (caller.empty()) {
          resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
          return;
        }

        constexpr std::size_t max_body_size { 512 };
        const auto body_text = req->content.string();
        if (body_text.size() > max_body_size) {
          resp->write(web::StatusCode::payload_too_large, "{\"ok\":false,\"reason\":\"body_too_large\"}", json_headers);
          return;
        }

        nlohmann::json input;
        try {
          input = nlohmann::json::parse(body_text.empty() ? "{}" : body_text);
        }
        catch (const std::exception &) {
          resp->write(web::StatusCode::bad_request, "{\"ok\":false,\"reason\":\"bad_body\"}", json_headers);
          return;
        }
        if (!input.is_object()) {
          resp->write(web::StatusCode::bad_request, "{\"ok\":false,\"reason\":\"bad_body\"}", json_headers);
          return;
        }

        if (const auto uuid_it = input.find("uuid"); uuid_it != input.end()) {
          if (!uuid_it->is_string() || uuid_it->get<std::string>() != caller) {
            BOOST_LOG(warning) << "SmlControl: request uuid does not match the certificate on the connection"sv;
            resp->write(web::StatusCode::bad_request, "{\"ok\":false,\"reason\":\"uuid_mismatch\"}", json_headers);
            return;
          }
        }

        const std::string action = input.value("action", std::string {});
        const auto paired = find_paired_client(caller);
        const std::string caller_name = paired ? paired->name : std::string { "SunMoonLink" };

        if (action == "release") {
          const auto answer = sml::session_control::release(caller);
          nlohmann::json out { { "ok", answer.ok } };
          if (!answer.ok) {
            out["reason"] = answer.reason;
            out["by"] = answer.holder_name;
          }
          resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, out.dump(), json_headers);
          return;
        }

        if (action != "claim") {
          resp->write(web::StatusCode::bad_request, "{\"ok\":false,\"reason\":\"bad_action\"}", json_headers);
          return;
        }

        // Self-heal, not a sweep: if the recorded holder claimed the token but
        // never brought up a session and then went away (its disconnect event
        // never fired because there was no session to end), the token is free
        // again after a grace window. A client that claims right before it
        // mounts its session is well inside this window, so it is never stolen
        // from. Runs only on a claim, so nothing here is periodic.
        constexpr double abandoned_claim_seconds { 120.0 };
        const auto holder = sml::session_control::holder_uuid();
        if (!holder.empty() && holder != caller) {
          const auto sessions = stream::session::get_all_sessions_info();
          const auto still_here = std::any_of(sessions.begin(), sessions.end(), [&](const auto &info) {
            return info.client_uuid == holder;
          });
          if (!still_here && sml::session_control::holder_idle_seconds() > abandoned_claim_seconds) {
            BOOST_LOG(info) << "SmlControl: holder has no session after the grace window, token freed"sv;
            sml::session_control::forget_session(holder);
          }
        }

        const auto answer = sml::session_control::claim(caller, caller_name);
        nlohmann::json out { { "ok", answer.ok } };
        if (!answer.ok) {
          out["reason"] = answer.reason;
          if (!answer.holder_name.empty()) {
            out["by"] = answer.holder_name;
          }
          BOOST_LOG(info) << "SmlControl: claim refused, held by "sv << logging::quoted_name(answer.holder_name);
        }
        resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, out.dump(), json_headers);
      };
    // 0.3-41 收尾：扩展虚拟屏的会话开关。三条都不进 allow_unpaired 白名单 ——
    // 调用方必须是已经配对、证书在这台机器信任名单里的客户端。
    //   GET  /sml/vdd/status   → 助手可用性 + 我们那块设备的实际状态 + 当前 output_name 指向谁
    //   POST /sml/vdd/prepare  → {"width":2560,"height":1440,"hz":120}：快照→启用→扩展→设模式→核对 output_name
    //   POST /sml/vdd/restore  → {"why":"session_stop"}：回快照（回放 + 禁用 + 标记 clean）
    // 失败一律 409 + {"ok":false,"step":"...","error":"..."}，客户端据此拒绝开始会话，绝不「显示已连接、画面是黑的」。
    https_server.resource["^/sml/vdd/status$"]["GET"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      const auto answer = sml::vdd_extend::status();
      resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, answer.to_json(), json_headers);
    };
    https_server.resource["^/sml/vdd/prepare$"]["POST"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      constexpr std::size_t max_body_size { 512 };
      const auto body_text = req->content.string();
      if (body_text.size() > max_body_size) {
        resp->write(web::StatusCode::payload_too_large, "{\"ok\":false,\"step\":\"body\",\"error\":\"body_too_large\"}", json_headers);
        return;
      }
      nlohmann::json input;
      try {
        input = nlohmann::json::parse(body_text.empty() ? "{}" : body_text);
      }
      catch (const std::exception &) {
        resp->write(web::StatusCode::bad_request, "{\"ok\":false,\"step\":\"body\",\"error\":\"bad_body\"}", json_headers);
        return;
      }
      const int width { input.value("width", 0) };
      const int height { input.value("height", 0) };
      const int hz { input.value("hz", 0) };
      // 0.3-42 T03：mode 透传（缺省 extend，兼容 0.3-41 的老客户端）。
      // physlock / exclusive 一律先过资格闸门再报 unsupported；dryrun 受 vdd_dev_mode 约束。
      const std::string mode { input.value("mode", std::string { "extend" }) };
      BOOST_LOG(info) << "SmlVdd: prepare request mode="sv << mode << ' ' << width << 'x' << height << '@' << hz;
      const auto answer = sml::vdd_extend::prepare(mode, width, height, hz);
      resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, answer.to_json(), json_headers);
    };
    // 0.3-42 T04.1：客户端串流首帧到达后的确认。看门狗靠它 disarm，助手靠它续硬上限。
    https_server.resource["^/sml/vdd/confirm$"]["POST"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      const auto body_text = req->content.string();
      nlohmann::json input;
      try {
        input = nlohmann::json::parse(body_text.empty() ? "{}" : body_text);
      }
      catch (const std::exception &) {
        input = nlohmann::json::object();
      }
      const int session { input.value("session", 0) };
      const std::string first_frame_at { input.value("firstFrameAt", std::string {}) };
      const auto answer = sml::vdd_extend::confirm(session, first_frame_at);
      resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, answer.to_json(), json_headers);
    };
    // 0.3-42 T02.5：人工清 vdd_needs_manual 标记（本地 token 或 vdd_dev_mode=1 才允许）
    https_server.resource["^/sml/vdd/clear-manual$"]["POST"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      const auto body_text = req->content.string();
      nlohmann::json input;
      try {
        input = nlohmann::json::parse(body_text.empty() ? "{}" : body_text);
      }
      catch (const std::exception &) {
        input = nlohmann::json::object();
      }
      const std::string reason { input.value("reason", std::string {}) };
      // 0.3-42c E：清标记两条通道并列 —— 回环 + X-Sunshine-Local-Token 匹配（网页后台/本机脚本
      // 的正规入口），或 vdd_dev_mode=1（本机调试开关）。只留 dev_mode 时，它一旦从 conf 删掉，
      // 标记落下来就再也清不掉了（v6 实测 409 ERR|dev_mode_required）。
      bool local_token_ok { false };
      {
        const auto peer = req->remote_endpoint().address();
        const bool forwarded = req->header.find("x-forwarded-for") != req->header.end() ||
                               req->header.find("forwarded") != req->header.end() ||
                               req->header.find("x-real-ip") != req->header.end();
        if (!forwarded && peer.is_loopback()) {
          const auto token_range = req->header.equal_range(std::string { confighttp::local_auth_token::header_name });
          if (token_range.first != token_range.second && confighttp::local_auth_token::matches(token_range.first->second)) {
            local_token_ok = true;
          }
        }
      }
      const auto answer = sml::vdd_extend::clear_manual(reason, local_token_ok);
      resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, answer.to_json(), json_headers);
    };
    https_server.resource["^/sml/vdd/restore$"]["POST"] =
      [&is_client_paired](resp_https_t resp, req_https_t req) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
        resp->write(web::StatusCode::unauthorized, "{\"error\":\"pairing_required\"}", json_headers);
        return;
      }
      const auto body_text = req->content.string();
      nlohmann::json input;
      try {
        input = nlohmann::json::parse(body_text.empty() ? "{}" : body_text);
      }
      catch (const std::exception &) {
        input = nlohmann::json::object();
      }
      const std::string why { input.value("why", std::string { "client_restore" }) };
      const auto answer = sml::vdd_extend::restore(why);
      resp->write(answer.ok ? web::StatusCode::ok : web::StatusCode::conflict, answer.to_json(), json_headers);
    };
    https_server.resource["^/applist$"]["GET"] = apps::list;
    https_server.resource["^/api/v1/usb-forwarding$"]["GET"] =
      [&](resp_https_t resp, req_https_t req) {
        const web::CaseInsensitiveMultimap headers {
          { "Content-Type", "application/json" },
          { "Cache-Control", "no-store" },
        };
        // Do not trust the caller-supplied uniqueid, or relaxed TLS verification.
        // Keep-alive identity is cached at handshake; pairing may since be revoked.
        if (!is_client_paired(get_client_cert_uuid_from_request(req))) {
          resp->write(web::StatusCode::unauthorized,
            "{\"error\":\"pairing_required\"}", headers);
          return;
        }
        nlohmann::json body {
          { "version", 1 },
          { "enabled", config::nvhttp.usb_forwarding_enabled },
          { "available", usb_forwarding_available },
          { "reason", !config::nvhttp.usb_forwarding_enabled ? "disabled" :
                      usb_forwarding_available               ? "ready" :
                                                               "unavailable" },
        };
        if (usb_forwarding_available) {
          body["port"] = reverse_tunnel_service.bound_port();
          body["token"] = usb_forwarding_token;
        }
        resp->write(web::StatusCode::ok, body.dump(), headers);
      };
    https_server.resource["^/appasset$"]["GET"] = apps::asset;
    https_server.resource["^/displays$"]["GET"] = display_control::get_displays;
    https_server.resource["^/display-scale-options$"]["GET"] = display_scale::get_options;
    https_server.resource["^/display-scale$"]["POST"] = display_scale::set;
    https_server.resource["^/rotate-display$"]["GET"] = display_control::rotate;
    https_server.resource["^/launch$"]["GET"] = [&host_audio](auto resp, auto req) { launch(host_audio, resp, req); };
    https_server.resource["^/resume$"]["GET"] = [&host_audio](auto resp, auto req) { resume(host_audio, resp, req); };
    https_server.resource["^/cancel$"]["GET"] = cancel;
    https_server.resource["^/pcsleep$"]["GET"] = sleep;
    https_server.resource["^/supercmd$"]["GET"] = apps::exec_super_cmd;
    https_server.resource["^/bitrate$"]["GET"] = dynamic_params::change_bitrate;
    https_server.resource["^/stream/settings$"]["GET"] = dynamic_params::change;
    https_server.resource["^/sessions$"]["GET"] = sessions::get;

    // Clipboard blob routes are mirrored onto nvhttp so paired Moonlight
    // clients can reuse their existing certificate-authenticated GameStream
    // channel for large clipboard payloads. The local GUI agent continues to
    // use the confighttp /api/v1/clipboard/* endpoints on loopback.
    https_server.resource["^/api/v1/clipboard/blob$"]["POST"] = clipboard_api::upload_blob;
    https_server.resource["^/api/v1/clipboard/blob/([A-Za-z0-9_\\-]{1,128})$"]["GET"] = clipboard_api::get_blob;

    https_server.resource["^/api/v1/file-mapping/capability$"]["GET"] =
      [&](resp_https_t resp, req_https_t req) {
        auto header_value = [](const web::CaseInsensitiveMultimap &headers, const std::string &name) {
          auto it = headers.find(name);
          return it == headers.end() ? std::string {} : it->second;
        };
        auto write_response = [](resp_https_t response, const file_mapping_http::http_response_t &out) {
          response->write(out.status, out.body, out.headers);
        };

        write_response(
          std::move(resp),
          file_mapping_service.make_capability_response(
            get_client_cert_uuid_from_request(req),
            header_value(req->header, "host")));
      };

    https_server.resource["^/api/v1/file-mapping/session$"]["GET"] =
      [](resp_https_t resp, req_https_t req) {
        auto out = file_mapping_http::make_session_placeholder_response(req->header);
        resp->write(out.status, out.body, out.headers);
      };

    // ABR (Adaptive Bitrate) API routes - client-facing with cert auth
    https_server.resource["^/api/abr/capabilities$"]["GET"] = abr_api::capabilities;
    https_server.resource["^/api/abr$"]["POST"] = abr_api::configure;
    https_server.resource["^/api/abr/feedback$"]["POST"] = abr_api::feedback;

    // Startup bandwidth probe API. These routes inherit nvhttp's paired-client
    // mTLS authentication and are intentionally absent from the HTTP server.
    https_server.resource["^/api/network/capabilities$"]["GET"] =
      [&network_probe_service](resp_https_t resp, req_https_t req) {
        network_probe_service.capabilities(std::move(resp), std::move(req));
      };
    https_server.resource["^/api/network/probe$"]["GET"] =
      [&network_probe_service](resp_https_t resp, req_https_t req) {
        network_probe_service.probe(std::move(resp), std::move(req));
      };

    // AI LLM proxy route uses client cert auth from pairing.
    https_server.resource["^/ai/completions$"]["POST"] = ai_api::completions;

    https_server.config.reuse_address = true;
    https_server.config.address = bind_address;
    https_server.config.port = port_https;
    // Run nvhttps server with a small thread pool. The HTTPS endpoint serves
    // SSL handshakes + request handlers on the same io_service. With the default
    // single thread, any slow handshake / aborted SSL cleanup (e.g. a client
    // sending TCP RST while in-flight HTTP/2 streams are open) blocks accept
    // for all other clients until Sunshine is restarted. Multiple worker
    // threads keep the listener responsive under such conditions.
    https_server.config.thread_pool_size = 4;

    http_server.default_resource["GET"] = not_found<web::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<web::HTTP>;
    http_server.resource["^/pair$"]["GET"] = pairing::pair_http;

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run_https = [&](nvhttp::https_server_t *server) {
      try {
        BOOST_LOG(info) << "Starting nvhttps server on port ["sv << server->config.port << "]";
        server->start();
      }
      catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }
        BOOST_LOG(fatal) << "Couldn't start nvhttps server on ports ["sv << server->config.port << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
      catch (const std::exception &err) {
        if (shutdown_event->peek()) {
          return;
        }
        BOOST_LOG(fatal) << "nvhttps server stopped on ports ["sv << server->config.port << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };

    auto accept_and_run_http = [&](nvhttp::http_server_t *server) {
      try {
        BOOST_LOG(info) << "Starting nvhttp server on port ["sv << server->config.port << "]";
        server->start();
      }
      catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start nvhttp server on ports ["sv << server->config.port << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
      catch (const std::exception &err) {
        if (shutdown_event->peek()) {
          return;
        }
        BOOST_LOG(fatal) << "nvhttp server stopped on ports ["sv << server->config.port << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::thread ssl { accept_and_run_https, &https_server };
    std::thread tcp { accept_and_run_http, &http_server };

    // Wait for any event
    shutdown_event->view();

    /* Stop the public HTTP listeners first.  Once their worker threads have
     * joined, no capability request or route callback can race broker/host
     * teardown below. */
    ai::http::shutdown_streams();
    https_server.stop();
    http_server.stop();
    ssl.join();
    tcp.join();

    reverse_tunnel_service.stop();
    file_mapping_service.stop();
  }

}  // namespace nvhttp
