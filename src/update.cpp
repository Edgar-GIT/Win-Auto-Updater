#include "update.hpp"
#include "com_ptr.hpp"
#include "textio.hpp"

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <initguid.h>
#include <wuapi.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

// Official WUAPI callback IIDs (from wuapi.idl). Previous builds used wrong GUIDs,
// so QueryInterface failed and BeginDownload/BeginInstall could not start.
DEFINE_GUID(IID_IDownloadProgressChangedCallback, 0x8c3f1cdd, 0x6173, 0x4591, 0xae, 0xbd,
            0xa5, 0x6a, 0x53, 0xca, 0x77, 0xc1);
DEFINE_GUID(IID_IDownloadCompletedCallback, 0x77254866, 0x9f5b, 0x4c8e, 0xb9, 0xe2, 0xc7,
            0x7a, 0x85, 0x30, 0xd6, 0x4b);
DEFINE_GUID(IID_IInstallationProgressChangedCallback, 0xe01402d5, 0xf8da, 0x43ba, 0xa0, 0x12,
            0x38, 0x89, 0x4b, 0xd0, 0x48, 0xf1);
DEFINE_GUID(IID_IInstallationCompletedCallback, 0x45f4f6f3, 0xd602, 0x4f98, 0x9a, 0x8a, 0x3e,
            0xfa, 0x15, 0x2a, 0xd2, 0xd3);

// Coclass GUID (NOT the interface IID 07F7438C-...). Using the IID as CLSID was
// causing CoCreateInstance to fail every time, then falling back to Copy().
// Automatic Updates coclass / IAutomaticUpdates (wuapi.idl).
DEFINE_GUID(kClsidAutoUpdate, 0xbfe18e9c, 0x6d87, 0x4450, 0xb3, 0x7c, 0xe0, 0x2f, 0x0b, 0x37, 0x38,
            0x03);
DEFINE_GUID(kIidAutomaticUpdates, 0x673425bf, 0xc082, 0x4c7c, 0xbd, 0xfd, 0x56, 0x94, 0x64, 0xb8,
            0xe0, 0xce);

DEFINE_GUID(CLSID_UpdateCollection, 0x13639463, 0x00db, 0x4646, 0x80, 0x3d, 0x52, 0x80, 0x26,
            0x14, 0x0d, 0x88);

