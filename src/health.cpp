#include "health.hpp"

#include "com_ptr.hpp"

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>

#include <cfgmgr32.h>
#include <setupapi.h>
#include <wbemidl.h>

#include <string>
#include <vector>

namespace Health {
namespace {

// Windows' own application id in the Software Licensing service.
constexpr const wchar_t* kWindowsAppId = L"55c92734-d682-4d71-983e-d6ec3f16059f";

std::wstring licenseStatusText(int status) {
    switch (status) {
        case 0:
            return L"Sem licença";
        case 1:
            return L"Licença ativa";
        case 2:
            return L"Período inicial — ainda não ativado";
        case 3:
            return L"Período de tolerância — o hardware mudou, é preciso reativar";
        case 4:
            return L"Período de tolerância — licença não genuína";
        case 5:
            return L"Não ativado (modo de notificação)";
        case 6:
            return L"Período de tolerância alargado";
        default:
            return L"Estado desconhecido (" + std::to_wstring(status) + L")";
    }
}

std::wstring problemText(unsigned long code) {
    switch (code) {
        case 1:
            return L"configurado incorretamente";
        case 3:
            return L"driver danificado ou falta de memória";
        case 10:
            return L"o dispositivo não consegue arrancar";
        case 12:
            return L"sem recursos livres suficientes";
        case 14:
            return L"precisa de reiniciar o PC";
        case 18:
            return L"é preciso reinstalar os drivers";
        case 19:
            return L"configuração no registo danificada";
        case 21:
            return L"a ser removido pelo Windows";
        case 24:
            return L"não presente ou drivers incompletos";
        case 28:
            return L"drivers não instalados";
        case 29:
            return L"desativado pelo firmware (BIOS)";
        case 31:
            return L"o Windows não consegue carregar os drivers";
        case 32:
            return L"o serviço do driver está desativado";
        case 37:
            return L"o driver falhou ao iniciar";
        case 38:
            return L"uma versão anterior do driver ainda está carregada";
        case 39:
            return L"driver danificado ou em falta";
        case 40:
            return L"informação do serviço do driver danificada";
        case 41:
            return L"driver carregado mas o hardware não foi encontrado";
        case 43:
            return L"o Windows parou o dispositivo porque reportou problemas";
        case 44:
            return L"parado por uma aplicação ou serviço";
        case 47:
            return L"preparado para remoção segura";
        case 48:
            return L"driver bloqueado por problemas de compatibilidade";
        case 49:
            return L"o registo do sistema excedeu o tamanho";
        case 52:
            return L"a assinatura digital do driver não foi verificada";
        default:
            return L"erro código " + std::to_wstring(code);
    }
}

std::wstring deviceProperty(HDEVINFO set, SP_DEVINFO_DATA* data, DWORD property) {
    wchar_t buffer[512]{};
    DWORD type = 0;
    if (SetupDiGetDeviceRegistryPropertyW(set, data, property, &type, reinterpret_cast<BYTE*>(buffer),
                                          sizeof(buffer) - sizeof(wchar_t), nullptr) &&
        (type == REG_SZ || type == REG_MULTI_SZ)) {
        return buffer;
    }
    return {};
}

std::wstring registryString(const wchar_t* name) {
    wchar_t buffer[256]{};
    DWORD size = sizeof(buffer) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name,
                     RRF_RT_REG_SZ, nullptr, buffer, &size) == ERROR_SUCCESS) {
        return buffer;
    }
    return {};
}

DWORD registryDword(const wchar_t* name) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name,
                 RRF_RT_REG_DWORD, nullptr, &value, &size);
    return value;
}

int variantInt(const VARIANT& v) {
    switch (v.vt) {
        case VT_I4:
            return v.lVal;
        case VT_UI4:
            return static_cast<int>(v.ulVal);
        case VT_I2:
            return v.iVal;
        case VT_UI1:
            return v.bVal;
        default:
            return -1;
    }
}

}  // namespace

