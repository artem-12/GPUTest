// Тест системной памяти: DDR4–DDR5, стабильность, ECC, сбойные области.
#include "ramtest.h"
#include <WbemIdl.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>
#include <string>

#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

// wevtapi.h отсутствует в этом SDK — объявляем нужные функции вручную
extern "C" {
    __declspec(dllimport) HANDLE WINAPI EvtQuery(HANDLE, LPCWSTR, LPCWSTR, DWORD);
    __declspec(dllimport) BOOL   WINAPI EvtNext(HANDLE, DWORD, HANDLE*, DWORD, DWORD, DWORD*);
    __declspec(dllimport) BOOL   WINAPI EvtClose(HANDLE);
}
#define EVT_QUERY_CHANNEL_PATH 0x00000001

// ---------------------------------------------------------------------------
//  Типы памяти по сырому SMBIOS-коду (Win32_PhysicalMemory.SMBIOSMemoryType)
// ---------------------------------------------------------------------------
static const wchar_t* SmbiosMemTypeName(unsigned code) {
    switch (code) {
        case 0x12: return L"DDR";
        case 0x13: return L"DDR2";
        case 0x14: return L"DDR2 FB-DIMM";
        case 0x18: return L"DDR3";
        case 0x19: return L"FBD2";
        case 0x1A: return L"DDR4";
        case 0x1B: return L"LPDDR";
        case 0x1C: return L"LPDDR2";
        case 0x1D: return L"LPDDR3";
        case 0x1E: return L"LPDDR4";
        case 0x1F: return L"Non-volatile";
        case 0x20: return L"HBM";
        case 0x21: return L"HBM2";
        case 0x22: return L"DDR5";
        case 0x23: return L"LPDDR5";
        case 0x24: return L"HBM3";
        default:   return nullptr;
    }
}

// ---------------------------------------------------------------------------
//  WMI: информация о модулях памяти
// ---------------------------------------------------------------------------
static std::wstring WmiBstr(IWbemClassObject* o, const wchar_t* name) {
    VARIANT v; VariantInit(&v);
    std::wstring s;
    if (SUCCEEDED(o->Get(name, 0, &v, nullptr, nullptr)))
        if (v.vt == VT_BSTR && v.bstrVal) s = v.bstrVal;
    VariantClear(&v);
    return s;
}

static unsigned long long WmiU64(IWbemClassObject* o, const wchar_t* name) {
    VARIANT v; VariantInit(&v);
    unsigned long long r = 0;
    if (SUCCEEDED(o->Get(name, 0, &v, nullptr, nullptr))) {
        switch (v.vt) {
            case VT_UI8: r = v.ullVal; break;
            case VT_UI4: r = v.uintVal; break;
            case VT_I4:  r = (unsigned long long)v.lVal; break;
            case VT_BSTR: if (v.bstrVal) r = _wtoi64(v.bstrVal); break;
            default: {
                VARIANT o2; VariantInit(&o2);
                if (SUCCEEDED(VariantChangeType(&o2, &v, 0, VT_UI8))) r = o2.ullVal;
                VariantClear(&o2);
            }
        }
    }
    VariantClear(&v);
    return r;
}

// регистронезависимое сравнение префикса строки
static bool WstrPrefixI(const std::wstring& s, const wchar_t* prefix) {
    size_t n = wcslen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        wchar_t a = s[i], b = prefix[i];
        if (a >= L'a' && a <= L'z') a -= 32;
        if (b >= L'a' && b <= L'z') b -= 32;
        if (a != b) return false;
    }
    return true;
}

