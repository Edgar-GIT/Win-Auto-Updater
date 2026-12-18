#pragma once

#include <filesystem>
#include <string>

class StateManager {
public:
    struct State {
        std::wstring phase = L"installing";
        int rebootCount = 0;
        bool withoutDrivers = false;
        // 0 = Full, 1 = NoDrivers, 2 = DriversOnly (matches App::UpdateMode).
        int updateMode = 0;
        // When the first run of this update session started (Unix seconds), for
        // the total time on the final screen. The per-update counts live in
        // update_ledger.txt (UpdateEngine::useLedger).
        long long startedAt = 0;
        // Windows Update's components were already repaired in this session.
        bool wuRepaired = false;
    };

    StateManager();

    State load(std::wstring* error = nullptr) const;
    bool save(const State& state, std::wstring* error = nullptr) const;
    bool remove() const;

    static std::filesystem::path baseDir();
    static std::filesystem::path filePath();

private:
    std::filesystem::path filePath_;
};
