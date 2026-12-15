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
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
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
    clear_block();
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
    // 责任矩阵：拓扑/分辨率/位置只能由交互会话回放。服务在 session 0 时 EnumDisplayDevices 返回 0 块屏
    // （0.3-41 已证），据此判定「没有可用的交互会话」，别把 0 块屏当失败去报警。
    const bool headless { present.empty() };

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
      for (const auto &e : entries) {
        if (!our_name.empty() && lower(e.device) == lower(our_name)) {
          // 我方那块马上要禁用，不给它摆位；但必须留一行，免得账对不上
          BOOST_LOG(info) << "[VDD] 回放 跳过 "sv << e.device << "（我方虚拟屏，即将禁用，不摆位）"sv;
          ++replay.lines;
          ++replay.own;
          continue;
        }
        const auto hit { std::find_if(present.begin(), present.end(), [&](const screen_ex_t &s) { return lower(s.device) == lower(e.device); }) };
        if (hit == present.end()) {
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
    const auto now { headless ? std::vector<screen_ex_t> {} : capture(false) };
    const auto primary_now { std::find_if(now.begin(), now.end(), [](const screen_ex_t &s) { return s.primary; }) };
    const auto primary_snap { std::find_if(entries.begin(), entries.end(), [](const snapshot_entry_t &e) { return e.primary; }) };
    const bool count_ok { static_cast<int>(now.size()) == static_cast<int>(entries.size()) };
    const bool primary_ok { primary_snap == entries.end() || (primary_now != now.end() && lower(primary_now->device) == lower(primary_snap->device)) };

    g_armed = false;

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
      verified = disabled && count_ok && primary_ok && replay.failed == 0 && !commit_failed;
      if (verified) {
        success_text = "已恢复（why=" + why + "，屏数=" + std::to_string(now.size())
                     + "，主屏=" + (primary_now != now.end() ? primary_now->device : "无"s)
                     + "，回放行=" + std::to_string(replay.lines) + "（应用=" + std::to_string(replay.applied)
                     + "，无需变更=" + std::to_string(replay.unchanged) + "，失败=" + std::to_string(replay.failed)
                     + "，未找到=" + std::to_string(replay.missing) + "，跳过我方=" + std::to_string(replay.own)
                     + "），设备=" + disable_reply + "）";
        success_detail = "屏数=" + std::to_string(now.size()) + " 主屏=" + (primary_now != now.end() ? primary_now->device : "无"s)
                       + " 回放行=" + std::to_string(replay.lines) + " 应用=" + std::to_string(replay.applied)
                       + " 无需变更=" + std::to_string(replay.unchanged) + " 设备=" + disable_reply;
      }
    }

    if (verified) {
      if (headless) {
        BOOST_LOG(warning) << "[VDD] 会话恢复结果："sv << success_text;
      }
      else {
        BOOST_LOG(info) << "[VDD] 会话恢复结果："sv << success_text;
        // F2：只有真的验证通过才翻 clean；翻完必须回读确认落盘
        const auto mark { pipe_call("mark_restored") };
        const auto reread { snapshot_file_text() };
        const bool clean { reread.find("lastEnd=clean") != std::string::npos };
        if (mark.rfind("OK|", 0) == 0 && clean) {
          BOOST_LOG(info) << "[VDD] 快照已标记 clean 并回读确认（"sv << now_stamp() << "，快照首行="sv
                          << reread.substr(0, reread.find('\n')) << ')';
        }
        else {
          BOOST_LOG(warning) << "[VDD] 快照标记 clean 未能确认（mark="sv << mark << "，回读 lastEnd=clean? "sv
                             << (clean ? "yes"sv : "no"sv) << "），保留 dirty 供下次自检重试"sv;
        }
      }
      auto o { ok("restore", headless ? "设备态已恢复；当前无交互会话，显示回放未完成" : "已恢复") };
      o.detail = success_detail;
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
        why_fail += "屏数=" + std::to_string(now.size()) + " 与快照 " + std::to_string(entries.size()) + " 不一致；";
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



