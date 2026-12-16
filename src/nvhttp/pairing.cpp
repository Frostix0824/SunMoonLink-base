#include "pairing.h"
#include "pairing_pending.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef _WIN32
  #include <windows.h>
#endif

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/crypto.h>

#include "src/config.h"
#include "src/confighttp/devices_events.h"
#include "src/crypto.h"
#include "src/file_handler.h"
#include "src/globals.h"
#include "src/httpcommon.h"
#include "src/logging.h"
#include "src/network.h"
#include "src/tray/system_tray.h"
#include "src/tray/tray_state.h"
#include "src/utility.h"
#include "src/uuid.h"

using namespace std::literals;

namespace nvhttp {

  void
  remove_session(const pair_session_t &sess);

  bool
  getservercert_checked(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &pin, const std::string &client_name);

  void
  clientchallenge(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &challenge);

  void
  serverchallengeresp(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &encrypted_response);

  void
  clientpairingsecret(pair_session_t &sess, boost::property_tree::ptree &tree, const std::string &client_pairing_secret);

  std::string
  consume_preset_pin();

  namespace {

    namespace fs = std::filesystem;
    namespace pt = boost::property_tree;

    fs::path
    state_file_path() {
      return file_handler::path_from_utf8(config::nvhttp.file_state);
    }

    std::string
    masked_client_id(std::string_view uuid) {
      const auto visible = std::min<std::size_t>(uuid.size(), 8);
      return std::string { uuid.substr(0, visible) } + "...";
    }

