#include "linphone_windows_bridge.h"
#include "audio_device_preference.h"
#include "device_call_policy.h"

#include <flutter/event_channel.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_channel.h>
#include <flutter/standard_message_codec.h>
#include <flutter/standard_method_codec.h>

#include <shellapi.h>
#include <shobjidl.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <algorithm>
#include <map>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "headset_call_control.h"

namespace {

#define VOIPCLOUD_STRINGIFY_VALUE(value) #value
#define VOIPCLOUD_STRINGIFY(value) VOIPCLOUD_STRINGIFY_VALUE(value)

constexpr UINT kLinphoneBridgeEventMessage = WM_APP + 0x5C1;
constexpr UINT kLinphoneIterateMessage = WM_APP + 0x5C2;
constexpr UINT kVoipCloudTrayIconId = 1;
// LinphoneReasonBusy is device-scoped (SIP 486); Declined would be global 603.
constexpr int kLinphoneReasonBusy = 6;
constexpr int kLinphoneToneCallLost = 4;
constexpr int kLinphoneToneCallEnd = 5;
constexpr int kLinphoneToneCallWaiting = 2;
std::atomic<uint64_t> g_tone_file_sequence{0};
std::atomic<uint64_t> g_call_history_event_sequence{0};
constexpr wchar_t kVoipCloudRegistryPath[] =
    L"Software\\ThinkSwift\\VoipCloud";
constexpr wchar_t kDeviceDndRegistryValue[] = L"DeviceDndEnabled";
constexpr wchar_t kAudioOutputRegistryValue[] = L"AudioOutputEndpoint";
constexpr wchar_t kAudioInputRegistryValue[] = L"AudioInputEndpoint";
constexpr wchar_t kMicrophoneVolumeRegistryValue[] = L"MicrophoneVolume";
constexpr wchar_t kCallAudioVolumeRegistryValue[] = L"CallAudioVolume";
constexpr wchar_t kRingtoneVolumeRegistryValue[] = L"RingtoneVolume";
constexpr wchar_t kWaitingVolumeRegistryValue[] = L"CallWaitingVolume";
constexpr wchar_t kRingbackVolumeRegistryValue[] = L"RingbackVolume";
constexpr wchar_t kSipInstanceUuidRegistryValue[] = L"SipInstanceUuid";
constexpr char kVoipCloudVersion[] =
    VOIPCLOUD_STRINGIFY(FLUTTER_VERSION_MAJOR) "."
    VOIPCLOUD_STRINGIFY(FLUTTER_VERSION_MINOR) "."
    VOIPCLOUD_STRINGIFY(FLUTTER_VERSION_PATCH);

bool LoadDeviceDndEnabled() {
  DWORD enabled = 0;
  DWORD size = sizeof(enabled);
  const LSTATUS status = RegGetValueW(
      HKEY_CURRENT_USER, kVoipCloudRegistryPath, kDeviceDndRegistryValue,
      RRF_RT_REG_DWORD, nullptr, &enabled, &size);
  return status == ERROR_SUCCESS && enabled != 0;
}

bool SaveDeviceDndEnabled(bool enabled) {
  HKEY key = nullptr;
  const LSTATUS create_status = RegCreateKeyExW(
      HKEY_CURRENT_USER, kVoipCloudRegistryPath, 0, nullptr,
      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr);
  if (create_status != ERROR_SUCCESS || key == nullptr) {
    return false;
  }
  const DWORD value = enabled ? 1 : 0;
  const LSTATUS write_status = RegSetValueExW(
      key, kDeviceDndRegistryValue, 0, REG_DWORD,
      reinterpret_cast<const BYTE*>(&value), sizeof(value));
  RegCloseKey(key);
  return write_status == ERROR_SUCCESS;
}

std::wstring Utf8ToWide(const std::string& value) {
  if (value.empty()) {
    return {};
  }
  const int length = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
      static_cast<int>(value.size()), nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring converted(length, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), converted.data(), length);
  return converted;
}

// The trace file is opened once and kept open. TraceNative runs on the UI
// thread for every native call, so creating folders, reopening the file and
// forcing a disk flush each time made every click wait on the disk. Appended
// writes reach the operating system immediately and survive a crash of the
// app, which is all the trace is for.
HANDLE TraceFileHandle() {
  static const HANDLE handle = []() -> HANDLE {
    wchar_t local_app_data[MAX_PATH] = {};
    const auto length =
        GetEnvironmentVariableW(L"LOCALAPPDATA", local_app_data, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
      return INVALID_HANDLE_VALUE;
    }
    std::wstring trace_path(local_app_data, length);
    trace_path.append(L"\\ThinkSwift");
    CreateDirectoryW(trace_path.c_str(), nullptr);
    trace_path.append(L"\\VoipCloud");
    CreateDirectoryW(trace_path.c_str(), nullptr);
    trace_path.append(L"\\logs");
    CreateDirectoryW(trace_path.c_str(), nullptr);
    trace_path.append(L"\\voipcloud_linphone_trace.log");
    return CreateFileW(trace_path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  }();
  return handle;
}

void TraceNative(const std::string& message) {
  const HANDLE file = TraceFileHandle();
  if (file == INVALID_HANDLE_VALUE) {
    return;
  }
  SYSTEMTIME now{};
  GetLocalTime(&now);
  std::ostringstream timestamped;
  timestamped << now.wYear << '-' << now.wMonth << '-' << now.wDay << ' '
              << now.wHour << ':' << now.wMinute << ':' << now.wSecond << '.'
              << now.wMilliseconds << ' ' << message << "\r\n";
  const std::string line = timestamped.str();
  DWORD written = 0;
  WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written,
            nullptr);
  OutputDebugStringA(line.c_str());
}

std::string ExecutableDirectoryUtf8() {
  wchar_t executable_path[MAX_PATH] = {};
  const auto length = GetModuleFileNameW(nullptr, executable_path, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) {
    return std::string();
  }

  std::wstring directory(executable_path, length);
  const auto separator = directory.find_last_of(L"\\/");
  if (separator == std::wstring::npos) {
    return std::string();
  }
  directory.resize(separator);

  const int utf8_length = WideCharToMultiByte(
      CP_UTF8, 0, directory.c_str(), static_cast<int>(directory.size()),
      nullptr, 0, nullptr, nullptr);
  if (utf8_length <= 0) {
    return std::string();
  }
  std::string utf8_directory(static_cast<size_t>(utf8_length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, directory.c_str(),
                      static_cast<int>(directory.size()),
                      utf8_directory.data(), utf8_length, nullptr, nullptr);
  return utf8_directory;
}

using EncodableMap = flutter::EncodableMap;
using EncodableValue = flutter::EncodableValue;
using MethodCall = flutter::MethodCall<EncodableValue>;
using MethodResult = flutter::MethodResult<EncodableValue>;
using EventSink = flutter::EventSink<EncodableValue>;
using Microsoft::WRL::ComPtr;

constexpr size_t kCallHistoryOutboxCapacity = 200;
constexpr int64_t kCallHistoryOutboxMaxAgeMilliseconds =
    30LL * 24LL * 60LL * 60LL * 1000LL;

int64_t CurrentEpochMilliseconds() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::filesystem::path CallHistoryOutboxDirectory() {
  wchar_t local_app_data[MAX_PATH] = {};
  const auto length = GetEnvironmentVariableW(
      L"LOCALAPPDATA", local_app_data, MAX_PATH);
  if (length == 0 || length >= MAX_PATH) {
    return {};
  }
  return std::filesystem::path(std::wstring(local_app_data, length)) /
         L"ThinkSwift" / L"VoipCloud" / L"CallHistory";
}

std::string MapString(const EncodableMap& map, const char* key) {
  const auto found = map.find(EncodableValue(std::string(key)));
  if (found == map.end()) {
    return {};
  }
  const auto* value = std::get_if<std::string>(&found->second);
  return value == nullptr ? std::string() : *value;
}

int64_t MapInt64(const EncodableMap& map, const char* key) {
  const auto found = map.find(EncodableValue(std::string(key)));
  if (found == map.end()) {
    return 0;
  }
  if (const auto* value = std::get_if<int64_t>(&found->second)) {
    return *value;
  }
  if (const auto* value = std::get_if<int32_t>(&found->second)) {
    return *value;
  }
  return 0;
}

bool IsTerminalCallPayload(const EncodableMap& payload) {
  const auto status = MapString(payload, "status");
  return status == "ended" || status == "failed" || status == "missed";
}

std::string NewCallHistoryEventId() {
  std::ostringstream value;
  value << std::hex << CurrentEpochMilliseconds() << '-'
        << GetCurrentProcessId() << '-'
        << g_call_history_event_sequence.fetch_add(1);
  return value.str();
}

std::optional<EncodableMap> ReadCallHistoryEvent(
    const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::nullopt;
  }
  std::vector<uint8_t> bytes(
      (std::istreambuf_iterator<char>(input)),
      std::istreambuf_iterator<char>());
  const auto decoded =
      flutter::StandardMessageCodec::GetInstance().DecodeMessage(bytes);
  if (!decoded) {
    return std::nullopt;
  }
  const auto* map = std::get_if<EncodableMap>(decoded.get());
  if (map == nullptr) {
    return std::nullopt;
  }
  return *map;
}

std::vector<std::pair<std::filesystem::path, EncodableMap>>
ReadCallHistoryOutbox() {
  std::vector<std::pair<std::filesystem::path, EncodableMap>> events;
  const auto directory = CallHistoryOutboxDirectory();
  std::error_code error;
  if (directory.empty() || !std::filesystem::is_directory(directory, error)) {
    return events;
  }
  for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
    if (error) break;
    if (!entry.is_regular_file(error) || entry.path().extension() != L".event") {
      continue;
    }
    auto event = ReadCallHistoryEvent(entry.path());
    if (event.has_value()) {
      events.emplace_back(entry.path(), std::move(*event));
    } else {
      std::filesystem::remove(entry.path(), error);
    }
  }
  std::sort(events.begin(), events.end(), [](const auto& left, const auto& right) {
    return MapInt64(left.second, "historyPersistedAtEpochMs") <
           MapInt64(right.second, "historyPersistedAtEpochMs");
  });
  return events;
}

void PruneCallHistoryOutbox() {
  auto events = ReadCallHistoryOutbox();
  const auto oldest = CurrentEpochMilliseconds() -
                      kCallHistoryOutboxMaxAgeMilliseconds;
  std::error_code error;
  for (const auto& event : events) {
    if (MapInt64(event.second, "historyPersistedAtEpochMs") < oldest) {
      std::filesystem::remove(event.first, error);
    }
  }
  events = ReadCallHistoryOutbox();
  while (events.size() > kCallHistoryOutboxCapacity) {
    std::filesystem::remove(events.front().first, error);
    events.erase(events.begin());
  }
}

std::optional<EncodableMap> PersistCallHistoryEvent(
    const EncodableMap& payload) {
  auto event = payload;
  const auto event_id = NewCallHistoryEventId();
  event[EncodableValue("historyEventId")] = EncodableValue(event_id);
  event[EncodableValue("historyReplay")] = EncodableValue(false);
  event[EncodableValue("historyPersistedAtEpochMs")] =
      EncodableValue(CurrentEpochMilliseconds());
  const auto directory = CallHistoryOutboxDirectory();
  if (directory.empty()) {
    return std::nullopt;
  }
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    return std::nullopt;
  }
  const auto call_id = MapString(event, "id");
  for (const auto& existing : ReadCallHistoryOutbox()) {
    if (!call_id.empty() && MapString(existing.second, "id") == call_id) {
      std::filesystem::remove(existing.first, error);
    }
  }
  const auto bytes = flutter::StandardMessageCodec::GetInstance()
                         .EncodeMessage(EncodableValue(event));
  if (!bytes) {
    return std::nullopt;
  }
  const auto final_path = directory / Utf8ToWide(event_id + ".event");
  const auto temporary_path = directory / Utf8ToWide(event_id + ".tmp");
  {
    std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      return std::nullopt;
    }
    output.write(reinterpret_cast<const char*>(bytes->data()),
                 static_cast<std::streamsize>(bytes->size()));
    output.flush();
    if (!output) {
      output.close();
      std::filesystem::remove(temporary_path, error);
      return std::nullopt;
    }
  }
  std::filesystem::rename(temporary_path, final_path, error);
  if (error) {
    std::filesystem::remove(temporary_path, error);
    return std::nullopt;
  }
  PruneCallHistoryOutbox();
  return event;
}

void AcknowledgeCallHistoryEvent(const std::string& event_id) {
  if (event_id.empty() ||
      !std::all_of(event_id.begin(), event_id.end(), [](unsigned char value) {
        return std::isalnum(value) || value == '-';
      })) {
    return;
  }
  std::error_code error;
  std::filesystem::remove(
      CallHistoryOutboxDirectory() / Utf8ToWide(event_id + ".event"), error);
}

void ClearCallHistoryOutbox() {
  std::error_code error;
  std::filesystem::remove_all(CallHistoryOutboxDirectory(), error);
}

struct LinphoneFactory;
struct LinphoneCore;
struct LinphoneCoreCbs;
struct LinphoneProxyConfig;
struct LinphoneAuthInfo;
struct LinphoneAddress;
struct LinphoneAccountParams;
struct LinphoneAccount;
struct LinphoneCallParams;
struct LinphoneCall;
struct LinphonePlayer;
struct LinphoneCallLog;
struct LinphoneEvent;
struct LinphoneContent;
struct LinphoneErrorInfo;
struct LinphoneAudioDevice;
struct LinphoneCallStats;
struct LinphoneCallParams;
struct LinphonePayloadType;
struct BctbxList {
  BctbxList* next;
  BctbxList* previous;
  void* data;
};

using RegistrationCallback =
    void (*)(LinphoneCore*, LinphoneProxyConfig*, int, const char*);
using CallStateCallback =
    void (*)(LinphoneCore*, LinphoneCall*, int, const char*);
using NotifyReceivedCallback =
    void (*)(LinphoneCore*, LinphoneEvent*, const char*, const LinphoneContent*);
using SubscriptionStateCallback =
    void (*)(LinphoneCore*, LinphoneEvent*, int);

std::string PointerId(const void* value) {
  std::ostringstream stream;
  stream << "win-" << reinterpret_cast<std::uintptr_t>(value);
  return stream.str();
}

std::string StringArg(const EncodableMap& args, const char* key) {
  const auto found = args.find(EncodableValue(std::string(key)));
  if (found == args.end()) {
    return std::string();
  }
  if (const auto* value = std::get_if<std::string>(&found->second)) {
    return *value;
  }
  return std::string();
}

bool BoolArg(const EncodableMap& args, const char* key) {
  const auto found = args.find(EncodableValue(std::string(key)));
  if (found == args.end()) {
    return false;
  }
  if (const auto* value = std::get_if<bool>(&found->second)) {
    return *value;
  }
  return false;
}