// Shared IUnknown + Invoke layout for all four WUA callback interfaces.
typedef struct {
    HRESULT(STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG(STDMETHODCALLTYPE* AddRef)(void*);
    ULONG(STDMETHODCALLTYPE* Release)(void*);
    HRESULT(STDMETHODCALLTYPE* Invoke)(void*, void*, void*);
} CallbackVtbl;

struct CallbackObj {
    CallbackVtbl* lpVtbl;
    LONG refCount;
};

HRESULT STDMETHODCALLTYPE callbackQI(void* self, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IDownloadProgressChangedCallback) ||
        IsEqualGUID(riid, IID_IDownloadCompletedCallback) ||
        IsEqualGUID(riid, IID_IInstallationProgressChangedCallback) ||
        IsEqualGUID(riid, IID_IInstallationCompletedCallback)) {
        *ppv = self;
        static_cast<CallbackObj*>(self)->lpVtbl->AddRef(self);
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE callbackAddRef(void* self) {
    return InterlockedIncrement(&static_cast<CallbackObj*>(self)->refCount);
}

ULONG STDMETHODCALLTYPE callbackRelease(void* self) {
    LONG r = InterlockedDecrement(&static_cast<CallbackObj*>(self)->refCount);
    if (r == 0) {
        delete static_cast<CallbackObj*>(self);
    }
    return static_cast<ULONG>(r);
}

HRESULT STDMETHODCALLTYPE callbackInvoke(void*, void*, void*) {
    return S_OK;
}

CallbackVtbl g_callbackVtbl = {callbackQI, callbackAddRef, callbackRelease, callbackInvoke};

CallbackObj* makeCallback() {
    return new CallbackObj{&g_callbackVtbl, 1};
}

constexpr const wchar_t* kSearchCriteria = L"IsInstalled=0 and IsHidden=0";
// Same search limited to one kind of update. WUA classifies every update as
// either software (Windows, Office, Defender, .NET, ...) or a hardware driver.
constexpr const wchar_t* kSoftwareCriteria = L"IsInstalled=0 and IsHidden=0 and Type='Software'";
constexpr const wchar_t* kDriverCriteria = L"IsInstalled=0 and IsHidden=0 and Type='Driver'";
constexpr int kAsyncPollMs = 250;
constexpr int kAsyncTimeoutMinutes = 180;

long collectionCount(IUpdateCollection* collection) {
    if (!collection) {
        return 0;
    }
    LONG count = 0;
    if (FAILED(collection->get_Count(&count))) {
        return 0;
    }
    return count;
}

std::wstring updateTitle(IUpdate* update) {
    if (!update) {
        return L"Update";
    }
    BStr title;
    if (FAILED(update->get_Title(title.put())) || !title) {
        return L"Update";
    }
    return std::wstring(title.get());
}

std::wstring updateTitle(IUpdateCollection* collection, LONG index) {
    if (!collection || index < 0) {
        return L"Update";
    }
    ComPtr<IUpdate> update;
    if (FAILED(collection->get_Item(index, update.put())) || !update) {
        return L"Update";
    }
    return updateTitle(update.get());
}

std::wstring formatHresult(LONG hr) {
    wchar_t buffer[32]{};
    swprintf(buffer, 32, L"0x%08X", static_cast<unsigned long>(hr));
    return buffer;
}

std::wstring describeHresult(HRESULT hr) {
    switch (static_cast<ULONG>(hr)) {
        case 0x8001010E:  // RPC_E_WRONG_THREAD
            return L"Wrong COM thread/apartment";
        case 0x800401F0:  // CO_E_NOTINITIALIZED
            return L"COM not initialized";
        case 0x8007000E:  // E_OUTOFMEMORY
            return L"Out of memory";
        case 0x8024000C:  // WU_E_NO_UPDATE
            return L"No updates in collection";
        case 0x80240016:  // WU_E_INSTALL_NOT_ALLOWED
            return L"Install not allowed (reboot may be pending)";
        case 0x80240017:  // WU_E_NOT_APPLICABLE
            return L"Update not applicable";
        case 0x8024001E:  // WU_E_SERVICE_STOP
            return L"Windows Update service stopped";
        case 0x80240022:  // WU_E_ALL_UPDATES_FAILED
            return L"Operation failed for all updates";
        case 0x8024002E:  // WU_E_WU_DISABLED
            return L"Access to an unmanaged server is not allowed";
        case 0x80070643:  // ERROR_INSTALL_FAILURE
            return L"Fatal error during installation";
        case 0x80070652:  // ERROR_INSTALL_ALREADY_RUNNING
            return L"Another installation is already in progress";
        case 0x8024402C:  // WU_E_PT_WINHTTP_NAME_NOT_RESOLVED
            return L"Network name could not be resolved";
        default:
            return L"";
    }
}

std::wstring formatError(HRESULT hr) {
    const std::wstring code = formatHresult(hr);
    const std::wstring detail = describeHresult(hr);
    if (detail.empty()) {
        return code;
    }
    return code + L" — " + detail;
}

std::wstring operationResultName(OperationResultCode code) {
    switch (code) {
        case orcNotStarted:
            return L"NotStarted";
        case orcInProgress:
            return L"InProgress";
        case orcSucceeded:
            return L"Succeeded";
        case orcSucceededWithErrors:
            return L"SucceededWithErrors";
        case orcFailed:
            return L"Failed";
        case orcAborted:
            return L"Aborted";
        default:
            return L"Unknown";
    }
}

bool acceptEula(IUpdate* update) {
    if (!update) {
        return false;
    }
    VARIANT_BOOL accepted = VARIANT_FALSE;
    if (SUCCEEDED(update->get_EulaAccepted(&accepted)) && accepted == VARIANT_TRUE) {
        return true;
    }
    return SUCCEEDED(update->AcceptEula());
}

std::wstring toLower(std::wstring value) {
    for (wchar_t& c : value) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return value;
}

bool titleLooksLikeDefender(std::wstring_view title) {
    const std::wstring lower = toLower(std::wstring(title));
    static const wchar_t* patterns[] = {
        L"definition update",
        L"defender",
        L"antimalware",
        L"anti-malware",
        L"security intelligence",
        L"malware protection",
        L"virus definition",
        L"platform update for microsoft defender",
        L"smartscreen",
        L"windows defender antivirus",
        L"microsoft defender antivirus",
    };
    for (const wchar_t* pattern : patterns) {
        if (lower.find(pattern) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

bool categoryLooksLikeDefender(IUpdate* update) {
    if (!update) {
        return false;
    }

    ComPtr<ICategoryCollection> categories;
    if (FAILED(update->get_Categories(categories.put())) || !categories) {
        return false;
    }

    LONG count = 0;
    if (FAILED(categories->get_Count(&count)) || count <= 0) {
        return false;
    }

    for (LONG i = 0; i < count; ++i) {
        ComPtr<ICategory> category;
        if (FAILED(categories->get_Item(i, category.put())) || !category) {
            continue;
        }

        BStr name;
        if (SUCCEEDED(category->get_Name(name.put())) && name) {
            const std::wstring lower = toLower(name.get());
            if (lower.find(L"definition") != std::wstring::npos ||
                lower.find(L"defender") != std::wstring::npos ||
                lower.find(L"antivirus") != std::wstring::npos ||
                lower.find(L"anti-virus") != std::wstring::npos) {
                return true;
            }
        }
    }
    return false;
}

// Microsoft Defender updates (definitions KB2267602, platform KB4052623, ...).
// They are ordinary Windows Update entries and CAN be installed through WUA; they
// only need a more forgiving path because definitions are superseded several
// times a day, so a search result can go stale between search and install.
bool isDefenderRelatedUpdate(IUpdate* update, std::wstring_view title) {
    return titleLooksLikeDefender(title) || categoryLooksLikeDefender(update);
}

// Definitions (as opposed to the platform/engine package) can also be refreshed
// by Defender's own updater, MpCmdRun.exe -SignatureUpdate.
bool titleLooksLikeDefinitions(std::wstring_view title) {
    const std::wstring lower = toLower(std::wstring(title));
    static const wchar_t* patterns[] = {
        L"definition update", L"security intelligence", L"virus definition", L"kb2267602",
        L"informações de segurança", L"informacoes de seguranca", L"definições", L"definicoes",
    };
    for (const wchar_t* pattern : patterns) {
        if (lower.find(pattern) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

std::filesystem::path findMpCmdRun() {
    std::error_code ec;
    std::filesystem::path best;
    std::filesystem::file_time_type bestTime{};

    // Newest platform build first (ProgramData\Microsoft\Windows Defender\Platform\<ver>).
    wchar_t programData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH) > 0) {
        const auto platform = std::filesystem::path(programData) / L"Microsoft" /
                              L"Windows Defender" / L"Platform";
        if (std::filesystem::is_directory(platform, ec)) {
            for (std::filesystem::directory_iterator it(platform, ec), end; !ec && it != end;
                 it.increment(ec)) {
                const auto candidate = it->path() / L"MpCmdRun.exe";
                std::error_code inner;
                if (!std::filesystem::exists(candidate, inner)) {
                    continue;
                }
                const auto stamp = std::filesystem::last_write_time(it->path(), inner);
                if (best.empty() || (!inner && stamp > bestTime)) {
                    best = candidate;
                    bestTime = stamp;
                }
            }
        }
    }
    if (!best.empty()) {
        return best;
    }

    wchar_t programFiles[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramFiles", programFiles, MAX_PATH) > 0) {
        const auto candidate =
            std::filesystem::path(programFiles) / L"Windows Defender" / L"MpCmdRun.exe";
        if (std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

// Runs a hidden console tool and waits for it. Returns false when it could not
// be started or timed out; exitCode receives the process exit code otherwise.
bool runHiddenTool(const std::filesystem::path& exe, const std::wstring& args, DWORD timeoutMs,
                   DWORD* exitCode) {
    std::wstring command = L"\"" + exe.wstring() + L"\" " + args;
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi) == 0) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    bool finished = wait == WAIT_OBJECT_0;
    if (!finished) {
        TerminateProcess(pi.hProcess, 1);
    } else if (exitCode != nullptr) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        *exitCode = code;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return finished;
}

// Defender's own definition updater. Tries the configured update source first,
// then Microsoft's Malware Protection Center directly (-MMPC).
bool runDefenderSignatureUpdate(std::wstring* detail) {
    const auto tool = findMpCmdRun();
    if (tool.empty()) {
        if (detail) {
            *detail = L"MpCmdRun.exe not found (Microsoft Defender is not installed).";
        }
        return false;
    }

    constexpr DWORD kTimeoutMs = 8 * 60 * 1000;
    const wchar_t* attempts[] = {L"-SignatureUpdate", L"-SignatureUpdate -MMPC"};
    std::wstring lastError;
    for (const wchar_t* args : attempts) {
        DWORD code = 1;
        if (!runHiddenTool(tool, args, kTimeoutMs, &code)) {
            lastError = std::wstring(L"MpCmdRun ") + args + L" could not run or timed out.";
            continue;
        }
        if (code == 0) {
            if (detail) {
                *detail = std::wstring(L"MpCmdRun ") + args + L" succeeded.";
            }
            return true;
        }
        lastError = std::wstring(L"MpCmdRun ") + args + L" failed (" +
                    formatHresult(static_cast<LONG>(code)) + L").";
    }
    if (detail) {
        *detail = lastError;
    }
    return false;
}

bool updateAlreadyDownloaded(IUpdate* update) {
    if (!update) {
        return false;
    }
    VARIANT_BOOL downloaded = VARIANT_FALSE;
    if (FAILED(update->get_IsDownloaded(&downloaded))) {
        return false;
    }
    return downloaded == VARIANT_TRUE;
}

// Final-state check used to avoid counting an update as failed when it is, in
// fact, already installed (e.g. a reported error that still applied cleanly).
bool updateIsInstalled(IUpdate* update) {
    if (!update) {
        return false;
    }
    VARIANT_BOOL installed = VARIANT_FALSE;
    if (FAILED(update->get_IsInstalled(&installed))) {
        return false;
    }
    return installed == VARIANT_TRUE;
}

bool resultNeedsReboot(IInstallationResult* result) {
    if (!result) {
        return false;
    }
    VARIANT_BOOL required = VARIANT_FALSE;
    if (FAILED(result->get_RebootRequired(&required))) {
        return false;
    }
    return required == VARIANT_TRUE;
}

bool operationOk(OperationResultCode code) {
    return code == orcSucceeded || code == orcSucceededWithErrors;
}

bool ensureWindowsUpdateService() {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager) {
        return false;
    }

    SC_HANDLE service = OpenServiceW(manager, L"wuauserv", SERVICE_START | SERVICE_QUERY_STATUS);
    if (!service) {
        CloseServiceHandle(manager);
        return false;
    }

    SERVICE_STATUS status{};
    bool running = false;
    if (QueryServiceStatus(service, &status)) {
        running = status.dwCurrentState == SERVICE_RUNNING;
        if (!running && status.dwCurrentState == SERVICE_STOPPED) {
            if (StartServiceW(service, 0, nullptr)) {
                for (int i = 0; i < 30; ++i) {
                    Sleep(1000);
                    if (QueryServiceStatus(service, &status) &&
                        status.dwCurrentState == SERVICE_RUNNING) {
                        running = true;
                        break;
                    }
                }
            }
        } else if (status.dwCurrentState == SERVICE_RUNNING) {
            running = true;
        }
    }

    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return running;
}

bool systemNeedsReboot() {
    HKEY key = nullptr;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing", 0,
                      KEY_READ, &key) == ERROR_SUCCESS) {
        DWORD value = 0;
        DWORD size = sizeof(value);
        const LSTATUS status = RegQueryValueExW(key, L"RebootPending", nullptr, nullptr,
                                                reinterpret_cast<LPBYTE>(&value), &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS) {
            return true;
        }
    }

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager", 0,
                      KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buffer[1]{};
        DWORD size = 0;
        const LSTATUS status = RegQueryValueExW(key, L"PendingFileRenameOperations", nullptr, nullptr,
                                                reinterpret_cast<LPBYTE>(buffer), &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS && size > 0) {
            return true;
        }
    }

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Updates", 0, KEY_READ, &key) ==
        ERROR_SUCCESS) {
        wchar_t buffer[1]{};
        DWORD size = 0;
        const LSTATUS status = RegQueryValueExW(key, L"UpdateExeVolatile", nullptr, nullptr,
                                                reinterpret_cast<LPBYTE>(buffer), &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS && size > 0) {
            return true;
        }
    }

    return false;
}

UpdateEngine::StepOutcome downloadSync(IUpdateDownloader* downloader, IUpdateCollection* collection,
                                       UpdateEngine::ProgressCallback progressCb,
                                       std::wstring_view title) {
    UpdateEngine::StepOutcome outcome;

    downloader->put_Updates(collection);
    downloader->put_Priority(dpHigh);
    downloader->put_IsForced(VARIANT_TRUE);

    progressCb(title, 5);

    ComPtr<IDownloadResult> result;
    HRESULT hr = downloader->Download(result.put());
    if (FAILED(hr) || !result) {
        outcome.detail = L"Download failed (" + formatError(hr) + L").";
        return outcome;
    }

    OperationResultCode code = orcNotStarted;
    result->get_ResultCode(&code);

    ComPtr<IUpdateDownloadResult> updateResult;
    if (SUCCEEDED(result->GetUpdateResult(0, updateResult.put())) && updateResult) {
        LONG updateHr = 0;
        OperationResultCode updateCode = orcNotStarted;
        updateResult->get_HResult(&updateHr);
        updateResult->get_ResultCode(&updateCode);
        if (!operationOk(updateCode)) {
            outcome.detail = L"Download failed: " + operationResultName(updateCode) + L" (" +
                             formatError(updateHr) + L").";
            return outcome;
        }
    } else if (!operationOk(code)) {
        LONG overallHr = 0;
        result->get_HResult(&overallHr);
        outcome.detail = L"Download failed: " + operationResultName(code) + L" (" +
                         formatError(overallHr) + L").";
        return outcome;
    }

    progressCb(title, 100);
    outcome.ok = true;
    return outcome;
}

UpdateEngine::StepOutcome downloadWithProgress(IUpdateSession* session, IUpdateCollection* collection,
                                               UpdateEngine::ProgressCallback progressCb,
                                               std::wstring_view title) {
    UpdateEngine::StepOutcome outcome;

    ComPtr<IUpdateDownloader> downloader;
    HRESULT hr = session->CreateUpdateDownloader(downloader.put());
    if (FAILED(hr) || !downloader) {
        outcome.detail = L"Failed to create downloader (" + formatError(hr) + L").";
        return outcome;
    }

    downloader->put_Updates(collection);
    downloader->put_Priority(dpHigh);
    downloader->put_IsForced(VARIANT_TRUE);

    ComPtr<IDownloadJob> job;
    VARIANT state{};
    state.vt = VT_EMPTY;

    ComPtr<IUnknown> progressCB(reinterpret_cast<IUnknown*>(makeCallback()));
    ComPtr<IUnknown> completeCB(reinterpret_cast<IUnknown*>(makeCallback()));

    hr = downloader->BeginDownload(progressCB.get(), completeCB.get(), state, job.put());
    if (FAILED(hr) || !job) {
        // BeginDownload failed (often apartment/callback related). Use a fresh
        // downloader for the reliable synchronous path — do not reuse a failed async object.
        ComPtr<IUpdateDownloader> syncDownloader;
        hr = session->CreateUpdateDownloader(syncDownloader.put());
        if (FAILED(hr) || !syncDownloader) {
            outcome.detail = L"Failed to create sync downloader (" + formatError(hr) + L").";
            return outcome;
        }
        return downloadSync(syncDownloader.get(), collection, progressCb, title);
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(kAsyncTimeoutMinutes);

    while (true) {
        if (std::chrono::steady_clock::now() > deadline) {
            job->RequestAbort();
            outcome.detail = L"Download timed out.";
            job->CleanUp();
            return outcome;
        }

        VARIANT_BOOL done = VARIANT_FALSE;
        hr = job->get_IsCompleted(&done);
        if (FAILED(hr)) {
            outcome.detail = L"Download progress query failed (" + formatError(hr) + L").";
            job->CleanUp();
            return outcome;
        }

        ComPtr<IDownloadProgress> dlProgress;
        if (SUCCEEDED(job->GetProgress(dlProgress.put())) && dlProgress) {
            LONG pct = 0;
            if (SUCCEEDED(dlProgress->get_PercentComplete(&pct))) {
                progressCb(title, static_cast<int>(pct));
            }
        }

        if (done == VARIANT_TRUE) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kAsyncPollMs));
    }

    ComPtr<IDownloadResult> result;
    hr = downloader->EndDownload(job.get(), result.put());
    job->CleanUp();

    if (FAILED(hr) || !result) {
        outcome.detail = L"Download EndDownload failed (" + formatError(hr) + L").";
        return outcome;
    }

    OperationResultCode code = orcNotStarted;
    result->get_ResultCode(&code);

    ComPtr<IUpdateDownloadResult> updateResult;
    if (SUCCEEDED(result->GetUpdateResult(0, updateResult.put())) && updateResult) {
        LONG updateHr = 0;
        OperationResultCode updateCode = orcNotStarted;
        updateResult->get_HResult(&updateHr);
        updateResult->get_ResultCode(&updateCode);
        if (!operationOk(updateCode)) {
            outcome.detail = L"Download failed: " + operationResultName(updateCode) + L" (" +
                             formatError(updateHr) + L").";
            return outcome;
        }
    } else if (!operationOk(code)) {
        LONG overallHr = 0;
        result->get_HResult(&overallHr);
        outcome.detail = L"Download failed: " + operationResultName(code) + L" (" +
                         formatError(overallHr) + L").";
        return outcome;
    }

    progressCb(title, 100);
    outcome.ok = true;
    return outcome;
}

