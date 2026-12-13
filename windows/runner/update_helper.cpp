#include <windows.h>
#include <bcrypt.h>
#include <msi.h>
#include <shellapi.h>
#include <softpub.h>
#include <wintrust.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <string>
#include <vector>

#include "update_signers.h"

namespace {
constexpr LONGLONG kMaximumInstallerBytes = 128LL * 1024 * 1024;
// Room needed on top of three times the installer: the installer, Windows'
// cached copy of it, the old files kept for rollback, and some slack.
constexpr ULONGLONG kExtraFreeBytes = 256ULL * 1024 * 1024;
// UpgradeCode of the per-user package (the earlier all-users package used
// 8D72D853-EE12-4E7E-A33C-9C1777F99F35).
constexpr wchar_t kUpgradeCode[] = L"{E2181867-3B59-4A2D-A3E5-C9BC6ED2C588}";
// A new version that stops this soon after it starts is treated as broken.
constexpr DWORD kStartupCheckMs = 20000;

std::wstring ToHex(const UCHAR* data, size_t size) {
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring hex;
  for (size_t i = 0; i < size; ++i) {
    hex += digits[data[i] >> 4];
    hex += digits[data[i] & 0x0f];
  }
  return hex;
}

// SHA-256 of an open file, read from the start.
bool Sha256OfFile(HANDLE file, std::wstring* hex) {
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
      size.QuadPart > kMaximumInstallerBytes ||
      SetFilePointer(file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
    return false;
  }
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::array<UCHAR, 32> digest{};
  bool valid = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                           nullptr, 0) >= 0;
  if (valid) valid = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0,
                                      0) >= 0;
  std::array<UCHAR, 65536> buffer{};
  while (valid) {
    DWORD count = 0;
    if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()),
                  &count, nullptr)) {
      valid = false;
      break;
    }
    if (count == 0) break;
    valid = BCryptHashData(hash, buffer.data(), count, 0) >= 0;
  }
  if (valid) valid = BCryptFinishHash(hash, digest.data(),
                                      static_cast<ULONG>(digest.size()), 0) >= 0;
  if (hash) BCryptDestroyHash(hash);
  if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  if (valid) *hex = ToHex(digest.data(), digest.size());
  return valid;
}

bool Sha256OfBytes(const BYTE* data, DWORD size, std::wstring* hex) {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  std::array<UCHAR, 32> digest{};
  bool valid = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM,
                                           nullptr, 0) >= 0;
  if (valid) valid = BCryptHash(algorithm, nullptr, 0, const_cast<PUCHAR>(data),
                                size, digest.data(),
                                static_cast<ULONG>(digest.size())) >= 0;
  if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  if (valid) *hex = ToHex(digest.data(), digest.size());
  return valid;
}

bool EqualsIgnoreCase(const std::wstring& left, const std::wstring& right) {
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i) {
    if (towlower(left[i]) != towlower(right[i])) return false;
  }
  return true;
}

// Opens an installer so that nobody can change or replace it until the handle
// is closed. The checksum and the signature are checked while it is held, so
// what Windows later installs (as administrator) is what was checked.
HANDLE LockFile(const std::wstring& path) {
  return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// True when the installer's signature is intact and its signer certificate is
// one of the pinned ones. With nothing pinned the signature is not required.
bool SignerApproved(const std::wstring& path) {
  if (kApprovedSignerSha256[0] == nullptr) return true;
  WINTRUST_FILE_INFO file_info{};
  file_info.cbStruct = sizeof(file_info);
  file_info.pcwszFilePath = path.c_str();
  WINTRUST_DATA data{};
  data.cbStruct = sizeof(data);
  data.dwUIChoice = WTD_UI_NONE;
  data.fdwRevocationChecks = WTD_REVOKE_NONE;
  data.dwUnionChoice = WTD_CHOICE_FILE;
  data.pFile = &file_info;
  data.dwStateAction = WTD_STATEACTION_VERIFY;
  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  const LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE),
                                     &action, &data);
  bool approved = false;
  // A self-signed or privately issued certificate ends in an untrusted root.
  // That is fine here because the signer is pinned below; a changed file
  // reports a bad digest instead and is refused.
  if (status == 0 ||
      static_cast<DWORD>(status) == static_cast<DWORD>(CERT_E_UNTRUSTEDROOT)) {
    CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(
        data.hWVTStateData);
    CRYPT_PROVIDER_SGNR* signer =
        provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0)
                 : nullptr;
    CRYPT_PROVIDER_CERT* leaf =
        signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
    std::wstring fingerprint;
    if (leaf && leaf->pCert &&
        Sha256OfBytes(leaf->pCert->pbCertEncoded, leaf->pCert->cbCertEncoded,
                      &fingerprint)) {
      for (const wchar_t* const* pinned = kApprovedSignerSha256; *pinned;
           ++pinned) {
        if (EqualsIgnoreCase(fingerprint, *pinned)) approved = true;
      }
    }
  }
  data.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
  return approved;
}