std::string WideToUtf8(const std::wstring& value) {
  if (value.empty()) return {};
  const int length = WideCharToMultiByte(
      CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0,
      nullptr, nullptr);
  if (length <= 0) return {};
  std::string converted(length, '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      converted.data(), length, nullptr, nullptr);
  return converted;
}

std::string NativeTextToUtf8(const char* raw_value) {
  if (raw_value == nullptr || *raw_value == '\0') return {};
  const std::string value(raw_value);
  if (!Utf8ToWide(value).empty()) return value;

  // Some Windows audio backends expose endpoint labels in the active ANSI
  // code page even though liblinphone's cross-platform API normally returns
  // UTF-8. Flutter's StandardMethodCodec rejects those bytes (for example the
  // registered-symbol byte in Intel audio-device names), so normalize them at
  // the native boundary before constructing EncodableValue strings.
  const int wide_length = MultiByteToWideChar(
      CP_ACP, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
  if (wide_length <= 0) return {};
  std::wstring wide(static_cast<size_t>(wide_length), L'\0');
  if (MultiByteToWideChar(CP_ACP, 0, value.data(),
                          static_cast<int>(value.size()), wide.data(),
                          wide_length) <= 0) {
    return {};
  }
  return WideToUtf8(wide);
}

std::string LoadRegistryString(const wchar_t* name) {
  DWORD size = 0;
  if (RegGetValueW(HKEY_CURRENT_USER, kVoipCloudRegistryPath, name,
                   RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS ||
      size < sizeof(wchar_t)) {
    return {};
  }
  std::wstring value(size / sizeof(wchar_t), L'\0');
  if (RegGetValueW(HKEY_CURRENT_USER, kVoipCloudRegistryPath, name,
                   RRF_RT_REG_SZ, nullptr, value.data(), &size) !=
      ERROR_SUCCESS) {
    return {};
  }
  while (!value.empty() && value.back() == L'\0') value.pop_back();
  return WideToUtf8(value);
}

bool SaveRegistryString(const wchar_t* name, const std::string& value) {
  const std::wstring wide = Utf8ToWide(value);
  if (wide.empty()) return false;
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kVoipCloudRegistryPath, 0, nullptr,
                      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS || key == nullptr) {
    return false;
  }
  const auto status = RegSetValueExW(key, name, 0, REG_SZ,
                 reinterpret_cast<const BYTE*>(wide.c_str()),
                 static_cast<DWORD>((wide.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  return status == ERROR_SUCCESS;
}

std::string StableSipInstanceUuid() {
  std::string existing = LoadRegistryString(kSipInstanceUuidRegistryValue);
  if (!existing.empty()) return existing;
  GUID guid{};
  if (FAILED(CoCreateGuid(&guid))) return {};
  wchar_t buffer[40] = {};
  if (StringFromGUID2(guid, buffer, 40) <= 0) return {};
  std::wstring value(buffer);
  if (value.size() >= 2 && value.front() == L'{' && value.back() == L'}') {
    value = value.substr(1, value.size() - 2);
  }
  std::string generated = WideToUtf8(value);
  std::transform(generated.begin(), generated.end(), generated.begin(),
                 [](unsigned char value) {
                   return static_cast<char>(std::tolower(value));
                 });
  SaveRegistryString(kSipInstanceUuidRegistryValue, generated);
  return generated;
}

int LoadRegistryLevel(const wchar_t* name) {
  const std::wstring key_name(name == nullptr ? L"" : name);
  const int safe_default =
      key_name == kCallAudioVolumeRegistryValue ? 70 :
      key_name == kRingtoneVolumeRegistryValue ? 55 :
      key_name == kRingbackVolumeRegistryValue ? 45 :
      key_name == kWaitingVolumeRegistryValue ? 30 : 100;
  DWORD value = static_cast<DWORD>(safe_default);
  DWORD size = sizeof(value);
  if (RegGetValueW(HKEY_CURRENT_USER, kVoipCloudRegistryPath, name,
                   RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
    return safe_default;
  }
  return std::clamp(static_cast<int>(value), 0, 100);
}

bool SaveRegistryLevel(const wchar_t* name, int level) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kVoipCloudRegistryPath, 0, nullptr,
                      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS || key == nullptr) {
    return false;
  }
  const DWORD value = static_cast<DWORD>(std::clamp(level, 0, 100));
  const LSTATUS status = RegSetValueExW(
      key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value),
      sizeof(value));
  RegCloseKey(key);
  return status == ERROR_SUCCESS;
}

float VolumePercentToGainDb(int level) {
  const int clamped = std::clamp(level, 0, 100);
  if (clamped == 0) return -80.0f;
  return 20.0f * std::log10(static_cast<float>(clamped) / 100.0f);
}

// The SDK's ring-level control is deprecated and does not attenuate the
// packaged ringtone on every Windows audio backend. Give its ringer a PCM WAV
// whose samples already have the requested gain instead.
std::wstring ScaledSound(const std::string& source, int level,
                         const wchar_t* sound_name) {
  const std::wstring source_path = Utf8ToWide(source);
  HANDLE input = CreateFileW(source_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                             nullptr);
  if (input == INVALID_HANDLE_VALUE) return {};
  LARGE_INTEGER length{};
  if (!GetFileSizeEx(input, &length) || length.QuadPart < 44 ||
      length.QuadPart > 8 * 1024 * 1024) {
    CloseHandle(input);
    return {};
  }
  std::vector<uint8_t> wave(static_cast<size_t>(length.QuadPart));
  DWORD read = 0;
  const bool loaded = ReadFile(input, wave.data(),
                               static_cast<DWORD>(wave.size()), &read,
                               nullptr) && read == wave.size();
  CloseHandle(input);
  if (!loaded || std::memcmp(wave.data(), "RIFF", 4) != 0 ||
      std::memcmp(wave.data() + 8, "WAVE", 4) != 0) return {};

  auto u16 = [&](size_t offset) {
    return static_cast<uint16_t>(wave[offset] | (wave[offset + 1] << 8));
  };
  auto u32 = [&](size_t offset) {
    return static_cast<uint32_t>(wave[offset]) |
           (static_cast<uint32_t>(wave[offset + 1]) << 8) |
           (static_cast<uint32_t>(wave[offset + 2]) << 16) |
           (static_cast<uint32_t>(wave[offset + 3]) << 24);
  };
  bool pcm16 = false;
  size_t data_start = 0;
  size_t data_size = 0;
  for (size_t offset = 12; offset + 8 <= wave.size();) {
    const uint32_t chunk_size = u32(offset + 4);
    const size_t start = offset + 8;
    // Some SDK WAVs use a streaming sentinel for the final data chunk size
    // (for example 0x7ffff000) even though the file itself is complete. Treat
    // the bytes physically present in a final data chunk as authoritative,
    // while continuing to reject truncated metadata chunks.
    const bool extends_past_file = chunk_size > wave.size() - start;
    if (extends_past_file &&
        std::memcmp(wave.data() + offset, "data", 4) != 0) {
      return {};
    }
    if (std::memcmp(wave.data() + offset, "fmt ", 4) == 0 &&
        chunk_size >= 16) {
      pcm16 = u16(start) == 1 && u16(start + 14) == 16;
    } else if (std::memcmp(wave.data() + offset, "data", 4) == 0) {
      data_start = start;
      data_size = extends_past_file ? wave.size() - start : chunk_size;
    }
    if (extends_past_file) break;
    offset = start + chunk_size + (chunk_size & 1);
  }
  if (!pcm16 || data_size == 0 || (data_size & 1) != 0) return {};
  // A tone slider should sound even across its range. A mildly exponential
  // curve gives useful resolution at the quiet end, unlike raw PCM percent.
  const double normalized = std::clamp(level, 0, 100) / 100.0;
  const double gain = std::pow(normalized, 1.6);
  for (size_t offset = data_start; offset < data_start + data_size;
       offset += 2) {
    const int16_t sample = static_cast<int16_t>(u16(offset));
    const int16_t scaled = static_cast<int16_t>(
        std::lround(static_cast<double>(sample) * gain));
    const uint16_t bits = static_cast<uint16_t>(scaled);
    wave[offset] = static_cast<uint8_t>(bits & 0xff);
    wave[offset + 1] = static_cast<uint8_t>(bits >> 8);
  }

  wchar_t temp[MAX_PATH] = {};
  const DWORD temp_length = GetTempPathW(MAX_PATH, temp);
  if (temp_length == 0 || temp_length >= MAX_PATH) return {};
  const std::wstring path = std::wstring(temp) + L"VoipCloud-" + sound_name + L"-" +
                            std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(++g_tone_file_sequence) + L"-" +
                            std::to_wstring(level) + L".wav";
  HANDLE output = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (output == INVALID_HANDLE_VALUE) return {};
  DWORD written = 0;
  const bool saved = WriteFile(output, wave.data(),
                               static_cast<DWORD>(wave.size()), &written,
                               nullptr) && written == wave.size();
  CloseHandle(output);
  if (!saved) {
    DeleteFileW(path.c_str());
    return {};
  }
  return path;
}

std::wstring CreateCallEndTone(int call_audio_level, bool waiting = false, bool ringback = false) {
  const uint32_t kSampleRate = waiting ? 8000 : 16000;
  const uint32_t kDurationMs = ringback ? 6000 : waiting ? 1000 : 160;
  const uint32_t kSampleCount = kSampleRate * kDurationMs / 1000;
  const uint32_t kDataSize = kSampleCount * sizeof(int16_t);
  constexpr size_t kHeaderSize = 44;
  std::vector<uint8_t> wave(kHeaderSize + kDataSize, 0);
  auto write_u16 = [&wave](size_t offset, uint16_t value) {
    wave[offset] = static_cast<uint8_t>(value & 0xff);
    wave[offset + 1] = static_cast<uint8_t>(value >> 8);
  };
  auto write_u32 = [&wave](size_t offset, uint32_t value) {
    wave[offset] = static_cast<uint8_t>(value & 0xff);
    wave[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
    wave[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xff);
    wave[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xff);
  };
  std::memcpy(wave.data(), "RIFF", 4);
  write_u32(4, 36 + kDataSize);
  std::memcpy(wave.data() + 8, "WAVEfmt ", 8);
  write_u32(16, 16);
  write_u16(20, 1);
  write_u16(22, 1);
  write_u32(24, kSampleRate);
  write_u32(28, kSampleRate * sizeof(int16_t));
  write_u16(32, sizeof(int16_t));
  write_u16(34, 16);
  std::memcpy(wave.data() + 36, "data", 4);
  write_u32(40, kDataSize);

  constexpr double kPi = 3.14159265358979323846;
  constexpr double kFrequencyHz = 425.0;
  const uint32_t kFadeSamples = kSampleRate * 20 / 1000;
  const double user_gain = std::clamp(call_audio_level, 0, 100) / 100.0;
  // Cap the indication around -21 dBFS even when call audio is at 100%.
  const double peak = 0.09 * user_gain;
  for (uint32_t i = 0; i < kSampleCount; ++i) {
    if (ringback) {
      const double time = i / static_cast<double>(kSampleRate);
      if (time < 2.0) {
        const double edge = std::clamp(std::min(time / 0.025, (2.0 - time) / 0.025), 0.0, 1.0);
        const auto sample = static_cast<int16_t>((std::sin(2 * kPi * 440 * time) +
            std::sin(2 * kPi * 480 * time)) * 0.08 * user_gain * edge * 32767);
        write_u16(kHeaderSize + i * sizeof(int16_t), static_cast<uint16_t>(sample));
      }
      continue;
    }
    if (waiting) {
      const double time = i / static_cast<double>(kSampleRate);
      if (time < 0.4) {
        const double ramp = std::clamp(std::min(time / 0.025, (0.4 - time) / 0.025), 0.0, 1.0);
        const double envelope = 0.5 - 0.5 * std::cos(kPi * ramp);
        const auto sample = static_cast<int16_t>(std::sin(2 * kPi * 440 * time) *
            0.08 * user_gain * envelope * 32767);
        write_u16(kHeaderSize + i * sizeof(int16_t), static_cast<uint16_t>(sample));
      }
      continue;
    }
    const double fade_in = std::min(1.0, i / static_cast<double>(kFadeSamples));
    const double fade_out = std::min(
        1.0, (kSampleCount - 1 - i) / static_cast<double>(kFadeSamples));
    const double envelope = std::min(fade_in, fade_out);
    const auto sample = static_cast<int16_t>(std::lround(
        std::sin(2.0 * kPi * kFrequencyHz * i / kSampleRate) *
        envelope * peak * 32767.0));
    write_u16(kHeaderSize + i * sizeof(int16_t),
              static_cast<uint16_t>(sample));
  }

  wchar_t temp[MAX_PATH] = {};
  const DWORD temp_length = GetTempPathW(MAX_PATH, temp);
  if (temp_length == 0 || temp_length >= MAX_PATH) return {};
  const std::wstring path = std::wstring(temp) + L"VoipCloud-call-end-" +
                            std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(++g_tone_file_sequence) + L"-" +
                            std::to_wstring(std::clamp(call_audio_level, 0, 100)) +
                            L".wav";
  HANDLE output = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (output == INVALID_HANDLE_VALUE) return {};
  DWORD written = 0;
  const bool saved = WriteFile(output, wave.data(),
                               static_cast<DWORD>(wave.size()), &written,
                               nullptr) && written == wave.size();
  CloseHandle(output);
  if (!saved) {
    DeleteFileW(path.c_str());
    return {};
  }
  return path;
}

int IntArg(const EncodableMap& args, const char* key) {
  const auto found = args.find(EncodableValue(std::string(key)));
  if (found == args.end()) {
    return 0;
  }
  if (const auto* value = std::get_if<int32_t>(&found->second)) {
    return *value;
  }
  if (const auto* value = std::get_if<int64_t>(&found->second)) {
    return static_cast<int>(*value);
  }
  return 0;
}

HICON CreateBadgeOverlayIcon(int raw_count) {
  constexpr int kSize = 32;
  BITMAPV5HEADER header{};
  header.bV5Size = sizeof(header);
  header.bV5Width = kSize;
  header.bV5Height = -kSize;
  header.bV5Planes = 1;
  header.bV5BitCount = 32;
  header.bV5Compression = BI_BITFIELDS;
  header.bV5RedMask = 0x00FF0000;
  header.bV5GreenMask = 0x0000FF00;
  header.bV5BlueMask = 0x000000FF;
  header.bV5AlphaMask = 0xFF000000;

  void* pixels = nullptr;
  HDC screen = GetDC(nullptr);
  HBITMAP color = CreateDIBSection(
      screen, reinterpret_cast<BITMAPINFO*>(&header), DIB_RGB_COLORS,
      &pixels, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (color == nullptr || pixels == nullptr) {
    if (color != nullptr) DeleteObject(color);
    return nullptr;
  }

  auto* argb = static_cast<uint32_t*>(pixels);
  std::fill(argb, argb + kSize * kSize, 0u);
  constexpr int kCenter = kSize / 2;
  constexpr int kRadius = 14;
  for (int y = 0; y < kSize; ++y) {
    for (int x = 0; x < kSize; ++x) {
      const int dx = x - kCenter;
      const int dy = y - kCenter;
      if (dx * dx + dy * dy <= kRadius * kRadius) {
        argb[y * kSize + x] = 0xFFE02032;
      }
    }
  }

  HDC memory = CreateCompatibleDC(nullptr);
  HGDIOBJ old_bitmap = SelectObject(memory, color);
  SetBkMode(memory, TRANSPARENT);
  SetTextColor(memory, RGB(255, 255, 255));
  const int shown_count = std::min(std::max(raw_count, 1), 99);
  const std::wstring label = shown_count >= 99
                                 ? L"99+"
                                 : std::to_wstring(shown_count);
  HFONT font = CreateFontW(
      label.size() > 2 ? 15 : 20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
      CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  HGDIOBJ old_font = SelectObject(memory, font);
  RECT bounds{1, 1, kSize - 1, kSize - 1};
  DrawTextW(memory, label.c_str(), -1, &bounds,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(memory, old_font);
  SelectObject(memory, old_bitmap);
  DeleteObject(font);
  DeleteDC(memory);

  // GDI writes RGB for the glyphs but leaves their alpha unset. Promote any
  // drawn pixel to opaque so the white count survives icon composition.
  for (int index = 0; index < kSize * kSize; ++index) {
    if ((argb[index] & 0x00FFFFFF) != 0) {
      argb[index] |= 0xFF000000;
    }
  }

  std::vector<BYTE> mask_bits((kSize * kSize) / 8, 0);
  HBITMAP mask = CreateBitmap(kSize, kSize, 1, 1, mask_bits.data());
  ICONINFO info{};
  info.fIcon = TRUE;
  info.hbmMask = mask;
  info.hbmColor = color;
  HICON icon = CreateIconIndirect(&info);
  DeleteObject(mask);
  DeleteObject(color);
  return icon;
}

std::vector<std::string> StringListArg(const EncodableMap& args,
                                       const char* key) {
  std::vector<std::string> values;
  const auto found = args.find(EncodableValue(std::string(key)));
  if (found == args.end()) {
    return values;
  }
  const auto* list = std::get_if<flutter::EncodableList>(&found->second);
  if (list == nullptr) {
    return values;
  }
  for (const auto& item : *list) {
    if (const auto* value = std::get_if<std::string>(&item)) {
      values.push_back(*value);
    }
  }
  return values;
}

std::string SubscriptionStateName(int state) {
  switch (state) {
    case 0:
      return "none";
    case 1:
      return "incoming";
    case 2:
      return "progress";
    case 3:
      return "pending";
    case 4:
      return "active";
    case 5:
      return "terminated";
    case 6:
      return "error";
    default:
      return "unknown";
  }
}

const EncodableMap& ArgsMap(const MethodCall& call) {
  static const EncodableMap kEmpty;
  const auto* args = std::get_if<EncodableMap>(call.arguments());
  return args == nullptr ? kEmpty : *args;
}

std::string NormalizeSipAddress(const std::string& value) {
  if (value.rfind("sip:", 0) == 0 || value.rfind("sips:", 0) == 0) {
    return value;
  }
  return "sip:" + value;
}

std::string NormalizeDestination(const std::string& destination,
                                 const std::string& domain) {
  if (destination.rfind("sip:", 0) == 0 ||
      destination.rfind("sips:", 0) == 0) {
    return destination;
  }
  if (destination.find('@') != std::string::npos) {
    return "sip:" + destination;
  }
  return "sip:" + destination + "@" + domain;
}

int TransportType(const std::string& value) {
  if (value == "tls" || value == "TLS") {
    return 2;
  }
  if (value == "tcp" || value == "TCP") {
    return 1;
  }
  return 0;
}

std::string RegistrationStatus(int state) {
  switch (state) {
    case 1:
      return "registering";
    case 2:
      return "registered";
    case 3:
      return "unregistered";
    case 4:
      return "failed";
    default:
      return "unregistered";
  }
}

std::string CallStatus(int state) {
  switch (state) {
    case 1:
    case 2:
    case 17:
      return "ringing";
    case 3:
    case 4:
    case 5:
    case 6:
      return "dialing";
    case 7:
    case 8:
      return "active";
    case 9:
    case 10:
    case 15:
      return "held";
    case 13:
      return "failed";
    case 14:
    case 19:
      return "ended";
    default:
      return "connecting";
  }
}

class StreamHandler : public flutter::StreamHandler<EncodableValue> {
 public:
  explicit StreamHandler(std::unique_ptr<EventSink>* sink,
                         std::function<void()> on_listen = {})
      : sink_(sink), on_listen_(std::move(on_listen)) {}

 protected:
  std::unique_ptr<flutter::StreamHandlerError<EncodableValue>> OnListenInternal(
      const EncodableValue* arguments,
      std::unique_ptr<EventSink>&& events) override {
    *sink_ = std::move(events);
    if (on_listen_) {
      on_listen_();
    }
    return nullptr;
  }

  std::unique_ptr<flutter::StreamHandlerError<EncodableValue>> OnCancelInternal(
      const EncodableValue* arguments) override {
    sink_->reset();
    return nullptr;
  }

 private:
  std::unique_ptr<EventSink>* sink_;
  std::function<void()> on_listen_;
};

// Why liblinphone.dll could not be used: missing beside the app, or present but
// one of the DLLs it needs (its own companions or the Visual C++ runtime) is
// missing. LoadLibrary reports both the same way (error 126), so probe them.
std::string DescribeLinphoneLoadFailure(DWORD error) {
  wchar_t exe_path[MAX_PATH] = {};
  const DWORD length = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
  std::filesystem::path folder;
  if (length > 0 && length < MAX_PATH) {
    folder = std::filesystem::path(exe_path).parent_path();
  }
  const bool beside_app =
      !folder.empty() &&
      (std::filesystem::exists(folder / L"liblinphone.dll") ||
       std::filesystem::exists(folder / L"linphone.dll"));
  std::string text;
  if (!beside_app) {
    text = "liblinphone.dll is not beside the app";
    if (!folder.empty()) text += " (" + WideToUtf8(folder.wstring()) + ")";
    text += ". Rebuild after adding the Linphone SDK, or reinstall VoipCloud.";
    return text;
  }
  static const wchar_t* const kNeeded[] = {
      L"mediastreamer2.dll", L"belle-sip.dll",   L"xml2.dll",
      L"lime.dll",           L"xerces-c.dll",    L"zlib1.dll",
      L"soci_core_4_0.dll",  L"belcard.dll",     L"ZXing.dll",
      L"hidapi.dll",         L"jsoncpp.dll",     L"ortp.dll",
      L"turbojpeg.dll",      L"sqlite3.dll",     L"belr.dll",
      L"bctoolbox.dll",      L"MSVCP140.dll",    L"VCRUNTIME140.dll",
      L"VCRUNTIME140_1.dll"};
  std::string missing;
  for (const wchar_t* name : kNeeded) {
    HMODULE probe = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (probe == nullptr) {
      if (!missing.empty()) missing += ", ";
      missing += WideToUtf8(name);
    } else {
      FreeLibrary(probe);
    }
  }
  text = "liblinphone.dll is present but could not be loaded (Windows error " +
         std::to_string(error) + ").";
  if (!missing.empty()) {
    text += " Missing: " + missing +
            ". Install the Microsoft Visual C++ Redistributable (x64) or "
            "reinstall VoipCloud.";
  }
  return text;
}

class LinphoneApi {
 public:
  ~LinphoneApi() {
    if (module_ != nullptr) {
      FreeLibrary(module_);
    }
  }

  const std::string& load_failure() const { return load_failure_; }

  bool Load() {
    TraceNative("LinphoneApi.Load enter");
    if (module_ != nullptr) {
      TraceNative("LinphoneApi.Load already loaded");
      return true;
    }

    DWORD load_error = 0;
    module_ = LoadLibraryW(L"linphone.dll");
    if (module_ == nullptr) {
      module_ = LoadLibraryW(L"liblinphone.dll");
      if (module_ == nullptr) load_error = GetLastError();
    }
    if (module_ == nullptr) {
      wchar_t configured_path[MAX_PATH] = {};
      const auto length = GetEnvironmentVariableW(
          L"LINPHONE_WINDOWS_DLL", configured_path, MAX_PATH);
      if (length > 0 && length < MAX_PATH) {
        module_ = LoadLibraryW(configured_path);
      }
    }
    if (module_ == nullptr) {
      load_failure_ = DescribeLinphoneLoadFailure(load_error);
      TraceNative("LinphoneApi.Load DLL not loaded: " + load_failure_);
      return false;
    }
    TraceNative("LinphoneApi.Load DLL loaded");

    linphone_factory_get = LoadSymbol<LinphoneFactory* (*)()>(
        "linphone_factory_get");
    linphone_factory_set_top_resources_dir =
        LoadSymbol<void (*)(LinphoneFactory*, const char*)>(
            "linphone_factory_set_top_resources_dir");
    linphone_factory_create_core_3 =
        LoadSymbol<LinphoneCore* (*)(LinphoneFactory*, const char*, const char*,
                                     void*)>(
            "linphone_factory_create_core_3");
    linphone_core_start = LoadSymbol<int (*)(LinphoneCore*)>(
        "linphone_core_start");
    linphone_core_set_user_agent =
        LoadSymbol<void (*)(LinphoneCore*, const char*, const char*)>(
            "linphone_core_set_user_agent");
    linphone_core_set_inc_timeout =
        LoadSymbol<void (*)(LinphoneCore*, int)>(
            "linphone_core_set_inc_timeout");
    linphone_core_set_root_ca =
        LoadSymbol<void (*)(LinphoneCore*, const char*)>(
            "linphone_core_set_root_ca");
    linphone_core_stop = LoadSymbol<void (*)(LinphoneCore*)>(
        "linphone_core_stop");
    linphone_core_unref = LoadSymbol<void (*)(LinphoneCore*)>(
        "linphone_core_unref");
    linphone_core_iterate = LoadSymbol<void (*)(LinphoneCore*)>(
        "linphone_core_iterate");
    linphone_core_get_config = LoadSymbol<void* (*)(LinphoneCore*)>(
        "linphone_core_get_config");
    linphone_config_set_string =
        LoadSymbol<void (*)(void*, const char*, const char*, const char*)>(
            "linphone_config_set_string");
    linphone_factory_create_core_cbs =
        LoadSymbol<LinphoneCoreCbs* (*)(LinphoneFactory*)>(
            "linphone_factory_create_core_cbs");
    linphone_core_cbs_set_registration_state_changed =
        LoadSymbol<void (*)(LinphoneCoreCbs*, RegistrationCallback)>(
            "linphone_core_cbs_set_registration_state_changed");
    linphone_core_cbs_set_call_state_changed =
        LoadSymbol<void (*)(LinphoneCoreCbs*, CallStateCallback)>(
            "linphone_core_cbs_set_call_state_changed");
    linphone_core_cbs_set_notify_received =
        LoadSymbol<void (*)(LinphoneCoreCbs*, NotifyReceivedCallback)>(
            "linphone_core_cbs_set_notify_received");
    linphone_core_cbs_set_subscription_state_changed =
        LoadSymbol<void (*)(LinphoneCoreCbs*, SubscriptionStateCallback)>(
            "linphone_core_cbs_set_subscription_state_changed");
    linphone_core_add_callbacks =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneCoreCbs*)>(
            "linphone_core_add_callbacks");
    linphone_auth_info_new =
        LoadSymbol<LinphoneAuthInfo* (*)(const char*, const char*, const char*,
                                         const char*, const char*,
                                         const char*)>(
            "linphone_auth_info_new");
    linphone_auth_info_new_for_algorithm =
        LoadSymbol<LinphoneAuthInfo* (*)(const char*, const char*, const char*,
                                         const char*, const char*, const char*,
                                         const char*)>(
            "linphone_auth_info_new_for_algorithm");
    linphone_core_add_auth_info =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneAuthInfo*)>(
            "linphone_core_add_auth_info");
    linphone_core_clear_all_auth_info =
        LoadSymbol<void (*)(LinphoneCore*)>("linphone_core_clear_all_auth_info");
    linphone_core_clear_accounts =
        LoadSymbol<void (*)(LinphoneCore*)>("linphone_core_clear_accounts");
    linphone_factory_create_address =
        LoadSymbol<LinphoneAddress* (*)(LinphoneFactory*, const char*)>(
            "linphone_factory_create_address");
    linphone_address_set_transport =
        LoadSymbol<void (*)(LinphoneAddress*, int)>(
            "linphone_address_set_transport");
    linphone_address_set_display_name =
        LoadSymbol<int (*)(LinphoneAddress*, const char*)>(
            "linphone_address_set_display_name");
    linphone_address_as_string_uri_only =
        LoadSymbol<char* (*)(const LinphoneAddress*)>(
            "linphone_address_as_string_uri_only");
    linphone_address_get_display_name =
        LoadSymbol<const char* (*)(const LinphoneAddress*)>(
            "linphone_address_get_display_name");
    linphone_address_get_username =
        LoadSymbol<const char* (*)(const LinphoneAddress*)>(
            "linphone_address_get_username");
    linphone_address_unref = LoadSymbol<void (*)(LinphoneAddress*)>(
        "linphone_address_unref");
    linphone_core_create_account_params =
        LoadSymbol<LinphoneAccountParams* (*)(LinphoneCore*)>(
            "linphone_core_create_account_params");
    linphone_account_params_set_identity_address =
        LoadSymbol<int (*)(LinphoneAccountParams*, const LinphoneAddress*)>(
            "linphone_account_params_set_identity_address");
    linphone_account_params_set_server_address =
        LoadSymbol<int (*)(LinphoneAccountParams*, const LinphoneAddress*)>(
            "linphone_account_params_set_server_address");
    linphone_account_params_enable_register =
        LoadSymbol<void (*)(LinphoneAccountParams*, int)>(
            "linphone_account_params_enable_register");
    linphone_account_params_enable_outbound_proxy =
        LoadSymbol<void (*)(LinphoneAccountParams*, int)>(
            "linphone_account_params_enable_outbound_proxy");
    linphone_account_params_unref =
        LoadSymbol<void (*)(LinphoneAccountParams*)>(
            "linphone_account_params_unref");
    linphone_core_create_account =
        LoadSymbol<LinphoneAccount* (*)(LinphoneCore*, LinphoneAccountParams*)>(
            "linphone_core_create_account");
    linphone_core_add_account =
        LoadSymbol<int (*)(LinphoneCore*, LinphoneAccount*)>(
            "linphone_core_add_account");
    linphone_core_set_default_account =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneAccount*)>(
            "linphone_core_set_default_account");
    linphone_account_get_params =
        LoadSymbol<const LinphoneAccountParams* (*)(LinphoneAccount*)>(
            "linphone_account_get_params");
    linphone_account_params_get_contact_uri_parameters =
        LoadSymbol<const char* (*)(const LinphoneAccountParams*)>(
            "linphone_account_params_get_contact_uri_parameters");
    linphone_account_params_set_contact_uri_parameters =
        LoadSymbol<void (*)(LinphoneAccountParams*, const char*)>(
            "linphone_account_params_set_contact_uri_parameters");
    linphone_account_params_clone =
        LoadSymbol<LinphoneAccountParams* (*)(const LinphoneAccountParams*)>(
            "linphone_account_params_clone");
    linphone_account_set_params =
        LoadSymbol<int (*)(LinphoneAccount*, LinphoneAccountParams*)>(
            "linphone_account_set_params");
    linphone_account_refresh_register =
        LoadSymbol<void (*)(LinphoneAccount*)>(
            "linphone_account_refresh_register");
    linphone_account_params_set_idkey =
        LoadSymbol<void (*)(LinphoneAccountParams*, const char*)>(
            "linphone_account_params_set_idkey");
    linphone_core_remove_account =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneAccount*)>(
            "linphone_core_remove_account");
    linphone_call_params_set_account =
        LoadSymbol<void (*)(LinphoneCallParams*, LinphoneAccount*)>(
            "linphone_call_params_set_account");
    linphone_proxy_config_get_idkey =
        LoadSymbol<const char* (*)(LinphoneProxyConfig*)>(
            "linphone_proxy_config_get_idkey");
    linphone_call_get_to_address =
        LoadSymbol<const LinphoneAddress* (*)(const LinphoneCall*)>(
            "linphone_call_get_to_address");
    linphone_address_get_domain =
        LoadSymbol<const char* (*)(const LinphoneAddress*)>(
            "linphone_address_get_domain");
    linphone_account_get_error_info =
        LoadSymbol<const LinphoneErrorInfo* (*)(LinphoneAccount*)>(
            "linphone_account_get_error_info");
    linphone_error_info_get_reason =
        LoadSymbol<int (*)(const LinphoneErrorInfo*)>(
            "linphone_error_info_get_reason");
    linphone_error_info_get_protocol_code =
        LoadSymbol<int (*)(const LinphoneErrorInfo*)>(
            "linphone_error_info_get_protocol_code");
    linphone_error_info_get_phrase =
        LoadSymbol<const char* (*)(const LinphoneErrorInfo*)>(
            "linphone_error_info_get_phrase");
    linphone_call_get_error_info =
        LoadSymbol<const LinphoneErrorInfo* (*)(const LinphoneCall*)>(
            "linphone_call_get_error_info");
    linphone_error_info_get_sub_error_info =
        LoadSymbol<const LinphoneErrorInfo* (*)(const LinphoneErrorInfo*)>(
            "linphone_error_info_get_sub_error_info");
    linphone_core_refresh_registers =
        LoadSymbol<void (*)(LinphoneCore*)>("linphone_core_refresh_registers");
    linphone_core_create_subscribe =
        LoadSymbol<LinphoneEvent* (*)(LinphoneCore*, const LinphoneAddress*,
                                      const char*, int)>(
            "linphone_core_create_subscribe");
    linphone_event_add_custom_header =
        LoadSymbol<void (*)(LinphoneEvent*, const char*, const char*)>(
            "linphone_event_add_custom_header");
    linphone_event_send_subscribe =
        LoadSymbol<int (*)(LinphoneEvent*, const LinphoneContent*)>(
            "linphone_event_send_subscribe");
    linphone_event_terminate = LoadSymbol<void (*)(LinphoneEvent*)>(
        "linphone_event_terminate");
    linphone_event_unref = LoadSymbol<void (*)(LinphoneEvent*)>(
        "linphone_event_unref");
    linphone_content_get_utf8_text =
        LoadSymbol<const char* (*)(const LinphoneContent*)>(
            "linphone_content_get_utf8_text");
    linphone_content_get_type =
        LoadSymbol<const char* (*)(const LinphoneContent*)>(
            "linphone_content_get_type");
    linphone_content_get_subtype =
        LoadSymbol<const char* (*)(const LinphoneContent*)>(
            "linphone_content_get_subtype");
    linphone_core_create_call_params =
        LoadSymbol<LinphoneCallParams* (*)(LinphoneCore*, LinphoneCall*)>(
            "linphone_core_create_call_params");
    linphone_call_params_enable_video =
        LoadSymbol<void (*)(LinphoneCallParams*, int)>(
            "linphone_call_params_enable_video");
    linphone_call_params_unref = LoadSymbol<void (*)(LinphoneCallParams*)>(
        "linphone_call_params_unref");
    linphone_core_invite_address_with_params =
        LoadSymbol<LinphoneCall* (*)(LinphoneCore*, const LinphoneAddress*,
                                     const LinphoneCallParams*)>(
            "linphone_core_invite_address_with_params");
    linphone_core_invite_address =
        LoadSymbol<LinphoneCall* (*)(LinphoneCore*, const LinphoneAddress*)>(
            "linphone_core_invite_address");
    linphone_core_get_current_call =
        LoadSymbol<LinphoneCall* (*)(LinphoneCore*)>(
            "linphone_core_get_current_call");
    linphone_call_accept = LoadSymbol<int (*)(LinphoneCall*)>(
        "linphone_call_accept");
    linphone_call_decline = LoadSymbol<int (*)(LinphoneCall*, int)>(
        "linphone_call_decline");
    linphone_call_terminate = LoadSymbol<int (*)(LinphoneCall*)>(
        "linphone_call_terminate");
    linphone_call_pause = LoadSymbol<int (*)(LinphoneCall*)>(
        "linphone_call_pause");
    linphone_call_resume = LoadSymbol<int (*)(LinphoneCall*)>(
        "linphone_call_resume");
    linphone_call_send_dtmf = LoadSymbol<int (*)(LinphoneCall*, char)>(
        "linphone_call_send_dtmf");
    linphone_call_transfer_to_another =
        LoadSymbol<int (*)(LinphoneCall*, LinphoneCall*)>(
            "linphone_call_transfer_to_another");
    linphone_core_add_to_conference =
        LoadSymbol<int (*)(LinphoneCore*, LinphoneCall*)>(
            "linphone_core_add_to_conference");
    linphone_core_remove_from_conference =
        LoadSymbol<int (*)(LinphoneCore*, LinphoneCall*)>(
            "linphone_core_remove_from_conference");
    linphone_call_get_remote_address =
        LoadSymbol<const LinphoneAddress* (*)(const LinphoneCall*)>(
            "linphone_call_get_remote_address");
    linphone_call_get_state =
        LoadSymbol<int (*)(const LinphoneCall*)>("linphone_call_get_state");
    linphone_call_get_dir = LoadSymbol<int (*)(const LinphoneCall*)>(
        "linphone_call_get_dir");
    linphone_call_get_call_log =
        LoadSymbol<const LinphoneCallLog* (*)(const LinphoneCall*)>(
            "linphone_call_get_call_log");
    linphone_call_log_get_start_date =
        LoadSymbol<std::time_t (*)(const LinphoneCallLog*)>(
            "linphone_call_log_get_start_date");
    linphone_core_set_mic_enabled = LoadSymbol<void (*)(LinphoneCore*, int)>(
        "linphone_core_set_mic_enabled");
    linphone_core_enable_mic = LoadSymbol<void (*)(LinphoneCore*, int)>(
        "linphone_core_enable_mic");
    linphone_core_get_sound_devices =
        LoadSymbol<const char* const* (*)(LinphoneCore*)>(
            "linphone_core_get_sound_devices");
    linphone_core_get_playback_device =
        LoadSymbol<const char* (*)(LinphoneCore*)>(
            "linphone_core_get_playback_device");
    linphone_core_set_playback_device =
        LoadSymbol<int (*)(LinphoneCore*, const char*)>(
            "linphone_core_set_playback_device");
    linphone_core_set_capture_device =
        LoadSymbol<int (*)(LinphoneCore*, const char*)>(
            "linphone_core_set_capture_device");
    linphone_core_set_ringer_device =
        LoadSymbol<int (*)(LinphoneCore*, const char*)>(
            "linphone_core_set_ringer_device");
    linphone_core_set_mic_gain_db =
        LoadSymbol<void (*)(LinphoneCore*, float)>(
            "linphone_core_set_mic_gain_db");
    linphone_core_set_playback_gain_db =
        LoadSymbol<void (*)(LinphoneCore*, float)>(
            "linphone_core_set_playback_gain_db");
    linphone_core_set_ring_level =
        LoadSymbol<void (*)(LinphoneCore*, int)>(
            "linphone_core_set_ring_level");
    linphone_core_sound_device_can_capture =
        LoadSymbol<int (*)(LinphoneCore*, const char*)>(
            "linphone_core_sound_device_can_capture");
    linphone_core_get_extended_audio_devices =
        LoadSymbol<BctbxList* (*)(const LinphoneCore*)>(
            "linphone_core_get_extended_audio_devices");
    linphone_core_get_output_audio_device =
        LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCore*)>(
            "linphone_core_get_output_audio_device");
    linphone_core_get_input_audio_device =
        LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCore*)>(
            "linphone_core_get_input_audio_device");
    linphone_core_set_output_audio_device =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneAudioDevice*)>(
            "linphone_core_set_output_audio_device");
    linphone_core_set_input_audio_device =
        LoadSymbol<void (*)(LinphoneCore*, LinphoneAudioDevice*)>(
            "linphone_core_set_input_audio_device");
    linphone_core_set_default_output_audio_device = LoadSymbol<void (*)(LinphoneCore*, LinphoneAudioDevice*)>("linphone_core_set_default_output_audio_device");
    linphone_core_set_default_input_audio_device = LoadSymbol<void (*)(LinphoneCore*, LinphoneAudioDevice*)>("linphone_core_set_default_input_audio_device");
    linphone_core_get_default_output_audio_device = LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCore*)>("linphone_core_get_default_output_audio_device");
    linphone_core_get_default_input_audio_device = LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCore*)>("linphone_core_get_default_input_audio_device");
    linphone_call_get_output_audio_device = LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCall*)>("linphone_call_get_output_audio_device");
    linphone_call_get_input_audio_device = LoadSymbol<const LinphoneAudioDevice* (*)(const LinphoneCall*)>("linphone_call_get_input_audio_device");
    linphone_core_set_ring = LoadSymbol<void (*)(LinphoneCore*, const char*)>(
        "linphone_core_set_ring");
    linphone_core_set_ringback =
        LoadSymbol<void (*)(LinphoneCore*, const char*)>(
            "linphone_core_set_ringback");
    linphone_core_set_tone =
        LoadSymbol<void (*)(LinphoneCore*, int, const char*)>(
            "linphone_core_set_tone");
    linphone_core_set_ring_during_incoming_early_media =
        LoadSymbol<void (*)(LinphoneCore*, int)>(
            "linphone_core_set_ring_during_incoming_early_media");
    linphone_core_play_local =
        LoadSymbol<int (*)(LinphoneCore*, const char*)>(
            "linphone_core_play_local");
    linphone_core_create_local_player = LoadSymbol<LinphonePlayer* (*)(LinphoneCore*, const char*, const char*, void*)>("linphone_core_create_local_player");
    linphone_player_open = LoadSymbol<int (*)(LinphonePlayer*, const char*)>("linphone_player_open");
    linphone_player_start = LoadSymbol<int (*)(LinphonePlayer*)>("linphone_player_start");
    linphone_player_seek = LoadSymbol<int (*)(LinphonePlayer*, int)>("linphone_player_seek");
    linphone_player_close = LoadSymbol<void (*)(LinphonePlayer*)>("linphone_player_close");
    linphone_player_unref = LoadSymbol<void (*)(LinphonePlayer*)>("linphone_player_unref");
    linphone_player_set_volume_gain = LoadSymbol<void (*)(LinphonePlayer*, float)>("linphone_player_set_volume_gain");
    linphone_audio_device_get_id =
        LoadSymbol<const char* (*)(const LinphoneAudioDevice*)>(
            "linphone_audio_device_get_id");
    linphone_audio_device_get_device_name =
        LoadSymbol<const char* (*)(const LinphoneAudioDevice*)>(
            "linphone_audio_device_get_device_name");
    linphone_audio_device_get_capabilities =
        LoadSymbol<int (*)(const LinphoneAudioDevice*)>(
            "linphone_audio_device_get_capabilities");
    linphone_audio_device_get_type =
        LoadSymbol<int (*)(const LinphoneAudioDevice*)>(
            "linphone_audio_device_get_type");
    linphone_call_set_output_audio_device =
        LoadSymbol<void (*)(LinphoneCall*, LinphoneAudioDevice*)>(
            "linphone_call_set_output_audio_device");
    linphone_call_set_input_audio_device =
        LoadSymbol<void (*)(LinphoneCall*, LinphoneAudioDevice*)>(
            "linphone_call_set_input_audio_device");
    linphone_call_get_current_quality =
        LoadSymbol<float (*)(const LinphoneCall*)>(
            "linphone_call_get_current_quality");
    linphone_call_get_average_quality =
        LoadSymbol<float (*)(const LinphoneCall*)>(
            "linphone_call_get_average_quality");
    linphone_call_get_duration = LoadSymbol<int (*)(const LinphoneCall*)>(
        "linphone_call_get_duration");
    linphone_call_get_audio_stats =
        LoadSymbol<LinphoneCallStats* (*)(LinphoneCall*)>(
            "linphone_call_get_audio_stats");
    linphone_call_stats_get_round_trip_delay =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_round_trip_delay");
    linphone_call_stats_get_jitter_buffer_size_ms =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_jitter_buffer_size_ms");
    linphone_call_stats_get_receiver_loss_rate =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_receiver_loss_rate");
    linphone_call_stats_get_sender_loss_rate =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_sender_loss_rate");
    linphone_call_stats_get_local_loss_rate =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_local_loss_rate");
    linphone_call_stats_get_download_bandwidth =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_download_bandwidth");
    linphone_call_stats_get_upload_bandwidth =
        LoadSymbol<float (*)(const LinphoneCallStats*)>(
            "linphone_call_stats_get_upload_bandwidth");
    linphone_call_stats_unref = LoadSymbol<void (*)(LinphoneCallStats*)>(
        "linphone_call_stats_unref");
    bctbx_free = LoadSymbol<void (*)(void*)>("bctbx_free");
    bctbx_list_free = LoadSymbol<void (*)(BctbxList*)>("bctbx_list_free");
    if (bctbx_list_free == nullptr) {
      const auto bctoolbox = GetModuleHandleW(L"bctoolbox.dll");
      if (bctoolbox != nullptr) {
        bctbx_list_free = reinterpret_cast<void (*)(BctbxList*)>(
            GetProcAddress(bctoolbox, "bctbx_list_free"));
      }
    }

    const bool required_symbols_loaded = linphone_factory_get != nullptr &&
           linphone_factory_set_top_resources_dir != nullptr &&
           linphone_factory_create_core_3 != nullptr &&
           linphone_core_start != nullptr && linphone_core_stop != nullptr &&
           linphone_core_unref != nullptr &&
           linphone_factory_create_address != nullptr &&
           linphone_auth_info_new != nullptr &&
           linphone_core_create_account_params != nullptr &&
           linphone_core_create_account != nullptr &&
           linphone_core_add_account != nullptr;
    TraceNative(required_symbols_loaded
                    ? "LinphoneApi.Load required symbols loaded"
                    : "LinphoneApi.Load required symbol missing");
    return required_symbols_loaded;
  }

  std::string CopyString(char* value) const {
    if (value == nullptr) {
      return std::string();
    }
    std::string copied(value);
    if (bctbx_free != nullptr) {
      bctbx_free(value);
    }
    return copied;
  }

  LinphoneFactory* (*linphone_factory_get)() = nullptr;
  void (*linphone_factory_set_top_resources_dir)(LinphoneFactory*,
                                                  const char*) = nullptr;
  LinphoneCore* (*linphone_factory_create_core_3)(
      LinphoneFactory*, const char*, const char*, void*) = nullptr;
  int (*linphone_core_start)(LinphoneCore*) = nullptr;
  void (*linphone_core_set_user_agent)(LinphoneCore*, const char*,
                                        const char*) = nullptr;
  void (*linphone_core_set_inc_timeout)(LinphoneCore*, int) = nullptr;
  void (*linphone_core_set_root_ca)(LinphoneCore*, const char*) = nullptr;
  void (*linphone_core_stop)(LinphoneCore*) = nullptr;
  void (*linphone_core_unref)(LinphoneCore*) = nullptr;
  void (*linphone_core_iterate)(LinphoneCore*) = nullptr;
  void* (*linphone_core_get_config)(LinphoneCore*) = nullptr;
  void (*linphone_config_set_string)(void*, const char*, const char*,
                                      const char*) = nullptr;
  LinphoneCoreCbs* (*linphone_factory_create_core_cbs)(LinphoneFactory*) =
      nullptr;
  void (*linphone_core_cbs_set_registration_state_changed)(
      LinphoneCoreCbs*, RegistrationCallback) = nullptr;
  void (*linphone_core_cbs_set_call_state_changed)(LinphoneCoreCbs*,
                                                   CallStateCallback) = nullptr;
  void (*linphone_core_cbs_set_notify_received)(LinphoneCoreCbs*,
                                                NotifyReceivedCallback) =
      nullptr;
  void (*linphone_core_cbs_set_subscription_state_changed)(
      LinphoneCoreCbs*, SubscriptionStateCallback) = nullptr;
  void (*linphone_core_add_callbacks)(LinphoneCore*, LinphoneCoreCbs*) =
      nullptr;
  LinphoneAuthInfo* (*linphone_auth_info_new)(
      const char*, const char*, const char*, const char*, const char*,
      const char*) = nullptr;
  LinphoneAuthInfo* (*linphone_auth_info_new_for_algorithm)(
      const char*, const char*, const char*, const char*, const char*,
      const char*, const char*) = nullptr;
  void (*linphone_core_add_auth_info)(LinphoneCore*, LinphoneAuthInfo*) =
      nullptr;
  void (*linphone_core_clear_all_auth_info)(LinphoneCore*) = nullptr;
  void (*linphone_core_clear_accounts)(LinphoneCore*) = nullptr;
  LinphoneAddress* (*linphone_factory_create_address)(LinphoneFactory*,
                                                      const char*) = nullptr;
  void (*linphone_address_set_transport)(LinphoneAddress*, int) = nullptr;
  int (*linphone_address_set_display_name)(LinphoneAddress*, const char*) =
      nullptr;
  char* (*linphone_address_as_string_uri_only)(const LinphoneAddress*) =
      nullptr;
  const char* (*linphone_address_get_display_name)(const LinphoneAddress*) =
      nullptr;
  const char* (*linphone_address_get_username)(const LinphoneAddress*) =
      nullptr;
  void (*linphone_address_unref)(LinphoneAddress*) = nullptr;
  LinphoneAccountParams* (*linphone_core_create_account_params)(
      LinphoneCore*) = nullptr;
  int (*linphone_account_params_set_identity_address)(
      LinphoneAccountParams*, const LinphoneAddress*) = nullptr;
  int (*linphone_account_params_set_server_address)(
      LinphoneAccountParams*, const LinphoneAddress*) = nullptr;
  void (*linphone_account_params_enable_register)(LinphoneAccountParams*, int) =
      nullptr;
  void (*linphone_account_params_enable_outbound_proxy)(
      LinphoneAccountParams*, int) = nullptr;
  void (*linphone_account_params_unref)(LinphoneAccountParams*) = nullptr;
  LinphoneAccount* (*linphone_core_create_account)(LinphoneCore*,
                                                   LinphoneAccountParams*) =
      nullptr;
  int (*linphone_core_add_account)(LinphoneCore*, LinphoneAccount*) = nullptr;
  void (*linphone_core_set_default_account)(LinphoneCore*, LinphoneAccount*) =
      nullptr;
  const LinphoneAccountParams* (*linphone_account_get_params)(
      LinphoneAccount*) = nullptr;
  const char* (*linphone_account_params_get_contact_uri_parameters)(
      const LinphoneAccountParams*) = nullptr;
  void (*linphone_account_params_set_contact_uri_parameters)(
      LinphoneAccountParams*, const char*) = nullptr;
  LinphoneAccountParams* (*linphone_account_params_clone)(
      const LinphoneAccountParams*) = nullptr;
  int (*linphone_account_set_params)(LinphoneAccount*, LinphoneAccountParams*) =
      nullptr;
  void (*linphone_account_refresh_register)(LinphoneAccount*) = nullptr;
  void (*linphone_account_params_set_idkey)(LinphoneAccountParams*,
                                            const char*) = nullptr;
  void (*linphone_core_remove_account)(LinphoneCore*, LinphoneAccount*) =
      nullptr;
  void (*linphone_call_params_set_account)(LinphoneCallParams*,
                                           LinphoneAccount*) = nullptr;
  const char* (*linphone_proxy_config_get_idkey)(LinphoneProxyConfig*) =
      nullptr;
  const LinphoneAddress* (*linphone_call_get_to_address)(const LinphoneCall*) =
      nullptr;
  const char* (*linphone_address_get_domain)(const LinphoneAddress*) = nullptr;
  const LinphoneErrorInfo* (*linphone_account_get_error_info)(
      LinphoneAccount*) = nullptr;
  int (*linphone_error_info_get_reason)(const LinphoneErrorInfo*) = nullptr;
  int (*linphone_error_info_get_protocol_code)(const LinphoneErrorInfo*) =
      nullptr;
  const char* (*linphone_error_info_get_phrase)(const LinphoneErrorInfo*) =
      nullptr;
  const LinphoneErrorInfo* (*linphone_call_get_error_info)(
      const LinphoneCall*) = nullptr;
  const LinphoneErrorInfo* (*linphone_error_info_get_sub_error_info)(
      const LinphoneErrorInfo*) = nullptr;
  void (*linphone_core_refresh_registers)(LinphoneCore*) = nullptr;
  LinphoneEvent* (*linphone_core_create_subscribe)(
      LinphoneCore*, const LinphoneAddress*, const char*, int) = nullptr;
  void (*linphone_event_add_custom_header)(LinphoneEvent*, const char*,
                                           const char*) = nullptr;
  int (*linphone_event_send_subscribe)(LinphoneEvent*,
                                       const LinphoneContent*) = nullptr;
  void (*linphone_event_terminate)(LinphoneEvent*) = nullptr;
  void (*linphone_event_unref)(LinphoneEvent*) = nullptr;
  const char* (*linphone_content_get_utf8_text)(const LinphoneContent*) =
      nullptr;
  const char* (*linphone_content_get_type)(const LinphoneContent*) = nullptr;
  const char* (*linphone_content_get_subtype)(const LinphoneContent*) = nullptr;
  LinphoneCallParams* (*linphone_core_create_call_params)(LinphoneCore*,
                                                          LinphoneCall*) =
      nullptr;
  void (*linphone_call_params_enable_video)(LinphoneCallParams*, int) = nullptr;
  void (*linphone_call_params_unref)(LinphoneCallParams*) = nullptr;
  LinphoneCall* (*linphone_core_invite_address_with_params)(
      LinphoneCore*, const LinphoneAddress*, const LinphoneCallParams*) =
      nullptr;
  LinphoneCall* (*linphone_core_invite_address)(LinphoneCore*,
                                                const LinphoneAddress*) =
      nullptr;
  LinphoneCall* (*linphone_core_get_current_call)(LinphoneCore*) = nullptr;
  int (*linphone_call_accept)(LinphoneCall*) = nullptr;
  int (*linphone_call_decline)(LinphoneCall*, int) = nullptr;
  int (*linphone_call_terminate)(LinphoneCall*) = nullptr;
  int (*linphone_call_pause)(LinphoneCall*) = nullptr;
  int (*linphone_call_resume)(LinphoneCall*) = nullptr;
  int (*linphone_call_send_dtmf)(LinphoneCall*, char) = nullptr;
  int (*linphone_call_transfer_to_another)(LinphoneCall*, LinphoneCall*) =
      nullptr;
  int (*linphone_core_add_to_conference)(LinphoneCore*, LinphoneCall*) =
      nullptr;
  int (*linphone_core_remove_from_conference)(LinphoneCore*, LinphoneCall*) =
      nullptr;
  const LinphoneAddress* (*linphone_call_get_remote_address)(
      const LinphoneCall*) = nullptr;
  int (*linphone_call_get_state)(const LinphoneCall*) = nullptr;
  int (*linphone_call_get_dir)(const LinphoneCall*) = nullptr;
  const LinphoneCallLog* (*linphone_call_get_call_log)(
      const LinphoneCall*) = nullptr;
  std::time_t (*linphone_call_log_get_start_date)(
      const LinphoneCallLog*) = nullptr;
  void (*linphone_core_set_mic_enabled)(LinphoneCore*, int) = nullptr;
  void (*linphone_core_enable_mic)(LinphoneCore*, int) = nullptr;
  const char* const* (*linphone_core_get_sound_devices)(LinphoneCore*) = nullptr;
  const char* (*linphone_core_get_playback_device)(LinphoneCore*) = nullptr;
  int (*linphone_core_set_playback_device)(LinphoneCore*, const char*) = nullptr;
  int (*linphone_core_set_capture_device)(LinphoneCore*, const char*) = nullptr;
  int (*linphone_core_set_ringer_device)(LinphoneCore*, const char*) = nullptr;
  void (*linphone_core_set_mic_gain_db)(LinphoneCore*, float) = nullptr;
  void (*linphone_core_set_playback_gain_db)(LinphoneCore*, float) = nullptr;
  void (*linphone_core_set_ring_level)(LinphoneCore*, int) = nullptr;
  int (*linphone_core_sound_device_can_capture)(LinphoneCore*, const char*) =
      nullptr;
  BctbxList* (*linphone_core_get_extended_audio_devices)(
      const LinphoneCore*) = nullptr;
  const LinphoneAudioDevice* (*linphone_core_get_output_audio_device)(
      const LinphoneCore*) = nullptr;
  const LinphoneAudioDevice* (*linphone_core_get_input_audio_device)(
      const LinphoneCore*) = nullptr;
  void (*linphone_core_set_output_audio_device)(LinphoneCore*,
                                                 LinphoneAudioDevice*) = nullptr;
  void (*linphone_core_set_input_audio_device)(LinphoneCore*,
                                                LinphoneAudioDevice*) = nullptr;
  void (*linphone_core_set_ring)(LinphoneCore*, const char*) = nullptr;
  void (*linphone_core_set_default_output_audio_device)(LinphoneCore*, LinphoneAudioDevice*) = nullptr;
  void (*linphone_core_set_default_input_audio_device)(LinphoneCore*, LinphoneAudioDevice*) = nullptr;
  const LinphoneAudioDevice* (*linphone_core_get_default_output_audio_device)(const LinphoneCore*) = nullptr;
  const LinphoneAudioDevice* (*linphone_core_get_default_input_audio_device)(const LinphoneCore*) = nullptr;
  const LinphoneAudioDevice* (*linphone_call_get_output_audio_device)(const LinphoneCall*) = nullptr;
  const LinphoneAudioDevice* (*linphone_call_get_input_audio_device)(const LinphoneCall*) = nullptr;
  void (*linphone_core_set_ringback)(LinphoneCore*, const char*) = nullptr;
  void (*linphone_core_set_tone)(LinphoneCore*, int, const char*) = nullptr;
  void (*linphone_core_set_ring_during_incoming_early_media)(LinphoneCore*,
                                                             int) = nullptr;
  int (*linphone_core_play_local)(LinphoneCore*, const char*) = nullptr;
  LinphonePlayer* (*linphone_core_create_local_player)(LinphoneCore*, const char*, const char*, void*) = nullptr;
  int (*linphone_player_open)(LinphonePlayer*, const char*) = nullptr;
  int (*linphone_player_start)(LinphonePlayer*) = nullptr;
  int (*linphone_player_seek)(LinphonePlayer*, int) = nullptr;
  void (*linphone_player_close)(LinphonePlayer*) = nullptr;
  void (*linphone_player_unref)(LinphonePlayer*) = nullptr;
  void (*linphone_player_set_volume_gain)(LinphonePlayer*, float) = nullptr;
  const char* (*linphone_audio_device_get_id)(const LinphoneAudioDevice*) =
      nullptr;
  const char* (*linphone_audio_device_get_device_name)(
      const LinphoneAudioDevice*) = nullptr;
  int (*linphone_audio_device_get_capabilities)(const LinphoneAudioDevice*) =
      nullptr;
  int (*linphone_audio_device_get_type)(const LinphoneAudioDevice*) = nullptr;
  void (*linphone_call_set_output_audio_device)(LinphoneCall*,
                                                 LinphoneAudioDevice*) = nullptr;
  void (*linphone_call_set_input_audio_device)(LinphoneCall*,
                                                LinphoneAudioDevice*) = nullptr;
  float (*linphone_call_get_current_quality)(const LinphoneCall*) = nullptr;
  float (*linphone_call_get_average_quality)(const LinphoneCall*) = nullptr;
  int (*linphone_call_get_duration)(const LinphoneCall*) = nullptr;
  LinphoneCallStats* (*linphone_call_get_audio_stats)(LinphoneCall*) = nullptr;
  float (*linphone_call_stats_get_round_trip_delay)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_jitter_buffer_size_ms)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_receiver_loss_rate)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_sender_loss_rate)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_local_loss_rate)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_download_bandwidth)(
      const LinphoneCallStats*) = nullptr;
  float (*linphone_call_stats_get_upload_bandwidth)(
      const LinphoneCallStats*) = nullptr;
  void (*linphone_call_stats_unref)(LinphoneCallStats*) = nullptr;
  void (*bctbx_free)(void*) = nullptr;
  void (*bctbx_list_free)(BctbxList*) = nullptr;

 private:
  template <typename T>
  T LoadSymbol(const char* name) {
    return reinterpret_cast<T>(GetProcAddress(module_, name));
  }

  std::string load_failure_;
  HMODULE module_ = nullptr;
};

}  // namespace

