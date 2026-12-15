/**
 * @file src/sml/vdd_extend.h
 * @brief 0.3-41 收尾：扩展虚拟屏这一档的「开会话自动切、停会话自动回」。
 *
 * 分工（实测结论，别再改回去）：
 *   - 显示相关 API（EnumDisplayDevices / ChangeDisplaySettingsEx）只在交互会话里有效。
 *     本机实测：SunshineService 的包装进程在 session 0，但它拉起的 sunshine.exe 跑在
 *     session 1（console），所以**采集与回放由 host 自己做**，host 就是交互会话。
 *   - 特权动作（启用/禁用设备）由 VddAssistant 服务（LocalSystem，session 0）做，
 *     只能通过本地命名管道请求，ACL 只放行 SYSTEM+Administrators。
 *   - 快照由 host（交互会话）采集后，把正文交给服务落盘；服务不自己枚举（session 0 里
 *     EnumDisplayDevices 返回 0 块屏，这条 0.3-41 已证）。
 *
 * 设备只认记录 + 硬件ID：目标是 HKLM\SOFTWARE\SunMoonLink\Vdd 里记的 DeviceInstanceId
 * 与 MonitorInstanceIds，配硬件ID ROOT\MttVDD；一律不用 ROOT\DISPLAY\000N 序号定位，
 * 桌面侧的屏也用 monitor 接口路径（\\?\DISPLAY#MTT1337#...#{guid}）比对，不用 \\.\DISPLAYn 序号。
 */
#pragma once

#include <string>

namespace sml::vdd_extend {
  /** 一次动作的结果。step 是失败在哪一步，error 直接给人看（中文），target 是本次目标。 */
  struct outcome_t {
    bool ok { false };
    std::string step;    ///< status / snapshot / enable / topology / mode / output_name / restore / done
    std::string error;   ///< 空 = 成功
    std::string target;  ///< 设备实例路径 + 硬件ID + 记录来源
    std::string detail;  ///< 补充信息（屏名、分辨率、屏数等）

    std::string
    to_json() const;
  };

  /// 有没有一次「已切换但还没回滚」的会话。
  bool
    armed();

  /// 助手是否可用 + 我们那块设备现在的状态 + 当前 output_name 是否指向它。
  outcome_t
  status();

  /**
   * @brief 扩展虚拟屏：快照 → 启用我们的设备 → 扩展拓扑 → 设模式 → 核对 output_name。
   * 任何一步失败都会先回滚（回放 + 禁用）再把失败原因返回，绝不留下「显示已连接、画面是黑的」。
   */
  outcome_t
  prepare_extend(int width, int height, int hz);

  /// 回快照：回放分辨率/位置/主屏 → 禁用我们的设备 → 标记 clean。返回结果里有明确的一句结论。
  outcome_t
  restore(const std::string &why);

  /**
   * @brief host 启动自检：上一轮会话没正常收尾（快照 lastEnd=dirty）就先把它恢复回去。
   * 正常收尾过（lastEnd=clean）或压根没有快照 → 什么都不写，直接返回 false。
   * 必须在 HTTP 起来之前调用，这样不会和任何一路会话抢显示。
   * @return 是否真的做了恢复动作。
   */
  bool
  startup_recover();

  /**
   * @brief 开机自检/恢复没能把设备收回禁用态时留下的硬门。
   *
   * 半开现场（设备还启用着、桌面多出一块不该有的屏）下绝不能开始采集：那样编出来的
   * 是错的桌面。返回非空字符串就是拒绝理由，可以直接给客户端/UI 显示；
   * 返回空字符串表示允许开会话。prepare 成功会清掉这道门。
   */
  std::string
  session_block_reason();

  /// 设备是否已被确认为禁用态（problem=22）。UI 的「虚拟屏不可用」判断也用它。
  bool
  device_disabled_now();
}  // namespace sml::vdd_extend