bool HasFreeSpace(const std::wstring& path, ULONGLONG needed) {
  std::array<wchar_t, MAX_PATH + 1> root{};
  if (!GetVolumePathNameW(path.c_str(), root.data(),
                          static_cast<DWORD>(root.size()))) {
    return true;  // Cannot tell: let Windows Installer decide.
  }
  ULARGE_INTEGER available{};
  if (!GetDiskFreeSpaceExW(root.data(), &available, nullptr, nullptr)) {
    return true;
  }
  return available.QuadPart >= needed;
}

std::wstring FolderOf(const std::wstring& path) {
  const auto separator = path.find_last_of(L"\\/");
  return separator == std::wstring::npos ? std::wstring()
                                         : path.substr(0, separator);
}

void ReopenApp(const wchar_t* app) {
  ShellExecuteW(nullptr, L"open", app, nullptr, nullptr, SW_SHOWNORMAL);
}

// Starts the app and reports whether it is still running after the check
// window. A new version that crashes at start does not survive this.
bool StartAndStaysRunning(const wchar_t* app) {
  SHELLEXECUTEINFOW execute{};
  execute.cbSize = sizeof(execute);
  execute.fMask = SEE_MASK_NOCLOSEPROCESS;
  execute.lpFile = app;
  execute.nShow = SW_SHOWNORMAL;
  if (!ShellExecuteExW(&execute) || !execute.hProcess) return false;
  const DWORD wait = WaitForSingleObject(execute.hProcess, kStartupCheckMs);
  CloseHandle(execute.hProcess);
  return wait == WAIT_TIMEOUT;
}

bool WaitForAppExit(DWORD pid) {
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
  const DWORD wait = WaitForSingleObject(process, 120000);
  CloseHandle(process);
  return wait == WAIT_OBJECT_0;
}

std::wstring SystemMsiexec() {
  std::array<wchar_t, MAX_PATH + 1> directory{};
  const UINT length = GetSystemDirectoryW(directory.data(),
                                          static_cast<UINT>(directory.size()));
  if (length == 0 || length >= static_cast<UINT>(directory.size())) return {};
  return std::wstring(directory.data(), length) + L"\\msiexec.exe";
}

bool RunProcess(const std::wstring& command, DWORD* exit_code) {
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
    return false;
  }
  CloseHandle(process.hThread);
  const bool done = WaitForSingleObject(process.hProcess, INFINITE) ==
                        WAIT_OBJECT_0 &&
                    GetExitCodeProcess(process.hProcess, exit_code);
  CloseHandle(process.hProcess);
  return done;
}

bool RunMsiexec(const std::wstring& parameters, DWORD* exit_code) {
  const auto msiexec = SystemMsiexec();
  if (msiexec.empty()) return false;
  // VoipCloud is installed per user, so the installer runs as the current
  // user: no administrator approval and no elevation prompt.
  return RunProcess(L"\"" + msiexec + L"\" " + parameters, exit_code);
}

bool Install(const std::wstring& msi, const std::wstring& log,
             DWORD* exit_code) {
  return RunMsiexec(std::wstring(L"/i \"") + msi + L"\" /passive /norestart "
                        L"/L*V \"" + log + L"\"",
                    exit_code);
}

// The product code of the installed VoipCloud, if any.
bool InstalledProductCode(std::wstring* code) {
  std::array<wchar_t, 39> product{};
  if (MsiEnumRelatedProductsW(kUpgradeCode, 0, 0, product.data()) !=
      ERROR_SUCCESS) {
    return false;
  }
  *code = product.data();
  return true;
}