UpdateEngine::StepOutcome installSync(IUpdateInstaller* installer, IUpdateCollection* collection,
                                      UpdateEngine::ProgressCallback progressCb,
                                      std::wstring_view title) {
    UpdateEngine::StepOutcome outcome;

    installer->put_Updates(collection);
    installer->put_IsForced(VARIANT_TRUE);
    installer->put_AllowSourcePrompts(VARIANT_FALSE);

    progressCb(title, 5);

    ComPtr<IInstallationResult> result;
    HRESULT hr = installer->Install(result.put());
    if (FAILED(hr) || !result) {
        outcome.detail = L"Install failed (" + formatError(hr) + L").";
        return outcome;
    }

    OperationResultCode code = orcNotStarted;
    result->get_ResultCode(&code);

    ComPtr<IUpdateInstallationResult> updateResult;
    if (SUCCEEDED(result->GetUpdateResult(0, updateResult.put())) && updateResult) {
        LONG updateHr = 0;
        OperationResultCode updateCode = orcNotStarted;
        VARIANT_BOOL reboot = VARIANT_FALSE;
        updateResult->get_HResult(&updateHr);
        updateResult->get_ResultCode(&updateCode);
        updateResult->get_RebootRequired(&reboot);
        if (!operationOk(updateCode)) {
            outcome.detail = L"Install failed: " + operationResultName(updateCode) + L" (" +
                             formatError(updateHr) + L").";
            if (reboot == VARIANT_TRUE || resultNeedsReboot(result.get())) {
                outcome.rebootRequired = true;
            }
            return outcome;
        }
        if (reboot == VARIANT_TRUE || resultNeedsReboot(result.get())) {
            outcome.rebootRequired = true;
        }
    } else if (!operationOk(code)) {
        LONG overallHr = 0;
        result->get_HResult(&overallHr);
        outcome.detail = L"Install failed: " + operationResultName(code) + L" (" +
                         formatError(overallHr) + L").";
        if (resultNeedsReboot(result.get())) {
            outcome.rebootRequired = true;
        }
        return outcome;
    } else if (resultNeedsReboot(result.get())) {
        outcome.rebootRequired = true;
    }

    progressCb(title, 100);
    outcome.ok = true;
    return outcome;
}

UpdateEngine::StepOutcome installWithProgress(IUpdateSession* session, IUpdateCollection* collection,
                                              UpdateEngine::ProgressCallback progressCb,
                                              std::wstring_view title) {
    UpdateEngine::StepOutcome outcome;

    ComPtr<IUpdateInstaller> installer;
    HRESULT hr = session->CreateUpdateInstaller(installer.put());
    if (FAILED(hr) || !installer) {
        outcome.detail = L"Failed to create installer (" + formatError(hr) + L").";
        return outcome;
    }

    installer->put_Updates(collection);
    installer->put_IsForced(VARIANT_TRUE);
    installer->put_AllowSourcePrompts(VARIANT_FALSE);

    VARIANT_BOOL rebootBefore = VARIANT_FALSE;
    if (SUCCEEDED(installer->get_RebootRequiredBeforeInstallation(&rebootBefore)) &&
        rebootBefore == VARIANT_TRUE) {
        outcome.rebootRequired = true;
        outcome.detail = L"Windows requires a restart before this update can be installed.";
        return outcome;
    }

    ComPtr<IInstallationJob> job;
    VARIANT state{};
    state.vt = VT_EMPTY;

    ComPtr<IUnknown> progressCB(reinterpret_cast<IUnknown*>(makeCallback()));
    ComPtr<IUnknown> completeCB(reinterpret_cast<IUnknown*>(makeCallback()));

    hr = installer->BeginInstall(progressCB.get(), completeCB.get(), state, job.put());
    if (FAILED(hr) || !job) {
        ComPtr<IUpdateInstaller> syncInstaller;
        hr = session->CreateUpdateInstaller(syncInstaller.put());
        if (FAILED(hr) || !syncInstaller) {
            outcome.detail = L"Failed to create sync installer (" + formatError(hr) + L").";
            return outcome;
        }
        return installSync(syncInstaller.get(), collection, progressCb, title);
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(kAsyncTimeoutMinutes);

    while (true) {
        if (std::chrono::steady_clock::now() > deadline) {
            job->RequestAbort();
            outcome.detail = L"Install timed out.";
            job->CleanUp();
            return outcome;
        }

        VARIANT_BOOL done = VARIANT_FALSE;
        hr = job->get_IsCompleted(&done);
        if (FAILED(hr)) {
            outcome.detail = L"Install progress query failed (" + formatError(hr) + L").";
            job->CleanUp();
            return outcome;
        }

        ComPtr<IInstallationProgress> instProgress;
        if (SUCCEEDED(job->GetProgress(instProgress.put())) && instProgress) {
            LONG pct = 0;
            if (SUCCEEDED(instProgress->get_PercentComplete(&pct))) {
                progressCb(title, static_cast<int>(pct));
            }
        }

        if (done == VARIANT_TRUE) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kAsyncPollMs));
    }

    ComPtr<IInstallationResult> result;
    hr = installer->EndInstall(job.get(), result.put());
    job->CleanUp();

    if (FAILED(hr) || !result) {
        outcome.detail = L"Install EndInstall failed (" + formatError(hr) + L").";
        return outcome;
    }

    OperationResultCode code = orcNotStarted;
    result->get_ResultCode(&code);

    ComPtr<IUpdateInstallationResult> updateResult;
    if (SUCCEEDED(result->GetUpdateResult(0, updateResult.put())) && updateResult) {
        LONG updateHr = 0;
        OperationResultCode updateCode = orcNotStarted;
        VARIANT_BOOL reboot = VARIANT_FALSE;
        updateResult->get_HResult(&updateHr);
        updateResult->get_ResultCode(&updateCode);
        updateResult->get_RebootRequired(&reboot);
        if (!operationOk(updateCode)) {
            outcome.detail = L"Install failed: " + operationResultName(updateCode) + L" (" +
                             formatError(updateHr) + L").";
            if (reboot == VARIANT_TRUE || resultNeedsReboot(result.get())) {
                outcome.rebootRequired = true;
            }
            return outcome;
        }
        if (reboot == VARIANT_TRUE || resultNeedsReboot(result.get())) {
            outcome.rebootRequired = true;
        }
    } else if (!operationOk(code)) {
        LONG overallHr = 0;
        result->get_HResult(&overallHr);
        outcome.detail = L"Install failed: " + operationResultName(code) + L" (" +
                         formatError(overallHr) + L").";
        if (resultNeedsReboot(result.get())) {
            outcome.rebootRequired = true;
        }
        return outcome;
    } else if (resultNeedsReboot(result.get())) {
        outcome.rebootRequired = true;
    }

    progressCb(title, 100);
    outcome.ok = true;
    return outcome;
}

}  // namespace

