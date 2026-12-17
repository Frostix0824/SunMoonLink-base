/**
 * @file src/platform/windows/audio.cpp
 * @brief Definitions for Windows audio capture.
 */
#define INITGUID

// platform includes
#include "src/startup_gate.h"
#include <audioclient.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <chrono>
#include <mmdeviceapi.h>
#include <mutex>
#include <newdev.h>
#include <roapi.h>
#include <synchapi.h>

// local includes
#include "mic_write.h"
#include "misc.h"
#include "src/audio_default_wait.h"
#include "src/audio_devices.h"
#include "src/audio_sink_plan.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/tray/system_tray.h"
#include "src/tray/tray_state.h"

// Must be the last included file
// clang-format off
#include "PolicyConfig.h"
// clang-format on

DEFINE_PROPERTYKEY(PKEY_Device_DeviceDesc, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 2);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_Device_FriendlyName, 0xa45c254e, 0xdf1c, 0x4efd, 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0, 14);  // DEVPROP_TYPE_STRING
DEFINE_PROPERTYKEY(PKEY_DeviceInterface_FriendlyName, 0x026e516e, 0xb814, 0x414b, 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22, 2);

#if defined(__x86_64) || defined(__x86_64__) || defined(__amd64) || defined(__amd64__) || defined(_M_AMD64)
  #define STEAM_DRIVER_SUBDIR L"x64"
#else
  #warning No known Steam audio driver for this architecture
#endif

namespace {

  constexpr auto SAMPLE_RATE = 48000;
  constexpr auto STEAM_AUDIO_DRIVER_PATH = L"%CommonProgramFiles(x86)%\\Steam\\drivers\\Windows10\\" STEAM_DRIVER_SUBDIR L"\\SteamStreamingSpeakers.inf";

  constexpr auto waveformat_mask_stereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

  constexpr auto waveformat_mask_surround51_with_backspeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;

  constexpr auto waveformat_mask_surround51_with_sidespeakers = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                                                SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  constexpr auto waveformat_mask_surround71 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                              SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                              SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT |
                                              SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

  constexpr auto waveformat_mask_surround714 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                               SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                               SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT |
                                               SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT |
                                               SPEAKER_TOP_FRONT_LEFT | SPEAKER_TOP_FRONT_RIGHT |
                                               SPEAKER_TOP_BACK_LEFT | SPEAKER_TOP_BACK_RIGHT;

  enum class sample_format_e {
    f32,
    s32,
    s24in32,
    s24,
    s16,
    _size,
  };

  constexpr WAVEFORMATEXTENSIBLE
  create_waveformat(sample_format_e sample_format, WORD channel_count, DWORD channel_mask) {
    WAVEFORMATEXTENSIBLE waveformat = {};

    switch (sample_format) {
      default:
      case sample_format_e::f32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 32;
        break;

      case sample_format_e::s24in32:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 32;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s24:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 24;
        waveformat.Samples.wValidBitsPerSample = 24;
        break;

      case sample_format_e::s16:
        waveformat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        waveformat.Format.wBitsPerSample = 16;
        waveformat.Samples.wValidBitsPerSample = 16;
        break;
    }

    static_assert((int) sample_format_e::_size == 5, "Unrecognized sample_format_e");

    waveformat.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    waveformat.Format.nChannels = channel_count;
    waveformat.Format.nSamplesPerSec = SAMPLE_RATE;

    waveformat.Format.nBlockAlign = waveformat.Format.nChannels * waveformat.Format.wBitsPerSample / 8;
    waveformat.Format.nAvgBytesPerSec = waveformat.Format.nSamplesPerSec * waveformat.Format.nBlockAlign;
    waveformat.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

    waveformat.dwChannelMask = channel_mask;

    return waveformat;
  }

  using virtual_sink_waveformats_t = std::vector<WAVEFORMATEXTENSIBLE>;

  /**
   * @brief List of supported waveformats for an N-channel virtual audio device
   * @tparam channel_count Number of virtual audio channels
   * @returns std::vector<WAVEFORMATEXTENSIBLE>
   * @note The list of virtual formats returned are sorted in preference order and the first valid
   *       format will be used. All bits-per-sample options are listed because we try to match
   *       this to the default audio device. See also: set_format() below.
   */
  template <WORD channel_count>
  virtual_sink_waveformats_t
  create_virtual_sink_waveformats() {
    if constexpr (channel_count == 2) {
      auto channel_mask = waveformat_mask_stereo;
      // The 32-bit formats are a lower priority for stereo because using one will disable Dolby/DTS
      // spatial audio mode if the user enabled it on the Steam speaker.
      return {
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
      };
    }
    else if (channel_count == 6) {
      auto channel_mask1 = waveformat_mask_surround51_with_backspeakers;
      auto channel_mask2 = waveformat_mask_surround51_with_sidespeakers;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::f32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask2),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask1),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask2),
      };
    }
    else if (channel_count == 8) {
      auto channel_mask = waveformat_mask_surround71;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
      };
    }
    else if (channel_count == 12) {
      auto channel_mask = waveformat_mask_surround714;
      return {
        create_waveformat(sample_format_e::f32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24in32, channel_count, channel_mask),
        create_waveformat(sample_format_e::s24, channel_count, channel_mask),
        create_waveformat(sample_format_e::s16, channel_count, channel_mask),
      };
    }
  }

  std::string
  waveformat_to_pretty_string(const WAVEFORMATEXTENSIBLE &waveformat) {
    std::string result = waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT ? "F" :
                         waveformat.SubFormat == KSDATAFORMAT_SUBTYPE_PCM        ? "S" :
                                                                                   "UNKNOWN";

    result += std::to_string(waveformat.Samples.wValidBitsPerSample) + " " +
              std::to_string(waveformat.Format.nSamplesPerSec) + " ";

    switch (waveformat.dwChannelMask) {
      case (waveformat_mask_stereo):
        result += "2.0";
        break;

      case (waveformat_mask_surround51_with_backspeakers):
        result += "5.1";
        break;

      case (waveformat_mask_surround51_with_sidespeakers):
        result += "5.1 (sidespeakers)";
        break;

      case (waveformat_mask_surround71):
        result += "7.1";
        break;

      case (waveformat_mask_surround714):
        result += "7.1.4";
        break;

      default:
        result += std::to_string(waveformat.Format.nChannels) + " channels (unrecognized)";
        break;
    }

    return result;
  }

}  // namespace

using namespace std::literals;

namespace platf::audio {

  template <class T>
  void
  co_task_free(T *p) {
    CoTaskMemFree((LPVOID) p);
  }

  using device_enum_t = util::safe_ptr<IMMDeviceEnumerator, Release<IMMDeviceEnumerator>>;
  using device_t = util::safe_ptr<IMMDevice, Release<IMMDevice>>;
  using collection_t = util::safe_ptr<IMMDeviceCollection, Release<IMMDeviceCollection>>;
  using audio_client_t = util::safe_ptr<IAudioClient, Release<IAudioClient>>;
  using audio_capture_t = util::safe_ptr<IAudioCaptureClient, Release<IAudioCaptureClient>>;
  using wave_format_t = util::safe_ptr<WAVEFORMATEX, co_task_free<WAVEFORMATEX>>;
  using wstring_t = util::safe_ptr<WCHAR, co_task_free<WCHAR>>;
  using handle_t = util::safe_ptr_v2<void, BOOL, CloseHandle>;
  using policy_t = util::safe_ptr<IPolicyConfig, Release<IPolicyConfig>>;
  using prop_t = util::safe_ptr<IPropertyStore, Release<IPropertyStore>>;

  class co_init_t: public deinit_t {
  public:
    co_init_t():
        status { CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_SPEED_OVER_MEMORY) } {
    }

    ~co_init_t() override {
      if (SUCCEEDED(status)) {
        CoUninitialize();
      }
    }

    [[nodiscard]] bool
    initialized() const noexcept {
      // RPC_E_CHANGED_MODE 表示当前线程已经属于另一种 COM 单元模型。
      // 此时 COM 仍可使用，但当前守卫不能负责反初始化已有单元。
      return SUCCEEDED(status) || status == RPC_E_CHANGED_MODE;
    }

    [[nodiscard]] HRESULT
    result() const noexcept {
      return status;
    }