class LinphoneWindowsBridge::Impl {
 public:
  Impl(flutter::BinaryMessenger* messenger, LinphoneWindowsBridge* owner)
      : owner_(owner), device_dnd_enabled_(LoadDeviceDndEnabled()) {
    auto codec = &flutter::StandardMethodCodec::GetInstance();

    method_channel_ =
        std::make_unique<flutter::MethodChannel<EncodableValue>>(
            messenger, "voipcloud/linphone", codec);
    method_channel_->SetMethodCallHandler(
        [this](const MethodCall& call,
               std::unique_ptr<MethodResult> result) {
          HandleMethodCall(call, std::move(result));
        });

    registration_channel_ =
        std::make_unique<flutter::EventChannel<EncodableValue>>(
            messenger, "voipcloud/linphone/registration", codec);
    registration_channel_->SetStreamHandler(
        std::make_unique<StreamHandler>(&registration_sink_));

    call_channel_ = std::make_unique<flutter::EventChannel<EncodableValue>>(
        messenger, "voipcloud/linphone/calls", codec);
    call_channel_->SetStreamHandler(std::make_unique<StreamHandler>(
        &call_sink_, [this]() { FlushPendingCallEvents(); }));

    message_channel_ =
        std::make_unique<flutter::EventChannel<EncodableValue>>(
            messenger, "voipcloud/linphone/messages", codec);
    message_channel_->SetStreamHandler(
        std::make_unique<StreamHandler>(&message_sink_));

    presence_channel_ =
        std::make_unique<flutter::EventChannel<EncodableValue>>(
            messenger, "voipcloud/linphone/presence", codec);
    presence_channel_->SetStreamHandler(
        std::make_unique<StreamHandler>(&presence_sink_));
  }