// Эвристика: если BIOS не передал производителя в SMBIOS, определяем его по
// префиксу партийного номера. Таблица — по префиксам основных производителей.
// Порядок важен: сначала специфичные (длинные) префиксы, потом общие.
static std::wstring InferManufacturer(const std::wstring& pn) {
    static const struct { const wchar_t* p; const wchar_t* m; } kTable[] = {
        { L"F4-",  L"G.SKILL" },        { L"F5-",  L"G.SKILL" },        // G.SKILL DDR4/DDR5
        { L"KF4",  L"Kingston" },       { L"KF3",  L"Kingston" },       { L"KFR",  L"Kingston" },
        { L"KVR",  L"Kingston" },       { L"HX4",  L"Kingston" },       { L"HX3",  L"Kingston" },
        { L"KHX",  L"Kingston" },
        { L"CMW",  L"Corsair" },        { L"CMK",  L"Corsair" },        { L"CMZ",  L"Corsair" },
        { L"CMT",  L"Corsair" },        { L"CMO",  L"Corsair" },        { L"CMG",  L"Corsair" },
        { L"CM",   L"Corsair" },
        { L"M378", L"Samsung" },        { L"M391", L"Samsung" },        { L"M393", L"Samsung" },
        { L"M323", L"Samsung" },        { L"M334", L"Samsung" },        { L"M470", L"Samsung" },
        { L"M471", L"Samsung" },        { L"M046", L"Samsung" },        { L"M3",   L"Samsung" },
        { L"M4",   L"Samsung" },
        { L"HMGB", L"SK hynix" },       { L"HMA",  L"SK hynix" },       { L"H9G",  L"SK hynix" },
        { L"H5G",  L"SK hynix" },
        { L"MTA",  L"Micron" },         { L"MT1",  L"Micron" },         { L"MT2",  L"Micron" },
        { L"CT",   L"Crucial" },
        { L"AX4",  L"XPG (ADATA)" },    { L"AX3",  L"XPG (ADATA)" },    { L"AX2",  L"XPG (ADATA)" },
        { L"AM4",  L"ADATA" },          { L"ASU",  L"ADATA" },
        { L"TYFD", L"TEAMGROUP" },      { L"TYF",  L"TEAMGROUP" },      { L"TLGR", L"TEAMGROUP" },
        { L"TCP",  L"TEAMGROUP" },
        { L"PSD4", L"Patriot" },        { L"PV4",  L"Patriot" },
        { nullptr, nullptr }
    };
    for (int i = 0; kTable[i].p; ++i)
        if (WstrPrefixI(pn, kTable[i].p)) return kTable[i].m;
    return std::wstring();
}

void GetRamInfo(RamInfo& out) {
    MEMORYSTATUSEX ms = { sizeof(ms) };
    if (GlobalMemoryStatusEx(&ms)) {
        out.totalBytes = ms.ullTotalPhys;
        out.availBytes = ms.ullAvailPhys;
    }

    wchar_t hexbuf[32];
    auto H = [&](HRESULT h) -> std::wstring {
        swprintf(hexbuf, 32, L"0x%08X", (unsigned)(uint32_t)h);
        return hexbuf;
    };

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_SPEED_OVER_MEMORY);
    bool weInit = SUCCEEDED(hr);
    out.diag += L"CoInit=" + H(hr) + L"; ";
    if (!weInit && hr != RPC_E_CHANGED_MODE) return;

    IWbemLocator* pLoc = nullptr;
    hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                          IID_IWbemLocator, (LPVOID*)&pLoc);
    out.diag += L"Locator=" + H(hr) + L"; ";
    if (SUCCEEDED(hr) && pLoc) {
        IWbemServices* pSvc = nullptr;
        BSTR path = SysAllocString(L"ROOT\\CIMV2");
        hr = pLoc->ConnectServer(path, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &pSvc);
        SysFreeString(path);
        out.diag += L"Connect=" + H(hr) + L"; ";
        if (SUCCEEDED(hr) && pSvc) {
            // без установки impersonation-уровня прокси WMI отказывает в запросах (ACCESS_DENIED)
            hr = CoSetProxyBlanket(pSvc, RPC_C_AUTHN_DEFAULT, RPC_C_AUTHZ_DEFAULT, nullptr,
                                   RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE,
                                   nullptr, EOAC_DEFAULT);
            out.diag += L"Blanket=" + H(hr) + L"; ";
            BSTR q = SysAllocString(L"SELECT * FROM Win32_PhysicalMemory");
            IEnumWbemClassObject* pEnum = nullptr;
            // аргументы: (язык запроса, текст запроса, флаги, контекст, выходной enum)
            hr = pSvc->ExecQuery(L"WQL", q, WBEM_FLAG_FORWARD_ONLY, nullptr, &pEnum);
            SysFreeString(q);
            out.diag += L"Query=" + H(hr) + L"; ";
            if (SUCCEEDED(hr) && pEnum) {
                IWbemClassObject* pObj = nullptr;
                ULONG ret = 0;
                int n = 0;
                while (true) {
                    HRESULT nh = pEnum->Next(0, 1, &pObj, &ret);
                    if (nh != WBEM_S_NO_ERROR || ret == 0) { out.diag += L"Next=" + H(nh) + L"/ret=" + std::to_wstring(ret) + L"; "; break; }
                    DimmInfo d;
                    d.slot         = WmiBstr(pObj, L"DeviceLocator");
                    d.manufacturer = WmiBstr(pObj, L"Manufacturer");
                    d.partNumber   = WmiBstr(pObj, L"PartNumber");
                    d.capacityBytes= WmiU64(pObj, L"Capacity");
                    d.smbiosType   = (unsigned)WmiU64(pObj, L"SMBIOSMemoryType");
                    d.speedMHz     = (unsigned)WmiU64(pObj, L"ConfiguredClockSpeed");
                    if (!d.speedMHz) d.speedMHz = (unsigned)WmiU64(pObj, L"Speed");
                    d.totalWidth   = (unsigned)WmiU64(pObj, L"TotalWidth");
                    d.dataWidth    = (unsigned)WmiU64(pObj, L"DataWidth");
                    d.ecc          = (d.dataWidth > 0 && d.totalWidth > d.dataWidth);
                    const wchar_t* tn = SmbiosMemTypeName(d.smbiosType);
                    if (tn) d.typeName = tn;
                    else { wchar_t b[32]; swprintf(b, 32, L"тип 0x%X", d.smbiosType); d.typeName = b; }
                    // если BIOS не передал производителя (SMBIOS пуст/"Unknown") —
                    // определяем его по префиксу партийного номера
                    {
                        std::wstring m = d.manufacturer;
                        size_t b = m.find_first_not_of(L" \t");
                        size_t e = m.find_last_not_of(L" \t");
                        std::wstring mt = (b == std::wstring::npos) ? std::wstring() : m.substr(b, e - b + 1);
                        bool unknown = mt.empty()
                            || _wcsicmp(mt.c_str(), L"Unknown") == 0
                            || _wcsicmp(mt.c_str(), L"NO OEM DIMM") == 0
                            || _wcsicmp(mt.c_str(), L"Default string") == 0;
                        if (unknown && !d.partNumber.empty()) {
                            std::wstring inf = InferManufacturer(d.partNumber);
                            if (!inf.empty()) { d.manufacturer = inf; d.manufacturerInferred = true; }
                        }
                    }
                    out.dimms.push_back(d);
                    pObj->Release();
                    n++;
                }
                out.diag += L"rows=" + std::to_wstring(n) + L"; ";
                pEnum->Release();
            }
            pSvc->Release();
        }
        pLoc->Release();
    }
    out.wmiOk = !out.dimms.empty();
    if (weInit) CoUninitialize();
}

