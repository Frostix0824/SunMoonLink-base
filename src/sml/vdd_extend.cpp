/**
 * @file src/sml/vdd_extend.cpp
 * @brief 见 vdd_extend.h。这一档只有「扩展虚拟屏」；独占两档仍然 explicit unsupported。
 */
#include "src/sml/vdd_extend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <windows.h>

#include <nlohmann/json.hpp>

#include "src/config.h"
#include "src/display_device/display_device.h"
#include "src/logging.h"

using namespace std::literals;

namespace {
  // ---------- 小工具 ----------

  std::string
  base64_encode(const std::string &in) {
    static const std::string chars { "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/" };
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < in.size(); i += 3) {
      const unsigned a { i < in.size() ? static_cast<unsigned char>(in[i]) : 0u };
      const unsigned b { i + 1 < in.size() ? static_cast<unsigned char>(in[i + 1]) : 0u };
      const unsigned c { i + 2 < in.size() ? static_cast<unsigned char>(in[i + 2]) : 0u };
      const unsigned v { (a << 16) | (b << 8) | c };
      out.push_back(chars[(v >> 18) & 0x3F]);
      out.push_back(chars[(v >> 12) & 0x3F]);
      out.push_back(i + 1 < in.size() ? chars[(v >> 6) & 0x3F] : '=');
      out.push_back(i + 2 < in.size() ? chars[v & 0x3F] : '=');
    }
    return out;
  }

  std::string
  now_stamp() {
    std::time_t t { std::time(nullptr) };
    std::tm tm {};
    localtime_s(&tm, &t);
    std::ostringstream os;
    os << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return os.str();
  }

  std::string
  assistant_root() {
    const char *program_data { std::getenv("ProgramData") };
    const std::string base { program_data && *program_data ? program_data : "C:\\ProgramData" };
    return base + "\\SunMoonLink\\VddAssistant";
  }

  std::string
  read_token() {
    std::ifstream in(assistant_root() + "\\pipe.token", std::ios::binary);
    if (!in) {
      return {};
    }
    std::string token;
    std::getline(in, token);
    // 助手用 .NET File.WriteAllText(..., Encoding.UTF8) 写令牌，文件头带 UTF-8 BOM；
    // ReadAllText 会自己吃掉 BOM，我们读原始字节必须自己剥，否则永远 ERR|token。
    if (token.size() >= 3 && static_cast<unsigned char>(token[0]) == 0xEF
        && static_cast<unsigned char>(token[1]) == 0xBB && static_cast<unsigned char>(token[2]) == 0xBF) {
      token.erase(0, 3);
    }
    while (!token.empty() && (token.back() == '\r' || token.back() == '\n' || token.back() == ' ')) {
      token.pop_back();
    }
    return token;
  }

  /**
   * 打一次助手管道：cmd|token[|extra]，服务回一行 OK|… 或 ERR|…
   * 服务每次请求后断连，所以读到空/断管就结束。
   */
  std::string
  pipe_call(const std::string &cmd, const std::string &extra = {}) {
    const auto token { read_token() };
    if (token.empty()) {
      return "ERR|no_token（C:\\ProgramData\\SunMoonLink\\VddAssistant\\pipe.token 不存在）";
    }
    HANDLE pipe { CreateFileA("\\\\.\\pipe\\SunMoonLink.VddAssistant", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr) };
    if (pipe == INVALID_HANDLE_VALUE) {
      return "ERR|pipe_unreachable（助手服务没装或没启动，error=" + std::to_string(GetLastError()) + "）";
    }
    std::string message { cmd + "|" + token };
    if (!extra.empty()) {
      message += "|" + extra;
    }
    message += "\n";

    DWORD written { 0 };
    const bool wrote { WriteFile(pipe, message.data(), static_cast<DWORD>(message.size()), &written, nullptr) != 0 && written == message.size() };
    if (!wrote) {
      CloseHandle(pipe);
      return "ERR|pipe_write_failed";
    }

    std::string reply;
    std::vector<char> buffer(65536);
    while (true) {
      DWORD read { 0 };
      if (ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) == 0) {
        break;
      }
      if (read == 0) {
        break;
      }
      reply.append(buffer.data(), read);
      if (read < buffer.size()) {
        break;
      }
    }
    CloseHandle(pipe);

    while (!reply.empty() && (reply.back() == '\r' || reply.back() == '\n' || reply.back() == ' ')) {
      reply.pop_back();
    }
    if (reply.empty()) {
      return "ERR|empty_reply";
    }
    return reply;
  }

  std::string
  lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
  }

  // ---------- 桌面侧（交互会话）枚举与摆位 ----------

  struct screen_t {
    std::string device;       ///< \\.\DISPLAYn
    int w { 0 };
    int h { 0 };
    int hz { 0 };
    int x { 0 };
    int y { 0 };
    bool primary { false };
  };

  struct screen_ex_t : screen_t {
    std::string interface_path;  ///< \\?\DISPLAY#MTT1337#...#{guid}（monitor 接口，稳定）
  };

  DEVMODEW
  new_devmode() {
    DEVMODEW dm {};
    dm.dmSize = sizeof(dm);
    return dm;
  }

  std::wstring
  widen(const std::string &text) {
    std::wstring wide;
    wide.resize(text.size() + 1);
    const int len { MultiByteToWideChar(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), static_cast<int>(wide.size())) };
    wide.resize(len > 0 ? static_cast<std::size_t>(len) : 0);
    return wide;
  }

  std::string
  narrow(const std::wstring &text) {
    std::string narrow;
    narrow.resize(text.size() * 2 + 1);
    const int len { WideCharToMultiByte(CP_ACP, 0, text.c_str(), static_cast<int>(text.size()), narrow.data(), static_cast<int>(narrow.size()), nullptr, nullptr) };
    narrow.resize(len > 0 ? static_cast<std::size_t>(len) : 0);
    return narrow;
  }

  std::vector<screen_ex_t>
  capture(bool with_interface) {
    std::vector<screen_ex_t> list;
    for (DWORD i = 0;; ++i) {
      DISPLAY_DEVICEW dd {};
      dd.cb = sizeof(dd);
      if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) {
        break;
      }
      if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
        continue;
      }
      DEVMODEW dm { new_devmode() };
      if (!EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
        continue;
      }
      screen_ex_t s;
      s.device = narrow(dd.DeviceName);
      s.w = static_cast<int>(dm.dmPelsWidth);
      s.h = static_cast<int>(dm.dmPelsHeight);
      s.hz = static_cast<int>(dm.dmDisplayFrequency);
      s.x = dm.dmPosition.x;
      s.y = dm.dmPosition.y;
      s.primary = dm.dmPosition.x == 0 && dm.dmPosition.y == 0;
      if (with_interface) {
        DISPLAY_DEVICEW mon {};
        mon.cb = sizeof(mon);
        if (EnumDisplayDevicesW(dd.DeviceName, 0, &mon, EDD_GET_DEVICE_INTERFACE_NAME)) {
          s.interface_path = narrow(mon.DeviceID);
        }
      }
      list.push_back(s);
    }
    return list;
  }

  bool
  apply_screen(const screen_t &s) {
    DEVMODEW dm { new_devmode() };
    dm.dmPelsWidth = static_cast<DWORD>(s.w);
    dm.dmPelsHeight = static_cast<DWORD>(s.h);
    if (s.hz > 0) {
      dm.dmDisplayFrequency = static_cast<DWORD>(s.hz);
    }
    dm.dmPosition.x = s.x;
    dm.dmPosition.y = s.y;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION;
    if (s.hz > 0) {
      dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    DWORD flags { CDS_UPDATEREGISTRY | CDS_NORESET };
    if (s.primary) {
      flags |= CDS_SET_PRIMARY;
    }
    const auto rc { ChangeDisplaySettingsExW(widen(s.device).c_str(), &dm, nullptr, flags, nullptr) };
    BOOST_LOG(info) << "[VDD] 回放 "sv << s.device << " → "sv << s.w << 'x' << s.h << '@' << s.hz
                    << " @("sv << s.x << ',' << s.y << ')' << (s.primary ? " primary"sv : ""sv)
                    << " rc="sv << rc;
    return rc == DISP_CHANGE_SUCCESSFUL;
  }

  long
  apply_all() {
    const auto rc { ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr) };
    BOOST_LOG(info) << "[VDD] 应用显示更改 rc="sv << rc;
    return rc;
  }

  /**
   * 快照正文 = 助手认的格式（screen=设备|W|H|Hz|X|Y|primary），
   * 由 host（交互会话）采集，服务只落盘。
   */
  std::string
  serialize_snapshot(const std::vector<screen_ex_t> &screens, const std::string &device_state) {
    std::ostringstream os;
    os << "at=" << now_stamp() << "\n";
    os << "deviceState=" << device_state << "\n";
    os << "lastEnd=dirty\n";
    for (const auto &s : screens) {
      os << "screen=" << s.device << '|' << s.w << '|' << s.h << '|' << s.hz << '|' << s.x << '|' << s.y
         << '|' << (s.primary ? "primary" : "secondary") << "\n";
    }
    return os.str();
  }

  struct snapshot_entry_t {
    std::string device;
    int w { 0 };
    int h { 0 };
    int hz { 0 };
    int x { 0 };
    int y { 0 };
    bool primary { false };
  };

  std::vector<snapshot_entry_t>
  parse_snapshot(const std::string &text) {
    std::vector<snapshot_entry_t> list;
    std::istringstream in { text };
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const auto eq { line.find('=') };
      if (eq == std::string::npos || line.compare(0, eq, "screen") != 0) {
        continue;
      }
      std::vector<std::string> fields;
      std::istringstream fs { line.substr(eq + 1) };
      std::string field;
      while (std::getline(fs, field, '|')) {
        fields.push_back(field);
      }
      if (fields.size() < 7) {
        continue;
      }
      snapshot_entry_t e;
      try {
        e.device = fields[0];
        e.w = std::stoi(fields[1]);
        e.h = std::stoi(fields[2]);
        e.hz = std::stoi(fields[3]);
        e.x = std::stoi(fields[4]);
        e.y = std::stoi(fields[5]);
        e.primary = fields[6] == "primary";
      }
      catch (const std::exception &) {
        continue;
      }
      list.push_back(e);
    }
    return list;
  }

  bool
  base64_decode(const std::string &in, std::string &out) {
    static const std::string chars { "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/" };
    out.clear();
    unsigned buffer { 0 };
    int bits { 0 };
    for (const char ch : in) {
      if (ch == '=' || ch == '\n' || ch == '\r') {
        continue;
      }
      const auto idx { chars.find(ch) };
      if (idx == std::string::npos) {
        return false;
      }
      buffer = (buffer << 6) | static_cast<unsigned>(idx);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
      }
    }
    return true;
  }

  // ---------- 助手状态 ----------

  struct assistant_state_t {
    bool reachable { false };
    std::string instance_id;   ///< ROOT\DISPLAY\000X（记录里的，不是靠序号找的）
    std::string hardware;      ///< Root\MttVDD
    std::string state;         ///< enabled / disabled
    std::string monitor_id;    ///< 记录里的 MonitorInstanceIds
    std::string display_id;    ///< \\?\DISPLAY#MTT1337#...#{guid}
    std::string raw;
  };

  assistant_state_t
  assistant_status() {
    assistant_state_t s;
    s.raw = pipe_call("status");
    if (s.raw.rfind("OK|", 0) != 0) {
      return s;
    }
    s.reachable = true;
    std::istringstream in { s.raw.substr(3) };
    std::string token;
    while (in >> token) {
      const auto eq { token.find('=') };
      if (eq == std::string::npos) {
        continue;
      }
      const std::string key { token.substr(0, eq) };
      const std::string value { token.substr(eq + 1) };
      if (key == "device") {
        s.instance_id = value;
      }
      else if (key == "hardware") {
        s.hardware = value;
      }
      else if (key == "state") {
        s.state = value;
      }
      else if (key == "monitor") {
        s.monitor_id = value;
      }
      else if (key == "displayId") {
        s.display_id = value;
      }
    }
    // displayId 里可能带空格（路径不该有，但保险起见按 "displayId=" 直接切）
    const auto pos { s.raw.find(" displayId=") };
    if (pos != std::string::npos) {
      s.display_id = s.raw.substr(pos + std::strlen(" displayId="));
      const auto next { s.display_id.find(" hasSnapshot=") };
      if (next != std::string::npos) {
        s.display_id = s.display_id.substr(0, next);
      }
    }
    return s;
  }

  /// 我们自己那块屏在桌面上的设备名（按 monitor 接口路径匹配，不用 \\.\DISPLAYn 序号判断归属）
  std::string
  our_display_name(const std::string &display_id) {
    if (display_id.empty()) {
      return {};
    }
    const auto screens { capture(true) };
    const auto want { lower(display_id) };
    for (const auto &s : screens) {
      if (!s.interface_path.empty() && lower(s.interface_path) == want) {
        return s.device;
      }
    }
    return {};
  }

  std::string
  device_id_of(const std::string &display_name) {
    const auto devices { display_device::enum_available_devices() };
    for (const auto &[id, info] : devices) {
      if (!info.display_name.empty() && lower(info.display_name) == lower(display_name)) {
        return id;
      }
    }
    return {};
  }

  std::string
  read_output_name() {
    const auto snapshot { config::get_config_snapshot() };
    if (!snapshot) {
      return {};
    }
    const auto it { snapshot->find("output_name") };
    return it == snapshot->end() ? std::string {} : it->second;
  }

  // ---------- 状态 ----------

  std::mutex g_mutex;
  std::atomic_bool g_armed { false };
  std::string g_snapshot_text;
  std::string g_our_display;
  std::string g_target;

  sml::vdd_extend::outcome_t
  fail(const std::string &step, const std::string &text) {
    sml::vdd_extend::outcome_t o;
    o.ok = false;
    o.step = step;
    o.error = text;
    o.target = g_target;
    BOOST_LOG(error) << "[VDD] 失败 step="sv << step << " : "sv << text;
    return o;
  }

  sml::vdd_extend::outcome_t
  ok(const std::string &step, const std::string &detail) {
    sml::vdd_extend::outcome_t o;
    o.ok = true;
    o.step = step;
    o.detail = detail;
    o.target = g_target;
    return o;
  }

  std::string
  snapshot_from_assistant() {
    const auto reply { pipe_call("get_snapshot") };
    if (reply.rfind("OK|", 0) != 0) {
      return {};
    }
    std::string text;
    if (!base64_decode(reply.substr(3), text)) {
      return {};
    }
    return text;
  }

  /**
   * 助手不通/记录对不上时给一句「怎么修」。别一律说成「服务没装」——
   * 实测「记录里读不到显示器硬件 ID」也被归到不通，提示就会指错方向。
   */
  std::string
  fix_hint(const std::string &raw) {
    if (raw.rfind("ERR|pipe", 0) == 0) {
      return "先确认被控端装了 SunMoonLink 的虚拟显示助手（服务 SMLVddAssistant）并已启动";
    }
    if (raw.find("记录") != std::string::npos) {
      return "显示器记录 HKLM\\SOFTWARE\\SunMoonLink\\Vdd\\MonitorInstanceIds 对不上，重装或跑一遍安装器的修复即可写回";
    }
    return {};
  }
}  // namespace

