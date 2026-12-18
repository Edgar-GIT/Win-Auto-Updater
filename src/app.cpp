#include "app.hpp"

#include "cleanup.hpp"
#include "display.hpp"
#include "driverpolicy.hpp"
#include "drivers.hpp"
#include "restart.hpp"
#include "scheduler.hpp"
#include "state.hpp"
#include "stress.hpp"
#include "textio.hpp"
#include "update.hpp"

#include "../resources/resource.h"

#include <shellapi.h>
#include <windowsx.h>
#include <wininet.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using ui::Canvas;
using ui::Color;
using ui::RectF;
using ui::Weight;

constexpr const wchar_t* kAppTitle = L"Win Auto Updater";
constexpr const wchar_t* kHomeHint =
    L"Escolhe o modo de atualização ou usa a bancada de testes. O botão Guia explica cada opção.";

std::filesystem::path currentExecutable() {
    wchar_t buffer[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(buffer);
}

// Opens a GUI tool like Explorer (ShellExecute "open") — same as a double-click.
bool launchToolProcess(const std::filesystem::path& tool, std::wstring* error) {
    std::error_code ec;
    if (!std::filesystem::exists(tool, ec)) {
        if (error) {
            *error = L"not found";
        }
        return false;
    }
    const std::wstring file = tool.wstring();
    const std::wstring dir = tool.parent_path().wstring();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"open";
    info.lpFile = file.c_str();
    info.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info) == FALSE) {
        if (error) {
            *error = L"ShellExecute failed (" + std::to_wstring(GetLastError()) + L")";
        }
        return false;
    }
    if (info.hProcess != nullptr) {
        CloseHandle(info.hProcess);
    }
    return true;
}

bool isElevated() {
    BOOL elevated = FALSE;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }

    TOKEN_ELEVATION elevation{};
    DWORD size = sizeof(elevation);
    if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)) {
        elevated = elevation.TokenIsElevated;
    }
    CloseHandle(token);
    return elevated == TRUE;
}

std::wstring systemErrorMessage(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD n = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&buffer), 0,
                                   nullptr);
    std::wstring message = L"error " + std::to_wstring(code);
    if (n != 0 && buffer != nullptr) {
        message += L": ";
        message += buffer;
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' ||
                                    message.back() == L' ')) {
            message.pop_back();
        }
        LocalFree(buffer);
    }
    return message;
}

bool launchDetached(const std::filesystem::path& exe, const std::wstring& args,
                    std::wstring* error) {
    std::wstring command = L"\"" + exe.wstring() + L"\"";
    if (!args.empty()) {
        command += L" ";
        command += args;
    }
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring dir = exe.parent_path().wstring();
    if (CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
                       dir.empty() ? nullptr : dir.c_str(), &si, &pi) == 0) {
        if (error) {
            *error = systemErrorMessage(GetLastError());
        }
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

const wchar_t* kGuideText =
    L"ATUALIZAÇÕES\r\n"
    L"  • Atualizar tudo — Windows + drivers + antivírus\r\n"
    L"  • Só Windows — atualizações do Windows e antivírus, nunca um driver\r\n"
    L"  • Só drivers — drivers de todos os dispositivos pelo Windows Update,\r\n"
    L"    nunca uma atualização do Windows\r\n"
    L"  • No fim: resolução máxima, instalador AMD/NVIDIA no Ambiente de Trabalho\r\n"
    L"    (Lenovo/ThinkPad: também o System Update) e o painel Definições →\r\n"
    L"    Windows Update fica com a verificação de hoje\r\n"
    L"  • Filtro de updates — verde = instalar, vermelho = bloquear; vale para os três\r\n"
    L"    modos e bloqueia também as versões seguintes da mesma atualização\r\n"
    L"  • Interruptor — testes automáticos após atualizar\r\n"
    L"  • Se a atualização falhar, a ferramenta fecha e reabre sozinha uma vez\r\n"
    L"  • Se a mesma atualização falhar duas vezes, o Windows Update é reparado\r\n"
    L"    sozinho (serviços, cache de transferências, catroot2) e tenta de novo\r\n"
    L"\r\n"
    L"ESTADO DO PC E RELATÓRIO\r\n"
    L"  • No fim: Windows ativado? Dispositivos com erro no Gestor de Dispositivos?\r\n"
    L"  • Relatório — o que foi instalado, falhou ou ignorado e porquê, a reparação,\r\n"
    L"    a configuração final e os testes; \"Guardar em ficheiro\" grava um .txt no\r\n"
    L"    Ambiente de Trabalho\r\n"
    L"\r\n"
    L"BANCADA DE TESTES / MACRO\r\n"
    L"  Deploy: Ambiente de Trabalho\\SingleUpdate.exe + helpers\\\r\n"
    L"  Ferramentas: helpers\\programas de teste\r\n"
    L"  1. Gravar macro → Abrir ferramentas → clicar → F10\r\n"
    L"  2. Testes automáticos — stress + replay da macro\r\n"
    L"  • Sensores — OpenHardwareMonitor (+ BatteryCare)\r\n"
    L"\r\n"
    L"Filtro: helpers\\update_filter.txt (passa entre PCs com a pasta helpers).\r\n"
    L"Registo: %TEMP%\\WinAutoUpdater\\updater.log";

std::filesystem::path excludedTitlesPath() {
    return Stress::helpersDir(currentExecutable()) / L"update_filter.txt";
}

std::wstring* heapCopy(std::wstring_view text) {
    return new std::wstring(text);
}

bool postText(HWND hwnd, UINT msg, std::wstring_view text, WPARAM wParam = 0) {
    auto* copy = heapCopy(text);
    if (!PostMessageW(hwnd, msg, wParam, reinterpret_cast<LPARAM>(copy))) {
        delete copy;
        return false;
    }
    return true;
}

unsigned long long nowMs() {
    return GetTickCount64();
}

std::wstring sanitizeLogLine(std::wstring message) {
    for (wchar_t& c : message) {
        if (c == L'\r' || c == L'\n') {
            c = L' ';
        }
    }
    return message;
}

std::string toUtf8(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

// Low-level COM chatter is useful in updater.log but only noise in the small
// on-screen activity block.
bool isNoisyLogLine(const std::wstring& line) {
    if (line.find_first_not_of(L" \t") == std::wstring::npos) {
        return true;
    }
    static const wchar_t* kNoise[] = {
        L"HRESULT",     L"UpdateCollection", L"ReadOnly",        L"Adding update",
        L"ISystemInformation", L"IUpdateInstaller", L"=====", L"Copy item count",
        L"After removal", L"Removing all items",
    };
    for (const wchar_t* token : kNoise) {
        if (line.find(token) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

std::wstring trimLeft(const std::wstring& value) {
    const auto first = value.find_first_not_of(L" \t");
    return first == std::wstring::npos ? std::wstring() : value.substr(first);
}

std::wstring firstLine(const std::wstring& value) {
    const auto end = value.find_first_of(L"\r\n");
    return end == std::wstring::npos ? value : value.substr(0, end);
}

long long unixNow() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t{};
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    // 100 ns ticks since 1601 → seconds since 1970.
    return static_cast<long long>(t.QuadPart / 10000000ULL) - 11644473600LL;
}

// "47 s", "12 min", "1 h 05 min".
std::wstring formatDuration(long long seconds) {
    if (seconds < 0) {
        seconds = 0;
    }
    wchar_t buffer[48]{};
    if (seconds < 60) {
        swprintf(buffer, 48, L"%lld s", seconds);
    } else if (seconds < 3600) {
        swprintf(buffer, 48, L"%lld min", seconds / 60);
    } else {
        swprintf(buffer, 48, L"%lld h %02lld min", seconds / 3600, (seconds / 60) % 60);
    }
    return buffer;
}

std::wstring formatElapsed(unsigned long long ms) {
    const unsigned long long total = ms / 1000ULL;
    const unsigned long long hours = total / 3600ULL;
    const unsigned long long minutes = (total / 60ULL) % 60ULL;
    const unsigned long long seconds = total % 60ULL;
    wchar_t buffer[32]{};
    if (hours > 0) {
        swprintf(buffer, 32, L"%llu:%02llu:%02llu", hours, minutes, seconds);
    } else {
        swprintf(buffer, 32, L"%02llu:%02llu", minutes, seconds);
    }
    return buffer;
}

bool intersects(const RECT& a, const RECT& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

RECT inflated(RECT r, int amount) {
    InflateRect(&r, amount, amount);
    return r;
}

bool isEmptyRect(const RECT& r) {
    return r.right <= r.left || r.bottom <= r.top;
}

struct StressMessage {
    std::wstring text;
    bool final = false;
};

}  // namespace

App::App(HINSTANCE instance) : instance_(instance) {}

// ---------------------------------------------------------------------------
// Startup / shutdown
// ---------------------------------------------------------------------------

void App::parseCommandLine() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return;
    }
    const auto valueOf = [](const std::wstring& arg, const wchar_t* prefix, int fallback) {
        const std::wstring p(prefix);
        if (arg.size() <= p.size()) {
            return fallback;
        }
        try {
            return std::stoi(arg.substr(p.size()));
        } catch (...) {
            return fallback;
        }
    };
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--retried") {
            retried_ = true;
        } else if (arg.rfind(L"--auto-retry=", 0) == 0) {
            const int mode = valueOf(arg, L"--auto-retry=", -1);
            if (mode >= 0 && mode <= 2) {
                autoRetryMode_ = mode;
            }
        } else if (arg.rfind(L"--auto-stress=", 0) == 0) {
            autoStressOverride_ = valueOf(arg, L"--auto-stress=", -1);
        }
    }
    LocalFree(argv);
}

int App::run() {
    if (!elevateIfNeeded()) {
        return 0;
    }
    parseCommandLine();

    HANDLE singleInstance =
        CreateMutexW(nullptr, TRUE, L"Local\\WinAutoUpdaterSingleInstanceMutex");
    if (!singleInstance) {
        MessageBoxW(nullptr, L"Failed to create the single-instance lock.", kAppTitle,
                    MB_OK | MB_ICONERROR);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleInstance);
        return 0;
    }

    const auto releaseSingleInstance = [&]() {
        if (singleInstance) {
            ReleaseMutex(singleInstance);
            CloseHandle(singleInstance);
            singleInstance = nullptr;
        }
    };

    ui::startup();

    if (!createUi()) {
        MessageBoxW(nullptr, L"Failed to create the application window.", kAppTitle,
                    MB_OK | MB_ICONERROR);
        ui::shutdown();
        releaseSingleInstance();
        return 1;
    }

    // Ensure Desktop\helpers\ + stress.ini / uia_stress.ps1 exist.
    Stress::ensureAssets(currentExecutable());
    // Ready by the time "Relatório" is clicked (the licensing query is slow).
    startHealthCheck();
    // Default the chooser's "auto stress" toggle to the AutoRunStress setting.
    autoStressAfterUpdate_ = Stress::loadConfig(currentExecutable()).autoRunStress;
    if (autoStressOverride_ >= 0) {
        autoStressAfterUpdate_ = autoStressOverride_ != 0;
    }
    refreshHelperStatus();

    openLogFile();

    logger_.setStatusSink([this](std::wstring_view message) {
        if (!uiDoneMode_) {
            postText(hwnd_, WM_APP_STATUS, message);
        }
    });

    logger_.setLogSink([this](std::wstring_view message) {
        writeLogLine(message);
        if (!uiDoneMode_) {
            postText(hwnd_, WM_APP_LOG, message);
        }
    });

    // Progress sink is unused — progress goes only to the ring via postProgress.
    logger_.setProgressSink([](std::wstring_view) {});

    loadExcludedTitles();
    refreshFilterCaption();
    appendLog(L"Win Auto Updater iniciado.");
    appendLog(L"Pasta helpers: " + Stress::helpersDir(currentExecutable()).wstring());
    appendLog(L"Filtro updates: helpers\\update_filter.txt (" +
              std::to_wstring(excludedTitles_.size()) + L" bloqueada(s)).");

    // After a reboot mid-update, state.json has phase=waiting_reboot — jump
    // straight back into the update worker (same mode as before the restart).
    // The same happens when this process is the automatic retry after an error.
    // Fresh launches still open on the chooser.
    {
        StateManager stateManager;
        const auto savedState = stateManager.load();
        if (savedState.phase == L"waiting_reboot") {
            appendLog(retried_ ? L"Reabertura automática após erro — a retomar as atualizações."
                               : L"Reinício detetado — a retomar as atualizações automaticamente.");
            UpdateMode mode = UpdateMode::Full;
            if (savedState.updateMode == 1 || savedState.withoutDrivers) {
                mode = UpdateMode::NoDrivers;
            } else if (savedState.updateMode == 2) {
                mode = UpdateMode::DriversOnly;
            }
            beginUpdate(mode);
            setPhase(retried_ ? L"Nova tentativa automática" : L"A retomar após reinício");
            setCurrent(mode == UpdateMode::NoDrivers
                           ? L"A continuar (só Windows, sem drivers)..."
                           : (mode == UpdateMode::DriversOnly ? L"A continuar (só drivers)..."
                                                              : L"A continuar as atualizações..."));
        } else if (autoRetryMode_ >= 0) {
            appendLog(L"Reabertura automática após erro — nova tentativa de atualização.");
            beginUpdate(static_cast<UpdateMode>(autoRetryMode_));
            setPhase(L"Nova tentativa automática");
            setCurrent(L"A ferramenta foi reaberta após um erro — a tentar de novo...");
        }
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    if (stressThread_.joinable()) {
        stressThread_.join();
    }

    releaseSurfaces();
    if (appIcon_) {
        DestroyIcon(appIcon_);
        appIcon_ = nullptr;
    }
    ui::shutdown();

    releaseSingleInstance();
    return static_cast<int>(msg.wParam);
}

bool App::elevateIfNeeded() {
    if (isElevated()) {
        return true;
    }

    const auto exe = currentExecutable();
    if (exe.empty()) {
        MessageBoxW(nullptr, L"Unable to locate the executable path.", kAppTitle,
                    MB_OK | MB_ICONERROR);
        return false;
    }

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&info)) {
        if (GetLastError() != ERROR_CANCELLED) {
            MessageBoxW(nullptr, L"Administrator privileges are required.", kAppTitle,
                        MB_OK | MB_ICONERROR);
        }
        return false;
    }

    if (info.hProcess) {
        CloseHandle(info.hProcess);
    }
    return false;
}

bool App::ensureInternet() {
    DWORD flags = 0;
    return InternetGetConnectedState(&flags, 0) == TRUE;
}

void App::openLogFile() {
    const auto tempDir = StateManager::baseDir();
    if (tempDir.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(tempDir, ec);
    const auto logPath = tempDir / L"updater.log";

    // The log is appended to (not truncated) so the cause of a failure survives
    // the automatic close-and-reopen. It is only reset once it grows large.
    const auto size = std::filesystem::file_size(logPath, ec);
    const bool fresh = ec || size == 0 || size > 2 * 1024 * 1024;
    {
        std::lock_guard lock(logMutex_);
        logFile_.open(logPath, std::ios::binary | (fresh ? std::ios::trunc : std::ios::app));
        if (logFile_.is_open() && fresh) {
            logFile_ << "\xEF\xBB\xBF";
        }
    }
    writeLogLine(L"");
    writeLogLine(L"========== Nova sessão ==========");
}

void App::writeLogLine(std::wstring_view message) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char stamp[40]{};
    snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u %02u:%02u:%02u  ", now.wYear, now.wMonth,
             now.wDay, now.wHour, now.wMinute, now.wSecond);
    const std::string utf8 = toUtf8(message);

    std::lock_guard lock(logMutex_);
    if (!logFile_.is_open()) {
        return;
    }
    logFile_ << stamp << utf8 << "\r\n";
    logFile_.flush();
}

// ---------------------------------------------------------------------------
// Window creation and sizing
// ---------------------------------------------------------------------------

void App::initWidgets() {
    const auto add = [this](int id, const wchar_t* text, const wchar_t* sub, ui::ButtonStyle style,
                            ui::Icon icon, bool toggle = false) {
        Widget w;
        w.id = id;
        w.text = text;
        w.sub = sub;
        w.style = style;
        w.icon = icon;
        w.toggle = toggle;
        widgets_.push_back(std::move(w));
    };
    using ui::ButtonStyle;
    using ui::Icon;
    widgets_.clear();
    add(IDC_UPDATE, L"Atualizar tudo", L"Windows Update + drivers + antivírus", ButtonStyle::Primary,
        Icon::Download);
    add(IDC_UPDATE_NO_DRIVERS, L"Só Windows", L"Sem drivers", ButtonStyle::Glass,
        Icon::Window);
    add(IDC_UPDATE_DRIVERS_ONLY, L"Só drivers", L"Todos os dispositivos", ButtonStyle::Glass,
        Icon::Chip);
    add(IDC_CONFIGURE_UPDATES, L"Filtro de updates", L"Escolher o que instalar", ButtonStyle::Glass,
        Icon::Filter);
    add(IDC_STRESS_TOGGLE, L"Testes automáticos após atualizar", L"", ButtonStyle::Glass,
        Icon::None, true);
    add(IDC_RUN_TESTS, L"Testes automáticos", L"Abre as ferramentas e reproduz a macro",
        ButtonStyle::Accent, Icon::Play);
    add(IDC_OPEN_TOOLS, L"Abrir ferramentas", L"Sem macro", ButtonStyle::Glass, Icon::Grid);
    add(IDC_MONITOR, L"Sensores", L"Hardware · bateria", ButtonStyle::Glass, Icon::Pulse);
    add(IDC_RECORD_MACRO, L"Gravar macro", L"MacroHelper · F10 para parar", ButtonStyle::Glass,
        Icon::Record);
    add(IDC_REOPEN_TOGGLE, L"Reabrir após reinício", L"", ButtonStyle::Glass, Icon::None, true);
    add(IDC_RETRY, L"Tentar novamente", L"", ButtonStyle::Primary, Icon::Retry);
    add(IDC_GUIDE, L"Guia", L"", ButtonStyle::Ghost, Icon::Info);
    add(IDC_REPORT, L"Relatório", L"", ButtonStyle::Glass, Icon::Document);
    add(IDC_UNINSTALL, L"Desinstalar", L"", ButtonStyle::Danger, Icon::None);
    add(IDC_CLOSE, L"Fechar", L"", ButtonStyle::Glass, Icon::None);
}