bool UpdateEngine::hasPendingRestart(IUpdateSession* session) const {
    log(L"Checking for pending restart via Windows Update Agent API...");

    {
        ComPtr<ISystemInformation> sysInfo;
        HRESULT hr = CoCreateInstance(CLSID_SystemInformation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_ISystemInformation,
                                      reinterpret_cast<void**>(sysInfo.put()));
        if (SUCCEEDED(hr) && sysInfo) {
            VARIANT_BOOL reboot = VARIANT_FALSE;
            hr = sysInfo->get_RebootRequired(&reboot);
            log(L"  ISystemInformation::get_RebootRequired = " +
                std::to_wstring(reboot == VARIANT_TRUE));
            if (SUCCEEDED(hr) && reboot == VARIANT_TRUE) {
                log(L"  -> Pending restart detected (ISystemInformation).");
                return true;
            }
        } else {
            log(L"  ISystemInformation co-create failed: " + formatError(hr));
        }
    }

    {
        ComPtr<IUpdateInstaller> installer;
        HRESULT hr = session->CreateUpdateInstaller(installer.put());
        if (SUCCEEDED(hr) && installer) {
            VARIANT_BOOL rebootRequired = VARIANT_FALSE;
            hr = installer->get_RebootRequiredBeforeInstallation(&rebootRequired);
            log(L"  IUpdateInstaller::get_RebootRequiredBeforeInstallation = " +
                std::to_wstring(rebootRequired == VARIANT_TRUE));
            if (SUCCEEDED(hr) && rebootRequired == VARIANT_TRUE) {
                log(L"  -> Pending restart detected (RebootRequiredBeforeInstallation).");
                return true;
            }
        } else {
            log(L"  IUpdateInstaller create failed: " + formatError(hr));
        }
    }

    log(L"  WUAPI reports no pending restart. Checking system-level indicators...");
    if (systemNeedsReboot()) {
        log(L"  -> Pending restart detected via system-level indicators.");
        return true;
    }

    log(L"  No pending restart detected.");
    return false;
}

ComPtr<IUpdateCollection> UpdateEngine::makeSingleCollection(IUpdate* update) const {
    ComPtr<IUpdateCollection> collection;

    log(L"Creating UpdateCollection...");
    HRESULT hr = E_FAIL;

    // Prefer ProgID — matches Microsoft scripting samples and avoids CLSID/IID mixups.
    CLSID progIdClsid{};
    if (SUCCEEDED(CLSIDFromProgID(L"Microsoft.Update.UpdateColl", &progIdClsid))) {
        hr = CoCreateInstance(progIdClsid, nullptr, CLSCTX_INPROC_SERVER, IID_IUpdateCollection,
                              reinterpret_cast<void**>(collection.put()));
        log(L"CoCreateInstance(ProgID Microsoft.Update.UpdateColl) HRESULT = " + formatError(hr));
    }

    if (FAILED(hr) || !collection) {
        collection.reset();
        hr = CoCreateInstance(CLSID_UpdateCollection, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IUpdateCollection, reinterpret_cast<void**>(collection.put()));
        log(L"CoCreateInstance(CLSID_UpdateCollection) HRESULT = " + formatError(hr));
    }

    if (FAILED(hr) || !collection) {
        log(L"  FAILED: could not create IUpdateCollection.");
        return {};
    }
    if (!update) {
        log(L"  FAILED: Update pointer is null.");
        return {};
    }

    VARIANT_BOOL readOnly = VARIANT_FALSE;
    hr = collection->get_ReadOnly(&readOnly);
    log(L"Collection ReadOnly = " + std::to_wstring(readOnly == VARIANT_TRUE));

    log(L"Adding update...");
    LONG index = 0;
    hr = collection->Add(update, &index);
    log(L"Add HRESULT = " + formatError(hr) + L", index = " + std::to_wstring(index));
    if (FAILED(hr)) {
        log(L"  FAILED: Add update to collection.");
        return {};
    }

    return collection;
}

ComPtr<IUpdateCollection> UpdateEngine::makeCollectionFallback(IUpdateCollection* searchResults,
                                                               LONG updateIndex) const {
    log(L"--- Fallback: creating collection via Copy from search results ---");

    if (!searchResults) {
        log(L"  FAILED: search results collection is null.");
        return {};
    }

    log(L"Creating writable copy of search results collection...");
    ComPtr<IUpdateCollection> copy;
    HRESULT hr = searchResults->Copy(copy.put());
    log(L"Copy HRESULT = " + formatError(hr));
    if (FAILED(hr) || !copy) {
        log(L"  FAILED: Copy of search results.");
        return {};
    }

    VARIANT_BOOL readOnly = VARIANT_FALSE;
    hr = copy->get_ReadOnly(&readOnly);
    log(L"Copy ReadOnly = " + std::to_wstring(readOnly == VARIANT_TRUE));

    LONG count = 0;
    hr = copy->get_Count(&count);
    log(L"Copy item count = " + std::to_wstring(count));

    if (SUCCEEDED(hr) && count > 0) {
        log(L"Removing all items except index " + std::to_wstring(updateIndex) + L"...");
        for (LONG i = count - 1; i >= 0; --i) {
            if (i != updateIndex) {
                copy->RemoveAt(i);
            }
        }
        hr = copy->get_Count(&count);
        log(L"After removal, count = " + std::to_wstring(count));
    }

    return copy;
}

void UpdateEngine::setStatusCallback(StatusCallback callback) {
    statusCallback_ = std::move(callback);
}

void UpdateEngine::setLogCallback(LogCallback callback) {
    logCallback_ = std::move(callback);
}

void UpdateEngine::setProgressCallback(ProgressCallback callback) {
    progressCallback_ = std::move(callback);
}

void UpdateEngine::setStatsCallback(StatsCallback callback) {
    statsCallback_ = std::move(callback);
}

