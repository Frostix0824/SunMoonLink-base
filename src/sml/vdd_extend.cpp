/**
 * @file src/sml/vdd_extend.cpp
 * @brief 见 vdd_extend.h。这一档只有「扩展虚拟屏」；独占两档仍然 explicit unsupported。
 */
#include "src/sml/vdd_extend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>
#include <vector>

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>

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

  // ---------- 0.3-42：需要人工介入的标记（vdd_needs_manual）----------
  // 恢复失败即停手，但必须让客户端 / 人看得见，否则就是「黑着没人管」。
  // 落在一个文件里而不是内存里：host 崩了、重启了，这个标记要还在。
  std::string
  needs_manual_path() {
    return assistant_root() + "\\needs-manual.txt";
  }

  bool
  needs_manual(std::string &set_at) {
    std::ifstream in(needs_manual_path(), std::ios::binary);
    if (!in) {
      return false;
    }
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("set_at=", 0) == 0) {
        set_at = line.substr(std::strlen("set_at="));
      }
    }
    return true;
  }

  void
  mark_needs_manual(const std::string &reason) {
    std::string set_at;
    if (needs_manual(set_at)) {
      BOOST_LOG(warning) << "[VDD] 已存在人工标记（set_at="sv << set_at << "），不重复写"sv;
      return;
    }
    std::ofstream out(needs_manual_path(), std::ios::binary | std::ios::trunc);
    if (!out) {
      BOOST_LOG(error) << "[VDD] 写人工标记失败（目录不可写）："sv << needs_manual_path();
      return;
    }
    out << "set_at=" << now_stamp() << "\n";
    out << "reason=" << reason << "\n";
    out.close();
    BOOST_LOG(error) << "[VDD] 已置人工标记 vdd_needs_manual=1（set_at="sv << now_stamp() << "，原因："sv << reason << "）"sv;
  }

  void
  clear_needs_manual(const std::string &reason) {
    std::string set_at;
    if (!needs_manual(set_at)) {
      return;
    }
    std::error_code ec;
    std::filesystem::remove(needs_manual_path(), ec);
    if (ec) {
      BOOST_LOG(error) << "[VDD] 清人工标记失败（"sv << ec.message() << "）："sv << needs_manual_path();
      return;
    }
    BOOST_LOG(info) << "[VDD] manual flag cleared: "sv << reason;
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

  // 前向声明：这些辅助函数定义在本文件后面（尽量不动它们的既有位置）
  std::wstring widen(const std::string &text);
  std::string narrow(const std::wstring &text);
  bool base64_decode(const std::string &in, std::string &out);

  // ---------- 启动自检用的探测：管道 / 快照文件 / 设备态（session 0 可用） ----------

  /// 快照探测的三种结果，必须分开记日志：连不上管道（助手不可用）和「没有快照」是两件事。
  enum class probe_kind_t {
    ok,           ///< 拿到快照正文
    no_snapshot,  ///< 助手在线，但从没写过快照
    unreachable,  ///< 管道连不上/令牌缺失：助手没装或没起
    other,        ///< 其它错误（加解密失败等）
  };

  struct probe_t {
    probe_kind_t kind { probe_kind_t::other };
    std::string raw;
    std::string text;
  };

  probe_t
  probe_snapshot_once() {
    probe_t p;
    p.raw = pipe_call("get_snapshot");
    if (p.raw.rfind("OK|", 0) == 0) {
      if (base64_decode(p.raw.substr(3), p.text)) {
        p.kind = probe_kind_t::ok;
      }
      else {
        p.kind = probe_kind_t::other;
      }
      return p;
    }
    if (p.raw.find("ERR|pipe_unreachable") != std::string::npos || p.raw.find("ERR|no_token") != std::string::npos) {
      p.kind = probe_kind_t::unreachable;
    }
    else if (p.raw.find("ERR|no snapshot") != std::string::npos) {
      p.kind = probe_kind_t::no_snapshot;
    }
    else {
      p.kind = probe_kind_t::other;
    }
    return p;
  }

  /// 开机时 host 常常比助手早十几毫秒（实测 01:31:33.960 / 33.993），必须给一个边界重试，
  /// 但绝不能无限等：15s 内起不来就降级到宿主兜底。
  probe_t
  probe_snapshot_with_retry(int tries = 30, int interval_ms = 500) {
    probe_t p;
    for (int i = 0; i < tries; ++i) {
      p = probe_snapshot_once();
      if (p.kind != probe_kind_t::unreachable) {
        if (i > 0) {
          BOOST_LOG(info) << "[VDD] 启动自检：第 "sv << (i + 1) << " 次探测连上助手（等 "sv << (i * interval_ms) << "ms）"sv;
        }
        return p;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
    return p;
  }

  /// 直接读快照文件：宿主是 SYSTEM，读 ProgramData 不依赖助手，降级路径要用它。
  std::string
  snapshot_file_text() {
    std::ifstream in(assistant_root() + "\\session-snapshot.txt", std::ios::binary);
    if (!in) {
      return {};
    }
    std::ostringstream os;
    os << in.rdbuf();
    std::string text { os.str() };
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF
        && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
      text.erase(0, 3);
    }
    return text;
  }

  std::string
  reg_get_string(HKEY root, const std::wstring &subkey, const wchar_t *name) {
    HKEY key { nullptr };
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
      return {};
    }
    wchar_t buffer[512] {};
    DWORD size { sizeof(buffer) - sizeof(wchar_t) };
    DWORD type { 0 };
    const auto rc { RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &size) };
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_SZ) {
      return {};
    }
    return narrow(std::wstring { buffer });
  }

  bool
  reg_get_multi_sz(HKEY root, const std::wstring &subkey, const wchar_t *name, std::vector<std::wstring> &out) {
    HKEY key { nullptr };
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
      return false;
    }
    wchar_t buffer[1024] {};
    DWORD size { sizeof(buffer) };
    DWORD type { 0 };
    const auto rc { RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &size) };
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_MULTI_SZ) {
      return false;
    }
    out.clear();
    for (wchar_t *p { buffer }; *p; p += wcslen(p) + 1) {
      out.emplace_back(p);
    }
    return true;
  }

  /// 记录里的设备实例路径（ROOT\DISPLAY\000N），降级路径靠它定位；仍旧按「记录 + 硬件ID」双校验。
  std::string
  recorded_instance_id() {
    return reg_get_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SunMoonLink\\Vdd", L"DeviceInstanceId");
  }

  /// 校验这个实例的硬件 ID 里确实有 Root\MttVDD（认设备，不认序号）。
  bool
  instance_is_ours(const std::string &instance_id) {
    std::vector<std::wstring> hw;
    const std::wstring subkey { widen("SYSTEM\\CurrentControlSet\\Enum\\" + instance_id) };
    if (!reg_get_multi_sz(HKEY_LOCAL_MACHINE, subkey, L"HardwareID", hw)) {
      // 少数平台把 HardwareID 挂在 Device Parameters 上，这里不再兜圈子：读不到就当不是我们的
      return false;
    }
    for (const auto &id : hw) {
      if (lower(narrow(id)).find("mttvdd") != std::string::npos) {
        return true;
      }
    }
    return false;
  }

  struct proc_result_t {
    bool ok { false };
    std::string out;
  };

  proc_result_t
  run_process(const std::wstring &command_line) {
    proc_result_t r;
    std::wstring cmd { command_line };
    STARTUPINFOW si {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi {};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      r.out = "CreateProcess 失败 error=" + std::to_string(GetLastError());
      return r;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code { 1 };
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    r.ok = code == 0;
    r.out = "exit=" + std::to_string(code);
    return r;
  }

  /// 用 SetupAPI 的 PRESENT 枚举按实例路径拿 devnode。
  /// 不能用 CM_Locate_DevNodeW(flags=0) 代替：这台机上它对 ROOT\DISPLAY\000x 这类
  /// Root 枚举设备连「在场」也回 30（CR_NO_SUCH_DEVNODE），会把好设备误判成断开态。
  bool
  setupapi_find_present(const std::string &instance_id, unsigned long &dev_inst) {
    dev_inst = 0;
    HDEVINFO set { SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT) };
    if (set == INVALID_HANDLE_VALUE || !set) {
      return false;
    }
    const auto wanted { lower(instance_id) };
    bool found { false };
    for (DWORD i = 0;; ++i) {
      SP_DEVINFO_DATA info {};
      info.cbSize = sizeof(info);
      if (!SetupDiEnumDeviceInfo(set, i, &info)) {
        break;
      }
      wchar_t buf[512] {};
      if (!SetupDiGetDeviceInstanceIdW(set, &info, buf, 512, nullptr)) {
        continue;
      }
      if (lower(narrow(std::wstring { buf })) != wanted) {
        continue;
      }
      dev_inst = info.DevInst;
      found = true;
      break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
  }

  /// 设备当前问题码：0=正常，22=禁用（CM_PROB_DISABLED），-1=查不到。
  /// 走 cfgmgr32 动态加载，避免给主机新增链接依赖。
  int
  device_problem_code(const std::string &instance_id) {
    using cm_locate_t = unsigned long(__stdcall *)(unsigned long *, const wchar_t *, unsigned long);
    using cm_status_t = unsigned long(__stdcall *)(unsigned long *, unsigned long *, unsigned long, unsigned long);
    static HMODULE dll { LoadLibraryW(L"cfgmgr32.dll") };
    static auto locate { dll ? reinterpret_cast<cm_locate_t>(GetProcAddress(dll, "CM_Locate_DevNodeW")) : nullptr };
    static auto status_fn { dll ? reinterpret_cast<cm_status_t>(GetProcAddress(dll, "CM_Get_DevNode_Status")) : nullptr };
    if (!locate || !status_fn) {
      return -1;
    }
    unsigned long dev_inst { 0 };
    // 在场就走 SetupAPI 枚举拿 devInst；不在场才试 PHANTOM 定位（断开态节点）
    if (!setupapi_find_present(instance_id, dev_inst)) {
      const std::wstring wide_id { widen(instance_id) };
      // CM_LOCATE_DEVNODE_PHANTOM = 0x1。不能写 0x4（那是 NOVALIDATION，跳过校验，
      // 对根本不存在的实例也会返回 0，等于把错的当对的）。
      if (locate(&dev_inst, wide_id.c_str(), 1) != 0 || dev_inst == 0) {
        return -1;
      }
    }
    unsigned long status { 0 };
    unsigned long problem { 0 };
    if (status_fn(&status, &problem, dev_inst, 0) != 0) {
      return -1;
    }
    return static_cast<int>(problem);
  }

  /// 设备是否「连上了」（能被启用/占用）。
  /// 判据只认 pnputil：`pnputil /enum-devices /instanceid` 的 Status 行是 Connected 才算连上。
  /// 不能用 SetupAPI 的 DIGCF_PRESENT 或 Get-PnpDevice 的 Present —— 这台机上设备处于
  /// 「禁用后不可启用（1167）」状态时，两者仍把它报成在场（实测矛盾）。
  /// 判据两条同时成立才算 1167：Status: Disconnected + pnputil /enable-device 返 1167。
  bool
  device_connected(const std::string &instance_id) {
    wchar_t windir[MAX_PATH] {};
    if (!GetWindowsDirectoryW(windir, MAX_PATH)) {
      return true;   // 读不到就按「连上了」走原逻辑，别因为探测失败误判
    }
    const std::wstring exe { std::wstring { windir } + L"\\System32\\pnputil.exe" };
    const std::wstring args { L" /enum-devices /instanceid \"" + widen(instance_id) + L"\"" };
    const auto r { run_process(exe + args) };
    const auto lowered { lower(r.out) };
    // pnputil 的标签随会话上下文变：交互管理员会话打英文 "Status:"，
    // LocalSystem/SYSTEM 会话打本地化 "状态:"（实测 C 机 SYSTEM 上下文就是 `状态: 已断开连接`）。
    // 两种标签都要认，否则在服务上下文里永远解析不到、把 1167 现场当「连上了」。
    const bool has_label { lowered.find("status:") != std::string::npos
                           || lowered.find("状态:") != std::string::npos
                           || lowered.find("状态：") != std::string::npos };
    if (!has_label) {
      return true;   // 输出里没有 Status/状态 行（比如设备不存在），不在这里判
    }
    return lowered.find("disconnected") == std::string::npos
           && lowered.find("已断开") == std::string::npos
           && lowered.find("未连接") == std::string::npos;
  }

  /// 设备是否在 SetupAPI 的 PRESENT 枚举里（只用于拿 devInst 句柄，不代表「能用」）。

  std::string
  disable_device_with_pnputil(const std::string &instance_id) {
    wchar_t windir[MAX_PATH] {};
    if (!GetWindowsDirectoryW(windir, MAX_PATH)) {
      return "取 Windows 目录失败";
    }
    // 与助手完全同一套：同一个绝对路径、同一个 exe、同样参数
    // 注意：pnputil 只认单斜杠（/disable-device）。写成 --disable-device 只会打印用法并 exit=1，
    // 0.3-41 那版就是这么「两次都不生效」的，别再改回双横线。
    const std::wstring exe { std::wstring { windir } + L"\\System32\\pnputil.exe" };
    const std::wstring args { L" /disable-device \"" + widen(instance_id) + L"\"" };
    const auto r { run_process(exe + args) };
    return std::string { r.ok ? "pnputil ok " : "pnputil 失败 " } + r.out;
  }

  /// 最后一道兜底：pnputil 两次都不成时，直接用 SetupAPI 发 DICS_DISABLE。
  /// 留着这一层是因为开机早期 pnputil 偶尔拿不到设备安装上下文，而 DIF_PROPERTYCHANGE 更底层。
  bool
  disable_device_with_setupapi(const std::string &instance_id) {
    HDEVINFO set { SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT) };
    if (set == INVALID_HANDLE_VALUE || !set) {
      return false;
    }
    const auto wanted { lower(instance_id) };
    bool found { false };
    bool called { false };
    SP_DEVINFO_DATA info {};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &info); ++i) {
      wchar_t id[512] {};
      DWORD need { 0 };
      if (!SetupDiGetDeviceInstanceIdW(set, &info, id, 512, &need)) {
        continue;
      }
      if (lower(narrow(std::wstring { id })) != wanted) {
        continue;
      }
      found = true;
      SP_PROPCHANGE_PARAMS params {};
      params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
      params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
      params.StateChange = DICS_DISABLE;
      // 0.3-41 收尾：这里以前是 DICS_FLAG_GLOBAL。全局禁用会把设备打成「非 present」，
      // 重启后 pnputil 只回 1167「设备没有连接」，整个扩展档就再也起不来。改成配置级。
      params.Scope = DICS_FLAG_CONFIGSPECIFIC;
      params.HwProfile = 0;
      if (SetupDiSetClassInstallParams(set, &info, &params.ClassInstallHeader, sizeof(params))
          && SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info)) {
        called = true;
      }
      break;
    }
    SetupDiDestroyDeviceInfoList(set);
    BOOST_LOG(warning) << "[VDD] SetupAPI 兜底禁用（配置级 DICS_FLAG_CONFIGSPECIFIC）：目标="sv << instance_id
                       << "，找到="sv << (found ? "yes"sv : "no"sv) << "，调用成功="sv << (called ? "yes"sv : "no"sv)
                       << "，复核 problem="sv << device_problem_code(instance_id);
    return found && called && device_problem_code(instance_id) == 22;
  }

  /// 把「我方设备」收回禁用态：pnputil → 失败重试一次 → 再不行 SetupAPI。
  /// 返回 false 表示确实收不回去，调用方必须据此拒绝开始采集，不许只打一条 Error 就继续。
  bool
  force_disable_ours(const std::string &instance_id, std::string &log) {
    for (int attempt = 1; attempt <= 2; ++attempt) {
      const auto note { disable_device_with_pnputil(instance_id) };
      if (device_problem_code(instance_id) == 22) {
        log = "pnputil 第 " + std::to_string(attempt) + " 次成功（" + note + "）";
        return true;
      }
      log = "pnputil 第 " + std::to_string(attempt) + " 次未生效（" + note + "）";
    }
    if (disable_device_with_setupapi(instance_id)) {
      log += "；SetupAPI 兜底成功";
      return true;
    }
    log += "；SetupAPI 兜底也失败，problem=" + std::to_string(device_problem_code(instance_id));
    return false;
  }

  /// 降级兜底：助手不可用时由宿主把设备态收回快照（session 0 能做，拓扑回放做不了）。
  struct fallback_t {
    bool acted { false };
    bool satisfied { false };
    std::string detail;
  };

  fallback_t
  host_fallback_device_state() {
    fallback_t f;
    const auto text { snapshot_file_text() };
    if (text.empty()) {
      f.detail = "读不到快照文件，无从判断快照里的设备态";
      return f;
    }
    const bool want_disabled { text.find("deviceState=disabled") != std::string::npos };
    const auto instance { recorded_instance_id() };
    if (instance.empty()) {
      f.detail = "记录里读不到 DeviceInstanceId，拒绝猜测目标";
      return f;
    }
    if (!instance_is_ours(instance)) {
      f.detail = "实例 " + instance + " 的硬件ID 不含 Root\\MttVDD，拒绝动它";
      return f;
    }
    const int problem { device_problem_code(instance) };
    const bool connected { device_connected(instance) };
    const bool disabled { problem == 22 };
    f.detail = "目标=" + instance + "（硬件ID 校验通过 MttVDD），当前 problem=" + std::to_string(problem)
             + (connected ? "" : "（pnputil 报 Status: Disconnected，即「禁用后不可启用/1167」现场）")
             + "，快照要求 " + (want_disabled ? "disabled" : "enabled");
    if (!connected) {
      // 1167 现场的设备不会真的出屏，等效于「没启用」；这里不去碰它（禁用也没意义），
      // 下次 prepare 的启用链路会用 CM_Enable_DevNode + 父节点重扫把它拉回来。
      f.detail += "；1167 现场等效于未启用，宿主不去动它，启用由启用链路自愈";
      f.satisfied = true;
      return f;
    }
    if (want_disabled && !disabled) {
      f.acted = true;
      // 必须真的收回去：pnputil 两次 + SetupAPI 一层，不许只打一条 Error 就继续启动
      std::string note;
      f.satisfied = force_disable_ours(instance, note);
      f.detail += "；" + note;
      return f;
    }
    f.satisfied = (want_disabled == disabled);
    return f;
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
    bool attached { true };      ///< 是否挂在桌面上（0.3-42：被关掉的屏也要进快照，attached=0）
    bool mode_ok { true };       ///< 宽高是不是真拿到了（拿不到才 false，绝不写 0/0/0）
    std::string mode_src;        ///< ccd / registry / current / unknown（证据里要能看出模式从哪来）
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

  // ---------- CCD（QueryDisplayConfig / SetDisplayConfig）----------
  // 只允许 SDC_USE_SUPPLIED_DISPLAY_CONFIG。SDC_ALLOW_CHANGES 等于让驱动替我们改拓扑，
  // 失败了也看不出失败，本卡明令禁止（硬约束 4）。
  constexpr UINT32 kQdcAllPaths { 0x00000001 };
  constexpr UINT32 kQdcOnlyActivePaths { 0x00000002 };
  constexpr UINT32 kSdcApply { 0x00000080 };
  constexpr UINT32 kSdcUseSupplied { 0x00000200 };
  constexpr UINT32 kSdcTopologySupplied { 0x00100000 };

  struct ccd_view_t {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  };

  bool
  ccd_query(UINT32 flags, ccd_view_t &out) {
    out.paths.clear();
    out.modes.clear();
    for (int attempt = 0; attempt < 4; ++attempt) {
      UINT32 npath { 0 };
      UINT32 nmode { 0 };
      if (GetDisplayConfigBufferSizes(flags, &npath, &nmode) != ERROR_SUCCESS) {
        return false;
      }
      out.paths.assign(static_cast<std::size_t>(npath) + 8, DISPLAYCONFIG_PATH_INFO {});
      out.modes.assign(static_cast<std::size_t>(nmode) + 8, DISPLAYCONFIG_MODE_INFO {});
      const auto rc { QueryDisplayConfig(flags, &npath, out.paths.data(), &nmode, out.modes.data(), nullptr) };
      if (rc == ERROR_SUCCESS) {
        out.paths.resize(npath);
        out.modes.resize(nmode);
        return true;
      }
      if (rc != ERROR_INSUFFICIENT_BUFFER) {
        BOOST_LOG(warning) << "[VDD] QueryDisplayConfig 失败 rc="sv << rc;
        return false;
      }
    }
    return false;
  }

  /// path → 桌面侧 GDI 设备名（\\.\DISPLAYn）。归属判定只认这个名字 + monitor 接口路径，不认序号。
  std::string
  ccd_source_gdi_name(const DISPLAYCONFIG_PATH_INFO &path) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name {};
    name.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME);
    name.header.size = sizeof(name);
    name.header.adapterId = path.sourceInfo.adapterId;
    name.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) {
      return {};
    }
    return narrow(name.viewGdiDeviceName);
  }

  bool
  ccd_path_mode(const ccd_view_t &view, const DISPLAYCONFIG_PATH_INFO &path, int &w, int &h, int &hz) {
    const auto idx { path.targetInfo.modeInfoIdx };
    if (idx >= view.modes.size()) {
      return false;
    }
    const auto &mi { view.modes[idx] };
    if (mi.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
      return false;
    }
    w = static_cast<int>(mi.targetMode.targetVideoSignalInfo.activeSize.cx);
    h = static_cast<int>(mi.targetMode.targetVideoSignalInfo.activeSize.cy);
    const auto &rate { mi.targetMode.targetVideoSignalInfo.vSyncFreq };
    hz = rate.Denominator ? static_cast<int>((rate.Numerator + rate.Denominator / 2) / rate.Denominator) : 0;
    return w > 0 && h > 0;
  }

  /// 按 GDI 设备名索引 CCD 给出的模式与「存活 path」。只有还留在 CCD 里的屏才有 path，
  /// 完全被系统摘掉的屏要靠注册表里的上次模式（见 capture）。
  struct ccd_index_t {
    bool ok { false };
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::map<std::string, std::tuple<int, int, int>> mode_by_name;
    std::map<std::string, std::size_t> path_by_name;
  };

  ccd_index_t
  ccd_index() {
    ccd_index_t index;
    ccd_view_t view;
    if (!ccd_query(kQdcAllPaths, view)) {
      return index;
    }
    index.ok = true;
    index.paths = view.paths;
    for (std::size_t i = 0; i < view.paths.size(); ++i) {
      const auto name { ccd_source_gdi_name(view.paths[i]) };
      if (name.empty()) {
        continue;
      }
      index.path_by_name[lower(name)] = i;
      int w { 0 };
      int h { 0 };
      int hz { 0 };
      if (ccd_path_mode(view, view.paths[i], w, h, hz)) {
        index.mode_by_name[lower(name)] = std::make_tuple(w, h, hz);
      }
    }
    return index;
  }

  /// 这块 GDI 屏背后还有没有「显示器记录」（EnumDisplayDevices 带 EDD_GET_DEVICE_INTERFACE_NAME）。
  /// 真屏被摘下来（SetDisplayConfig 置非 ACTIVE）时记录还在；只有幽灵残留项会没有。
  bool
  has_monitor_record(const std::wstring &device) {
    DISPLAY_DEVICEW mon {};
    mon.cb = sizeof(mon);
    if (!EnumDisplayDevicesW(device.c_str(), 0, &mon, EDD_GET_DEVICE_INTERFACE_NAME)) {
      return false;
    }
    return mon.DeviceID[0] != L'\0';
  }

  std::vector<screen_ex_t>
  capture(bool with_interface, bool include_detached = false) {
    std::vector<screen_ex_t> list;
    const auto ccd { include_detached ? ccd_index() : ccd_index_t {} };
    for (DWORD i = 0;; ++i) {
      DISPLAY_DEVICEW dd {};
      dd.cb = sizeof(dd);
      if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) {
        break;
      }
      const bool attached { (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0 };
      if (!attached && !include_detached) {
        continue;
      }
      screen_ex_t s;
      s.device = narrow(dd.DeviceName);
      s.attached = attached;
      if (attached) {
        DEVMODEW dm { new_devmode() };
        if (!EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) {
          continue;
        }
        s.w = static_cast<int>(dm.dmPelsWidth);
        s.h = static_cast<int>(dm.dmPelsHeight);
        s.hz = static_cast<int>(dm.dmDisplayFrequency);
        s.x = dm.dmPosition.x;
        s.y = dm.dmPosition.y;
        s.primary = dm.dmPosition.x == 0 && dm.dmPosition.y == 0;
        s.mode_src = "current";
      }
      else {
        // 被摘下来的屏：① CCD 里这条 path 的 targetInfo 原文 → ② 注册表里上次的模式 → ③ 都没有就 mode_ok=0
        const auto key { lower(s.device) };
        const auto ccd_hit { ccd.mode_by_name.find(key) };
        if (ccd.ok && ccd_hit != ccd.mode_by_name.end()) {
          s.w = std::get<0>(ccd_hit->second);
          s.h = std::get<1>(ccd_hit->second);
          s.hz = std::get<2>(ccd_hit->second);
          s.mode_src = "ccd";
        }
        else {
          DEVMODEW reg { new_devmode() };
          if (EnumDisplaySettingsW(dd.DeviceName, ENUM_REGISTRY_SETTINGS, &reg) && reg.dmPelsWidth > 0 && reg.dmPelsHeight > 0) {
            s.w = static_cast<int>(reg.dmPelsWidth);
            s.h = static_cast<int>(reg.dmPelsHeight);
            s.hz = static_cast<int>(reg.dmDisplayFrequency);
            s.mode_src = "registry";
          }
          else {
            s.mode_ok = false;
            s.mode_src = "unknown";
          }
        }
        // 0.3-42 实测（A 机 2026-12-15 15:2x）：全量枚举列出 15 条，其中 13 条是 0x0 的幽灵
        // （Zako / GameViewer 等虚拟适配器残留 + 我们自己那块已禁用的设备）。把它们写进快照，
        // 恢复时就会去「装回」13 块不存在的屏（屏数变多还当成功），所以：模式查不到的摘屏一律不记，
        // 只记「真被用过、有原模式」的屏。
        //
        // 0.3-42c B：光看注册表模式还不够，也不能只看 CCD 路径表 —— A 机实测 QDC_ALL_PATHS 里
        // 还给 \\.\DISPLAY3/4 留着两条非活动 path（带 2560x1600@180 的 target 模式），于是它们
        // 既「在路径表里」又有模式，被当成被摘下的真屏写进快照；恢复时去 ChangeDisplaySettingsEx
        // 装它们 → rc=-2 → 409 → needs_manual。
        // 真正能把「真屏被摘下来」和「幽灵残留项」分开的判据是显示器记录：
        // 真屏只是从桌面摘掉（SetDisplayConfig 清 ACTIVE），显示器记录还在；幽灵项背后没有显示器。
        if (!s.mode_ok) {
          BOOST_LOG(info) << "[VDD] skip ghost="sv << s.device << "（attached=0、不在 CCD 路径表、注册表也读不到模式，不写进会话快照）"sv;
          continue;
        }
        if (!has_monitor_record(dd.DeviceName)) {
          BOOST_LOG(info) << "[VDD] skip ghost="sv << s.device << "（attached=0、背后没有显示器记录：只剩残留注册表/CCD 模式，不写进会话快照）"sv;
          continue;
        }
        BOOST_LOG(info) << "[VDD] 快照记入摘屏 "sv << s.device << "（模式来源="sv << s.mode_src << "，"
                        << s.w << 'x' << s.h << '@' << s.hz << "，ccd 路径表命中="sv
                        << (ccd.path_by_name.find(key) != ccd.path_by_name.end() ? "yes"sv : "no"sv) << "）"sv;
        s.x = 0;
        s.y = 0;
        s.primary = false;
      }
      if (with_interface) {
        DISPLAY_DEVICEW mon {};
        mon.cb = sizeof(mon);
        if (EnumDisplayDevicesW(dd.DeviceName, 0, &mon, EDD_GET_DEVICE_INTERFACE_NAME)) {
          s.interface_path = narrow(mon.DeviceID);
        }
      }
      list.push_back(s);
    }
    if (include_detached) {
      std::ostringstream dbg;
      for (const auto &s : list) {
        dbg << ' ' << s.device << "(attached=" << (s.attached ? 1 : 0) << ",src=" << s.mode_src << ')';
      }
      BOOST_LOG(info) << "[VDD] 采集明细（含摘屏）n="sv << list.size() << ':' << dbg.str();
    }
    return list;
  }

  /// 回放一项的结果：每一项都必须落进下面四类之一，日志行数、计数才能对得上。
  /// 0.3-41 实测出现过「打了一条 rc=-1 的回放行，结果里回放项=0、跳过=0」——那正是
  /// 「失败被静默吞掉、还照样标 clean」的口径漏洞，这里定死语义。
  enum class replay_t { applied, unchanged, missing, own, failed };

  const char *
  disp_change_text(long rc) {
    switch (rc) {
      case DISP_CHANGE_SUCCESSFUL: return "成功";
      case DISP_CHANGE_RESTART: return "需要重启才生效（按失败处理）";
      case DISP_CHANGE_FAILED: return "驱动/系统拒绝该模式";
      case DISP_CHANGE_BADMODE: return "该模式不被支持";
      case DISP_CHANGE_NOTUPDATED: return "注册表写入失败";
      case DISP_CHANGE_BADFLAGS: return "调用标志非法";
      case DISP_CHANGE_BADPARAM: return "参数非法";
      case DISP_CHANGE_BADDUALVIEW: return "该设备不支持双屏模式";
      default: return "未知返回码";
    }
  }

  /// 回放一块屏。
  /// 语义：applied = rc=0 且真的提交了；unchanged = 当前已经是目标态，不发调用、不算失败；
  ///       failed = 调用被拒/需要重启，调用方必须把整个恢复判成失败。
  replay_t
  apply_screen(const screen_t &s) {
    DEVMODEW cur { new_devmode() };
    const bool have_cur { EnumDisplaySettingsW(widen(s.device).c_str(), ENUM_CURRENT_SETTINGS, &cur) == TRUE };
    if (have_cur) {
      const bool same_mode { static_cast<int>(cur.dmPelsWidth) == s.w && static_cast<int>(cur.dmPelsHeight) == s.h };
      const bool same_hz { s.hz <= 0 || static_cast<int>(cur.dmDisplayFrequency) == s.hz };
      const bool same_pos { static_cast<int>(cur.dmPosition.x) == s.x && static_cast<int>(cur.dmPosition.y) == s.y };
      const bool cur_primary { static_cast<int>(cur.dmPosition.x) == 0 && static_cast<int>(cur.dmPosition.y) == 0 };
      if (same_mode && same_hz && same_pos && cur_primary == s.primary) {
        BOOST_LOG(info) << "[VDD] 回放 "sv << s.device << " 无需变更（当前已是 "sv
                        << static_cast<int>(cur.dmPelsWidth) << 'x' << static_cast<int>(cur.dmPelsHeight)
                        << '@' << static_cast<int>(cur.dmDisplayFrequency) << " @("sv
                        << static_cast<int>(cur.dmPosition.x) << ',' << static_cast<int>(cur.dmPosition.y) << ')'
                        << (cur_primary ? " primary"sv : ""sv) << "）目标与之一致，不调用"sv;
        return replay_t::unchanged;
      }
    }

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
    if (rc == DISP_CHANGE_SUCCESSFUL) {
      BOOST_LOG(info) << "[VDD] 回放 "sv << s.device << " → "sv << s.w << 'x' << s.h << '@' << s.hz
                      << " @("sv << s.x << ',' << s.y << ')' << (s.primary ? " primary"sv : ""sv)
                      << " rc=0 已应用"sv;
      return replay_t::applied;
    }
    BOOST_LOG(warning) << "[VDD] 回放 "sv << s.device << " → "sv << s.w << 'x' << s.h << '@' << s.hz
                       << " @("sv << s.x << ',' << s.y << ')' << (s.primary ? " primary"sv : ""sv)
                       << " rc="sv << rc << " 失败（"sv << disp_change_text(rc) << "）"sv;
    return replay_t::failed;
  }

  long
  apply_all() {
    const auto rc { ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr) };
    BOOST_LOG(info) << "[VDD] 应用显示更改 rc="sv << rc;
    return rc;
  }

  /**
   * 快照正文 = 助手认的格式。0.3-42 T01：改成「全屏集合」——
   *   - 被关掉的屏（attached=0）也要有一行，否则独占一关屏，恢复时无从装回；
   *   - 宽高绝不写 0/0/0：真拿不到模式才 mode_ok=0 且宽高留空；
   *   - 头行补 screens_total= / screens_on=，at= / deviceState= / lastEnd= 语义不变。
   */
  std::string
  serialize_snapshot(const std::vector<screen_ex_t> &screens, const std::string &device_state,
                     const std::string &last_end = "dirty") {
    std::ostringstream os;
    std::size_t on { 0 };
    for (const auto &s : screens) {
      if (s.attached) {
        ++on;
      }
    }
    os << "at=" << now_stamp() << "\n";
    os << "deviceState=" << device_state << "\n";
    os << "lastEnd=" << last_end << "\n";
    os << "screens_total=" << screens.size() << "\n";
    os << "screens_on=" << on << "\n";
    for (const auto &s : screens) {
      os << "screen=" << s.device << '|';
      if (s.mode_ok) {
        os << s.w << '|' << s.h << '|' << s.hz;
      }
      else {
        os << "||";   // 模式未知：留空，不写 0（写 0 会被恢复链路当成「真模式 0x0」）
      }
      os << '|' << s.x << '|' << s.y << '|'
         << (s.attached ? (s.primary ? "primary" : "secondary") : "off")
         << "|attached=" << (s.attached ? 1 : 0)
         << "|mode_ok=" << (s.mode_ok ? 1 : 0) << "\n";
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
    bool attached { true };   ///< 旧快照没有这一列 → 按 attached=1 处理（向后兼容）
    bool mode_ok { true };    ///< 旧快照没有这一列 → 按 mode_ok=1 处理
  };

  int
  to_int_or_zero(const std::string &text) {
    if (text.empty()) {
      return 0;
    }
    try {
      return std::stoi(text);
    }
    catch (const std::exception &) {
      return 0;
    }
  }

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
      e.device = fields[0];
      e.w = to_int_or_zero(fields[1]);
      e.h = to_int_or_zero(fields[2]);
      e.hz = to_int_or_zero(fields[3]);
      e.x = to_int_or_zero(fields[4]);
      e.y = to_int_or_zero(fields[5]);
      e.primary = fields[6] == "primary";
      // 0.3-42 新列：attached= / mode_ok=。旧快照没有这两列 → 默认「挂着的、模式已知」。
      for (std::size_t i = 7; i < fields.size(); ++i) {
        if (fields[i].rfind("attached=", 0) == 0) {
          e.attached = fields[i] != "attached=0";
        }
        else if (fields[i].rfind("mode_ok=", 0) == 0) {
          e.mode_ok = fields[i] != "mode_ok=0";
        }
      }
      if (!e.mode_ok) {
        e.w = 0;
        e.h = 0;
        e.hz = 0;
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
  /// 0.3-42：演练模式（dryrun）。它不改任何拓扑，所以它的「恢复成功」不能拿来清人工标记
  /// （那会造出一个假绿灯：下次真独占时以为环境是干净的）。
  std::atomic_bool g_dryrun { false };
  std::string g_snapshot_text;
  std::string g_our_display;
  std::string g_target;

  /// 半开现场的硬门：非空表示「设备没收回禁用态」，此时不许开始采集。
  std::mutex g_block_mutex;
  std::string g_block_reason;

  void
  set_block(const std::string &reason) {
    std::lock_guard lock { g_block_mutex };
    g_block_reason = reason;
    BOOST_LOG(error) << "[VDD] 已置为不可开会话："sv << reason;
  }

  void
  clear_block() {
    std::lock_guard lock { g_block_mutex };
    if (!g_block_reason.empty()) {
      BOOST_LOG(info) << "[VDD] 解除不可开会话："sv << g_block_reason << "（设备已回到禁用态）"sv;
    }
    g_block_reason.clear();
  }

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

  // ---------- 0.3-42：配置读取（走 sunshine.conf，缺省用卡里定的默认值）----------
  std::string
  cfg_string(const std::string &key, const std::string &fallback) {
    const auto snapshot { config::get_config_snapshot() };
    if (!snapshot) {
      return fallback;
    }
    const auto it { snapshot->find(key) };
    return it == snapshot->end() || it->second.empty() ? fallback : it->second;
  }

  int
  cfg_int(const std::string &key, int fallback) {
    const auto raw { cfg_string(key, {}) };
    if (raw.empty()) {
      return fallback;
    }
    try {
      return std::stoi(raw);
    }
    catch (...) {
      BOOST_LOG(warning) << "[VDD] 配置 "sv << key << " 不是整数（"sv << raw << "），按默认 "sv << fallback << " 处理"sv;
      return fallback;
    }
  }

  /// 演练入口开关。默认 0：没开这个开关，任何 dryrun 请求都拒绝（防止线上被当成低配版独占用）。
  bool
  dev_mode() {
    return cfg_int("vdd_dev_mode", 0) == 1;
  }

  /// 客户端确认超时（看门狗）：默认 90s，最小 30s。
  int
  confirm_timeout_sec() {
    return std::max(30, cfg_int("vdd_confirm_timeout_sec", 90));
  }

  /// 助手硬上限：默认 600s，最小 30s；硬规则是必须严格大于看门狗，否则助手会先于看门狗恢复。
  int
  arm_deadline_sec() {
    return std::max(30, cfg_int("vdd_arm_deadline_sec", 600));
  }

  long long
  now_epoch() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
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
      { "blocked", session_block_reason() },
    };
    return out.dump();
  }

  bool
  armed() {
    return g_armed.load();
  }

  // ---------- 0.3-42 T04：确认 / 看门狗 / 心跳 ----------
  namespace {
    /// 客户端首帧到了没有。看门狗只在它为 false 时开枪。
    std::atomic_bool g_confirmed { false };
    /// 线程退出信号：restore 完成、或新一次 arm 抢占时置位。
    std::atomic_bool g_watchdog_stop { true };
    /// armedAt 原文，给日志用（watchdog 线索要能对上快照时间）。
    std::mutex g_watch_mutex;
    std::string g_armed_at;
    long long g_armed_epoch { 0 };

    std::string
    armed_at() {
      std::lock_guard lock { g_watch_mutex };
      return g_armed_at;
    }

    /// 0.3-42c F：交互会话里的热键守门进程（助手 --in-session hotkey-guard）收到
    /// Ctrl+Alt+Shift+F 后写这个标记；host 在看门狗线程里看见就自己跑一遍完整恢复。
    /// 为什么不让热键进程自己恢复：它在 session 1 只能改拓扑、写不了 host 日志，
    /// 而「热键触发 → 强制 restore」这条必须能在 host 日志里对上账。
    std::string
    hotkey_marker_path() {
      return assistant_root() + "\\hotkey.fired";
    }

    bool
    take_hotkey_marker() {
      std::error_code ec;
      const auto path { hotkey_marker_path() };
      if (!std::filesystem::exists(path, ec)) {
        return false;
      }
      std::filesystem::remove(path, ec);
      return true;
    }

    /**
     * 看门狗：prepare 成功 arm 之后开始数秒，客户端 confirm 到了就 disarm。
     * 只管「需要兜底」的档（dryrun / 将来的独占），扩展档不 arm（否则正常长会话第 90 秒会被误恢复）。
     * 这条线程同时兼职心跳：confirm 之后每 30s 给助手发一次，续它的硬上限，
     * 否则助手 600s 到点会把正在用的人踢下线。
     */
    void
    watchdog_loop(int timeout_sec, std::string at, long long epoch) {
      const auto deadline { epoch + timeout_sec };
      BOOST_LOG(warning) << "[VDD] watchdog: 已 arm（armedAt="sv << at << "，"sv << timeout_sec << "s 内等首帧确认）"sv;
      auto last_beat { now_epoch() };
      while (!g_watchdog_stop.load()) {
        if (!g_armed.load()) {
          BOOST_LOG(info) << "[VDD] watchdog: 会话已恢复，线程退出"sv;
          return;
        }
        if (take_hotkey_marker()) {
          BOOST_LOG(error) << "[VDD] hotkey: 用户强制恢复（交互会话内 Ctrl+Alt+Shift+F 已触发）"sv;
          g_watchdog_stop = true;
          (void) restore("hotkey");
          return;
        }
        const auto now { now_epoch() };
        if (g_confirmed.load()) {
          // 已确认：看门狗杀青，改当心跳泵
          if (now - last_beat >= 30) {
            const auto beat { pipe_call("heartbeat") };
            last_beat = now;
            if (beat.rfind("OK|", 0) != 0) {
              BOOST_LOG(warning) << "[VDD] heartbeat: 转发助手失败（"sv << beat << "），下一轮再试"sv;
            }
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(500));
          continue;
        }
        if (now >= deadline) {
          BOOST_LOG(error) << "[VDD] watchdog: "sv << timeout_sec << "s 未收到会话确认，强制恢复（armedAt="sv << at << ')';
          g_watchdog_stop = true;
          (void) restore("watchdog:timeout");
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
    }

    /// 每次 arm 都要先停掉上一轮的线程，避免两条看门狗互相打架（restore 两次）。
    void
    start_watchdog(int timeout_sec) {
      g_watchdog_stop = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      g_watchdog_stop = false;
      // 上一轮残留的热键标记必须先清掉：否则新会话一 arm 就会被上一次的按键误恢复
      {
        std::error_code ec;
        std::filesystem::remove(hotkey_marker_path(), ec);
      }
      {
        std::lock_guard lock { g_watch_mutex };
        g_armed_at = now_stamp();
        g_armed_epoch = now_epoch();
      }
      const auto at { armed_at() };
      const auto epoch { g_armed_epoch };
      std::thread { [timeout_sec, at, epoch] { watchdog_loop(timeout_sec, at, epoch); } }.detach();
    }

    /// 正常恢复/回滚后调用：线程看到 g_armed=false 会自己走。
    void
    stop_watchdog() {
      g_watchdog_stop = true;
    }
  }  // namespace

  outcome_t
  status() {
    std::lock_guard lock { g_mutex };

    // 半开/断开没修好时，状态接口直接说原因：客户端据此把「扩展虚拟屏」置灰，而不是点进去黑屏
    const auto block { session_block_reason() };
    if (!block.empty()) {
      auto o { fail("status", block) };
      o.detail = "扩展虚拟屏已置灰：先把设备收回禁用态或跑一遍安装器修复，再开会话";
      return o;
    }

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
    std::string manual_at;
    const bool manual { needs_manual(manual_at) };
    o.detail = "state=" + st.state + " display=" + (name.empty() ? "（未在桌面出现）" : name)
             + " deviceId=" + (id.empty() ? "（未解析）" : id)
             + " output_name=" + (output_name.empty() ? "（空）" : output_name)
             + " armed=" + (g_armed.load() ? "1" : "0")
             // 0.3-42 T02.5：客户端横幅只认这两个字段，别让它去猜文件在哪
             + " vdd_needs_manual=" + (manual ? "1" : "0")
             + " set_at=" + (manual ? manual_at : "none"s);
    return o;
  }

  outcome_t
  prepare_extend(int width, int height, int hz) {
    std::lock_guard lock { g_mutex };

    if (width <= 0 || height <= 0) {
      return fail("mode", "请求的分辨率无效 " + std::to_string(width) + "x" + std::to_string(height));
    }

    // 0) 半开现场先修：上次没收尾留下的残留就在这一次 prepare 里顺手清掉（这就是「跑修复」的动作）
    if (!session_block_reason().empty()) {
      BOOST_LOG(warning) << "[VDD] 检测到半开残留，先做一次修复性恢复："sv << session_block_reason();
      (void) restore_locked("repair:prepare");
      if (!session_block_reason().empty()) {
        auto o { fail("status", session_block_reason()) };
        o.detail = "请先跑修复（restore）把设备收回禁用态，再开会话";
        return o;
      }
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
    //    0.3-42 T01：这里必须把「被关掉的屏」（attached=0）一起记下来，否则独占一关屏就无从装回。
    const auto before { capture(true, true) };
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
        // 断开态救不回来时，别只说一句「启用失败」：把明确错误抬到 UI，并置灰扩展档
        if (reply.rfind("ERR|device_disconnected|", 0) == 0) {
          const auto text { reply.substr(std::strlen("ERR|device_disconnected|")) };
          BOOST_LOG(error) << "[VDD] 启用链路自愈失败（设备断开且三步都没救回来）："sv << text;
          set_block(text);
          auto o { fail("enable", text) };
          o.detail = "扩展虚拟屏已置灰：设备处于断开状态，跑安装器修复后重试";
          o.target = g_target;
          return o;
        }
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
    if (apply_screen(ours) == replay_t::failed || apply_all() != DISP_CHANGE_SUCCESSFUL) {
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
      BOOST_LOG(warning) << "[VDD] output_name 与当前设备不符：conf="sv << (current.empty() ? "（空）"sv : current)
                         << "，重算="sv << id << "（将写回 sunshine.conf，不静默使用错误值）"sv;
      config::update_config({ { "output_name", id } });
      config::video.output_name = id;
      const auto reread { read_output_name() };
      if (reread != id) {
        restore_locked("rollback:output_name");
        return fail("output_name", "写回 sunshine.conf 后复核仍不符：conf=" + (reread.empty() ? "（空）" : reread) + "，期望 " + id);
      }
      BOOST_LOG(info) << "[VDD] output_name 已写回 sunshine.conf 并复核通过：conf="sv << reread;
    }

    g_armed = true;
    g_confirmed = false;
    clear_block();

    // 0.3-42c A：真会话（extend）同样要 arm 看门狗、助手硬上限和交互会话里的热键守门。
    // 以前只有 dryrun 分支 arm，extend 会话一旦客户端没首帧就永远留在扩展态：
    // A 机实测 prepare 出 \\.\DISPLAY18 之后不 confirm，t+98s 仍 armed=1、屏不收回、日志一个字都没有。
    const auto arm_spec { std::to_string(confirm_timeout_sec()) + "|" + std::to_string(arm_deadline_sec()) };
    const auto arm_reply { pipe_call("arm", arm_spec) };
    BOOST_LOG(info) << "[VDD] 真会话下发助手 arm "sv << arm_spec << " → "sv << arm_reply;
    start_watchdog(confirm_timeout_sec());
    BOOST_LOG(info) << "[VDD] 会话准备完成：屏="sv << name << " "sv << width << 'x' << height << '@' << hz
                    << "，output_name="sv << id << "，主屏未改"sv;
    return ok("done", "屏=" + name + " " + std::to_string(width) + "x" + std::to_string(height) + "@" + std::to_string(hz)
                        + " output_name=" + id + " 主屏=物理屏（未改）");
  }

  // ---------- 0.3-42 T02：把「被关掉的屏」装回来 ----------

  /**
   * 只套模式、不改位置：装回来的屏在快照里 x/y 是 0（它当时压根不在桌面上），
   * 拿 0,0 去摆位会和主屏打架，所以这一步只给模式，位置交给系统按拓扑排。
   */
  replay_t
  apply_mode_only(const snapshot_entry_t &e) {
    if (!e.mode_ok || e.w <= 0 || e.h <= 0) {
      BOOST_LOG(info) << "[VDD] 回放 "sv << e.device << " 原模式未知（mode_ok=0），只装回不套模式"sv;
      return replay_t::unchanged;
    }
    DEVMODEW dm { new_devmode() };
    dm.dmPelsWidth = static_cast<DWORD>(e.w);
    dm.dmPelsHeight = static_cast<DWORD>(e.h);
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (e.hz > 0) {
      dm.dmDisplayFrequency = static_cast<DWORD>(e.hz);
      dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    const auto rc { ChangeDisplaySettingsExW(widen(e.device).c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr) };
    BOOST_LOG(info) << "[VDD] 回放 装回后套模式 "sv << e.device << " → "sv << e.w << 'x' << e.h << '@' << e.hz
                    << " rc="sv << rc << "（不改位置）"sv;
    return rc == DISP_CHANGE_SUCCESSFUL ? replay_t::applied : replay_t::failed;
  }

  /**
   * 把快照里 attached=0 的屏装回桌面。
   * ① 主路：SetDisplayConfig —— QDC_ALL_PATHS 取全路径，把目标 path 置 ACTIVE，其余原样。
   *    只用 SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_TOPOLOGY_SUPPLIED，绝不用 ALLOW_CHANGES。
   * ② 副路：CCD 里已经没有这条 path 的屏（被系统彻底摘掉），用快照模式调一次 ChangeDisplaySettingsEx 重挂。
   * ③ 复核：重新采集，数一数真回来了几块。回来不够就是失败，调用方不许报「已恢复」。
   * @return 真的重新挂到桌面上的块数
   */
  int
  attach_missing_screens(const std::vector<snapshot_entry_t> &entries, const std::string &our_name, std::string &note) {
    std::ostringstream os;
    std::vector<const snapshot_entry_t *> wanted;
    const auto on_now { capture(false) };
    for (const auto &e : entries) {
      if (e.attached) {
        continue;
      }
      if (!our_name.empty() && lower(e.device) == lower(our_name)) {
        continue;   // 我方虚拟屏不装回（马上要禁用）
      }
      const auto hit { std::find_if(on_now.begin(), on_now.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
      if (hit == on_now.end()) {
        wanted.push_back(&e);
      }
    }
    if (wanted.empty()) {
      note = "无需装回（快照里没有被摘下的屏，或它们已经挂着了）";
      return 0;
    }

    ccd_view_t view;
    if (!ccd_query(kQdcAllPaths, view)) {
      os << "① QueryDisplayConfig(QDC_ALL_PATHS) 失败";
    }
    else {
      std::vector<std::size_t> hit_idx;
      for (const auto *e : wanted) {
        for (std::size_t i = 0; i < view.paths.size(); ++i) {
          if (lower(ccd_source_gdi_name(view.paths[i])) == lower(e->device)) {
            hit_idx.push_back(i);
            break;
          }
        }
      }
      if (hit_idx.empty()) {
        os << "① SetDisplayConfig 跳过（CCD 里找不到这些屏的 path）";
      }
      else {
        for (const auto idx : hit_idx) {
          // ACTIVE 记在 path 上（DISPLAYCONFIG_PATH_INFO.flags），targetInfo 没有 flags 成员
          view.paths[idx].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        }
        const auto rc { SetDisplayConfig(static_cast<UINT32>(view.paths.size()), view.paths.data(),
                                         static_cast<UINT32>(view.modes.size()), view.modes.data(),
                                         kSdcApply | kSdcUseSupplied | kSdcTopologySupplied) };
        os << "① SetDisplayConfig rc=" << rc << " 目标=" << hit_idx.size();
        if (rc != ERROR_SUCCESS) {
          os << "（非 0，转 ② 逐块重挂）";
        }
      }
    }

    auto is_on = [](const std::vector<screen_ex_t> &list, const std::string &device) {
      return std::any_of(list.begin(), list.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(device); });
    };
    auto after { capture(false) };
    for (const auto *e : wanted) {
      if (is_on(after, e->device)) {
        continue;
      }
      if (!e->mode_ok || e->w <= 0 || e->h <= 0) {
        os << "；② " << e->device << " 原模式未知（mode_ok=0），无法重挂";
        continue;
      }
      DEVMODEW dm { new_devmode() };
      dm.dmPelsWidth = static_cast<DWORD>(e->w);
      dm.dmPelsHeight = static_cast<DWORD>(e->h);
      dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
      if (e->hz > 0) {
        dm.dmDisplayFrequency = static_cast<DWORD>(e->hz);
        dm.dmFields |= DM_DISPLAYFREQUENCY;
      }
      const auto rc { ChangeDisplaySettingsExW(widen(e->device).c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr) };
      os << "；② " << e->device << " ChangeDisplaySettingsEx rc=" << rc;
      if (rc == DISP_CHANGE_SUCCESSFUL) {
        (void) apply_all();
      }
      after = capture(false);
    }

    int attached { 0 };
    for (const auto *e : wanted) {
      if (is_on(after, e->device)) {
        ++attached;
      }
    }
    os << "；装回后 attached=" << attached << '/' << wanted.size();
    note = os.str();
    BOOST_LOG(info) << "[VDD] restore: 装回屏 "sv << note;
    return attached;
  }

  outcome_t
  restore(const std::string &why) {
    std::lock_guard lock { g_mutex };
    return restore_locked(why);
  }

  // ---------- 0.3-42 T04：确认 / 人工清标记 ----------

  outcome_t
  confirm(int session, const std::string &first_frame_at) {
    if (!g_armed.load()) {
      BOOST_LOG(warning) << "[VDD] confirm: 收到确认但当前未 armed（session="sv << session << "），忽略"sv;
      return fail("confirm", "当前没有 armed 的会话（可能已恢复，或还没 prepare）");
    }
    // 客户端已经有首帧了，这是事实：哪怕转发助手失败，看门狗也必须 disarm，否则会在第 90 秒把
    // 一个正常会话的屏给恢复掉（v2 评审里那条硬伤）。
    g_confirmed = true;

    std::string reply;
    for (int i = 0; i < 3; ++i) {
      reply = pipe_call("confirm", std::to_string(session) + "|" + first_frame_at);
      if (reply.rfind("OK|", 0) == 0) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (reply.rfind("OK|", 0) != 0) {
      BOOST_LOG(error) << "[VDD] confirm: 转发助手失败 "sv << reply << "，看门狗已 disarm，助手 deadline 仍生效（"sv
                       << arm_deadline_sec() << "s），风险已记录"sv;
      auto o { ok("confirm", "看门狗已 disarm（转发助手失败，助手硬上限仍在）") };
      o.detail = reply;
      return o;
    }
    BOOST_LOG(info) << "[VDD] confirm: 会话 "sv << session << " 首帧已到（"sv << first_frame_at
                    << "），看门狗已 disarm，助手硬上限已续"sv;
    return ok("confirm", "看门狗已 disarm，助手确认已收到");
  }

  outcome_t
  clear_manual(const std::string &reason, bool local_token_ok) {
    if (reason.empty()) {
      return fail("clear-manual", "理由不能为空（这条要原样进日志）");
    }
    // 0.3-42c E：两条通道并列，任一满足即可。只留 dev_mode 那一条时，vdd_dev_mode 一旦从 conf
    // 删掉（现在就是删掉的），标记落下来就再也清不掉了 —— v6 实测 409 ERR|dev_mode_required。
    if (!local_token_ok && !dev_mode()) {
      BOOST_LOG(error) << "[VDD] clear-manual 被拒：既不是回环 + 本地 token，也没有 vdd_dev_mode=1"sv;
      return fail("clear-manual", "ERR|dev_mode_required: 网页/接口清标记需要本地 token 或 vdd_dev_mode=1");
    }
    BOOST_LOG(info) << "[VDD] clear-manual 放行（"sv << (local_token_ok ? "本地 token" : "vdd_dev_mode=1") << "）reason="sv << reason;
    clear_needs_manual("manual API reason=" + reason);
    return ok("clear-manual", "人工标记已清（reason=" + reason + "）");
  }

  // ---------- 0.3-42 T03 + T04：按 mode 分派的准备入口 ----------

  outcome_t
  prepare(const std::string &raw_mode, int width, int height, int hz) {
    auto mode { raw_mode };
    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (mode.empty()) {
      mode = "extend";
    }

    if (mode == "physlock" || mode == "exclusive") {
      // T03.2：两条错误必须可区分——资格不过报 no_interactive_session，资格过了报 unsupported。
      const auto probe { pipe_call("check_session") };
      if (probe.rfind("OK|", 0) != 0) {
        BOOST_LOG(error) << "[VDD] 独占资格闸门未过（mode="sv << mode << " step=session）："sv << probe;
        auto o { fail("session", probe) };
        o.detail = "目标机没有已登录的桌面会话，独占类模式不可用";
        return o;
      }
      BOOST_LOG(error) << "[VDD] 独占资格闸门已过但本卡不实现（mode="sv << mode << " step=unsupported，"sv << probe << ')';
      return fail("unsupported", "ERR|unsupported: 独占模式未在本卡开工");
    }

    if (mode == "dryrun") {
      if (!dev_mode()) {
        BOOST_LOG(error) << "[VDD] dryrun 被拒：vdd_dev_mode=0"sv;
        return fail("dryrun", "ERR|dryrun_disabled: 演练模式未开启（vdd_dev_mode=0）");
      }
      const int timeout { confirm_timeout_sec() };
      const int deadline { arm_deadline_sec() };
      if (deadline <= timeout) {
        BOOST_LOG(error) << "[VDD] dryrun 被拒：deadline="sv << deadline << "s 不大于看门狗 "sv << timeout << "s"sv;
        return fail("dryrun", "ERR|deadline_not_greater_than_watchdog（deadline=" + std::to_string(deadline)
                               + "s，看门狗=" + std::to_string(timeout) + "s）");
      }
      {
        std::lock_guard lock { g_mutex };
        g_dryrun = false;   // 采快照期间别让 restore 走演练短路
        const auto before { capture(true, true) };
        if (before.empty()) {
          return fail("snapshot", "交互会话采集到 0 块屏，拒绝产出空快照");
        }
        g_snapshot_text = serialize_snapshot(before, "dryrun");
        int on { 0 };
        for (const auto &s : before) {
          if (s.attached) {
            ++on;
          }
        }
        BOOST_LOG(warning) << "[VDD] dryrun: 演练模式（不改任何拓扑）屏数="sv << on << '/' << before.size()
                           << "，看门狗 "sv << timeout << "s（vdd_confirm_timeout_sec），助手硬上限 "sv << deadline << "s"sv;
      }
      g_dryrun = true;
      // 0.3-42 返工：演练标志必须一起下发。否则助手不知道自己在演练，到期照样真装回真改屏
      // （上一版就是漏了这一句，V4 只有手工走管道才算演练，产品路径没通）。
      const auto arm_spec { std::to_string(timeout) + "|" + std::to_string(deadline) + "|dryrun" };
      const auto arm { pipe_call("arm", arm_spec) };
      BOOST_LOG(warning) << "[VDD] dryrun: 下发助手 arm "sv << arm_spec << " → "sv << arm;
      const auto hg { arm.find("hotkey_guard=unavailable") != std::string::npos ? "unavailable"s : "ok"s };
      g_armed = true;
      g_confirmed = false;
      start_watchdog(timeout);
      BOOST_LOG(warning) << "[VDD] dryrun: 状态机已 armed（助手="sv << arm << "，hotkey_guard="sv << hg << "）"sv;
      auto o { ok("done", "演练：已 armed（不改任何拓扑）看门狗=" + std::to_string(timeout) + "s") };
      o.detail = "mode=dryrun assistant=" + arm + " hotkey_guard=" + hg;
      return o;
    }

    if (mode == "extend") {
      // 扩展档不查会话资格：它不关物理屏，没资格风险（v3 评审定的口径）
      return prepare_extend(width, height, hz);
    }

    BOOST_LOG(error) << "[VDD] 未知 mode："sv << raw_mode;
    return fail("mode", "未知 mode：" + raw_mode + "（只支持 extend / physlock / exclusive / dryrun）");
  }

  /// 内部实现：调用方必须已经持有 g_mutex。
  /// prepare_extend 的失败路径就在锁内走这里——绝对不能再抢同一把锁（std::mutex 不可重入，
  /// 会把自己锁死：0.3-41 收尾第一次实测 hz=999 就是这么挂住的，请求 90 秒超时、设备留在启用态）。
  outcome_t
  restore_locked(const std::string &why) {

    // 0.3-42：演练模式一律不动拓扑。它的作用是验证「兜底链路会不会被触发、日志对不对」，
    // 一旦它真去改屏，演练就变成了新的黑屏风险。所以这里最早返回。
    if (g_dryrun.load()) {
      BOOST_LOG(warning) << "[VDD] dryrun: 演练模式，跳过全部拓扑操作（why="sv << why << "），屏与设备一律不动"sv;
      g_armed = false;
      g_confirmed = false;
      stop_watchdog();
      auto o { ok("restore", "演练模式：兜底链路已触发，未改动任何显示拓扑") };
      o.detail = "dryrun=1 why=" + why;
      return o;
    }

    // 0.3-42c D：恢复一律以「磁盘快照」为准。以前只用进程内存里的会话快照，把磁盘快照改干净
    // 也不生效，只能重启 host 才回到 200 —— 内存与磁盘必须自洽，磁盘是唯一基线。
    {
      const auto disk { snapshot_from_assistant() };
      if (!disk.empty()) {
        g_snapshot_text = disk;
      }
    }
    if (g_snapshot_text.empty()) {
      g_snapshot_text = snapshot_from_assistant();
    }

    // 0.3-42c D：空转 restore 幂等。没有 armed 的会话、设备已经回到禁用态时，这条请求只做
    // 「现状复核」：不装回任何屏、不写 needs_manual、不动 lastEnd，连调几次都返回 200 且状态不变。
    // 以前这种请求照样跑全套复核，然后拿旧内存快照判「恢复失败」→ 写 needs_manual，
    // 于是标记一落，客户端横幅再也回不来（v6 实测三次 409）。
    if (!g_armed.load()) {
      const auto st_idle { assistant_status() };
      if (st_idle.reachable && st_idle.state == "disabled") {
        const auto idle_entries { parse_snapshot(g_snapshot_text) };
        int idle_want { 0 };
        for (const auto &e : idle_entries) {
          if (e.attached) {
            ++idle_want;
          }
        }
        const auto idle_now { capture(false, true) };
        int idle_on { 0 };
        for (const auto &s : idle_now) {
          if (s.attached) {
            ++idle_on;
          }
        }
        const auto last_end { g_snapshot_text.find("lastEnd=clean") != std::string::npos ? "clean"s : "dirty"s };
        // 现状与快照的「挂着哪些屏」逐块对得上 = 桌面本来就是快照要的样子：顺手把基线对齐成 clean，
        // 否则一条 dirty 会永远挂在那里（启动自检每次都会来问一遍）。对不上就原样留着，不猜、不装回。
        bool matched { !idle_entries.empty() };
        std::string mismatch;
        for (const auto &e : idle_entries) {
          const auto hit { std::find_if(idle_now.begin(), idle_now.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
          const bool actual { hit != idle_now.end() && hit->attached };
          if (actual != e.attached) {
            matched = false;
            mismatch += e.device + "；";
          }
        }
        for (const auto &s : idle_now) {
          const auto known { std::any_of(idle_entries.begin(), idle_entries.end(), [&](const snapshot_entry_t &e) { return lower(e.device) == lower(s.device); }) };
          if (s.attached && !known) {
            matched = false;
            mismatch += s.device + "（快照里没有）；";
          }
        }
        std::string align_note { matched ? "（现状与快照逐块一致，基线已是 " + last_end + "，无需重写）"
                                         : "（现状与快照对不上，基线保持 " + last_end + "，不装回也不写标记：" + mismatch + "）" };
        if (matched && last_end == "dirty") {
          const auto state_idle { st_idle.state };
          const auto fresh { serialize_snapshot(idle_now, state_idle, "clean") };
          const auto write { pipe_call("snapshot", base64_encode(fresh)) };
          const auto reread { snapshot_file_text() };
          const bool clean { reread.find("lastEnd=clean") != std::string::npos };
          if (write.rfind("OK|", 0) == 0 && clean) {
            g_snapshot_text = fresh;
            align_note = "（现状与快照逐块一致，基线已对齐 lastEnd=clean，at 刷新为 " + now_stamp() + "）";
            BOOST_LOG(info) << "[VDD] restore: 空转复核通过，快照基线已对齐 clean（屏数="sv << idle_now.size() << "）"sv;
          }
          else {
            align_note = "（现状与快照一致但基线没能重写：" + write + "，保留 " + last_end + "）";
          }
        }
        BOOST_LOG(info) << "[VDD] restore: 空转复核（why="sv << why << "，armed=0，state=disabled）不装回、不写 needs_manual；"
                        << "桌面屏数="sv << idle_on << '/' << idle_want << "（当前采集 "sv << idle_now.size()
                        << " 条），快照 lastEnd="sv << last_end << align_note;
        auto o { ok("restore", "空转复核：设备已禁用、没有 armed 的会话，未做任何装回/回放") };
        o.detail = "armed=0 state=disabled 桌面屏数=" + std::to_string(idle_on) + "/" + std::to_string(idle_want)
                 + " 采集=" + std::to_string(idle_now.size()) + " lastEnd=" + last_end + " why=" + why;
        return o;      }
    }

    const auto entries { parse_snapshot(g_snapshot_text) };
    const auto present { capture(false) };
    const auto our_name { g_our_display };
    // 责任矩阵：拓扑/分辨率/位置只能由交互会话回放。服务在 session 0 时 EnumDisplayDevices 返回 0 块屏
    // （0.3-41 已证），据此判定「没有可用的交互会话」，别把 0 块屏当失败去报警。
    const bool headless { present.empty() };

    // 0.3-42 T02：恢复顺序固定 装回屏 → 套模式 → apply_all → 复核。
    // 装回必须排最前面：已从桌面摘下来的屏，ChangeDisplaySettingsEx 改不动，只有 SetDisplayConfig 能拉回来。
    int attach_total { 0 };
    for (const auto &e : entries) {
      if (!e.attached) {
        ++attach_total;
        // 我方虚拟屏不算「被摘下的物理屏」：它本来就要禁用
        if (!our_name.empty() && lower(e.device) == lower(our_name)) {
          --attach_total;
        }
      }
    }
    std::string attach_note { "跳过（当前没有交互会话，拓扑回放做不了）" };
    int attach_ok { 0 };
    if (!headless && attach_total > 0) {
      attach_ok = attach_missing_screens(entries, our_name, attach_note);
    }
    const auto present_now { headless ? std::vector<screen_ex_t> {} : capture(false) };

    // 回放计数：一条回放行 = 一项。applied / unchanged / missing / own / failed 五类之和必须等于行数，
    // 不许再出现「有一条回放行，但回放项=0」这种对不上的账（0.3-41 真机日志里就出现过）。
    struct replay_stat_t {
      int lines { 0 };
      int applied { 0 };
      int unchanged { 0 };
      int missing { 0 };
      int own { 0 };
      int failed { 0 };
    };
    replay_stat_t replay;
    bool commit_failed { false };
    long commit_rc { DISP_CHANGE_SUCCESSFUL };

    if (!headless) {
      // 装回来的屏：先只套模式（位置交给系统按拓扑排），失败照样计数，不许当成功
      if (attach_ok > 0) {
        for (const auto &e : entries) {
          if (e.attached) {
            continue;
          }
          if (!our_name.empty() && lower(e.device) == lower(our_name)) {
            continue;
          }
          const auto hit { std::find_if(present_now.begin(), present_now.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
          if (hit == present_now.end()) {
            continue;
          }
          ++replay.lines;
          if (apply_mode_only(e) == replay_t::failed) {
            ++replay.failed;
          }
          else {
            ++replay.applied;
          }
        }
      }
      for (const auto &e : entries) {
        if (!e.attached) {
          // 快照里本来就关着的屏：装回由 attach_missing_screens 负责，这里不摆位
          if (!our_name.empty() && lower(e.device) == lower(our_name)) {
            ++replay.lines;
            ++replay.own;
          }
          continue;
        }
        if (!our_name.empty() && lower(e.device) == lower(our_name)) {
          // 我方那块马上要禁用，不给它摆位；但必须留一行，免得账对不上
          BOOST_LOG(info) << "[VDD] 回放 跳过 "sv << e.device << "（我方虚拟屏，即将禁用，不摆位）"sv;
          ++replay.lines;
          ++replay.own;
          continue;
        }
        const auto hit { std::find_if(present_now.begin(), present_now.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
        if (hit == present_now.end()) {
          BOOST_LOG(info) << "[VDD] 回放 跳过 "sv << e.device << "（快照里有这块屏，当前桌面上没有）"sv;
          ++replay.lines;
          ++replay.missing;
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
        ++replay.lines;
        switch (apply_screen(s)) {
          case replay_t::applied: ++replay.applied; break;
          case replay_t::unchanged: ++replay.unchanged; break;
          case replay_t::failed: ++replay.failed; break;
          default: break;
        }
      }
      if (replay.applied > 0) {
        commit_rc = apply_all();
        commit_failed = commit_rc != DISP_CHANGE_SUCCESSFUL;
        if (commit_failed) {
          BOOST_LOG(warning) << "[VDD] 应用显示更改 rc="sv << commit_rc << " 失败（"sv
                             << disp_change_text(commit_rc) << "），本批回放没有真正落地"sv;
        }
      }
      else if (replay.lines > 0 && replay.failed == 0) {
        BOOST_LOG(info) << "[VDD] 本批回放无需提交（应用=0，无需变更="sv << replay.unchanged
                        << "，跳过="sv << (replay.missing + replay.own) << "）"sv;
      }
    }

    auto disable_reply { pipe_call("disable_our_vdd") };
    bool disabled { disable_reply.rfind("OK|", 0) == 0 };
    std::string host_fallback_note;
    if (!disabled && headless) {
      // 助手不可用（或管道断了）时的兜底：设备态由宿主自己收回，仍按「记录 + 硬件ID」双校验
      const auto f { host_fallback_device_state() };
      disabled = f.satisfied;
      host_fallback_note = f.detail;
      disable_reply = (f.acted ? "宿主兜底：" : "宿主复核：") + f.detail;
    }

    // 复核
    int problem { -1 };
    if (headless) {
      const auto instance { recorded_instance_id() };
      problem = instance.empty() ? -1 : device_problem_code(instance);
    }
    const auto now { headless ? std::vector<screen_ex_t> {} : capture(false, true) };
    const auto primary_now { std::find_if(now.begin(), now.end(), [](const screen_ex_t &s) { return s.primary && s.attached; }) };
    const auto primary_snap { std::find_if(entries.begin(), entries.end(), [](const snapshot_entry_t &e) { return e.primary; }) };
    int want_on { 0 };
    int now_on { 0 };
    for (const auto &e : entries) {
      if (e.attached) {
        ++want_on;
      }
    }
    for (const auto &s : now) {
      if (s.attached) {
        ++now_on;
      }
    }
    // 0.3-42 T02：复核口径 = 屏数 + 每块 attached + 主屏唯一，三条全过才算真恢复。
    // 逐块比对，多出来的屏同样算失败（不许把「屏数变多」当成功）。
    std::string attached_mismatch;
    if (!headless) {
      for (const auto &e : entries) {
        if (!our_name.empty() && lower(e.device) == lower(our_name)) {
          continue;
        }
        const auto hit { std::find_if(now.begin(), now.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
        const bool actual { hit != now.end() && hit->attached };
        if (actual != e.attached) {
          attached_mismatch += e.device + (e.attached ? " 期望 attached=1 实际 0；"s : " 期望 attached=0 实际 1；"s);
        }
      }
    }
    const bool count_ok { static_cast<int>(now_on) == want_on };
    const bool attached_ok { attached_mismatch.empty() };
    const bool primary_ok { primary_snap == entries.end() || (primary_now != now.end() && lower(primary_now->device) == lower(primary_snap->device)) };
    const bool attach_ok_all { attach_ok >= attach_total };

    g_armed = false;
    // 0.3-42：恢复一结束，看门狗和心跳泵都该收摊（否则下一轮会话会被上一轮的心跳搅浑）
    g_confirmed = false;
    stop_watchdog();

    bool verified { false };
    std::string success_text;
    std::string success_detail;
    if (headless) {
      // 无人登录：设备态必须回到快照（problem=22 即禁用），拓扑回放做不到就明说，不许冒充成功
      verified = problem == 22;
      if (verified) {
        success_text = "设备态已恢复（why=" + why + "，problem=" + std::to_string(problem) + "，目标=" + recorded_instance_id()
                     + "）；当前无交互会话，显示回放未完成（拓扑/分辨率/主屏待交互会话启动后回放）"
                     + (host_fallback_note.empty() ? "" : "；" + host_fallback_note);
        success_detail = "problem=" + std::to_string(problem) + " 设备=" + disable_reply;
      }
    }
    else {
      // failed==0 与 commit 成功是硬条件：回放真要动却动不了，就不许当「已恢复」。
      // 0.3-42 追加：被摘下的屏必须全部装回（attach_ok == attach_total），attached 逐块对得上。
      verified = disabled && count_ok && attached_ok && primary_ok && replay.failed == 0 && !commit_failed && attach_ok_all;
      if (verified) {
        success_text = "已恢复（why=" + why + "，屏数=" + std::to_string(now_on) + "/" + std::to_string(want_on)
                     + "，主屏=" + (primary_now != now.end() ? primary_now->device : "无"s)
                     + "，装回=" + std::to_string(attach_ok) + "/" + std::to_string(attach_total)
                     + "，回放行=" + std::to_string(replay.lines) + "（应用=" + std::to_string(replay.applied)
                     + "，无需变更=" + std::to_string(replay.unchanged) + "，失败=" + std::to_string(replay.failed)
                     + "，未找到=" + std::to_string(replay.missing) + "，跳过我方=" + std::to_string(replay.own)
                     + "），设备=" + disable_reply + "）";
        success_detail = "屏数=" + std::to_string(now_on) + "/" + std::to_string(want_on)
                       + " 主屏=" + (primary_now != now.end() ? primary_now->device : "无"s)
                       + " 装回=" + std::to_string(attach_ok) + "/" + std::to_string(attach_total)
                       + " 回放行=" + std::to_string(replay.lines) + " 应用=" + std::to_string(replay.applied)
                       + " 无需变更=" + std::to_string(replay.unchanged) + " 设备=" + disable_reply
                       + (attach_note.empty() ? "" : "；装回：" + attach_note);
      }
    }

    if (verified) {
      if (headless) {
        BOOST_LOG(warning) << "[VDD] 会话恢复结果："sv << success_text;
      }
      else {
        BOOST_LOG(info) << "[VDD] 会话恢复结果："sv << success_text;
        // 0.3-42c C：恢复复核全过之后，把磁盘快照重写成「恢复后的现状」。
        // 以前只把 lastEnd 翻 clean、正文还是「摘屏快照」，于是留下「快照记着摘屏 + clean」这种
        // 自相矛盾的基线，下一轮 restore 必然误判（v6 实测就是这么来的）。
        const auto state_now { assistant_status() };
        const auto fresh { serialize_snapshot(now, state_now.reachable ? state_now.state : "disabled"s, "clean") };
        const auto write { pipe_call("snapshot", base64_encode(fresh)) };
        g_snapshot_text = fresh;
        const auto reread { snapshot_file_text() };
        const bool clean { reread.find("lastEnd=clean") != std::string::npos };
        const bool total_ok { reread.find("screens_total=" + std::to_string(now.size())) != std::string::npos };
        if (write.rfind("OK|", 0) == 0 && clean && total_ok) {
          BOOST_LOG(info) << "[VDD] 快照已按恢复后现状重写并回读确认（"sv << now_stamp() << "，首行="sv
                          << reread.substr(0, reread.find('\n')) << "，屏数="sv << now.size()
                          << "，lastEnd=clean）"sv;
        }
        else {
          BOOST_LOG(warning) << "[VDD] 快照重写未能确认（write="sv << write << "，回读 lastEnd=clean? "sv
                             << (clean ? "yes"sv : "no"sv) << "，screens_total 对得上? "sv
                             << (total_ok ? "yes"sv : "no"sv) << "），保留 dirty 供下次自检重试"sv;
        }
        // 会话真收尾了：把助手的硬上限一起放掉，别让它在 600s 后再自己恢复一遍
        const auto disarm { pipe_call("disarm") };
        BOOST_LOG(info) << "[VDD] 会话已收尾，助手 disarm → "sv << disarm;
      }
      auto o { ok("restore", headless ? "设备态已恢复；当前无交互会话，显示回放未完成" : "已恢复") };
      o.detail = success_detail;
      // 0.3-42 T02.5：只有真跑完拓扑复核的恢复才清人工标记；dryrun 一律不碰（假绿灯）。
      if (!g_dryrun.load()) {
        clear_needs_manual("restore 复核全过");
      }
      return o;
    }

    std::string why_fail;
    if (!disabled) {
      why_fail += "禁用设备失败：" + disable_reply + "；";
    }
    if (headless) {
      why_fail += "无交互会话且设备态回不到禁用（problem=" + std::to_string(problem) + "）；";
    }
    else {
      if (replay.failed > 0) {
        why_fail += "回放失败 " + std::to_string(replay.failed) + " 项（目标模式没能落到桌面上）；";
      }
      if (commit_failed) {
        why_fail += "应用显示更改失败（rc=" + std::to_string(commit_rc) + "，" + disp_change_text(commit_rc) + "）；";
      }
      if (!count_ok) {
        why_fail += "屏数=" + std::to_string(now_on) + " 与快照 " + std::to_string(want_on) + " 不一致；";
      }
      if (!attach_ok_all) {
        why_fail += "装回屏 " + std::to_string(attach_ok) + "/" + std::to_string(attach_total) + "（" + attach_note + "）；";
      }
      if (!attached_ok) {
        why_fail += "attached 逐块对不上：" + attached_mismatch;
      }
      if (!primary_ok) {
        why_fail += "主屏不是快照里的那块；";
      }
    }
    // 去掉尾部多余的「；」（上面每段都以分号结尾，最后一段不该再带一个）
    while (why_fail.size() >= 3 && why_fail.compare(why_fail.size() - 3, 3, "；") == 0) {
      why_fail.erase(why_fail.size() - 3);
    }
    BOOST_LOG(error) << "[VDD] 会话恢复结果：恢复失败（why="sv << why << "）："sv << why_fail
                     << "；快照保留 dirty，服务不静默"sv;
    if (!disabled) {
      const auto instance { recorded_instance_id() };
      set_block("虚拟屏未能恢复，请跑修复（会话结束未收回设备：" + (instance.empty() ? "记录缺失" : instance) + "）");
    }
    // 0.3-42 T02.4：失败即停手，不承诺自动补救；但必须留下看得见的标记，让客户端横幅和人工都看得见。
    if (!g_dryrun.load()) {
      mark_needs_manual("restore 失败（why=" + why + "）：" + why_fail);
    }
    auto o { fail("restore", "恢复失败：" + why_fail) };
    o.detail = disable_reply;
    return o;
  }

  bool
  startup_recover() {
    // 开机时 host 常常比助手早几十毫秒（实测 host 33.960 / 助手 33.993 / host 自检 34.505），
    // 所以这里必须有界等一会儿，不能一句「读不到快照」就静默放过（那正是 0.3-41 的 [A] 缺陷）。
    const auto probe { probe_snapshot_with_retry() };

    if (probe.kind == probe_kind_t::unreachable) {
      BOOST_LOG(warning) << "[VDD] 启动自检：15s 内连不上虚拟屏助手（"sv << probe.raw << "），降级：宿主只兜底设备态"sv;
      const auto f { host_fallback_device_state() };
      if (f.satisfied) {
        BOOST_LOG(warning) << "[VDD] 助手不可用，已由宿主兜底："sv << f.detail
                           << "；拓扑/分辨率/主屏无法在 session 0 回放，等交互会话启动后回放"sv;
        clear_block();
      }
      else {
        BOOST_LOG(error) << "[VDD] 助手不可用，宿主兜底也没成功："sv << f.detail;
        set_block("虚拟屏未能恢复，请跑修复（助手不可用，且宿主没能把 " + std::string { "ROOT\\DISPLAY\\0002" }
                  + " 收回禁用态）；在修复前不会开始任何会话的采集");
      }
      return f.satisfied;
    }

    if (probe.kind == probe_kind_t::no_snapshot) {
      BOOST_LOG(info) << "[VDD] 启动自检：助手在线，但从未写过快照（无残留），不做恢复"sv;
      return false;
    }

    if (probe.kind != probe_kind_t::ok) {
      BOOST_LOG(warning) << "[VDD] 启动自检：读快照失败（"sv << probe.raw << "），降级：宿主只兜底设备态"sv;
      const auto f { host_fallback_device_state() };
      if (f.satisfied) {
        BOOST_LOG(warning) << "[VDD] 已由宿主兜底："sv << f.detail;
        clear_block();
      }
      else {
        BOOST_LOG(error) << "[VDD] 宿主兜底失败："sv << f.detail;
        set_block("虚拟屏未能恢复，请跑修复（读不到快照且宿主没能把设备收回禁用态）");
      }
      return f.satisfied;
    }

    if (probe.text.find("lastEnd=dirty") == std::string::npos) {
      const auto at { probe.text.substr(0, probe.text.find('\n')) };
      BOOST_LOG(info) << "[VDD] 启动自检：上次会话以正常结束收尾（lastEnd=clean，"sv << at
                      << "），不做恢复，也不写任何状态"sv;
      return false;
    }

    BOOST_LOG(warning) << "[VDD] 启动自检：发现上次会话没有正常收尾（lastEnd=dirty），按快照恢复"sv;
    {
      std::lock_guard lock { g_mutex };
      if (g_snapshot_text.empty()) {
        g_snapshot_text = probe.text;
      }
    }

    /* 0.3-42 T02.4：自检只做守卫，不做装回。
       快照里有 attached=0 的屏 → 说明上次是「真关了物理屏」没收尾，这种现场自动装回风险更大
       （模式/EDID 可能已经变了），所以只置人工标记 + 把设备态收回去，屏幕等人确认。
       这一条也是「不许把下次开机自检会处理当兜底」那款约束的落地。 */
    int attached_off { 0 };
    for (const auto &e : parse_snapshot(probe.text)) {
      if (!e.attached) {
        ++attached_off;
      }
    }
    if (attached_off > 0) {
      BOOST_LOG(error) << "[VDD] startup: 检测到上次独占未收尾（attached_off="sv << attached_off
                       << "），不自动装回，等人工"sv;
      mark_needs_manual("startup: 上次会话未收尾，有 " + std::to_string(attached_off) + " 块屏没装回");
      const auto device_only { pipe_call("restore") };
      BOOST_LOG(warning) << "[VDD] startup: 只收设备态（"sv << device_only
                         << "），屏幕装回按本卡约定排进 0.3-43，不做自动补救"sv;
      if (device_only.rfind("OK|", 0) == 0) {
        clear_block();
      }
      return false;
    }

    const auto r { restore("startup:dirty") };
    if (!r.ok) {
      BOOST_LOG(error) << "[VDD] 启动自检：恢复失败："sv << r.error;
      // 恢复失败时再看设备到底收回来没有：收回来了就不拦会话，没收回来才拦
      const auto instance { recorded_instance_id() };
      if (!instance.empty() && !device_connected(instance)) {
        // 1167 现场（pnputil 报 Disconnected）：不是「忘了收回禁用」，而是设备连不上、启用被 1167 挡住
        set_block("虚拟显示设备处于断开状态，请跑安装器修复（" + instance + "）");
      }
      else if (!instance.empty() && device_problem_code(instance) != 22) {
        set_block("虚拟屏未能恢复，请跑修复（设备仍在启用态：" + instance + "）");
      }
    }
    else {
      clear_block();
    }
    return r.ok;
  }

  std::string
  session_block_reason() {
    std::lock_guard lock { g_block_mutex };
    return g_block_reason;
  }

  bool
  device_disabled_now() {
    const auto instance { recorded_instance_id() };
    return !instance.empty() && instance_is_ours(instance) && device_problem_code(instance) == 22;
  }
}  // namespace sml::vdd_extend