  private:
    HRESULT status;
  };

  class prop_var_t {
  public:
    prop_var_t() {
      PropVariantInit(&prop);
    }

    ~prop_var_t() {
      PropVariantClear(&prop);
    }

    PROPVARIANT prop;
  };

  struct format_t {
    WORD channel_count;
    std::string name;
    int capture_waveformat_channel_mask;
    virtual_sink_waveformats_t virtual_sink_waveformats;
  };

  const std::array<const format_t, 4> formats = {
    format_t {
      2,
      "Stereo",
      waveformat_mask_stereo,
      create_virtual_sink_waveformats<2>(),
    },
    format_t {
      6,
      "Surround 5.1",
      waveformat_mask_surround51_with_backspeakers,
      create_virtual_sink_waveformats<6>(),
    },
    format_t {
      8,
      "Surround 7.1",
      waveformat_mask_surround71,
      create_virtual_sink_waveformats<8>(),
    },
    format_t {
      12,
      "Surround 7.1.4",
      waveformat_mask_surround714,
      create_virtual_sink_waveformats<12>(),
    },
  };

  audio_client_t
  make_audio_client(device_t &device, const format_t &format) {
    audio_client_t audio_client;
    auto status = device->Activate(
      IID_IAudioClient,
      CLSCTX_ALL,
      nullptr,
      (void **) &audio_client);

    if (FAILED(status)) {
      BOOST_LOG(error) << "Couldn't activate Device: [0x"sv << util::hex(status).to_string_view() << ']';

      return nullptr;
    }

    WAVEFORMATEXTENSIBLE capture_waveformat =
      create_waveformat(sample_format_e::f32, format.channel_count, format.capture_waveformat_channel_mask);

    {
      wave_format_t mixer_waveformat;
      status = audio_client->GetMixFormat(&mixer_waveformat);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't get mix format for audio device: [0x"sv << util::hex(status).to_string_view() << ']';
        return nullptr;
      }

      // Prefer the native channel layout of captured audio device when channel counts match
      if (mixer_waveformat->nChannels == format.channel_count &&
          mixer_waveformat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
          mixer_waveformat->cbSize >= 22) {
        auto waveformatext_pointer = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mixer_waveformat.get());
        capture_waveformat.dwChannelMask = waveformatext_pointer->dwChannelMask;
      }

      BOOST_LOG(info) << "Audio mixer format is "sv << mixer_waveformat->wBitsPerSample << "-bit, "sv
                      << mixer_waveformat->nSamplesPerSec << " Hz, "sv
                      << ((mixer_waveformat->nSamplesPerSec != 48000) ? "will be resampled to 48000 by Windows"sv : "no resampling needed"sv);
    }

    status = audio_client->Initialize(
      AUDCLNT_SHAREMODE_SHARED,
      AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,  // Enable automatic resampling to 48 KHz
      0,
      0,
      (LPWAVEFORMATEX) &capture_waveformat,
      nullptr);

    if (status) {
      BOOST_LOG(error) << "Couldn't initialize audio client for ["sv << format.name << "]: [0x"sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }

    BOOST_LOG(info) << "Audio capture format is "sv << logging::bracket(waveformat_to_pretty_string(capture_waveformat));

    return audio_client;
  }

  /**
   * @brief The default playback device, without logging.
   * @param status Receives the HRESULT of the call when given. `E_NOTFOUND` means the system has no playback device that is enabled.
   */
  device_t
  default_device_quiet(device_enum_t &device_enum, HRESULT *status = nullptr) {
    device_t device;
    const HRESULT result = device_enum->GetDefaultAudioEndpoint(
      eRender,
      eConsole,
      &device);
    if (status) {
      *status = result;
    }
    if (FAILED(result)) {
      return nullptr;
    }
    return device;
  }

  // A computer with no playback device asks again every few seconds while it waits: each reason is said once per audio session
  // (audio_control() starts a new one), later answers go to the debug level.
  audio_default_wait::once_per_session_t default_device_notice;

  device_t
  default_device(device_enum_t &device_enum) {
    HRESULT status = S_OK;
    auto device = default_device_quiet(device_enum, &status);
    if (!device) {
      const bool not_found = status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND);  // E_NOTFOUND
      const auto reason = not_found ? audio_default_wait::reason::no_default : audio_default_wait::reason::service;
      if (default_device_notice.first(reason)) {
        if (not_found) {
          BOOST_LOG(warning) << "The system has no default playback device (no speakers, headphones or virtual speaker is enabled), "
                                "so there is nothing to capture; the stream goes on without sound until one appears [0x"sv
                             << util::hex(status).to_string_view() << ']';
        }
        else {
          BOOST_LOG(warning) << "The default playback device is not available (the Windows audio service did not answer) [0x"sv
                             << util::hex(status).to_string_view() << ']';
        }
      }
      else {
        BOOST_LOG(debug) << "Still no default playback device [0x"sv << util::hex(status).to_string_view() << ']';
      }
      return nullptr;
    }

    return device;
  }

  /// Raises a gate when a playback device appears, becomes active, or becomes the default: the wait for a device ends at once
  /// instead of at the next poll (IMMNotificationClient, Microsoft Learn: "Device events in the Core Audio APIs").
  class device_arrival_t: public ::IMMNotificationClient {
  public:
    explicit device_arrival_t(audio_default_wait::gate_t &gate):
        gate { gate } {}

    // IUnknown implementation (unused by IMMDeviceEnumerator)
    ULONG STDMETHODCALLTYPE
    AddRef() {
      return 1;
    }

    ULONG STDMETHODCALLTYPE
    Release() {
      return 1;
    }

    HRESULT STDMETHODCALLTYPE
    QueryInterface(REFIID riid, VOID **ppvInterface) {
      if (IID_IUnknown == riid) {
        *ppvInterface = (IUnknown *) this;
        return S_OK;
      }
      else if (__uuidof(IMMNotificationClient) == riid) {
        *ppvInterface = (IMMNotificationClient *) this;
        return S_OK;
      }
      *ppvInterface = nullptr;
      return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE
    OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) {
      // the id is null when the last playback device went away
      if (flow == eRender && pwstrDefaultDeviceId) {
        gate.signal();
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceAdded(LPCWSTR pwstrDeviceId) {
      gate.signal();
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceRemoved(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) {
      if (dwNewState & DEVICE_STATE_ACTIVE) {
        gate.signal();
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnPropertyValueChanged(LPCWSTR pwstrDeviceId, const PROPERTYKEY key) {
      return S_OK;
    }

  private:
    audio_default_wait::gate_t &gate;
  };

  class audio_notification_t: public ::IMMNotificationClient {
  public:
    audio_notification_t() {
    }

    // IUnknown implementation (unused by IMMDeviceEnumerator)
    ULONG STDMETHODCALLTYPE
    AddRef() {
      return 1;
    }

    ULONG STDMETHODCALLTYPE
    Release() {
      return 1;
    }

    HRESULT STDMETHODCALLTYPE
    QueryInterface(REFIID riid, VOID **ppvInterface) {
      if (IID_IUnknown == riid) {
        AddRef();
        *ppvInterface = (IUnknown *) this;
        return S_OK;
      }
      else if (__uuidof(IMMNotificationClient) == riid) {
        AddRef();
        *ppvInterface = (IMMNotificationClient *) this;
        return S_OK;
      }
      else {
        *ppvInterface = NULL;
        return E_NOINTERFACE;
      }
    }

    // IMMNotificationClient
    HRESULT STDMETHODCALLTYPE
    OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDeviceId) {
      if (flow == eRender) {
        default_render_device_changed_flag.store(true);
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceAdded(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceRemoved(LPCWSTR pwstrDeviceId) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnDeviceStateChanged(
      LPCWSTR pwstrDeviceId,
      DWORD dwNewState) {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE
    OnPropertyValueChanged(
      LPCWSTR pwstrDeviceId,
      const PROPERTYKEY key) {
      return S_OK;
    }

    /**
     * @brief Checks if the default rendering device changed and resets the change flag
     * @return `true` if the device changed since last call
     */
    bool
    check_default_render_device_changed() {
      return default_render_device_changed_flag.exchange(false);
    }

  private:
    std::atomic_bool default_render_device_changed_flag;
  };

  /**
   * @brief Number of *foreign* render sessions currently active on the endpoint.
   * @details WASAPI loopback legitimately delivers no packets while nothing else renders on the endpoint: the engine
   *          idles and the driver stops feeding the capture client. That state is "idle", not a failure — rebuilding
   *          cannot create audio nobody is playing, which is exactly how 0.3-06h turned one idle endpoint into 148
   *          rebuild attempts that all logged "ok" while no packet ever arrived.
   *          Sessions owned by this process are excluded: our own virtual sink renders on the same endpoint and would
   *          otherwise make every idle endpoint look busy (observed in the 0.3-06i first run).
   * @return count of active sessions not owned by this process. 0 also when the endpoint cannot be enumerated, which
   *         keeps the rebuild storm away (a eventually-arriving packet needs no rebuild).
   */
  static int
  endpoint_foreign_active_sessions(IMMDevice *dev) {
    if (!dev) {
      return 0;
    }

    IAudioSessionManager2 *manager = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void **) &manager)) || !manager) {
      return 0;
    }

    const DWORD self = GetCurrentProcessId();
    int active = 0;
    IAudioSessionEnumerator *sessions = nullptr;
    if (SUCCEEDED(manager->GetSessionEnumerator(&sessions)) && sessions) {
      int count = 0;
      if (SUCCEEDED(sessions->GetCount(&count))) {
        for (int i = 0; i < count; ++i) {
          IAudioSessionControl *session = nullptr;
          if (SUCCEEDED(sessions->GetSession(i, &session)) && session) {
            AudioSessionState state {};
            if (SUCCEEDED(session->GetState(&state)) && state == AudioSessionStateActive) {
              DWORD owner = 0;
              IAudioSessionControl2 *session2 = nullptr;
              if (SUCCEEDED(session->QueryInterface(__uuidof(IAudioSessionControl2), (void **) &session2)) && session2) {
                if (FAILED(session2->GetProcessId(&owner))) {
                  owner = 0;
                }
                session2->Release();
              }

              if (owner != self) {
                ++active;
              }
            }
            session->Release();
          }
        }
      }
      sessions->Release();
    }

    manager->Release();
    return active;
  }

  class mic_wasapi_t: public mic_t {
  public:
    capture_e
    sample(std::vector<float> &sample_out) override {
      auto sample_size = sample_out.size();

      // Nothing for two seconds is not automatically a failure: an idle endpoint (nobody else rendering on it) never
      // feeds loopback packets. 0.3-06h rebuilt on every 2 s of silence: 148 rebuilds, all logged "ok", zero packets
      // ever arrived. Rebuilding cannot create audio nobody is playing, and it does not repair a real stall either
      // (that same run only recovered when the audio service was restarted). So this is now *reported*, never rebuilt:
      // the AOUT counter in the encode thread is the single source of truth for "did the host really deliver packets".
      if (last_data_at && std::chrono::steady_clock::now() - *last_data_at > 2s) {
        const auto silent_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - *last_data_at).count();

        // Re-enumerating sessions is COM work: do it at most once a second, not once per 5 ms frame
        if (!idle_checked_at || std::chrono::steady_clock::now() - *idle_checked_at > 1s) {
          idle_checked_at = std::chrono::steady_clock::now();
          foreign_sessions = endpoint_foreign_active_sessions(device.get());
        }

        // Only a *foreign* session that keeps rendering without packets is worth an ERROR: it means real audio is
        // playing on the host and the capture path is not delivering it.
        if (!idle_announced || std::chrono::steady_clock::now() - *idle_announced_at > 10s) {
          idle_announced = true;
          idle_announced_at = std::chrono::steady_clock::now();
          const auto detail = "poll=0x" + std::string { util::hex(last_poll_status).to_string_view() } +
                              " next=" + std::to_string(last_poll_packet_size) +
                              " sessions=" + std::to_string(foreign_sessions);

          if (foreign_sessions > 0) {
            BOOST_LOG(error) << "host audio unavailable: no packet for "sv << silent_ms
                             << "ms while "sv << foreign_sessions << " render session(s) play ("sv << detail
                             << "), padding silence, not rebuilding (rebuild is proven ineffective)"sv;
          }
          else {
            BOOST_LOG(warning) << "Audio capture: endpoint idle (no foreign render session) for "sv << silent_ms
                               << "ms, padding silence, no rebuild ("sv << detail << ')';
          }
        }
      }

      // Refill the sample buffer if needed
      while (sample_buf_pos - std::begin(sample_buf) < sample_size) {
        auto capture_result = _fill_buffer();
        if (capture_result == capture_e::timeout && continuous_audio) {
          // Pad with silence only up to the requested frame boundary so any
          // partial samples that _fill_buffer() managed to write before the
          // timeout are preserved instead of being shifted into the next
          // frame, which would cause a cumulative timing drift.
          const auto remaining = sample_size - (sample_buf_pos - std::begin(sample_buf));
          std::fill_n(sample_buf_pos, remaining, 0.0f);
          sample_buf_pos += remaining;
        }
        else if (capture_result != capture_e::ok) {
          return capture_result;
        }
      }

      // Fill the output buffer with samples
      std::copy_n(std::begin(sample_buf), sample_size, std::begin(sample_out));

      // Move any excess samples to the front of the buffer
      std::move(&sample_buf[sample_size], sample_buf_pos, std::begin(sample_buf));
      sample_buf_pos -= sample_size;

      return capture_e::ok;
    }

    int
    init(std::uint32_t sample_rate, std::uint32_t frame_size, std::uint32_t channels_out, bool continuous, std::optional<std::wstring> selected_device_id) {
      this->frame_size = frame_size;
      this->channels = channels_out;
      this->continuous_audio = continuous;
      this->selected_device_id = std::move(selected_device_id);

      audio_event.reset(CreateEventA(nullptr, FALSE, FALSE, nullptr));
      if (!audio_event) {
        BOOST_LOG(error) << "Couldn't create Event handle"sv;

        return -1;
      }

      HRESULT status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum);

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = device_enum->RegisterEndpointNotificationCallback(&endpt_notification);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't register endpoint notification [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      HRESULT open_status = S_OK;
      const char *open_step = "device";
      if (open_client(&open_status, &open_step) != 0) {
        BOOST_LOG(error) << "Couldn't open the audio capture client ("sv << open_step << "): [0x"sv << util::hex(open_status).to_string_view() << ']';
        return -1;
      }

      return 0;
    }

    /**
     * @brief Opens the capture client on the selected (or default) endpoint.
     * @note Only the IAudioClient is rebuilt: the device enumerator, the event handle and the sample buffer are kept
     *       across re-initializations, so a format change never tears the whole chain down.
     * @param failed_status Receives the HRESULT of the failing step.
     * @param failed_step Receives the name of the failing step, for the retry log.
     * @return 0 when capture started, -1 with `failed_status`/`failed_step` set otherwise.
     */
    int
    open_client(HRESULT *failed_status, const char **failed_step) {
      *failed_status = S_OK;
      *failed_step = "event";

      if (!audio_event) {
        audio_event.reset(CreateEventA(nullptr, FALSE, FALSE, nullptr));
        if (!audio_event) {
          *failed_status = E_OUTOFMEMORY;
          return -1;
        }
      }
      else {
        ResetEvent(audio_event.get());
      }

      *failed_step = "get-device";
      device_t opened_device;
      if (selected_device_id) {
        auto status = device_enum->GetDevice(selected_device_id->c_str(), &opened_device);
        if (FAILED(status)) {
          *failed_status = status;
          return -1;
        }
      }
      else {
        opened_device = default_device(device_enum);
        if (!opened_device) {
          // E_NOTFOUND here means "no playback device right now", not "this endpoint is gone"
          *failed_status = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
          *failed_step = "no-default-device";
          return -1;
        }
      }
      device = std::move(opened_device);

      *failed_step = "format";
      audio_client_t opened_client;
      for (const auto &format : formats) {
        if (format.channel_count != channels) {
          BOOST_LOG(debug) << "Skipping audio format ["sv << format.name << "] with channel count ["sv
                           << format.channel_count << " != "sv << channels << ']';
          continue;
        }

        BOOST_LOG(debug) << "Trying audio format ["sv << format.name << ']';
        opened_client = make_audio_client(device, format);

        if (opened_client) {
          BOOST_LOG(debug) << "Found audio format ["sv << format.name << ']';
          break;
        }
      }

      if (!opened_client) {
        *failed_status = AUDCLNT_E_UNSUPPORTED_FORMAT;
        BOOST_LOG(error) << "Couldn't find supported format for audio"sv;
        return -1;
      }

      *failed_step = "buffer-size";
      REFERENCE_TIME default_latency;
      opened_client->GetDevicePeriod(&default_latency, nullptr);
      default_latency_ms = default_latency / 1000;

      std::uint32_t frames;
      HRESULT status = opened_client->GetBufferSize(&frames);
      if (FAILED(status)) {
        *failed_status = status;
        BOOST_LOG(error) << "Couldn't acquire the number of audio frames [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // *2 --> needs to fit double; the buffer is reused whenever it is already big enough
      const auto needed = std::max(frames, frame_size) * 2 * channels;
      if (sample_buf.size() == 0 || sample_buf.size() < needed) {
        sample_buf = util::buffer_t<float> { needed };
      }
      sample_buf_pos = std::begin(sample_buf);

      *failed_step = "capture-client";
      audio_capture_t opened_capture;
      status = opened_client->GetService(IID_IAudioCaptureClient, (void **) &opened_capture);
      if (FAILED(status)) {
        *failed_status = status;
        BOOST_LOG(error) << "Couldn't initialize audio capture client [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      *failed_step = "event-handle";
      status = opened_client->SetEventHandle(audio_event.get());
      if (FAILED(status)) {
        *failed_status = status;
        BOOST_LOG(error) << "Couldn't set event handle [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      *failed_step = "mmcss";
      if (mmcss_task_handle) {
        AvRevertMmThreadCharacteristics(mmcss_task_handle);
        mmcss_task_handle = NULL;
      }
      {
        // 0.3-06i I5：MMCSS 关联失败一直只打出 [0x00000000]，说明调用前没清最后一个错误码，拿到的不是真因。
        // 先把错误码清零，再带上基础优先级（升高优先级必须在 MMCSS 之前设，且失败也要记录）。
        if (!boost_process_priority_logged) {
          boost_process_priority_logged = true;
          if (!SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS)) {
            BOOST_LOG(warning) << "Couldn't set process priority class [0x"sv
                               << util::hex(GetLastError()).to_string_view() << ']';
          }
        }

        DWORD task_index = 0;
        SetLastError(0);
        mmcss_task_handle = AvSetMmThreadCharacteristics("Pro Audio", &task_index);
        const DWORD mmcss_error = GetLastError();
        if (!mmcss_task_handle) {
          BOOST_LOG(error) << "Couldn't associate audio capture thread with Pro Audio MMCSS task [0x"sv
                           << util::hex(mmcss_error).to_string_view() << "] tid="sv << GetCurrentThreadId();
        }
        else {
          BOOST_LOG(info) << "Audio capture: mmcss ok task=0x"sv << util::hex(task_index).to_string_view()
                          << " tid="sv << GetCurrentThreadId();
        }
      }

      *failed_step = "start";
      status = opened_client->Start();
      if (FAILED(status)) {
        *failed_status = status;
        BOOST_LOG(error) << "Couldn't start recording [0x"sv << util::hex(status).to_string_view() << ']';

        if (mmcss_task_handle) {
          AvRevertMmThreadCharacteristics(mmcss_task_handle);
          mmcss_task_handle = NULL;
        }
        return -1;
      }

      audio_client = std::move(opened_client);
      audio_capture = std::move(opened_capture);
      last_data_at = std::chrono::steady_clock::now();
      packets_since_open = 0;
      idle_checked_at.reset();
      idle_announced = false;
      return 0;
    }

    /**
     * @brief Waits up to `budget` for *real samples* from the freshly opened client.
     * @details "Start() returned S_OK" is not success. 0.3-06h logged `reinit #1..#42 ok after 0s` while the stream
     *          received nothing at all, so a rebuild is only a success when at least one packet actually arrived.
     * @return true when at least one packet was pulled; false when the budget ran out with none.
     */
    bool
    verify_real_samples(std::chrono::milliseconds budget) {
      const auto deadline = std::chrono::steady_clock::now() + budget;
      while (std::chrono::steady_clock::now() < deadline) {
        if (packets_since_open > 0) {
          return true;
        }

        switch (_fill_buffer()) {
          case capture_e::ok:
          case capture_e::timeout:
            break;
          default:
            return packets_since_open > 0;
        }
      }

      return packets_since_open > 0;
    }

    /**
     * @brief Stops and releases everything the client owns, keeping the event handle and the sample buffer.
     * @note Every failure path runs through here, so no half-initialized client is ever left behind.
     */
    void
    teardown_client() {
      if (audio_client) {
        audio_client->Stop();
      }

      audio_capture.reset();
      audio_client.reset();
      device.reset();

      if (mmcss_task_handle) {
        AvRevertMmThreadCharacteristics(mmcss_task_handle);
        mmcss_task_handle = NULL;
      }

      if (sample_buf.size() > 0) {
        sample_buf_pos = std::begin(sample_buf);
      }
    }

    capture_e
    rebuild() override {
      teardown_client();

      HRESULT status = S_OK;
      const char *step = "device";
      if (open_client(&status, &step) == 0) {
        // 真的出包才算成功：300 ms 内必须拉到至少一个包；拉不到时只有"端点没有别的渲染会话"才算成功，
        // 因为那种状态下无包是合法的（谁也没在放），重建也变不出声音。
        if (verify_real_samples(std::chrono::milliseconds { 300 })) {
          return capture_e::ok;
        }

        if (endpoint_foreign_active_sessions(device.get()) == 0) {
          BOOST_LOG(info) << "Audio capture: reinit opened, endpoint idle (no foreign render session), padding silence"sv;
          return capture_e::ok;
        }

        BOOST_LOG(warning) << "Audio capture: reinit opened but no samples in 300ms, treating as failure"sv;
        teardown_client();
        return capture_e::error;
      }

      teardown_client();

      // Only an endpoint that is gone justifies opening the whole chain again
      if (status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || status == AUDCLNT_E_DEVICE_INVALIDATED ||
          status == AUDCLNT_E_SERVICE_NOT_RUNNING || status == AUDCLNT_E_ENDPOINT_CREATE_FAILED) {
        BOOST_LOG(warning) << "Audio capture: the endpoint is gone at "sv << step << " [0x"sv << util::hex(status).to_string_view()
                           << "], opening the chain again"sv;
        return capture_e::reinit;
      }

      BOOST_LOG(warning) << "Audio capture: client rebuild failed at "sv << step << " [0x"sv << util::hex(status).to_string_view() << ']';
      return capture_e::error;
    }

    ~mic_wasapi_t() override {
      if (device_enum) {
        device_enum->UnregisterEndpointNotificationCallback(&endpt_notification);
      }

      if (audio_client) {
        audio_client->Stop();
      }

      if (mmcss_task_handle) {
        AvRevertMmThreadCharacteristics(mmcss_task_handle);
      }
    }

  private:
    capture_e
    _fill_buffer() {
      HRESULT status;

      // Total number of samples
      struct sample_aligned_t {
        std::uint32_t uninitialized;
        float *samples;
      } sample_aligned;

      // number of samples / number of channels
      struct block_aligned_t {
        std::uint32_t audio_sample_size;
      } block_aligned;

      // Check if the default audio device has changed
      if (endpt_notification.check_default_render_device_changed()) {
        // Invoke the audio_control_t's callback if it wants one
        if (default_endpt_changed_cb) {
          (*default_endpt_changed_cb)();
        }

        // Reinitialize to pick up the new default device
        return capture_e::reinit;
      }

      status = WaitForSingleObjectEx(audio_event.get(), default_latency_ms, FALSE);
      switch (status) {
        case WAIT_OBJECT_0:
          break;
        case WAIT_TIMEOUT:
          return capture_e::timeout;
        default:
          BOOST_LOG(error) << "Couldn't wait for audio event: [0x"sv << util::hex(status).to_string_view() << ']';
          return capture_e::error;
      }

      std::uint32_t packet_size {};
      for (
        status = audio_capture->GetNextPacketSize(&packet_size);
        SUCCEEDED(status) && packet_size > 0;
        status = audio_capture->GetNextPacketSize(&packet_size)) {        DWORD buffer_flags;
        status = audio_capture->GetBuffer(
          (BYTE **) &sample_aligned.samples,
          &block_aligned.audio_sample_size,
          &buffer_flags,
          nullptr,
          nullptr);

        switch (status) {
          case S_OK:
            break;
          case AUDCLNT_E_DEVICE_INVALIDATED:
            return capture_e::reinit;
          default:
            BOOST_LOG(error) << "Couldn't capture audio [0x"sv << util::hex(status).to_string_view() << ']';
            return capture_e::error;
        }

        if (buffer_flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
          BOOST_LOG(debug) << "Audio capture signaled buffer discontinuity";
        }

        sample_aligned.uninitialized = std::end(sample_buf) - sample_buf_pos;
        auto n = std::min(sample_aligned.uninitialized, block_aligned.audio_sample_size * channels);

        if (n < block_aligned.audio_sample_size * channels) {
          BOOST_LOG(warning) << "Audio capture buffer overflow";
        }

        if (buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT) {
          std::fill_n(sample_buf_pos, n, 0);
        }
        else {
          std::copy_n(sample_aligned.samples, n, sample_buf_pos);
        }

        sample_buf_pos += n;

        last_data_at = std::chrono::steady_clock::now();
        ++packets_since_open;

        audio_capture->ReleaseBuffer(block_aligned.audio_sample_size);

        // —— 0.3-06h H1：采集回调时刻（每 10 s 一窗）——
        // 记录每次回调的墙钟、帧数、与上次回调的间隔。它只统计，不改变采集行为。
        // 判据：ACAP maxgap 大 ↔ 采集线程被饿死；ACAP 干净而客户端 pgap 大 ↔ 网络成簇。
        {
          const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch()).count();
          static long long acap_last = 0, acap_win_start = 0;
          static long long acap_cb = 0, acap_sumframes = 0, acap_maxgap = 0, acap_win_idx = 0;
          if (acap_win_start == 0) {
            acap_win_start = now_ms;
            acap_last = now_ms;
          }
          if (acap_last != 0) {
            const long long gap = now_ms - acap_last;
            if (gap > acap_maxgap) {
              acap_maxgap = gap;
            }
          }
          acap_last = now_ms;
          ++acap_cb;
          acap_sumframes += (long long) block_aligned.audio_sample_size;
          if (now_ms - acap_win_start >= 10000) {
            BOOST_LOG(info) << "ACAP win=" << acap_win_idx << " cb=" << acap_cb
                            << " maxgap=" << acap_maxgap << " sumframes=" << acap_sumframes;
            ++acap_win_idx;
            acap_cb = 0;
            acap_sumframes = 0;
            acap_maxgap = 0;
            acap_win_start = now_ms;
          }
        }
      }

      // 0.3-06i I2：把这一轮空转的真实返回值留下来，判 idle/卡死时一起打出去。
      // GetNextPacketSize 成功但 packet_size=0 是"没有包"，不是一个错误码——这是不许靠猜的部分。
      last_poll_status = status;
      last_poll_packet_size = packet_size;

      if (status == AUDCLNT_E_DEVICE_INVALIDATED) {
        return capture_e::reinit;
      }

      if (FAILED(status)) {
        return capture_e::error;
      }

      return capture_e::ok;
    }

  public:
    handle_t audio_event;

    device_enum_t device_enum;
    device_t device;
    audio_client_t audio_client;
    audio_capture_t audio_capture;

    audio_notification_t endpt_notification;
    std::optional<std::function<void()>> default_endpt_changed_cb;

    REFERENCE_TIME default_latency_ms;

    util::buffer_t<float> sample_buf;
    float *sample_buf_pos;
    int channels;
    bool continuous_audio;

    // In-place re-initialization keeps these: only the IAudioClient is replaced
    std::uint32_t frame_size = 0;
    std::optional<std::wstring> selected_device_id;
    std::optional<std::chrono::steady_clock::time_point> last_data_at;

    // 0.3-06i：真出包判据与"空闲/卡死"区分
    std::uint64_t packets_since_open = 0;                                    // 本次 open_client 之后真实收到的包数
    std::optional<std::chrono::steady_clock::time_point> idle_checked_at;     // 上次枚举会话的时刻（1 s 节流）
    int foreign_sessions = 0;                                                // 端点上非本进程的活跃渲染会话数
    bool idle_announced = false;
    std::optional<std::chrono::steady_clock::time_point> idle_announced_at;
    bool boost_process_priority_logged = false;
    HRESULT last_poll_status = S_OK;                                          // 最近一次 GetNextPacketSize 的返回值
    std::uint32_t last_poll_packet_size = 0;                                  // 同一轮的 packet_size

    HANDLE mmcss_task_handle = NULL;
  };

  class audio_control_t: public ::platf::audio_control_t {
  public:
    std::optional<sink_t>
    sink_info() override {
      sink_t sink;

      // Fill host sink name with the device_id of the current default audio device.
      {
        // quiet: the caller says why there is none (audio::start_audio_control), once
        auto device = default_device_quiet(device_enum);
        if (!device) {
          return std::nullopt;
        }

        audio::wstring_t id;
        device->GetId(&id);

        sink.host = to_utf8(id.get());
      }

      // Prepare to search for the device_id of the virtual audio sink device, this device can be
      // user-configured, the virtual device chosen as the one to capture, or the Steam Streaming Speakers we use by default.
      match_fields_list_t match_list;
      const bool audio_sink_is_virtual = config::audio.virtual_sink.empty() && !config::audio.sink.empty() && is_virtual_output_device(config::audio.sink);
      switch (audio_sink_plan::choose_virtual_target(config::audio.virtual_sink, config::audio.sink, audio_sink_is_virtual)) {
        case audio_sink_plan::virtual_target_e::virtual_sink:
          match_list = match_all_fields(from_utf8(config::audio.virtual_sink));
          break;
        case audio_sink_plan::virtual_target_e::audio_sink:
          // VB-CABLE chosen as the device to capture: the game only plays to the Windows default, so the default goes there
          BOOST_LOG(info) << "The captured audio device is a virtual device, the stream runs on it"sv;
          match_list = match_all_fields(from_utf8(config::audio.sink));
          sink.null_is_selected_device = true;
          break;
        case audio_sink_plan::virtual_target_e::steam_streaming:
          match_list = match_steam_speakers();
          break;
      }

      // Search for the virtual audio sink device currently present in the system.
      auto matched = find_device_id(match_list);
      if (matched) {
        // Prepare to fill virtual audio sink names with device_id.
        auto device_id = to_utf8(matched->second);
        // Also prepend format name (basically channel layout at the moment)
        // because we don't want to extend the platform interface.
        sink.null = std::make_optional(sink_t::null_t {
          "virtual-"s + formats[0].name + device_id,
          "virtual-"s + formats[1].name + device_id,
          "virtual-"s + formats[2].name + device_id,
          "virtual-"s + formats[3].name + device_id,
        });
      }
      else if (!config::audio.virtual_sink.empty()) {
        BOOST_LOG(warning) << "Couldn't find the specified virtual audio sink " << config::audio.virtual_sink;
      }

      return sink;
    }

    /**
     * @brief Whether a configured device name or id points at a known virtual output device (VB-CABLE, Steam, other VB-Audio devices).
     */
    bool
    is_virtual_output_device(const std::string &configured) {
      const auto matched = find_device_id(match_all_fields(from_utf8(configured)));
      if (!matched) {
        return false;
      }

      device_t device;
      if (FAILED(device_enum->GetDevice(matched->second.c_str(), &device))) {
        return false;
      }

      audio::prop_t prop;
      if (FAILED(device->OpenPropertyStore(STGM_READ, &prop))) {
        return false;
      }

      auto read = [&prop](const PROPERTYKEY &key) {
        prop_var_t value;
        if (FAILED(prop->GetValue(key, &value.prop)) || value.prop.vt != VT_LPWSTR || !value.prop.pwszVal) {
          return std::string {};
        }
        return to_utf8(value.prop.pwszVal);
      };

      audio_devices::endpoint_t endpoint;
      endpoint.name = read(PKEY_Device_FriendlyName);
      endpoint.adapter = read(PKEY_DeviceInterface_FriendlyName);
      endpoint.description = read(PKEY_Device_DeviceDesc);
      return audio_devices::is_virtual_output_kind(audio_devices::classify_virtual(endpoint));
    }

    bool
    default_output_missing() override {
      return !default_device_quiet(device_enum);
    }

    bool
    wait_for_default_output(std::chrono::milliseconds timeout) override {
      if (default_device_quiet(device_enum)) {
        return true;
      }
      // a device added, enabled or made the default raises the gate; the timeout makes the caller look again
      default_output_gate.wait_for(timeout);
      return static_cast<bool>(default_device_quiet(device_enum));
    }

    bool
    is_sink_available(const std::string &sink) override {
      const auto match_list = match_all_fields(from_utf8(sink));
      const auto matched = find_device_id(match_list);
      return static_cast<bool>(matched);
    }

    /**
     * @brief Extract virtual audio sink information possibly encoded in the sink name.
     * @param sink The sink name
     * @return A pair of device_id and format reference if the sink name matches
     *         our naming scheme for virtual audio sinks, `std::nullopt` otherwise.
     */
    std::optional<std::pair<std::wstring, std::reference_wrapper<const format_t>>>
    extract_virtual_sink_info(const std::string &sink) {
      // Encoding format:
      // [virtual-(format name)]device_id
      std::string current = sink;
      auto prefix = "virtual-"sv;
      if (current.find(prefix) == 0) {
        current = current.substr(prefix.size(), current.size() - prefix.size());

        // Reverse order, "Surround 7.1.4" has to be tried before its prefix "Surround 7.1"
        for (auto format = formats.rbegin(); format != formats.rend(); ++format) {
          auto &name = format->name;
          if (current.find(name) == 0) {
            auto device_id = from_utf8(current.substr(name.size(), current.size() - name.size()));
            return std::make_pair(device_id, std::reference_wrapper(*format));
          }
        }
      }

      return std::nullopt;
    }

    /**
     * @brief Get the bit depth of the default audio device.
     * @return Valid bits per sample, `std::nullopt` if the device format can't be read.
     */
    std::optional<int>
    default_device_bits_per_sample() {
      auto current_default_dev = default_device(device_enum);
      if (current_default_dev) {
        audio::prop_t prop;
        prop_var_t current_device_format;

        if (SUCCEEDED(current_default_dev->OpenPropertyStore(STGM_READ, &prop)) && SUCCEEDED(prop->GetValue(PKEY_AudioEngine_DeviceFormat, &current_device_format.prop))) {
          auto *format = (WAVEFORMATEXTENSIBLE *) current_device_format.prop.blob.pBlobData;
          return format->Samples.wValidBitsPerSample;
        }
      }

      return std::nullopt;
    }

    /**
     * @brief The order in which the waveformats of a virtual sink are tried.
     * @note The bit depth of the default device is a preference (switching between depths has caused glitches for some people), not a
     *       condition: VB-CABLE has no 32-bit format at all, and a rule that skipped every format of another depth left it with none.
     */
    std::vector<std::size_t>
    waveformat_try_order(const virtual_sink_waveformats_t &waveformats) {
      std::vector<int> bits;
      bits.reserve(waveformats.size());
      for (const auto &waveformat : waveformats) {
        bits.push_back(waveformat.Samples.wValidBitsPerSample);
      }
      return audio_sink_plan::format_try_order(bits, default_device_bits_per_sample().value_or(32));
    }

    bool
    is_sink_format_supported(const std::string &sink) override {
      auto virtual_sink_info = extract_virtual_sink_info(sink);
      if (!virtual_sink_info) {
        return true;
      }

      device_t device;
      audio_client_t audio_client;
      if (FAILED(device_enum->GetDevice(virtual_sink_info->first.c_str(), &device)) ||
          FAILED(device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void **) &audio_client))) {
        return true;
      }

      // Only the waveformats set_format() would try, in its order; a device that rejects all of them counts as unsupported
      const auto &waveformats = virtual_sink_info->second.get().virtual_sink_waveformats;
      for (const auto index : waveformat_try_order(waveformats)) {
        if (audio_client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, (const WAVEFORMATEX *) &waveformats[index], nullptr) != AUDCLNT_E_UNSUPPORTED_FORMAT) {
          return true;
        }
      }

      return false;
    }

    std::optional<std::wstring>
    resolve_sink_device_id(const std::string &sink) {
      if (auto virtual_sink_info = extract_virtual_sink_info(sink)) {
        return virtual_sink_info->first;
      }

      auto matched = find_device_id(match_all_fields(from_utf8(sink)));
      if (matched) {
        return matched->second;
      }

      return std::nullopt;
    }

    bool
    all_default_roles_match(const std::wstring &expected_device_id) {
      for (int role = 0; role < (int) ERole_enum_count; ++role) {
        device_t device;
        auto status = device_enum->GetDefaultAudioEndpoint(
          eRender,
          (ERole) role,
          &device);
        if (FAILED(status) || !device) {
          return false;
        }

        audio::wstring_t id;
        if (FAILED(device->GetId(&id)) || expected_device_id != id.get()) {
          return false;
        }
      }

      return true;
    }

    std::optional<std::wstring>
    default_device_id_for_role(int role) {
      device_t device;
      auto status = device_enum->GetDefaultAudioEndpoint(
        eRender,
        (ERole) role,
        &device);
      if (FAILED(status) || !device) {
        return std::nullopt;
      }

      audio::wstring_t id;
      if (FAILED(device->GetId(&id))) {
        return std::nullopt;
      }

      return std::wstring { id.get() };
    }

    std::optional<std::vector<std::optional<std::wstring>>>
    capture_default_device_roles() {
      std::vector<std::optional<std::wstring>> defaults;
      defaults.reserve(ERole_enum_count);

      for (int role = 0; role < (int) ERole_enum_count; ++role) {
        auto device_id = default_device_id_for_role(role);
        if (!device_id) {
          BOOST_LOG(error) << "Couldn't read the default audio device for role ["sv << role << ']';
          return std::nullopt;
        }
        defaults.emplace_back(std::move(*device_id));
      }

      return defaults;
    }

    void
    log_set_default_endpoint_failure(const std::string &sink, int role, HRESULT status) {
      if (status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || status == E_INVALIDARG) {
        BOOST_LOG(warning) << "Audio sink not found: "sv << sink;
      }
      else {
        BOOST_LOG(warning) << "Couldn't set ["sv << sink << "] to role ["sv << role << "]: 0x"sv
                           << util::hex(status).to_string_view();
      }
    }

    int
    set_default_device_roles(
      const std::wstring &device_id,
      const std::string &sink,
      const std::vector<std::optional<std::wstring>> &rollback_device_ids) {
      for (int role = 0; role < (int) ERole_enum_count; ++role) {
        auto status = policy->SetDefaultEndpoint(device_id.c_str(), (ERole) role);
        if (FAILED(status)) {
          log_set_default_endpoint_failure(sink, role, status);

          for (int rollback_role = 0; rollback_role < role; ++rollback_role) {
            const auto &rollback_device_id = rollback_device_ids[rollback_role];
            if (!rollback_device_id) {
              continue;
            }

            auto current_device_id = default_device_id_for_role(rollback_role);
            if (current_device_id && *current_device_id == device_id) {
              auto rollback_status = policy->SetDefaultEndpoint(
                rollback_device_id->c_str(),
                (ERole) rollback_role);
              if (FAILED(rollback_status)) {
                log_set_default_endpoint_failure(sink, rollback_role, rollback_status);
              }
            }
          }

          return -1;
        }
      }

      return 0;
    }

    void
    restore_assigned_sink() {
      std::lock_guard lock { assigned_sink_mutex };

      const auto &sink = assigned_sink;
      if (!config::audio.keep_sink_default || sink.empty()) {
        return;
      }

      if (assigned_sink_device_id && all_default_roles_match(*assigned_sink_device_id)) {
        return;
      }

      auto rollback_device_ids = capture_default_device_roles();
      if (!rollback_device_ids) {
        return;
      }

      auto virtual_sink_info = extract_virtual_sink_info(sink);
      if (virtual_sink_info) {
        BOOST_LOG(info) << "Restoring virtual audio sink after default device changed";
        notify_virtual_sink_managed();
      }
      else {
        BOOST_LOG(info) << "Restoring selected audio sink after default device changed";
      }

      if (!assigned_sink_device_id ||
          set_default_device_roles(*assigned_sink_device_id, sink, *rollback_device_ids)) {
        BOOST_LOG(warning) << "Couldn't restore selected audio sink after default device changed";
      }
    }

    std::unique_ptr<mic_t>
    microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio) override {
      auto mic = std::make_unique<mic_wasapi_t>();

      if (mic->init(sample_rate, frame_size, channels, continuous_audio, {})) {
        return nullptr;
      }

      // The target is read when the device changes so sessions created before the
      // initial sink assignment can still restore the selected sink.
      mic->default_endpt_changed_cb = [this] {
        restore_assigned_sink();
      };

      return mic;
    }

    std::unique_ptr<mic_t>
    microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous_audio, const std::string &sink) override {
      std::optional<std::wstring> selected_device_id;
      if (!sink.empty()) {
        selected_device_id = resolve_sink_device_id(sink);
        if (!selected_device_id) {
          BOOST_LOG(error) << "Couldn't find the configured audio capture sink "sv << sink;
          return nullptr;
        }
      }

      auto mic = std::make_unique<mic_wasapi_t>();

      if (mic->init(sample_rate, frame_size, channels, continuous_audio, std::move(selected_device_id))) {
        return nullptr;
      }

      // The target is read when the device changes so sessions created before the
      // initial sink assignment can still restore the selected sink.
      mic->default_endpt_changed_cb = [this] {
        restore_assigned_sink();
      };

      return mic;
    }

    /**
     * If the requested sink is a virtual sink, meaning no speakers attached to
     * the host, then we can seamlessly set the format to stereo and surround sound.
     *
     * Any virtual sink detected will be prefixed by:
     *    virtual-(format name)
     * If it doesn't contain that prefix, then the format will not be changed
     */
    std::optional<std::wstring>
    set_format(const std::string &sink) {
      if (sink.empty()) {
        return std::nullopt;
      }

      auto virtual_sink_info = extract_virtual_sink_info(sink);

      if (!virtual_sink_info) {
        // Sink name does not begin with virtual-(format name), hence it's not a virtual sink
        // and we don't want to change playback format of the corresponding device.
        // Also need to perform matching, sink name is not necessarily device_id in this case.
        auto matched = find_device_id(match_all_fields(from_utf8(sink)));
        if (matched) {
          return matched->second;
        }
        else {
          BOOST_LOG(error) << "Couldn't find audio sink " << sink;
          return std::nullopt;
        }
      }

      // When switching to a Steam virtual speaker device, try to retain the bit depth of the
      // default audio device. Switching from a 16-bit device to a 24-bit one has been known to
      // cause glitches for some users.
      int wanted_bits_per_sample = 32;
      if (auto bits = default_device_bits_per_sample()) {
        wanted_bits_per_sample = *bits;
        BOOST_LOG(info) << "Virtual audio device will use "sv << wanted_bits_per_sample << "-bit to match default device"sv;
      }

      auto &device_id = virtual_sink_info->first;
      auto &waveformats = virtual_sink_info->second.get().virtual_sink_waveformats;
      for (const auto index : waveformat_try_order(waveformats)) {
        const auto &waveformat = waveformats[index];
        // We're using completely undocumented and unlisted API,
        // better not pass objects without copying them first.
        auto device_id_copy = device_id;
        auto waveformat_copy = waveformat;
        auto waveformat_copy_pointer = reinterpret_cast<WAVEFORMATEX *>(&waveformat_copy);

        WAVEFORMATEXTENSIBLE p {};
        if (SUCCEEDED(policy->SetDeviceFormat(device_id_copy.c_str(), waveformat_copy_pointer, (WAVEFORMATEX *) &p))) {
          if (waveformat.Samples.wValidBitsPerSample != wanted_bits_per_sample) {
            BOOST_LOG(info) << "The virtual audio sink has no "sv << wanted_bits_per_sample << "-bit format for this layout, using "sv
                            << waveformat.Samples.wValidBitsPerSample << "-bit"sv;
          }
          BOOST_LOG(info) << "Changed virtual audio sink format to " << logging::bracket(waveformat_to_pretty_string(waveformat));
          return device_id;
        }
      }

      BOOST_LOG(error) << "Couldn't set virtual audio sink waveformat";
      return std::nullopt;
    }

    int
    set_sink(const std::string &sink) override {
      std::lock_guard lock { assigned_sink_mutex };

      return set_sink_locked(sink);
    }

    bool
    restore_sink_if_assigned(const std::string &sink) override {
      std::lock_guard lock { assigned_sink_mutex };

      if (assigned_sink.empty()) {
        BOOST_LOG(debug) << "Audio sink was not assigned by Sunshine; skipping restoration";
        return true;
      }

      if (!assigned_sink_device_id) {
        BOOST_LOG(debug) << "Skipping audio sink restoration because the assigned device is unavailable";
        return true;
      }

      bool restored_any {};
      for (int role = 0; role < (int) ERole_enum_count; ++role) {
        auto current_device_id = default_device_id_for_role(role);
        if (!current_device_id || *current_device_id != *assigned_sink_device_id) {
          continue;
        }

        const auto &original_device_id = original_default_device_roles[role];
        if (!original_device_id || *original_device_id == *assigned_sink_device_id) {
          continue;
        }

        auto status = policy->SetDefaultEndpoint(original_device_id->c_str(), (ERole) role);
        if (FAILED(status)) {
          log_set_default_endpoint_failure("the original audio sink"s, role, status);
          continue;
        }

        restored_any = true;
      }

      BOOST_LOG(debug) << (restored_any ?
                             "Restored the original audio sink roles after streaming"sv :
                             "Skipped audio sink restoration because no assigned role changed"sv);
      assigned_sink.clear();
      assigned_sink_device_id.reset();
      original_default_device_roles.clear();
      return true;
    }

    bool
    has_assigned_sink() override {
      std::lock_guard lock { assigned_sink_mutex };
      return !assigned_sink.empty();
    }

  private:
    int
    set_sink_locked(const std::string &sink) {
      assigned_sink.clear();
      assigned_sink_device_id.reset();
      original_default_device_roles.clear();

      auto device_id = set_format(sink);
      if (!device_id) {
        return -1;
      }

      auto original_device_roles = capture_default_device_roles();
      if (!original_device_roles) {
        return -1;
      }

      if (set_default_device_roles(*device_id, sink, *original_device_roles)) {
        return -1;
      }

      assigned_sink = sink;
      assigned_sink_device_id = *device_id;
      original_default_device_roles = std::move(*original_device_roles);
      return 0;
    }

  public:
    void
    notify_virtual_sink_managed() {
      const auto now = std::chrono::steady_clock::now();
      std::lock_guard<std::mutex> lock(last_virtual_sink_notification_mutex);
      if (now - last_virtual_sink_notification < std::chrono::seconds(30)) {
        return;
      }

      last_virtual_sink_notification = now;
      BOOST_LOG(info) << "Virtual audio sink is being kept selected for host audio streaming";
      const auto notification_id = tray_state::set_notification(
        "Audio device kept for streaming",
        "Sunshine is keeping the virtual audio device selected for host audio streaming. Stop the stream before switching playback devices.");
      task_pool.pushDelayed([notification_id]() {
        tray_state::clear_notification_if(notification_id);
      },
        std::chrono::seconds(10));
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      system_tray::show_notification(
        "Audio device kept for streaming",
        "Sunshine is keeping the virtual audio device selected for host audio streaming. Stop the stream before switching playback devices.");
#endif
    }

    enum class match_field_e {
      device_id,  ///< Match device_id
      device_friendly_name,  ///< Match endpoint friendly name
      adapter_friendly_name,  ///< Match adapter friendly name
      device_description,  ///< Match endpoint description
    };

    using match_fields_list_t = std::vector<std::pair<match_field_e, std::wstring>>;
    using matched_field_t = std::pair<match_field_e, std::wstring>;

    audio_control_t::match_fields_list_t
    match_steam_speakers() {
      return {
        { match_field_e::adapter_friendly_name, L"Steam Streaming Speakers" }
      };
    }

    audio_control_t::match_fields_list_t
    match_all_fields(const std::wstring &name) {
      return {
        { match_field_e::device_id, name },  // {0.0.0.00000000}.{29dd7668-45b2-4846-882d-950f55bf7eb8}
        { match_field_e::device_friendly_name, name },  // Digital Audio (S/PDIF) (High Definition Audio Device)
        { match_field_e::device_description, name },  // Digital Audio (S/PDIF)
        { match_field_e::adapter_friendly_name, name },  // High Definition Audio Device
      };
    }

    /**
     * @brief Search for currently present audio device_id using multiple match fields.
     * @param match_list Pairs of match fields and values
     * @return Optional pair of matched field and device_id
     */
    std::optional<matched_field_t>
    find_device_id(const match_fields_list_t &match_list) {
      if (match_list.empty()) {
        return std::nullopt;
      }

      collection_t collection;
      auto status = device_enum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't enumerate: [0x"sv << util::hex(status).to_string_view() << ']';
        return std::nullopt;
      }

      UINT count = 0;
      collection->GetCount(&count);

      std::vector<std::wstring> matched(match_list.size());
      for (auto x = 0; x < count; ++x) {
        audio::device_t device;
        collection->Item(x, &device);

        audio::wstring_t wstring_id;
        device->GetId(&wstring_id);
        std::wstring device_id = wstring_id.get();

        audio::prop_t prop;
        device->OpenPropertyStore(STGM_READ, &prop);

        prop_var_t adapter_friendly_name;
        prop_var_t device_friendly_name;
        prop_var_t device_desc;

        prop->GetValue(PKEY_Device_FriendlyName, &device_friendly_name.prop);
        prop->GetValue(PKEY_DeviceInterface_FriendlyName, &adapter_friendly_name.prop);
        prop->GetValue(PKEY_Device_DeviceDesc, &device_desc.prop);

        for (size_t i = 0; i < match_list.size(); i++) {
          if (matched[i].empty()) {
            const wchar_t *match_value = nullptr;
            switch (match_list[i].first) {
              case match_field_e::device_id:
                match_value = device_id.c_str();
                break;

              case match_field_e::device_friendly_name:
                match_value = device_friendly_name.prop.pwszVal;
                break;

              case match_field_e::adapter_friendly_name:
                match_value = adapter_friendly_name.prop.pwszVal;
                break;

              case match_field_e::device_description:
                match_value = device_desc.prop.pwszVal;
                break;
            }
            if (match_value && std::wcscmp(match_value, match_list[i].second.c_str()) == 0) {
              matched[i] = device_id;
            }
          }
        }
      }

      for (size_t i = 0; i < match_list.size(); i++) {
        if (!matched[i].empty()) {
          return matched_field_t(match_list[i].first, matched[i]);
        }
      }

      return std::nullopt;
    }

    /**
     * @brief Resets the default audio device from Steam Streaming Speakers.
     */
    void
    reset_default_device() {
      auto matched_steam = find_device_id(match_steam_speakers());
      if (!matched_steam) {
        return;
      }
      auto steam_device_id = matched_steam->second;

      {
        // Get the current default audio device (if present)
        auto current_default_dev = default_device(device_enum);
        if (!current_default_dev) {
          return;
        }

        audio::wstring_t current_default_id;
        current_default_dev->GetId(&current_default_id);

        // If Steam Streaming Speakers are already not default, we're done.
        if (steam_device_id != current_default_id.get()) {
          return;
        }
      }

      // Disable the Steam Streaming Speakers temporarily to allow the OS to pick a new default.
      auto hr = policy->SetEndpointVisibility(steam_device_id.c_str(), FALSE);
      if (FAILED(hr)) {
        BOOST_LOG(warning) << "Failed to disable Steam audio device: "sv << util::hex(hr).to_string_view();
        return;
      }

      // Get the newly selected default audio device
      auto new_default_dev = default_device(device_enum);

      // Enable the Steam Streaming Speakers again
      hr = policy->SetEndpointVisibility(steam_device_id.c_str(), TRUE);
      if (FAILED(hr)) {
        BOOST_LOG(warning) << "Failed to enable Steam audio device: "sv << util::hex(hr).to_string_view();
        return;
      }

      // If there's now no audio device, the Steam Streaming Speakers were the only device available.
      // There's no other device to set as the default, so just return.
      if (!new_default_dev) {
        return;
      }

      audio::wstring_t new_default_id;
      new_default_dev->GetId(&new_default_id);

      // Set the new default audio device
      for (int x = 0; x < (int) ERole_enum_count; ++x) {
        policy->SetDefaultEndpoint(new_default_id.get(), (ERole) x);
      }

      BOOST_LOG(info) << "Successfully reset default audio device"sv;
    }

    /**
     * @brief Installs the Steam Streaming Speakers driver, if present.
     * @return `true` if installation was successful.
     */
    bool
    install_steam_audio_drivers() {
#ifdef STEAM_DRIVER_SUBDIR
      // MinGW's libnewdev.a is missing DiInstallDriverW() even though the headers have it,
      // so we have to load it at runtime. It's Vista or later, so it will always be available.
      auto newdev = LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!newdev) {
        BOOST_LOG(error) << "newdev.dll failed to load"sv;
        return false;
      }
      auto fg = util::fail_guard([newdev]() {
        FreeLibrary(newdev);
      });

      auto fn_DiInstallDriverW = (decltype(DiInstallDriverW) *) GetProcAddress(newdev, "DiInstallDriverW");
      if (!fn_DiInstallDriverW) {
        BOOST_LOG(error) << "DiInstallDriverW() is missing"sv;
        return false;
      }

      // Get the current default audio device (if present)
      auto old_default_dev = default_device(device_enum);

      // Install the Steam Streaming Speakers driver
      WCHAR driver_path[MAX_PATH] = {};
      ExpandEnvironmentStringsW(STEAM_AUDIO_DRIVER_PATH, driver_path, ARRAYSIZE(driver_path));
      if (fn_DiInstallDriverW(nullptr, driver_path, 0, nullptr)) {
        BOOST_LOG(info) << "Successfully installed Steam Streaming Speakers"sv;

        // Wait for 5 seconds to allow the audio subsystem to reconfigure things before
        // modifying the default audio device or enumerating devices again.
        Sleep(5000);

        // If there was a previous default device, restore that original device as the
        // default output device just in case installing the new one changed it.
        if (old_default_dev) {
          audio::wstring_t old_default_id;
          old_default_dev->GetId(&old_default_id);

          for (int x = 0; x < (int) ERole_enum_count; ++x) {
            policy->SetDefaultEndpoint(old_default_id.get(), (ERole) x);
          }
        }

        return true;
      }
      else {
        auto err = GetLastError();
        switch (err) {
          case ERROR_ACCESS_DENIED:
            BOOST_LOG(warning) << "Administrator privileges are required to install Steam Streaming Speakers"sv;
            break;
          case ERROR_FILE_NOT_FOUND:
          case ERROR_PATH_NOT_FOUND:
            BOOST_LOG(info) << "Steam audio drivers not found. This is expected if you don't have Steam installed."sv;
            break;
          default:
            BOOST_LOG(warning) << "Failed to install Steam audio drivers: "sv << err;
            break;
        }

        return false;
      }
