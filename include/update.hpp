#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "com_ptr.hpp"

struct IUpdate;
struct IUpdateCollection;
struct IUpdateSession;

// Live, cumulative counters for the whole update session. Reported to the UI
// after every meaningful step so the on-screen numbers move in real time
// instead of only updating once a full cycle has completed.
struct UpdateStats {
    int found = 0;
    int downloaded = 0;
    int installed = 0;
    int skipped = 0;
    int failed = 0;
    int finished = 0;  // installed + skipped + failed (items fully processed)
    // Microsoft Defender (antivirus) updates: applied / could not be applied.
    int avUpdated = 0;
    int avFailed = 0;
};

class UpdateEngine {
public:
    enum class Phase {
        Searching,
        Downloading,
        Installing,
        CheckingAgain,
        UpToDate,
        RebootRequired
    };

    using StatusCallback = std::function<void(Phase, std::wstring_view)>;
    using LogCallback = std::function<void(std::wstring_view)>;
    using ProgressCallback = std::function<void(std::wstring_view title, int percent)>;
    using StatsCallback = std::function<void(const UpdateStats&)>;

    struct Result {
        bool success = false;
        bool rebootRequired = false;
        bool pendingRestart = false;
        bool upToDate = false;
        bool hadFailures = false;
        int updatesFound = 0;
        int updatesDownloaded = 0;
        int updatesInstalled = 0;
        int updatesFailed = 0;
        int updatesSkipped = 0;
        bool finalVerificationDone = false;
        std::wstring message;
    };

    // Which updates a cycle searches for and installs.
    enum class Scope {
        All,           // Windows + drivers + antivirus
        SoftwareOnly,  // Windows / Microsoft software only, never a driver
        DriversOnly    // hardware drivers only, never a Windows update
    };
    void setScope(Scope scope) {
        scope_ = scope;
    }

    // Every update of the session is counted once, by its Windows Update id,
    // even though each search (and each reboot) lists the pending ones again.
    // The ledger lives in this file so the counts survive reboots; resume=false
    // starts a new session (the file is cleared).
    void useLedger(const std::filesystem::path& file, bool resume);

    // One update of the session, as the ledger file records it (for the report).
    struct LedgerRow {
        wchar_t outcome = L'P';  // P pending, I installed, S skipped, F failed
        bool downloaded = false;
        bool antivirus = false;
        int failCount = 0;
        std::wstring title;
        std::wstring note;  // why it was skipped / how it failed
    };
    static std::vector<LedgerRow> readLedger(const std::filesystem::path& file);

    // Updates of this session that already failed at least twice and are still
    // not installed — the signal to repair Windows Update's components.
    int repeatedFailures() const;

    // Standard Windows Update repair: stops wuauserv / BITS / cryptsvc, sets
    // aside the download cache (SoftwareDistribution\Download), catroot2 and the
    // BITS queue, then starts the services again. Update history is kept.
    static bool repairComponents(std::wstring* detail);

    void setStatusCallback(StatusCallback callback);
    void setLogCallback(LogCallback callback);
    void setProgressCallback(ProgressCallback callback);
    void setStatsCallback(StatsCallback callback);
    // Titles blocked via helpers\update_filter.txt ("Filtro updates").
    void setExcludedTitles(std::unordered_set<std::wstring> titles);
    Result runCycle();

    // Blocking WU search — call from a worker thread. Returns pending update titles.
    static std::vector<std::wstring> listPendingTitles(std::wstring* error = nullptr);

    // Asks Windows' own update orchestrator (the one behind Settings → Windows
    // Update) to run a scan, so the Settings page shows "last checked: today"
    // after updates were installed through this app. Fire-and-forget: the scan
    // itself runs in the background inside Windows. Returns what was tried.
    static bool refreshSettingsPage(std::wstring* detail);

    // "pnputil /scan-devices": re-enumerates the hardware so every device is
    // known before Windows Update is asked for drivers. Windows 10 2004+.
    static bool rescanDevices(std::wstring* detail);

    // Strip KB ids / dates so "Cumulative Update … (KB504…)" still matches next month's KB.
    static std::wstring normalizeTitle(std::wstring_view title);
    static bool isTitleBlocked(std::wstring_view title,
                               const std::unordered_set<std::wstring>& blocked);

    struct StepOutcome {
        bool ok = false;
        bool rebootRequired = false;
        std::wstring detail;
    };

    const UpdateStats& totals() const {
        return totals_;
    }

private:
    StatusCallback statusCallback_;
    LogCallback logCallback_;
    ProgressCallback progressCallback_;
    StatsCallback statsCallback_;

    UpdateStats totals_;
    enum class Outcome : wchar_t { Pending = L'P', Installed = L'I', Skipped = L'S', Failed = L'F' };
    struct LedgerEntry {
        Outcome outcome = Outcome::Pending;
        bool downloaded = false;
        bool antivirus = false;
        int failCount = 0;
        std::wstring title;
        std::wstring note;
    };
    std::unordered_map<std::wstring, LedgerEntry> ledger_;
    std::filesystem::path ledgerFile_;
    void ledgerFound(const std::wstring& key, const std::wstring& title, bool antivirus);
    void ledgerSet(const std::wstring& key, Outcome outcome, const std::wstring& note = {});
    void ledgerDownloaded(const std::wstring& key);
    void ledgerChanged();
    Scope scope_ = Scope::All;
    const wchar_t* criteria() const;
    // Attempts per antivirus update family (normalized title) — bounds retries so a
    // definition update that keeps reappearing can never loop forever.
    std::unordered_map<std::wstring, int> avAttempts_;
    std::unordered_set<std::wstring> excludedTitles_;
    std::unordered_set<std::wstring> excludedNormalized_;

    void notify(Phase phase, std::wstring_view detail = L"") const;
    void log(std::wstring_view message) const;
    void progress(std::wstring_view title, int percent) const;
    void notifyStats() const;
    void refreshFinished();

    StepOutcome downloadOne(IUpdateSession* session, IUpdate* update, IUpdateCollection* searchResults,
                            LONG updateIndex, std::wstring_view title) const;
    StepOutcome installOne(IUpdateSession* session, IUpdate* update, IUpdateCollection* searchResults,
                           LONG updateIndex, std::wstring_view title) const;
    bool hasPendingRestart(IUpdateSession* session) const;
    ComPtr<IUpdateCollection> makeSingleCollection(IUpdate* update) const;
    ComPtr<IUpdateCollection> makeCollectionFallback(IUpdateCollection* searchResults, LONG updateIndex) const;
};
