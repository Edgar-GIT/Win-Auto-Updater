#pragma once

// State of the PC shown on the final screen and in the report: Windows
// activation and the devices that Device Manager flags with a problem (the
// yellow triangle). Both are read-only checks; call them off the UI thread,
// the licensing query can take a few seconds.

#include <string>
#include <vector>

namespace Health {

struct Activation {
    bool known = false;      // false = could not be read
    bool activated = false;  // LicenseStatus = 1 (licensed)
    int status = -1;         // SoftwareLicensingProduct.LicenseStatus
    std::wstring statusText; // in Portuguese
    std::wstring channel;    // Retail / OEM:DM / Volume:MAK ...
    std::wstring detail;     // how it was read / why it failed
};

struct DeviceProblem {
    std::wstring name;
    std::wstring deviceClass;
    unsigned long code = 0;  // CM_PROB_*
    std::wstring problem;    // in Portuguese
};

struct Devices {
    bool known = false;
    int checked = 0;
    std::vector<DeviceProblem> problems;  // yellow triangle: needs attention
    std::vector<DeviceProblem> disabled;  // turned off on purpose (code 22)
};

struct OsInfo {
    std::wstring computer;
    std::wstring product;  // "Windows 11 Pro"
    std::wstring version;  // "24H2 (26100.2894)"
};

Activation checkActivation();
Devices checkDevices();
OsInfo osInfo();

struct Snapshot {
    Activation activation;
    Devices devices;
    OsInfo os;
};
Snapshot collect();

}  // namespace Health