#else
      BOOST_LOG(warning) << "Unable to install Steam Streaming Speakers on unknown architecture"sv;
      return false;
#endif
    }

    int
    init() {
      auto status = CoCreateInstance(
        CLSID_CPolicyConfigClient,
        nullptr,
        CLSCTX_ALL,
        IID_IPolicyConfig,
        (void **) &policy);

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create audio policy config: [0x"sv << util::hex(status).to_string_view() << ']';

        return -1;
      }

      status = CoCreateInstance(
        CLSID_MMDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        IID_IMMDeviceEnumerator,
        (void **) &device_enum);

      if (FAILED(status)) {
        BOOST_LOG(error) << "Couldn't create Device Enumerator: [0x"sv << util::hex(status).to_string_view() << ']';
        return -1;
      }

      // Without it the wait for a playback device only polls: not a reason to fail.
      if (SUCCEEDED(device_enum->RegisterEndpointNotificationCallback(&device_arrival))) {
        device_arrival_registered = true;
      }
      else {
        BOOST_LOG(debug) << "Couldn't register the playback device notification; waiting for a device polls instead"sv;
      }

      return 0;
    }

    ~audio_control_t() override {
      if (device_arrival_registered && device_enum) {
        device_enum->UnregisterEndpointNotificationCallback(&device_arrival);
      }
    }

    policy_t policy;
    audio::device_enum_t device_enum;
    audio_default_wait::gate_t default_output_gate;
    device_arrival_t device_arrival { default_output_gate };
    bool device_arrival_registered = false;
    std::string assigned_sink;
    std::optional<std::wstring> assigned_sink_device_id;
    std::vector<std::optional<std::wstring>> original_default_device_roles;
    std::mutex assigned_sink_mutex;
    std::chrono::steady_clock::time_point last_virtual_sink_notification {};
    std::mutex last_virtual_sink_notification_mutex;

    int
    init_mic_redirect_device() override {
      return init_mic_redirect();
    }

    void
    release_mic_redirect_device() override {
      release_mic_redirect();
    }

    int
    write_mic_pcm(const std::int16_t *samples, std::size_t frame_count) override {
      return write_mic_redirect_pcm(samples, frame_count);
    }
  };
}  // namespace platf::audio