  ~Impl() { Dispose(); }

  void SendEvent(const std::string& stream, const EncodableMap& payload) {
    if (stream == "registration" && registration_sink_) {
      registration_sink_->Success(EncodableValue(payload));
    } else if (stream == "calls") {
      if (IsTerminalCallPayload(payload) && !BoolArg(payload, "featureCode")) {
        const auto persisted = PersistCallHistoryEvent(payload);
        if (persisted.has_value()) {
          if (call_sink_) {
            call_sink_->Success(EncodableValue(*persisted));
          }
          return;
        }
      }
      if (call_sink_) {
        call_sink_->Success(EncodableValue(payload));
      } else {
        constexpr size_t kDetachedCallEventCapacity = 64;
        if (detached_call_events_.size() >= kDetachedCallEventCapacity) {
          detached_call_events_.erase(detached_call_events_.begin());
        }
        detached_call_events_.push_back(payload);
      }
    } else if (stream == "messages" && message_sink_) {
      message_sink_->Success(EncodableValue(payload));
    } else if (stream == "presence" && presence_sink_) {
      presence_sink_->Success(EncodableValue(payload));
    }
  }

  void FlushPendingCallEvents() {
    if (!call_sink_) {
      return;
    }
    PruneCallHistoryOutbox();
    for (const auto& pending : ReadCallHistoryOutbox()) {
      auto replay = pending.second;
      replay[EncodableValue("historyReplay")] = EncodableValue(true);
      call_sink_->Success(EncodableValue(replay));
    }
    if (detached_call_events_.empty()) {
      return;
    }
    auto pending = std::move(detached_call_events_);
    detached_call_events_.clear();
    for (const auto& payload : pending) {
      call_sink_->Success(EncodableValue(payload));
    }
  }