std::wstring UpdateEngine::normalizeTitle(std::wstring_view title) {
    // Lowercase + strip volatile bits (KB ids, YYYY-MM dates, build numbers) so
    // "… Cumulative Update … (KB5046617)" still matches next month's new KB.
    std::wstring out;
    out.reserve(title.size());
    for (wchar_t ch : title) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }

    auto eraseAllRegexLike = [](std::wstring& text, auto eraseOnce) {
        while (eraseOnce(text)) {
        }
    };

    // (kb1234567) or kb1234567
    eraseAllRegexLike(out, [](std::wstring& text) {
        const auto kb = text.find(L"kb");
        if (kb == std::wstring::npos) {
            return false;
        }
        size_t start = kb;
        if (start > 0 && text[start - 1] == L'(') {
            --start;
        }
        size_t end = kb + 2;
        while (end < text.size() && text[end] >= L'0' && text[end] <= L'9') {
            ++end;
        }
        if (end == kb + 2) {
            return false;  // "kb" without digits — leave alone
        }
        if (start < kb && end < text.size() && text[end] == L')') {
            ++end;
        }
        text.erase(start, end - start);
        return true;
    });

    // Leading or embedded YYYY-MM / YYYY-MM-DD (e.g. "2024-11 " or "2024-11-12 ")
    eraseAllRegexLike(out, [](std::wstring& text) {
        for (size_t i = 0; i + 7 <= text.size(); ++i) {
            const bool year = text[i] >= L'0' && text[i] <= L'9' && text[i + 1] >= L'0' &&
                              text[i + 1] <= L'9' && text[i + 2] >= L'0' && text[i + 2] <= L'9' &&
                              text[i + 3] >= L'0' && text[i + 3] <= L'9' && text[i + 4] == L'-' &&
                              text[i + 5] >= L'0' && text[i + 5] <= L'9' && text[i + 6] >= L'0' &&
                              text[i + 6] <= L'9';
            if (!year) {
                continue;
            }
            size_t end = i + 7;
            if (end + 3 <= text.size() && text[end] == L'-' && text[end + 1] >= L'0' &&
                text[end + 1] <= L'9' && text[end + 2] >= L'0' && text[end + 2] <= L'9') {
                end += 3;
            }
            text.erase(i, end - i);
            return true;
        }
        return false;
    });

    // Version / build numbers: any number with a dot in it, on its own or with a
    // "v" prefix — 10.0.26100.2454, (26100.2894), v5.130, 1.43, 31.0.101.5590.
    // Windows 11 24H2 titles carry the build "(26100.xxxx)", which changes
    // every month, so a single dot must be enough.
    eraseAllRegexLike(out, [](std::wstring& text) {
        const auto boundary = [&text](size_t pos) {
            return pos == 0 || !std::iswalnum(text[pos - 1]);
        };
        for (size_t i = 0; i < text.size(); ++i) {
            if (!(text[i] >= L'0' && text[i] <= L'9')) {
                continue;
            }
            size_t start = i;
            if (!boundary(i)) {
                if (text[i - 1] == L'v' && boundary(i - 1)) {
                    start = i - 1;
                } else {
                    while (i < text.size() && std::iswalnum(text[i])) {
                        ++i;
                    }
                    continue;
                }
            }
            size_t j = i;
            while (j < text.size() && ((text[j] >= L'0' && text[j] <= L'9') || text[j] == L'.')) {
                ++j;
            }
            size_t last = j;
            while (last > i && text[last - 1] == L'.') {
                --last;  // a full stop after a number is not part of it
            }
            const bool dotted = text.find(L'.', i) < last;
            const bool standalone = last == text.size() || !std::iswalnum(text[last]);
            if (!dotted || !standalone) {
                i = j;
                continue;
            }
            size_t end = last;
            if (start > 0 && text[start - 1] == L'(' && end < text.size() && text[end] == L')') {
                --start;
                ++end;
            }
            text.erase(start, end - start);
            return true;
        }
        return false;
    });

    // Collapse to single spaces, keep letters/digits (incl. accented via iswalnum).
    std::wstring collapsed;
    collapsed.reserve(out.size());
    bool space = false;
    for (wchar_t ch : out) {
        if (std::iswalnum(ch) || ch == L'.' || ch == L'+') {
            collapsed.push_back(ch);
            space = false;
        } else if (!space) {
            collapsed.push_back(L' ');
            space = true;
        }
    }
    while (!collapsed.empty() && collapsed.front() == L' ') {
        collapsed.erase(collapsed.begin());
    }
    while (!collapsed.empty() && collapsed.back() == L' ') {
        collapsed.pop_back();
    }

    // "Version 131" (Edge) / "versão 5": a plain number after the word version.
    std::wstring result;
    std::wstring previous;
    size_t pos = 0;
    while (pos < collapsed.size()) {
        size_t next = collapsed.find(L' ', pos);
        if (next == std::wstring::npos) {
            next = collapsed.size();
        }
        const std::wstring token = collapsed.substr(pos, next - pos);
        const bool number = !token.empty() &&
                            std::all_of(token.begin(), token.end(),
                                        [](wchar_t c) { return c >= L'0' && c <= L'9'; });
        const bool afterVersion = previous == L"version" || previous == L"versão" ||
                                  previous == L"versao" || previous == L"versión";
        if (!(number && afterVersion)) {
            if (!result.empty()) {
                result.push_back(L' ');
            }
            result += token;
        }
        previous = token;
        pos = next + 1;
    }
    return result;
}

bool UpdateEngine::isTitleBlocked(std::wstring_view title,
                                  const std::unordered_set<std::wstring>& blocked) {
    if (blocked.empty()) {
        return false;
    }
    const std::wstring exact(title);
    if (blocked.count(exact) > 0) {
        return true;
    }
    const std::wstring norm = normalizeTitle(title);
    if (norm.empty()) {
        return false;
    }
    for (const auto& entry : blocked) {
        if (normalizeTitle(entry) == norm) {
            return true;
        }
    }
    return false;
}

void UpdateEngine::setExcludedTitles(std::unordered_set<std::wstring> titles) {
    excludedTitles_ = std::move(titles);
    excludedNormalized_.clear();
    for (const auto& t : excludedTitles_) {
        const std::wstring norm = normalizeTitle(t);
        if (!norm.empty()) {
            excludedNormalized_.insert(norm);
        }
    }
}

std::vector<std::wstring> UpdateEngine::listPendingTitles(std::wstring* error) {
    std::vector<std::wstring> titles;
    ComInitializer com(COINIT_MULTITHREADED);
    if (!com.ok()) {
        if (error) {
            *error = L"Falha ao inicializar COM.";
        }
        return titles;
    }
    if (!ensureWindowsUpdateService()) {
        if (error) {
            *error = L"O serviço Windows Update não está a correr.";
        }
        return titles;
    }

    ComPtr<IUpdateSession> session;
    HRESULT hr = CoCreateInstance(CLSID_UpdateSession, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IUpdateSession, reinterpret_cast<void**>(session.put()));
    if (FAILED(hr) || !session) {
        if (error) {
            *error = L"Não foi possível criar a sessão de atualizações.";
        }
        return titles;
    }
    session->put_ClientApplicationID(BStr(L"Win Auto Updater"));

    ComPtr<IUpdateSearcher> searcher;
    hr = session->CreateUpdateSearcher(searcher.put());
    if (FAILED(hr) || !searcher) {
        if (error) {
            *error = L"Não foi possível criar o pesquisador de atualizações.";
        }
        return titles;
    }
    searcher->put_Online(VARIANT_TRUE);
    searcher->put_ServerSelection(ssWindowsUpdate);
    searcher->put_IncludePotentiallySupersededUpdates(VARIANT_FALSE);

    ComPtr<ISearchResult> searchResult;
    hr = searcher->Search(BStr(kSearchCriteria), searchResult.put());
    if (FAILED(hr) || !searchResult) {
        if (error) {
            *error = L"A pesquisa de atualizações falhou.";
        }
        return titles;
    }

    ComPtr<IUpdateCollection> updates;
    hr = searchResult->get_Updates(updates.put());
    if (FAILED(hr) || !updates) {
        if (error) {
            *error = L"Não foi possível ler a lista de atualizações.";
        }
        return titles;
    }

    const long count = collectionCount(updates.get());
    titles.reserve(static_cast<size_t>(count));
    for (long i = 0; i < count; ++i) {
        ComPtr<IUpdate> update;
        if (FAILED(updates->get_Item(i, update.put())) || !update) {
            continue;
        }
        titles.push_back(updateTitle(update.get()));
    }
    return titles;
}

const wchar_t* UpdateEngine::criteria() const {
    switch (scope_) {
        case Scope::SoftwareOnly:
            return kSoftwareCriteria;
        case Scope::DriversOnly:
            return kDriverCriteria;
        case Scope::All:
            break;
    }
    return kSearchCriteria;
}

bool UpdateEngine::refreshSettingsPage(std::wstring* detail) {
    std::wstring notes;
    bool started = false;

    // 1. UsoClient (Windows 10 1709+ / 11): the same scan as pressing "Check for
    //    updates" in Settings. That scan is what stamps the page's "Last checked".
    wchar_t systemDir[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        const auto uso = std::filesystem::path(systemDir) / L"UsoClient.exe";
        std::error_code ec;
        if (std::filesystem::exists(uso, ec)) {
            for (const wchar_t* verb : {L"StartInteractiveScan", L"StartScan"}) {
                DWORD code = 1;
                if (runHiddenTool(uso, verb, 60000, &code)) {
                    notes += L"UsoClient " + std::wstring(verb) + L" (exit " + std::to_wstring(code) +
                             L"). ";
                    if (code == 0) {
                        started = true;
                        break;
                    }
                } else {
                    notes += L"UsoClient " + std::wstring(verb) + L" did not run. ";
                }
            }
        } else {
            notes += L"UsoClient.exe not present. ";
        }
    }

    // 2. The documented Automatic Updates API: on builds where UsoClient is
    //    missing or ignored, DetectNow hands the scan to the same service.
    {
        ComInitializer com(COINIT_MULTITHREADED);
        if (com.ok()) {
            ComPtr<IAutomaticUpdates> automatic;
            HRESULT hr = CoCreateInstance(kClsidAutoUpdate, nullptr, CLSCTX_ALL, kIidAutomaticUpdates,
                                          reinterpret_cast<void**>(automatic.put()));
            if (SUCCEEDED(hr) && automatic) {
                hr = automatic->DetectNow();
                if (SUCCEEDED(hr)) {
                    started = true;
                    notes += L"AutomaticUpdates.DetectNow OK.";
                } else {
                    notes += L"DetectNow failed (" + formatError(hr) + L").";
                }
            } else {
                notes += L"AutomaticUpdates unavailable (" + formatError(hr) + L").";
            }
        }
    }

    if (detail) {
        *detail = notes;
    }
    return started;
}

bool UpdateEngine::rescanDevices(std::wstring* detail) {
    wchar_t systemDir[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDir, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return false;
    }
    const auto pnputil = std::filesystem::path(systemDir) / L"pnputil.exe";
    DWORD code = 1;
    const bool ran = runHiddenTool(pnputil, L"/scan-devices", 120000, &code);
    if (detail) {
        *detail = ran ? L"pnputil /scan-devices (exit " + std::to_wstring(code) + L")."
                      : L"pnputil /scan-devices did not run.";
    }
    return ran && code == 0;
}