namespace sml::vdd_extend {  // 内部回滚：调用方必须已持 g_mutex（见下方实现处的说明，别在锁内再调可重入不了的 restore）。
  outcome_t
  restore_locked(const std::string &why);

  std::string
  outcome_t::to_json() const {
    nlohmann::json out {
      { "ok", ok },
      { "step", step },
      { "error", error },
      { "target", target },
      { "detail", detail },
    };
    return out.dump();
  }

  bool
  armed() {
    return g_armed.load();
  }

  outcome_t
  status() {
    std::lock_guard lock { g_mutex };

    const auto st { assistant_status() };
    if (!st.reachable) {
      auto o { fail("status", "虚拟屏不可用：" + st.raw) };
      o.detail = fix_hint(st.raw);
      return o;
    }
    g_target = "设备实例路径 " + st.instance_id + "；硬件ID " + st.hardware
             + "；记录来源 HKLM\\SOFTWARE\\SunMoonLink\\Vdd（DeviceInstanceId/MonitorInstanceIds），"
             + "记录显示器 " + st.monitor_id;
    if (lower(st.hardware).find("mttvdd") == std::string::npos) {
      return fail("status", "记录/枚举到的设备硬件ID 不是我们的（" + st.hardware + "），拒绝把它当目标");
    }

    const auto name { our_display_name(st.display_id) };
    const auto output_name { read_output_name() };
    const auto id { name.empty() ? std::string {} : device_id_of(name) };

    auto o { ok("status", st.raw) };
    o.detail = "state=" + st.state + " display=" + (name.empty() ? "（未在桌面出现）" : name)
             + " deviceId=" + (id.empty() ? "（未解析）" : id)
             + " output_name=" + (output_name.empty() ? "（空）" : output_name)
             + " armed=" + (g_armed.load() ? "1" : "0");
    return o;
  }