bool App::createUi() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = App::wndProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;  // the whole client area is painted by render()
    wc.lpszClassName = L"WinAutoUpdaterWindow";
    wc.hIcon = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = wc.hIcon;

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    initWidgets();

    // Resizable + maximizable: the layout scales with the client area, so the
    // window works from 800x600 panels up to 4K at any Windows scaling.
    hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, kAppTitle,
                            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                            kDesignW, kDesignH, nullptr, nullptr, instance_, this);
    if (!hwnd_) {
        return false;
    }

    ui::applyDarkFrame(hwnd_);
    allowClose_ = true;
    lastCurrent_ = kHomeHint;

    fitWindowToScreen();
    layout();
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);

    SetTimer(hwnd_, kAnimTimerId, kAnimIntervalMs, nullptr);
    return true;
}

// Sizes the window for the current monitor: the design size at the monitor's
// DPI, shrunk as needed to fit the work area (small or low-resolution screens),
// then centred. Called at startup and whenever the display mode changes.
void App::fitWindowToScreen() {
    if (!hwnd_ || IsZoomed(hwnd_) || IsIconic(hwnd_)) {
        return;
    }
    const UINT dpi = ui::dpiForWindow(hwnd_);
    const RECT work = ui::workAreaFor(hwnd_);
    const int workW = work.right - work.left;
    const int workH = work.bottom - work.top;

    const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE));
    RECT frame{0, 0, 0, 0};
    ui::adjustWindowRect(&frame, style, exStyle, dpi);
    const int frameW = frame.right - frame.left;
    const int frameH = frame.bottom - frame.top;

    const int breathing = 12;  // keep a sliver of desktop visible around the window
    const float availW = static_cast<float>(std::max(200, workW - frameW - breathing));
    const float availH = static_cast<float>(std::max(150, workH - frameH - breathing));

    float scale = static_cast<float>(dpi) / 96.0f;
    scale = std::min(scale, availW / static_cast<float>(kDesignW));
    scale = std::min(scale, availH / static_cast<float>(kDesignH));
    scale = std::max(scale, 0.4f);
    fitScale_ = scale;

    const int clientW = static_cast<int>(std::lround(kDesignW * scale));
    const int clientH = static_cast<int>(std::lround(kDesignH * scale));
    const int winW = clientW + frameW;
    const int winH = clientH + frameH;
    const int x = work.left + std::max(0, (workW - winW) / 2);
    const int y = work.top + std::max(0, (workH - winH) / 2);
    SetWindowPos(hwnd_, nullptr, x, y, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE);
}

int App::px(float du) const {
    return static_cast<int>(std::lround(du * scale_));
}

App::Screen App::screen() const {
    if (choosing_) {
        return Screen::Home;
    }
    return uiDoneMode_ ? Screen::Done : Screen::Working;
}

App::Widget* App::widget(int id) {
    for (auto& w : widgets_) {
        if (w.id == id) {
            return &w;
        }
    }
    return nullptr;
}

void App::setWidgetText(int id, const std::wstring& text) {
    if (Widget* w = widget(id)) {
        if (w->text != text) {
            w->text = text;
            invalidateWidget(id);
        }
    }
}

void App::setWidgetEnabled(int id, bool enabled) {
    if (Widget* w = widget(id)) {
        if (w->enabled != enabled) {
            w->enabled = enabled;
            invalidateWidget(id);
        }
    }
}

void App::invalidate(const RECT* rect) {
    if (hwnd_) {
        InvalidateRect(hwnd_, rect, FALSE);
    }
}

void App::invalidateWidget(int id) {
    if (Widget* w = widget(id)) {
        if (w->visible) {
            // Accent buttons paint a glow outside their bounds.
            const RECT area = inflated(w->rc, px(14.0f));
            invalidate(&area);
        }
    }
}

void App::place(int id, int x, int y, int w, int h) {
    if (Widget* item = widget(id)) {
        item->rc = RECT{x, y, x + w, y + h};
        item->visible = true;
    }
}

void App::layout() {
    if (!hwnd_) {
        return;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) {
        return;
    }
    layout(rc.right, rc.bottom);
    invalidate();
}

void App::layout(int width, int height) {
    clientW_ = std::max(1, width);
    clientH_ = std::max(1, height);
    scale_ = std::clamp(std::min(static_cast<float>(clientW_) / static_cast<float>(kDesignW),
                                 static_cast<float>(clientH_) / static_cast<float>(kDesignH)),
                        0.35f, 5.0f);

    for (auto& w : widgets_) {
        w.visible = false;
    }
    cardLeft_ = cardRight_ = hintRect_ = chipsRect_ = RECT{};
    heroRect_ = ringRect_ = statsRect_ = activityRect_ = detailRect_ = healthRect_ = RECT{};

    const int margin = px(26.0f);
    const int iconSize = px(38.0f);
    iconRect_ = RECT{margin, px(20.0f), margin + iconSize, px(20.0f) + iconSize};
    pillRect_ = RECT{clientW_ - margin - px(210.0f), px(24.0f), clientW_ - margin,
                     px(24.0f) + px(30.0f)};

    if (iconSize != appIconSize_) {
        if (appIcon_) {
            DestroyIcon(appIcon_);
        }
        appIcon_ = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APPICON),
                                                 IMAGE_ICON, iconSize, iconSize, LR_DEFAULTCOLOR));
        appIconSize_ = iconSize;
    }

    // Footer: Desinstalar + Fechar on the right on every screen.
    const int footerH = px(40.0f);
    const int footerY = clientH_ - margin - footerH;
    const int closeW = px(124.0f);
    const int uninstallW = px(150.0f);
    const int gap = px(10.0f);
    place(IDC_CLOSE, clientW_ - margin - closeW, footerY, closeW, footerH);
    place(IDC_UNINSTALL, clientW_ - margin - closeW - gap - uninstallW, footerY, uninstallW,
          footerH);
    footerTextRect_ = RECT{margin, footerY, clientW_ - margin - closeW - gap - uninstallW - px(16.0f),
                           footerY + footerH};

    const int top = px(78.0f) + px(16.0f);
    const int bottom = footerY - px(16.0f);
    switch (screen()) {
        case Screen::Home:
            layoutHome(top, bottom);
            break;
        case Screen::Working:
            layoutWorking(top, bottom);
            break;
        case Screen::Done:
            layoutDone(top, bottom);
            break;
    }
}

// When the window is taller than the design aspect (4:3 / 5:4 screens, a
// maximised window), the rows grow a little instead of leaving a big empty band.
static float verticalStretch(int available, int natural) {
    if (natural <= 0 || available <= natural) {
        return 1.0f;
    }
    return std::min(1.32f, static_cast<float>(available) / static_cast<float>(natural));
}

void App::layoutHome(int top, int bottom) {
    const int margin = px(26.0f);
    const float v = verticalStretch(bottom - top, px(322.0f + 14.0f + 46.0f));
    const auto vpx = [&](float du) { return static_cast<int>(std::lround(du * scale_ * v)); };

    const int headerH = px(46.0f);  // card caption strip (not stretched)
    const int pad = px(20.0f);
    const int rowGap = vpx(12.0f);
    const int bigH = vpx(64.0f);
    const int midH = vpx(56.0f);
    const int smallH = vpx(50.0f);
    const int cardH = headerH + bigH + midH + smallH * 2 + rowGap * 3 + pad;
    const int hintGap = vpx(14.0f);
    const int hintH = vpx(46.0f);
    const int blockH = cardH + hintGap + hintH;
    const int y0 = top + std::max(0, (bottom - top - blockH) / 2);

    const int gap = px(18.0f);
    const int colW = (clientW_ - margin * 2 - gap) / 2;
    cardLeft_ = RECT{margin, y0, margin + colW, y0 + cardH};
    cardRight_ = RECT{margin + colW + gap, y0, clientW_ - margin, y0 + cardH};

    const int colGap = px(12.0f);
    {
        const int x = cardLeft_.left + pad;
        const int w = (cardLeft_.right - cardLeft_.left) - pad * 2;
        const int half = (w - colGap) / 2;
        int y = y0 + headerH;
        place(IDC_UPDATE, x, y, w, bigH);
        y += bigH + rowGap;
        place(IDC_UPDATE_NO_DRIVERS, x, y, half, midH);
        place(IDC_UPDATE_DRIVERS_ONLY, x + half + colGap, y, w - half - colGap, midH);
        y += midH + rowGap;
        place(IDC_CONFIGURE_UPDATES, x, y, w, smallH);
        y += smallH + rowGap;
        place(IDC_STRESS_TOGGLE, x, y, w, smallH);
    }
    {
        const int x = cardRight_.left + pad;
        const int w = (cardRight_.right - cardRight_.left) - pad * 2;
        const int half = (w - colGap) / 2;
        int y = y0 + headerH;
        place(IDC_RUN_TESTS, x, y, w, bigH);
        y += bigH + rowGap;
        place(IDC_OPEN_TOOLS, x, y, half, midH);
        place(IDC_MONITOR, x + half + colGap, y, w - half - colGap, midH);
        y += midH + rowGap;
        place(IDC_RECORD_MACRO, x, y, w, smallH);
        y += smallH + rowGap;
        chipsRect_ = RECT{x, y, x + w, y + smallH};
    }

    hintRect_ = RECT{margin, y0 + cardH + hintGap, clientW_ - margin, y0 + cardH + hintGap + hintH};

    const Widget* close = widget(IDC_CLOSE);
    if (close != nullptr) {
        place(IDC_GUIDE, margin, close->rc.top, px(104.0f), close->rc.bottom - close->rc.top);
        place(IDC_REPORT, margin + px(114.0f), close->rc.top, px(136.0f),
              close->rc.bottom - close->rc.top);
    }
}

void App::layoutWorking(int top, int bottom) {
    const int margin = px(26.0f);
    const float v = verticalStretch(bottom - top, px(178.0f + 14.0f + 74.0f + 14.0f + 98.0f));
    const auto vpx = [&](float du) { return static_cast<int>(std::lround(du * scale_ * v)); };

    const int heroH = vpx(178.0f);
    const int statsH = vpx(74.0f);
    const int activityH = vpx(98.0f);
    const int gap = vpx(14.0f);
    const int blockH = heroH + gap + statsH + gap + activityH;
    const int y0 = top + std::max(0, (bottom - top - blockH) / 2);

    heroRect_ = RECT{margin, y0, clientW_ - margin, y0 + heroH};
    const int ringD = vpx(124.0f);
    const int ringX = margin + px(30.0f);
    const int ringY = y0 + (heroH - ringD) / 2;
    ringRect_ = RECT{ringX, ringY, ringX + ringD, ringY + ringD};
    statsRect_ = RECT{margin, y0 + heroH + gap, clientW_ - margin, y0 + heroH + gap + statsH};
    activityRect_ = RECT{margin, statsRect_.bottom + gap, clientW_ - margin,
                         statsRect_.bottom + gap + activityH};
}

void App::layoutDone(int top, int bottom) {
    const int margin = px(26.0f);
    const int gap = px(12.0f);
    int y = top;

    heroRect_ = RECT{margin, y, clientW_ - margin, y + px(112.0f)};
    y = heroRect_.bottom + gap;

    if (showDoneStats_) {
        statsRect_ = RECT{margin, y, clientW_ - margin, y + px(62.0f)};
        y = statsRect_.bottom + gap;
    }

    // Windows activation + Device Manager, side by side.
    healthRect_ = RECT{margin, y, clientW_ - margin, y + px(58.0f)};
    y = healthRect_.bottom + gap;

    const bool actions = uninstallState_ == 0;
    const int actionsH = px(44.0f);
    const int detailBottom = actions ? bottom - actionsH - gap : bottom;
    detailRect_ = RECT{margin, y, clientW_ - margin, std::max(y + px(40.0f), detailBottom)};

    if (!actions) {
        return;
    }
    const int actionsY = bottom - actionsH;
    const int fullW = clientW_ - margin * 2;
    if (doneSuccess_) {
        const int w = (fullW - gap * 3) / 4;
        place(IDC_OPEN_TOOLS, margin, actionsY, w, actionsH);
        place(IDC_RUN_TESTS, margin + w + gap, actionsY, w, actionsH);
        place(IDC_MONITOR, margin + (w + gap) * 2, actionsY, w, actionsH);
        place(IDC_REPORT, margin + (w + gap) * 3, actionsY, fullW - (w + gap) * 3, actionsH);
        const Widget* close = widget(IDC_CLOSE);
        if (close != nullptr) {
            place(IDC_REOPEN_TOGGLE, margin, close->rc.top, px(290.0f),
                  close->rc.bottom - close->rc.top);
        }
    } else {
        place(IDC_RETRY, margin, actionsY, px(230.0f), actionsH);
        place(IDC_REPORT, margin + px(230.0f) + gap, actionsY, px(170.0f), actionsH);
    }
}

// ---------------------------------------------------------------------------
// Text / state setters
// ---------------------------------------------------------------------------

void App::setStatus(std::wstring message) {
    lastStatus_ = std::move(message);
    setPhase(lastStatus_);
}

void App::setPhase(std::wstring message) {
    lastPhase_ = std::move(message);
    if (screen() == Screen::Working) {
        invalidate(&heroRect_);
    }
}

void App::setCurrent(std::wstring message) {
    lastCurrent_ = std::move(message);
    switch (screen()) {
        case Screen::Home:
            invalidate(&hintRect_);
            break;
        case Screen::Working:
            invalidate(&heroRect_);
            break;
        case Screen::Done:
            break;
    }
}

void App::setProgressPercent(int percent) {
    percent = std::clamp(percent, 0, 100);
    if (percent == lastPercent_) {
        return;
    }
    lastPercent_ = percent;
    if (screen() == Screen::Working) {
        const RECT area = inflated(ringRect_, px(12.0f));
        invalidate(&area);
    }
}

void App::setRingPhase(RingPhase phase) {
    ringPhase_ = phase;
    lastPercent_ = 0;
    if (screen() == Screen::Working) {
        invalidate(&heroRect_);
    }
}

void App::pushRecentLog(std::wstring message) {
    message = sanitizeLogLine(std::move(message));
    if (isNoisyLogLine(message)) {
        return;
    }
    recentLog_.push_back(trimLeft(message));
    while (recentLog_.size() > kMaxRecentLog) {
        recentLog_.pop_front();
    }
    if (screen() == Screen::Working) {
        invalidate(&activityRect_);
    }
}

// UI-thread log line: goes to updater.log and to the small activity block.
void App::appendLog(std::wstring message) {
    writeLogLine(message);
    pushRecentLog(std::move(message));
}

void App::applyHint(const std::wstring& hint) {
    if (screen() == Screen::Done) {
        doneHint_ = hint;
        detailStickBottom_ = true;
        invalidate(&detailRect_);
    } else {
        setCurrent(hint);
    }
}

void App::refreshHelperStatus() {
    const auto exe = currentExecutable();
    std::error_code ec;
    const bool tools = std::filesystem::is_directory(Stress::toolsBaseDir(exe), ec);
    const bool helper = std::filesystem::exists(Stress::macroHelperPath(exe), ec);
    const bool macro =
        std::filesystem::exists(Stress::macroFilePath(exe, Stress::loadConfig(exe)), ec);
    if (tools != toolsPresent_ || helper != helperPresent_ || macro != macroPresent_) {
        toolsPresent_ = tools;
        helperPresent_ = helper;
        macroPresent_ = macro;
        if (!isEmptyRect(chipsRect_)) {
            invalidate(&chipsRect_);
        }
    }
}

void App::refreshFilterCaption() {
    if (Widget* w = widget(IDC_CONFIGURE_UPDATES)) {
        w->sub = excludedTitles_.empty()
                     ? std::wstring(L"Nenhuma atualização bloqueada")
                     : std::to_wstring(excludedTitles_.size()) + L" bloqueada(s) no ficheiro";
        invalidateWidget(IDC_CONFIGURE_UPDATES);
    }
}

void App::showGuide() {
    MessageBoxW(hwnd_, kGuideText, L"Guia — Win Auto Updater", MB_OK | MB_ICONINFORMATION);
}

bool App::shouldPostProgress(int percent) const {
    if (uiDoneMode_) {
        return false;
    }
    const auto now = nowMs();
    const auto lastMs = lastProgressPostMs_.load();
    const int lastPct = lastPostedPercent_.load();
    if (percent == 100 || percent == 0) {
        return true;
    }
    if (percent == lastPct && (now - lastMs) < 120) {
        return false;
    }
    // Much tighter throttle than before so the ring visibly tracks reality.
    if ((now - lastMs) < 60 && percent != 100) {
        return false;
    }
    return true;
}

void App::postProgress(int percent, std::wstring_view title) {
    if (!shouldPostProgress(percent)) {
        return;
    }
    lastPostedPercent_ = percent;
    lastProgressPostMs_ = nowMs();

    auto* pct = new int(percent);
    auto* titleCopy = heapCopy(title);
    if (!PostMessageW(hwnd_, WM_APP_PROGRESS, reinterpret_cast<WPARAM>(pct),
                      reinterpret_cast<LPARAM>(titleCopy))) {
        delete pct;
        delete titleCopy;
    }
}

// ---------------------------------------------------------------------------
// Finished / uninstall
// ---------------------------------------------------------------------------