// Stable identity of an update across searches and reboots.
static std::wstring updateKey(IUpdate* update, const std::wstring& title) {
    ComPtr<IUpdateIdentity> identity;
    if (SUCCEEDED(update->get_Identity(identity.put())) && identity) {
        BSTR id = nullptr;
        if (SUCCEEDED(identity->get_UpdateID(&id)) && id != nullptr) {
            std::wstring key(id);
            SysFreeString(id);
            if (!key.empty()) {
                return key;
            }
        }
    }
    return L"title:" + title;
}

namespace {

// One ledger line: "<outcome><downloaded><antivirus>\t<fails>\t<id>\t<title>\t<note>".
std::wstring cleanField(std::wstring text) {
    for (wchar_t& c : text) {
        if (c == L'\t' || c == L'\r' || c == L'\n') {
            c = L' ';
        }
    }
    return text;
}

std::vector<std::wstring> splitTabs(const std::wstring& line) {
    std::vector<std::wstring> fields;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find(L'\t', start);
        fields.push_back(line.substr(start, tab == std::wstring::npos ? std::wstring::npos : tab - start));
        if (tab == std::wstring::npos) {
            break;
        }
        start = tab + 1;
    }
    return fields;
}

}  // namespace

std::vector<UpdateEngine::LedgerRow> UpdateEngine::readLedger(const std::filesystem::path& file) {
    std::vector<LedgerRow> rows;
    const std::wstring content = textio::readFile(file);
    size_t pos = 0;
    while (pos < content.size()) {
        size_t end = content.find(L'\n', pos);
        if (end == std::wstring::npos) {
            end = content.size();
        }
        std::wstring line = content.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        const auto fields = splitTabs(line);
        if (fields.size() < 3 || fields[0].size() < 3) {
            continue;
        }
        LedgerRow row;
        row.outcome = fields[0][0];
        row.downloaded = fields[0][1] == L'1';
        row.antivirus = fields[0][2] == L'1';
        row.failCount = _wtoi(fields[1].c_str());
        // fields[2] is the id
        row.title = fields.size() > 3 ? fields[3] : fields[2];
        row.note = fields.size() > 4 ? fields[4] : std::wstring();
        rows.push_back(std::move(row));
    }
    return rows;
}

void UpdateEngine::useLedger(const std::filesystem::path& file, bool resume) {
    ledgerFile_ = file;
    ledger_.clear();
    std::error_code ec;
    if (!resume) {
        std::filesystem::remove(file, ec);
    } else {
        const std::wstring content = textio::readFile(file);
        size_t pos = 0;
        while (pos < content.size()) {
            size_t end = content.find(L'\n', pos);
            if (end == std::wstring::npos) {
                end = content.size();
            }
            std::wstring line = content.substr(pos, end - pos);
            pos = end + 1;
            if (!line.empty() && line.back() == L'\r') {
                line.pop_back();
            }
            const auto fields = splitTabs(line);
            if (fields.size() < 3 || fields[0].size() < 3 || fields[2].empty()) {
                continue;
            }
            LedgerEntry entry;
            entry.outcome = static_cast<Outcome>(fields[0][0]);
            entry.downloaded = fields[0][1] == L'1';
            entry.antivirus = fields[0][2] == L'1';
            entry.failCount = _wtoi(fields[1].c_str());
            entry.title = fields.size() > 3 ? fields[3] : std::wstring();
            entry.note = fields.size() > 4 ? fields[4] : std::wstring();
            ledger_[fields[2]] = entry;
        }
    }
    ledgerChanged();
}

int UpdateEngine::repeatedFailures() const {
    int count = 0;
    for (const auto& [key, entry] : ledger_) {
        if (entry.outcome == Outcome::Failed && entry.failCount >= 2) {
            ++count;
        }
    }
    return count;
}

void UpdateEngine::ledgerFound(const std::wstring& key, const std::wstring& title, bool antivirus) {
    auto [it, inserted] = ledger_.try_emplace(key);
    if (antivirus) {
        it->second.antivirus = true;
    }
    if (it->second.title.empty()) {
        it->second.title = title;
    }
    if (inserted) {
        ledgerChanged();
    }
}

void UpdateEngine::ledgerSet(const std::wstring& key, Outcome outcome, const std::wstring& note) {
    LedgerEntry& entry = ledger_[key];
    // Installed is final: a later search can list an installed update again
    // (pending reboot) without that turning into a skip or a failure.
    if (entry.outcome == Outcome::Installed && outcome != Outcome::Installed) {
        return;
    }
    if (outcome == Outcome::Failed) {
        ++entry.failCount;
    }
    entry.outcome = outcome;
    if (!note.empty() || outcome == Outcome::Installed) {
        entry.note = note;
    }
    ledgerChanged();
}

void UpdateEngine::ledgerDownloaded(const std::wstring& key) {
    ledger_[key].downloaded = true;
    ledgerChanged();
}

void UpdateEngine::ledgerChanged() {
    UpdateStats stats;
    for (const auto& [key, entry] : ledger_) {
        ++stats.found;
        stats.downloaded += entry.downloaded ? 1 : 0;
        switch (entry.outcome) {
            case Outcome::Installed:
                ++stats.installed;
                stats.avUpdated += entry.antivirus ? 1 : 0;
                break;
            case Outcome::Skipped:
                ++stats.skipped;
                stats.avFailed += entry.antivirus ? 1 : 0;
                break;
            case Outcome::Failed:
                ++stats.failed;
                break;
            case Outcome::Pending:
                break;
        }
    }
    stats.finished = stats.installed + stats.skipped + stats.failed;
    totals_ = stats;

    if (!ledgerFile_.empty()) {
        std::wstring text;
        for (const auto& [key, entry] : ledger_) {
            text += static_cast<wchar_t>(entry.outcome);
            text += entry.downloaded ? L'1' : L'0';
            text += entry.antivirus ? L'1' : L'0';
            text += L'\t' + std::to_wstring(entry.failCount) + L'\t' + cleanField(key) + L'\t' +
                    cleanField(entry.title) + L'\t' + cleanField(entry.note) + L'\n';
        }
        textio::writeFile(ledgerFile_, text);
    }
    notifyStats();
}

namespace {

bool controlService(SC_HANDLE manager, const wchar_t* name, bool start) {
    SC_HANDLE service = OpenServiceW(manager, name, SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS);
    if (service == nullptr) {
        return false;
    }
    SERVICE_STATUS status{};
    if (start) {
        StartServiceW(service, 0, nullptr);
    } else {
        ControlService(service, SERVICE_CONTROL_STOP, &status);
    }
    const DWORD wanted = start ? SERVICE_RUNNING : SERVICE_STOPPED;
    bool reached = false;
    for (int i = 0; i < 60; ++i) {
        if (QueryServiceStatus(service, &status) && status.dwCurrentState == wanted) {
            reached = true;
            break;
        }
        Sleep(500);
    }
    CloseServiceHandle(service);
    return reached;
}

// Renames a folder to "<name>.bak" (replacing an older .bak). Windows creates a
// fresh one when the services start again.
bool setAside(const std::filesystem::path& folder, std::wstring* notes) {
    std::error_code ec;
    if (!std::filesystem::exists(folder, ec)) {
        return true;
    }
    const std::filesystem::path backup = folder.wstring() + L".bak";
    std::filesystem::remove_all(backup, ec);
    std::filesystem::rename(folder, backup, ec);
    if (ec) {
        *notes += folder.filename().wstring() + L" could not be renamed. ";
        return false;
    }
    *notes += folder.filename().wstring() + L" reset. ";
    return true;
}

}  // namespace

bool UpdateEngine::repairComponents(std::wstring* detail) {
    std::wstring notes;
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (manager == nullptr) {
        if (detail) {
            *detail = L"Service Control Manager unavailable.";
        }
        return false;
    }
    const wchar_t* services[] = {L"wuauserv", L"bits", L"cryptsvc"};
    bool stopped = true;
    for (const wchar_t* name : services) {
        if (!controlService(manager, name, false)) {
            notes += std::wstring(name) + L" did not stop. ";
            stopped = false;
        }
    }

    wchar_t windowsDir[MAX_PATH]{};
    GetWindowsDirectoryW(windowsDir, MAX_PATH);
    const std::filesystem::path windows(windowsDir);
    bool ok = setAside(windows / L"SoftwareDistribution" / L"Download", &notes);
    setAside(windows / L"System32" / L"catroot2", &notes);

    wchar_t programData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramData", programData, MAX_PATH) > 0) {
        std::error_code ec;
        const auto queue = std::filesystem::path(programData) / L"Microsoft" / L"Network" / L"Downloader";
        for (const wchar_t* file : {L"qmgr0.dat", L"qmgr1.dat"}) {
            std::filesystem::remove(queue / file, ec);
        }
    }

    for (const wchar_t* name : {L"cryptsvc", L"bits", L"wuauserv"}) {
        if (!controlService(manager, name, true)) {
            notes += std::wstring(name) + L" did not start (Windows starts it on demand). ";
        }
    }
    CloseServiceHandle(manager);
    if (detail) {
        *detail = notes;
    }
    return ok && stopped;
}

void UpdateEngine::refreshFinished() {
    totals_.finished = totals_.installed + totals_.skipped + totals_.failed;
}

void UpdateEngine::notifyStats() const {
    if (statsCallback_) {
        statsCallback_(totals_);
    }
}