    // 0.3-45b: the one and only PEM normalisation in this file. The read path
    // (load_state) and the write path (add_authorized_client) both go through
    // it, so a certificate cannot enter the trust list in two spellings. Two
    // spellings of one certificate (\r\n vs \n, different line wrapping, stray
    // padding) used to become two entries for one device.
    std::string
    normalize_pem(const std::string &pem) {
      auto parsed = crypto::x509(pem);
      if (parsed) {
        // Canonical re-encode: identical DER in, byte-identical PEM out.
        return crypto::pem(parsed);
      }
      // Not parseable: still fold line endings and per-line padding so at
      // least the spellings we have seen fold together.
      std::string out;
      out.reserve(pem.size() + 1);
      std::istringstream in { pem };
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) {
          continue;
        }
        const auto last = line.find_last_not_of(" \t");
        out.append(line, first, last - first + 1);
        out.push_back('\n');
      }
      return out;
    }

    struct named_cert_t {
      std::string name;
      std::string uuid;
      std::string cert;
      std::string cert_sha256;  ///< 0.3-45b: SHA-256 of DER, the dedupe key
      bool enabled { true };
      client_family::record_t family;
      std::int64_t last_session_ended { 0 };
    };

    struct client_t {
      std::vector<named_cert_t> named_devices;
    };

    struct conf_intern_t {
      std::string servercert;
      std::string pkey;
    } conf_intern;

    // 0.2-09b: certificate-exchange state. The pairing password itself is never
    // stored. 0.3-45: the verifier is PBKDF2-HMAC-SHA256(salt, iter) — a random
    // per-install salt and a high iteration count. hash_hex is the legacy
    // unsalted SHA-256 kept only as a migration bridge for an old state file;
    // it is cleared as soon as the panel pushes a PBKDF2 verifier.
    struct sml_pairing_t {
      std::string hash_hex;      ///< legacy unsalted SHA-256, migration window only
      std::string salt_hex;      ///< 16 random bytes, lowercase hex (32 chars)
      int iter { 0 };            ///< PBKDF2 iterations, >= sml_pairing_pbkdf2_iter
      std::string verifier_hex;  ///< PBKDF2-HMAC-SHA256 output, 32 bytes hex (64 chars)
      std::string device_name;   ///< this machine's name, reported to the peer
    } sml_pairing;
    std::mutex sml_pairing_mutex;

    constexpr int sml_pairing_pbkdf2_iter { 100000 };
    constexpr std::size_t sml_pairing_salt_bytes { 16 };
    constexpr std::size_t sml_pairing_verifier_bytes { 32 };
    constexpr int sml_pairing_pbkdf2_max_iter { 10000000 };

    // Accepts both std::vector<uint8_t> (PBKDF2 output) and std::array<uint8_t,32>
    // (crypto::hash / sha256_t).
    template <class Container>
    std::string
    sml_to_hex(const Container &bytes) {
      static constexpr char digits[] = "0123456789abcdef";
      std::string out;
      out.reserve(bytes.size() * 2);
      for (const auto b : bytes) {
        out.push_back(digits[static_cast<unsigned char>(b) >> 4]);
        out.push_back(digits[static_cast<unsigned char>(b) & 0x0F]);
      }
      return out;
    }

    bool
    sml_from_hex(const std::string &hex, std::vector<std::uint8_t> &out) {
      if (hex.size() % 2 != 0) return false;
      out.clear();
      out.reserve(hex.size() / 2);
      for (std::size_t i = 0; i < hex.size(); i += 2) {
        auto nibble = [](char c) -> int {
          if (c >= '0' && c <= '9') return c - '0';
          if (c >= 'a' && c <= 'f') return c - 'a' + 10;
          if (c >= 'A' && c <= 'F') return c - 'A' + 10;
          return -1;
        };
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
      }
      return true;
    }

    // 0.3-45b: certificate identity is the SHA-256 of the DER encoding. Trust
    // entries are matched by this fingerprint, never by PEM text.
    std::string
    cert_sha256_hex(const std::string &pem) {
      auto parsed = crypto::x509(pem);
      if (!parsed) {
        return {};
      }
      std::array<std::uint8_t, SHA256_DIGEST_LENGTH> digest {};
      unsigned int len = 0;
      if (X509_digest(parsed.get(), EVP_sha256(), digest.data(), &len) != 1 ||
          len != digest.size()) {
        return {};
      }
      return sml_to_hex(digest);
    }

    // PBKDF2-HMAC-SHA256 derivation. Returns an empty vector on failure.
    std::vector<std::uint8_t>
    sml_pbkdf2(const std::string &password, const std::vector<std::uint8_t> &salt, int iter, std::size_t out_len) {
      std::vector<std::uint8_t> out(out_len);
      if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                            salt.data(), static_cast<int>(salt.size()),
                            iter, EVP_sha256(),
                            static_cast<int>(out_len), out.data()) != 1) {
        return {};
      }
      return out;
    }

    // Constant-time compare of two fixed-length byte strings.
    bool
    sml_constant_time_equal(const std::vector<std::uint8_t> &a, const std::vector<std::uint8_t> &b) {
      if (a.size() != b.size()) return false;
      return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
    }

    // Five consecutive wrong passwords from one address lock that address for
    // 60 s. The lock is kept here, in the service, so it cannot be bypassed by
    // reconnecting or by restarting the client.
    struct sml_pair_limit_t {
      int failures { 0 };
      std::chrono::steady_clock::time_point locked_until {};
    };
    std::unordered_map<std::string, sml_pair_limit_t> sml_pair_limit;
    std::mutex sml_pair_limit_mutex;

    // 0.2-20 rework: one pair attempt per peer at a time, plus a short settle
    // window after it. Three clicks inside one second used to produce three
    // 200s (the same certificate is idempotent, so nothing duplicated), but a
    // second and third answer are pointless work and hide a stuck request.
    // Keyed by socket address; the value is the moment the window ends.
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> sml_pair_busy;
    std::mutex sml_pair_busy_mutex;
    constexpr auto sml_pair_settle { std::chrono::seconds { 2 } };

    // Peers that paired into this machine. The core cannot create cards in the
    // local panel, so it records the socket address it saw and the name the
    // peer reported; the panel reads this list on its own refresh and adds the
    // missing cards. Keyed by address, capped to keep the state file small.
    struct sml_peer_t {
      std::string ip;
      std::string name;
      std::string uuid;  ///< 0.2-20: trust-list entry this peer's certificate created
      std::int64_t at { 0 };
    };
    std::vector<sml_peer_t> sml_peers;
    std::mutex sml_peers_mutex;

    struct pair_rate_limiter_t {
      std::unordered_map<std::string, std::pair<int, std::chrono::steady_clock::time_point>> attempts;
      std::mutex mutex;

      bool
      check_and_record(const std::string &ip) {
        const int max_attempts = config::nvhttp.pair_max_attempts;
        constexpr int window_seconds = 60;
        if (max_attempts <= 0) {
          return true;
        }

        std::lock_guard lock { mutex };
        auto now = std::chrono::steady_clock::now();
        auto &entry = attempts[ip];

        if (now - entry.second > std::chrono::seconds(window_seconds)) {
          entry = { 0, now };
        }

        if (entry.first >= max_attempts) {
          return false;
        }

        entry.first++;
        return true;
      }

      void
      cleanup() {
        constexpr int window_seconds = 60;
        std::lock_guard lock { mutex };
        auto now = std::chrono::steady_clock::now();
        for (auto it = attempts.begin(); it != attempts.end();) {
          if (now - it->second.second > std::chrono::seconds(window_seconds * 2)) {
            it = attempts.erase(it);
          }
          else {
            ++it;
          }
        }
      }
    };

    // 0.2-21: the trust chain is published as an immutable snapshot. A handshake
    // callback reads whichever snapshot is current, while a request thread builds
    // the next one and swaps it in. Nothing ever clears or appends to a chain a
    // handshake may be iterating.
    static std::atomic<std::shared_ptr<crypto::cert_chain_t>> cert_chain_snapshot { std::make_shared<crypto::cert_chain_t>() };
    static std::mutex cert_chain_build_mutex;
    // Start mark of the SML pair request currently running on this thread, so the
    // shared add_authorized_client can report how long the lock queue was without
    // changing its public signature.
    static thread_local std::optional<std::chrono::steady_clock::time_point> sml_pair_trace_start;
    static std::unordered_map<std::string, pair_session_t> map_id_sess;
    static client_t client_root;
    static std::string last_pair_name;
    static std::mutex map_id_sess_mutex;
    static std::shared_mutex client_state_mutex;
    static std::recursive_mutex client_mutation_mutex;
    static pair_rate_limiter_t pair_rate_limit;

    using args_t = web::CaseInsensitiveMultimap;

    std::string
    get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
      auto it = args.find(name);
      if (it == std::end(args)) {
        if (default_value != nullptr) {
          return std::string(default_value);
        }

        throw std::out_of_range(name);
      }
      return it->second;
    }

    template <class T>
    constexpr std::string_view
    tunnel_name() {
      if constexpr (std::is_same_v<T, SunshineHTTPS>) {
        return "HTTPS"sv;
      }
      return "NONE"sv;
    }

    template <class T>
    void
    log_request(std::shared_ptr<typename web::ServerBase<T>::Request> request) {
      BOOST_LOG(debug) << "Request - Protocol: " << tunnel_name<T>()
                       << ", IP: " << request->remote_endpoint().address().to_string()
                       << ", PORT: " << request->remote_endpoint().port()
                       << ", METHOD: " << request->method
                       << ", PATH: " << request->path;
    }

    // 0.3-45b F5-a: state lists are JSON arrays. Files edited by hand (or written
    // by an older build) can carry "", null or no key at all; every reader goes
    // through these two helpers so no branch has to defend itself.
    const char *
    state_node_kind(const pt::ptree &tree, const std::string &path) {
      const auto node = tree.get_child_optional(path);
      if (!node) {
        return "missing";
      }
      if (node->data().empty()) {
        return "array";
      }
      if (node->data() == "null") {
        return "null";
      }
      return "string";
    }

    bool
    state_node_is_array(const pt::ptree &tree, const std::string &path) {
      return std::string { state_node_kind(tree, path) } == "array";
    }

    // 0.3-45b F5-a: property_tree cannot tell `""` from `[]` — both surface as a
    // leaf without data. Look at the raw file text instead, so a damaged list is
    // still detected, logged and rewritten as [] on the next flush.
    const char *
    state_file_list_kind(const std::string &path, const std::string &key) {
      std::ifstream in { path };
      if (!in.is_open()) {
        return "missing";
      }
      const std::string text { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
      const std::string needle = "\"" + key + "\"";
      const auto key_pos = text.find(needle);
      if (key_pos == std::string::npos) {
        return "missing";
      }
      auto pos = text.find(':', key_pos + needle.size());
      if (pos == std::string::npos) {
        return "missing";
      }
      pos += 1;
      while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        pos += 1;
      }
      if (pos >= text.size()) {
        return "missing";
      }
      switch (text[pos]) {
        case '[':
          return "array";
        case '"':
          return "string";
        case 'n':
          return "null";
        default:
          return "string";
      }
    }

    // Builds the whole state tree from memory. Cheap: a few KB of JSON nodes.
    // The caller holds client_mutation_mutex while a mutation of that memory is
    // in flight; nothing here touches the disk.
    bool
    build_state_tree(pt::ptree &root, bool preserve_existing, const client_t *snapshot) {
      const auto state_path = state_file_path();
      root = pt::ptree {};

      if (preserve_existing) {
        try {
          if (fs::exists(state_path)) {
            std::ifstream state_file { state_path };
            if (!state_file.is_open()) {
              throw std::runtime_error("unable to open state file for reading");
            }
            pt::read_json(state_file, root);
          }
        }
        catch (std::exception &e) {
          BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
          return false;
        }
      }

      root.erase("root"s);

      root.put("root.uniqueid", http::unique_id);
      {
        std::lock_guard lock { sml_pairing_mutex };
        // 0.3-45: PBKDF2 verifier is the canonical credential. The legacy
        // unsalted hash is only persisted while the migration bridge is still
        // present; set_sml_pairing_verifier() clears it on the first push.
        if (!sml_pairing.verifier_hex.empty()) {
          root.put("root.sml_pairing_salt", sml_pairing.salt_hex);
          root.put("root.sml_pairing_iter", sml_pairing.iter);
          root.put("root.sml_pairing_verifier", sml_pairing.verifier_hex);
        }
        else if (!sml_pairing.hash_hex.empty()) {
          root.put("root.sml_pairing_hash", sml_pairing.hash_hex);
        }
        if (!sml_pairing.device_name.empty()) {
          root.put("root.sml_device_name", sml_pairing.device_name);
        }
      }
      {
        std::lock_guard lock { sml_peers_mutex };
        pt::ptree peer_nodes;
        for (const auto &peer : sml_peers) {
          pt::ptree peer_node;
          peer_node.put("ip"s, peer.ip);
          peer_node.put("name"s, peer.name);
          peer_node.put("uuid"s, peer.uuid);
          peer_node.put("at"s, peer.at);
          peer_nodes.push_back(std::make_pair(""s, peer_node));
        }
        root.add_child("root.sml_peers"s, peer_nodes);
      }
      pt::ptree named_cert_nodes;
      const auto serialize_devices = [&](const client_t &state) {
        for (const auto &named_cert : state.named_devices) {
          pt::ptree named_cert_node;
          named_cert_node.put("name"s, named_cert.name);
          // 0.3-45b: always written in canonical form, plus the fingerprint the
          // dedupe/migration use. An old entry without cert_sha256 is written
          // back with one on the first flush after load.
          named_cert_node.put("cert"s, normalize_pem(named_cert.cert));
          if (!named_cert.cert_sha256.empty()) {
            named_cert_node.put("cert_sha256"s, named_cert.cert_sha256);
          }
          named_cert_node.put("uuid"s, named_cert.uuid);
          named_cert_node.put("enabled", named_cert.enabled);
          named_cert_node.put("last_session_ended"s, named_cert.last_session_ended);
          named_cert_node.put("family"s, client_family::to_string(named_cert.family.family));
          named_cert_node.put("family_version"s, named_cert.family.version);
          named_cert_node.put("family_os"s, named_cert.family.os);
          named_cert_node.put("family_source"s, named_cert.family.source);
          named_cert_node.put("family_last_seen"s, named_cert.family.last_seen);
          named_cert_node.put("family_rank"s, named_cert.family.rank);
          named_cert_nodes.push_back(std::make_pair(""s, named_cert_node));
        }
      };
      if (snapshot)
        serialize_devices(*snapshot);
      else {
        std::shared_lock<std::shared_mutex> cl(client_state_mutex);
        serialize_devices(client_root);
      }
      root.add_child("root.named_devices"s, named_cert_nodes);
      return true;
    }

    // Writes a prepared tree. Takes its own write mutex so two flushes never
    // interleave, and never touches the client locks: safe to call after the
    // request thread has released client_mutation_mutex.
    bool
    write_state_tree(const pt::ptree &root) {
      static std::mutex write_mutex;
      std::lock_guard write_lock { write_mutex };
      const auto state_path = state_file_path();
      // 0.3-45b F5-a: refuse to persist a list that is not a list. A damaged
      // node never reaches the disk from here; the caller keeps the old file.
      for (const auto *key : { "root.named_devices", "root.sml_peers" }) {
        if (!state_node_is_array(root, key)) {
          BOOST_LOG(error) << "state: refusing to write, "sv << key << " is not an array";
          return false;
        }
      }
      try {
        auto temporary_path = state_path;
        temporary_path += ".tmp";
        auto cleanup = util::fail_guard([&]() {
          std::error_code ignored;
          fs::remove(temporary_path, ignored);
        });
        std::ofstream state_file { temporary_path };
        if (!state_file.is_open()) {
          throw std::runtime_error("unable to open state file for writing");
        }
        pt::write_json(state_file, root);
        state_file.flush();
        if (!state_file) {
          throw std::runtime_error("unable to write state file");
        }
        state_file.close();
        if (!state_file) throw std::runtime_error("unable to close state file");
        // 0.3-45b F5-a: boost::property_tree has no representation for an empty
        // JSON array — an empty container is serialised as "". Rewrite those two
        // keys to [] so the file stays type-correct and the next load is clean.
        {
          std::ifstream in { temporary_path };
          if (!in.is_open()) {
            throw std::runtime_error("unable to reopen state file");
          }
          std::string text { std::istreambuf_iterator<char> { in }, std::istreambuf_iterator<char> {} };
          in.close();
          bool patched = false;
          for (const auto *key : { "named_devices", "sml_peers" }) {
            const std::string pattern = "\"" + std::string { key } + "\": \"\"";
            const std::string replacement = "\"" + std::string { key } + "\": []";
            std::size_t pos = 0;
            while ((pos = text.find(pattern, pos)) != std::string::npos) {
              text.replace(pos, pattern.size(), replacement);
              pos += replacement.size();
              patched = true;
            }
          }
          if (patched) {
            std::ofstream out { temporary_path, std::ios::trunc };
            if (!out.is_open()) {
              throw std::runtime_error("unable to rewrite state file");
            }
            out << text;
            out.flush();
            if (!out) throw std::runtime_error("unable to rewrite state file");
          }
        }
        // 0.3-45b F5-a hardening: re-read what was actually written instead of
        // trusting the string patch. If either list still does not start with
        // '[', the temp file is abandoned (the fail_guard removes it) and the
        // previous state file stays untouched.
        {
          bool ok = true;
          for (const auto *key : { "named_devices", "sml_peers" }) {
            if (std::string { state_file_list_kind(temporary_path.string(), key) } != "array") {
              BOOST_LOG(error) << "state: post-write check FAIL, "sv << key << " is not an array";
              ok = false;
            }
          }
          if (!ok) {
            throw std::runtime_error("post-write check failed");
          }
          BOOST_LOG(info) << "state: post-write check ok";
        }
#ifdef _WIN32
        if (!MoveFileExW(temporary_path.c_str(), state_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
          throw std::runtime_error("unable to replace state file");
        }
#else
        fs::rename(temporary_path, state_path);
#endif
      }
      catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't write "sv << config::nvhttp.file_state << ": "sv << e.what();
        return false;
      }
      return true;
    }

    // 0.2-21: coalescing writer. Every state change within a 100 ms window
    // collapses into one flush, and the flush happens outside the mutation lock.
    // The previous shape (write + MOVEFILE_WRITE_THROUGH inside the lock) made a
    // burst of pair/unpair queue on the lock: 8 concurrent clients pushed the last
    // request's latency to 24 s while the same disk wrote 16 times.
    struct state_writer_t {
      std::mutex pending_mutex;
      std::unique_ptr<pt::ptree> pending;
      std::atomic<bool> stop { false };
      std::thread thread;

      void
      submit(pt::ptree &&tree) {
        std::lock_guard lock { pending_mutex };
        pending = std::make_unique<pt::ptree>(std::move(tree));
      }

      bool
      flush() {
        std::unique_ptr<pt::ptree> tree;
        {
          std::lock_guard lock { pending_mutex };
          tree = std::move(pending);
        }
        if (!tree) {
          return true;
        }
        return write_state_tree(*tree);
      }

      void
      start() {
        thread = std::thread([this] {
          while (!stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            flush();
          }
        });
      }

      void
      halt() {
        stop.store(true, std::memory_order_relaxed);
        if (thread.joinable()) {
          thread.join();
        }
        // Last change within the final 100 ms window would otherwise be lost.
        flush();
      }
    };

    static state_writer_t *state_writer_instance = nullptr;

    state_writer_t &
    state_writer() {
      // Heap-allocated and stopped through atexit: the flusher thread must not
      // outlive the objects it writes through, and must not be destroyed under
      // another static's destructor.
      static std::once_flag once;
      std::call_once(once, [] {
        state_writer_instance = new state_writer_t();
        state_writer_instance->start();
        std::atexit([] {
          if (state_writer_instance) {
            state_writer_instance->halt();
          }
        });
      });
      return *state_writer_instance;
    }

    void
    persist_state_async(pt::ptree &&tree) {
      state_writer().submit(std::move(tree));
    }

    // 0.2-21: once a second, print a counter plus how long the pair path waited on
    // the mutation lock during that second. A frozen counter means the process
    // itself stopped; a growing blocked_ms means requests are queueing. The two
    // used to look identical from the outside.
    static std::atomic<std::uint64_t> sml_tick_count { 0 };
    static std::atomic<std::uint64_t> sml_tick_blocked_ms { 0 };
    static std::atomic<bool> sml_heartbeat_stop { false };
    static std::thread *sml_heartbeat_thread = nullptr;

    // 0.3-45b: a note produced during load_state() (trust-list migration) that
    // must reach the log even when the sink is not ready yet at that moment.
    std::string sml_cert_migration_note;
    std::mutex sml_cert_migration_note_mutex;

    void
    note_cert_migration(std::string note) {
      std::lock_guard lock { sml_cert_migration_note_mutex };
      sml_cert_migration_note = std::move(note);
    }

    void
    flush_cert_migration_note() {
      std::string note;
      {
        std::lock_guard lock { sml_cert_migration_note_mutex };
        note.swap(sml_cert_migration_note);
      }
      if (!note.empty()) {
        BOOST_LOG(info) << note;
      }
    }

    void
    stop_sml_heartbeat_at_exit() {
      sml_heartbeat_stop.store(true, std::memory_order_relaxed);
      if (sml_heartbeat_thread && sml_heartbeat_thread->joinable()) {
        sml_heartbeat_thread->join();
      }
    }

    std::size_t
    client_count_snapshot() {
      std::shared_lock<std::shared_mutex> lock { client_state_mutex };
      return client_root.named_devices.size();
    }

    void
    start_sml_heartbeat() {
      static std::once_flag once;
      std::call_once(once, [] {
        sml_heartbeat_thread = new std::thread([] {
          while (!sml_heartbeat_stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (sml_heartbeat_stop.load(std::memory_order_relaxed)) {
              break;
            }
            ++sml_tick_count;
            flush_cert_migration_note();
            const auto blocked = sml_tick_blocked_ms.exchange(0, std::memory_order_relaxed);
            BOOST_LOG(info) << "SMLTick: n="sv << sml_tick_count.load(std::memory_order_relaxed)
                            << " clients="sv << client_count_snapshot()
                            << " blocked_ms="sv << blocked;
          }
        });
        // Stopped from atexit so the logger is still alive when the last line is
        // written, and so the thread never logs into a destroyed sink.
        std::atexit(&stop_sml_heartbeat_at_exit);
      });
    }

    // Synchronous path kept for startup and for callers that are not on a hot
    // path: build under the lock, write after it is released.
    bool
    save_state(bool preserve_existing = true, const client_t *snapshot = nullptr) {
      pt::ptree root;
      {
        std::lock_guard mutation_lock { client_mutation_mutex };
        if (!build_state_tree(root, preserve_existing, snapshot)) {
          return false;
        }
      }
      return write_state_tree(root);
    }

    template <class T>
    void
    pair_impl(std::shared_ptr<typename web::ServerBase<T>::Response> response, std::shared_ptr<typename web::ServerBase<T>::Request> request) {
      log_request<T>(request);

      auto client_ip = request->remote_endpoint().address().to_string();
      pair_rate_limit.cleanup();

      pt::ptree tree;
      auto fg = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        response->write(data.str());
        response->close_connection_after_response = true;
      });

      auto args = request->parse_query_string();
      if (args.find("uniqueid"s) == std::end(args)) {
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");
        return;
      }

      auto uniqID { get_arg(args, "uniqueid") };

      std::lock_guard<std::mutex> map_lock(map_id_sess_mutex);

      args_t::const_iterator it;
      if (it = args.find("phrase"); it != std::end(args)) {
        if (it->second == "getservercert"sv) {
          if (!pair_rate_limit.check_and_record(client_ip)) {
            BOOST_LOG(warning) << "Pairing rate limited for IP: " << client_ip;
            tree.put("root.<xmlattr>.status_code", 429);
            tree.put("root.<xmlattr>.status_message", "Too many pairing attempts. Try again later.");
            tree.put("root.paired", 0);
            return;
          }

          if (pairing_pending::has_pending(uniqID)) {
            BOOST_LOG(warning) << "Rejecting duplicate pairing request with the same uniqueid";
            tree.put("root.<xmlattr>.status_code", 409);
            tree.put("root.<xmlattr>.status_message", "A pairing request with this uniqueid is already waiting for PIN entry");
            tree.put("root.paired", 0);
            return;
          }

          pair_session_t sess;

          sess.client.uniqueID = uniqID;
          sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);
          // The Foundation extension sends clientname; standard Moonlight (macOS Enhanced among them) sends devicename.
          last_pair_name = client_family::pairing_device_name(get_arg(args, "clientname", ""), get_arg(args, "devicename", ""));
          if (last_pair_name.empty()) {
            last_pair_name = "Named Zako";
          }

          // Evidence is recorded, never trusted as identity. Headers go in
          // first so a long query string cannot crowd out the user agent.
          sess.client.family_observation = {};
          sess.client.family_observation.now = client_family::unix_now();
          for (const auto &[header_name, header_value] : request->header) {
            client_family::add_header(sess.client.family_observation, header_name, header_value);
          }
          for (const auto &[query_name, query_value] : args) {
            client_family::add_query(sess.client.family_observation, query_name, query_value);
          }

          BOOST_LOG(verbose) << "Client certificate bytes: " << sess.client.cert.size();
          auto ptr = map_id_sess.insert_or_assign(sess.client.uniqueID, std::move(sess)).first;

          ptr->second.async_insert_pin.salt = std::move(get_arg(args, "salt"));
          if (config::sunshine.flags[config::flag::PIN_STDIN]) {
            std::string pin;

            std::cout << "Please insert pin: "sv;
            std::getline(std::cin, pin);

            if (!getservercert_checked(ptr->second, tree, pin, last_pair_name)) {
              return;
            }
            return;
          }
          else {
            auto remote_addr = request->remote_endpoint().address();
            auto nettype = net::from_address(remote_addr.to_string());
            auto preset = (nettype == net::net_e::PC || nettype == net::net_e::LAN) ? consume_preset_pin() : std::string {};
            if (!preset.empty()) {
              BOOST_LOG(info) << "Using preset PIN for QR code pairing with device_bytes="
                              << pairing_pending::sanitize_device_name(last_pair_name).size()
                              << " from " << remote_addr.to_string();
              ptr->second.client.name = last_pair_name;
              if (!getservercert_checked(ptr->second, tree, preset, last_pair_name)) {
                return;
              }
              return;
            }
            else {
              if (!pairing_pending::can_add(client_ip)) {
                BOOST_LOG(warning) << "Pairing pending request rate limited for IP: " << client_ip;
                tree.put("root.<xmlattr>.status_code", 429);
                tree.put("root.<xmlattr>.status_message", "Too many pending pairing requests. Try again later.");
                tree.put("root.paired", 0);
                remove_session(ptr->second);
                return;
              }

              pairing_pending::response_t pending_response = std::move(response);
              fg.disable();
              const auto add_result = pairing_pending::add(
                ptr->second.client.uniqueID,
                last_pair_name,
                client_ip,
                pending_response);
              if (add_result == pairing_pending::add_result_e::rate_limited) {
                pairing_pending::send_xml(
                  pending_response,
                  429,
                  "Too many pending pairing requests. Try again later.");
              }
              return;
            }
          }
        }
        else if (it->second == "pairchallenge"sv) {
          tree.put("root.paired", 1);
          tree.put("root.<xmlattr>.status_code", 200);
          return;
        }
      }

      auto sess_it = map_id_sess.find(uniqID);
      if (sess_it == std::end(map_id_sess)) {
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");
        return;
      }

      if (it = args.find("clientchallenge"); it != std::end(args)) {
        auto challenge = util::from_hex_vec(it->second, true);
        clientchallenge(sess_it->second, tree, challenge);
      }
      else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
        auto encrypted_response = util::from_hex_vec(it->second, true);
        serverchallengeresp(sess_it->second, tree, encrypted_response);
      }
      else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
        auto pairingsecret = util::from_hex_vec(it->second, true);
        clientpairingsecret(sess_it->second, tree, pairingsecret);
      }
      else {
        tree.put("root.<xmlattr>.status_code", 404);
        tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
      }
    }

  }  // namespace

  namespace pairing {

    void
    set_credentials(const std::string &pkey, const std::string &cert) {
      conf_intern.pkey = pkey;
      conf_intern.servercert = cert;
    }

    std::string
    add_authorized_client(const std::string &name, std::string &&cert, client_family::record_t family) {
      std::string uuid;
      bool persist = false;
      pt::ptree snapshot;
      {
        const auto trace_start = sml_pair_trace_start;
        sml_pair_trace_start.reset();
        std::lock_guard mutation_lock { client_mutation_mutex };
        if (trace_start) {
          const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - *trace_start).count();
          sml_tick_blocked_ms.fetch_add(static_cast<std::uint64_t>(waited), std::memory_order_relaxed);
          BOOST_LOG(info) << "SMLPair: locked t="sv << waited << "ms";
        }
        named_cert_t named_cert;
        named_cert.name = name;
        named_cert.cert = normalize_pem(cert);
        named_cert.cert_sha256 = cert_sha256_hex(named_cert.cert);
        named_cert.uuid = uuid_util::uuid_t::generate().string();
        named_cert.family = std::move(family);
        // A client that presents the certificate it already has is the same device: it keeps its entry and its UUID
        // (the per-client settings and the session history are keyed by it) and takes the name and family of the new pairing.
        // Before this, every re-pairing added an entry with the same certificate, which no client could tell apart.
        // 0.3-45b: the match is on the certificate fingerprint, not on the PEM text.
        // Two spellings of the same certificate (\r\n vs \n) used to slip past
        // the text comparison and add a second entry for one device.
        {
          std::unique_lock<std::shared_mutex> ul(client_state_mutex);
          named_cert_t *same_cert = nullptr;
          for (auto &existing : client_root.named_devices) {
            // Lazy backfill for entries written before 0.3-45b.
            if (existing.cert_sha256.empty()) {
              existing.cert = normalize_pem(existing.cert);
              existing.cert_sha256 = cert_sha256_hex(existing.cert);
            }
            if (!named_cert.cert_sha256.empty() &&
                existing.cert_sha256 == named_cert.cert_sha256) {
              same_cert = &existing;
              break;
            }
          }
          if (same_cert) {
            BOOST_LOG(info) << "Client paired again with its certificate; keeping its entry [client="sv << masked_client_id(same_cert->uuid)
                            << " fp="sv << named_cert.cert_sha256.substr(0, 16) << ']';
            same_cert->name = named_cert.name;
            same_cert->enabled = true;
            if (named_cert.family.family != client_family::family_e::unknown) {
              same_cert->family = std::move(named_cert.family);
            }
            uuid = same_cert->uuid;
          }
          else {
            client_root.named_devices.emplace_back(std::move(named_cert));
            uuid = client_root.named_devices.back().uuid;
          }
        }

        // 0.2-21: only the (cheap) snapshot is taken here; the disk write happens
        // after this block released the mutation lock.
        if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
          persist = build_state_tree(snapshot, true, nullptr);
        }
      }
      if (persist) {
        persist_state_async(std::move(snapshot));
      }
      return uuid;
    }

    // Rebuild the runtime TLS client-trust chain from client_root. The TLS
    // verify callback (verify_client_certificate) reads cert_chain on every new
    // handshake, so callers that change the trust list outside the pairing
    // handshake (import / enable-disable / unpair / erase) invoke this to make
    // the change effective immediately. Callers must not hold client_state_mutex
    // when calling; this helper takes it itself.
    void
    reload_authorized_clients() {
      // 0.2-21: build the next chain off to the side and publish it with one
      // atomic store. Serialised so two rebuilds never race each other, and the
      // chain a handshake is iterating is never touched.
      std::lock_guard build_lock { cert_chain_build_mutex };
      auto next = std::make_shared<crypto::cert_chain_t>();
      {
        std::shared_lock<std::shared_mutex> lock(client_state_mutex);
        for (const auto &client : client_root.named_devices) {
          if (client.enabled) {
            next->add(crypto::x509(client.cert));
          }
        }
      }
      cert_chain_snapshot.store(std::move(next));
    }

    void
    load_state() {
      start_sml_heartbeat();
      std::lock_guard mutation_lock { client_mutation_mutex };
      const auto state_path = state_file_path();
      pt::ptree tree;
      try {
        if (!fs::exists(state_path)) {
          BOOST_LOG(debug) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
          http::unique_id = uuid_util::uuid_t::generate().string();
          return;
        }
        std::ifstream state_file { state_path };
        if (!state_file.is_open()) {
          throw std::runtime_error("unable to open state file for reading");
        }
        pt::read_json(state_file, tree);
      }
      catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
        http::unique_id = uuid_util::uuid_t::generate().string();
        {
          std::unique_lock<std::shared_mutex> ul(client_state_mutex);
          client_root = client_t {};
        }
        reload_authorized_clients();
        save_state(false);
        return;
      }

      auto unique_id_p = tree.get_optional<std::string>("root.uniqueid");
      if (!unique_id_p) {
        http::unique_id = uuid_util::uuid_t::generate().string();
        return;
      }
      http::unique_id = std::move(*unique_id_p);

      bool coerced = false;
      for (const auto *key : { "named_devices", "sml_peers" }) {
        const std::string kind { state_file_list_kind(state_path.string(), key) };
        if (kind != "array") {
          BOOST_LOG(warning) << "state: "sv << key << " was "sv << kind << ", coerced to []";
          coerced = true;
        }
      }

      std::string local_device_name;
      {
        std::lock_guard lock { sml_pairing_mutex };
        sml_pairing.hash_hex = tree.get<std::string>("root.sml_pairing_hash", "");
        sml_pairing.salt_hex = tree.get<std::string>("root.sml_pairing_salt", "");
        sml_pairing.iter = tree.get<int>("root.sml_pairing_iter", 0);
        sml_pairing.verifier_hex = tree.get<std::string>("root.sml_pairing_verifier", "");
        sml_pairing.device_name = tree.get<std::string>("root.sml_device_name", "");
        local_device_name = sml_pairing.device_name;
        if (sml_pairing.verifier_hex.empty() && !sml_pairing.hash_hex.empty()) {
          // Old state file with only the unsalted SHA-256. It stays usable for
          // the transition window; the panel pushes a PBKDF2 verifier on its
          // first launch after upgrade, which clears the legacy hash.
          BOOST_LOG(info) << "SMLPair: legacy pairing hash loaded, awaiting PBKDF2 migration";
        }
      }
      {
        std::lock_guard lock { sml_peers_mutex };
        sml_peers.clear();
        if (state_node_is_array(tree, "root.sml_peers")) {
          for (auto &[_, node] : tree.get_child("root.sml_peers")) {
            sml_peer_t peer;
            peer.ip = node.get<std::string>("ip", "");
            peer.name = node.get<std::string>("name", "");
            peer.uuid = node.get<std::string>("uuid", "");
            peer.at = node.get<std::int64_t>("at", 0);
            // 0.3-45b F5-b: the entry must carry the peer's own device name. A
            // stored name equal to this machine's name is a leftover from an
            // older build; fall back to the ip the peer really came from.
            if (peer.name.empty() || peer.name == local_device_name) {
              peer.name = peer.ip;
            }
            if (!peer.ip.empty()) {
              sml_peers.push_back(std::move(peer));
            }
          }
        }
      }

      auto root = tree.get_child("root");
      client_t client;

      if (root.get_child_optional("devices")) {
        auto device_nodes = root.get_child("devices");
        for (auto &[_, device_node] : device_nodes) {
          if (device_node.count("certs")) {
            for (auto &[_, el] : device_node.get_child("certs")) {
              named_cert_t named_cert;
              named_cert.name = ""s;
              named_cert.cert = el.get_value<std::string>();
              named_cert.uuid = uuid_util::uuid_t::generate().string();
              client.named_devices.emplace_back(named_cert);
            }
          }
        }
      }

      if (state_node_is_array(tree, "root.named_devices")) {
        for (auto &[_, el] : tree.get_child("root.named_devices")) {
          named_cert_t named_cert;
          named_cert.name = el.get_child("name").get_value<std::string>();
          named_cert.cert = el.get_child("cert").get_value<std::string>();
          named_cert.uuid = el.get_child("uuid").get_value<std::string>();
          // 0.3-45b: the fingerprint is persisted; an older file has none and
          // gets one computed during the migration pass below.
          named_cert.cert_sha256 = el.get<std::string>("cert_sha256", "");
          named_cert.enabled = el.get<bool>("enabled", true);
          named_cert.last_session_ended = el.get<std::int64_t>("last_session_ended", 0);
          named_cert.family.family = client_family::family_from_string(el.get<std::string>("family", "unknown"));
          named_cert.family.version = el.get<std::string>("family_version", "");
          named_cert.family.os = el.get<std::string>("family_os", "");
          named_cert.family.source = el.get<std::string>("family_source", "");
          named_cert.family.last_seen = el.get<std::int64_t>("family_last_seen", 0);
          named_cert.family.rank = el.get<std::uint8_t>("family_rank", 0);
          client.named_devices.emplace_back(named_cert);
        }
      }

      // 0.3-45b: one-shot normalisation + fingerprint backfill + merge while
      // loading. Old state files can hold one certificate twice in two
      // spellings (\r\n vs \n); they collapse into one entry here. The earlier
      // entry keeps its uuid, so per-device settings and session history stay
      // attached; the later one only contributes its newest name/enabled/last
      // seen. Nothing is dropped that is a distinct certificate.
      bool migrated = false;
      {
        std::size_t backfilled = 0;
        std::size_t merged = 0;
        std::vector<named_cert_t> folded;
        folded.reserve(client.named_devices.size());
        std::unordered_map<std::string, std::size_t> by_fingerprint;
        std::ostringstream migration_log;
        for (auto &entry : client.named_devices) {
          const auto normalized = normalize_pem(entry.cert);
          if (normalized != entry.cert) {
            entry.cert = normalized;
          }
          if (entry.cert_sha256.empty()) {
            entry.cert_sha256 = cert_sha256_hex(entry.cert);
            if (!entry.cert_sha256.empty()) {
              backfilled += 1;
              migration_log << "SMLPair: backfilled cert_sha256 [name="sv << entry.name
                            << " fp="sv << entry.cert_sha256.substr(0, 16) << "]\n"sv;
            }
          }
          if (entry.cert_sha256.empty()) {
            folded.push_back(std::move(entry));
            continue;
          }
          const auto seen = by_fingerprint.find(entry.cert_sha256);
          if (seen == by_fingerprint.end()) {
            by_fingerprint.emplace(entry.cert_sha256, folded.size());
            folded.push_back(std::move(entry));
            continue;
          }
          auto &kept = folded[seen->second];
          merged += 1;
          kept.enabled = kept.enabled || entry.enabled;
          if (!entry.name.empty()) {
            kept.name = entry.name;
          }
          if (entry.family.last_seen > kept.family.last_seen) {
            kept.family = entry.family;
          }
          if (entry.last_session_ended > kept.last_session_ended) {
            kept.last_session_ended = entry.last_session_ended;
          }
          migration_log << "SMLPair: merged duplicate trust entry [fp="sv << entry.cert_sha256.substr(0, 16)
                        << " kept="sv << masked_client_id(kept.uuid)
                        << " dropped="sv << masked_client_id(entry.uuid) << "]\n"sv;
        }
        client.named_devices = std::move(folded);
        if (backfilled || merged) {
          migrated = true;
          migration_log << "SMLPair: cert fingerprint migration backfilled="sv << backfilled
                        << " merged="sv << merged
                        << " remaining="sv << client.named_devices.size() << '\n';
          // 0.3-45b: load_state runs before the log sink is ready on some
          // start-up paths, so the note is held and printed on the first
          // heartbeat tick — one line, never lost.
          note_cert_migration(migration_log.str());
        }
      }

      {
        std::unique_lock<std::shared_mutex> ul(client_state_mutex);
        client_root = std::move(client);
      }
      // 0.3-45b F5-a/F5-b: a peer row whose uuid is no longer in the trust list
      // is a leftover (unpair, a wiped/damaged file, or an old build). Drop it so
      // the peer list never outlives the certificate it describes.
      {
        std::lock_guard lock { sml_peers_mutex };
        const auto before = sml_peers.size();
        const auto &devices = client_root.named_devices;
        sml_peers.erase(
          std::remove_if(sml_peers.begin(), sml_peers.end(), [&](const sml_peer_t &peer) {
            return std::none_of(devices.begin(), devices.end(), [&](const named_cert_t &device) {
              return !peer.uuid.empty() && peer.uuid == device.uuid;
            });
          }),
          sml_peers.end());
        const auto dropped = before - sml_peers.size();
        if (dropped) {
          BOOST_LOG(info) << "state: dropped stale sml_peers entries="sv << dropped;
          coerced = true;
        }
      }
      reload_authorized_clients();
      // Persist the migration result once, synchronously: this runs during
      // startup, before any request can race it, and the file must not keep
      // carrying both spellings.
      if ((migrated || coerced) && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        pt::ptree snapshot;
        if (build_state_tree(snapshot, true, nullptr)) {
          write_state_tree(snapshot);
        }
      }
    }

    std::string
    client_uuid_for_cert(const X509 *cert) {
      if (!cert) {
        return {};
      }

      std::shared_lock<std::shared_mutex> cl(client_state_mutex);
      for (const auto &named_cert : client_root.named_devices) {
        if (named_cert.enabled && crypto::x509_matches_pem(cert, named_cert.cert)) {
          return named_cert.uuid;
        }
      }
      return {};
    }

    const char *
    verify_client_certificate(X509 *cert, bool close_verify_safe) {
      {
        std::shared_lock<std::shared_mutex> sl(client_state_mutex);
        // Relaxed certificate verification must never bypass an explicit denial.
        for (const auto &client : client_root.named_devices) {
          if (!client.enabled && crypto::x509_matches_pem(cert, client.cert)) {
            return "Client disabled";
          }
        }
      }
      // 0.2-21: read one published snapshot. The chain is never mutated in place,
      // so this cannot observe a half-rebuilt list.
      const auto chain = cert_chain_snapshot.load();
      if (!chain) {
        return "No certificate stores available";
      }
      if (!close_verify_safe) {
        return chain->verify_safe(cert);
      }
      return chain->verify(cert);
    }

    void
    pair_https(resp_https_t response, req_https_t request) {
      pair_impl<SunshineHTTPS>(std::move(response), std::move(request));
    }

    void
    pair_http(resp_http_t response, req_http_t request) {
      pair_impl<web::HTTP>(std::move(response), std::move(request));
    }

    /**
     * @brief 0.3-45: stores the PBKDF2 verifier pushed by the local panel.
     *
     * The panel derives verifier = PBKDF2-HMAC-SHA256(password, salt, iter,
     * 32) and sends only salt/iter/verifier — never the plaintext password.
     * A valid verifier replaces any legacy unsalted hash, which is deleted
     * from memory and from the state file on the next save.
     * @return false when the material is malformed or the state cannot be saved.
     */
    bool
    set_sml_pairing_verifier(const std::string &salt_hex, int iter, const std::string &verifier_hex, const std::string &device_name) {
      std::vector<std::uint8_t> salt, verifier;
      if (salt_hex.size() != sml_pairing_salt_bytes * 2 ||
          !sml_from_hex(salt_hex, salt) || salt.size() != sml_pairing_salt_bytes) {
        return false;
      }
      if (iter < sml_pairing_pbkdf2_iter || iter > sml_pairing_pbkdf2_max_iter) {
        return false;
      }
      if (verifier_hex.size() != sml_pairing_verifier_bytes * 2 ||
          !sml_from_hex(verifier_hex, verifier) || verifier.size() != sml_pairing_verifier_bytes) {
        return false;
      }
      {
        std::lock_guard lock { sml_pairing_mutex };
        sml_pairing.salt_hex = salt_hex;
        sml_pairing.iter = iter;
        sml_pairing.verifier_hex = verifier_hex;
        // Migration complete: the legacy unsalted hash must not survive.
        sml_pairing.hash_hex.clear();
        sml_pairing.device_name = device_name.substr(0, 64);
      }
      if (config::sunshine.flags[config::flag::FRESH_STATE]) {
        return true;
      }
      return save_state();
    }

    bool
    has_pairing_verifier() {
      std::lock_guard lock { sml_pairing_mutex };
      return !sml_pairing.verifier_hex.empty();
    }

    // Pure password verification against the stored credential, with no
    // failure counting. Used by the pairing-secret change gate (B2); the
    // network pair/import paths use check_pairing_password() which shares the
    // same limiter bucket.
    bool
    verify_pairing_password_now(const std::string &password) {
      std::string salt_hex, verifier_hex, legacy_hash;
      int iter = 0;
      {
        std::lock_guard lock { sml_pairing_mutex };
        salt_hex = sml_pairing.salt_hex;
        iter = sml_pairing.iter;
        verifier_hex = sml_pairing.verifier_hex;
        legacy_hash = sml_pairing.hash_hex;
      }
      if (!verifier_hex.empty()) {
        std::vector<std::uint8_t> salt, stored;
        if (!sml_from_hex(salt_hex, salt) || !sml_from_hex(verifier_hex, stored)) {
          return false;
        }
        const auto derived = sml_pbkdf2(password, salt, iter, sml_pairing_verifier_bytes);
        return !derived.empty() && sml_constant_time_equal(derived, stored);
      }
      if (!legacy_hash.empty()) {
        // Migration bridge: legacy unsalted SHA-256 comparison.
        const auto digest = crypto::hash(password);
        const auto digest_hex = sml_to_hex(digest);
        return digest_hex.size() == legacy_hash.size() &&
               CRYPTO_memcmp(digest_hex.data(), legacy_hash.data(), legacy_hash.size()) == 0;
      }
      // No credential configured yet (bootstrap): the caller is allowed to set
      // the first verifier without a current password.
      return true;
    }

    pair_password_check_t
    check_pairing_password(const std::string &password, const std::string &peer_key) {
      const auto now = std::chrono::steady_clock::now();

      // 1) Locked bucket? Same limiter instance and rules as POST /sml/pair.
      {
        std::lock_guard lock { sml_pair_limit_mutex };
        const auto entry = sml_pair_limit.find(peer_key);
        if (entry != sml_pair_limit.end() && entry->second.locked_until > now) {
          pair_password_check_t result;
          result.result = pair_password_result_e::locked;
          result.retry_after = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(entry->second.locked_until - now).count()) + 1;
          return result;
        }
      }

      std::string salt_hex, verifier_hex, legacy_hash;
      int iter = 0;
      {
        std::lock_guard lock { sml_pairing_mutex };
        salt_hex = sml_pairing.salt_hex;
        iter = sml_pairing.iter;
        verifier_hex = sml_pairing.verifier_hex;
        legacy_hash = sml_pairing.hash_hex;
      }

      if (verifier_hex.empty() && legacy_hash.empty()) {
        return { pair_password_result_e::no_secret, 0 };
      }

      bool ok = false;
      if (!verifier_hex.empty()) {
        std::vector<std::uint8_t> salt, stored;
        if (sml_from_hex(salt_hex, salt) && sml_from_hex(verifier_hex, stored)) {
          const auto derived = sml_pbkdf2(password, salt, iter, sml_pairing_verifier_bytes);
          ok = !derived.empty() && sml_constant_time_equal(derived, stored);
        }
      }
      else {
        const auto digest_hex = sml_to_hex(crypto::hash(password));
        ok = digest_hex.size() == legacy_hash.size() &&
             CRYPTO_memcmp(digest_hex.data(), legacy_hash.data(), legacy_hash.size()) == 0;
      }

      if (ok) {
        return { pair_password_result_e::ok, 0 };
      }

      // 2) Wrong password: record against the shared per-peer bucket, five
      //    failures lock for 60 s — identical semantics to /sml/pair.
      {
        std::lock_guard lock { sml_pair_limit_mutex };
        auto &entry = sml_pair_limit[peer_key];
        if (entry.locked_until <= now) {
          ++entry.failures;
          if (entry.failures >= 5) {
            entry.failures = 0;
            entry.locked_until = now + std::chrono::seconds(60);
            BOOST_LOG(warning) << "SMLPair: five wrong passwords from ["sv << peer_key << "], locked for 60s"sv;
          }
        }
      }
      return { pair_password_result_e::bad_password, 0 };
    }

    void
    clear_pairing_password_failures(const std::string &peer_key) {
      std::lock_guard lock { sml_pair_limit_mutex };
      sml_pair_limit.erase(peer_key);
    }

    /**
     * @brief 0.2-20: this machine's own client certificate (public PEM).
     *
     * Same source as GET /sml/client-cert: the file named by
     * config::nvhttp.sml_client_cert, written once by --gen-identity. Only the
     * public certificate is queued; the private key is never read here.
     */
    std::string
    read_local_client_cert_pem() {
      const std::string &cert_path = config::nvhttp.sml_client_cert;
      if (cert_path.empty()) {
        return {};
      }
      std::ifstream in(cert_path, std::ios::binary);
      if (!in) {
        BOOST_LOG(warning) << "SMLPair: local client certificate not readable: "sv << cert_path;
        return {};
      }
      std::string pem((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (pem.find("BEGIN CERTIFICATE") == std::string::npos) {
        BOOST_LOG(warning) << "SMLPair: local client certificate is not a PEM certificate: "sv << cert_path;
        return {};
      }
      return pem;
    }

    /**
     * @brief Certificate exchange between two SunMoonLink machines.
     *
     * Reached without a paired certificate (the HTTP server admits exactly
     * POST /sml/pair for that reason), so the password carried in the body is
     * the only authentication here. The peer address always comes from the
     * socket, never from the body.
     */
    void
    sml_pair_https(resp_https_t response, req_https_t request) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      const auto peer_key = net::addr_to_normalized_string(request->remote_endpoint().address());
      const auto now = std::chrono::steady_clock::now();
      // 0.2-21: three marks per request, so a slow pair can be attributed to the
      // lock queue, the disk write or the TLS/JSON work without a debugger.
      BOOST_LOG(info) << "SMLPair: enter ["sv << peer_key << ']';

      int retry_after = 0;
      {
        std::lock_guard lock { sml_pair_limit_mutex };
        const auto entry = sml_pair_limit.find(peer_key);
        if (entry != sml_pair_limit.end() && entry->second.locked_until > now) {
          retry_after = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(entry->second.locked_until - now).count()) + 1;
        }
      }
      if (retry_after > 0) {
        BOOST_LOG(warning) << "SMLPair: refused ["sv << peer_key << "], locked for another "sv << retry_after << 's';
        nlohmann::json out;
        out["error"] = "locked";
        out["retry_after"] = retry_after;
        response->write(web::StatusCode::too_many_requests, out.dump(), json_headers);
        response->close_connection_after_response = true;
        return;
      }

      // 0.2-20 rework: reserve this peer for the duration of the attempt. A
      // second request that arrives while the first is still working (or within
      // the settle window right after it) is answered 429 with a code the panel
      // can show, so rapid clicking cannot queue up repeated pair work.
      {
        std::lock_guard lock { sml_pair_busy_mutex };
        const auto entry = sml_pair_busy.find(peer_key);
        if (entry != sml_pair_busy.end() && entry->second > now) {
          const auto left = std::chrono::duration_cast<std::chrono::seconds>(entry->second - now).count() + 1;
          BOOST_LOG(warning) << "SMLPair: a request from ["sv << peer_key << "] is still settling, refused for "sv << left << 's';
          nlohmann::json out;
          out["error"] = "pair_busy";
          out["retry_after"] = static_cast<int>(left);
          response->write(web::StatusCode::too_many_requests, out.dump(), json_headers);
          response->close_connection_after_response = true;
          return;
        }
        sml_pair_busy[peer_key] = now + sml_pair_settle;
        // Keep this map from growing with peers that never come back.
        if (sml_pair_busy.size() > 64) {
          for (auto it = sml_pair_busy.begin(); it != sml_pair_busy.end();) {
            if (it->second < now) it = sml_pair_busy.erase(it);
            else ++it;
          }
        }
      }
      // Any early return between here and the success path hands the peer back
      // at once, so a wrong password or a bad body can be retried immediately.
      struct busy_release_t {
        std::string peer;
        bool armed { true };
        ~busy_release_t() {
          if (!armed) return;
          std::lock_guard lock { sml_pair_busy_mutex };
          const auto it = sml_pair_busy.find(peer);
          if (it != sml_pair_busy.end()) it->second = std::chrono::steady_clock::time_point {};
        }
      } busy_release { peer_key };

      std::string password, cert_pem, peer_name;
      try {
        std::stringstream body;
        body << request->content.rdbuf();
        const auto input = nlohmann::json::parse(body.str());
        if (!input.is_object()) {
          throw std::invalid_argument("body must be an object");
        }
        const auto password_it = input.find("password");
        if (password_it == input.end() || !password_it->is_string()) {
          throw std::invalid_argument("password must be a string");
        }
        password = password_it->get<std::string>();
        if (password.size() > 64) {
          throw std::invalid_argument("password must be at most 64 bytes");
        }
        const auto cert_it = input.find("cert");
        if (cert_it == input.end() || !cert_it->is_string()) {
          throw std::invalid_argument("cert must be a PEM certificate string");
        }
        cert_pem = cert_it->get<std::string>();
        constexpr std::size_t max_cert_size { 16 * 1024 };
        if (cert_pem.size() > max_cert_size) {
          throw std::invalid_argument("cert must be at most 16 KB");
        }
        if (cert_pem.find("BEGIN CERTIFICATE") == std::string::npos) {
          throw std::invalid_argument("cert is not a PEM certificate");
        }
        // A private key must never be accepted, even inside a valid-looking PEM.
        if (cert_pem.find("PRIVATE KEY") != std::string::npos) {
          throw std::invalid_argument("private keys are not accepted");
        }
        const auto name_it = input.find("name");
        if (name_it != input.end() && name_it->is_string()) {
          peer_name = name_it->get<std::string>().substr(0, 64);
        }
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "SMLPair: bad request from ["sv << peer_key << "]: "sv << e.what();
        response->write(web::StatusCode::bad_request, R"({"error":"bad_request"})", json_headers);
        response->close_connection_after_response = true;
        return;
      }

      std::string device_name;
      {
        std::lock_guard lock { sml_pairing_mutex };
        device_name = sml_pairing.device_name;
      }

      // 0.3-45: shared PBKDF2 verification + shared per-peer limiter bucket with
      // POST /api/clients/import. Five wrong passwords lock for 60 s.
      const auto check = check_pairing_password(password, peer_key);
      if (check.result == pair_password_result_e::locked) {
        nlohmann::json out;
        out["error"] = "locked";
        out["retry_after"] = check.retry_after;
        response->write(web::StatusCode::too_many_requests, out.dump(), json_headers);
        response->close_connection_after_response = true;
        return;
      }
      if (check.result == pair_password_result_e::no_secret) {
        BOOST_LOG(warning) << "SMLPair: no pairing password configured yet, refused ["sv << peer_key << ']';
        response->write(web::StatusCode::unauthorized, R"({"error":"no_secret"})", json_headers);
        response->close_connection_after_response = true;
        return;
      }
      if (check.result == pair_password_result_e::bad_password) {
        BOOST_LOG(warning) << "SMLPair: wrong password from ["sv << peer_key << ']';
        response->write(web::StatusCode::unauthorized, R"({"error":"bad_password"})", json_headers);
        response->close_connection_after_response = true;
        return;
      }

      try {
        auto parsed = crypto::x509(cert_pem);
        if (!parsed) {
          throw std::runtime_error("cert is not a PEM certificate");
        }
        auto canonical_cert = crypto::pem(parsed);
        const std::string client_name = peer_name.empty() ? std::string { "SunMoonLink" } : peer_name;
        // 0.3-45b F5-b: the peer row must carry the peer's own reported device
        // name. If the peer reported nothing, or echoed this machine's name back
        // (old build behaviour), the row falls back to the peer's ip.
        const std::string peer_entry_name = (peer_name.empty() || peer_name == device_name) ? peer_key : client_name;
        sml_pair_trace_start = now;
        const auto uuid = add_authorized_client(client_name, std::move(canonical_cert), client_family::record_t {});
        sml_pair_trace_start.reset();
        // Same hot update as import/unpair: the next handshake sees the new cert.
        reload_authorized_clients();
        {
          std::lock_guard lock { sml_pair_limit_mutex };
          sml_pair_limit.erase(peer_key);
        }
        {
          std::lock_guard lock { sml_peers_mutex };
          const auto at = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
          bool merged = false;
          for (auto &peer : sml_peers) {
            if (peer.ip == peer_key) {
              peer.name = peer_entry_name;
              peer.uuid = uuid;
              peer.at = at;
              merged = true;
              break;
            }
          }
          if (!merged) {
            sml_peers.push_back({ peer_key, peer_entry_name, uuid, at });
            constexpr std::size_t max_peers { 64 };
            if (sml_peers.size() > max_peers) {
              sml_peers.erase(sml_peers.begin());
            }
          }
        }
        // 0.3-45b F5-b: the peer row is written after the trust entry, so the
        // snapshot taken inside add_authorized_client no longer has it. Submit a
        // fresh one (the coalescing writer keeps only the latest pending tree,
        // so this replaces the older snapshot instead of racing it).
        if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
          pt::ptree peer_snapshot;
          bool built = false;
          {
            std::lock_guard mutation_lock { client_mutation_mutex };
            built = build_state_tree(peer_snapshot, true, nullptr);
          }
          if (built) {
            persist_state_async(std::move(peer_snapshot));
          }
        }
        // 0.2-21: add_authorized_client already queued the flush; this second
        // full write doubled the disk work on every pair.
        nlohmann::json out;
        out["cert"] = conf_intern.servercert;
        // 0.2-20: the peer must trust this machine's client certificate, not its
        // server certificate. `cert` stays for older clients that read it.
        const auto local_client_cert = read_local_client_cert_pem();
        if (!local_client_cert.empty()) {
          out["client_cert"] = local_client_cert;
        }
        out["uuid"] = uuid;
        out["name"] = device_name.empty() ? std::string { "SunMoonLink" } : device_name;
        response->write(web::StatusCode::ok, out.dump(), json_headers);
        // The pair went through: keep the settle window so an impatient second
        // and third click answer 429 instead of repeating this work.
        busy_release.armed = false;
        confighttp::devices_events::publish_devices_changed();
        BOOST_LOG(info) << "SMLPair: done t="sv
                        << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - now).count() << "ms ["sv << peer_key
                        << "] accepted name="sv << client_name << " uuid="sv << masked_client_id(uuid);
      }
      catch (const std::exception &e) {
        BOOST_LOG(warning) << "SMLPair: could not store the certificate from ["sv << peer_key << "]: "sv << e.what();
        response->write(web::StatusCode::internal_server_error, R"({"error":"store_failed"})", json_headers);
        response->close_connection_after_response = true;
      }
    }

    /**
     * @brief 0.2-20: symmetric delete. The caller presents its own client
     *        certificate; the record is found by that certificate (the TLS
     *        layer resolves it to the entry's UUID by a byte-exact PEM match),
     *        then both the trust-list entry and its peer record are removed.
     *
     * Reached with any client certificate on purpose: when the peer has
     * already deleted this machine first, the certificate no longer verifies,
     * and the answer must still be a real 403 rather than a handshake failure.
     * Nothing is removed unless the presented certificate is in the list.
     */
    void
    sml_unpair_https(resp_https_t response, req_https_t request) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      const auto peer_key = net::addr_to_normalized_string(request->remote_endpoint().address());
      const auto now = std::chrono::steady_clock::now();

      int retry_after = 0;
      {
        std::lock_guard lock { sml_pair_limit_mutex };
        const auto entry = sml_pair_limit.find(peer_key);
        if (entry != sml_pair_limit.end() && entry->second.locked_until > now) {
          retry_after = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(entry->second.locked_until - now).count()) + 1;
        }
      }
      if (retry_after > 0) {
        nlohmann::json out;
        out["error"] = "locked";
        out["retry_after"] = retry_after;
        response->write(web::StatusCode::too_many_requests, out.dump(), json_headers);
        response->close_connection_after_response = true;
        return;
      }

      // The TLS identity is the UUID of the record whose certificate matched
      // this connection's peer certificate byte for byte (see
      // client_uuid_for_cert). Empty means this certificate is not in the list.
      const std::string caller = request->client_uuid;
      if (caller.empty()) {
        BOOST_LOG(info) << "SMLUnpair: no trust-list entry for the presented certificate from ["sv << peer_key
                        << "] unpair: named_devices_removed=0 peers_removed=0";
        response->write(web::StatusCode::forbidden, R"({"error":"not_found"})", json_headers);
        response->close_connection_after_response = true;
        return;
      }

      std::string removed_name;
      bool removed = false;
      std::size_t peers_removed = 0;
      pt::ptree snapshot;
      bool persist = false;
      {
        std::lock_guard mutation_lock { client_mutation_mutex };
        {
          std::unique_lock<std::shared_mutex> ul(client_state_mutex);
          const auto it = std::find_if(client_root.named_devices.begin(), client_root.named_devices.end(), [&](const named_cert_t &client) {
            return client.uuid == caller;
          });
          if (it != client_root.named_devices.end()) {
            removed_name = it->name;
            client_root.named_devices.erase(it);
            removed = true;
          }
        }
        // 0.3-45b: the peer record goes away in the same critical section, and
        // before the snapshot is built. It used to be erased after
        // build_state_tree(), so the flush still carried the peer even though
        // the response said "removed" — the file and the answer disagreed.
        // Matching is by uuid (the entry this pairing created) or, for a peer
        // record without uuid, by the address that just paired.
        if (removed) {
          std::lock_guard lock { sml_peers_mutex };
          const auto first_dropped = std::remove_if(sml_peers.begin(), sml_peers.end(), [&](const sml_peer_t &peer) {
            const bool same_uuid = !peer.uuid.empty() && peer.uuid == caller;
            const bool same_ip = peer.ip == peer_key;
            return same_uuid || same_ip;
          });
          peers_removed = static_cast<std::size_t>(std::distance(first_dropped, sml_peers.end()));
          sml_peers.erase(first_dropped, sml_peers.end());
        }
        // 0.2-21: memory changes under the lock, the flush leaves it.
        if (removed && !config::sunshine.flags[config::flag::FRESH_STATE]) {
          persist = build_state_tree(snapshot, true, nullptr);
        }
      }

      if (!removed) {
        // 0.3-45b: honest answer — nothing was deleted, so say so instead of
        // returning a "removed" body for an entry that is not there.
        BOOST_LOG(info) << "SMLUnpair: nothing removed [peer="sv << peer_key
                        << " uuid="sv << (caller.empty() ? "-"sv : caller)
                        << " named_devices_removed=0 peers_removed="sv << peers_removed << ']';
        {
          std::lock_guard lock { sml_pair_limit_mutex };
          sml_pair_limit.erase(peer_key);
        }
        response->write(web::StatusCode::forbidden, R"({"error":"not_found"})", json_headers);
        response->close_connection_after_response = true;
        return;
      }

      // The caller no longer authenticates anywhere else: rebuild the chain now.
      reload_authorized_clients();

      {
        std::lock_guard lock { sml_pair_limit_mutex };
        sml_pair_limit.erase(peer_key);
      }
      if (persist) {
        persist_state_async(std::move(snapshot));
      }

      nlohmann::json out;
      out["status"] = true;
      out["removed"] = removed_name;
      response->write(web::StatusCode::ok, out.dump(), json_headers);
      // 0.2-20: one entry left the trust list. Same fact-only push as pairing;
      // this runs after the state flush is queued, so it adds no disk time to
      // the request.
      confighttp::devices_events::publish_devices_changed();
      BOOST_LOG(info) << "SMLUnpair: removed ["sv << peer_key << "] name="sv << removed_name
                      << " uuid="sv << masked_client_id(caller)
                      << " t="sv << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - now).count() << "ms";
      // 0.3-45b: one line that can be compared against the file directly.
      BOOST_LOG(info) << "unpair: uuid="sv << caller
                      << " named_devices_removed=1 peers_removed="sv << peers_removed;
    }

    /**
     * @brief 0.2-27: authoritative peer verdict for the deleted-party UI.
     *
     * GET /sml/peercheck on 47984. The route is admitted through
     * allow_unpaired (same precondition as /sml/unpair) so a certificate that
     * was deleted from named_devices still reaches this handler: the TLS gate
     * would otherwise refuse it before routing and the client could only see a
     * handshake-level failure. Identity comes from request->client_uuid,
     * injected by the same identify callback (client_uuid_for_cert) that every
     * paired route uses — no second certificate-verification stack is built.
     *
     * - presented cert matches an enabled trust-list entry -> 200 JSON
     *   {"status":true,"name":...,"enabled":true}
     * - no cert / cert deleted or disabled / uuid vanished between handshake
     *   and handler -> explicit HTTP 403 with XML <status>403</status>; this
     *   branch must never fall through to a generic 500 or a timeout path.
     */
    void
    sml_peercheck_https(resp_https_t response, req_https_t request) {
      const web::CaseInsensitiveMultimap json_headers {
        { "Content-Type", "application/json" },
        { "Cache-Control", "no-store" },
      };
      const web::CaseInsensitiveMultimap xml_headers {
        { "Content-Type", "application/xml" },
        { "Cache-Control", "no-store" },
      };
      const auto peer_key = net::addr_to_normalized_string(request->remote_endpoint().address());

      // Explicit 403 XML for every authentication failure shape: missing
      // client certificate, certificate not in the list (already deleted),
      // or a disabled entry (identify only returns enabled matches).
      auto write_forbidden = [&](const char *reason) {
        BOOST_LOG(warning) << "SMLPeerCheck: 403 ["sv << peer_key << "] "sv << reason;
        pt::ptree tree;
        tree.put("root.status", 403);
        tree.put("root.status_message", "The client certificate is not in the trust list.");
        std::ostringstream data;
        pt::write_xml(data, tree);
        response->write(web::StatusCode::forbidden, data.str(), xml_headers);
        response->close_connection_after_response = true;
      };

      const std::string caller = request->client_uuid;
      if (caller.empty()) {
        write_forbidden("no trusted certificate presented");
        return;
      }

      std::string peer_name;
      {
        std::shared_lock<std::shared_mutex> sl(client_state_mutex);
        const auto it = std::find_if(client_root.named_devices.begin(), client_root.named_devices.end(), [&](const named_cert_t &client) {
          return client.uuid == caller;
        });
        if (it != client_root.named_devices.end()) {
          peer_name = it->name;
        }
      }
      if (peer_name.empty()) {
        // The certificate matched at handshake but the entry was removed
        // before the handler ran; answer 403 instead of a generic 500.
        write_forbidden("uuid no longer in trust list");
        return;
      }

      nlohmann::json out;
      out["status"] = true;
      out["name"] = peer_name;
      out["enabled"] = true;
      response->write(web::StatusCode::ok, out.dump(), json_headers);
      BOOST_LOG(info) << "SMLPeerCheck: 200 ["sv << peer_key << "] name="sv << peer_name
                      << " uuid="sv << masked_client_id(caller);
    }

    /**
     * @brief JSON array of peers that paired into this machine, for the local
     *        panel to create missing device cards. Never exposed off-machine.
     */
    std::string
    sml_peers_json() {
      nlohmann::json out = nlohmann::json::array();
      std::lock_guard lock { sml_peers_mutex };
      for (const auto &peer : sml_peers) {
        out.push_back({ { "ip", peer.ip }, { "name", peer.name }, { "uuid", peer.uuid }, { "at", peer.at } });
      }
      return out.dump();
    }

    void
    forget_sml_peer(const std::string &name, const std::string &ip) {
      if (name.empty() && ip.empty()) {
        return;
      }
      std::size_t dropped = 0;
      {
        std::lock_guard lock { sml_peers_mutex };
        const auto before = sml_peers.size();
        sml_peers.erase(
          std::remove_if(sml_peers.begin(), sml_peers.end(), [&](const sml_peer_t &peer) {
            return (!name.empty() && peer.name == name) || (!ip.empty() && peer.ip == ip);
          }),
          sml_peers.end());
        dropped = before - sml_peers.size();
      }
      if (dropped && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        pt::ptree snapshot;
        if (build_state_tree(snapshot, true, nullptr)) {
          persist_state_async(std::move(snapshot));
        }
      }
      if (dropped) {
        BOOST_LOG(info) << "SMLPeer: forgot "sv << dropped << " pairing record(s) for a removed device [name="sv
                        << name.c_str() << ']';
      }
    }

  }  // namespace pairing

  void
  remove_session(const pair_session_t &sess) {
    const auto unique_id = sess.client.uniqueID;
    map_id_sess.erase(unique_id);
    pairing_pending::remove(unique_id);
  }

  void
  fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    remove_session(sess);
  }

  bool
  getservercert_checked(pair_session_t &sess, pt::ptree &tree, const std::string &pin, const std::string &client_name) {
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return false;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return false;
    }

    std::string_view salt_view { sess.async_insert_pin.salt.data(), 32 };

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.pairname", client_name);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
    return true;
  }

  void
  getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin, const std::string &client_name) {
    (void) getservercert_checked(sess, tree, pin, client_name);
  }

  void
  clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }

    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    cipher.decrypt(challenge, decrypted);

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);
    auto serverchallenge = crypto::rand(16);
    if (serversecret.size() != 16 || serverchallenge.size() != 16) {
      fail_pair(sess, tree, "Failed to generate pairing challenge");
      return;
    }

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({ (char *) decrypted.data(), decrypted.size() });

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    cipher.encrypt(plaintext, encrypted);

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void
  serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    cipher.decrypt(encrypted_response, decrypted);

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void
  clientpairingsecret(pair_session_t &sess, pt::ptree &tree, const std::string &client_pairing_secret) {
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret { client_pairing_secret.data(), 16 };
    std::string_view sign { client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size() };

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    if (same_hash && verify) {
      tree.put("root.paired", 1);

      // 0.2-21: this used to append the certificate into the live chain while a
      // handshake could be walking it. Rebuild the snapshot instead, after the
      // client is in the list.
      client.family_observation.now = client_family::unix_now();
      auto family = client_family::merge({}, client.family_observation);
      pairing::add_authorized_client(client.name, std::move(client.cert), std::move(family));
      pairing::reload_authorized_clients();
    }
    else {
      tree.put("root.paired", 0);
    }
    remove_session(sess);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void
  clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> & /*add_cert*/, pt::ptree &tree, const std::string &client_pairing_secret) {
    clientpairingsecret(sess, tree, client_pairing_secret);
  }

  bool
  pin(std::string pin, std::string name) {
    return pin_for_pending_request({}, std::move(pin), std::move(name));
  }

  bool
  pin_for_pending_request(const std::string &request_id, std::string pin, std::string name) {
    if (pin.size() != 4) {
      BOOST_LOG(warning) << "Cannot apply PIN: expected 4 digits, got " << pin.size();
      return false;
    }
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
      BOOST_LOG(warning) << "Cannot apply PIN: non-numeric value";
      return false;
    }

    std::lock_guard<std::mutex> map_lock(map_id_sess_mutex);
    auto pending = pairing_pending::take(request_id);
    if (!pending) {
      BOOST_LOG(warning) << "Cannot apply PIN because the pending pairing session is no longer available";
      return false;
    }

    const auto session = map_id_sess.find(pending->unique_id);
    if (session == std::end(map_id_sess)) {
      pairing_pending::send_xml(pending->response, 400, "Pairing session is no longer available");
      return false;
    }

    pt::ptree tree;
    session->second.client.name = name;
    if (!getservercert_checked(session->second, tree, pin, name)) {
      std::ostringstream data;
      pt::write_xml(data, tree);
      pairing_pending::write_xml(pending->response, data.str());
      return false;
    }

    std::ostringstream data;
    pt::write_xml(data, tree);
    pairing_pending::write_xml(pending->response, data.str());
    BOOST_LOG(info) << "Pairing PIN accepted for pending request: id="
                    << pairing_pending::mask_for_log(pending->request_id);
    return true;
  }

  bool
  reject_pending_pair_request(const std::string &request_id) {
    return pairing_pending::reject(request_id);
  }

  pending_pair_snapshot_t
  get_pending_pair_requests() {
    return pairing_pending::snapshot();
  }

  bool
  wait_for_pending_pair_change(std::uint64_t generation, std::chrono::milliseconds timeout) {
    return pairing_pending::wait(generation, timeout);
  }