// ---------------------------------------------------------------------------
//  ECC: возможности + аппаратные ошибки (WHEA) из журнала System
// ---------------------------------------------------------------------------
static bool ScanWheaEvents(unsigned long long& total) {
    total = 0;
    HANDLE hQuery = EvtQuery(nullptr, L"System",
                             L"Provider[@Name='Microsoft-Windows-WHEA-Logger']",
                             EVT_QUERY_CHANNEL_PATH);
    if (!hQuery) return false;
    HANDLE hEvent = nullptr;
    DWORD cnt = 0;
    while (EvtNext(hQuery, 1, &hEvent, 1000, 0, &cnt) && cnt > 0) {
        total++;
        EvtClose(hEvent);
        hEvent = nullptr; cnt = 0;
        if (total > 1000000) break; // страховка
    }
    EvtClose(hQuery);
    return true;
}

void GetEccStatus(const RamInfo& info, EccStatus& out) {
    for (const auto& d : info.dimms)
        if (d.ecc) { out.hasEccCapable = true; break; }
    out.wheaQueryOk = ScanWheaEvents(out.wheaEvents);
}

// ---------------------------------------------------------------------------
//  Тест стабильности
// ---------------------------------------------------------------------------
enum Pat { PAT_ADDRESS, PAT_ZERO, PAT_FF, PAT_5555, PAT_AAAA, PAT_RANDOM, PAT_WALK1 };