  void Iterate() {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (core_ != nullptr && api_.linphone_core_iterate != nullptr) {
      const bool trace_this_iteration = !first_iterate_completed_;
      if (trace_this_iteration) {
        TraceNative("Linphone iterate first call begin");
      }
      const auto iterate_started = std::chrono::steady_clock::now();
      api_.linphone_core_iterate(core_);
      const auto iterate_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - iterate_started)
              .count();
      if (iterate_ms >= 200) {
        // The engine runs on the UI thread: a slow pass is felt as lag.
        TraceNative("Linphone iterate slow: " + std::to_string(iterate_ms) +
                    " ms");
      }
      ReconcileWaitingAlert();
      ReconcileRingback();
      // Feature-code calls are hidden, short-lived PBX control operations.
      // Terminate outside their callbacks to avoid reentrant call teardown.
      std::vector<LinphoneCall*> expired;
      const auto now = CurrentEpochMilliseconds();
      for (const auto& item : feature_code_calls_) {
        if (item.second <= now) expired.push_back(item.first);
      }
      for (auto* feature_call : expired) {
        if (feature_code_calls_.count(feature_call) != 0 &&
            !IsTerminalCall(feature_call)) {
          feature_code_calls_[feature_call] = now + 20000;
          api_.linphone_call_terminate(feature_call);
        }
      }
      if (trace_this_iteration) {
        first_iterate_completed_ = true;
        TraceNative("Linphone iterate first call complete");
      }
    }
  }

 private:
  static Impl* active_impl_;

  void HandleMethodCall(const MethodCall& call,
                        std::unique_ptr<MethodResult> result) {
    const auto& method = call.method_name();
    TraceNative("Method " + method);
    if (method == "initialize") {
      Initialize(std::move(result));
    } else if (method == "getSipInstanceId") {
      GetSipInstanceId(std::move(result));
    } else if (method == "configureAccount") {
      ConfigureAccount(ArgsMap(call), std::move(result));
    } else if (method == "register") {
      UpdateRegistration(true, std::move(result));
    } else if (method == "syncCurrentCall") {
      SyncCurrentCall(std::move(result));
    } else if (method == "hasActiveCall") {
      HasActiveCall(std::move(result));
    } else if (method == "setNativeDnd") {
      SetNativeDnd(BoolArg(ArgsMap(call), "enabled"), std::move(result));
    } else if (method == "setAppBadgeCount") {
      owner_->SetAppBadgeCount(IntArg(ArgsMap(call), "count"));
      result->Success();
    } else if (method == "ackCallHistoryEvent") {
      AcknowledgeCallHistoryEvent(
          StringArg(ArgsMap(call), "historyEventId"));
      result->Success();
    } else if (method == "enterBackground" || method == "enterForeground") {
      result->Success();
    } else if (method == "unregister") {
      UpdateRegistration(false, std::move(result));
    } else if (method == "purgeAccount") {
      PurgeAccount(std::move(result));
    } else if (method == "makeCall") {
      MakeCall(StringArg(ArgsMap(call), "destination"), std::move(result),
               false, StringArg(ArgsMap(call), "accountId"));
    } else if (method == "dialFeatureCode") {
      MakeCall(StringArg(ArgsMap(call), "code"), std::move(result), true,
               StringArg(ArgsMap(call), "accountId"));
    } else if (method == "removeSecondaryAccount") {
      RemoveSecondaryAccount(std::move(result));
    } else if (method == "acceptCall") {
      AcceptCall(StringArg(ArgsMap(call), "callId"), std::move(result));
    } else if (method == "rejectCall") {
      DeclineCall(StringArg(ArgsMap(call), "callId"), std::move(result));
    } else if (method == "endCall") {
      WithCall(StringArg(ArgsMap(call), "callId"),
               &LinphoneApi::linphone_call_terminate, std::move(result));
    } else if (method == "hold") {
      WithCall(StringArg(ArgsMap(call), "callId"),
               &LinphoneApi::linphone_call_pause, std::move(result));
    } else if (method == "resume") {
      WithCall(StringArg(ArgsMap(call), "callId"),
               &LinphoneApi::linphone_call_resume, std::move(result));
    } else if (method == "mute") {
      SetMuted(BoolArg(ArgsMap(call), "enabled"), std::move(result));
    } else if (method == "setSpeaker" || method == "setBluetooth") {
      const bool enabled = BoolArg(ArgsMap(call), "enabled");
      const std::string route = method == "setBluetooth"
                                    ? (enabled ? "bluetooth" : "speaker")
                                    : (enabled ? "speaker" : "streaming");
      SetAudioRoute(route,
                    std::string(), std::move(result));
    } else if (method == "ensureBluetoothPermission") {
      result->Success(EncodableValue(true));
    } else if (method == "getAudioRoutes") {
      GetAudioRoutes(std::move(result));
    } else if (method == "getCallQuality") {
      GetCallQuality(std::move(result));
    } else if (method == "setAudioRoute") {
      SetAudioRoute(StringArg(ArgsMap(call), "route"),
                    StringArg(ArgsMap(call), "endpointId"),
                    std::move(result));
    } else if (method == "setAudioInputDevice") {
      SetAudioInputDevice(StringArg(ArgsMap(call), "endpointId"),
                          std::move(result));
    } else if (method == "getAudioVolumeLevels") {
      GetAudioVolumeLevels(std::move(result));
    } else if (method == "setAudioVolume") {
      SetAudioVolume(StringArg(ArgsMap(call), "kind"),
                     IntArg(ArgsMap(call), "level"), std::move(result));
    } else if (method == "playAudioTestSound") {
      PlayAudioTestSound(std::move(result));
    } else if (method == "previewCallWaitingAlert") {
      PreviewWaitingAlert(IntArg(ArgsMap(call), "level"), std::move(result));
    } else if (method == "startAudioInputTest") {
      StartAudioInputTest(std::move(result));
    } else if (method == "getAudioInputLevel") {
      GetAudioInputLevel(std::move(result));
    } else if (method == "stopAudioInputTest") {
      StopAudioInputTest();
      result->Success();
    } else if (method == "sendDtmf") {
      SendDtmf(StringArg(ArgsMap(call), "value"), std::move(result));
    } else if (method == "completeAttendedTransfer") {
      CompleteAttendedTransfer(ArgsMap(call), std::move(result));
    } else if (method == "mergeCalls") {
      MergeCalls(ArgsMap(call), std::move(result));
    } else if (method == "sendMessage") {
      result->Error("LINPHONE_UNSUPPORTED",
                    "Windows SIP messaging is not implemented yet.");
    } else if (method == "setPresenceTargets") {
      StartPresenceSubscriptions(
          StringListArg(ArgsMap(call), "extensions"), std::move(result),
          false, "", IntArg(ArgsMap(call), "generation"), {});
    } else if (method == "enqueuePresenceTargets") {
      StartPresenceSubscriptions({}, std::move(result), false, "",
          IntArg(ArgsMap(call), "generation"),
          StringListArg(ArgsMap(call), "additions"), false);
    } else if (method == "startPresenceSubscriptions") {
      StartPresenceSubscriptions(
          StringListArg(ArgsMap(call), "extensions"), std::move(result),
          BoolArg(ArgsMap(call), "diagnostic"),
          StringArg(ArgsMap(call), "subscriptionId"),
          IntArg(ArgsMap(call), "generation"),
          StringListArg(ArgsMap(call), "additions"), true,
          StringArg(ArgsMap(call), "accountId"));
    } else if (method == "stopPresenceSubscriptions") {
      StopPresenceSubscriptions(BoolArg(ArgsMap(call), "diagnostic") ? 2 : 1,
                                StringArg(ArgsMap(call), "accountId"));
      result->Success();
    } else if (method == "dispose") {
      Dispose();
      result->Success();
    } else {
      result->NotImplemented();
    }
  }

  bool EnsureReady(MethodResult* result) {
    TraceNative("EnsureReady enter");
    if (!api_.Load()) {
      result->Error("LINPHONE_NOT_LINKED",
                    api_.load_failure().empty()
                        ? "The Windows calling engine (liblinphone.dll) "
                          "could not be loaded."
                        : api_.load_failure());
      return false;
    }
    if (core_ == nullptr) {
      TraceNative("EnsureReady factory get begin");
      LinphoneFactory* factory = api_.linphone_factory_get();
      TraceNative(factory != nullptr ? "EnsureReady factory get complete"
                                     : "EnsureReady factory is null");
      if (factory == nullptr) {
        result->Error("LINPHONE_ERROR", "Unable to obtain Linphone factory.");
        return false;
      }
      const std::string resources_directory = ExecutableDirectoryUtf8();
      if (resources_directory.empty()) {
        result->Error("LINPHONE_ERROR",
                      "Unable to locate Linphone runtime resources.");
        return false;
      }
      TraceNative("EnsureReady set resources directory begin");
      api_.linphone_factory_set_top_resources_dir(
          factory, resources_directory.c_str());
      TraceNative("EnsureReady set resources directory complete");
      TraceNative("EnsureReady create core begin");
      core_ = api_.linphone_factory_create_core_3(factory, nullptr, nullptr,
                                                  nullptr);
      TraceNative(core_ != nullptr ? "EnsureReady create core complete"
                                   : "EnsureReady create core returned null");
      if (core_ == nullptr) {
        result->Error("LINPHONE_ERROR", "Unable to create Linphone core.");
        return false;
      }
      sip_instance_id_ = StableSipInstanceUuid();
      if (!sip_instance_id_.empty() &&
          api_.linphone_core_get_config != nullptr &&
          api_.linphone_config_set_string != nullptr) {
        void* config = api_.linphone_core_get_config(core_);
        if (config != nullptr) {
          api_.linphone_config_set_string(config, "misc", "uuid",
                                          sip_instance_id_.c_str());
          TraceNative("EnsureReady stable SIP instance configured");
        }
      }
      if (api_.linphone_core_set_user_agent != nullptr) {
        api_.linphone_core_set_user_agent(core_, "VoIPCloud-Windows",
                                          kVoipCloudVersion);
        TraceNative("EnsureReady desktop user agent configured");
      }
      // The SDK declines unanswered calls after 30 s by default; queue calls
      // must keep ringing until the server stops them.
      if (api_.linphone_core_set_inc_timeout != nullptr) {
        api_.linphone_core_set_inc_timeout(core_, 120);
      }
      if (api_.linphone_core_set_root_ca != nullptr) {
        const std::string root_ca_path =
            resources_directory + "\\share\\linphone\\rootca.pem";
        TraceNative("EnsureReady set root CA begin");
        api_.linphone_core_set_root_ca(core_, root_ca_path.c_str());
        TraceNative("EnsureReady set root CA complete");
      }
      if (api_.linphone_core_set_ring != nullptr) {
        const std::string ringtone_path = resources_directory +
            "\\share\\sounds\\linphone\\rings\\oldphone-mono.wav";
        const DWORD ringtone_attributes = GetFileAttributesA(ringtone_path.c_str());
        if (ringtone_attributes != INVALID_FILE_ATTRIBUTES &&
            (ringtone_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
          ringtone_source_path_ = ringtone_path;
          api_.linphone_core_set_ring(core_, ringtone_path.c_str());
          TraceNative("EnsureReady packaged desktop ringtone configured");
        } else {
          TraceNative("EnsureReady packaged desktop ringtone is unavailable");
        }
      }
      if (api_.linphone_core_set_ringback != nullptr) {
        const auto silent = CreateCallEndTone(0, false, true);
        const auto audible = CreateCallEndTone(100, false, true);
        if (silent.empty() || audible.empty() || !LocalPlayerAvailable()) {
          if (!silent.empty()) DeleteFileW(silent.c_str());
          if (!audible.empty()) DeleteFileW(audible.c_str());
          api_.linphone_core_unref(core_);
          core_ = nullptr;
          result->Error("AUDIO_VOLUME", "Unable to prepare controlled outgoing ringback.");
          return false;
        }
        tone_files_.push_back(silent);
        tone_files_.push_back(audible);
        ringback_source_path_ = WideToUtf8(audible);
        // Suppress the SDK's independent ringer; our local player owns gain.
        const auto silent_path = WideToUtf8(silent);
        api_.linphone_core_set_ringback(core_, silent_path.c_str());
      }
      if (api_.linphone_core_set_ring_during_incoming_early_media != nullptr) {
        api_.linphone_core_set_ring_during_incoming_early_media(core_, 1);
      }
      // Prepare the quiet named tone before loading any persisted registrations.
      if (!ApplyWaitingToneVolume(LoadRegistryLevel(kWaitingVolumeRegistryValue))) {
        api_.linphone_core_unref(core_);
        core_ = nullptr;
        result->Error("AUDIO_VOLUME", "Unable to prepare safe call-waiting audio.");
        return false;
      }
      active_impl_ = this;
      if (api_.linphone_factory_create_core_cbs != nullptr &&
          api_.linphone_core_cbs_set_registration_state_changed != nullptr &&
          api_.linphone_core_cbs_set_call_state_changed != nullptr &&
          api_.linphone_core_add_callbacks != nullptr) {
        TraceNative("EnsureReady create callbacks begin");
        callbacks_ = api_.linphone_factory_create_core_cbs(factory);
        TraceNative(callbacks_ != nullptr
                        ? "EnsureReady create callbacks complete"
                        : "EnsureReady create callbacks returned null");
        if (callbacks_ == nullptr) {
          result->Error("LINPHONE_ERROR", "Unable to create Linphone callbacks.");
          return false;
        }
        api_.linphone_core_cbs_set_registration_state_changed(
            callbacks_, &Impl::OnRegistrationChanged);
        api_.linphone_core_cbs_set_call_state_changed(callbacks_,
                                                      &Impl::OnCallChanged);
        if (api_.linphone_core_cbs_set_notify_received != nullptr) {
          api_.linphone_core_cbs_set_notify_received(callbacks_,
                                                      &Impl::OnNotifyReceived);
        }
        if (api_.linphone_core_cbs_set_subscription_state_changed != nullptr) {
          api_.linphone_core_cbs_set_subscription_state_changed(
              callbacks_, &Impl::OnSubscriptionStateChanged);
        }
        TraceNative("EnsureReady add callbacks begin");
        api_.linphone_core_add_callbacks(core_, callbacks_);
        TraceNative("EnsureReady add callbacks complete");
      }
      TraceNative("EnsureReady core start begin");
      if (api_.linphone_core_start(core_) != 0) {
        result->Error("LINPHONE_ERROR", "Unable to start Linphone core.");
        return false;
      }
      TraceNative("EnsureReady core start complete");
      RestorePreferredAudioDevices();
      StartIterateLoop();
      TraceNative("EnsureReady iterate scheduling started");
      owner_->EnqueueEvent(
          "registration",
          EncodableMap{{EncodableValue("status"),
                        EncodableValue(std::string("unregistered"))},
                       {EncodableValue("message"), EncodableValue()}});
    }
    TraceNative("EnsureReady complete");
    return true;
  }

  void Initialize(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    result->Success();
  }

  void ConfigureAccount(const EncodableMap& args,
                        std::unique_ptr<MethodResult> result) {
    TraceNative("ConfigureAccount enter");
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }

    const bool secondary = StringArg(args, "accountSlot") == "secondary";
    const std::string domain = StringArg(args, "domain");
    (secondary ? secondary_domain_ : sip_domain_) = domain;
    const auto username = StringArg(args, "sipUsername");
    if (secondary) secondary_username_ = username;
    const auto auth_username_arg = StringArg(args, "authUsername");
    const auto auth_username =
        auth_username_arg.empty() ? username : auth_username_arg;
    const auto password = StringArg(args, "password");
    const auto ha1 = StringArg(args, "ha1");
    const auto algorithm = StringArg(args, "algorithm");
    const auto realm_arg = StringArg(args, "realm");
    const auto realm = realm_arg.empty() ? domain : realm_arg;
    const auto auth_domain_arg = StringArg(args, "authDomain");
    const auto auth_domain =
        auth_domain_arg.empty() ? realm : auth_domain_arg;
    const auto registrar_arg = StringArg(args, "registrar");
    const auto registrar = registrar_arg.empty() ? domain : registrar_arg;
    const auto outbound_proxy = StringArg(args, "outboundProxy");
    const auto display_name = StringArg(args, "displayName");
    const auto transport = TransportType(StringArg(args, "transport"));

    if (!secondary) StopPresenceSubscriptionsLocked();

    if (username.empty() || domain.empty() || registrar.empty()) {
      result->Error("LINPHONE_ERROR", "SIP account is missing username/domain.");
      return;
    }

    if (secondary) {
      // Replace only the second line; the primary account stays registered.
      if (secondary_account_ != nullptr &&
          api_.linphone_core_remove_account != nullptr) {
        api_.linphone_core_remove_account(core_, secondary_account_);
      }
      secondary_account_ = nullptr;
    } else {
      if (api_.linphone_core_clear_accounts != nullptr) {
        TraceNative("ConfigureAccount clear accounts begin");
        api_.linphone_core_clear_accounts(core_);
        TraceNative("ConfigureAccount clear accounts complete");
      }
      if (api_.linphone_core_clear_all_auth_info != nullptr) {
        TraceNative("ConfigureAccount clear auth begin");
        api_.linphone_core_clear_all_auth_info(core_);
        TraceNative("ConfigureAccount clear auth complete");
      }
      // Clearing removes the second line too; the app re-adds it afterwards.
      secondary_account_ = nullptr;
    }

    TraceNative("ConfigureAccount create auth begin");
    LinphoneAuthInfo* auth_info = nullptr;
    if (!algorithm.empty() &&
        api_.linphone_auth_info_new_for_algorithm != nullptr) {
      auth_info = api_.linphone_auth_info_new_for_algorithm(
          auth_username.c_str(), username.c_str(),
          password.empty() ? nullptr : password.c_str(),
          ha1.empty() ? nullptr : ha1.c_str(), realm.c_str(),
          auth_domain.c_str(), algorithm.c_str());
    } else {
      auth_info = api_.linphone_auth_info_new(
          auth_username.c_str(), username.c_str(),
          password.empty() ? nullptr : password.c_str(),
          ha1.empty() ? nullptr : ha1.c_str(), realm.c_str(),
          auth_domain.c_str());
    }
    TraceNative(auth_info != nullptr ? "ConfigureAccount create auth complete"
                                     : "ConfigureAccount create auth returned null");
    if (auth_info != nullptr && api_.linphone_core_add_auth_info != nullptr) {
      TraceNative("ConfigureAccount add auth begin");
      api_.linphone_core_add_auth_info(core_, auth_info);
      TraceNative("ConfigureAccount add auth complete");
    }

    const auto identity_uri = "sip:" + username + "@" + domain;
    TraceNative("ConfigureAccount identity address begin");
    LinphoneAddress* identity =
        api_.linphone_factory_create_address(api_.linphone_factory_get(),
                                             identity_uri.c_str());
    TraceNative(identity != nullptr
                    ? "ConfigureAccount identity address complete"
                    : "ConfigureAccount identity address returned null");
    if (identity == nullptr) {
      result->Error("LINPHONE_ERROR", "SIP identity address is invalid.");
      return;
    }
    if (!display_name.empty() && api_.linphone_address_set_display_name) {
      api_.linphone_address_set_display_name(identity, display_name.c_str());
    }
    const auto server_uri =
        NormalizeSipAddress(outbound_proxy.empty() ? registrar : outbound_proxy);
    TraceNative("ConfigureAccount server address begin");
    LinphoneAddress* server =
        api_.linphone_factory_create_address(api_.linphone_factory_get(),
                                             server_uri.c_str());
    TraceNative(server != nullptr
                    ? "ConfigureAccount server address complete"
                    : "ConfigureAccount server address returned null");
    if (server == nullptr) {
      if (api_.linphone_address_unref != nullptr) {
        api_.linphone_address_unref(identity);
      }
      result->Error("LINPHONE_ERROR", "SIP registrar address is invalid.");
      return;
    }
    if (api_.linphone_address_set_transport != nullptr) {
      api_.linphone_address_set_transport(server, transport);
    }

    TraceNative("ConfigureAccount create params begin");
    LinphoneAccountParams* params =
        api_.linphone_core_create_account_params(core_);
    TraceNative(params != nullptr ? "ConfigureAccount create params complete"
                                  : "ConfigureAccount create params returned null");
    if (params == nullptr) {
      if (api_.linphone_address_unref != nullptr) {
        api_.linphone_address_unref(identity);
        api_.linphone_address_unref(server);
      }
      result->Error("LINPHONE_ERROR", "Unable to create SIP account parameters.");
      return;
    }
    if (api_.linphone_account_params_set_identity_address != nullptr) {
      api_.linphone_account_params_set_identity_address(params, identity);
    }
    if (api_.linphone_account_params_set_server_address != nullptr) {
      api_.linphone_account_params_set_server_address(params, server);
    }
    if (api_.linphone_account_params_enable_outbound_proxy != nullptr) {
      api_.linphone_account_params_enable_outbound_proxy(
          params, outbound_proxy.empty() ? 0 : 1);
    }
    if (api_.linphone_account_params_enable_register != nullptr) {
      api_.linphone_account_params_enable_register(params, 1);
    }

    if (api_.linphone_account_params_set_contact_uri_parameters != nullptr) {
      api_.linphone_account_params_set_contact_uri_parameters(
          params, DeviceDndContactParameters(nullptr, device_dnd_enabled_).c_str());
    }
    if (secondary && api_.linphone_account_params_set_idkey != nullptr) {
      api_.linphone_account_params_set_idkey(params, "secondary");
    }
    TraceNative("ConfigureAccount create account begin");
    LinphoneAccount* created = api_.linphone_core_create_account(core_, params);
    TraceNative(created != nullptr ? "ConfigureAccount create account complete"
                                   : "ConfigureAccount create account returned null");
    if (created == nullptr) {
      result->Error("LINPHONE_ERROR", "Unable to create SIP account.");
      return;
    }
    (secondary ? secondary_account_ : account_) = created;
    TraceNative("ConfigureAccount add account begin");
    api_.linphone_core_add_account(core_, created);
    TraceNative("ConfigureAccount add account complete");
    // The primary account stays the default account.
    if (!secondary && api_.linphone_core_set_default_account != nullptr) {
      api_.linphone_core_set_default_account(core_, created);
    }
    if (api_.linphone_address_unref != nullptr) {
      api_.linphone_address_unref(identity);
      api_.linphone_address_unref(server);
    }
    if (api_.linphone_account_params_unref != nullptr) {
      api_.linphone_account_params_unref(params);
    }

    owner_->EnqueueEvent(
        "registration",
        EncodableMap{{EncodableValue("status"),
                      EncodableValue(std::string("configuring"))},
                     {EncodableValue("message"),
                      EncodableValue(std::string("SIP account configured"))},
                     {EncodableValue("accountId"),
                      EncodableValue(std::string(secondary ? "secondary"
                                                           : "primary"))}});
    result->Success();
    TraceNative("ConfigureAccount complete");
  }

  void UpdateRegistration(bool enabled, std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    if (!enabled) {
      StopPresenceSubscriptionsLocked();
    }
    bool applied = false;
    if (api_.linphone_account_get_params != nullptr &&
        api_.linphone_account_params_clone != nullptr &&
        api_.linphone_account_set_params != nullptr &&
        api_.linphone_account_params_enable_register != nullptr) {
      // Both phone lines follow the same register / unregister request.
      for (LinphoneAccount* line : {account_, secondary_account_}) {
        if (line == nullptr) continue;
        const auto* current_params = api_.linphone_account_get_params(line);
        LinphoneAccountParams* params =
            api_.linphone_account_params_clone(current_params);
        api_.linphone_account_params_enable_register(params, enabled ? 1 : 0);
        api_.linphone_account_set_params(line, params);
        if (api_.linphone_account_params_unref != nullptr) {
          api_.linphone_account_params_unref(params);
        }
        if (api_.linphone_account_refresh_register != nullptr) {
          api_.linphone_account_refresh_register(line);
        }
        applied = true;
      }
    }
    if (!applied && api_.linphone_core_refresh_registers != nullptr) {
      api_.linphone_core_refresh_registers(core_);
    }
    result->Success();
  }

  void HasActiveCall(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    result->Success(EncodableValue(core_ != nullptr && CurrentCall() != nullptr));
  }

  void SyncCurrentCall(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = CurrentCall();
    if (call == nullptr) {
      active_call_ = nullptr;
      EncodableMap payload{{EncodableValue("status"),
                            EncodableValue(std::string("none"))}};
      result->Success(EncodableValue(payload));
    } else {
      const int state = api_.linphone_call_get_state != nullptr
                            ? api_.linphone_call_get_state(call)
                            : 0;
      // Reconciliation runs frequently while a call is visible. Do not
      // enumerate Windows audio devices on the platform/UI thread for every
      // snapshot; route details are supplied by live events and route APIs.
      auto payload = BuildCallPayload(call, state, nullptr, false);
      result->Success(EncodableValue(payload));
    }
  }

  void SetNativeDnd(bool enabled, std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!SaveDeviceDndEnabled(enabled)) {
      result->Error("DND_PERSISTENCE_ERROR",
                    "Unable to persist the device DND setting.");
      return;
    }
    device_dnd_enabled_ = enabled;
    // Both phone lines register with the flag, so this device is silenced on
    // each of them.
    for (LinphoneAccount* line : {account_, secondary_account_}) {
    if (line != nullptr && api_.linphone_account_get_params != nullptr &&
        api_.linphone_account_params_clone != nullptr &&
        api_.linphone_account_set_params != nullptr &&
        api_.linphone_account_params_get_contact_uri_parameters != nullptr &&
        api_.linphone_account_params_set_contact_uri_parameters != nullptr) {
      const auto* current = api_.linphone_account_get_params(line);
      auto* params = current == nullptr ? nullptr : api_.linphone_account_params_clone(current);
      if (params == nullptr) {
        result->Error("DND_REGISTRATION_ERROR", "Unable to update call notifications.");
        return;
      }
      const auto* original = api_.linphone_account_params_get_contact_uri_parameters(params);
      const auto updated = DeviceDndContactParameters(original, enabled);
      if (original == nullptr || updated != original) {
        api_.linphone_account_params_set_contact_uri_parameters(params, updated.c_str());
        const auto status = api_.linphone_account_set_params(line, params);
        if (api_.linphone_account_params_unref != nullptr) api_.linphone_account_params_unref(params);
        if (status != 0) {
          result->Error("DND_REGISTRATION_ERROR", "Unable to update call notifications.");
          return;
        }
        if (api_.linphone_account_refresh_register != nullptr) api_.linphone_account_refresh_register(line);
      } else if (api_.linphone_account_params_unref != nullptr) {
        api_.linphone_account_params_unref(params);
      }
    }
    }
    if (enabled) {
      LinphoneCall* call = CurrentCall();
      const int state = call != nullptr && api_.linphone_call_get_state != nullptr
                            ? api_.linphone_call_get_state(call)
                            : -1;
      const bool incoming =
          call != nullptr && api_.linphone_call_get_dir != nullptr &&
          api_.linphone_call_get_dir(call) == 1;
      if (incoming && CallStatus(state) == "ringing" &&
          api_.linphone_call_decline != nullptr) {
        dnd_declined_incoming_call_ = call;
        api_.linphone_call_decline(call, kLinphoneReasonBusy);
        notified_incoming_call_ = nullptr;
        owner_->ClearIncomingCallNotification();
      }
    }
    result->Success();
  }

  void AcceptCall(const std::string& call_id,
                  std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = FindCall(call_id);
    const int state = call != nullptr && api_.linphone_call_get_state != nullptr
                          ? api_.linphone_call_get_state(call)
                          : -1;
    if (call == nullptr || (state != 1 && state != 2 && state != 17)) {
      result->Error("CALL_ENDED", "This incoming call has already ended.");
      return;
    }
    if (api_.linphone_call_accept == nullptr ||
        api_.linphone_call_accept(call) != 0) {
      result->Error("LINPHONE_ERROR", "Unable to accept incoming call.");
      return;
    }
    result->Success();
  }

  void MakeCall(const std::string& destination,
                std::unique_ptr<MethodResult> result,
                bool feature_code = false,
                const std::string& account_id = std::string()) {
    TraceNative("Outgoing call request received");
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    if (destination.empty()) {
      result->Error("LINPHONE_ERROR", "Missing call destination.");
      return;
    }
    if (feature_code && (FirstLiveCall() != nullptr ||
                         !feature_code_calls_.empty())) {
      result->Error("CALL_ACTIVE", "Feature code must wait until calls end.");
      return;
    }
    const bool use_secondary = account_id == "secondary";
    if (use_secondary && secondary_account_ == nullptr) {
      result->Error("LINPHONE_ERROR", "The second line is not set up.");
      return;
    }
    const auto uri = NormalizeDestination(
        destination, use_secondary ? secondary_domain_ : sip_domain_);
    LinphoneAddress* address =
        api_.linphone_factory_create_address(api_.linphone_factory_get(),
                                             uri.c_str());
    if (address == nullptr) {
      result->Error("LINPHONE_ERROR", "Invalid call destination.");
      return;
    }
    LinphoneCallParams* params = nullptr;
    if (api_.linphone_core_create_call_params != nullptr) {
      params = api_.linphone_core_create_call_params(core_, nullptr);
      if (params != nullptr && api_.linphone_call_params_enable_video != nullptr) {
        api_.linphone_call_params_enable_video(params, 0);
      }
      if (params != nullptr && use_secondary &&
          api_.linphone_call_params_set_account != nullptr) {
        api_.linphone_call_params_set_account(params, secondary_account_);
      }
    }
    if (use_secondary && (params == nullptr ||
                          api_.linphone_call_params_set_account == nullptr)) {
      // Without call parameters the call would leave from the primary line.
      if (api_.linphone_address_unref != nullptr) {
        api_.linphone_address_unref(address);
      }
      result->Error("LINPHONE_ERROR", "Unable to place a call on the second line.");
      return;
    }
    LinphoneCall* call = nullptr;
    pending_call_account_id_ = use_secondary ? "secondary" : "primary";
    if (feature_code) {
      feature_code_previous_muted_ = microphone_muted_;
      ApplyMicrophoneMuted(true);
      // Linphone may deliver callbacks synchronously during invite.
      pending_feature_code_dial_ = true;
    }
    if (params != nullptr &&
        api_.linphone_core_invite_address_with_params != nullptr) {
      call = api_.linphone_core_invite_address_with_params(core_, address,
                                                           params);
    }
    if (call == nullptr && api_.linphone_core_invite_address != nullptr) {
      call = api_.linphone_core_invite_address(core_, address);
    }
    pending_feature_code_dial_ = false;
    pending_call_account_id_.clear();
    if (api_.linphone_call_params_unref != nullptr && params != nullptr) {
      api_.linphone_call_params_unref(params);
    }
    if (api_.linphone_address_unref != nullptr) {
      api_.linphone_address_unref(address);
    }
    if (call == nullptr) {
      if (feature_code) ApplyMicrophoneMuted(feature_code_previous_muted_);
      result->Error("LINPHONE_ERROR", "Unable to start call.");
      return;
    }
    call_account_ids_[call] = use_secondary ? "secondary" : "primary";
    if (feature_code) {
      TrackFeatureCodeCall(call);
      EmitCall(call, 3);
      TraceNative("PBX feature-code call started");
      result->Success(EncodableValue(feature_code_ids_.at(call)));
      return;
    }
    active_call_ = call;
    EmitCall(call, 3);
    TraceNative("Outgoing call accepted by Linphone id=" + PointerId(call));
    result->Success();
  }

  void WithCall(const std::string& call_id,
                int (*LinphoneApi::*operation)(LinphoneCall*),
                std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = FindCall(call_id);
    auto function = api_.*operation;
    if (call == nullptr) {
      result->Error("CALL_ENDED", "The selected call is no longer available.");
      return;
    }
    if (function == nullptr || function(call) != 0) {
      result->Error("LINPHONE_ERROR", "Unable to update the selected call.");
      return;
    }
    result->Success();
  }

  void DeclineCall(const std::string& call_id,
                   std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = FindCall(call_id);
    if (call == nullptr) {
      result->Error("CALL_ENDED", "This incoming call has already ended.");
      return;
    }
    if (api_.linphone_call_decline == nullptr ||
        api_.linphone_call_decline(call, kLinphoneReasonBusy) != 0) {
      result->Error("LINPHONE_ERROR", "Unable to decline incoming call.");
      return;
    }
    result->Success();
  }

  void SetMuted(bool enabled, std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    if (!ApplyMicrophoneMuted(enabled)) {
      result->Error("LINPHONE_ERROR",
                    "Microphone mute control is unavailable.");
      return;
    }
    result->Success();
  }

  void GetSipInstanceId(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    result->Success(sip_instance_id_.empty()
                        ? EncodableValue()
                        : EncodableValue(sip_instance_id_));
  }

  void CompleteAttendedTransfer(const EncodableMap& args,
                                std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    if (api_.linphone_call_transfer_to_another == nullptr) {
      result->Error("LINPHONE_UNSUPPORTED",
                    "This Linphone runtime does not support attended transfer.");
      return;
    }
    LinphoneCall* original = FindCall(StringArg(args, "originalCallId"));
    LinphoneCall* consultation =
        FindCall(StringArg(args, "consultationCallId"));
    if (original == nullptr || consultation == nullptr ||
        original == consultation) {
      result->Error("CALL_ENDED",
                    "Two established calls are required for attended transfer.");
      return;
    }
    if (api_.linphone_call_transfer_to_another(original, consultation) != 0) {
      result->Error("LINPHONE_ERROR", "Attended call transfer failed.");
      return;
    }
    TraceNative("Attended transfer requested");
    result->Success();
  }

  void MergeCalls(const EncodableMap& args,
                  std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    if (api_.linphone_core_add_to_conference == nullptr) {
      result->Error("LINPHONE_UNSUPPORTED",
                    "This Linphone runtime does not support local conferences.");
      return;
    }
    LinphoneCall* active = FindCall(StringArg(args, "activeCallId"));
    LinphoneCall* held = FindCall(StringArg(args, "heldCallId"));
    if (active == nullptr || held == nullptr || active == held) {
      result->Error("CALL_ENDED",
                    "Two established calls are required to merge.");
      return;
    }
    if (api_.linphone_core_add_to_conference(core_, active) != 0) {
      result->Error("LINPHONE_ERROR", "Unable to create the conference.");
      return;
    }
    if (api_.linphone_core_add_to_conference(core_, held) != 0) {
      if (api_.linphone_core_remove_from_conference != nullptr) {
        api_.linphone_core_remove_from_conference(core_, active);
      }
      result->Error("LINPHONE_ERROR",
                    "Unable to add the held call to the conference.");
      return;
    }
    TraceNative("Calls merged into local conference");
    result->Success();
  }

  bool ApplyMicrophoneMuted(bool muted) {
      if (core_ == nullptr) {
        return false;
      }
    if (api_.linphone_core_set_mic_enabled != nullptr) {
      api_.linphone_core_set_mic_enabled(core_, muted ? 0 : 1);
    } else if (api_.linphone_core_enable_mic != nullptr) {
      api_.linphone_core_enable_mic(core_, muted ? 0 : 1);
    } else {
      return false;
    }
    microphone_muted_ = muted;
    return true;
  }

  static std::string AudioRouteForDevice(const std::string& device) {
    std::string normalized = device;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char value) {
                     return static_cast<char>(std::tolower(value));
                   });
    if (normalized.find("bluetooth") != std::string::npos ||
        normalized.find("airpods") != std::string::npos) {
      return "bluetooth";
    }
    if (normalized.find("headphone") != std::string::npos ||
        normalized.find("headset") != std::string::npos ||
        normalized.find("usb") != std::string::npos) {
      return "wired";
    }
    if (normalized.find("speaker") != std::string::npos) {
      return "speaker";
    }
    return "streaming";
  }

  static std::string AudioRouteForType(int type,
                                       const std::string& fallback_name) {
    switch (type) {
      case 2:  // Earpiece
      case 6:  // Telephony
        return "earpiece";
      case 3:  // Speaker
        return "speaker";
      case 4:   // Bluetooth
      case 5:   // Bluetooth A2DP
      case 11:  // Hearing aid
        return "bluetooth";
      case 8:   // Generic USB
      case 9:   // Headset
      case 10:  // Headphones
        return "wired";
      default:
        return AudioRouteForDevice(fallback_name);
    }
  }

  struct AudioEndpoint {
    LinphoneAudioDevice* device = nullptr;
    std::string native_id;
    std::string id;
    std::string label;
    std::string route;
    int capabilities = 0;
    bool can_record = false;
    bool can_play = false;
    bool selected_input = false;
    bool selected_output = false;
  };

  std::vector<AudioEndpoint> ModernAudioEndpoints() const {
    std::vector<AudioEndpoint> endpoints;
    if (core_ == nullptr ||
        api_.linphone_core_get_extended_audio_devices == nullptr ||
        api_.linphone_audio_device_get_id == nullptr ||
        api_.linphone_audio_device_get_device_name == nullptr ||
        api_.linphone_audio_device_get_capabilities == nullptr) {
      return endpoints;
    }
    const LinphoneAudioDevice* active_output = SelectedAudioDevice(false);
    const LinphoneAudioDevice* active_input = SelectedAudioDevice(true);
    BctbxList* devices =
        api_.linphone_core_get_extended_audio_devices(core_);
    for (auto* item = devices; item != nullptr; item = item->next) {
      auto* device = static_cast<LinphoneAudioDevice*>(item->data);
      if (device == nullptr) {
        continue;
      }
      const int capabilities =
          api_.linphone_audio_device_get_capabilities(device);
      constexpr int kCanRecord = 1 << 0;
      constexpr int kCanPlay = 1 << 1;
      const bool can_record = (capabilities & kCanRecord) != 0;
      const bool can_play = (capabilities & kCanPlay) != 0;
      if (!can_record && !can_play) {
        continue;
      }
      const char* raw_id = api_.linphone_audio_device_get_id(device);
      const char* raw_name =
          api_.linphone_audio_device_get_device_name(device);
      const std::string native_id = raw_id == nullptr ? "" : raw_id;
      std::string id = NativeTextToUtf8(raw_id);
      std::string label = NativeTextToUtf8(raw_name);
      if (id.empty()) {
        id = label;
      }
      if (id.empty()) {
        continue;
      }
      const int type = api_.linphone_audio_device_get_type == nullptr
                           ? 0
                           : api_.linphone_audio_device_get_type(device);
      endpoints.push_back(AudioEndpoint{
          device,
          native_id.empty() ? id : native_id,
          id,
          label.empty() ? id : label,
          AudioRouteForType(type, label),
          capabilities,
          can_record,
          can_play,
          SameAudioDevice(active_input, device),
          SameAudioDevice(active_output, device),
      });
    }
    if (devices != nullptr && api_.bctbx_list_free != nullptr) {
      api_.bctbx_list_free(devices);
    }
    return endpoints;
  }

  std::vector<std::string> AudioDevices() const {
    std::vector<std::string> devices;
    if (core_ == nullptr || api_.linphone_core_get_sound_devices == nullptr) {
      return devices;
    }
    const char* const* values = api_.linphone_core_get_sound_devices(core_);
    if (values == nullptr) {
      return devices;
    }
    for (size_t index = 0; index < 64 && values[index] != nullptr; ++index) {
      const std::string device(values[index]);
      if (!device.empty() &&
          std::find(devices.begin(), devices.end(), device) == devices.end()) {
        devices.push_back(device);
      }
    }
    return devices;
  }

  flutter::EncodableList AudioEndpointPayload() const {
    flutter::EncodableList payload;
    const auto modern = ModernAudioEndpoints();
    if (!modern.empty()) {
      for (const auto& endpoint : modern) {
        if (endpoint.can_play) {
          payload.emplace_back(EncodableMap{
              {EncodableValue("id"),
               EncodableValue("windows:output:" + endpoint.id)},
              {EncodableValue("direction"), EncodableValue("output")},
              {EncodableValue("route"), EncodableValue(endpoint.route)},
              {EncodableValue("label"), EncodableValue(endpoint.label)},
              {EncodableValue("available"), EncodableValue(true)},
              {EncodableValue("selected"),
               EncodableValue(endpoint.selected_output)},
          });
        }
        if (endpoint.can_record) {
          payload.emplace_back(EncodableMap{
              {EncodableValue("id"),
               EncodableValue("windows:input:" + endpoint.id)},
              {EncodableValue("direction"), EncodableValue("input")},
              {EncodableValue("route"), EncodableValue(endpoint.route)},
              {EncodableValue("label"), EncodableValue(endpoint.label)},
              {EncodableValue("available"), EncodableValue(true)},
              {EncodableValue("selected"),
               EncodableValue(endpoint.selected_input)},
          });
        }
      }
      return payload;
    }
    const char* active_value =
        api_.linphone_core_get_playback_device == nullptr
            ? nullptr
            : api_.linphone_core_get_playback_device(core_);
    const std::string active = active_value == nullptr ? "" : active_value;
    for (const auto& device : AudioDevices()) {
      const std::string codec_device = NativeTextToUtf8(device.c_str());
      if (codec_device.empty()) continue;
      payload.emplace_back(EncodableMap{
          {EncodableValue("id"), EncodableValue("windows:" + codec_device)},
          {EncodableValue("route"), EncodableValue(AudioRouteForDevice(device))},
          {EncodableValue("label"), EncodableValue(codec_device)},
          {EncodableValue("available"), EncodableValue(true)},
          {EncodableValue("selected"), EncodableValue(device == active)},
      });
    }
    return payload;
  }

  std::string CurrentAudioRoute() const {
    for (const auto& endpoint : ModernAudioEndpoints()) {
      if (endpoint.selected_output) {
        return endpoint.route;
      }
    }
    const char* active = api_.linphone_core_get_playback_device == nullptr
                             ? nullptr
                             : api_.linphone_core_get_playback_device(core_);
    return AudioRouteForDevice(active == nullptr ? "" : active);
  }

  void GetAudioRoutes(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    auto endpoints = AudioEndpointPayload();
    TraceNative("Audio routes enumerated count=" +
                std::to_string(endpoints.size()));
    result->Success(EncodableValue(endpoints));
  }

  void GetCallQuality(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = CurrentCall();
    if (call == nullptr) {
      result->Error("CALL_ENDED", "There is no active call.");
      return;
    }
    EncodableMap quality{
        {EncodableValue("callId"), EncodableValue(PointerId(call))},
        {EncodableValue("audioRoute"), EncodableValue(CurrentAudioRoute())},
    };
    if (api_.linphone_call_get_current_quality != nullptr) {
      quality.emplace(EncodableValue("currentQuality"),
                      EncodableValue(static_cast<double>(
                          api_.linphone_call_get_current_quality(call))));
    }
    if (api_.linphone_call_get_average_quality != nullptr) {
      quality.emplace(EncodableValue("averageQuality"),
                      EncodableValue(static_cast<double>(
                          api_.linphone_call_get_average_quality(call))));
    }
    if (api_.linphone_call_get_duration != nullptr) {
      quality.emplace(EncodableValue("durationSeconds"),
                      EncodableValue(api_.linphone_call_get_duration(call)));
    }
    const LinphoneAddress* remote =
        api_.linphone_call_get_remote_address == nullptr
            ? nullptr
            : api_.linphone_call_get_remote_address(call);
    if (remote != nullptr &&
        api_.linphone_address_as_string_uri_only != nullptr) {
      quality.emplace(
          EncodableValue("remoteUri"),
          EncodableValue(api_.CopyString(
              api_.linphone_address_as_string_uri_only(remote))));
    }
    LinphoneCallStats* stats =
        api_.linphone_call_get_audio_stats == nullptr
            ? nullptr
            : api_.linphone_call_get_audio_stats(call);
    if (stats != nullptr) {
      if (api_.linphone_call_stats_get_round_trip_delay != nullptr) {
        quality.emplace(
            EncodableValue("roundTripMs"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_round_trip_delay(stats) * 1000)));
      }
      if (api_.linphone_call_stats_get_jitter_buffer_size_ms != nullptr) {
        quality.emplace(
            EncodableValue("jitterBufferMs"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_jitter_buffer_size_ms(stats))));
      }
      if (api_.linphone_call_stats_get_receiver_loss_rate != nullptr) {
        quality.emplace(
            EncodableValue("receiverLossPercent"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_receiver_loss_rate(stats))));
      }
      if (api_.linphone_call_stats_get_sender_loss_rate != nullptr) {
        quality.emplace(
            EncodableValue("senderLossPercent"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_sender_loss_rate(stats))));
      }
      if (api_.linphone_call_stats_get_local_loss_rate != nullptr) {
        quality.emplace(
            EncodableValue("localLossPercent"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_local_loss_rate(stats))));
      }
      if (api_.linphone_call_stats_get_download_bandwidth != nullptr) {
        quality.emplace(
            EncodableValue("downloadKbps"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_download_bandwidth(stats))));
      }
      if (api_.linphone_call_stats_get_upload_bandwidth != nullptr) {
        quality.emplace(
            EncodableValue("uploadKbps"),
            EncodableValue(static_cast<double>(
                api_.linphone_call_stats_get_upload_bandwidth(stats))));
      }
      if (api_.linphone_call_stats_unref != nullptr) {
        api_.linphone_call_stats_unref(stats);
      }
    }
    TraceNative("Call quality snapshot id=" + PointerId(call) +
                " fields=" + std::to_string(quality.size()));
    result->Success(EncodableValue(quality));
  }

  void SetAudioRoute(const std::string& route,
                     const std::string& endpoint_id,
                     std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    const auto modern = ModernAudioEndpoints();
    if (!modern.empty()) {
      std::string requested = endpoint_id;
      constexpr char kPrefix[] = "windows:output:";
      if (requested.rfind(kPrefix, 0) == 0) {
        requested.erase(0, sizeof(kPrefix) - 1);
      }
      auto selected = std::find_if(
          modern.begin(), modern.end(),
          [&requested](const AudioEndpoint& endpoint) {
            return endpoint.can_play && !requested.empty() &&
                   endpoint.id == requested;
          });
      if (selected == modern.end() && requested.empty()) {
        selected = std::find_if(
            modern.begin(), modern.end(),
            [&route](const AudioEndpoint& endpoint) {
              return endpoint.can_play && endpoint.route == route;
            });
      }
      if (selected == modern.end()) {
        result->Error("AUDIO_ROUTE",
                      "The selected Windows audio device is unavailable.");
        return;
      }
      LinphoneCall* call = CurrentCall();
      if (api_.linphone_core_set_default_output_audio_device == nullptr ||
          api_.linphone_core_get_default_output_audio_device == nullptr ||
          (call && api_.linphone_core_set_output_audio_device == nullptr)) {
        result->Error("AUDIO_ROUTE", "The calling SDK cannot set a default output device.");
        return;
      }
      const bool applied = ApplyAudioDevicePreference(call != nullptr,
          [&] { api_.linphone_core_set_default_output_audio_device(core_, selected->device); },
          [&] { api_.linphone_core_set_output_audio_device(core_, selected->device); },
          [&] { return SameAudioDevice(api_.linphone_core_get_default_output_audio_device(core_), selected->device); },
          [&] { return SameAudioDevice(SelectedAudioDevice(false), selected->device); });
      if (!applied) {
        result->Error("AUDIO_ROUTE", "The calling SDK did not confirm the selected output device.");
        return;
      }
      if (api_.linphone_core_set_ringer_device != nullptr) {
        api_.linphone_core_set_ringer_device(core_,
                                              selected->native_id.c_str());
      }
      TraceNative("Audio route selected route=" + selected->route);
      StopLocalPlayer(ringback_player_);
      next_ringback_cycle_ = 0;
      StopLocalPlayer(waiting_preview_player_);
      if (!SaveRegistryString(kAudioOutputRegistryValue, selected->id)) {
        result->Error("AUDIO_ROUTE", "The output changed, but Windows could not save the preference.");
        return;
      }
      result->Success(EncodableValue(selected->route));
      return;
    }
    const auto devices = AudioDevices();
    std::string requested = endpoint_id;
    constexpr char kPrefix[] = "windows:";
    if (requested.rfind(kPrefix, 0) == 0) {
      requested.erase(0, sizeof(kPrefix) - 1);
    }
    auto selected = std::find_if(
        devices.begin(), devices.end(), [&requested](const std::string& device) {
          return device == requested ||
                 NativeTextToUtf8(device.c_str()) == requested;
        });
    if (selected == devices.end() && requested.empty()) {
      selected = std::find_if(devices.begin(), devices.end(),
                              [&route](const std::string& device) {
                                return AudioRouteForDevice(device) == route;
                              });
    }
    if (selected == devices.end() ||
        api_.linphone_core_set_playback_device == nullptr) {
      result->Error("AUDIO_ROUTE",
                    "The selected Windows audio device is unavailable.");
      return;
    }
    if (api_.linphone_core_set_playback_device(core_, selected->c_str()) != 0) {
      result->Error("AUDIO_ROUTE",
                    "Windows could not activate the selected audio device.");
      return;
    }
    if (api_.linphone_core_set_ringer_device != nullptr) {
      api_.linphone_core_set_ringer_device(core_, selected->c_str());
    }
    SaveRegistryString(kAudioOutputRegistryValue, *selected);
    result->Success(EncodableValue(AudioRouteForDevice(*selected)));
  }

  void SetAudioInputDevice(const std::string& endpoint_id,
                           std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    const auto modern = ModernAudioEndpoints();
    if (!modern.empty()) {
      std::string requested = endpoint_id;
      constexpr char kPrefix[] = "windows:input:";
      if (requested.rfind(kPrefix, 0) == 0) {
        requested.erase(0, sizeof(kPrefix) - 1);
      }
      const auto selected = std::find_if(
          modern.begin(), modern.end(),
          [&requested](const AudioEndpoint& endpoint) {
            return endpoint.can_record && endpoint.id == requested;
          });
      if (selected == modern.end()) {
        result->Error("AUDIO_INPUT",
                      "The selected Windows microphone is unavailable.");
        return;
      }
      LinphoneCall* call = CurrentCall();
      if (api_.linphone_core_set_default_input_audio_device == nullptr ||
          api_.linphone_core_get_default_input_audio_device == nullptr ||
          (call && api_.linphone_core_set_input_audio_device == nullptr)) {
        result->Error("AUDIO_INPUT", "The calling SDK cannot set a default microphone.");
        return;
      }
      const bool applied = ApplyAudioDevicePreference(call != nullptr,
          [&] { api_.linphone_core_set_default_input_audio_device(core_, selected->device); },
          [&] { api_.linphone_core_set_input_audio_device(core_, selected->device); },
          [&] { return SameAudioDevice(api_.linphone_core_get_default_input_audio_device(core_), selected->device); },
          [&] { return SameAudioDevice(SelectedAudioDevice(true), selected->device); });
      if (!applied) {
        result->Error("AUDIO_INPUT", "The calling SDK did not confirm the selected microphone.");
        return;
      }
      TraceNative("Audio input selected");
      if (!SaveRegistryString(kAudioInputRegistryValue, selected->id)) {
        result->Error("AUDIO_INPUT", "The microphone changed, but Windows could not save the preference.");
        return;
      }
      result->Success(EncodableValue("windows:input:" + selected->id));
      return;
    }

    std::string requested = endpoint_id;
    constexpr char kPrefix[] = "windows:input:";
    if (requested.rfind(kPrefix, 0) == 0) {
      requested.erase(0, sizeof(kPrefix) - 1);
    }
    if (requested.empty() || api_.linphone_core_set_capture_device == nullptr ||
        api_.linphone_core_set_capture_device(core_, requested.c_str()) != 0) {
      result->Error("AUDIO_INPUT",
                    "Windows could not activate the selected microphone.");
      return;
    }
    SaveRegistryString(kAudioInputRegistryValue, requested);
    result->Success(EncodableValue(endpoint_id));
  }

  void ApplyAudioVolume(const std::string& kind, int level) {
    const int clamped = std::clamp(level, 0, 100);
    if (kind == "microphone" && api_.linphone_core_set_mic_gain_db != nullptr) {
      api_.linphone_core_set_mic_gain_db(core_, VolumePercentToGainDb(clamped));
    } else if (kind == "callAudio") {
      call_audio_level_ = clamped;
      applied_media_level_ = -1;
      if (api_.linphone_core_set_playback_gain_db != nullptr) {
        api_.linphone_core_set_playback_gain_db(
            core_, VolumePercentToGainDb(clamped));
      }
      ApplyCallEndToneVolume(clamped);
    } else if (kind == "ringtone") {
      ApplyRingtoneVolume(clamped);
    } else if (kind == "ringback") {
      ApplyRingbackVolume(clamped);
    } else if (kind == "callWaiting") {
      ApplyWaitingToneVolume(clamped);
    }
  }

  bool ApplyRingtoneVolume(int level) {
    if (core_ == nullptr || api_.linphone_core_set_ring == nullptr ||
        ringtone_source_path_.empty()) return false;
    if (level == 100) {
      api_.linphone_core_set_ring(core_, ringtone_source_path_.c_str());
      return true;
    }
    const std::wstring scaled = ScaledSound(ringtone_source_path_, level,
                                           L"ringtone");
    if (scaled.empty()) {
      TraceNative("Unable to prepare volume-adjusted ringtone");
      return false;
    }
    const std::string path = WideToUtf8(scaled);
    api_.linphone_core_set_ring(core_, path.c_str());
    tone_files_.push_back(scaled);
    return true;
  }

  bool ApplyRingbackVolume(int level) {
    if (!core_ || !LocalPlayerAvailable() || ringback_source_path_.empty()) return false;
    ringback_level_ = std::clamp(level, 0, 100);
    if (ringback_player_)
      api_.linphone_player_set_volume_gain(ringback_player_, ringback_level_ / 100.0f);
    ReconcileRingback();
    return true;
  }

  bool LocalPlayerAvailable() const {
    return api_.linphone_core_create_local_player && api_.linphone_player_open &&
        api_.linphone_player_start && api_.linphone_player_seek &&
        api_.linphone_player_close && api_.linphone_player_unref &&
        api_.linphone_player_set_volume_gain;
  }

  void StopLocalPlayer(LinphonePlayer*& player) {
    if (!player) return;
    api_.linphone_player_close(player);
    api_.linphone_player_unref(player);
    player = nullptr;
  }

  bool SameAudioDevice(const LinphoneAudioDevice* a, const LinphoneAudioDevice* b) const {
    if (!a || !b) return false;
    if (a == b) return true;
    if (!api_.linphone_audio_device_get_id) return false;
    const char* a_id = api_.linphone_audio_device_get_id(a);
    const char* b_id = api_.linphone_audio_device_get_id(b);
    return a_id && b_id && std::strcmp(a_id, b_id) == 0;
  }

  const LinphoneAudioDevice* SelectedAudioDevice(bool input) const {
    const auto* call = CurrentCall();
    if (call != nullptr) {
      const auto getter = input ? api_.linphone_call_get_input_audio_device
                                : api_.linphone_call_get_output_audio_device;
      if (getter) return getter(call);
    }
    const auto getter = input ? api_.linphone_core_get_default_input_audio_device
                              : api_.linphone_core_get_default_output_audio_device;
    return getter && core_ ? getter(core_) : nullptr;
  }

  std::string SelectedPlaybackCard() const {
    const auto* device = SelectedAudioDevice(false);
    const char* id = device && api_.linphone_audio_device_get_id
        ? api_.linphone_audio_device_get_id(device) : nullptr;
    if (id && *id) return id;
    const char* legacy = api_.linphone_core_get_playback_device
        ? api_.linphone_core_get_playback_device(core_) : nullptr;
    return legacy ? legacy : "";
  }

  LinphonePlayer* StartLocalPlayer(const std::string& path, int level) {
    if (!LocalPlayerAvailable()) return nullptr;
    const auto card = SelectedPlaybackCard();
    auto* player = api_.linphone_core_create_local_player(core_, card.empty() ? nullptr : card.c_str(), nullptr, nullptr);
    if (!player) return nullptr;
    if (api_.linphone_player_open(player, path.c_str()) != 0) {
      StopLocalPlayer(player);
      return nullptr;
    }
    // Open creates the playback graph; apply gain before the first sample.
    api_.linphone_player_set_volume_gain(player, std::clamp(level, 0, 100) / 100.0f);
    if (api_.linphone_player_start(player) != 0) StopLocalPlayer(player);
    return player;
  }

  void ReconcileRingback() {
    bool local = false, early_media = false, conversation = false;
    for (const auto& item : live_calls_) {
      if (feature_code_calls_.count(item.second)) continue;
      const int state = api_.linphone_call_get_state(item.second);
      local = local || state == 5;
      if (state == 6) {
        // Early media with no audio arriving (the server sent 183 but no
        // ringback tone) must not silence the caller: fall back to local.
        bool audio_flowing = false;
        if (api_.linphone_call_get_audio_stats &&
            api_.linphone_call_stats_get_download_bandwidth) {
          auto* stats = api_.linphone_call_get_audio_stats(item.second);
          if (stats) {
            audio_flowing =
                api_.linphone_call_stats_get_download_bandwidth(stats) > 1.0f;
            if (api_.linphone_call_stats_unref) api_.linphone_call_stats_unref(stats);
          }
        }
        early_media = early_media || audio_flowing;
        local = local || !audio_flowing;
      }
      conversation = conversation || state == 7 || state == 8;
    }
    // Log only changes so the trace shows why a caller heard (or missed) ringback.
    const std::string decision = "ringback local=" + std::to_string(local) +
        " network_audio=" + std::to_string(early_media) +
        " conversation=" + std::to_string(conversation) +
        " calls=" + std::to_string(live_calls_.size());
    if (decision != last_ringback_decision_) {
      last_ringback_decision_ = decision;
      TraceNative(decision + " card=" + SelectedPlaybackCard());
    }
    const auto now = GetTickCount64();
    if (!live_calls_.empty() || now >= preview_ends_at_)
      StopLocalPlayer(waiting_preview_player_);
    // Network early media replaces local ringback; never play both.
    if (!local || early_media || conversation) {
      StopLocalPlayer(ringback_player_);
      next_ringback_cycle_ = 0;
    } else {
      const std::string card = SelectedPlaybackCard();
      if (ringback_card_ != card) {
        StopLocalPlayer(ringback_player_);
        ringback_card_ = card;
        next_ringback_cycle_ = 0;
      }
      if (!ringback_player_ && now >= next_ringback_cycle_) {
        ringback_player_ = StartLocalPlayer(ringback_source_path_, ringback_level_);
        next_ringback_cycle_ = now + 6000;
        if (!ringback_player_) TraceNative("Controlled local ringback playback failed");
      } else if (ringback_player_ && now >= next_ringback_cycle_) {
        if (api_.linphone_player_seek(ringback_player_, 0) != 0 ||
            api_.linphone_player_start(ringback_player_) != 0)
          StopLocalPlayer(ringback_player_);
        next_ringback_cycle_ = now + 6000;
      }
    }
    // Software playback gain controls network early media; the speaker-volume
    // API would change the Windows mixer. Do not attenuate another live call.
    const int gain_level = early_media && !conversation ? ringback_level_ : call_audio_level_;
    if (gain_level != applied_media_level_ && api_.linphone_core_set_playback_gain_db) {
      api_.linphone_core_set_playback_gain_db(core_, VolumePercentToGainDb(gain_level));
      applied_media_level_ = gain_level;
    }
  }

  void PreviewWaitingAlert(int level, std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    if (!live_calls_.empty()) {
      result->Error("AUDIO_TEST_BUSY", "Finish all calls before previewing the alert.");
      return;
    }
    StopLocalPlayer(waiting_preview_player_);
    const auto file = CreateCallEndTone(100, true);
    if (file.empty()) {
      result->Error("AUDIO_TEST_FAILED", "Unable to prepare the alert preview.");
      return;
    }
    tone_files_.push_back(file);
    waiting_preview_player_ = StartLocalPlayer(WideToUtf8(file), level);
    preview_ends_at_ = GetTickCount64() + 1000;
    if (!waiting_preview_player_) {
      result->Error("AUDIO_TEST_FAILED", "Unable to play the alert preview.");
      return;
    }
    result->Success();
  }

  void ApplyCallEndToneVolume(int call_audio_level) {
    if (core_ == nullptr || api_.linphone_core_set_tone == nullptr) return;
    const std::wstring tone = CreateCallEndTone(call_audio_level);
    if (tone.empty()) {
      TraceNative("Unable to prepare volume-adjusted call end tone");
      return;
    }
    const std::string path = WideToUtf8(tone);
    api_.linphone_core_set_tone(core_, kLinphoneToneCallLost, path.c_str());
    api_.linphone_core_set_tone(core_, kLinphoneToneCallEnd, path.c_str());
    tone_files_.push_back(tone);
  }

  bool ApplyWaitingToneVolume(int level) {
    if (!core_ || !api_.linphone_core_set_tone) return false;
    const auto file = CreateCallEndTone(level, true);
    if (file.empty()) return false;
    waiting_tone_path_ = WideToUtf8(file);
    api_.linphone_core_set_tone(core_, kLinphoneToneCallWaiting, waiting_tone_path_.c_str());
    tone_files_.push_back(file);
    return true;
  }

  void ReconcileWaitingAlert() {
    bool waiting = false;
    bool conversation = false;
    for (const auto& item : live_calls_) {
      if (feature_code_calls_.count(item.second)) continue;
      const int state = api_.linphone_call_get_state(item.second);
      waiting = waiting || state == 1 || state == 17;
      conversation = conversation || state == 7 || state == 8;
    }
    if (!waiting || !conversation) {
      next_waiting_alert_ = 0;
      return;
    }
    const auto now = GetTickCount64();
    if (next_waiting_alert_ == 0) {
      // SDK plays the configured initial tone. We own subsequent repetitions.
      next_waiting_alert_ = now + 5000;
    } else if (now >= next_waiting_alert_) {
      next_waiting_alert_ = now + 5000;
      if (!waiting_tone_path_.empty() && api_.linphone_core_play_local &&
          LoadRegistryLevel(kWaitingVolumeRegistryValue) > 0) {
        if (api_.linphone_core_play_local(core_, waiting_tone_path_.c_str()) != 0)
          TraceNative("Call-waiting repeat playback failed");
      }
    }
  }

  void RestoreAudioVolumeLevels() {
    ApplyAudioVolume("microphone",
                     LoadRegistryLevel(kMicrophoneVolumeRegistryValue));
    ApplyAudioVolume("callAudio",
                     LoadRegistryLevel(kCallAudioVolumeRegistryValue));
    ApplyAudioVolume("ringtone",
                     LoadRegistryLevel(kRingtoneVolumeRegistryValue));
    ApplyAudioVolume("ringback",
                     LoadRegistryLevel(kRingbackVolumeRegistryValue));
    ApplyAudioVolume("callWaiting", LoadRegistryLevel(kWaitingVolumeRegistryValue));
  }

  void GetAudioVolumeLevels(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    result->Success(EncodableValue(EncodableMap{
        {EncodableValue("microphone"),
         EncodableValue(LoadRegistryLevel(kMicrophoneVolumeRegistryValue))},
        {EncodableValue("callAudio"),
         EncodableValue(LoadRegistryLevel(kCallAudioVolumeRegistryValue))},
        {EncodableValue("ringtone"),
         EncodableValue(LoadRegistryLevel(kRingtoneVolumeRegistryValue))},
        {EncodableValue("ringback"),
         EncodableValue(LoadRegistryLevel(kRingbackVolumeRegistryValue))},
        {EncodableValue("callWaiting"), EncodableValue(LoadRegistryLevel(kWaitingVolumeRegistryValue))},
    }));
  }

  void SetAudioVolume(const std::string& kind, int level,
                      std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    const int clamped = std::clamp(level, 0, 100);
    const wchar_t* registry_value = nullptr;
    if (kind == "microphone") {
      registry_value = kMicrophoneVolumeRegistryValue;
    } else if (kind == "callAudio") {
      registry_value = kCallAudioVolumeRegistryValue;
    } else if (kind == "ringtone") {
      registry_value = kRingtoneVolumeRegistryValue;
    } else if (kind == "ringback") {
      registry_value = kRingbackVolumeRegistryValue;
    } else if (kind == "callWaiting") {
      registry_value = kWaitingVolumeRegistryValue;
    } else {
      result->Error("AUDIO_VOLUME", "Unknown desktop audio volume control.");
      return;
    }
    if (kind == "callWaiting") {
      if (!ApplyWaitingToneVolume(clamped)) {
        result->Error("AUDIO_VOLUME", "Unable to prepare call-waiting audio.");
        return;
      }
    } else if (kind == "ringtone") {
      if (!ApplyRingtoneVolume(clamped)) {
        result->Error("AUDIO_VOLUME", "Unable to adjust the ringtone.");
        return;
      }
    } else if (kind == "ringback") {
      if (!ApplyRingbackVolume(clamped)) {
        result->Error("AUDIO_VOLUME", "Unable to adjust outgoing ringback.");
        return;
      }
    } else {
      ApplyAudioVolume(kind, clamped);
    }
    if (!SaveRegistryLevel(registry_value, clamped)) {
      ApplyAudioVolume(kind, LoadRegistryLevel(registry_value));
      result->Error("AUDIO_VOLUME", "Unable to save the audio volume.");
      return;
    }
    result->Success();
  }

  void PlayAudioTestSound(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    if (CurrentCall() != nullptr) {
      result->Error("AUDIO_TEST_BUSY",
                    "Finish the current call before testing audio.");
      return;
    }
    if (api_.linphone_core_play_local == nullptr) {
      result->Error("AUDIO_TEST_UNAVAILABLE",
                    "Local audio playback is unavailable.");
      return;
    }
    const std::string path = ExecutableDirectoryUtf8() +
        "\\share\\sounds\\linphone\\incoming_chat.wav";
    if (api_.linphone_core_play_local(core_, path.c_str()) != 0) {
      result->Error("AUDIO_TEST_FAILED",
                    "The selected speaker could not play the test sound.");
      return;
    }
    result->Success();
  }

  ComPtr<IMMDevice> SelectedCaptureDevice() const {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
      return nullptr;
    }
    const LinphoneAudioDevice* input = SelectedAudioDevice(true);
    if (input != nullptr && api_.linphone_audio_device_get_id != nullptr) {
      const char* raw_id = api_.linphone_audio_device_get_id(input);
      if (raw_id != nullptr && *raw_id != '\0') {
        ComPtr<IMMDevice> selected;
        const std::wstring id = Utf8ToWide(raw_id);
        if (!id.empty() && SUCCEEDED(enumerator->GetDevice(id.c_str(),
                                                            &selected))) {
          return selected;
        }
      }
    }
    ComPtr<IMMDevice> fallback;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(
            eCapture, eCommunications, &fallback))) {
      return fallback;
    }
    return nullptr;
  }

  void StartAudioInputTest(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) return;
    if (CurrentCall() != nullptr) {
      result->Error("AUDIO_TEST_BUSY",
                    "Finish the current call before testing audio.");
      return;
    }
    StopAudioInputTestLocked();
    const auto device = SelectedCaptureDevice();
    if (device == nullptr) {
      result->Error("AUDIO_INPUT", "No microphone is available.");
      return;
    }
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                &client))) {
      result->Error("AUDIO_INPUT", "The microphone could not be opened.");
      return;
    }
    WAVEFORMATEX* format = nullptr;
    HRESULT status = client->GetMixFormat(&format);
    if (SUCCEEDED(status)) {
      status = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0,
                                  format, nullptr);
    }
    if (format != nullptr) CoTaskMemFree(format);
    ComPtr<IAudioCaptureClient> capture;
    ComPtr<IAudioMeterInformation> meter;
    if (SUCCEEDED(status)) {
      status = client->GetService(IID_PPV_ARGS(&capture));
    }
    if (SUCCEEDED(status)) {
      status = device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL,
                                nullptr, &meter);
    }
    if (SUCCEEDED(status)) status = client->Start();
    if (FAILED(status)) {
      result->Error("AUDIO_INPUT", "The microphone test could not start.");
      return;
    }
    audio_test_client_ = std::move(client);
    audio_test_capture_ = std::move(capture);
    audio_test_meter_ = std::move(meter);
    result->Success();
  }

  void GetAudioInputLevel(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (audio_test_client_ == nullptr || audio_test_capture_ == nullptr ||
        audio_test_meter_ == nullptr) {
      result->Error("AUDIO_INPUT", "The microphone test is not running.");
      return;
    }
    UINT32 packet_frames = 0;
    while (SUCCEEDED(audio_test_capture_->GetNextPacketSize(&packet_frames)) &&
           packet_frames > 0) {
      BYTE* data = nullptr;
      UINT32 frames = 0;
      DWORD flags = 0;
      if (FAILED(audio_test_capture_->GetBuffer(
              &data, &frames, &flags, nullptr, nullptr))) {
        break;
      }
      audio_test_capture_->ReleaseBuffer(frames);
    }
    float peak = 0;
    if (FAILED(audio_test_meter_->GetPeakValue(&peak))) {
      result->Error("AUDIO_INPUT", "The microphone level is unavailable.");
      return;
    }
    result->Success(EncodableValue(static_cast<double>(
        std::clamp(peak * 2.5f, 0.0f, 1.0f))));
  }

  void StopAudioInputTestLocked() {
    if (audio_test_client_ != nullptr) audio_test_client_->Stop();
    audio_test_meter_.Reset();
    audio_test_capture_.Reset();
    audio_test_client_.Reset();
  }

  void StopAudioInputTest() {
    std::lock_guard<std::mutex> lock(core_mutex_);
    StopAudioInputTestLocked();
  }

  void RestorePreferredAudioDevices() {
    RestoreAudioVolumeLevels();
    const std::string output_id = LoadRegistryString(kAudioOutputRegistryValue);
    const std::string input_id = LoadRegistryString(kAudioInputRegistryValue);
    if (output_id.empty() && input_id.empty()) return;
    const auto endpoints = ModernAudioEndpoints();
    for (const auto& endpoint : endpoints) {
      if (!output_id.empty() && endpoint.can_play && endpoint.id == output_id &&
          api_.linphone_core_set_default_output_audio_device != nullptr) {
        api_.linphone_core_set_default_output_audio_device(core_, endpoint.device);
        if (api_.linphone_core_set_ringer_device != nullptr) {
          api_.linphone_core_set_ringer_device(core_,
                                                endpoint.native_id.c_str());
        }
      }
      if (!input_id.empty() && endpoint.can_record && endpoint.id == input_id &&
          api_.linphone_core_set_default_input_audio_device != nullptr) {
        api_.linphone_core_set_default_input_audio_device(core_, endpoint.device);
      }
    }
  }

  void SendDtmf(const std::string& value, std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!EnsureReady(result.get())) {
      return;
    }
    LinphoneCall* call = CurrentCall();
    if (call != nullptr && !value.empty() &&
        api_.linphone_call_send_dtmf != nullptr) {
      api_.linphone_call_send_dtmf(call, value.front());
    }
    result->Success();
  }

  // Removes only the second line. Its auth info stays in the core until the
  // next primary reconfigure or purge clears all auth info (harmless: it only
  // matters for a challenge from that realm).
  void RemoveSecondaryAccount(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (core_ != nullptr && secondary_account_ != nullptr &&
        api_.linphone_core_remove_account != nullptr) {
      api_.linphone_core_remove_account(core_, secondary_account_);
    }
    secondary_account_ = nullptr;
    secondary_username_.clear();
    secondary_domain_.clear();
    owner_->EnqueueEvent(
        "registration",
        EncodableMap{{EncodableValue("status"),
                      EncodableValue(std::string("unregistered"))},
                     {EncodableValue("message"), EncodableValue()},
                     {EncodableValue("accountId"),
                      EncodableValue(std::string("secondary"))}});
    TraceNative("Removed the second SIP account");
    result->Success();
  }

  void PurgeAccount(std::unique_ptr<MethodResult> result) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    ClearCallHistoryOutbox();
    detached_call_events_.clear();
    if (core_ == nullptr) {
      account_ = nullptr;
      secondary_account_ = nullptr;
      sip_domain_.clear();
      secondary_username_.clear();
      secondary_domain_.clear();
      result->Success();
      return;
    }
    StopPresenceSubscriptionsLocked();
    StopLocalPlayer(ringback_player_);
    StopLocalPlayer(waiting_preview_player_);
    if (api_.linphone_core_clear_accounts != nullptr) {
      api_.linphone_core_clear_accounts(core_);
    }
    if (api_.linphone_core_clear_all_auth_info != nullptr) {
      api_.linphone_core_clear_all_auth_info(core_);
    }
    account_ = nullptr;
    secondary_account_ = nullptr;
    sip_domain_.clear();
    secondary_username_.clear();
    secondary_domain_.clear();
    call_account_ids_.clear();
    TraceNative("Purged logged-out SIP account");
    result->Success();
  }

  void StartPresenceSubscriptions(
      std::vector<std::string> extensions,
      std::unique_ptr<MethodResult> result, bool diagnostic = false,
      const std::string& subscription_id = "", int generation = 0,
      std::vector<std::string> additions = {}, bool reconcile_set = true,
      const std::string& account_id = std::string()) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (!diagnostic && ((!reconcile_set && generation != desired_presence_generation_) ||
        (reconcile_set && generation < desired_presence_generation_))) {
      result->Success();
      return;
    }
    if (!EnsureReady(result.get())) {
      return;
    }
    // Only the Do Not Disturb hint is watched for the second line; busy lamps
    // stay on the first line.
    const bool use_secondary = diagnostic && account_id == "secondary";
    if (use_secondary && secondary_account_ == nullptr) {
      result->Error("LINPHONE_ERROR", "The second line is not set up.");
      return;
    }
    if (api_.linphone_core_create_subscribe == nullptr ||
        api_.linphone_event_send_subscribe == nullptr ||
        api_.linphone_event_terminate == nullptr ||
        api_.linphone_core_cbs_set_notify_received == nullptr ||
        api_.linphone_core_cbs_set_subscription_state_changed == nullptr) {
      result->Error(
          "LINPHONE_UNSUPPORTED",
          "This Windows Linphone runtime does not support BLF subscriptions.");
      return;
    }

    if (reconcile_set) {
    for (auto& extension : extensions) {
      extension.erase(
          extension.begin(),
          std::find_if(extension.begin(), extension.end(), [](unsigned char c) {
            return !std::isspace(c);
          }));
      extension.erase(
          std::find_if(extension.rbegin(), extension.rend(),
                       [](unsigned char c) { return !std::isspace(c); })
              .base(),
          extension.end());
    }
    extensions.erase(
        std::remove_if(
            extensions.begin(), extensions.end(), [diagnostic](const std::string& value) {
              const auto number = diagnostic && value.rfind("*76", 0) == 0
                  ? value.substr(3) : value;
              return (diagnostic && value.rfind("*76", 0) != 0) ||
                     number.size() < 2 || number.size() > 8 ||
                     !std::all_of(number.begin(), number.end(), [](char c) {
                       return c >= '0' && c <= '9';
                     });
            }),
        extensions.end());
    std::unordered_set<std::string> seen_extensions;
    extensions.erase(
        std::remove_if(extensions.begin(), extensions.end(),
                       [&seen_extensions](const std::string& value) {
                         return !seen_extensions.insert(value).second;
                       }),
        extensions.end());
    if (extensions.size() > (diagnostic ? 1u : 250u)) {
      extensions.resize(diagnostic ? 1 : 250);
    }
    } else {
      extensions = desired_presence_targets_;
    }
    if (diagnostic) {
      additions = extensions;
    } else {
      std::unordered_set<std::string> new_desired;
      if (reconcile_set) new_desired.insert(extensions.begin(), extensions.end());
      const auto& desired = reconcile_set ? new_desired : desired_presence_set_;
      std::unordered_set<std::string> seen_additions;
      additions.erase(
          std::remove_if(additions.begin(), additions.end(),
                         [&](std::string& value) {
                           value.erase(0, value.find_first_not_of(" \t\r\n"));
                           const auto last = value.find_last_not_of(" \t\r\n");
                           if (last != std::string::npos) value.erase(last + 1);
                           return desired.find(value) == desired.end() ||
                                  !seen_additions.insert(value).second;
                         }),
          additions.end());
    }

    if (diagnostic) {
      StopPresenceSubscriptionsLocked(2, use_secondary ? "secondary" : "primary");
    } else if (reconcile_set) {
      desired_presence_targets_ = extensions;
      desired_presence_set_ = std::unordered_set<std::string>(extensions.begin(), extensions.end());
      desired_presence_generation_ = generation;
      const std::unordered_set<std::string> desired(extensions.begin(),
                                                     extensions.end());
      std::vector<LinphoneEvent*> obsolete;
      for (const auto& entry : presence_subscriptions_) {
        if (entry.second.first.rfind("*76", 0) != 0 &&
            desired.find(entry.second.first) == desired.end()) {
          obsolete.push_back(entry.first);
        } else if (entry.second.first.rfind("*76", 0) != 0) {
          presence_subscription_generations_[entry.first] = generation;
        }
      }
      for (LinphoneEvent* event : obsolete) {
        RemovePresenceSubscription(event);
        api_.linphone_event_terminate(event);
        if (api_.linphone_event_unref != nullptr) {
          api_.linphone_event_unref(event);
        }
      }
    }

    LinphoneFactory* factory = api_.linphone_factory_get();
    for (const auto& extension : additions) {
      const std::pair<const char*, const char*> packages[] = {
          {"dialog", "application/dialog-info+xml"},
          {"presence", "application/pidf+xml"}};
      for (const auto& package : packages) {
      if (!subscription_id.empty() && std::string(package.first) != "dialog") continue;
      const std::string index_key = extension + "|" + package.first + "|" + subscription_id;
      if (presence_subscription_index_.count(index_key) != 0) {
        EmitPresenceSubscription(extension, package.first, "retained",
                                 subscription_id, generation);
        continue;
      }
      const std::string destination = NormalizeDestination(
          extension, use_secondary ? secondary_domain_ : sip_domain_);
      LinphoneAddress* address =
          api_.linphone_factory_create_address(factory, destination.c_str());
      if (address == nullptr) {
        EmitPresenceSubscription(extension, package.first, "error",
                                 subscription_id, generation);
        continue;
      }
      // A subscription leaves from the core's default account, so the second
      // line becomes the default just long enough to create it.
      const bool swap_default = use_secondary && account_ != nullptr &&
                                api_.linphone_core_set_default_account != nullptr;
      if (swap_default) {
        api_.linphone_core_set_default_account(core_, secondary_account_);
      }
      LinphoneEvent* event = api_.linphone_core_create_subscribe(
          core_, address, package.first, diagnostic && subscription_id.empty() ? 120 : 300);
      if (swap_default) {
        api_.linphone_core_set_default_account(core_, account_);
      }
      if (api_.linphone_address_unref != nullptr) {
        api_.linphone_address_unref(address);
      }
      if (event == nullptr) {
        EmitPresenceSubscription(extension, package.first, "error",
                                 subscription_id, generation);
        continue;
      }
      if (api_.linphone_event_add_custom_header != nullptr) {
        api_.linphone_event_add_custom_header(
            event, "Accept", package.second);
      }
      presence_subscriptions_[event] = {extension, package.first};
      if (use_secondary) secondary_presence_events_.insert(event);
      presence_subscription_ids_[event] = subscription_id;
      presence_subscription_generations_[event] = generation;
      presence_subscription_index_.insert(index_key);
      if (api_.linphone_event_send_subscribe(event, nullptr) != 0) {
        RemovePresenceSubscription(event);
        api_.linphone_event_terminate(event);
        if (api_.linphone_event_unref != nullptr) {
          api_.linphone_event_unref(event);
        }
        EmitPresenceSubscription(extension, package.first, "error",
                                 subscription_id, generation);
      }
      }
    }
    if (reconcile_set) TraceNative("Reconciled BLF desired=" + std::to_string(extensions.size()) +
                " trackedObjects=" + std::to_string(presence_subscriptions_.size()) +
                " generation=" + std::to_string(generation));
    result->Success();
  }

  void RemovePresenceSubscription(LinphoneEvent* event) {
    const auto found = presence_subscriptions_.find(event);
    if (found != presence_subscriptions_.end()) {
      presence_subscription_index_.erase(found->second.first + "|" +
          found->second.second + "|" + presence_subscription_ids_[event]);
    }
    presence_subscriptions_.erase(event);
    secondary_presence_events_.erase(event);
    presence_subscription_ids_.erase(event);
    presence_subscription_generations_.erase(event);
  }

  void StopPresenceSubscriptions(int scope = 0,
                                 const std::string& account_id = std::string()) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    StopPresenceSubscriptionsLocked(scope, account_id);
  }

  // [account_id] "primary" or "secondary" limits the stop to that line's
  // subscriptions; empty stops them all.
  void StopPresenceSubscriptionsLocked(
      int scope = 0, const std::string& account_id = std::string()) {
    if (scope != 2) {
      desired_presence_targets_.clear();
      desired_presence_set_.clear();
      desired_presence_generation_ = -1;
    }
    std::vector<LinphoneEvent*> subscriptions;
    subscriptions.reserve(presence_subscriptions_.size());
    for (const auto& entry : presence_subscriptions_) {
      const bool diagnostic = entry.second.first.rfind("*76", 0) == 0;
      if ((scope == 1 && diagnostic) || (scope == 2 && !diagnostic)) continue;
      if (!account_id.empty() &&
          (secondary_presence_events_.count(entry.first) != 0) !=
              (account_id == "secondary")) {
        continue;
      }
      subscriptions.push_back(entry.first);
    }
    for (LinphoneEvent* event : subscriptions) {
      RemovePresenceSubscription(event);
      if (api_.linphone_event_terminate != nullptr) {
        api_.linphone_event_terminate(event);
      }
      if (api_.linphone_event_unref != nullptr) {
        api_.linphone_event_unref(event);
      }
    }
  }

  void EmitPresenceSubscription(const std::string& extension,
                                const std::string& event_package,
                                const std::string& state,
                                const std::string& subscription_id = "",
                                int generation = 0) {
    owner_->EnqueueEvent(
        "presence",
        EncodableMap{{EncodableValue("kind"),
                      EncodableValue(std::string("subscription"))},
                     {EncodableValue("extension"), EncodableValue(extension)},
                     {EncodableValue("event"), EncodableValue(event_package)},
                     {EncodableValue("subscriptionId"), EncodableValue(subscription_id)},
                     {EncodableValue("generation"), EncodableValue(generation)},
                     {EncodableValue("observedAt"),
                      EncodableValue(CurrentEpochMilliseconds())},
                     {EncodableValue("state"), EncodableValue(state)}});
  }

  LinphoneCall* CurrentCall() const {
    if (api_.linphone_core_get_current_call != nullptr) {
      LinphoneCall* call = api_.linphone_core_get_current_call(core_);
      if (call != nullptr && !IsTerminalCall(call)) {
        return call;
      }
    }
    return active_call_ != nullptr && !IsTerminalCall(active_call_)
               ? active_call_
               : FirstLiveCall();
  }

  LinphoneCall* FindCall(const std::string& call_id) {
    if (!call_id.empty()) {
      const auto found = live_calls_.find(call_id);
      if (found != live_calls_.end() && !IsTerminalCall(found->second)) {
        return found->second;
      }
      return nullptr;
    }
    return CurrentCall();
  }

  // Tells a connected headset what the phone is doing (lights its call
  // indicator and makes its button presses mean answer / hang up).
  void UpdateHeadset(const std::string& caller) {
    if (!headset_ || api_.linphone_call_get_state == nullptr) return;
    HeadsetCallState state;
    for (const auto& item : live_calls_) {
      if (item.second == nullptr || feature_code_calls_.count(item.second)) continue;
      const int s = api_.linphone_call_get_state(item.second);
      if (s == 1 || s == 2 || s == 17) {
        state.incoming = true;
        state.caller = caller;
      } else if (s >= 3 && s <= 6) {
        state.outgoing = true;
      } else if (s != 13 && s != 14 && s != 19) {
        state.active = true;
      }
    }
    headset_->Update(state);
  }

  // A headset button was pressed. Runs on a Windows worker thread.
  void OnHeadsetAction(HeadsetAction action) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    if (core_ == nullptr || api_.linphone_call_get_state == nullptr) return;
    LinphoneCall* incoming = nullptr;
    LinphoneCall* current = nullptr;
    for (const auto& item : live_calls_) {
      if (item.second == nullptr || feature_code_calls_.count(item.second)) continue;
      const int s = api_.linphone_call_get_state(item.second);
      if (s == 1 || s == 2 || s == 17) {
        incoming = item.second;
      } else if (s != 13 && s != 14 && s != 19) {
        current = item.second;
      }
    }
    if (action == HeadsetAction::Answer) {
      if (incoming != nullptr && api_.linphone_call_accept != nullptr) {
        api_.linphone_call_accept(incoming);
      }
    } else if (incoming != nullptr && current == nullptr) {
      if (api_.linphone_call_decline != nullptr) {
        api_.linphone_call_decline(incoming, kLinphoneReasonBusy);
      }
    } else if (current != nullptr && api_.linphone_call_terminate != nullptr) {
      api_.linphone_call_terminate(current);
    }
  }

  LinphoneCall* FirstLiveCall() const {
    for (const auto& [id, call] : live_calls_) {
      if (call != nullptr && !IsTerminalCall(call)) {
        return call;
      }
    }
    return nullptr;
  }

  bool IsTerminalCall(const LinphoneCall* call) const {
    if (call == nullptr) {
      return true;
    }
    if (api_.linphone_call_get_state == nullptr) {
      return false;
    }
    const int state = api_.linphone_call_get_state(call);
    return state == 13 || state == 14 || state == 19;
  }

  void Dispose() {
    TraceNative("Dispose enter");
    iterate_running_ = false;
    if (iterate_thread_.joinable()) {
      iterate_thread_.join();
    }
    std::lock_guard<std::mutex> lock(core_mutex_);
    StopAudioInputTestLocked();
    StopPresenceSubscriptionsLocked();
    StopLocalPlayer(ringback_player_);
    StopLocalPlayer(waiting_preview_player_);
    if (core_ != nullptr) {
      TraceNative("Dispose core stop begin");
      api_.linphone_core_stop(core_);
      TraceNative("Dispose core stop complete");
      api_.linphone_core_unref(core_);
      TraceNative("Dispose core unref complete");
      core_ = nullptr;
    }
    for (const auto& tone_file : tone_files_) {
      DeleteFileW(tone_file.c_str());
    }
    tone_files_.clear();
    callbacks_ = nullptr;
    account_ = nullptr;
    active_call_ = nullptr;
    live_calls_.clear();
    next_waiting_alert_ = 0;
    waiting_tone_path_.clear();
    ringback_source_path_.clear();
    next_ringback_cycle_ = 0;
    applied_media_level_ = -1;
    feature_code_calls_.clear();
    feature_code_ids_.clear();
    feature_code_connected_.clear();
    pending_feature_code_dial_ = false;
    microphone_muted_ = false;
    if (active_impl_ == this) {
      active_impl_ = nullptr;
    }
    TraceNative("Dispose complete");
  }

  void StartIterateLoop() {
    if (api_.linphone_core_iterate == nullptr || iterate_running_) {
      return;
    }
    iterate_running_ = true;
    iterate_thread_ = std::thread([this]() {
      while (iterate_running_) {
        if (owner_->window_ != nullptr) {
          PostMessage(owner_->window_, kLinphoneIterateMessage, 0, 0);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    });
  }

  static void OnRegistrationChanged(LinphoneCore* core,
                                    LinphoneProxyConfig* config,
                                    int state,
                                    const char* message) {
    if (active_impl_ != nullptr) {
      std::string registration_message = message == nullptr
                                             ? std::string()
                                             : std::string(message);
      const char* idkey =
          config != nullptr &&
                  active_impl_->api_.linphone_proxy_config_get_idkey != nullptr
              ? active_impl_->api_.linphone_proxy_config_get_idkey(config)
              : nullptr;
      const bool secondary = idkey != nullptr &&
                             std::string(idkey) == "secondary";
      if (state == 4) {
        registration_message = active_impl_->RegistrationFailureDetails(
            registration_message, secondary);
      }
      active_impl_->owner_->EnqueueEvent(
          "registration",
          EncodableMap{{EncodableValue("status"),
                        EncodableValue(RegistrationStatus(state))},
                       {EncodableValue("message"),
                        registration_message.empty()
                            ? EncodableValue()
                            : EncodableValue(registration_message)},
                       {EncodableValue("accountId"),
                        EncodableValue(std::string(secondary ? "secondary"
                                                             : "primary"))}});
    }
  }

  std::string RegistrationFailureDetails(const std::string& fallback,
                                         bool secondary = false) {
    LinphoneAccount* failing = secondary ? secondary_account_ : account_;
    if (failing == nullptr || api_.linphone_account_get_error_info == nullptr) {
      return fallback;
    }
    const LinphoneErrorInfo* error_info =
        api_.linphone_account_get_error_info(failing);
    if (error_info == nullptr) {
      return fallback;
    }
    std::ostringstream details;
    if (!fallback.empty()) {
      details << fallback;
    } else {
      details << "SIP registration failed";
    }
    if (api_.linphone_error_info_get_reason != nullptr) {
      details << " (reason "
              << api_.linphone_error_info_get_reason(error_info);
      if (api_.linphone_error_info_get_protocol_code != nullptr) {
        const int code =
            api_.linphone_error_info_get_protocol_code(error_info);
        if (code > 0) {
          details << ", SIP " << code;
        }
      }
      details << ")";
    }
    if (api_.linphone_error_info_get_phrase != nullptr) {
      const char* phrase = api_.linphone_error_info_get_phrase(error_info);
      if (phrase != nullptr && phrase[0] != '\0' && fallback != phrase) {
        details << ": " << phrase;
      }
    }
    TraceNative("Registration failed with detailed SDK error");
    return details.str();
  }

  static void OnCallChanged(LinphoneCore* core,
                            LinphoneCall* call,
                            int state,
                            const char* message) {
    if (active_impl_ != nullptr) {
      active_impl_->EmitCall(call, state, message);
      // A state change may replace the media graph even at the same gain.
      active_impl_->applied_media_level_ = -1;
      if (state != 13 && state != 14 && state != 19)
        active_impl_->StopLocalPlayer(active_impl_->waiting_preview_player_);
    }
  }

  static void OnNotifyReceived(LinphoneCore* core,
                               LinphoneEvent* event,
                               const char* notified_event,
                               const LinphoneContent* body) {
    if (active_impl_ == nullptr || event == nullptr ||
        notified_event == nullptr) {
      return;
    }
    const auto found = active_impl_->presence_subscriptions_.find(event);
    if (found == active_impl_->presence_subscriptions_.end()) {
      return;
    }
    if (found->second.second != notified_event) {
      return;
    }
    std::string body_text;
    std::string content_type;
    if (body != nullptr) {
      if (active_impl_->api_.linphone_content_get_utf8_text != nullptr) {
        const char* text =
            active_impl_->api_.linphone_content_get_utf8_text(body);
        if (text != nullptr) {
          body_text = text;
        }
      }
      if (active_impl_->api_.linphone_content_get_type != nullptr) {
        const char* type = active_impl_->api_.linphone_content_get_type(body);
        if (type != nullptr) {
          content_type = type;
        }
      }
      if (active_impl_->api_.linphone_content_get_subtype != nullptr) {
        const char* subtype =
            active_impl_->api_.linphone_content_get_subtype(body);
        if (subtype != nullptr) {
          content_type += "/" + std::string(subtype);
        }
      }
    }
    active_impl_->owner_->EnqueueEvent(
        "presence",
        EncodableMap{{EncodableValue("kind"),
                      EncodableValue(std::string("notify"))},
                     {EncodableValue("extension"),
                      EncodableValue(found->second.first)},
                     {EncodableValue("subscriptionId"),
                      EncodableValue(active_impl_->presence_subscription_ids_[event])},
                     {EncodableValue("generation"),
                      EncodableValue(active_impl_->presence_subscription_generations_[event])},
                     {EncodableValue("observedAt"),
                      EncodableValue(CurrentEpochMilliseconds())},
                     {EncodableValue("event"),
                      EncodableValue(found->second.second)},
                     {EncodableValue("contentType"),
                      EncodableValue(content_type)},
                     {EncodableValue("body"), EncodableValue(body_text)}});
  }

  static void OnSubscriptionStateChanged(LinphoneCore* core,
                                         LinphoneEvent* event,
                                         int state) {
    if (active_impl_ == nullptr || event == nullptr) {
      return;
    }
    const auto found = active_impl_->presence_subscriptions_.find(event);
    if (found == active_impl_->presence_subscriptions_.end()) {
      return;
    }
    const std::string state_name = SubscriptionStateName(state);
    active_impl_->EmitPresenceSubscription(
        found->second.first,
        found->second.second,
        state_name,
        active_impl_->presence_subscription_ids_[event],
        active_impl_->presence_subscription_generations_[event]);
    if (state_name == "error" || state_name == "terminated") {
      active_impl_->RemovePresenceSubscription(event);
      if (active_impl_->api_.linphone_event_unref != nullptr) {
        active_impl_->api_.linphone_event_unref(event);
      }
    }
  }

  std::string CallTerminationMessage(LinphoneCall* call,
                                     const char* callback_message) const {
    std::vector<std::string> messages;
    const auto append = [&messages](const char* value) {
      if (value == nullptr || *value == '\0') {
        return;
      }
      const std::string message(value);
      if (std::find(messages.begin(), messages.end(), message) ==
          messages.end()) {
        messages.push_back(message);
      }
    };
    append(callback_message);
    if (call != nullptr && api_.linphone_call_get_error_info != nullptr) {
      const LinphoneErrorInfo* error_info =
          api_.linphone_call_get_error_info(call);
      if (error_info != nullptr &&
          api_.linphone_error_info_get_phrase != nullptr) {
        append(api_.linphone_error_info_get_phrase(error_info));
      }
      if (error_info != nullptr &&
          api_.linphone_error_info_get_sub_error_info != nullptr) {
        const LinphoneErrorInfo* sub_error_info =
            api_.linphone_error_info_get_sub_error_info(error_info);
        if (sub_error_info != nullptr &&
            api_.linphone_error_info_get_phrase != nullptr) {
          append(api_.linphone_error_info_get_phrase(sub_error_info));
        }
      }
    }
    std::string result;
    for (const auto& message : messages) {
      if (!result.empty()) {
        result += " | ";
      }
      result += message;
    }
    return result;
  }

  EncodableMap BuildCallPayload(LinphoneCall* call,
                                int state,
                                const char* state_message = nullptr,
                                bool include_audio_details = true) {
    if (call == nullptr) {
      return {{EncodableValue("status"),
               EncodableValue(std::string("none"))}};
    }
    // Snapshot requests must hide control calls just like live callbacks.
    if (pending_feature_code_dial_ || feature_code_calls_.count(call) != 0) {
      const LinphoneErrorInfo* error_info =
          api_.linphone_call_get_error_info != nullptr
              ? api_.linphone_call_get_error_info(call) : nullptr;
      const int protocol_code = error_info != nullptr &&
          api_.linphone_error_info_get_protocol_code != nullptr
              ? api_.linphone_error_info_get_protocol_code(error_info) : 0;
      return EncodableMap{
          {EncodableValue("id"), EncodableValue(
              feature_code_ids_.count(call) != 0
                  ? feature_code_ids_.at(call) : PointerId(call))},
          {EncodableValue("direction"), EncodableValue(std::string("outgoing"))},
          {EncodableValue("status"), EncodableValue(std::string(state == 19 ? "ended" : "dialing"))},
          {EncodableValue("nativeState"), EncodableValue(state)},
          {EncodableValue("nativeStatus"), EncodableValue(CallStatus(state))},
          {EncodableValue("protocolCode"), EncodableValue(protocol_code)},
          {EncodableValue("stateMessage"), EncodableValue(CallTerminationMessage(call, state_message))},
          {EncodableValue("featureCode"), EncodableValue(true)}};
    }
    const bool terminal = state == 13 || state == 14 || state == 19;
    const std::string call_id = PointerId(call);
    const std::string call_account_id = AccountIdForCall(call);
    if (state == 19) call_account_ids_.erase(call);
    const int64_t event_at_ms = CurrentEpochMilliseconds();
    int64_t durable_started_at_ms = 0;
    if (api_.linphone_call_get_call_log != nullptr &&
        api_.linphone_call_log_get_start_date != nullptr) {
      const LinphoneCallLog* call_log = api_.linphone_call_get_call_log(call);
      if (call_log != nullptr) {
        const std::time_t started_at =
            api_.linphone_call_log_get_start_date(call_log);
        if (started_at > 0) {
          durable_started_at_ms = static_cast<int64_t>(started_at) * 1000;
        }
      }
    }
    const auto started_at_it =
        call_started_at_ms_
            .try_emplace(call_id, durable_started_at_ms > 0
                                      ? durable_started_at_ms
                                      : event_at_ms)
            .first;
    const int64_t started_at_ms = started_at_it->second;
    if (terminal) {
      live_calls_.erase(call_id);
      call_started_at_ms_.erase(call_id);
      if (active_call_ == call) active_call_ = FirstLiveCall();
      // Linphone's microphone flag belongs to the core, not an individual
      // call. Restore it after the final call so a later call never inherits
      // mute from a completed session.
      if (live_calls_.empty() && microphone_muted_) {
        ApplyMicrophoneMuted(false);
      }
    } else {
      live_calls_[call_id] = call;
      active_call_ = call;
    }
    std::string remote_uri;
    std::string remote_name;
    const LinphoneAddress* remote_address = nullptr;
    if (api_.linphone_call_get_remote_address != nullptr) {
      remote_address = api_.linphone_call_get_remote_address(call);
    }
    if (remote_address != nullptr) {
      if (api_.linphone_address_as_string_uri_only != nullptr) {
        remote_uri = api_.CopyString(
            api_.linphone_address_as_string_uri_only(remote_address));
      }
      if (api_.linphone_address_get_display_name != nullptr) {
        const char* display_name =
            api_.linphone_address_get_display_name(remote_address);
        if (display_name != nullptr) {
          remote_name = display_name;
        }
      }
      if (remote_name.empty() && api_.linphone_address_get_username != nullptr) {
        const char* username = api_.linphone_address_get_username(remote_address);
        if (username != nullptr) {
          remote_name = username;
        }
      }
    }
    const std::string direction =
        api_.linphone_call_get_dir != nullptr &&
                api_.linphone_call_get_dir(call) == 1
            ? "incoming"
            : "outgoing";
    UpdateHeadset(remote_name);
    std::vector<EncodableValue> audio_endpoints;
    std::string audio_route;
    std::string current_endpoint_id;
    if (include_audio_details) {
      audio_endpoints = AudioEndpointPayload();
      audio_route = CurrentAudioRoute();
      for (const auto& endpoint_value : audio_endpoints) {
        const auto* endpoint = std::get_if<EncodableMap>(&endpoint_value);
        if (endpoint == nullptr) {
          continue;
        }
        const auto selected = endpoint->find(EncodableValue("selected"));
        const auto id = endpoint->find(EncodableValue("id"));
        const auto endpoint_direction =
            endpoint->find(EncodableValue("direction"));
        if (endpoint_direction != endpoint->end()) {
          const auto* value =
              std::get_if<std::string>(&endpoint_direction->second);
          if (value != nullptr && *value != "output") {
            continue;
          }
        }
        if (selected != endpoint->end() && id != endpoint->end() &&
            std::get_if<bool>(&selected->second) != nullptr &&
            *std::get_if<bool>(&selected->second)) {
          if (const auto* value = std::get_if<std::string>(&id->second)) {
            current_endpoint_id = *value;
          }
          break;
        }
      }
    }
    const auto call_status = CallStatus(state);
    const auto termination_message =
        CallTerminationMessage(call, state_message);
    TraceNative("Call state id=" + call_id +
                " direction=" + direction +
                " state=" + std::to_string(state) +
                " status=" + call_status);
    if (direction == "incoming" && call_status == "ringing") {
      if (device_dnd_enabled_) {
        owner_->ClearIncomingCallNotification();
        if (dnd_declined_incoming_call_ != call &&
            api_.linphone_call_decline != nullptr) {
          dnd_declined_incoming_call_ = call;
          TraceNative("Declining incoming call for device DND id=" +
                      PointerId(call));
          api_.linphone_call_decline(call, kLinphoneReasonBusy);
        }
      } else if (notified_incoming_call_ != call) {
        notified_incoming_call_ = call;
        owner_->ShowIncomingCallNotification(
            remote_name.empty() ? remote_uri : remote_name);
      }
    } else if (terminal || call_status == "active") {
      notified_incoming_call_ = nullptr;
      dnd_declined_incoming_call_ = nullptr;
      owner_->ClearIncomingCallNotification();
    }
    EncodableMap payload{{EncodableValue("id"), EncodableValue(call_id)},
                     {EncodableValue("startedAt"),
                      EncodableValue(started_at_ms)},
                     {EncodableValue("endedAt"),
                      terminal ? EncodableValue(event_at_ms)
                               : EncodableValue()},
                     {EncodableValue("remoteUri"), EncodableValue(remote_uri)},
                     {EncodableValue("remoteDisplayName"),
                      EncodableValue(remote_name)},
                     {EncodableValue("direction"),
                      EncodableValue(direction)},
                     {EncodableValue("status"), EncodableValue(call_status)},
                     {EncodableValue("stateMessage"),
                      EncodableValue(termination_message)},
                     {EncodableValue("isMuted"),
                      EncodableValue(microphone_muted_)},
                     {EncodableValue("accountId"),
                      EncodableValue(call_account_id)}};
    if (include_audio_details) {
      payload.emplace(EncodableValue("isSpeakerEnabled"),
                      EncodableValue(audio_route == "speaker"));
      payload.emplace(EncodableValue("audioRoute"),
                      EncodableValue(audio_route));
      payload.emplace(EncodableValue("currentEndpointId"),
                      current_endpoint_id.empty()
                          ? EncodableValue()
                          : EncodableValue(current_endpoint_id));
      payload.emplace(EncodableValue("availableEndpoints"),
                      EncodableValue(audio_endpoints));
    }
    return payload;
  }

  // The line a call belongs to: calls we placed remember it; an incoming
  // call is on the second line when it was addressed to that identity.
  std::string AccountIdForCall(LinphoneCall* call) {
    const auto known = call_account_ids_.find(call);
    if (known != call_account_ids_.end()) return known->second;
    if (!pending_call_account_id_.empty()) {
      call_account_ids_[call] = pending_call_account_id_;
      return pending_call_account_id_;
    }
    std::string line = "primary";
    if (secondary_account_ != nullptr && !secondary_username_.empty() &&
        api_.linphone_call_get_to_address != nullptr &&
        api_.linphone_address_get_username != nullptr &&
        api_.linphone_address_get_domain != nullptr) {
      const LinphoneAddress* to = api_.linphone_call_get_to_address(call);
      const char* user = to == nullptr ? nullptr
                                       : api_.linphone_address_get_username(to);
      const char* host = to == nullptr ? nullptr
                                       : api_.linphone_address_get_domain(to);
      auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return text;
      };
      if (user != nullptr && host != nullptr &&
          lower(user) == lower(secondary_username_) &&
          lower(host) == lower(secondary_domain_)) {
        line = "secondary";
      }
    }
    call_account_ids_[call] = line;
    return line;
  }

  void TrackFeatureCodeCall(LinphoneCall* call) {
    if (feature_code_calls_.count(call) != 0) return;
    feature_code_calls_.emplace(call, CurrentEpochMilliseconds() + 20000);
    // Allocator addresses can be reused for the next toggle. Give each
    // operation a unique ID so Dart's older safety timer cannot clear it.
    feature_code_ids_.emplace(call, PointerId(call) + "-feature-" +
                             std::to_string(++feature_code_sequence_));
  }

  void EmitCall(LinphoneCall* call,
                int state,
                const char* state_message = nullptr) {
    if (call == nullptr) {
      return;
    }
    if (pending_feature_code_dial_) {
      TrackFeatureCodeCall(call);
    }
    const auto feature = feature_code_calls_.find(call);
    if (feature != feature_code_calls_.end()) {
      const bool terminal = state == 13 || state == 14 || state == 19;
      if ((state == 7 || state == 8) &&
          feature_code_connected_.insert(call).second) {
        // A SIP answer does not confirm that the dialplan has applied DND.
        // Let the PBX finish its control call instead of cutting it off 1.5s
        // after answer. TrackFeatureCodeCall's 20s deadline still bounds it.
        TraceNative("PBX feature-code call answered; waiting for completion");
      }
      // Only Released completes the operation: End/Error callbacks are
      // followed by Released and must not start a second toggle early.
      owner_->EnqueueEvent("calls", BuildCallPayload(call, state, state_message));
      if (terminal) {
        ApplyMicrophoneMuted(feature_code_previous_muted_);
        // End/Error is followed by Released; keep that callback hidden too.
        if (state == 19) {
          feature_code_calls_.erase(call);
          feature_code_ids_.erase(call);
          feature_code_connected_.erase(call);
        }
      }
      return;
    }
    owner_->EnqueueEvent("calls",
                         BuildCallPayload(call, state, state_message));
  }

  LinphoneWindowsBridge* owner_;
  LinphoneApi api_;
  LinphoneCore* core_ = nullptr;
  LinphoneCoreCbs* callbacks_ = nullptr;
  LinphoneAccount* account_ = nullptr;
  LinphoneCall* active_call_ = nullptr;
  std::unordered_map<std::string, LinphoneCall*> live_calls_;
  std::unordered_map<LinphoneCall*, int64_t> feature_code_calls_;
  std::unordered_map<LinphoneCall*, std::string> feature_code_ids_;
  uint64_t feature_code_sequence_ = 0;
  std::unordered_set<LinphoneCall*> feature_code_connected_;
  bool pending_feature_code_dial_ = false;
  bool feature_code_previous_muted_ = false;
  std::unordered_map<std::string, int64_t> call_started_at_ms_;
  LinphoneCall* notified_incoming_call_ = nullptr;
  LinphoneCall* dnd_declined_incoming_call_ = nullptr;
  std::unordered_map<LinphoneEvent*,
                     std::pair<std::string, std::string>>
      presence_subscriptions_;
  std::unordered_map<LinphoneEvent*, std::string> presence_subscription_ids_;
  std::unordered_map<LinphoneEvent*, int> presence_subscription_generations_;
  std::vector<std::string> desired_presence_targets_;
  std::unordered_set<std::string> desired_presence_set_;
  int desired_presence_generation_ = -1;
  std::unordered_set<std::string> presence_subscription_index_;
  std::string sip_domain_;
  // Second phone line. The app registers it after the primary account; a
  // primary reconfigure clears every account, so the app re-adds it.
  LinphoneAccount* secondary_account_ = nullptr;
  std::string secondary_username_;
  std::string secondary_domain_;
  std::map<LinphoneCall*, std::string> call_account_ids_;
  // Set while an outgoing call is being created: Linphone may report the
  // call's first state before the call object is returned to us.
  std::string pending_call_account_id_;
  // Phone-system Do Not Disturb watchers sent from the second line (every
  // other subscription, including all busy lamps, belongs to the first line).
  std::unordered_set<LinphoneEvent*> secondary_presence_events_;
  std::string sip_instance_id_;
  std::string ringtone_source_path_;
  std::string waiting_tone_path_;
  ULONGLONG next_waiting_alert_ = 0;
  std::string ringback_source_path_;
  LinphonePlayer* ringback_player_ = nullptr;
  LinphonePlayer* waiting_preview_player_ = nullptr;
  std::string ringback_card_;
  int ringback_level_ = 45;
  int call_audio_level_ = 70;
  int applied_media_level_ = -1;
  ULONGLONG next_ringback_cycle_ = 0;
  std::string last_ringback_decision_;
  ULONGLONG preview_ends_at_ = 0;
  std::vector<std::wstring> tone_files_;
  std::mutex core_mutex_;
  ComPtr<IAudioClient> audio_test_client_;
  ComPtr<IAudioCaptureClient> audio_test_capture_;
  ComPtr<IAudioMeterInformation> audio_test_meter_;
  bool first_iterate_completed_ = false;
  bool device_dnd_enabled_ = false;
  bool microphone_muted_ = false;
  std::atomic<bool> iterate_running_{false};
  std::thread iterate_thread_;
  std::unique_ptr<flutter::MethodChannel<EncodableValue>> method_channel_;
  std::unique_ptr<flutter::EventChannel<EncodableValue>> registration_channel_;
  std::unique_ptr<flutter::EventChannel<EncodableValue>> call_channel_;
  std::unique_ptr<flutter::EventChannel<EncodableValue>> message_channel_;
  std::unique_ptr<flutter::EventChannel<EncodableValue>> presence_channel_;
  std::unique_ptr<EventSink> registration_sink_;
  std::unique_ptr<EventSink> call_sink_;
  std::unique_ptr<EventSink> message_sink_;
  std::unique_ptr<EventSink> presence_sink_;
  std::vector<EncodableMap> detached_call_events_;
  // Keep last: it is created after, and stopped before, everything it reaches.
  std::unique_ptr<HeadsetCallControl> headset_ =
      std::make_unique<HeadsetCallControl>(
          [this](HeadsetAction action) { OnHeadsetAction(action); });
};

