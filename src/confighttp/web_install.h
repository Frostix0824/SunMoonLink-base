/**
 * @file src/confighttp/web_install.h
 * @brief Is there a Web UI folder in this install, and what a route without one answers (0.3-11).
 *
 * v0.3 ships no Web UI: the management listener answers the API only, and the panel lives in the
 * App. A route that used to be a page therefore says so in one short line instead of sending the
 * user to the installer — there is nothing to repair, the package is complete as shipped.
 */
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace confighttp::web_install {
  namespace fs = std::filesystem;

  /** True when `dir` holds the pages the host serves first and at least one script they load. */
  inline bool
  has_pages(const fs::path &web_dir) {
    std::error_code error;
    if (!fs::is_regular_file(web_dir / "index.html", error) || !fs::is_regular_file(web_dir / "login.html", error)) return false;
    // Older builds put plain scripts directly in assets; assets now ship
    // precompressed, so a script is either a plain .js of an old layout or
    // the single .js.br copy of a current one.
    for (const auto &directory : { web_dir / "assets", web_dir / "assets" / "generated" }) {
      error.clear();
      for (fs::directory_iterator it { directory, error }, end; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().string();
        if ((name.ends_with(".js") || name.ends_with(".js.br")) && it->is_regular_file(error)) return true;
      }
    }
    return false;
  }

  /** What the host can tell about a live folder by itself: the pages and a script are there. A folder missing them shows nothing. */
  inline bool
  is_complete(const fs::path &web_dir) {
    return has_pages(web_dir);
  }

  /** The folder the installer used to leave beside the Web UI folder while an update runs. */
  inline fs::path
  previous_dir_of(const fs::path &web_dir) {
    auto previous = web_dir;
    if (previous.filename().empty()) previous = previous.parent_path();  // "web/" -> "web"
    previous += ".previous";
    return previous;
  }

  /**
   * Put the folder an update left aside back when the live folder has nothing to show. v0.3 ships
   * no Web UI, so the host no longer calls this; it stays for installs that were upgraded in place
   * and for anyone who drops a folder in beside the live one.
   */
  inline bool
  recover_previous(const fs::path &web_dir) {
    std::error_code error;
    const auto previous = previous_dir_of(web_dir);
    if (!has_pages(previous)) return false;
    if (fs::exists(web_dir / "index.html", error)) return false;
    if (fs::exists(web_dir, error)) {
      fs::remove_all(web_dir, error);
      if (error) return false;
    }
    fs::rename(previous, web_dir, error);
    return !error && has_pages(web_dir);
  }

  /** The words shown at a route that used to be a page. Static text: nothing of the machine is in it. */
  inline std::string_view
  api_only_notice() {
    return "SunMoonLink 主机管理面只提供 API（v0.3 不带网页界面）。\n"
           "面板与设置都在桌面 App 里；本机地址是 https://127.0.0.1:47990 ，"
           "调用需要 config\\local-auth.token（请求头 X-Sunshine-Local-Token）。\n"
           "This host exposes the management API only; the panel lives in the desktop App.\n";
  }
}  // namespace confighttp::web_install