static unsigned long long SplitMix64(unsigned long long x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static unsigned long long PatternWord(Pat p, int bit, unsigned long long idx) {
    switch (p) {
        case PAT_ADDRESS: return idx;
        case PAT_ZERO:    return 0ull;
        case PAT_FF:      return ~0ull;
        case PAT_5555:    return 0x5555555555555555ull;
        case PAT_AAAA:    return 0xAAAAAAAAAAAAAAAAull;
        case PAT_RANDOM:  return SplitMix64(idx);
        case PAT_WALK1:   return (1ull << bit);
    }
    return 0;
}

static std::wstring PatLabel(Pat p, int bit) {
    switch (p) {
        case PAT_ADDRESS: return L"адресный";
        case PAT_ZERO:    return L"нули 0x00";
        case PAT_FF:      return L"единицы 0xFF";
        case PAT_5555:    return L"0101 0x55";
        case PAT_AAAA:    return L"1010 0xAA";
        case PAT_RANDOM:  return L"случайный";
        case PAT_WALK1:   { wchar_t b[64]; swprintf(b, 64, L"шагающий бит %d", bit); return b; }
    }
    return L"?";
}

static std::wstring FmtGB(unsigned long long b) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.2f ГБ", (double)b / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

void RunRamStabilityTest(const RamTestConfig& cfg,
                         std::function<bool(const std::wstring&, double)> report,
                         volatile bool* cancel,
                         RamTestResult& out) {
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    SIZE_T cap = (SIZE_T)cfg.sizeBytes;
    BYTE* buf = (BYTE*)VirtualAlloc(nullptr, cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) {
        MEMORYSTATUSEX ms = { sizeof(ms) };
        GlobalMemoryStatusEx(&ms);
        unsigned long long maxTry = ms.ullAvailPhys * 3 / 4;
        cap = (SIZE_T)std::min<unsigned long long>(cap, maxTry);
        if (cap) buf = (BYTE*)VirtualAlloc(nullptr, cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!buf) {
        report(L"Не удалось выделить память для теста ОЗУ.", 0.0);
        return;
    }
    out.bytesTested = cap;
    out.ran = true;
    report(L"Выделено " + FmtGB(cap) + L" под тест. Тест стабильности…", 0.0);

    std::vector<std::pair<Pat, int>> pats = {
        { PAT_ADDRESS, 0 }, { PAT_ZERO, 0 }, { PAT_FF, 0 },
        { PAT_5555, 0 }, { PAT_AAAA, 0 }, { PAT_RANDOM, 0 }
    };
    if (cfg.deep)
        for (int b = 0; b < 32; ++b) pats.push_back({ PAT_WALK1, b });

    int passes = std::max(1, cfg.passes);
    unsigned long long totalSteps = (unsigned long long)passes * pats.size();
    unsigned long long step = 0;
    int passesDone = 0;

    for (int pass = 0; pass < passes; ++pass) {
        if (cancel && *cancel) { out.cancelled = true; break; }
        report(L"— Проход " + std::to_wstring(pass + 1) + L"/" + std::to_wstring(passes) + L" —",
               (double)step / totalSteps);
        for (const auto& pb : pats) {
            if (cancel && *cancel) { out.cancelled = true; break; }
            Pat p = pb.first; int bit = pb.second;

            for (unsigned long long i = 0; i + 8 <= cap; i += 8)
                *(unsigned long long*)(buf + i) = PatternWord(p, bit, i);

            unsigned long long errs = 0;
            for (unsigned long long i = 0; i + 8 <= cap; i += 8) {
                unsigned long long exp = PatternWord(p, bit, i);
                unsigned long long act = *(unsigned long long*)(buf + i);
                if (exp != act) {
                    errs++;
                    if (out.errors.size() < 2000)
                        out.errors.push_back({ i, exp, act });
                }
            }
            out.totalErrors += errs;

            std::wstring line = PatLabel(p, bit) + L": " +
                (errs ? (L"ОШИБКИ — " + std::to_wstring(errs)) : L"ОК");
            step++;
            if (!report(line, (double)step / totalSteps)) { out.cancelled = true; break; }
        }
        if (out.cancelled) break;
        passesDone++;
    }
    out.passes = (unsigned long long)passesDone;

    // кластеризация сбойных областей
    if (!out.errors.empty()) {
        std::sort(out.errors.begin(), out.errors.end(),
                  [](const RamError& a, const RamError& b) { return a.offset < b.offset; });
        unsigned long long gap = 1ull << 20; // 1 МБ
        for (size_t i = 0; i < out.errors.size(); ) {
            unsigned long long s = out.errors[i].offset, e = s;
            size_t j = i;
            while (j + 1 < out.errors.size() && out.errors[j + 1].offset - e <= gap)
                e = out.errors[++j].offset;
            out.badRegions.push_back({ s, e + 8 });
            i = j + 1;
        }
    }

    QueryPerformanceCounter(&t1);
    out.durationMs = (DWORD)((t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart);
    VirtualFree(buf, 0, MEM_RELEASE);
}