  outcome_t
  prepare_extend(int width, int height, int hz) {
    std::lock_guard lock { g_mutex };

    if (width <= 0 || height <= 0) {
      return fail("mode", "请求的分辨率无效 " + std::to_string(width) + "x" + std::to_string(height));
    }

    // 1) 助手可用性：没装/没启就在会话开始前拒绝，不许进去再报
    const auto st { assistant_status() };
    if (!st.reachable) {
      auto o { fail("status", "虚拟屏不可用：" + st.raw) };
      o.detail = fix_hint(st.raw);
      return o;
    }
    g_target = "设备实例路径 " + st.instance_id + "；硬件ID " + st.hardware
             + "；记录来源 HKLM\\SOFTWARE\\SunMoonLink\\Vdd（DeviceInstanceId/MonitorInstanceIds），"
             + "记录显示器 " + st.monitor_id;
    BOOST_LOG(info) << "[VDD] 动作目标："sv << g_target;
    if (lower(st.hardware).find("mttvdd") == std::string::npos) {
      return fail("status", "记录/枚举到的设备硬件ID 不是我们的（" + st.hardware + "），拒绝继续");
    }

    // 2) 快照（host 在交互会话里采集，交给服务落盘）
    const auto before { capture(true) };
    if (before.empty()) {
      return fail("snapshot", "交互会话采集到 0 块屏，拒绝产出空快照");
    }
    g_snapshot_text = serialize_snapshot(before, st.state);
    const auto snapshot_reply { pipe_call("snapshot", base64_encode(g_snapshot_text)) };
    if (snapshot_reply.rfind("OK|", 0) != 0) {
      return fail("snapshot", "快照落盘失败：" + snapshot_reply);
    }
    BOOST_LOG(info) << "[VDD] 会话前快照已交服务落盘（屏数="sv << before.size() << "，设备态="sv << st.state << ')';

    // 3) 启用我们的设备
    if (st.state != "enabled") {
      const auto reply { pipe_call("enable_our_vdd") };
      if (reply.rfind("OK|", 0) != 0) {
        pipe_call("mark_restored");
        g_snapshot_text.clear();
        return fail("enable", "启用设备失败：" + reply);
      }
      BOOST_LOG(info) << "[VDD] 设备已启用："sv << reply;
    }
    else {
      BOOST_LOG(info) << "[VDD] 设备本来就是启用状态（幂等），继续"sv;
    }

    // 4) 等它作为一块屏出现在桌面上（按接口路径认，不认序号）
    std::string name;
    for (int i = 0; i < 40; ++i) {
      name = our_display_name(st.display_id);
      if (!name.empty()) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (name.empty()) {
      restore_locked("rollback:enable");
      return fail("enable", "设备已启用但桌面上没出现我们的屏（接口路径 " + st.display_id + "），已回滚");
    }
    g_our_display = name;
    BOOST_LOG(info) << "[VDD] 我们的屏出现在桌面上："sv << name << "（接口路径 "sv << st.display_id << ')';

    // 5) 扩展拓扑（服务侧确认启用，摆位由 host 做）
    const auto topology_reply { pipe_call("set_topology", "extend") };
    if (topology_reply.rfind("OK|", 0) != 0) {
      restore_locked("rollback:topology");
      return fail("topology", "扩展拓扑失败：" + topology_reply);
    }

    // 6) 设模式 + 摆到主屏右侧；主屏不动
    const auto now { capture(true) };
    const auto primary_it { std::find_if(now.begin(), now.end(), [](const screen_ex_t &s) { return s.primary; }) };
    if (primary_it == now.end()) {
      restore_locked("rollback:mode");
      return fail("mode", "找不到主屏，无法算扩展位置，已回滚");
    }
    screen_t ours;
    ours.device = name;
    ours.w = width;
    ours.h = height;
    ours.hz = hz;
    ours.x = primary_it->x + primary_it->w;
    ours.y = primary_it->y;
    ours.primary = false;
    if (!apply_screen(ours) || apply_all() != DISP_CHANGE_SUCCESSFUL) {
      restore_locked("rollback:mode");
      return fail("mode", "设置虚拟屏模式失败：设备 " + name + " → " + std::to_string(width) + "x" + std::to_string(height)
                          + "@" + std::to_string(hz) + " @(" + std::to_string(ours.x) + "," + std::to_string(ours.y) + ")");
    }

    // 7) 复核：模式真的落地了吗（落不了就当失败，别让画面黑着）
    const auto after { capture(true) };
    const auto check_it { std::find_if(after.begin(), after.end(), [&](const screen_ex_t &s) { return s.device == name; }) };
    if (check_it == after.end() || check_it->w != width || check_it->h != height || (hz > 0 && check_it->hz != hz)) {
      restore_locked("rollback:mode");
      return fail("mode", "模式没落地：期望 " + std::to_string(width) + "x" + std::to_string(height) + "@" + std::to_string(hz)
                          + "，实际 " + (check_it == after.end() ? "屏不见了"s : std::to_string(check_it->w) + "x"
                            + std::to_string(check_it->h) + "@" + std::to_string(check_it->hz)));
    }

    // 8) output_name 必须指向我们这块（按 device_id 复核，不符就重算写回）
    const auto id { device_id_of(name) };
    if (id.empty()) {
      restore_locked("rollback:output_name");
      return fail("output_name", "算不出这块屏的 device_id，拒绝用序号/主屏兜底");
    }
    const auto current { read_output_name() };
    if (current != id) {
      BOOST_LOG(info) << "[VDD] output_name 需修正：conf="sv << (current.empty() ? "（空）"sv : current) << " → "sv << id;
      config::update_config({ { "output_name", id } });
      config::video.output_name = id;
      const auto reread { read_output_name() };
      if (reread != id) {
        restore_locked("rollback:output_name");
        return fail("output_name", "写回 sunshine.conf 后复核仍不符：conf=" + (reread.empty() ? "（空）" : reread) + "，期望 " + id);
      }
    }

    g_armed = true;
    BOOST_LOG(info) << "[VDD] 会话准备完成：屏="sv << name << " "sv << width << 'x' << height << '@' << hz
                    << "，output_name="sv << id << "，主屏未改"sv;
    return ok("done", "屏=" + name + " " + std::to_string(width) + "x" + std::to_string(height) + "@" + std::to_string(hz)
                        + " output_name=" + id + " 主屏=物理屏（未改）");
  }

  outcome_t
  restore(const std::string &why) {
    std::lock_guard lock { g_mutex };
    return restore_locked(why);
  }

  /// 内部实现：调用方必须已经持有 g_mutex。
  /// prepare_extend 的失败路径就在锁内走这里——绝对不能再抢同一把锁（std::mutex 不可重入，
  /// 会把自己锁死：0.3-41 收尾第一次实测 hz=999 就是这么挂住的，请求 90 秒超时、设备留在启用态）。
  outcome_t
  restore_locked(const std::string &why) {

    if (g_snapshot_text.empty()) {
      g_snapshot_text = snapshot_from_assistant();
    }

    const auto entries { parse_snapshot(g_snapshot_text) };
    const auto present { capture(false) };
    const auto our_name { g_our_display };

    int replayed { 0 };
    int skipped { 0 };
    for (const auto &e : entries) {
      if (!our_name.empty() && lower(e.device) == lower(our_name)) {
        continue;  // 我方那块马上要禁用，不给它摆位
      }
      const auto hit { std::find_if(present.begin(), present.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
      if (hit == present.end()) {
        ++skipped;
        continue;
      }
      screen_t s;
      s.device = e.device;
      s.w = e.w;
      s.h = e.h;
      s.hz = e.hz;
      s.x = e.x;
      s.y = e.y;
      s.primary = e.primary;
      if (apply_screen(s)) {
        ++replayed;
      }
    }
    if (replayed > 0) {
      apply_all();
    }

    const auto disable_reply { pipe_call("disable_our_vdd") };
    const bool disabled { disable_reply.rfind("OK|", 0) == 0 };
    pipe_call("mark_restored");

    // 复核：屏数回到快照、主屏还是原来那块
    const auto now { capture(false) };
    const auto primary_now { std::find_if(now.begin(), now.end(), [](const screen_ex_t &s) { return s.primary; }) };
    const auto primary_snap { std::find_if(entries.begin(), entries.end(), [](const snapshot_entry_t &e) { return e.primary; }) };
    const bool count_ok { static_cast<int>(now.size()) == static_cast<int>(entries.size()) };
    const bool primary_ok { primary_snap == entries.end() || (primary_now != now.end() && lower(primary_now->device) == lower(primary_snap->device)) };

    g_armed = false;

    if (disabled && count_ok && primary_ok) {
      BOOST_LOG(info) << "[VDD] 会话恢复结果：已恢复（why="sv << why << "，屏数="sv << now.size()
                      << "，主屏="sv << (primary_now != now.end() ? primary_now->device : "无"s)
                      << "，回放项="sv << replayed << "，跳过="sv << skipped << "，设备="sv << disable_reply << ')';
      auto o { ok("restore", "已恢复") };
      o.detail = "屏数=" + std::to_string(now.size()) + " 主屏=" + (primary_now != now.end() ? primary_now->device : "无"s)
               + " 设备=" + disable_reply;
      return o;
    }

    std::string why_fail;
    if (!disabled) {
      why_fail += "禁用设备失败：" + disable_reply + "；";
    }
    if (!count_ok) {
      why_fail += "屏数=" + std::to_string(now.size()) + " 与快照 " + std::to_string(entries.size()) + " 不一致；";
    }
    if (!primary_ok) {
      why_fail += "主屏不是快照里的那块；";
    }
    BOOST_LOG(error) << "[VDD] 会话恢复结果：恢复失败（why="sv << why << "）："sv << why_fail;
    auto o { fail("restore", "恢复失败：" + why_fail) };
    o.detail = disable_reply;
    return o;
  }

  bool
  startup_recover() {
    // 助手没起来时 snapshot 命令会失败：这种情况下什么都不做，等它自己起来（助手侧也有启动自检）
    const auto text { snapshot_from_assistant() };
    if (text.empty()) {
      BOOST_LOG(info) << "[VDD] 启动自检：读不到快照（助手未就绪或从未写过），不做恢复"sv;
      return false;
    }
    if (text.find("lastEnd=dirty") == std::string::npos) {
      BOOST_LOG(info) << "[VDD] 启动自检：上次会话以正常结束收尾（lastEnd=clean），不做恢复，也不写任何状态"sv;
      return false;
    }

    BOOST_LOG(warning) << "[VDD] 启动自检：发现上次会话没有正常收尾（lastEnd=dirty），按快照恢复"sv;
    {
      std::lock_guard lock { g_mutex };
      if (g_snapshot_text.empty()) {
        g_snapshot_text = text;
      }
    }
    const auto r { restore("startup:dirty") };
    if (!r.ok) {
      BOOST_LOG(error) << "[VDD] 启动自检：恢复失败，服务继续启动但显示可能停在半开状态："sv << r.error;
    }
    return true;
  }
}  // namespace sml::vdd_extend