// Keeps the installed version's own installer (Windows caches one per
// installed product) so the update can be undone. The copy is locked and
// checked against the cached original, which only administrators can change.
struct Previous {
  std::wstring product_code;
  std::wstring package;
  HANDLE lock = INVALID_HANDLE_VALUE;
  ~Previous() {
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
  }
};

bool SavePrevious(const std::wstring& folder, Previous* previous) {
  if (!InstalledProductCode(&previous->product_code)) return false;
  std::array<wchar_t, MAX_PATH + 1> cached{};
  DWORD size = static_cast<DWORD>(cached.size());
  if (MsiGetProductInfoW(previous->product_code.c_str(),
                         INSTALLPROPERTY_LOCALPACKAGE, cached.data(),
                         &size) != ERROR_SUCCESS) {
    return false;
  }
  const std::wstring target = folder + L"\\VoipCloud-previous.msi";
  SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
  DeleteFileW(target.c_str());
  if (!CopyFileW(cached.data(), target.c_str(), TRUE)) return false;
  HANDLE original = LockFile(cached.data());
  previous->lock = LockFile(target);
  std::wstring expected, actual;
  const bool same = original != INVALID_HANDLE_VALUE &&
                    previous->lock != INVALID_HANDLE_VALUE &&
                    Sha256OfFile(original, &expected) &&
                    Sha256OfFile(previous->lock, &actual) &&
                    expected == actual;
  if (original != INVALID_HANDLE_VALUE) CloseHandle(original);
  if (!same) return false;
  previous->package = target;
  return true;
}

// Puts the previous version back. When the new version is still installed it
// is removed first, because Windows Installer refuses to install an older
// version over a newer one.
bool RestorePrevious(const Previous& previous, const std::wstring& log) {
  std::wstring current;
  DWORD exit_code = 0;
  if (InstalledProductCode(&current) && current != previous.product_code) {
    if (!RunMsiexec(L"/x " + current + L" /passive /norestart", &exit_code) ||
        (exit_code != ERROR_SUCCESS &&
         exit_code != ERROR_SUCCESS_REBOOT_REQUIRED)) {
      return false;
    }
  }
  if (MsiQueryProductStateW(previous.product_code.c_str()) ==
      INSTALLSTATE_DEFAULT) {
    return true;
  }
  return Install(previous.package, log, &exit_code) &&
         (exit_code == ERROR_SUCCESS ||
          exit_code == ERROR_SUCCESS_REBOOT_REQUIRED);
}

// One line saying what the helper decided after a failed install, so a rollback
// can be explained afterwards.
void WriteDecisionLog(const std::wstring& path, bool can_roll_back,
                      bool intact, int state) {
  const std::string text =
      std::string("previous version saved: ") + (can_roll_back ? "yes" : "no") +
      "\nprevious version still installed: " + (intact ? "yes" : "no") +
      "\nproduct state: " + std::to_string(state) +
      "\nreinstall needed: " + (intact ? "no" : "yes") + "\n";
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written,
            nullptr);
  CloseHandle(file);
}

void ShowError(const wchar_t* message) {
  MessageBoxW(nullptr, message, L"VoipCloud update", MB_OK | MB_ICONERROR);
}
}  // namespace