LinphoneWindowsBridge::Impl* LinphoneWindowsBridge::Impl::active_impl_ =
    nullptr;

LinphoneWindowsBridge::LinphoneWindowsBridge(flutter::BinaryMessenger* messenger,
                                             HWND window)
    : window_(window), impl_(std::make_unique<Impl>(messenger, this)) {}

LinphoneWindowsBridge::~LinphoneWindowsBridge() = default;

bool LinphoneWindowsBridge::ProcessWindowMessage(UINT message) {
  if (message == kLinphoneBridgeEventMessage) {
    DrainPendingEvents();
    return true;
  }
  if (message == kLinphoneIterateMessage) {
    impl_->Iterate();
    return true;
  }
  return false;
}

void LinphoneWindowsBridge::EnqueueEvent(std::string stream,
                                         EncodableMap payload) {
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    pending_events_.push_back(PendingEvent{std::move(stream), std::move(payload)});
  }
  if (window_ != nullptr) {
    PostMessage(window_, kLinphoneBridgeEventMessage, 0, 0);
  }
}

void LinphoneWindowsBridge::DrainPendingEvents() {
  std::vector<PendingEvent> events;
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    events.swap(pending_events_);
  }
  for (const auto& event : events) {
    impl_->SendEvent(event.stream, event.payload);
  }
}