#ifdef SUNSHINE_TESTS
  void
  set_pending_pair_timeout_for_test(std::chrono::milliseconds timeout) {
    pairing_pending::set_timeout_for_test(timeout);
  }

  void
  reset_pairing_sessions_for_test() {
    std::lock_guard<std::mutex> map_lock(map_id_sess_mutex);
    map_id_sess.clear();
    pairing_pending::reset_for_test();
    {
      std::lock_guard lock { pair_rate_limit.mutex };
      pair_rate_limit.attempts.clear();
    }
    tray_state::clear_pairing_required();
  }

  void
  add_paired_client_for_test(const std::string &name, std::string cert, client_family::record_t family) {
    pairing::add_authorized_client(name, std::move(cert), std::move(family));
  }
#endif

  nlohmann::json
  get_all_clients() {
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    std::shared_lock<std::shared_mutex> cl(client_state_mutex);
    for (auto &named_cert : client_root.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      named_cert_node["lastSessionEnded"] = named_cert.last_session_ended;
      named_cert_node.update(client_family::record_json(named_cert.family));
      named_cert_nodes.push_back(named_cert_node);
    }
    return named_cert_nodes;
  }
  client_family::record_t
  observe_client_family(std::string_view client_uuid, const client_family::observation_t &observation) {
    client_family::record_t result;
    if (client_uuid.empty()) {
      return result;
    }

    bool changed = false;
    pt::ptree snapshot;
    bool persist = false;
    {
      std::lock_guard mutation_lock { client_mutation_mutex };
      {
        std::unique_lock<std::shared_mutex> ul(client_state_mutex);
        for (auto &named_cert : client_root.named_devices) {
          if (named_cert.uuid != client_uuid) {
            continue;
          }
          const auto previous = named_cert.family;
          named_cert.family = client_family::merge(previous, observation);
          result = named_cert.family;
          changed = result.family != previous.family ||
                    result.version != previous.version ||
                    result.os != previous.os ||
                    result.source != previous.source ||
                    result.last_seen != previous.last_seen;
          break;
        }
      }
      if (changed && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        persist = build_state_tree(snapshot, true, nullptr);
      }
    }
    // 0.2-21: family detection fires on nearly every connection; its flush must
    // not hold the lock that pairing waits on.
    if (persist) {
      persist_state_async(std::move(snapshot));
    }

    if (changed && result.family != client_family::family_e::unknown) {
      BOOST_LOG(info) << "Client family: "sv << client_family::to_string(result.family)
                      << " [os="sv << (result.os.empty() ? "unknown"sv : std::string_view { result.os })
                      << ", version="sv << (result.version.empty() ? "unknown"sv : std::string_view { result.version })
                      << ", evidence="sv << result.source
                      << ", client="sv << masked_client_id(client_uuid) << ']';
    }
    return result;
  }

  std::optional<paired_client_t>
  find_paired_client(std::string_view client_uuid) {
    if (client_uuid.empty()) {
      return std::nullopt;
    }
    std::shared_lock<std::shared_mutex> cl(client_state_mutex);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == client_uuid) {
        return paired_client_t { named_cert.name, named_cert.family };
      }
    }
    return std::nullopt;
  }

  std::string
  get_pair_name() {
    std::lock_guard<std::mutex> map_lock(map_id_sess_mutex);
    return last_pair_name;
  }

  void
  erase_all_clients() {
    // 0.2-21: the request thread only touches memory here; the flush is queued
    // and happens on the writer thread, outside every client lock.
    pt::ptree snapshot;
    bool persist = false;
    {
      std::lock_guard mutation_lock { client_mutation_mutex };
      {
        std::unique_lock<std::shared_mutex> ul(client_state_mutex);
        client_root = client_t {};
      }
      if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
        persist = build_state_tree(snapshot, false, nullptr);
      }
    }
    pairing::reload_authorized_clients();
    if (persist) {
      persist_state_async(std::move(snapshot));
    }
  }

  int
  unpair_client(std::string uuid) {
    bool removed = false;
    pt::ptree snapshot;
    bool persist = false;
    {
      std::lock_guard mutation_lock { client_mutation_mutex };
      {
        std::unique_lock<std::shared_mutex> ul(client_state_mutex);
        auto &devices = client_root.named_devices;
        for (auto it = devices.begin(); it != devices.end();) {
          if (it->uuid == uuid) {
            it = devices.erase(it);
            removed = true;
          }
          else {
            ++it;
          }
        }
      }

      if (removed && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        persist = build_state_tree(snapshot, true, nullptr);
      }
    }

    // Rebuild the TLS chain from the updated in-memory list. The pending flush
    // carries the same content, so a full state-file re-read is unnecessary.
    pairing::reload_authorized_clients();
    if (persist) {
      persist_state_async(std::move(snapshot));
    }
    return removed;
  }

  bool
  is_client_enabled(const std::string &uuid) {
    std::shared_lock lock { client_state_mutex };
    return std::any_of(client_root.named_devices.begin(), client_root.named_devices.end(), [&](const auto &client) {
      return client.uuid == uuid && client.enabled;
    });
  }

  bool
  set_client_enabled(const std::string &uuid, bool enabled) {
    // A permission change stays synchronous: an enable that never reached the
    // disk must not survive a crash. Only the slow part moved — the tree is built
    // under the lock, the write happens after both locks are released.
    pt::ptree snapshot;
    bool written = false;
    {
      std::lock_guard mutation_lock { client_mutation_mutex };
      std::unique_lock lock { client_state_mutex };
      auto found = std::find_if(client_root.named_devices.begin(), client_root.named_devices.end(), [&](const auto &client) {
        return client.uuid == uuid;
      });
      if (found == client_root.named_devices.end()) return false;
      const bool previous = found->enabled;
      found->enabled = enabled;
      if (!config::sunshine.flags[config::flag::FRESH_STATE] && !build_state_tree(snapshot, true, &client_root)) {
        found->enabled = previous;
        return false;
      }
    }
    if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
      written = write_state_tree(snapshot);
      if (!written) {
        std::lock_guard mutation_lock { client_mutation_mutex };
        std::unique_lock lock { client_state_mutex };
        for (auto &client : client_root.named_devices) {
          if (client.uuid == uuid) {
            client.enabled = !enabled;
            break;
          }
        }
        return false;
      }
    }
    // The lock above is released before rebuilding; reload_authorized_clients()
    // takes client_state_mutex itself.
    pairing::reload_authorized_clients();
    return true;
  }

  bool
  rename_client(const std::string &uuid, const std::string &new_name) {
    bool renamed = false;
    pt::ptree snapshot;
    bool persist = false;
    {
      std::lock_guard mutation_lock { client_mutation_mutex };
      {
        std::unique_lock<std::shared_mutex> ul(client_state_mutex);
        for (auto &named_cert : client_root.named_devices) {
          if (named_cert.uuid == uuid) {
            named_cert.name = new_name;
            renamed = true;
            break;
          }
        }
      }
      if (renamed && !config::sunshine.flags[config::flag::FRESH_STATE]) {
        persist = build_state_tree(snapshot, true, nullptr);
      }
    }
    if (persist) {
      persist_state_async(std::move(snapshot));
    }
    return renamed;
  }

  bool
  touch_client_last_session(const std::string &uuid, std::int64_t timestamp_ms) {
    if (uuid.empty() || timestamp_ms <= 0) {
      return false;
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch())
                          .count();
    // A mark left by a run with a fast clock sits far beyond the corrected
    // host clock; accept a fresh end instead of rejecting every session
    // until real time catches up. One hour absorbs ordinary skew.
    if (timestamp_ms > now_ms) {
      timestamp_ms = now_ms;
    }
    std::lock_guard mutation_lock { client_mutation_mutex };
    bool touched = false;
    pt::ptree snapshot;
    bool persist = false;
    {
      std::unique_lock<std::shared_mutex> ul(client_state_mutex);
      for (auto &named_cert : client_root.named_devices) {
        if (named_cert.uuid == uuid) {
          if (named_cert.last_session_ended > now_ms + 3600000 ||
              timestamp_ms > named_cert.last_session_ended) {
            named_cert.last_session_ended = timestamp_ms;
            touched = true;
          }
          break;
        }
      }
    }
    if (!touched) {
      return false;
    }
    if (config::sunshine.flags[config::flag::FRESH_STATE]) {
      // Fresh state never persists; like add_authorized_client, the in-memory
      // mark is all this run keeps.
      return true;
    }
    persist = build_state_tree(snapshot, true, nullptr);
    // 0.2-21: this runs at the end of every session, so it must never sit on the
    // lock while the disk spins up for one timestamp.
    if (!persist) {
      return false;
    }
    persist_state_async(std::move(snapshot));
    return true;
  }

}  // namespace nvhttp