void App::showFinishedScreen(bool success, const std::wstring& detail) {
    uiDoneMode_ = true;
    finished_ = true;
    allowClose_ = true;
    choosing_ = false;
    doneSuccess_ = success;
    uninstallState_ = 0;
    KillTimer(hwnd_, kRetryTimerId);

    doneTitle_ = success ? L"Concluído — este PC está pronto" : L"Interrompido — ocorreu um erro";
    showDoneStats_ = true;
    {
        const long long start = sessionStartUnix_;
        doneSeconds_ = start > 0 ? unixNow() - start : 0;
    }

    std::wstring summary;
    {
        if (success) {
            if (uiStats_.failed > 0) {
                doneSubtitle_ = L"As atualizações disponíveis foram processadas — algumas falharam "
                                L"(ver contadores).";
            } else if (updateMode_ == UpdateMode::DriversOnly) {
                doneSubtitle_ = L"Todos os drivers disponíveis foram instalados — nenhuma "
                                L"atualização do Windows foi feita.";
            } else if (updateMode_ == UpdateMode::NoDrivers) {
                doneSubtitle_ = L"Todas as atualizações do Windows foram instaladas — nenhum "
                                L"driver foi instalado.";
            } else {
                doneSubtitle_ = L"Todas as atualizações disponíveis foram instaladas.";
            }
            const int done = uiStats_.installed;
            const wchar_t* noun = updateMode_ == UpdateMode::DriversOnly
                                      ? (done == 1 ? L" driver instalado" : L" drivers instalados")
                                      : (done == 1 ? L" atualização instalada"
                                                   : L" atualizações instaladas");
            summary += std::to_wstring(done) + noun + L" com sucesso em " +
                       formatDuration(doneSeconds_) +
                       (runNumber_ > 1 ? L" (" + std::to_wstring(runNumber_ - 1) +
                                             (runNumber_ - 1 == 1 ? L" reinício)" : L" reinícios)")
                                       : std::wstring()) +
                       L".\r\n\r\n";
        } else {
            const std::wstring headline =
                firstLine(detail.empty() ? L"Ocorreu um erro durante o processo de atualização."
                                         : detail);
            doneSubtitle_ = headline;
            summary += (detail.empty() ? headline : detail) + L"\r\n\r\n";
            summary += retried_ ? L"A ferramenta já foi reaberta automaticamente uma vez e o erro "
                                  L"repetiu-se. Usa \"Tentar novamente\" ou conclui em Definições "
                                  L"→ Windows Update.\r\n\r\n"
                                : L"Usa \"Tentar novamente\" para fechar e reabrir a ferramenta.\r\n\r\n";
        }

        if (uiStats_.avUpdated > 0) {
            summary += L"Antivírus: Microsoft Defender atualizado.\r\n\r\n";
        } else if (uiStats_.avFailed > 0) {
            summary += L"Antivírus: não foi possível atualizar o Microsoft Defender "
                       L"automaticamente (detalhes em updater.log). Atualiza em Segurança do "
                       L"Windows → Proteção contra vírus e ameaças.\r\n\r\n";
        }

        if (!repairLog_.empty()) {
            summary += L"Windows Update: " + repairLog_ + L".\r\n\r\n";
        }

        if (!postSummary_.empty()) {
            summary += L"Configuração pós-atualização:\r\n" + postSummary_ + L"\r\n";
        }

        if (updateWithoutDrivers_) {
            summary += L"O Windows Update fica bloqueado para drivers neste PC (política "
                       L"ExcludeWUDriversInQualityUpdate). \"Atualizar tudo\" ou \"Só drivers\" "
                       L"voltam a permitir.\r\n\r\n";
        }
    }

    if (success) {
        summary += L"Podes fechar esta janela, correr os testes ou desinstalar a ferramenta.";
    }

    doneSummary_ = summary;
    doneHint_.clear();
    stressLog_.clear();
    saveSessionInfo();
    // Drivers may have changed: check activation + Device Manager again.
    startHealthCheck();
    detailScroll_ = 0;
    detailStickBottom_ = false;

    setWidgetText(IDC_RUN_TESTS, L"Testes automáticos");
    setWidgetText(IDC_OPEN_TOOLS, L"Abrir ferramentas");
    setWidgetText(IDC_CLOSE, L"Fechar");
    setWidgetText(IDC_UNINSTALL, L"Desinstalar");
    setWidgetEnabled(IDC_RUN_TESTS, true);
    setWidgetEnabled(IDC_OPEN_TOOLS, true);
    setWidgetEnabled(IDC_MONITOR, true);
    setWidgetEnabled(IDC_CLOSE, true);
    setWidgetEnabled(IDC_UNINSTALL, true);
    setWidgetEnabled(IDC_REOPEN_TOGGLE, true);

    if (success) {
        // Reflect the real state of the logon task (it is not stored in memory
        // across launches): ON only if the tool will actually reopen.
        reopenAfterRestart_ = Scheduler(currentExecutable()).exists();
    }

    layout();

    // "After update: run stress tests" — kick off the bench once the update ends.
    if (success && autoStressAfterUpdate_ && !autoStressStarted_) {
        autoStressStarted_ = true;
        runStressTests();
    }
}