void LinphoneWindowsBridge::ShowIncomingCallNotification(
    const std::string& caller) {
  if (window_ == nullptr) {
    return;
  }

  // The SIP core remains alive while the main window is hidden in the tray.
  // A taskbar flash or legacy balloon alone is not a reliable call surface:
  // restore the existing Flutter window so its incoming-call route can render.
  const bool was_hidden = !IsWindowVisible(window_) || IsIconic(window_);
  if (was_hidden) {
    ShowWindow(window_, SW_RESTORE);
    SetWindowPos(window_, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(window_);
    TraceNative("Incoming call restored desktop window");
  }

  FLASHWINFO flash{};
  flash.cbSize = sizeof(flash);
  flash.hwnd = window_;
  flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
  FlashWindowEx(&flash);

  NOTIFYICONDATA notification{};
  notification.cbSize = sizeof(notification);
  notification.hWnd = window_;
  notification.uID = kVoipCloudTrayIconId;
  notification.uFlags = NIF_INFO;
  // Do not use NIIF_RESPECT_QUIET_TIME for a real-time incoming call. Windows
  // discards (rather than queues) balloons suppressed by that flag.
  // Linphone owns the looping call ringtone. Keep the Windows notification
  // visual-only so a one-shot system sound cannot overlap or mask it.
  notification.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_NOSOUND;
  wcscpy_s(notification.szInfoTitle, L"Incoming VoipCloud call");
  const auto caller_wide = Utf8ToWide(caller);
  wcsncpy_s(notification.szInfo, caller_wide.c_str(), _TRUNCATE);
  const bool notification_posted =
      Shell_NotifyIcon(NIM_MODIFY, &notification) == TRUE;
  TraceNative(notification_posted
                  ? "Incoming call tray fallback posted"
                  : "Incoming call tray fallback unavailable");
}

void LinphoneWindowsBridge::ClearIncomingCallNotification() {
  if (window_ == nullptr) {
    return;
  }
  FLASHWINFO flash{};
  flash.cbSize = sizeof(flash);
  flash.hwnd = window_;
  flash.dwFlags = FLASHW_STOP;
  FlashWindowEx(&flash);

  // Clear a balloon immediately on CANCEL/decline/answer so stale incoming
  // call presentation cannot outlive the authoritative Linphone call.
  NOTIFYICONDATA notification{};
  notification.cbSize = sizeof(notification);
  notification.hWnd = window_;
  notification.uID = kVoipCloudTrayIconId;
  notification.uFlags = NIF_INFO;
  notification.szInfo[0] = L'\0';
  notification.szInfoTitle[0] = L'\0';
  Shell_NotifyIcon(NIM_MODIFY, &notification);
}

void LinphoneWindowsBridge::SetAppBadgeCount(int raw_count) {
  app_badge_count_ = std::max(raw_count, 0);
  ReapplyAppBadge();
}

void LinphoneWindowsBridge::ReapplyAppBadge() {
  if (window_ == nullptr) {
    return;
  }
  ITaskbarList3* taskbar = nullptr;
  const HRESULT created = CoCreateInstance(
      CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
      IID_PPV_ARGS(&taskbar));
  if (FAILED(created) || taskbar == nullptr) {
    TraceNative("App badge taskbar interface unavailable");
    return;
  }
  if (FAILED(taskbar->HrInit())) {
    taskbar->Release();
    TraceNative("App badge taskbar initialization failed");
    return;
  }

  const int count = app_badge_count_;
  HICON icon = count == 0 ? nullptr : CreateBadgeOverlayIcon(count);
  const std::wstring description =
      count == 0 ? L"" : std::to_wstring(count) + L" unread items";
  const HRESULT applied =
      taskbar->SetOverlayIcon(window_, icon, description.c_str());
  if (FAILED(applied)) TraceNative("App badge taskbar overlay failed");
  taskbar->Release();
  if (icon != nullptr) {
    DestroyIcon(icon);
  }
}