int ManualUpdate(wchar_t** args) {
  wchar_t* end = nullptr;
  const unsigned long pid = wcstoul(args[1], &end, 10);
  if (!pid || !end || *end != L'\0') return 1;
  const std::wstring msi(args[2]);
  const std::wstring digest(args[3]);
  const std::wstring app(args[4]);
  const std::wstring log = msi + L".install.log";

  if (!WaitForAppExit(static_cast<DWORD>(pid))) {
    ShowError(L"VoipCloud did not close. The update was not installed.");
    return 2;
  }

  // Hold the installer so it cannot change after it has been checked.
  HANDLE installer = LockFile(msi);
  std::wstring actual;
  LARGE_INTEGER installer_size{};
  if (installer == INVALID_HANDLE_VALUE || digest.size() != 64 ||
      !Sha256OfFile(installer, &actual) || !EqualsIgnoreCase(actual, digest) ||
      !GetFileSizeEx(installer, &installer_size)) {
    if (installer != INVALID_HANDLE_VALUE) CloseHandle(installer);
    ShowError(L"The update file did not pass verification. It was not installed.");
    ReopenApp(app.c_str());
    return 3;
  }
  if (!SignerApproved(msi)) {
    CloseHandle(installer);
    ShowError(L"The update is not signed by ThinkSwift. It was not installed.");
    ReopenApp(app.c_str());
    return 6;
  }

  const ULONGLONG needed =
      static_cast<ULONGLONG>(installer_size.QuadPart) * 3 + kExtraFreeBytes;
  if (!HasFreeSpace(app, needed) || !HasFreeSpace(msi, needed)) {
    CloseHandle(installer);
    ShowError(L"There is not enough free disk space to install the update. "
              L"Free up some space and try again. VoipCloud will reopen.");
    ReopenApp(app.c_str());
    return 7;
  }

  Previous previous;
  const bool can_roll_back = SavePrevious(FolderOf(msi), &previous);

  DWORD exit_code = 0;
  const bool ran = Install(msi, log, &exit_code);
  const bool succeeded =
      ran && (exit_code == ERROR_SUCCESS ||
              exit_code == ERROR_SUCCESS_REBOOT_REQUIRED);
  if (!succeeded) {
    // Windows Installer undoes a failed install by itself. Make sure the old
    // version really is back, and put it back if it is not.
    // Windows Installer may still be finishing its own undo when msiexec
    // exits, so look for a few seconds before deciding the old version is
    // gone. Reinstalling over a working install is never needed and could
    // make Windows ask for administrator approval.
    int state = 0;
    bool intact = !can_roll_back;
    for (int waited = 0; can_roll_back && !intact && waited <= 15000;
         waited += 500) {
      state = MsiQueryProductStateW(previous.product_code.c_str());
      // After Windows undoes a failed upgrade it can leave the previous
      // version registered as "advertised" while all its files are back and
      // it runs normally. Reinstalling that would ask Windows for
      // administrator approval, so a present program file is enough.
      const bool files_present =
          GetFileAttributesW(app.c_str()) != INVALID_FILE_ATTRIBUTES;
      intact = state == INSTALLSTATE_DEFAULT ||
               (state == INSTALLSTATE_ADVERTISED && files_present &&
                waited >= 3000);
      if (!intact) Sleep(500);
    }
    WriteDecisionLog(msi + L".decision.log", can_roll_back, intact, state);
    if (!intact) RestorePrevious(previous, msi + L".rollback.log");
    CloseHandle(installer);
    const std::wstring message =
        ran ? L"Windows could not install the update (code " +
                  std::to_wstring(exit_code) + L"). The previous version was "
                  L"kept. VoipCloud will reopen.\n\nInstaller log: " + log
            : L"Windows could not start the installer. VoipCloud will reopen.";
    ShowError(message.c_str());
    ReopenApp(app.c_str());
    return ran ? 5 : 4;
  }

  if (!StartAndStaysRunning(app.c_str())) {
    // The new version closed straight after starting: go back to the old one.
    if (can_roll_back && RestorePrevious(previous, msi + L".rollback.log")) {
      CloseHandle(installer);
      ShowError(L"The new version did not start, so the previous version was "
                L"restored. Please contact support if this keeps happening.");
      ReopenApp(app.c_str());
      return 8;
    }
    CloseHandle(installer);
    if (can_roll_back) {
      ShowError(L"The new version did not start and the previous version could "
                L"not be restored. Please reinstall VoipCloud.");
      return 9;
    }
    return 8;
  }
  CloseHandle(installer);
  if (exit_code == ERROR_SUCCESS_REBOOT_REQUIRED) {
    MessageBoxW(nullptr,
                L"The update was installed. Windows needs a restart to finish it.",
                L"VoipCloud update", MB_OK | MB_ICONINFORMATION);
  }
  return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, wchar_t*, int) {
  int argc = 0;
  wchar_t** args = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!args) return 1;
  // Arguments: process id, installer, SHA-256, installed app.
  const int result = argc == 5 ? ManualUpdate(args) : 1;
  LocalFree(args);
  return result;
}