namespace platf {

  // It's not big enough to justify it's own source file :/
  namespace dxgi {
    int
    init();
  }

  std::unique_ptr<audio_control_t>
  audio_control() {
    audio::default_device_notice.reset();
    auto control = std::make_unique<audio::audio_control_t>();

    if (control->init()) {
      return nullptr;
    }

    // Install Steam Streaming Speakers if needed. We do this during audio_control() to ensure
    // the sink information returned includes the new Steam Streaming Speakers device.
    if (config::audio.install_steam_drivers && !control->find_device_id(control->match_steam_speakers())) {
      // This is best effort. Don't fail if it doesn't work.
      control->install_steam_audio_drivers();
    }

    return control;
  }

  std::unique_ptr<deinit_t>
  init_audio_thread() {
    auto guard = std::make_unique<audio::co_init_t>();
    if (!guard->initialized()) {
      BOOST_LOG(error) << "Failed to initialize COM for the audio thread: [0x"sv
                       << util::hex(guard->result()).to_string_view() << ']';
      return nullptr;
    }

    return guard;
  }

  std::unique_ptr<deinit_t>
  init() {
    const auto log_phase = [](const std::string &line) { BOOST_LOG(info) << line; };
    {
      startup::phase_t phase("platf: shaders (dxgi::init)", log_phase);
      if (dxgi::init()) {
        return nullptr;
      }
    }
    startup::phase_t audio_phase("platf: audio default device", log_phase);

    // Initialize COM
    auto co_init = std::make_unique<platf::audio::co_init_t>();

    // If Steam Streaming Speakers are currently the default audio device,
    // change the default to something else (if another device is available).
    audio::audio_control_t audio_ctrl;
    if (audio_ctrl.init() == 0) {
      audio_ctrl.reset_default_device();
    }

    return co_init;
  }
}  // namespace platf