void UpdateEngine::notify(Phase phase, std::wstring_view detail) const {
    if (statusCallback_) {
        statusCallback_(phase, detail);
    }
}

void UpdateEngine::log(std::wstring_view message) const {
    if (logCallback_) {
        logCallback_(message);
    }
}

void UpdateEngine::progress(std::wstring_view title, int percent) const {
    if (progressCallback_) {
        progressCallback_(title, percent);
    }
}

UpdateEngine::StepOutcome UpdateEngine::downloadOne(IUpdateSession* session, IUpdate* update,
                                                    IUpdateCollection* searchResults,
                                                    LONG updateIndex,
                                                    std::wstring_view title) const {
    StepOutcome outcome;

    if (updateAlreadyDownloaded(update)) {
        log(L"Already downloaded, skipping download step: " + std::wstring(title));
        progress(title, 100);
        outcome.ok = true;
        return outcome;
    }

    ComPtr<IUpdateCollection> collection = makeSingleCollection(update);
    if (!collection) {
        log(L"makeSingleCollection failed, trying fallback via search results Copy...");
        collection = makeCollectionFallback(searchResults, updateIndex);
    }
    if (!collection) {
        outcome.detail = L"Failed to prepare update collection (see log for COM HRESULT details).";
        return outcome;
    }

    log(L"Downloading: " + std::wstring(title));
    {
        auto cb = [this](std::wstring_view t, int p) { this->progress(t, p); };
        outcome = downloadWithProgress(session, collection.get(), cb, title);
    }
    if (outcome.ok) {
        log(L"  Download OK.");
    } else {
        log(L"  " + outcome.detail);
    }
    return outcome;
}

UpdateEngine::StepOutcome UpdateEngine::installOne(IUpdateSession* session, IUpdate* update,
                                                   IUpdateCollection* searchResults, LONG updateIndex,
                                                   std::wstring_view title) const {
    StepOutcome outcome;

    ComPtr<IUpdateCollection> collection = makeSingleCollection(update);
    if (!collection) {
        log(L"makeSingleCollection failed, trying fallback via search results Copy...");
        collection = makeCollectionFallback(searchResults, updateIndex);
    }
    if (!collection) {
        outcome.detail = L"Failed to prepare update collection (see log for COM HRESULT details).";
        return outcome;
    }

    log(L"Installing: " + std::wstring(title));
    {
        auto cb = [this](std::wstring_view t, int p) { this->progress(t, p); };
        outcome = installWithProgress(session, collection.get(), cb, title);
    }
    if (outcome.ok) {
        log(L"  Install OK.");
    } else {
        log(L"  " + outcome.detail);
    }
    return outcome;
}