Activation checkActivation() {
    Activation result;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = SUCCEEDED(init);
    {
        ComPtr<IWbemLocator> locator;
        HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
                                      reinterpret_cast<void**>(locator.put()));
        ComPtr<IWbemServices> services;
        if (SUCCEEDED(hr) && locator) {
            hr = locator->ConnectServer(BStr(L"ROOT\\CIMV2"), nullptr, nullptr, nullptr, 0, nullptr,
                                        nullptr, services.put());
        }
        if (SUCCEEDED(hr) && services) {
            CoSetProxyBlanket(services.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                              RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
            const std::wstring query =
                std::wstring(L"SELECT LicenseStatus, ProductKeyChannel FROM SoftwareLicensingProduct "
                             L"WHERE ApplicationID='") +
                kWindowsAppId + L"' AND PartialProductKey IS NOT NULL";
            ComPtr<IEnumWbemClassObject> rows;
            hr = services->ExecQuery(BStr(L"WQL"), BStr(query.c_str()),
                                     WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                                     rows.put());
            if (SUCCEEDED(hr) && rows) {
                for (;;) {
                    ComPtr<IWbemClassObject> row;
                    ULONG got = 0;
                    if (rows->Next(30000, 1, row.put(), &got) != WBEM_S_NO_ERROR || got == 0) {
                        break;
                    }
                    VARIANT status;
                    VariantInit(&status);
                    int value = -1;
                    if (SUCCEEDED(row->Get(L"LicenseStatus", 0, &status, nullptr, nullptr))) {
                        value = variantInt(status);
                    }
                    VariantClear(&status);
                    std::wstring channel;
                    VARIANT channelValue;
                    VariantInit(&channelValue);
                    if (SUCCEEDED(row->Get(L"ProductKeyChannel", 0, &channelValue, nullptr, nullptr)) &&
                        channelValue.vt == VT_BSTR && channelValue.bstrVal != nullptr) {
                        channel = channelValue.bstrVal;
                    }
                    VariantClear(&channelValue);
                    // Several keys can be installed; the licensed one wins.
                    if (!result.known || value == 1) {
                        result.known = true;
                        result.status = value;
                        result.channel = channel;
                    }
                    if (value == 1) {
                        break;
                    }
                }
                result.detail = result.known ? L"WMI SoftwareLicensingProduct"
                                             : L"WMI: nenhuma chave de produto instalada";
                if (!result.known) {
                    // No product key at all: definitely not activated.
                    result.known = true;
                    result.status = 0;
                }
            } else {
                result.detail = L"WMI query failed (0x" + std::to_wstring(static_cast<unsigned long>(hr)) + L")";
            }
        } else {
            result.detail = L"WMI unavailable";
        }
    }
    if (uninit) {
        CoUninitialize();
    }
    if (result.known) {
        result.activated = result.status == 1;
        result.statusText = licenseStatusText(result.status);
    } else {
        result.statusText = L"Não foi possível ler o estado da ativação";
    }
    return result;
}

Devices checkDevices() {
    Devices result;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        return result;
    }
    result.known = true;
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        ++result.checked;
        ULONG status = 0;
        ULONG problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, data.DevInst, 0) != CR_SUCCESS) {
            continue;
        }
        if ((status & DN_HAS_PROBLEM) == 0 || problem == CM_PROB_PHANTOM) {
            continue;
        }
        DeviceProblem device;
        device.name = deviceProperty(set, &data, SPDRP_FRIENDLYNAME);
        if (device.name.empty()) {
            device.name = deviceProperty(set, &data, SPDRP_DEVICEDESC);
        }
        if (device.name.empty()) {
            device.name = L"Dispositivo desconhecido";
        }
        device.deviceClass = deviceProperty(set, &data, SPDRP_CLASS);
        device.code = problem;
        if (problem == CM_PROB_DISABLED) {
            device.problem = L"desativado";
            result.disabled.push_back(device);
        } else {
            device.problem = problemText(problem);
            result.problems.push_back(device);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return result;
}

OsInfo osInfo() {
    OsInfo info;
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(computer, &size)) {
        info.computer = computer;
    }
    info.product = registryString(L"ProductName");
    const std::wstring build = registryString(L"CurrentBuild");
    // Windows 11 still reports "Windows 10 ..." as ProductName.
    if (!build.empty() && _wtoi(build.c_str()) >= 22000 && info.product.rfind(L"Windows 10", 0) == 0) {
        info.product.replace(0, 10, L"Windows 11");
    }
    std::wstring display = registryString(L"DisplayVersion");
    if (display.empty()) {
        display = registryString(L"ReleaseId");
    }
    const DWORD ubr = registryDword(L"UBR");
    info.version = display;
    if (!build.empty()) {
        info.version += (info.version.empty() ? L"" : L" ") + std::wstring(L"(") + build +
                        (ubr > 0 ? L"." + std::to_wstring(ubr) : std::wstring()) + L")";
    }
    return info;
}

Snapshot collect() {
    Snapshot snapshot;
    snapshot.os = osInfo();
    snapshot.devices = checkDevices();
    snapshot.activation = checkActivation();
    return snapshot;
}

}  // namespace Health