void App::performUninstall() {
    const int confirm = MessageBoxW(
        hwnd_,
        L"Desinstalar o Win Auto Updater?\r\n\r\n"
        L"Vai apagar:\r\n"
        L"• Tarefa de reabertura automática\r\n"
        L"• Pasta helpers\\ (programas de teste, macro, MacroHelper, …)\r\n"
        L"• Estado temporário\r\n"
        L"• SingleUpdate.exe (apagado no próximo reinício)\r\n\r\n"
        L"(Os instaladores NVIDIA/AMD no Ambiente de Trabalho mantêm-se.)\r\n\r\n"
        L"Isto não se pode anular. Continuar?",
        L"Desinstalar", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
    if (confirm != IDOK) {
        return;
    }

    // Immediate on-screen feedback (before the background work).
    choosing_ = false;
    uiDoneMode_ = true;
    uninstallState_ = 1;
    doneSuccess_ = true;
    showDoneStats_ = false;
    allowClose_ = false;
    doneTitle_ = L"A desinstalar…";
    doneSubtitle_ = L"A remover a tarefa agendada e a pasta helpers\\. Aguarda um momento.";
    doneSummary_ = L"A remover:\r\n"
                   L"• Tarefa de reabertura automática\r\n"
                   L"• Pasta helpers\\ (ferramentas, macro, MacroHelper, …)\r\n"
                   L"• Estado temporário";
    doneHint_.clear();
    stressLog_.clear();
    detailScroll_ = 0;
    setWidgetEnabled(IDC_UNINSTALL, false);
    setWidgetText(IDC_UNINSTALL, L"A desinstalar...");
    setWidgetEnabled(IDC_CLOSE, false);
    layout();
    if (hwnd_) {
        UpdateWindow(hwnd_);
    }

    // The log lives in the temp folder that is about to be removed.
    {
        std::lock_guard lock(logMutex_);
        if (logFile_.is_open()) {
            logFile_.close();
        }
    }

    // Task Scheduler COM can block for seconds on the UI thread — do it off-thread.
    const auto exe = currentExecutable();
    std::thread([this, exe] {
        Scheduler scheduler(exe);
        scheduler.remove();
        StateManager stateManager;
        stateManager.remove();
        Cleanup::removeTempFiles();
        Cleanup::removeBundle(exe);
        if (!exe.empty()) {
            // Self-delete on reboot (file is locked while we run).
            MoveFileExW(exe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        PostMessageW(hwnd_, WM_APP_UNINSTALL_DONE, 0, 0);
    }).detach();
}

// ---------------------------------------------------------------------------
// Automatic close-and-reopen after a failure
// ---------------------------------------------------------------------------

// Starts a fresh copy of the tool that waits for this process to exit and then
// re-runs the same update mode. Returns false when the new process could not
// be started (the caller then shows the normal error screen).
bool App::relaunchSelf(bool markRetried) {
    const auto exe = currentExecutable();
    if (exe.empty()) {
        return false;
    }
    std::wstring args = L"--wait-pid=" + std::to_wstring(GetCurrentProcessId()) +
                        L" --auto-retry=" + std::to_wstring(static_cast<int>(updateMode_)) +
                        L" --auto-stress=" + std::to_wstring(autoStressAfterUpdate_ ? 1 : 0);
    if (markRetried) {
        args += L" --retried";
    }
    std::wstring error;
    if (!launchDetached(exe, args, &error)) {
        writeLogLine(L"Reabertura automática falhou: " + error);
        return false;
    }
    writeLogLine(L"A fechar para reabrir automaticamente (" + args + L").");
    allowClose_ = true;
    running_ = false;
    DestroyWindow(hwnd_);
    return true;
}

bool App::scheduleAutoRetry(const std::wstring& message) {
    if (retried_ || screen() != Screen::Working) {
        return false;
    }
    pendingRetryError_ = message;
    retryCountdown_ = kAutoRetrySeconds;
    writeLogLine(L"ERRO: " + sanitizeLogLine(message));
    writeLogLine(L"A ferramenta vai fechar e reabrir sozinha (tentativa automática 1/1).");
    ringPhase_ = RingPhase::Checking;
    lastPercent_ = 0;
    setPhase(L"Falhou — a reabrir automaticamente");
    setCurrent(L"Fechar e reabrir costuma resolver. Nova tentativa em " +
               std::to_wstring(retryCountdown_) + L" s… (" + firstLine(message) + L")");
    SetTimer(hwnd_, kRetryTimerId, 1000, nullptr);
    return true;
}

// ---------------------------------------------------------------------------
// Update flow
// ---------------------------------------------------------------------------

void App::startWorker() {
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    workerThread_ = std::thread([this] {
        try {
            worker();
        } catch (const std::exception& ex) {
            const std::string what = ex.what();
            postText(hwnd_, WM_APP_ERROR,
                     L"Worker thread exception: " + std::wstring(what.begin(), what.end()));
        } catch (...) {
            postText(hwnd_, WM_APP_ERROR, L"Worker thread crashed with an unknown exception.");
        }
    });
}

void App::syncExcludedFromChoices() {
    // Merge titles shown in the dialog. Keep blocks for updates not present on this PC.
    // When enabling/disabling, also drop older aliases that normalize to the same family
    // (so KB504… → KB505… replaces the old line instead of stacking forever).
    for (const auto& choice : updateChoices_) {
        const std::wstring norm = UpdateEngine::normalizeTitle(choice.title);
        if (choice.enabled) {
            excludedTitles_.erase(choice.title);
            if (!norm.empty()) {
                for (auto it = excludedTitles_.begin(); it != excludedTitles_.end();) {
                    if (UpdateEngine::normalizeTitle(*it) == norm) {
                        it = excludedTitles_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        } else {
            if (!norm.empty()) {
                for (auto it = excludedTitles_.begin(); it != excludedTitles_.end();) {
                    if (UpdateEngine::normalizeTitle(*it) == norm) {
                        it = excludedTitles_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            excludedTitles_.insert(choice.title);
        }
    }
}

void App::saveExcludedTitles() const {
    const auto path = excludedTitlesPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::wofstream file(path);
    if (!file.is_open()) {
        return;
    }
    for (const auto& title : excludedTitles_) {
        file << title << L'\n';
    }
}

void App::loadExcludedTitles() {
    excludedTitles_.clear();
    const auto path = excludedTitlesPath();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return;
    }
    std::wifstream file(path);
    if (!file.is_open()) {
        return;
    }
    std::wstring line;
    while (std::getline(file, line)) {
        while (!line.empty() && (line.back() == L'\r' || line.back() == L'\n')) {
            line.pop_back();
        }
        if (!line.empty()) {
            excludedTitles_.insert(line);
        }
    }
}

void App::configureUpdates() {
    if (!choosing_) {
        return;
    }

    loadExcludedTitles();

    setCurrent(L"A pesquisar atualizações pendentes no Windows Update...");
    HCURSOR prev = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    const int busy[] = {IDC_CONFIGURE_UPDATES, IDC_UPDATE, IDC_UPDATE_NO_DRIVERS,
                        IDC_UPDATE_DRIVERS_ONLY};
    for (int id : busy) {
        setWidgetEnabled(id, false);
    }
    if (hwnd_) {
        UpdateWindow(hwnd_);
    }

    std::wstring error;
    const auto titles = UpdateEngine::listPendingTitles(&error);

    SetCursor(prev);
    for (int id : busy) {
        setWidgetEnabled(id, true);
    }

    if (titles.empty()) {
        const std::wstring msg =
            error.empty() ? L"Não há atualizações pendentes neste momento."
                          : (L"Não foi possível listar as atualizações:\r\n" + error);
        MessageBoxW(hwnd_, msg.c_str(), L"Filtro de updates", MB_OK | MB_ICONINFORMATION);
        setCurrent(kHomeHint);
        return;
    }

    std::vector<UpdateChoice> next;
    next.reserve(titles.size());
    for (const auto& title : titles) {
        const bool enabled = !UpdateEngine::isTitleBlocked(title, excludedTitles_);
        next.push_back(UpdateChoice{title, enabled});
    }

    if (!showUpdatePickerDialog(hwnd_, instance_, &next)) {
        setCurrent(kHomeHint);
        return;
    }

    updateChoices_ = std::move(next);
    syncExcludedFromChoices();
    saveExcludedTitles();
    refreshFilterCaption();

    size_t blockedHere = 0;
    for (const auto& c : updateChoices_) {
        if (!c.enabled) {
            ++blockedHere;
        }
    }
    setCurrent(L"Filtro guardado em helpers\\update_filter.txt — " +
               std::to_wstring(updateChoices_.size() - blockedHere) + L" a instalar, " +
               std::to_wstring(blockedHere) + L" bloqueada(s) neste PC (" +
               std::to_wstring(excludedTitles_.size()) + L" no ficheiro).");
    appendLog(L"Filtro updates guardado: " + std::to_wstring(excludedTitles_.size()) +
              L" título(s) bloqueado(s) em helpers\\update_filter.txt.");
}

void App::beginUpdate(UpdateMode mode) {
    if (!choosing_) {
        return;
    }
    choosing_ = false;
    updateMode_ = mode;
    updateWithoutDrivers_ = (mode == UpdateMode::NoDrivers);

    // The update filter applies to every mode.
    loadExcludedTitles();

    allowClose_ = false;
    setWidgetEnabled(IDC_CLOSE, false);
    setWidgetEnabled(IDC_UNINSTALL, false);

    workStartMs_ = nowMs();
    ringPhase_ = RingPhase::Preparing;
    lastPercent_ = 0;
    uiStats_ = UpdateStats{};
    recentLog_.clear();

    if (mode == UpdateMode::DriversOnly) {
        lastPhase_ = L"A preparar drivers";
        lastCurrent_ = L"A procurar drivers para todos os dispositivos (sem atualizações do Windows)...";
    } else {
        lastPhase_ = L"A iniciar";
        lastCurrent_ = L"A preparar o Win Auto Updater...";
    }
    layout();

    startWorker();
}

void App::runPostUpdateTasks() {
    postSummary_.clear();

    logger_.status(L"A finalizar este computador...");
    postText(hwnd_, WM_APP_PHASE, L"", static_cast<WPARAM>(RingPhase::Checking));
    postText(hwnd_, WM_APP_CURRENT, L"A definir a resolução recomendada do ecrã...");
    {
        std::wstring detail;
        Display::setMaxResolution(&detail);
        logger_.log(L"Ecrã: " + detail);
        postSummary_ += L"Ecrã: " + detail + L"\r\n";
    }

    logger_.status(L"A preparar drivers gráficos...");
    postText(hwnd_, WM_APP_CURRENT, L"A copiar o instalador AMD / NVIDIA para o Ambiente de Trabalho...");
    {
        const Drivers::Result driver = Drivers::downloadForSystem();
        logger_.log(L"Gráficos: " + driver.message);
        const std::wstring label =
            driver.detected ? driver.vendorName : std::wstring(L"não detetado");
        postSummary_ += L"Gráficos (" + label + L"): " + driver.message + L"\r\n";
    }

    if (Drivers::isLenovoMachine()) {
        logger_.status(L"Lenovo/ThinkPad detetado...");
        postText(hwnd_, WM_APP_CURRENT,
                 L"A copiar o Lenovo System Update para o Ambiente de Trabalho...");
        const Drivers::Result lenovo = Drivers::copyLenovoSystemUpdate();
        logger_.log(L"Lenovo: " + lenovo.message);
        postSummary_ += L"Lenovo: " + lenovo.message + L"\r\n";
    }

    // Settings → Windows Update only learns about a check when Windows' own
    // orchestrator runs one; without this it keeps saying the PC was last
    // checked months ago even though everything is installed.
    if (updateMode_ == UpdateMode::DriversOnly) {
        // A scan there would let Windows queue its own (non-driver) updates.
        logger_.log(L"Painel do Windows Update: não atualizado no modo só drivers.");
        postSummary_ += L"Painel do Windows Update: não foi tocado (modo só drivers — uma "
                        L"verificação do Windows ia começar a instalar atualizações do Windows).\r\n";
    } else {
        logger_.status(L"A atualizar o painel do Windows Update...");
        postText(hwnd_, WM_APP_CURRENT, L"A atualizar o painel Definições → Windows Update...");
        std::wstring detail;
        const bool ok = UpdateEngine::refreshSettingsPage(&detail);
        logger_.log(L"Painel do Windows Update: " + detail);
        postSummary_ += ok ? L"Painel do Windows Update: verificação pedida ao Windows — "
                             L"Definições → Windows Update passa a mostrar a verificação de hoje.\r\n"
                           : L"Painel do Windows Update: o Windows recusou a verificação (ver "
                             L"updater.log); abre Definições → Windows Update e clica em "
                             L"\"Procurar atualizações\".\r\n";
    }
}

void App::runStressTests() {
    if (stressRunning_ || dumping_) {
        return;
    }
    if (recording_) {
        // Stop silently: the user should have pressed F10 first; don't open files here.
        recorder_.stop();
        recording_ = false;
        setWidgetText(IDC_RECORD_MACRO, L"Gravar macro");
    }
    stressRunning_ = true;
    stressLog_.clear();

    setWidgetEnabled(IDC_RUN_TESTS, false);
    setWidgetText(IDC_RUN_TESTS, L"Testes a correr...");
    setWidgetEnabled(IDC_OPEN_TOOLS, false);
    applyHint(L"A iniciar a bancada de testes + macro...");
    invalidate(&pillRect_);

    if (stressThread_.joinable()) {
        stressThread_.join();
    }
    stressThread_ = std::thread([this] {
        const auto post = [this](std::wstring text, bool final) {
            auto* msg = new StressMessage{std::move(text), final};
            if (!PostMessageW(hwnd_, WM_APP_STRESS, 0, reinterpret_cast<LPARAM>(msg))) {
                delete msg;
            }
        };

        Stress::Callbacks callbacks;
        callbacks.log = [&](const std::wstring& m) { post(L"• " + m, false); };
        callbacks.status = [&](const std::wstring& m) { post(m, false); };

        try {
            // Set the maximum display resolution first so fullscreen tools
            // (FurMark, etc.) and the recorded macro coordinates line up.
            post(L"• A definir a resolução máxima do ecrã...", false);
            std::wstring displayDetail;
            Display::setMaxResolution(&displayDetail);
            post(L"• Ecrã: " + displayDetail, false);

            const auto config = Stress::loadConfig(currentExecutable());
            const Stress::Result result = Stress::run(config, callbacks, true);
            post(L"Concluído. " + result.message, true);
        } catch (const std::exception& ex) {
            const std::string what = ex.what();
            post(L"Testes de stress falharam: " + std::wstring(what.begin(), what.end()), true);
        } catch (...) {
            post(L"Testes de stress falharam (erro desconhecido).", true);
        }
    });
}

void App::openTestTools() {
    if (stressRunning_ || dumping_) {
        return;
    }
    // Recording keeps running: opening the tools is part of the capture workflow.
    stressRunning_ = true;
    stressLog_.clear();

    setWidgetEnabled(IDC_OPEN_TOOLS, false);
    setWidgetText(IDC_OPEN_TOOLS, L"A abrir...");
    setWidgetEnabled(IDC_RUN_TESTS, false);
    applyHint(L"A abrir as ferramentas de teste (MemTest por último, em cima). Sem replay.");
    invalidate(&pillRect_);

    if (stressThread_.joinable()) {
        stressThread_.join();
    }
    stressThread_ = std::thread([this] {
        const auto post = [this](std::wstring text, bool final) {
            auto* msg = new StressMessage{std::move(text), final};
            if (!PostMessageW(hwnd_, WM_APP_STRESS, 0, reinterpret_cast<LPARAM>(msg))) {
                delete msg;
            }
        };

        Stress::Callbacks callbacks;
        callbacks.log = [&](const std::wstring& m) { post(L"• " + m, false); };
        callbacks.status = [&](const std::wstring& m) { post(m, false); };

        try {
            const auto config = Stress::loadConfig(currentExecutable());
            const Stress::Result result = Stress::launchTools(config, callbacks);
            post(L"Concluído. " + result.message, true);
            if (!result.ok) {
                const std::wstring alert =
                    L"Nao foi possivel abrir as ferramentas de teste.\r\n\r\n"
                    L"Pasta usada (Ambiente de Trabalho):\r\n" +
                    result.baseDir +
                    L"\r\n\r\n" + result.message +
                    L"\r\n\r\nConfirma que helpers\\programas de teste existe e tem:\r\n"
                    L"  FurMark2_x64\\FurMark_GUI.exe\r\n"
                    L"  Prime95\\prime95.exe\r\n"
                    L"  CrystalDiskMark9\\DiskMark64.exe\r\n"
                    L"  powerMAX\\powerMAX.exe  (ou powerMAX_x64.exe)\r\n"
                    L"  memtest.exe";
                MessageBoxW(hwnd_, alert.c_str(), L"Abrir ferramentas", MB_OK | MB_ICONWARNING);
            }
        } catch (const std::exception& ex) {
            const std::string what = ex.what();
            post(L"Falha ao abrir ferramentas: " + std::wstring(what.begin(), what.end()), true);
        } catch (...) {
            post(L"Falha ao abrir ferramentas (erro desconhecido).", true);
        }
    });
}

// "Sensores" — OpenHardwareMonitor, plus BatteryCare on laptops. These are not
// part of the automated bench; they only run when the user asks for them.
void App::launchMonitorTools() {
    const std::filesystem::path base = Stress::toolsBaseDir(currentExecutable());
    std::wstring summary;
    const auto launch = [&](const std::wstring& label, const std::filesystem::path& tool) {
        std::wstring error;
        if (launchToolProcess(tool, &error)) {
            appendLog(L"Iniciado " + label + L".");
            summary += label + L" aberto. ";
        } else {
            appendLog(L"Não foi possível iniciar " + label + L": " + error + L" (" +
                      tool.wstring() + L")");
            summary += label + L": " + error + L". ";
        }
    };
    launch(L"OpenHardwareMonitor", base / L"OpenHardwareMonitor" / L"OpenHardwareMonitor.exe");
    if (Stress::detectPortable()) {
        launch(L"BatteryCare", base / L"batterycare" / L"BatteryCare.exe");
    }
    applyHint(summary);
}

void App::toggleRecording() {
    if (stressRunning_ || dumping_) {
        return;
    }

    const auto exe = currentExecutable();
    const auto config = Stress::loadConfig(exe);
    const std::wstring engine = config.macroEngine;
    const bool python =
        engine.empty() || _wcsicmp(engine.c_str(), L"python") == 0 ||
        _wcsicmp(engine.c_str(), L"py") == 0 || _wcsicmp(engine.c_str(), L"helper") == 0;

    // Default: launch MacroHelper.exe recording GUI (Python).
    if (python) {
        if (recording_) {
            finishRecording();
        }
        const auto helper = Stress::macroHelperPath(exe);
        std::error_code ec;
        if (!std::filesystem::exists(helper, ec)) {
            MessageBoxW(hwnd_,
                        L"MacroHelper.exe não foi encontrado em helpers\\.\r\n"
                        L"Copia a pasta helpers\\ para o Ambiente de Trabalho "
                        L"(junto ao SingleUpdate.exe).",
                        kAppTitle, MB_OK | MB_ICONWARNING);
            return;
        }
        const std::filesystem::path macroFile = Stress::macroFilePath(exe, config);
        const std::wstring args = L"--record --macro \"" + macroFile.wstring() + L"\"";
        std::wstring launchError;
        if (!launchDetached(helper, args, &launchError)) {
            MessageBoxW(hwnd_,
                        (L"Não foi possível iniciar o MacroHelper.exe.\r\n\r\n" + launchError +
                         L"\r\n\r\nCaminho: " + helper.wstring())
                            .c_str(),
                        kAppTitle, MB_OK | MB_ICONERROR);
            return;
        }
        applyHint(L"MacroHelper: Iniciar gravação → Abrir ferramentas → clicar → F10. "
                  L"Guarda: " +
                  macroFile.wstring());
        appendLog(L"MacroHelper iniciado para gravação → " + macroFile.wstring());
        return;
    }

    // Fallback: built-in C++ recorder (macro.txt).
    if (recording_) {
        finishRecording();
        return;
    }

    recorder_.clear();
    if (!recorder_.start(hwnd_)) {
        MessageBoxW(hwnd_,
                    L"Não foi possível iniciar a gravação: os hooks de input foram recusados. "
                    L"Há outra ferramenta a bloquear hooks globais?",
                    kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    recording_ = true;
    setWidgetText(IDC_RECORD_MACRO, L"Parar (F10)");
    applyHint(L"A gravar macro (C++): faz todos os cliques e teclas, depois F10 para parar.");
}

void App::finishRecording() {
    if (!recording_) {
        return;
    }
    recorder_.stop();
    recording_ = false;
    setWidgetText(IDC_RECORD_MACRO, L"Gravar macro");

    const auto events = recorder_.events();
    if (events.empty()) {
        applyHint(L"Gravação parada. Nada foi capturado.");
        MessageBoxW(hwnd_, L"Nada foi gravado.", kAppTitle, MB_OK | MB_ICONINFORMATION);
        return;
    }

    const auto file = Macro::filePath(currentExecutable());
    if (!Macro::save(file, events)) {
        applyHint(L"Gravação parada. Não foi possível escrever o ficheiro da macro.");
        MessageBoxW(hwnd_, L"Não foi possível escrever o ficheiro da macro junto ao executável.",
                    kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    applyHint(L"Macro guardada: " + file.wstring() + L" (" + std::to_wstring(events.size()) +
              L" passos). \"Testes automáticos\" vai reproduzi-la.");
    ShellExecuteW(nullptr, L"open", file.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void App::worker() {
    logger_.log(L"Worker do Win Auto Updater iniciado.");

    logger_.status(L"A verificar a ligação à Internet...");
    postText(hwnd_, WM_APP_CURRENT, L"À espera de ligação de rede...");

    if (updateMode_ == UpdateMode::NoDrivers) {
        std::wstring policyDetail;
        if (DriverPolicy::excludeDriversFromWindowsUpdate(&policyDetail)) {
            logger_.log(L"Política de drivers: " + policyDetail);
            postText(hwnd_, WM_APP_CURRENT, L"O Windows Update vai ignorar atualizações de drivers.");
        } else {
            logger_.log(L"Aviso de política de drivers: " + policyDetail);
        }
        logger_.log(L"Modo: só Windows — a pesquisa pede apenas atualizações de software "
                    L"(Type='Software'), nunca drivers.");
    } else {
        // A previous "Só Windows" run on this PC may have left Windows Update
        // blocked from drivers; both of these modes need them back.
        std::wstring policyDetail;
        DriverPolicy::includeDriversInWindowsUpdate(&policyDetail);
        logger_.log(L"Política de drivers: " + policyDetail);
        if (updateMode_ == UpdateMode::DriversOnly) {
            logger_.log(L"Modo: só drivers — a pesquisa pede apenas drivers (Type='Driver'), "
                        L"nunca atualizações do Windows.");
        }
    }
    if (!excludedTitles_.empty()) {
        logger_.log(L"Filtro updates: " + std::to_wstring(excludedTitles_.size()) +
                    L" atualização(ões) bloqueada(s) em helpers\\update_filter.txt (por família: "
                    L"também as versões novas).");
    }

    for (int attempt = 0; attempt < 30 && running_; ++attempt) {
        if (ensureInternet()) {
            logger_.log(L"Ligação à Internet OK.");
            break;
        }
        if (attempt == 0) {
            logger_.log(L"À espera de ligação à Internet...");
        }
        if (attempt == 29) {
            postText(hwnd_, WM_APP_ERROR,
                     L"Sem ligação à Internet.\r\n\r\n"
                     L"Liga o PC à rede e volta a correr o Win Auto Updater.");
            return;
        }
        Sleep(2000);
    }

    const auto exe = currentExecutable();
    if (exe.empty()) {
        postText(hwnd_, WM_APP_ERROR, L"Unable to resolve executable path.");
        return;
    }

    StateManager stateManager;
    const auto savedState = stateManager.load();
    const bool isContinuation = (savedState.phase == L"waiting_reboot");

    runNumber_ = savedState.rebootCount + 1;
    executionType_ = isContinuation ? L"Resume after reboot" : L"Fresh start";

    sessionStartUnix_ = unixNow();
    if (isContinuation && savedState.startedAt > 0) {
        sessionStartUnix_ = savedState.startedAt;
    }
    wuRepaired_ = isContinuation && savedState.wuRepaired;
    repairLog_.clear();

    if (isContinuation) {
        logger_.log(L"Resuming after reboot (reboot #" + std::to_wstring(savedState.rebootCount) +
                    L").");
        postText(hwnd_, WM_APP_CURRENT,
                 L"A retomar as atualizações após o reinício #" +
                     std::to_wstring(savedState.rebootCount) + L"...");
    } else {
        logger_.log(L"Fresh start.");
    }

    logger_.status(L"A preparar a retoma automática...");
    logger_.log(L"Registering automatic resume after reboot (Task Scheduler + RunOnce)...");
    postText(hwnd_, WM_APP_CURRENT,
             L"A registar a retoma automática para a ferramenta reabrir após reiniciar...");
    {
        Scheduler scheduler(exe);
        std::wstring scheduleError;
        if (!scheduler.create(&scheduleError)) {
            postText(hwnd_, WM_APP_ERROR,
                     L"Não foi possível registar a retoma automática.\r\n\r\n" + scheduleError +
                         L"\r\n\r\nSem ela, a ferramenta não reabre após um reinício.");
            return;
        }
        if (!scheduleError.empty()) {
            logger_.log(L"Resume registration note: " + scheduleError);
        }
        logger_.log(L"Automatic resume is ready (scheduled task and/or RunOnce).");
    }

    UpdateEngine engine;
    engine.setStatusCallback([this](UpdateEngine::Phase phase, std::wstring_view detail) {
        const auto announce = [&](RingPhase ring, const wchar_t* status, const wchar_t* fallback) {
            logger_.status(status);
            postText(hwnd_, WM_APP_PHASE, L"", static_cast<WPARAM>(ring));
            postText(hwnd_, WM_APP_CURRENT, detail.empty() ? std::wstring(fallback)
                                                           : std::wstring(detail));
        };
        switch (phase) {
            case UpdateEngine::Phase::Searching:
                announce(RingPhase::Searching, L"A procurar atualizações",
                         L"A contactar o Windows Update...");
                break;
            case UpdateEngine::Phase::Downloading:
                announce(RingPhase::Downloading, L"A transferir atualizações",
                         L"A transferir os ficheiros da atualização...");
                break;
            case UpdateEngine::Phase::Installing:
                announce(RingPhase::Installing, L"A instalar atualizações",
                         L"A instalar a atualização...");
                break;
            case UpdateEngine::Phase::CheckingAgain:
                announce(RingPhase::Checking, L"A verificar de novo",
                         L"A procurar mais atualizações...");
                break;
            case UpdateEngine::Phase::UpToDate:
                announce(RingPhase::Checking, L"Sistema atualizado",
                         L"Não há mais atualizações necessárias.");
                break;
            case UpdateEngine::Phase::RebootRequired:
                announce(RingPhase::Rebooting, L"Reinício necessário",
                         L"É necessário reiniciar para continuar.");
                break;
        }
    });

    engine.setLogCallback([this](std::wstring_view message) { logger_.log(message); });

    engine.setProgressCallback([this](std::wstring_view title, int percent) {
        const int clamped = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
        postProgress(clamped, title);
    });

    engine.setStatsCallback([this](const UpdateStats& snapshot) {
        // Whole-session counters (the engine's ledger spans the reboots), each
        // update counted once however many times the searches list it.
        stats_ = snapshot;
        auto* copy = new UpdateStats(snapshot);
        if (!PostMessageW(hwnd_, WM_APP_STATS, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    });

    // Fresh start: new ledger. After a reboot: keep what was already counted.
    engine.useLedger(StateManager::baseDir() / L"update_ledger.txt", isContinuation);
    if (!isContinuation) {
        std::error_code ec;
        std::filesystem::remove(StateManager::baseDir() / L"last_session.txt", ec);
    }

    if (!excludedTitles_.empty()) {
        engine.setExcludedTitles(excludedTitles_);
    }
    if (updateMode_ == UpdateMode::NoDrivers) {
        engine.setScope(UpdateEngine::Scope::SoftwareOnly);
    } else if (updateMode_ == UpdateMode::DriversOnly) {
        engine.setScope(UpdateEngine::Scope::DriversOnly);
        // Make sure every device is enumerated before asking for its driver.
        postText(hwnd_, WM_APP_CURRENT, L"A detetar todos os dispositivos do computador...");
        std::wstring scanDetail;
        UpdateEngine::rescanDevices(&scanDetail);
        logger_.log(L"Dispositivos: " + scanDetail);
    }

    int consecutiveFailures = 0;
    constexpr int kMaxConsecutiveFailures = 3;

    while (running_) {
        const auto cycle = engine.runCycle();
        if (!cycle.success) {
            ++consecutiveFailures;
            logger_.log(L"Update cycle failed (" + std::to_wstring(consecutiveFailures) + L"/" +
                        std::to_wstring(kMaxConsecutiveFailures) + L"): " +
                        (cycle.message.empty() ? L"unknown error" : cycle.message));
            // Second failure in a row (or the same update failing twice): repair
            // Windows Update once, then start counting again.
            if (!wuRepaired_ && (consecutiveFailures >= 2 || engine.repeatedFailures() > 0)) {
                repairWindowsUpdate(cycle.message.empty() ? L"o ciclo de atualização falhou"
                                                          : firstLine(cycle.message));
                consecutiveFailures = 0;
                continue;
            }
            if (consecutiveFailures < kMaxConsecutiveFailures) {
                logger_.status(L"A tentar de novo após uma falha temporária");
                postText(hwnd_, WM_APP_PHASE, L"", static_cast<WPARAM>(RingPhase::Checking));
                postText(hwnd_, WM_APP_CURRENT,
                         L"Falha temporária — nova tentativa dentro de segundos...");
                Sleep(5000);
                continue;
            }
            postText(hwnd_, WM_APP_ERROR,
                     cycle.message.empty() ? L"O ciclo de atualização falhou." : cycle.message);
            return;
        }

        consecutiveFailures = 0;
        finalVerificationDone_ = cycle.finalVerificationDone || finalVerificationDone_;

        if (!wuRepaired_ && !cycle.rebootRequired && !cycle.upToDate && engine.repeatedFailures() > 0) {
            repairWindowsUpdate(std::to_wstring(engine.repeatedFailures()) +
                                L" atualização(ões) falharam duas vezes");
            continue;
        }

        if (cycle.upToDate) {
            runPostUpdateTasks();
            cleanupDone_ = true;
            logSummary(L"Success");
            logger_.log(L"System is up to date. Cleaning up...");
            // Keep the logon task so the tool reopens after a restart until it is
            // uninstalled (or the "Reopen after restart" toggle is turned off).
            stateManager.remove();
            PostMessageW(hwnd_, WM_APP_DONE, 0, 0);
            return;
        }

        if (cycle.rebootRequired) {
            hadPendingRestart_ = cycle.pendingRestart;
            const int newRebootCount = savedState.rebootCount + 1;
            if (newRebootCount > kMaxRebootCount) {
                logger_.log(L"Max reboot count (" + std::to_wstring(kMaxRebootCount) +
                            L") reached. Aborting.");
                Scheduler scheduler(exe);
                scheduler.remove();
                stateManager.remove();
                cleanupDone_ = true;
                logSummary(L"Error");
                // wParam = 1: not retryable — reopening would only restart the loop.
                postText(hwnd_, WM_APP_ERROR,
                         L"Não foi possível concluir as atualizações automaticamente.\r\n\r\n"
                         L"O Windows Update parece estar preso num ciclo de reinícios.\r\n\r\n"
                         L"Conclui as atualizações em falta em Definições → Windows Update.",
                         1);
                return;
            }
            StateManager::State state;
            state.phase = L"waiting_reboot";
            state.rebootCount = newRebootCount;
            state.withoutDrivers = updateWithoutDrivers_;
            state.updateMode = static_cast<int>(updateMode_);
            state.startedAt = sessionStartUnix_;
            state.wuRepaired = wuRepaired_;
            stateManager.save(state);
            saveExcludedTitles();

            {
                Scheduler scheduler(exe);
                std::wstring scheduleError;
                if (!scheduler.create(&scheduleError)) {
                    logger_.log(L"WARNING: failed to refresh resume registration before reboot: " +
                                scheduleError);
                } else if (!scheduleError.empty()) {
                    logger_.log(L"Resume refresh note: " + scheduleError);
                } else {
                    logger_.log(L"Resume registration refreshed before reboot.");
                }
            }

            PostMessageW(hwnd_, WM_APP_REBOOT, 0, 0);
            return;
        }

        logger_.status(L"A verificar de novo");
        postText(hwnd_, WM_APP_PHASE, L"", static_cast<WPARAM>(RingPhase::Checking));
        postText(hwnd_, WM_APP_CURRENT, L"A procurar mais atualizações após a última instalação...");
        Sleep(1000);
    }
}

// Worker thread: the standard Windows Update repair, at most once per session.
void App::repairWindowsUpdate(const std::wstring& reason) {
    wuRepaired_ = true;
    logger_.status(L"A reparar o Windows Update...");
    postText(hwnd_, WM_APP_PHASE, L"", static_cast<WPARAM>(RingPhase::Checking));
    postText(hwnd_, WM_APP_CURRENT,
             L"A reparar o Windows Update (serviços, cache de transferências, catroot2)...");
    logger_.log(L"Repairing Windows Update components — reason: " + reason);
    std::wstring detail;
    const bool ok = UpdateEngine::repairComponents(&detail);
    logger_.log(L"Windows Update repair " + std::wstring(ok ? L"done: " : L"incomplete: ") + detail);
    repairLog_ = std::wstring(ok ? L"Reparado" : L"Reparação incompleta") + L" — motivo: " + reason +
                 L". Serviços reiniciados, cache de transferências e catroot2 limpos (" + detail + L")";
    postText(hwnd_, WM_APP_CURRENT, L"Windows Update reparado — a tentar de novo as atualizações...");
    Sleep(3000);
}

// ---------------------------------------------------------------------------
// PC state (activation + Device Manager) and the report
// ---------------------------------------------------------------------------

namespace {

std::wstring formatDate(long long unixSeconds) {
    if (unixSeconds <= 0) {
        return L"—";
    }
    ULARGE_INTEGER t{};
    t.QuadPart = static_cast<ULONGLONG>(unixSeconds + 11644473600LL) * 10000000ULL;
    FILETIME utc{t.LowPart, t.HighPart};
    FILETIME local{};
    SYSTEMTIME st{};
    FileTimeToLocalFileTime(&utc, &local);
    FileTimeToSystemTime(&local, &st);
    wchar_t buffer[48]{};
    swprintf(buffer, 48, L"%02u/%02u/%04u %02u:%02u", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
    return buffer;
}

const wchar_t* modeName(int mode) {
    switch (mode) {
        case 1:
            return L"Só Windows (sem drivers)";
        case 2:
            return L"Só drivers";
        default:
            return L"Atualizar tudo (Windows + drivers + antivírus)";
    }
}

std::wstring oneLine(std::wstring text) {
    for (wchar_t& c : text) {
        if (c == L'\r' || c == L'\n') {
            c = L' ';
        }
    }
    return text;
}

std::filesystem::path sessionInfoPath() {
    return StateManager::baseDir() / L"last_session.txt";
}

}  // namespace

void App::startHealthCheck() {
    const int generation = ++healthGeneration_;
    healthReady_ = false;
    const HWND hwnd = hwnd_;
    std::thread([hwnd, generation] {
        auto* snapshot = new Health::Snapshot(Health::collect());
        if (hwnd == nullptr ||
            !PostMessageW(hwnd, WM_APP_HEALTH, static_cast<WPARAM>(generation),
                          reinterpret_cast<LPARAM>(snapshot))) {
            delete snapshot;
        }
    }).detach();
}

void App::drawHealth(Canvas& canvas, const RECT& clip) {
    if (isEmptyRect(healthRect_) || !intersects(clip, healthRect_)) {
        return;
    }
    enum class Tone { Ok, Warn, Fail, Pending };
    const RectF area = ui::toRectF(healthRect_);
    const float gap = canvas.s(12.0f);
    const float cellW = (area.Width - gap) / 2.0f;
    const auto cell = [&](float x, Tone tone, const std::wstring& title, const std::wstring& sub) {
        const RectF r(x, area.Y, cellW, area.Height);
        canvas.glass(r, 8.0f);
        Color color = ui::color::dim();
        ui::Icon icon = ui::Icon::Info;
        switch (tone) {
            case Tone::Ok:
                color = ui::color::green();
                icon = ui::Icon::Check;
                break;
            case Tone::Warn:
                color = ui::color::amber();
                icon = ui::Icon::Warning;
                break;
            case Tone::Fail:
                color = ui::color::red();
                icon = ui::Icon::Cross;
                break;
            case Tone::Pending:
                break;
        }
        const float d = canvas.s(32.0f);
        const RectF circle(r.X + canvas.s(14.0f), r.Y + (r.Height - d) / 2.0f, d, d);
        canvas.fillRound(circle, 16.0f, ui::withAlpha(color, 34));
        canvas.strokeRound(circle, 16.0f, ui::withAlpha(color, 190), 1.2f);
        const float iconSize = canvas.s(15.0f);
        canvas.icon(icon, RectF(circle.X + (d - iconSize) / 2.0f, circle.Y + (d - iconSize) / 2.0f, iconSize,
                                iconSize),
                    color);
        const float tx = circle.GetRight() + canvas.s(12.0f);
        const float tw = r.GetRight() - canvas.s(12.0f) - tx;
        canvas.text(title, RectF(tx, r.Y + canvas.s(9.0f), tw, canvas.s(21.0f)),
                    canvas.fitSize(title, 13.5f, 11.0f, Weight::Semibold, tw), Weight::Semibold,
                    tone == Tone::Pending ? ui::color::muted() : ui::color::text(),
                    ui::kLeft | ui::kVCenter | ui::kEllipsis);
        canvas.text(sub, RectF(tx, r.Y + canvas.s(30.0f), tw, canvas.s(18.0f)), 11.0f, Weight::Regular,
                    ui::color::muted(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
    };

    // Windows activation.
    if (!healthReady_) {
        cell(area.X, Tone::Pending, L"A verificar a ativação do Windows...", L"Licença do Windows");
    } else {
        const Health::Activation& a = health_.activation;
        std::wstring product = health_.os.product.empty() ? std::wstring(L"Windows") : health_.os.product;
        if (!a.known) {
            cell(area.X, Tone::Warn, L"Ativação por confirmar", a.statusText);
        } else if (a.activated) {
            cell(area.X, Tone::Ok, L"Windows ativado — licença válida",
                 product + (a.channel.empty() ? std::wstring() : L" · " + a.channel));
        } else {
            cell(area.X, Tone::Fail, L"Windows não está ativado", product + L" · " + a.statusText);
        }
    }

    // Device Manager.
    const float x2 = area.X + cellW + gap;
    if (!healthReady_) {
        cell(x2, Tone::Pending, L"A verificar o Gestor de Dispositivos...", L"Drivers e dispositivos");
    } else {
        const Health::Devices& d = health_.devices;
        if (!d.known) {
            cell(x2, Tone::Warn, L"Gestor de Dispositivos por confirmar", L"Não foi possível ler os dispositivos");
        } else if (d.problems.empty()) {
            cell(x2, Tone::Ok, L"Todos os drivers a funcionar",
                 L"Sem erros no Gestor de Dispositivos · " + std::to_wstring(d.checked) + L" dispositivos");
        } else {
            const auto& first = d.problems.front();
            const size_t more = d.problems.size() - 1;
            cell(x2, Tone::Warn,
                 std::to_wstring(d.problems.size()) +
                     (d.problems.size() == 1 ? L" dispositivo com erro" : L" dispositivos com erro"),
                 first.name + L" — " + first.problem +
                     (more > 0 ? L" (+" + std::to_wstring(more) + L")" : std::wstring()));
        }
    }
}

void App::saveSessionInfo() {
    std::wstring text;
    const auto put = [&text](const wchar_t* key, const std::wstring& value) {
        text += std::wstring(key) + L"=" + oneLine(value) + L"\n";
    };
    put(L"mode", std::to_wstring(static_cast<int>(updateMode_)));
    put(L"started", std::to_wstring(sessionStartUnix_.load()));
    put(L"finished", std::to_wstring(unixNow()));
    put(L"reboots", std::to_wstring(std::max(0, runNumber_ - 1)));
    put(L"success", doneSuccess_ ? L"1" : L"0");
    put(L"headline", doneSubtitle_);
    put(L"repair", repairLog_);
    size_t pos = 0;
    while (pos < postSummary_.size()) {
        size_t end = postSummary_.find(L'\n', pos);
        if (end == std::wstring::npos) {
            end = postSummary_.size();
        }
        std::wstring line = postSummary_.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) {
            line.pop_back();
        }
        if (!line.empty()) {
            put(L"post", line);
        }
    }
    textio::writeFile(sessionInfoPath(), text);
}

Report::Document App::buildReport() {
    using Report::Item;
    using Report::Mark;
    Report::Document doc;

    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[48]{};
    swprintf(stamp, 48, L"%02u/%02u/%04u %02u:%02u", now.wDay, now.wMonth, now.wYear, now.wHour, now.wMinute);
    doc.title = L"Relatório — " + (health_.os.computer.empty() ? std::wstring(L"este PC") : health_.os.computer);
    doc.subtitle = health_.os.product + (health_.os.version.empty() ? L"" : L" " + health_.os.version) +
                   L" · gerado em " + stamp;

    // ---- State of the PC ----
    {
        Report::Section section;
        section.title = L"Estado do PC";
        int issues = 0;
        const Health::Activation& a = health_.activation;
        if (!a.known) {
            ++issues;
            section.items.push_back(Item{Mark::Warn, L"Ativação do Windows por confirmar", a.statusText});
        } else if (a.activated) {
            section.items.push_back(Item{Mark::Ok, L"Windows ativado — licença válida",
                                         a.channel.empty() ? std::wstring() : L"Canal da licença: " + a.channel});
        } else {
            ++issues;
            section.items.push_back(Item{Mark::Fail, L"Windows não está ativado", a.statusText});
        }
        const Health::Devices& d = health_.devices;
        if (!d.known) {
            ++issues;
            section.items.push_back(Item{Mark::Warn, L"Não foi possível ler o Gestor de Dispositivos", L""});
        } else if (d.problems.empty()) {
            section.items.push_back(Item{Mark::Ok, L"Todos os drivers a funcionar",
                                         L"Nenhum dispositivo com erro no Gestor de Dispositivos (" +
                                             std::to_wstring(d.checked) + L" verificados)"});
        } else {
            issues += static_cast<int>(d.problems.size());
            section.items.push_back(Item{Mark::Fail,
                                         std::to_wstring(d.problems.size()) +
                                             L" dispositivo(s) com erro no Gestor de Dispositivos",
                                         L"Aparecem com o triângulo amarelo; detalhes abaixo"});
            for (const auto& p : d.problems) {
                section.items.push_back(Item{Mark::Warn, p.name,
                                             (p.deviceClass.empty() ? L"" : p.deviceClass + L" — ") + p.problem +
                                                 L" (código " + std::to_wstring(p.code) + L")"});
            }
        }
        for (const auto& p : d.disabled) {
            section.items.push_back(Item{Mark::Info, L"Desativado: " + p.name, p.deviceClass});
        }
        section.summary = issues == 0 ? L"tudo em ordem" : std::to_wstring(issues) + L" a resolver";
        doc.sections.push_back(std::move(section));
    }

    // ---- Last update session ----
    std::unordered_map<std::wstring, std::wstring> info;
    std::vector<std::wstring> post;
    {
        const std::wstring content = textio::readFile(sessionInfoPath());
        size_t pos = 0;
        while (pos < content.size()) {
            size_t end = content.find(L'\n', pos);
            if (end == std::wstring::npos) {
                end = content.size();
            }
            const std::wstring line = content.substr(pos, end - pos);
            pos = end + 1;
            const size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) {
                continue;
            }
            const std::wstring key = line.substr(0, eq);
            const std::wstring value = line.substr(eq + 1);
            if (key == L"post") {
                post.push_back(value);
            } else {
                info[key] = value;
            }
        }
    }
    const auto rows = UpdateEngine::readLedger(StateManager::baseDir() / L"update_ledger.txt");
    {
        Report::Section section;
        section.title = L"Atualizações — última sessão";
        if (info.empty() && rows.empty()) {
            section.summary = L"sem registo";
            section.items.push_back(
                Item{Mark::Info, L"Ainda não há nenhuma sessão de atualização registada neste PC.", L""});
        } else {
            int installed = 0;
            int failed = 0;
            int skipped = 0;
            for (const auto& row : rows) {
                installed += row.outcome == L'I';
                failed += row.outcome == L'F';
                skipped += row.outcome == L'S';
            }
            section.summary = std::to_wstring(installed) + L" instaladas · " + std::to_wstring(failed) +
                              L" falhadas · " + std::to_wstring(skipped) + L" ignoradas · " +
                              std::to_wstring(rows.size()) + L" encontradas";
            if (!info.empty()) {
                const long long started = _wtoi64(info[L"started"].c_str());
                const long long finished = _wtoi64(info[L"finished"].c_str());
                section.items.push_back(Item{Mark::Info, L"Modo: " + std::wstring(modeName(_wtoi(info[L"mode"].c_str()))),
                                             L"Início " + formatDate(started) + L" · fim " + formatDate(finished) +
                                                 L" · " + formatDuration(finished - started) + L" · " +
                                                 info[L"reboots"] + L" reinício(s)"});
                const bool ok = info[L"success"] == L"1";
                section.items.push_back(Item{ok ? Mark::Ok : Mark::Fail,
                                             ok ? L"Sessão concluída" : L"Sessão interrompida por um erro",
                                             info[L"headline"]});
            } else {
                section.items.push_back(Item{Mark::Warn, L"Sessão ainda a decorrer ou interrompida", L""});
            }
            const auto addRows = [&](wchar_t outcome) {
                for (const auto& row : rows) {
                    if (row.outcome != outcome) {
                        continue;
                    }
                    Item item;
                    item.text = row.title.empty() ? L"(sem título)" : row.title;
                    switch (outcome) {
                        case L'F':
                            item.mark = Mark::Fail;
                            item.detail = L"Falhou" + (row.failCount > 1 ? L" " + std::to_wstring(row.failCount) + L" vezes" : std::wstring()) +
                                          (row.note.empty() ? std::wstring() : L": " + row.note);
                            break;
                        case L'I':
                            item.mark = Mark::Ok;
                            item.detail = std::wstring(row.antivirus ? L"Antivírus · " : L"") + L"Instalada" +
                                          (row.failCount > 0 ? L" (depois de " + std::to_wstring(row.failCount) +
                                                                   L" falha(s))"
                                                             : std::wstring());
                            break;
                        case L'S':
                            item.mark = Mark::Warn;
                            item.detail = L"Ignorada" + (row.note.empty() ? std::wstring() : L": " + row.note);
                            break;
                        default:
                            item.mark = Mark::Info;
                            item.detail = L"Não processada nesta sessão";
                            break;
                    }
                    section.items.push_back(std::move(item));
                }
            };
            addRows(L'F');
            addRows(L'I');
            addRows(L'S');
            addRows(L'P');
        }
        doc.sections.push_back(std::move(section));
    }

    // ---- Windows Update repair ----
    if (!info[L"repair"].empty()) {
        Report::Section section;
        section.title = L"Reparação do Windows Update";
        const bool ok = info[L"repair"].rfind(L"Reparado", 0) == 0;
        section.summary = ok ? L"feita" : L"incompleta";
        const std::wstring& repair = info[L"repair"];
        const size_t reason = repair.find(L" — motivo: ");
        section.items.push_back(Item{ok ? Mark::Ok : Mark::Warn,
                                     ok ? L"Windows Update reparado automaticamente"
                                        : L"Reparação do Windows Update incompleta",
                                     reason == std::wstring::npos ? repair : L"Motivo: " + repair.substr(reason + 11)});
        doc.sections.push_back(std::move(section));
    }

    // ---- Final configuration ----
    if (!post.empty()) {
        Report::Section section;
        section.title = L"Configuração final";
        for (const auto& line : post) {
            const bool problem = line.find(L"recusou") != std::wstring::npos ||
                                 line.find(L"não foi") != std::wstring::npos ||
                                 line.find(L"Não foi") != std::wstring::npos ||
                                 line.find(L"failed") != std::wstring::npos;
            const size_t colon = line.find(L": ");
            if (colon != std::wstring::npos && colon < 48) {
                section.items.push_back(Item{problem ? Mark::Warn : Mark::Ok, line.substr(0, colon),
                                             line.substr(colon + 2)});
            } else {
                section.items.push_back(Item{problem ? Mark::Warn : Mark::Ok, line, L""});
            }
        }
        doc.sections.push_back(std::move(section));
    }

    // ---- Test bench (this run of the app) ----
    if (!stressLog_.empty()) {
        Report::Section section;
        section.title = L"Bancada de testes";
        section.summary = stressRunning_ ? L"a correr" : L"";
        size_t pos = 0;
        while (pos < stressLog_.size()) {
            size_t end = stressLog_.find(L'\n', pos);
            if (end == std::wstring::npos) {
                end = stressLog_.size();
            }
            std::wstring line = stressLog_.substr(pos, end - pos);
            pos = end + 1;
            while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) {
                line.pop_back();
            }
            while (!line.empty() && (line.front() == L'•' || line.front() == L' ')) {
                line.erase(line.begin());
            }
            if (line.empty()) {
                continue;
            }
            const bool bad = line.find(L"Failed") != std::wstring::npos ||
                             line.find(L"Missing") != std::wstring::npos ||
                             line.find(L"errors") != std::wstring::npos;
            section.items.push_back(Item{bad ? Mark::Warn : Mark::Info, line, L""});
        }
        doc.sections.push_back(std::move(section));
    }
    return doc;
}

void App::showReport() {
    if (!healthReady_) {
        // The background check has not finished yet: do it now.
        HCURSOR previous = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        ++healthGeneration_;
        health_ = Health::collect();
        healthReady_ = true;
        SetCursor(previous);
        invalidate(&healthRect_);
    }
    const Report::Document document = buildReport();
    Report::show(hwnd_, instance_, document, health_.os.computer);
}

void App::finishSuccess() {
    showFinishedScreen(true, L"");
}

void App::finishError(const std::wstring& message) {
    writeLogLine(L"ERRO: " + sanitizeLogLine(message));
    showFinishedScreen(false, message);
}

void App::logSummary(const std::wstring& result) {
    const auto add = [this](const std::wstring& line) { logger_.log(line); };
    add(L"");
    add(L"===== Win Auto Updater summary =====");
    add(L"");
    add(L"Run number: " + std::to_wstring(runNumber_));
    add(L"Execution type: " + executionType_);
    add(L"Updates found: " + std::to_wstring(stats_.found));
    add(L"Updates downloaded: " + std::to_wstring(stats_.downloaded));
    add(L"Updates installed: " + std::to_wstring(stats_.installed));
    add(L"Updates skipped: " + std::to_wstring(stats_.skipped));
    add(L"Updates failed: " + std::to_wstring(stats_.failed));
    add(L"Updates finished: " + std::to_wstring(stats_.finished));
    add(L"Antivirus updated: " + std::to_wstring(stats_.avUpdated) + L" (not applied: " +
        std::to_wstring(stats_.avFailed) + L")");
    add(L"Pending restart: " + std::wstring(hadPendingRestart_ ? L"Yes" : L"No"));
    add(L"Final verification: " + std::wstring(finalVerificationDone_ ? L"Passed" : L"Skipped"));
    add(L"Cleanup: " + std::wstring(cleanupDone_ ? L"Completed" : L"Skipped"));
    add(L"Result: " + result);
    add(L"");
}

void App::requestReboot() {
    ringPhase_ = RingPhase::Rebooting;
    setPhase(L"Reinício necessário");
    logger_.log(L"A pedir reinício do sistema...");
    appendLog(L"É necessário reiniciar para continuar a instalar atualizações.");
    appendLog(L"O Windows vai reiniciar dentro de 15 segundos. Guarda o teu trabalho.");

    rebootCountdown_ = 15;
    setCurrent(L"O Windows vai reiniciar em " + std::to_wstring(rebootCountdown_) +
               L" segundos para continuar as atualizações. Guarda o teu trabalho.");
    SetTimer(hwnd_, kRebootTimerId, 1000, nullptr);
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

void App::releaseSurfaces() {
    if (backDc_) {
        SelectObject(backDc_, backOld_);
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    if (backBitmap_) {
        DeleteObject(backBitmap_);
        backBitmap_ = nullptr;
    }
    if (bgDc_) {
        SelectObject(bgDc_, bgOld_);
        DeleteDC(bgDc_);
        bgDc_ = nullptr;
    }
    if (bgBitmap_) {
        DeleteObject(bgBitmap_);
        bgBitmap_ = nullptr;
    }
    backW_ = backH_ = bgW_ = bgH_ = 0;
}

// (Re)creates the cached background for the given client size.
void App::ensureSurfaces(HDC reference, int width, int height) {
    if (bgBitmap_ != nullptr && bgW_ == width && bgH_ == height) {
        return;
    }
    if (bgDc_) {
        SelectObject(bgDc_, bgOld_);
        DeleteDC(bgDc_);
        bgDc_ = nullptr;
    }
    if (bgBitmap_) {
        DeleteObject(bgBitmap_);
        bgBitmap_ = nullptr;
    }
    bgBitmap_ = ui::renderBackground(reference, width, height);
    bgDc_ = CreateCompatibleDC(reference);
    if (bgDc_ && bgBitmap_) {
        bgOld_ = SelectObject(bgDc_, bgBitmap_);
    }
    bgW_ = width;
    bgH_ = height;
}

void App::paint() {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd_, &ps);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int w = rc.right;
    const int h = rc.bottom;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd_, &ps);
        return;
    }

    // Persistent back buffer: only the dirty rectangle is redrawn and copied,
    // which keeps the 20 fps ring animation cheap on old machines.
    if (backBitmap_ == nullptr || backW_ != w || backH_ != h) {
        if (backDc_) {
            SelectObject(backDc_, backOld_);
            DeleteDC(backDc_);
        }
        if (backBitmap_) {
            DeleteObject(backBitmap_);
        }
        backDc_ = CreateCompatibleDC(hdc);
        backBitmap_ = CreateCompatibleBitmap(hdc, w, h);
        backOld_ = SelectObject(backDc_, backBitmap_);
        backW_ = w;
        backH_ = h;
    }

    RECT clip = ps.rcPaint;
    if (isEmptyRect(clip)) {
        clip = rc;
    }
    render(backDc_, w, h, clip);
    BitBlt(hdc, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top, backDc_,
           clip.left, clip.top, SRCCOPY);
    EndPaint(hwnd_, &ps);
}

void App::render(HDC dc, int width, int height, const RECT& clip) {
    ensureSurfaces(dc, width, height);
    if (bgDc_) {
        BitBlt(dc, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top, bgDc_,
               clip.left, clip.top, SRCCOPY);
    }
    if (appIcon_ && intersects(clip, iconRect_)) {
        DrawIconEx(dc, iconRect_.left, iconRect_.top, appIcon_, iconRect_.right - iconRect_.left,
                   iconRect_.bottom - iconRect_.top, 0, nullptr, DI_NORMAL);
    }
    GdiFlush();

    Canvas canvas(dc, scale_);
    canvas.g().SetClip(Gdiplus::Rect(clip.left, clip.top, clip.right - clip.left,
                                     clip.bottom - clip.top));
    drawHeader(canvas, clip);
    switch (screen()) {
        case Screen::Home:
            drawHome(canvas, clip);
            break;
        case Screen::Working:
            drawWorking(canvas, clip);
            break;
        case Screen::Done:
            drawDone(canvas, clip);
            break;
    }
    drawWidgets(canvas, clip);
    canvas.g().Flush(Gdiplus::FlushIntentionSync);
}

std::wstring App::statusPillText(Color* dot, bool* pulse) const {
    *pulse = false;
    switch (screen()) {
        case Screen::Home:
            if (stressRunning_) {
                *dot = ui::color::violet();
                *pulse = true;
                return L"Testes a correr";
            }
            if (recording_) {
                *dot = ui::color::red();
                *pulse = true;
                return L"A gravar macro";
            }
            *dot = ui::color::green();
            return L"Pronto";
        case Screen::Working:
            *pulse = true;
            if (retryCountdown_ > 0) {
                *dot = ui::color::amber();
                return L"A reabrir";
            }
            if (ringPhase_ == RingPhase::Rebooting) {
                *dot = ui::color::amber();
                return L"A reiniciar";
            }
            *dot = ui::color::cyan();
            return L"A atualizar";
        case Screen::Done:
            if (uninstallState_ == 1) {
                *dot = ui::color::amber();
                *pulse = true;
                return L"A desinstalar";
            }
            if (uninstallState_ == 2) {
                *dot = ui::color::muted();
                return L"Desinstalado";
            }
            if (stressRunning_) {
                *dot = ui::color::violet();
                *pulse = true;
                return L"Testes a correr";
            }
            *dot = doneSuccess_ ? ui::color::green() : ui::color::red();
            return doneSuccess_ ? L"Concluído" : L"Erro";
    }
    *dot = ui::color::muted();
    return L"";
}

void App::drawHeader(Canvas& canvas, const RECT& clip) {
    const RECT header{0, 0, clientW_, px(80.0f)};
    if (!intersects(clip, header)) {
        return;
    }
    const float margin = canvas.s(26.0f);
    const float textX = static_cast<float>(iconRect_.right) + canvas.s(14.0f);
    const float textW = static_cast<float>(pillRect_.left) - canvas.s(12.0f) - textX;
    canvas.text(kAppTitle, RectF(textX, canvas.s(15.0f), textW, canvas.s(30.0f)), 21.0f,
                Weight::Semibold, ui::color::text(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
    canvas.text(L"Atualizações automáticas do Windows · bancada de testes",
                RectF(textX, canvas.s(45.0f), textW, canvas.s(20.0f)), 12.5f, Weight::Regular,
                ui::color::muted(), ui::kLeft | ui::kVCenter | ui::kEllipsis);

    Color dot = ui::color::muted();
    bool pulse = false;
    const std::wstring label = statusPillText(&dot, &pulse);
    if (!label.empty()) {
        const float labelW = canvas.measure(label, 12.0f, Weight::Semibold).Width;
        const float pillW = std::min(static_cast<float>(pillRect_.right - pillRect_.left),
                                     labelW + canvas.s(44.0f));
        const RectF pill(static_cast<float>(pillRect_.right) - pillW,
                         static_cast<float>(pillRect_.top), pillW,
                         static_cast<float>(pillRect_.bottom - pillRect_.top));
        const float phase = static_cast<float>(animFrame_ % kAnimFramesPerTurn) /
                            static_cast<float>(kAnimFramesPerTurn);
        canvas.pill(pill, label, dot, pulse, phase);
    }

    canvas.divider(margin, static_cast<float>(clientW_) - margin, canvas.s(78.0f));
}

void App::drawHome(Canvas& canvas, const RECT& clip) {
    const auto card = [&](const RECT& rc, const wchar_t* caption, Color accent) {
        if (isEmptyRect(rc) || !intersects(clip, rc)) {
            return;
        }
        const RectF r = ui::toRectF(rc);
        canvas.glass(r, 8.0f);
        const float pad = canvas.s(20.0f);
        const float captionY = r.Y + canvas.s(14.0f);
        canvas.text(caption, RectF(r.X + pad, captionY, r.Width - pad * 2.0f, canvas.s(20.0f)),
                    13.5f, Weight::Semibold, ui::color::text(),
                    ui::kLeft | ui::kVCenter | ui::kEllipsis);
        (void)accent;
    };
    card(cardLeft_, L"Atualizações", ui::color::accent());
    card(cardRight_, L"Bancada de testes", ui::color::accent());

    // Presence of the bench pieces under helpers\ — tells at a glance whether
    // the pen was copied completely and a macro exists.
    if (!isEmptyRect(chipsRect_) && intersects(clip, chipsRect_)) {
        struct Chip {
            const wchar_t* label;
            bool ok;
        };
        const Chip chips[3] = {{L"Ferramentas", toolsPresent_},
                               {L"MacroHelper", helperPresent_},
                               {L"Macro gravada", macroPresent_}};
        const RectF area = ui::toRectF(chipsRect_);
        const float gap = canvas.s(10.0f);
        const float w = (area.Width - gap * 2.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            const RectF r(area.X + (w + gap) * static_cast<float>(i), area.Y, w, area.Height);
            canvas.fillRound(r, 6.0f, Color(8, 255, 255, 255));
            canvas.strokeRound(r, 6.0f, Color(20, 255, 255, 255));
            const Color state = chips[i].ok ? ui::color::green() : ui::color::red();
            const float iconSize = canvas.s(12.0f);
            const float chipPad = canvas.s(10.0f);
            canvas.icon(chips[i].ok ? ui::Icon::Check : ui::Icon::Cross,
                        RectF(r.X + chipPad, r.Y + (r.Height - iconSize) / 2.0f, iconSize, iconSize),
                        state);
            const float tx = r.X + chipPad + iconSize + canvas.s(7.0f);
            const float tw = r.GetRight() - canvas.s(6.0f) - tx;
            canvas.text(chips[i].label, RectF(tx, r.Y, tw, r.Height),
                        canvas.fitSize(chips[i].label, 11.5f, 9.0f, Weight::Semibold, tw),
                        Weight::Semibold, chips[i].ok ? ui::color::text() : ui::color::muted(),
                        ui::kLeft | ui::kVCenter | ui::kEllipsis);
        }
    }

    if (!isEmptyRect(hintRect_) && intersects(clip, hintRect_)) {
        const RectF r = ui::toRectF(hintRect_);
        canvas.glass(r, 8.0f, 0.8f);
        const float iconSize = canvas.s(16.0f);
        canvas.icon(ui::Icon::Info,
                    RectF(r.X + canvas.s(16.0f), r.Y + (r.Height - iconSize) / 2.0f, iconSize,
                          iconSize),
                    ui::color::accent());
        const float tx = r.X + canvas.s(16.0f) + iconSize + canvas.s(12.0f);
        canvas.text(lastCurrent_,
                    RectF(tx, r.Y + canvas.s(5.0f), r.GetRight() - canvas.s(16.0f) - tx,
                          r.Height - canvas.s(10.0f)),
                    12.5f, Weight::Regular, ui::color::muted(),
                    ui::kLeft | ui::kVCenter | ui::kWrap | ui::kEllipsis);
    }
}

void App::drawStats(Canvas& canvas, const RECT& clip) {
    if (isEmptyRect(statsRect_) || !intersects(clip, statsRect_)) {
        return;
    }
    struct StatDef {
        const wchar_t* caption;
        int value;
        Color color;
    };
    const StatDef defs[6] = {
        {L"Encontradas", uiStats_.found, ui::color::text()},
        {L"Transferidas", uiStats_.downloaded, ui::color::text()},
        {L"Instaladas", uiStats_.installed, ui::color::green()},
        {L"Concluídas", uiStats_.finished, ui::color::text()},
        {L"Ignoradas", uiStats_.skipped, ui::color::amber()},
        {L"Falhadas", uiStats_.failed, ui::color::red()},
    };
    const RectF area = ui::toRectF(statsRect_);
    const float gap = canvas.s(12.0f);
    const float w = (area.Width - gap * 5.0f) / 6.0f;
    for (int i = 0; i < 6; ++i) {
        const RectF chip(area.X + (w + gap) * static_cast<float>(i), area.Y, w, area.Height);
        const Color valueColor = defs[i].value == 0 && i != 0 ? ui::color::dim() : defs[i].color;
        canvas.statChip(chip, defs[i].caption, defs[i].value, valueColor);
    }
}

void App::drawWorking(Canvas& canvas, const RECT& clip) {
    const float phase = static_cast<float>(animFrame_ % kAnimFramesPerTurn) /
                        static_cast<float>(kAnimFramesPerTurn);

    if (!isEmptyRect(heroRect_) && intersects(clip, inflated(heroRect_, px(12.0f)))) {
        const RectF hero = ui::toRectF(heroRect_);
        canvas.glass(hero, 8.0f);

        // Progress ring.
        const RectF ring = ui::toRectF(ringRect_);
        const float cx = ring.X + ring.Width / 2.0f;
        const float cy = ring.Y + ring.Height / 2.0f;
        const float radius = ring.Width / 2.0f - canvas.s(8.0f);
        const bool determinate =
            ringPhase_ == RingPhase::Downloading || ringPhase_ == RingPhase::Installing;
        canvas.ring(cx, cy, radius, 9.0f,
                    determinate ? static_cast<float>(lastPercent_) / 100.0f : -1.0f, phase);

        const wchar_t* ringCaption = L"A preparar";
        switch (ringPhase_) {
            case RingPhase::Preparing:
                ringCaption = L"A preparar";
                break;
            case RingPhase::Searching:
                ringCaption = L"A procurar";
                break;
            case RingPhase::Downloading:
                ringCaption = L"A transferir";
                break;
            case RingPhase::Installing:
                ringCaption = L"A instalar";
                break;
            case RingPhase::Checking:
                ringCaption = L"A verificar";
                break;
            case RingPhase::Rebooting:
                ringCaption = L"Reinício";
                break;
        }
        const bool countdown = ringPhase_ == RingPhase::Rebooting && rebootCountdown_ > 0;
        if (determinate || countdown) {
            const std::wstring big = countdown ? std::to_wstring(rebootCountdown_)
                                               : std::to_wstring(lastPercent_) + L"%";
            canvas.text(big, RectF(ring.X, cy - canvas.s(24.0f), ring.Width, canvas.s(34.0f)),
                        27.0f, Weight::Semibold, ui::color::text(), ui::kCenter | ui::kVCenter);
            canvas.text(ringCaption,
                        RectF(ring.X, cy + canvas.s(10.0f), ring.Width, canvas.s(16.0f)), 10.5f,
                        Weight::Regular, ui::color::muted(), ui::kCenter | ui::kVCenter);
        } else {
            canvas.text(ringCaption, RectF(ring.X, cy - canvas.s(9.0f), ring.Width, canvas.s(18.0f)),
                        11.5f, Weight::Regular, ui::color::muted(), ui::kCenter | ui::kVCenter);
        }

        // Status text beside the ring.
        const float tx = ring.GetRight() + canvas.s(30.0f);
        const float tw = hero.GetRight() - canvas.s(26.0f) - tx;
        const wchar_t* modeLabel = updateMode_ == UpdateMode::NoDrivers
                                       ? L"Só Windows (sem drivers)"
                                       : (updateMode_ == UpdateMode::DriversOnly
                                              ? L"Só drivers (sem atualizações do Windows)"
                                              : L"Windows + drivers + antivírus");
        canvas.text(std::wstring(L"Modo: ") + modeLabel,
                    RectF(tx, hero.Y + canvas.s(24.0f), tw, canvas.s(18.0f)), 12.0f,
                    Weight::Semibold, ui::color::accent(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
        canvas.text(lastPhase_, RectF(tx, hero.Y + canvas.s(44.0f), tw, canvas.s(34.0f)), 23.0f,
                    Weight::Semibold, ui::color::text(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
        // Wrapped; takes whatever height the card leaves above the meta line.
        const float currentY = hero.Y + canvas.s(82.0f);
        const float currentH =
            std::max(canvas.s(20.0f), hero.GetBottom() - canvas.s(48.0f) - currentY);
        canvas.text(lastCurrent_, RectF(tx, currentY, tw, currentH), 13.5f, Weight::Regular,
                    ui::color::muted(), ui::kLeft | ui::kTop | ui::kWrap | ui::kEllipsis);

        // Whole session, including the time spent in reboots.
        const long long sessionStart = sessionStartUnix_;
        const unsigned long long elapsedMs =
            sessionStart > 0 ? static_cast<unsigned long long>(std::max(0LL, unixNow() - sessionStart)) * 1000ULL
                             : nowMs() - workStartMs_;
        std::wstring meta = L"Tempo decorrido  " + formatElapsed(elapsedMs);
        if (runNumber_ > 1) {
            meta += L"     ·     Execução #" + std::to_wstring(runNumber_);
        }
        if (retried_) {
            meta += L"     ·     Tentativa automática";
        }
        canvas.text(meta, RectF(tx, hero.GetBottom() - canvas.s(40.0f), tw, canvas.s(18.0f)), 12.0f,
                    Weight::Semibold, ui::color::dim(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
    }

    drawStats(canvas, clip);

    // The only "log" on screen: a tiny block with the last few actions.
    if (!isEmptyRect(activityRect_) && intersects(clip, activityRect_)) {
        const RectF r = ui::toRectF(activityRect_);
        canvas.glass(r, 8.0f);
        const float pad = canvas.s(18.0f);
        canvas.text(L"Atividade",
                    RectF(r.X + pad, r.Y + canvas.s(9.0f), r.Width - pad * 2.0f, canvas.s(19.0f)),
                    12.0f, Weight::Semibold, ui::color::muted(), ui::kLeft | ui::kVCenter);

        const float lineH = canvas.s(19.0f);
        const float firstY = r.Y + canvas.s(33.0f);
        const int capacity =
            std::max(1, static_cast<int>((r.GetBottom() - canvas.s(8.0f) - firstY) / lineH));
        const int count = std::min<int>(capacity, static_cast<int>(recentLog_.size()));
        const int start = static_cast<int>(recentLog_.size()) - count;
        for (int i = 0; i < count; ++i) {
            const bool newest = i == count - 1;
            canvas.text(recentLog_[static_cast<size_t>(start + i)],
                        RectF(r.X + pad, firstY + lineH * static_cast<float>(i),
                              r.Width - pad * 2.0f, lineH),
                        11.5f, Weight::Regular,
                        newest ? ui::withAlpha(ui::color::text(), 235) : ui::color::dim(),
                        ui::kLeft | ui::kVCenter | ui::kEllipsis | ui::kMono);
        }
        if (count == 0) {
            canvas.text(L"À espera da primeira ação...",
                        RectF(r.X + pad, firstY, r.Width - pad * 2.0f, lineH), 11.5f,
                        Weight::Regular, ui::color::dim(), ui::kLeft | ui::kVCenter | ui::kMono);
        }
    }

    if (!isEmptyRect(footerTextRect_) && intersects(clip, footerTextRect_)) {
        canvas.text(L"Registo completo em %TEMP%\\WinAutoUpdater\\updater.log",
                    ui::toRectF(footerTextRect_), 11.5f, Weight::Regular, ui::color::dim(),
                    ui::kLeft | ui::kVCenter | ui::kEllipsis);
    }
}

std::wstring App::detailText() const {
    std::wstring text = doneSummary_;
    if (!stressLog_.empty()) {
        if (!text.empty()) {
            text += L"\r\n\r\n";
        }
        text += L"Testes de stress:\r\n" + stressLog_;
    }
    if (!doneHint_.empty()) {
        if (!text.empty()) {
            text += L"\r\n\r\n";
        }
        text += doneHint_;
    }
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) {
        text.pop_back();
    }
    return text;
}

void App::drawDone(Canvas& canvas, const RECT& clip) {
    const float phase = static_cast<float>(animFrame_ % kAnimFramesPerTurn) /
                        static_cast<float>(kAnimFramesPerTurn);

    if (!isEmptyRect(heroRect_) && intersects(clip, inflated(heroRect_, px(12.0f)))) {
        const RectF hero = ui::toRectF(heroRect_);
        canvas.glass(hero, 8.0f);

        Color accent = doneSuccess_ ? ui::color::green() : ui::color::red();
        ui::Icon icon = doneSuccess_ ? ui::Icon::Check : ui::Icon::Cross;
        if (uninstallState_ == 1) {
            accent = ui::color::amber();
            icon = ui::Icon::Trash;
        } else if (uninstallState_ == 2) {
            accent = ui::color::green();
            icon = ui::Icon::Check;
        }

        const float d = canvas.s(56.0f);
        const float cx = hero.X + canvas.s(24.0f);
        const float cy = hero.Y + (hero.Height - d) / 2.0f;
        const RectF circle(cx, cy, d, d);
        canvas.fillRound(circle, 28.0f, ui::withAlpha(accent, 34));
        canvas.strokeRound(circle, 28.0f, ui::withAlpha(accent, 200), 1.5f);
        if (uninstallState_ == 1) {
            canvas.ring(cx + d / 2.0f, cy + d / 2.0f, d / 2.0f - canvas.s(3.0f), 3.0f, -1.0f, phase);
        }
        const float iconSize = canvas.s(24.0f);
        canvas.icon(icon, RectF(cx + (d - iconSize) / 2.0f, cy + (d - iconSize) / 2.0f, iconSize,
                                iconSize),
                    accent);

        // Session counter on the right: what was installed and how long the
        // whole session took (reboots included).
        float metricsLeft = hero.GetRight();
        if (uninstallState_ == 0) {
            const float colW = canvas.s(150.0f);
            const float right = hero.GetRight() - canvas.s(24.0f);
            const float valueY = hero.Y + canvas.s(22.0f);
            const auto metric = [&](float x, const std::wstring& value, const std::wstring& caption,
                                    Color valueColor) {
                canvas.text(value, RectF(x, valueY, colW, canvas.s(36.0f)),
                            canvas.fitSize(value, 26.0f, 15.0f, Weight::Semibold, colW),
                            Weight::Semibold, valueColor, ui::kRight | ui::kVCenter);
                canvas.text(caption, RectF(x, valueY + canvas.s(38.0f), colW, canvas.s(18.0f)), 11.5f,
                            Weight::Regular, ui::color::muted(),
                            ui::kRight | ui::kVCenter | ui::kEllipsis);
            };
            const int done = uiStats_.installed;
            const bool drivers = updateMode_ == UpdateMode::DriversOnly;
            metric(right - colW, formatDuration(doneSeconds_), L"tempo total", ui::color::text());
            metric(right - colW * 2.0f - canvas.s(28.0f), std::to_wstring(done),
                   drivers ? (done == 1 ? L"driver instalado" : L"drivers instalados")
                           : (done == 1 ? L"instalada com sucesso" : L"instaladas com sucesso"),
                   done > 0 ? ui::color::green() : ui::color::text());
            const float sepX = right - colW - canvas.s(14.0f);
            Gdiplus::SolidBrush sep(Color(26, 255, 255, 255));
            canvas.g().FillRectangle(&sep, sepX, hero.Y + canvas.s(24.0f), std::max(1.0f, canvas.s(1.0f)),
                                     hero.Height - canvas.s(48.0f));
            metricsLeft = right - colW * 2.0f - canvas.s(28.0f) - canvas.s(16.0f);
        }

        const float tx = circle.GetRight() + canvas.s(20.0f);
        const float tw = metricsLeft - canvas.s(8.0f) - tx;
        canvas.text(doneTitle_, RectF(tx, hero.Y + canvas.s(16.0f), tw, canvas.s(32.0f)),
                    canvas.fitSize(doneTitle_, 21.0f, 15.0f, Weight::Semibold, tw), Weight::Semibold,
                    ui::color::text(), ui::kLeft | ui::kVCenter | ui::kEllipsis);
        canvas.text(doneSubtitle_, RectF(tx, hero.Y + canvas.s(50.0f), tw, hero.Height - canvas.s(60.0f)), 12.5f,
                    Weight::Regular, ui::color::muted(),
                    ui::kLeft | ui::kTop | ui::kWrap | ui::kEllipsis);
    }

    drawStats(canvas, clip);
    drawHealth(canvas, clip);

    if (!isEmptyRect(detailRect_) && intersects(clip, detailRect_)) {
        const RectF r = ui::toRectF(detailRect_);
        canvas.glass(r, 8.0f);

        const float padX = canvas.s(20.0f);
        const float padY = canvas.s(14.0f);
        const RectF inner(r.X + padX, r.Y + padY, r.Width - padX * 2.0f - canvas.s(8.0f),
                          r.Height - padY * 2.0f);
        const std::wstring text = detailText();
        const float contentH =
            text.empty() ? 0.0f : canvas.measure(text, 13.0f, Weight::Regular, inner.Width).Height;
        detailContentH_ = static_cast<int>(std::ceil(contentH));
        const int maxScroll =
            std::max(0, detailContentH_ - static_cast<int>(std::floor(inner.Height)));
        if (detailStickBottom_) {
            detailScroll_ = maxScroll;
        }
        detailScroll_ = std::clamp(detailScroll_, 0, maxScroll);

        if (!text.empty() && inner.Width > 4.0f && inner.Height > 4.0f) {
            const Gdiplus::GraphicsState saved = canvas.g().Save();
            canvas.g().SetClip(inner, Gdiplus::CombineModeIntersect);
            canvas.text(text,
                        RectF(inner.X, inner.Y - static_cast<float>(detailScroll_), inner.Width,
                              contentH + canvas.s(40.0f)),
                        13.0f, Weight::Regular, ui::withAlpha(ui::color::text(), 222),
                        ui::kLeft | ui::kTop | ui::kWrap);
            canvas.g().Restore(saved);
        }

        if (maxScroll > 0) {
            // Slim scroll indicator (mouse wheel scrolls the text).
            const float trackH = inner.Height;
            const float thumbH =
                std::max(canvas.s(24.0f), trackH * inner.Height / std::max(1.0f, contentH));
            const float thumbY = inner.Y + (trackH - thumbH) * static_cast<float>(detailScroll_) /
                                               static_cast<float>(maxScroll);
            canvas.fillRound(RectF(r.GetRight() - canvas.s(11.0f), thumbY, canvas.s(4.0f), thumbH),
                             2.0f, Color(90, 255, 255, 255));
        }
    }
}

void App::drawWidgets(Canvas& canvas, const RECT& clip) {
    const int glowMargin = px(14.0f);
    for (const Widget& w : widgets_) {
        if (!w.visible || !intersects(clip, inflated(w.rc, glowMargin))) {
            continue;
        }
        ui::ButtonState state;
        state.disabled = !w.enabled;
        state.hover = hoverId_ == w.id;
        state.pressed = pressedId_ == w.id && hoverId_ == w.id;
        const RectF r = ui::toRectF(w.rc);
        if (w.toggle) {
            const bool on = w.id == IDC_STRESS_TOGGLE ? autoStressAfterUpdate_ : reopenAfterRestart_;
            std::wstring sub;
            if (w.id == IDC_STRESS_TOGGLE) {
                sub = on ? L"Ligado — a bancada corre no fim da atualização"
                         : L"Desligado — só atualiza";
            }
            canvas.toggleRow(r, w.text, sub, on, state);
        } else {
            canvas.button(r, w.text, w.sub, w.style, state, w.icon);
        }
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

int App::widgetAt(POINT pt) const {
    for (const Widget& w : widgets_) {
        if (w.visible && w.enabled && PtInRect(&w.rc, pt)) {
            return w.id;
        }
    }
    return 0;
}

void App::onMouseMove(POINT pt) {
    if (!trackingMouse_) {
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd_;
        TrackMouseEvent(&track);
        trackingMouse_ = true;
    }
    const int id = widgetAt(pt);
    if (id != hoverId_) {
        const int previous = hoverId_;
        hoverId_ = id;
        invalidateWidget(previous);
        invalidateWidget(id);
    }
}

void App::onMouseLeave() {
    trackingMouse_ = false;
    if (hoverId_ != 0) {
        const int previous = hoverId_;
        hoverId_ = 0;
        invalidateWidget(previous);
    }
}

void App::onLeftDown(POINT pt) {
    const int id = widgetAt(pt);
    if (id == 0) {
        return;
    }
    pressedId_ = id;
    hoverId_ = id;
    SetCapture(hwnd_);
    invalidateWidget(id);
}

void App::onLeftUp(POINT pt) {
    if (pressedId_ == 0) {
        return;
    }
    const int id = pressedId_;
    pressedId_ = 0;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    invalidateWidget(id);
    if (widgetAt(pt) == id) {
        onCommand(id);
    }
}

void App::onMouseWheel(int delta) {
    if (screen() != Screen::Done || isEmptyRect(detailRect_)) {
        return;
    }
    detailStickBottom_ = false;
    detailScroll_ -= static_cast<int>(std::lround(static_cast<float>(delta) / 120.0f * scale_ * 48.0f));
    if (detailScroll_ < 0) {
        detailScroll_ = 0;
    }
    invalidate(&detailRect_);
}

void App::onCommand(int id) {
    switch (id) {
        case IDC_UPDATE:
            beginUpdate(UpdateMode::Full);
            break;
        case IDC_UPDATE_DRIVERS_ONLY:
            beginUpdate(UpdateMode::DriversOnly);
            break;
        case IDC_UPDATE_NO_DRIVERS:
            beginUpdate(UpdateMode::NoDrivers);
            break;
        case IDC_CONFIGURE_UPDATES:
            configureUpdates();
            break;
        case IDC_STRESS_TOGGLE:
            if (choosing_) {
                autoStressAfterUpdate_ = !autoStressAfterUpdate_;
                invalidateWidget(IDC_STRESS_TOGGLE);
            }
            break;
        case IDC_REOPEN_TOGGLE:
            if (uiDoneMode_) {
                reopenAfterRestart_ = !reopenAfterRestart_;
                invalidateWidget(IDC_REOPEN_TOGGLE);
                Scheduler scheduler(currentExecutable());
                if (reopenAfterRestart_) {
                    std::wstring error;
                    if (!scheduler.create(&error)) {
                        MessageBoxW(hwnd_,
                                    (L"Não foi possível agendar a reabertura após reinício:\r\n" +
                                     error)
                                        .c_str(),
                                    kAppTitle, MB_OK | MB_ICONWARNING);
                    }
                } else {
                    scheduler.remove();
                }
            }
            break;
        case IDC_UNINSTALL:
            // Available on the home screen and on the final screen.
            if ((uiDoneMode_ || choosing_) && uninstallState_ == 0) {
                performUninstall();
            }
            break;
        case IDC_RUN_TESTS:
            runStressTests();
            break;
        case IDC_RECORD_MACRO:
            toggleRecording();
            break;
        case IDC_MONITOR:
            launchMonitorTools();
            break;
        case IDC_OPEN_TOOLS:
            openTestTools();
            break;
        case IDC_GUIDE:
            showGuide();
            break;
        case IDC_REPORT:
            showReport();
            break;
        case IDC_RETRY:
            if (uiDoneMode_ && !doneSuccess_) {
                // Manual retry: same close-and-reopen, and the fresh process may
                // still use its own automatic retry once.
                if (!relaunchSelf(false)) {
                    MessageBoxW(hwnd_, L"Não foi possível reabrir a ferramenta automaticamente.\r\n"
                                       L"Fecha e abre o SingleUpdate.exe manualmente.",
                                kAppTitle, MB_OK | MB_ICONWARNING);
                }
            }
            break;
        case IDC_CLOSE:
            if (allowClose_) {
                running_ = false;
                DestroyWindow(hwnd_);
            }
            break;
        default:
            break;
    }
}

void App::onAnimTick() {
    ++animFrame_;
    const Screen current = screen();
    if (current == Screen::Working) {
        const RECT ring = inflated(ringRect_, px(12.0f));
        invalidate(&ring);
        invalidate(&pillRect_);
        // Activity dot.
        RECT dot = activityRect_;
        dot.right = dot.left + px(40.0f);
        dot.bottom = dot.top + px(30.0f);
        invalidate(&dot);
        if (animFrame_ % 20 == 0) {
            invalidate(&heroRect_);  // elapsed time, once per second
        }
    } else if (stressRunning_ || recording_ || uninstallState_ == 1) {
        invalidate(&pillRect_);
        if (uninstallState_ == 1) {
            invalidate(&heroRect_);
        }
    }
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

LRESULT CALLBACK App::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->handleMessage(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT App::handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) {
                layout();
            }
            return 0;
        case WM_GETMINMAXINFO: {
            // Never let the window shrink below a legible layout.
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            const UINT dpi = ui::dpiForWindow(hwnd);
            const float dpiScale = static_cast<float>(dpi) / 96.0f;
            const float minScale = std::min(fitScale_, std::max(0.5f, 0.62f * dpiScale));
            RECT frame{0, 0, 0, 0};
            ui::adjustWindowRect(&frame, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                                 static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)), dpi);
            info->ptMinTrackSize.x =
                static_cast<LONG>(std::lround(kDesignW * minScale)) + (frame.right - frame.left);
            info->ptMinTrackSize.y =
                static_cast<LONG>(std::lround(kDesignH * minScale)) + (frame.bottom - frame.top);
            return 0;
        }
        case WM_DPICHANGED: {
            // Moved to a monitor with different scaling: take Windows' suggested rect.
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_DISPLAYCHANGE:
            // Resolution changed (this tool sets the maximum resolution itself, and
            // GPU drivers get installed mid-run): re-fit and re-centre the window.
            fitWindowToScreen();
            layout();
            return 0;
        case WM_ERASEBKGND:
            // The whole client area is painted in WM_PAINT (double buffered).
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_MOUSEMOVE:
            onMouseMove(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        case WM_MOUSELEAVE:
            onMouseLeave();
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            onLeftDown(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        case WM_LBUTTONUP:
            onLeftUp(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        case WM_CAPTURECHANGED:
            if (pressedId_ != 0) {
                const int id = pressedId_;
                pressedId_ = 0;
                invalidateWidget(id);
            }
            return 0;
        case WM_MOUSEWHEEL:
            onMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && hoverId_ != 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wParam) != WA_INACTIVE && screen() == Screen::Home) {
                // Coming back from MacroHelper / Explorer: refresh the bench chips.
                refreshHelperStatus();
            }
            break;
        case WM_APP_STATUS: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                if (!uiDoneMode_ && retryCountdown_ == 0) {
                    setStatus(*text);
                }
                delete text;
            }
            return 0;
        }
        case WM_APP_PHASE: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            delete text;
            if (!uiDoneMode_ && retryCountdown_ == 0) {
                setRingPhase(static_cast<RingPhase>(static_cast<int>(wParam)));
            }
            return 0;
        }
        case WM_APP_CURRENT: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                if (!uiDoneMode_ && retryCountdown_ == 0) {
                    setCurrent(*text);
                }
                delete text;
            }
            return 0;
        }
        case WM_APP_STATS: {
            auto* snapshot = reinterpret_cast<UpdateStats*>(lParam);
            if (snapshot) {
                if (!uiDoneMode_) {
                    uiStats_ = *snapshot;
                    invalidate(&statsRect_);
                }
                delete snapshot;
            }
            return 0;
        }
        case WM_APP_LOG: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                if (!uiDoneMode_) {
                    pushRecentLog(*text);
                }
                delete text;
            }
            return 0;
        }
        case WM_APP_STRESS: {
            auto* message = reinterpret_cast<StressMessage*>(lParam);
            if (message) {
                stressLog_ += message->text + L"\r\n";
                writeLogLine(L"[stress] " + sanitizeLogLine(message->text));
                if (screen() == Screen::Done) {
                    doneHint_.clear();
                    detailStickBottom_ = true;
                    invalidate(&detailRect_);
                } else if (screen() == Screen::Home) {
                    setCurrent(message->text);
                }
                if (message->final) {
                    stressRunning_ = false;
                    setWidgetEnabled(IDC_RUN_TESTS, true);
                    setWidgetText(IDC_RUN_TESTS, L"Testes automáticos");
                    setWidgetEnabled(IDC_OPEN_TOOLS, true);
                    setWidgetText(IDC_OPEN_TOOLS, L"Abrir ferramentas");
                    invalidate(&pillRect_);
                    refreshHelperStatus();
                }
                delete message;
            }
            return 0;
        }
        case WM_APP_UNINSTALL_DONE: {
            choosing_ = false;
            uiDoneMode_ = true;
            uninstallState_ = 2;
            doneSuccess_ = true;
            showDoneStats_ = false;
            doneTitle_ = L"Desinstalado — reinicia para concluir";
            doneSubtitle_ = L"Clica em Fechar e reinicia o PC para completar a remoção.";
            doneSummary_ = L"DESINSTALAÇÃO CONCLUÍDA\r\n\r\n"
                           L"• Tarefa de reabertura removida.\r\n"
                           L"• Pasta helpers\\ removida (ferramentas, macro, …).\r\n"
                           L"• O SingleUpdate.exe é apagado no próximo reinício.";
            doneHint_.clear();
            stressLog_.clear();
            setWidgetEnabled(IDC_UNINSTALL, false);
            setWidgetText(IDC_UNINSTALL, L"Desinstalado");
            allowClose_ = true;
            setWidgetEnabled(IDC_CLOSE, true);
            setWidgetText(IDC_CLOSE, L"Fechar");
            layout();
            return 0;
        }
        case WM_APP_DUMP: {
            dumping_ = false;
            return 0;
        }
        case Macro::kStopMessage:
            finishRecording();
            return 0;
        case WM_APP_PROGRESS: {
            auto* percentPtr = reinterpret_cast<int*>(wParam);
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (!uiDoneMode_ && retryCountdown_ == 0) {
                if (percentPtr) {
                    setProgressPercent(*percentPtr);
                }
                if (text && !text->empty() && *text != lastCurrent_) {
                    // The percentage lives in the ring; the label shows what is
                    // being transferred / installed.
                    setCurrent(*text);
                }
            }
            delete percentPtr;
            delete text;
            return 0;
        }
        case WM_APP_DONE:
            finishSuccess();
            return 0;
        case WM_APP_HEALTH: {
            auto* snapshot = reinterpret_cast<Health::Snapshot*>(lParam);
            if (snapshot) {
                if (static_cast<int>(wParam) == healthGeneration_) {
                    health_ = *snapshot;
                    healthReady_ = true;
                    invalidate(&healthRect_);
                }
                delete snapshot;
            }
            return 0;
        }
        case WM_APP_REBOOT:
            requestReboot();
            return 0;
        case WM_APP_ERROR: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            const std::wstring message = text ? *text : L"Unexpected error.";
            delete text;
            // wParam = 0: transient failure — close and reopen once on our own
            // before bothering the user with the error screen.
            if (wParam == 0 && scheduleAutoRetry(message)) {
                return 0;
            }
            finishError(message);
            return 0;
        }
        case WM_TIMER:
            if (wParam == kRebootTimerId) {
                --rebootCountdown_;
                if (rebootCountdown_ > 0) {
                    setCurrent(L"O Windows vai reiniciar em " + std::to_wstring(rebootCountdown_) +
                               L" segundos para continuar as atualizações. Guarda o teu trabalho.");
                } else {
                    KillTimer(hwnd_, kRebootTimerId);
                    setCurrent(L"A enviar o comando de reinício...");
                    if (Restart::now()) {
                        appendLog(L"Comando de reinício enviado.");
                        allowClose_ = true;
                    } else {
                        showFinishedScreen(
                            false,
                            L"O reinício automático falhou. Reinicia o Windows manualmente.\r\n\r\n"
                            L"A tarefa agendada retoma o Win Auto Updater após o início de sessão.");
                    }
                }
            } else if (wParam == kRetryTimerId) {
                --retryCountdown_;
                if (retryCountdown_ > 0) {
                    lastCurrent_ = L"Fechar e reabrir costuma resolver. Nova tentativa em " +
                                   std::to_wstring(retryCountdown_) + L" s… (" +
                                   firstLine(pendingRetryError_) + L")";
                    invalidate(&heroRect_);
                } else {
                    KillTimer(hwnd_, kRetryTimerId);
                    retryCountdown_ = 0;
                    if (!relaunchSelf(true)) {
                        finishError(pendingRetryError_);
                    }
                }
            } else if (wParam == kAnimTimerId) {
                onAnimTick();
            }
            return 0;
        case WM_CLOSE:
            if (allowClose_) {
                running_ = false;
                DestroyWindow(hwnd_);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, kRebootTimerId);
            KillTimer(hwnd_, kAnimTimerId);
            KillTimer(hwnd_, kRetryTimerId);
            running_ = false;
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

#ifdef SU_UI_SNAPSHOT
// ---------------------------------------------------------------------------
// Developer aid (only in -DSU_UI_SNAPSHOT=ON builds): render each screen to PNG
// at several client sizes, without a window, to review the layout offline.
// ---------------------------------------------------------------------------
int App::runSnapshot(const std::filesystem::path& directory) {
    ui::startup();
    initWidgets();
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);

    CLSID png{};
    CLSIDFromString(L"{557CF406-1A04-11D3-9A73-0000F81EF32E}", &png);

    const auto shot = [&](const std::wstring& name, int w, int h) {
        layout(w, h);
        HDC screenDc = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screenDc);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(screenDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, dib);
        const RECT clip{0, 0, w, h};
        render(mem, w, h, clip);
        GdiFlush();
        {
            Gdiplus::Bitmap image(w, h, w * 4, PixelFormat32bppRGB, static_cast<BYTE*>(bits));
            const auto file = directory / (name + L"_" + std::to_wstring(w) + L"x" +
                                           std::to_wstring(h) + L".png");
            image.Save(file.c_str(), &png, nullptr);
        }
        SelectObject(mem, old);
        DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screenDc);
    };

    const int sizes[][2] = {{940, 580}, {780, 500}, {1340, 700}, {1264, 950}, {1880, 1160}};
    const auto all = [&](const std::wstring& name) {
        for (const auto& size : sizes) {
            shot(name, size[0], size[1]);
        }
    };

    // Home
    lastCurrent_ = kHomeHint;
    toolsPresent_ = true;
    helperPresent_ = true;
    macroPresent_ = false;
    excludedTitles_.insert(L"x");
    refreshFilterCaption();
    hoverId_ = IDC_UPDATE_NO_DRIVERS;
    all(L"1_home");
    hoverId_ = 0;

    // Working — downloading
    choosing_ = false;
    setWidgetEnabled(IDC_CLOSE, false);
    setWidgetEnabled(IDC_UNINSTALL, false);
    workStartMs_ = nowMs() - 754000;
    ringPhase_ = RingPhase::Downloading;
    lastPercent_ = 43;
    lastPhase_ = L"A transferir atualizações";
    lastCurrent_ = L"2026-11 Atualização Cumulativa para Windows 11 Version 24H2 para sistemas "
                   L"baseados em x64 (KB5046617)";
    uiStats_.found = 14;
    uiStats_.downloaded = 6;
    uiStats_.installed = 5;
    uiStats_.finished = 6;
    uiStats_.skipped = 1;
    uiStats_.failed = 0;
    recentLog_ = {L"Installed: Intel - System - 10.1.45.9", L"Download OK.",
                  L"Installing: Security Intelligence Update for Microsoft Defender Antivirus",
                  L"Downloading: 2026-11 Cumulative Update for Windows 11 (KB5046617)"};
    all(L"2_working");

    // Working — searching (indeterminate)
    ringPhase_ = RingPhase::Searching;
    lastPhase_ = L"A procurar atualizações";
    lastCurrent_ = L"A procurar atualizações no Windows Update...";
    animFrame_ = 13;
    shot(L"3_searching", 940, 580);
    shot(L"3_searching", 1880, 1160);

    // PC state for the done screens.
    health_.os.computer = L"DESKTOP-4F2K9";
    health_.os.product = L"Windows 11 Pro";
    health_.os.version = L"24H2 (26100.3194)";
    health_.activation.known = true;
    health_.activation.activated = true;
    health_.activation.status = 1;
    health_.activation.statusText = L"Licença ativa";
    health_.activation.channel = L"Retail";
    health_.devices.known = true;
    health_.devices.checked = 214;
    healthReady_ = true;

    // Done — success with stress log
    uiDoneMode_ = true;
    doneSuccess_ = true;
    showDoneStats_ = true;
    doneTitle_ = L"Concluído — este PC está pronto";
    doneSubtitle_ = L"Todas as atualizações disponíveis foram instaladas.";
    doneSeconds_ = 4380;
    uiStats_.found = 26;
    uiStats_.downloaded = 23;
    uiStats_.installed = 23;
    uiStats_.finished = 24;
    doneSummary_ = L"23 atualizações instaladas com sucesso em 1 h 13 min (2 reinícios).\r\n\r\n"
                   L"Antivírus: Microsoft Defender atualizado.\r\n\r\n"
                   L"Configuração pós-atualização:\r\n"
                   L"Ecrã: Resolution set to 1920 x 1080 @ 32-bit.\r\n"
                   L"Gráficos (NVIDIA): nvidia_app.exe copiado para o Ambiente de Trabalho.\r\n\r\n"
                   L"Podes fechar esta janela, correr os testes ou desinstalar a ferramenta.";
    stressLog_ = L"• Opened FurMark\r\n• Opened Prime95\r\n• Opened CrystalDiskMark\r\n"
                 L"• Opened powerMAX\r\n• Opened MemTest\r\nReplaying the recorded macro...\r\n";
    setWidgetEnabled(IDC_CLOSE, true);
    setWidgetEnabled(IDC_UNINSTALL, true);
    all(L"4_done");

    // Done — error
    doneSuccess_ = false;
    stressLog_.clear();
    doneTitle_ = L"Interrompido — ocorreu um erro";
    doneSubtitle_ = L"All updates failed.";
    doneSummary_ = L"All updates failed.\r\n\r\n- 2026-11 Cumulative Update (KB5046617): install — "
                   L"Install failed: Failed (0x80070643 — Fatal error during installation).\r\n\r\n"
                   L"A ferramenta já foi reaberta automaticamente uma vez e o erro repetiu-se.";
    uiStats_.failed = 1;
    shot(L"5_error", 940, 580);
    shot(L"5_error", 780, 500);
    shot(L"5_error", 1880, 1160);

    // Done — problems in the PC state
    doneSuccess_ = true;
    doneTitle_ = L"Concluído — este PC está pronto";
    doneSubtitle_ = L"As atualizações disponíveis foram processadas — algumas falharam (ver contadores).";
    doneSummary_ = L"22 atualizações instaladas com sucesso em 1 h 13 min (2 reinícios).\r\n\r\n"
                   L"Windows Update: Reparado — motivo: 1 atualização(ões) falharam duas vezes.\r\n\r\n"
                   L"Configuração pós-atualização:\r\nEcrã: Resolution set to 1920 x 1080 @ 32-bit.";
    uiStats_.installed = 22;
    health_.activation.activated = false;
    health_.activation.status = 5;
    health_.activation.statusText = L"Não ativado (modo de notificação)";
    health_.devices.problems = {
        {L"Controlador de Rede", L"Other", 28, L"drivers não instalados"},
        {L"NVIDIA GeForce GTX 1650", L"Display", 43, L"o Windows parou o dispositivo porque reportou problemas"}};
    health_.devices.disabled = {{L"Intel(R) Wireless Bluetooth(R)", L"Bluetooth", 22, L"desativado"}};
    layout();
    shot(L"6_done_problems", 940, 580);
    shot(L"6_done_problems", 1880, 1160);

    // Report window, with a fake session on disk.
    {
        const auto ledger = StateManager::baseDir() / L"update_ledger.txt";
        const auto info = StateManager::baseDir() / L"last_session.txt";
        textio::writeFile(
            ledger,
            L"I10\t0\ta1\t2026-12 Atualização Cumulativa para Windows 11 Version 24H2 para sistemas baseados em x64 (KB5051987) (26100.3194)\t\n"
            L"I11\t0\ta2\tSecurity Intelligence Update for Microsoft Defender Antivirus - KB2267602 (Version 1.423.9.0)\t\n"
            L"I10\t1\ta3\tIntel Corporation - Display - 32.0.101.6078\t\n"
            L"F10\t2\ta4\tRealtek Semiconductor Corp. - Extension - 10.0.22621.31313\tinstall — Failed (0x80070103 — The driver is already installed)\n"
            L"S00\t0\ta5\t2026-12 Cumulative Update Preview for .NET Framework 3.5 and 4.8.1 (KB5050577)\tbloqueada pelo filtro de updates\n");
        const long long end = unixNow();
        textio::writeFile(info, L"mode=0\nstarted=" + std::to_wstring(end - 4380) + L"\nfinished=" + std::to_wstring(end) +
                                    L"\nreboots=2\nsuccess=1\nheadline=As atualizações disponíveis foram processadas — algumas falharam (ver contadores).\n"
                                    L"repair=Reparado — motivo: 1 atualização(ões) falharam duas vezes. Serviços reiniciados, cache de transferências e catroot2 limpos\n"
                                    L"post=Ecrã: Resolution set to 1920 x 1080 @ 32-bit.\n"
                                    L"post=Gráficos (NVIDIA): nvidia_app.exe copiado para o Ambiente de Trabalho.\n"
                                    L"post=Painel do Windows Update: verificação pedida ao Windows — Definições → Windows Update passa a mostrar a verificação de hoje.\n");
        stressLog_ = L"• Opened FurMark\r\n• Opened Prime95\r\n• Missing CrystalDiskMark under helpers\r\n";
        const Report::Document document = buildReport();
        Report::renderPng(document, (directory / L"7_report_780x620.png").wstring(), 780, 620, 0);
        Report::renderPng(document, (directory / L"7_report_scrolled_780x620.png").wstring(), 780, 620, 100000);
        Report::renderPng(document, (directory / L"7_report_600x460.png").wstring(), 600, 460, 0);
        Report::renderPng(document, (directory / L"7_report_1560x1240.png").wstring(), 1560, 1240, 0);
        Report::renderPng(document, (directory / L"7_report_scrolled_1560x1240.png").wstring(), 1560, 1240, 100000);
        // Filter dialog with a typical list.
        std::vector<UpdateChoice> choices = {
            {L"2026-12 Atualização Cumulativa para Windows 11 Version 24H2 para sistemas baseados em x64 (KB5051987) (26100.3194)", true},
            {L"2026-12 Cumulative Update Preview for .NET Framework 3.5 and 4.8.1 for Windows 11, version 24H2 (KB5050577)", false},
            {L"Security Intelligence Update for Microsoft Defender Antivirus - KB2267602 (Version 1.423.9.0)", true},
            {L"Intel Corporation - Display - 32.0.101.6078", true},
            {L"Realtek Semiconductor Corp. - Extension - 10.0.22621.31313", false},
            {L"Microsoft Edge-Stable Channel Version 132 Update for x64 based Edge-Chromium 132.0.2957.115", true},
            {L"Windows Malicious Software Removal Tool x64 - v5.131 (KB890830)", true},
            {L"Lenovo Ltd. - Firmware - 1.44", true}};
        renderUpdatePickerPng(choices, (directory / L"8_filter_1360x1040.png").wstring(), 1360, 1040);
        std::error_code removeEc;
        std::filesystem::remove(ledger, removeEc);
        std::filesystem::remove(info, removeEc);
    }

    releaseSurfaces();
    ui::shutdown();
    return 0;
}
#endif