UpdateEngine::Result UpdateEngine::runCycle() {
    Result result;

    try {
        // MTA is required: the worker thread has no message pump. STA + BeginDownload
        // commonly fails with wrong-thread / callback marshaling errors.
        ComInitializer com(COINIT_MULTITHREADED);
        if (!com.ok()) {
            result.message = L"Failed to initialize COM (" + formatError(com.result()) + L").";
            return result;
        }

        if (!ensureWindowsUpdateService()) {
            result.message = L"Windows Update service is not running and could not be started.";
            return result;
        }

        ComPtr<IUpdateSession> session;
        HRESULT hr = CoCreateInstance(CLSID_UpdateSession, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IUpdateSession, reinterpret_cast<void**>(session.put()));
        if (FAILED(hr) || !session) {
            result.message = L"Failed to create update session (" + formatError(hr) + L").";
            return result;
        }

        session->put_ClientApplicationID(BStr(L"Win Auto Updater"));

        ComPtr<IUpdateSearcher> searcher;
        hr = session->CreateUpdateSearcher(searcher.put());
        if (FAILED(hr) || !searcher) {
            result.message = L"Failed to create update searcher (" + formatError(hr) + L").";
            return result;
        }

        searcher->put_Online(VARIANT_TRUE);
        searcher->put_ServerSelection(ssWindowsUpdate);
        searcher->put_IncludePotentiallySupersededUpdates(VARIANT_FALSE);

        notify(Phase::Searching, scope_ == Scope::DriversOnly
                                     ? L"A procurar drivers para todos os dispositivos..."
                                     : (scope_ == Scope::SoftwareOnly
                                            ? L"A procurar atualizações do Windows (sem drivers)..."
                                            : L"A procurar atualizações no Windows Update..."));
        log(std::wstring(L"Searching Windows Update catalog (") + criteria() + L")...");

        ComPtr<ISearchResult> searchResult;
        hr = searcher->Search(BStr(criteria()), searchResult.put());
        if (FAILED(hr) || !searchResult) {
            result.message = L"Update search failed (" + formatError(hr) + L").";
            return result;
        }

        OperationResultCode searchCode = orcNotStarted;
        searchResult->get_ResultCode(&searchCode);
        if (!operationOk(searchCode)) {
            result.message = L"Update search returned: " + operationResultName(searchCode) + L".";
            return result;
        }

        ComPtr<IUpdateCollection> updates;
        hr = searchResult->get_Updates(updates.put());
        if (FAILED(hr) || !updates) {
            result.message = L"Failed to read update list (" + formatError(hr) + L").";
            return result;
        }

        const long count = collectionCount(updates.get());
        result.updatesFound = static_cast<int>(count);
        for (long i = 0; i < count; ++i) {
            ComPtr<IUpdate> listed;
            if (SUCCEEDED(updates->get_Item(i, listed.put())) && listed) {
                const std::wstring listedTitle = updateTitle(listed.get());
                ledgerFound(updateKey(listed.get(), listedTitle), listedTitle,
                            isDefenderRelatedUpdate(listed.get(), listedTitle));
            }
        }

        if (count == 0) {
            log(L"No pending updates found. Checking for installed updates needing restart...");
            if (hasPendingRestart(session.get())) {
                notify(Phase::RebootRequired, L"É necessário reiniciar para concluir a instalação.");
                log(L"Updates are installed but pending restart. Reboot needed.");
                result.success = true;
                result.pendingRestart = true;
                result.rebootRequired = true;
                return result;
            }

            notify(Phase::CheckingAgain, L"A confirmar que o sistema está totalmente atualizado...");
            log(L"No updates found. Polling for catalog stabilization...");

            constexpr int kMaxPollSeconds = 5;
            constexpr int kPollIntervalMs = 1000;

            for (int poll = 0; poll < kMaxPollSeconds; ++poll) {
                Sleep(kPollIntervalMs);

                ComPtr<ISearchResult> finalResult;
                hr = searcher->Search(BStr(criteria()), finalResult.put());
                if (SUCCEEDED(hr) && finalResult) {
                    ComPtr<IUpdateCollection> finalUpdates;
                    hr = finalResult->get_Updates(finalUpdates.put());
                    if (SUCCEEDED(hr) && finalUpdates) {
                        const long finalCount = collectionCount(finalUpdates.get());
                        log(L"  Poll " + std::to_wstring(poll + 1) + L"/" +
                            std::to_wstring(kMaxPollSeconds) + L": " + std::to_wstring(finalCount) +
                            L" update(s).");
                        if (finalCount > 0) {
                            log(L"Updates appeared after stabilization. Continuing update cycle...");
                            result.success = true;
                            return result;
                        }
                    }
                }
            }

            result.finalVerificationDone = true;
            notify(Phase::UpToDate, L"Este computador está atualizado.");
            log(L"No updates found and no restart pending after final verification.");
            result.success = true;
            result.upToDate = true;
            return result;
        }

        log(L"Found " + std::to_wstring(count) + L" update(s):");
        for (long i = 0; i < count; ++i) {
            log(L"  - " + updateTitle(updates.get(), i));
        }

        long installed = 0;
        long failed = 0;
        long skipped = 0;
        long downloaded = 0;
        long avSeen = 0;  // number of antivirus updates encountered (any cycle)
        bool rebootRequired = false;
        std::wstring failureLog;
        std::vector<std::wstring> failedTitles;

        // Records a failure (both cycle-local and cumulative) and keeps the
        // title around so it can be re-verified against the final system state.
        std::unordered_map<std::wstring, std::wstring> keyOfTitle;
        std::wstring key;  // ledger key of the update being processed
        const auto markFailure = [&](const std::wstring& title, const std::wstring& reason) {
            ++failed;
            failedTitles.push_back(title);
            keyOfTitle[title] = key;
            failureLog += L"- " + title + L": " + reason + L"\r\n";
            ledgerSet(key, Outcome::Failed, reason);
        };
        const auto markInstalled = [&](const std::wstring& title) {
            ++installed;
            ledgerSet(key, Outcome::Installed);
            log(L"Installed: " + title);
        };
        const auto markSkipped = [&](const std::wstring& reason) {
            ++skipped;
            ledgerSet(key, Outcome::Skipped, reason);
        };

        for (long i = 0; i < count; ++i) {
            ComPtr<IUpdate> update;
            if (FAILED(updates->get_Item(i, update.put())) || !update) {
                ++failed;
                failureLog += L"- Unknown update: could not read entry.\r\n";
                continue;
            }

            const std::wstring title = updateTitle(update.get());
            key = updateKey(update.get(), title);

            // The search is already limited to one type; this double-checks it so
            // "only drivers" can never install a Windows update and vice versa.
            if (scope_ != Scope::All) {
                UpdateType type = utSoftware;
                if (SUCCEEDED(update->get_Type(&type))) {
                    const bool isDriver = type == utDriver;
                    if (isDriver != (scope_ == Scope::DriversOnly)) {
                        log(L"Skipped (" + std::wstring(isDriver ? L"driver" : L"not a driver") +
                            L", outside this mode): " + title);
                        markSkipped(isDriver ? L"driver — fora do modo só Windows"
                                             : L"não é driver — fora do modo só drivers");
                        continue;
                    }
                }
            }

            if (!excludedTitles_.empty() &&
                (excludedTitles_.count(title) > 0 ||
                 (!excludedNormalized_.empty() &&
                  excludedNormalized_.count(normalizeTitle(title)) > 0))) {
                log(L"Skipped (filtro updates, match por família/KB-agnóstico): " + title);
                markSkipped(L"bloqueada pelo filtro de updates");
                continue;
            }

            if (isDefenderRelatedUpdate(update.get(), title)) {
                // Antivirus: install it like any other update, fall back to
                // Defender's own updater for definitions, and never let it fail
                // the whole run (worst case it is reported as skipped).
                ++avSeen;
                constexpr int kMaxAvAttempts = 2;
                int& attempts = avAttempts_[normalizeTitle(title)];
                if (attempts >= kMaxAvAttempts) {
                    log(L"Antivirus update already attempted " + std::to_wstring(attempts) +
                        L"x this session, leaving it to Windows Security: " + title);
                    continue;
                }
                ++attempts;

                notify(Phase::Downloading, L"A atualizar o antivírus (Microsoft Defender)...");
                log(L"Antivirus update: " + title);

                bool avOk = false;
                bool avReboot = false;
                std::wstring avDetail;
                if (acceptEula(update.get())) {
                    const StepOutcome avDownload =
                        downloadOne(session.get(), update.get(), updates.get(), i, title);
                    if (avDownload.ok || updateAlreadyDownloaded(update.get())) {
                        if (avDownload.ok) {
                            ++downloaded;
                            ledgerDownloaded(key);
                        }
                        notify(Phase::Installing, L"A instalar a atualização do antivírus...");
                        const StepOutcome avInstall =
                            installOne(session.get(), update.get(), updates.get(), i, title);
                        avOk = avInstall.ok || updateIsInstalled(update.get());
                        avReboot = avInstall.rebootRequired;
                        avDetail = avInstall.detail;
                    } else {
                        avOk = updateIsInstalled(update.get());
                        avDetail = avDownload.detail;
                    }
                } else {
                    avDetail = L"EULA not accepted";
                }

                if (!avOk && titleLooksLikeDefinitions(title)) {
                    log(L"  Windows Update path failed (" + avDetail +
                        L") — trying Microsoft Defender's own updater (MpCmdRun)...");
                    notify(Phase::Installing,
                           L"A atualizar as definições pelo Microsoft Defender...");
                    progress(title, 10);
                    std::wstring toolDetail;
                    avOk = runDefenderSignatureUpdate(&toolDetail);
                    log(L"  " + toolDetail);
                    if (avOk) {
                        progress(title, 100);
                    } else {
                        avDetail += L" | " + toolDetail;
                    }
                }

                if (avOk) {
                    markInstalled(title);
                    if (avReboot) {
                        rebootRequired = true;
                        log(L"Restart required after installing: " + title);
                        break;
                    }
                } else {
                    log(L"Antivirus update could not be applied (non-fatal): " + title + L" — " +
                        avDetail);
                    markSkipped(L"antivírus não aplicado — " + avDetail);
                }
                continue;
            }

            if (!acceptEula(update.get())) {
                if (updateIsInstalled(update.get())) {
                    markInstalled(title);
                    continue;
                }
                markFailure(title, L"EULA not accepted");
                log(L"FAILED: " + title + L" (could not accept EULA).");
                continue;
            }

            notify(Phase::Downloading, L"A transferir a atualização...");
            const StepOutcome download =
                downloadOne(session.get(), update.get(), updates.get(), i, title);
            if (!download.ok) {
                // A failed download is only a failure if it is not installed and
                // not already downloaded; otherwise continue to the install step.
                if (!updateIsInstalled(update.get()) && !updateAlreadyDownloaded(update.get())) {
                    markFailure(title, L"download — " + download.detail);
                    log(L"FAILED (download): " + title + L" — " + download.detail);
                    continue;
                }
                log(L"Download reported a problem but the update is already present: " + title);
            } else {
                ++downloaded;
                ledgerDownloaded(key);
            }

            notify(Phase::Installing, L"A instalar a atualização...");
            const StepOutcome install =
                installOne(session.get(), update.get(), updates.get(), i, title);
            if (!install.ok) {
                // Verify the final state before declaring a failure.
                if (updateIsInstalled(update.get())) {
                    markInstalled(title);
                    log(L"  Verified installed despite a reported error.");
                    if (install.rebootRequired) {
                        rebootRequired = true;
                        log(L"Restart required after installing: " + title);
                        break;
                    }
                    continue;
                }
                markFailure(title, L"install — " + install.detail);
                log(L"FAILED (install): " + title + L" — " + install.detail);
                if (install.rebootRequired) {
                    rebootRequired = true;
                    log(L"Stopping remaining updates — a restart is required first.");
                    break;
                }
                continue;
            }

            markInstalled(title);
            if (install.rebootRequired) {
                rebootRequired = true;
                log(L"Restart required after installing: " + title);
                break;
            }
        }

        // Final-state verification: some failures are transient. Re-search and
        // reclassify anything that is no longer pending as installed.
        if (!failedTitles.empty()) {
            log(L"Verifying final state of " + std::to_wstring(failedTitles.size()) +
                L" failed update(s)...");
            ComPtr<ISearchResult> verifySearch;
            if (SUCCEEDED(searcher->Search(BStr(criteria()), verifySearch.put())) &&
                verifySearch) {
                ComPtr<IUpdateCollection> stillPending;
                if (SUCCEEDED(verifySearch->get_Updates(stillPending.put())) && stillPending) {
                    const long pendingCount = collectionCount(stillPending.get());
                    std::vector<std::wstring> pendingTitles;
                    pendingTitles.reserve(static_cast<size_t>(pendingCount));
                    for (long i = 0; i < pendingCount; ++i) {
                        pendingTitles.push_back(toLower(updateTitle(stillPending.get(), i)));
                    }

                    std::vector<std::wstring> stillFailed;
                    for (const std::wstring& title : failedTitles) {
                        const bool pending =
                            std::find(pendingTitles.begin(), pendingTitles.end(), toLower(title)) !=
                            pendingTitles.end();
                        if (pending) {
                            stillFailed.push_back(title);
                        } else {
                            log(L"  Verified installed (no longer pending): " + title);
                            --failed;
                            ++installed;
                            ledgerSet(keyOfTitle[title], Outcome::Installed);
                        }
                    }
                    failedTitles = std::move(stillFailed);

                    failureLog.clear();
                    for (const std::wstring& title : failedTitles) {
                        failureLog += L"- " + title + L"\r\n";
                    }
                    refreshFinished();
                    notifyStats();
                }
            }
        }

        log(L"Summary: " + std::to_wstring(installed) + L" installed, " +
            std::to_wstring(downloaded) + L" downloaded, " + std::to_wstring(skipped) +
            L" skipped, " + std::to_wstring(failed) + L" failed.");

        result.updatesInstalled = static_cast<int>(installed);
        result.updatesFailed = static_cast<int>(failed);
        result.updatesSkipped = static_cast<int>(skipped);
        result.updatesDownloaded = static_cast<int>(downloaded);

        if (rebootRequired) {
            notify(Phase::RebootRequired, L"A reiniciar para continuar a instalar atualizações...");
            log(L"Restart required. Windows will reboot shortly...");
            result.success = true;
            result.rebootRequired = true;
            result.hadFailures = failed > 0;
            return result;
        }

        if (installed > 0) {
            notify(Phase::CheckingAgain, L"A procurar mais atualizações...");
            log(L"Checking for more updates...");
            result.success = true;
            result.hadFailures = failed > 0;
            if (failed > 0) {
                log(L"Some updates failed:");
                log(failureLog);
            }
            return result;
        }

        // Only antivirus updates were left and they could not be applied — done.
        if (avSeen > 0 && failed == 0) {
            notify(Phase::UpToDate, L"Este computador está atualizado.");
            log(L"Remaining updates are antivirus updates handled by Windows Security.");
            result.success = true;
            result.upToDate = true;
            return result;
        }

        // Everything left was blocked by helpers\update_filter.txt.
        if (skipped > 0 && failed == 0 && installed == 0) {
            notify(Phase::UpToDate, L"Este computador está atualizado.");
            log(L"Remaining updates were blocked by the update filter.");
            result.success = true;
            result.upToDate = true;
            return result;
        }

        result.message = L"All updates failed.\r\n\r\n" + failureLog;
        log(L"All updates failed.");
        log(failureLog);
        return result;
    } catch (const std::exception& ex) {
        const std::string what = ex.what();
        result.message = L"Unexpected exception during update cycle: " +
                         std::wstring(what.begin(), what.end());
        return result;
    } catch (...) {
        result.message = L"Unexpected unknown exception during update cycle.";
        return result;
    }
}
