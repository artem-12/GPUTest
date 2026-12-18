// Тест системной памяти (ОЗУ): DDR4–DDR5, стабильность, ECC, сбойные области.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>
#include <functional>

struct DimmInfo {
    std::wstring slot;          // DeviceLocator (DIMM_A1 и т.п.)
    std::wstring manufacturer;
    std::wstring partNumber;
    unsigned long long capacityBytes = 0;
    unsigned smbiosType = 0;    // сырой SMBIOS-код типа памяти
    std::wstring typeName;      // "DDR4"/"DDR5"/...
    unsigned speedMHz = 0;      // ConfiguredClockSpeed или Speed
    unsigned totalWidth = 0;
    unsigned dataWidth = 0;
    bool ecc = false;           // TotalWidth > DataWidth
    bool manufacturerInferred = false; // производитель определён по парт-номеру (SMBIOS пуст)
};

struct RamInfo {
    unsigned long long totalBytes = 0;
    unsigned long long availBytes = 0;
    std::vector<DimmInfo> dimms;
    bool wmiOk = false;
    std::wstring diag;         // диагностика WMI (HRESULT шагов) — для отладки
};

struct EccStatus {
    bool hasEccCapable = false; // хотя бы один модуль с ECC-шиной
    bool wheaQueryOk = false;   // удалось прочитать журнал
    unsigned long long wheaEvents = 0; // аппаратные ошибки (WHEA), всего
};

struct RamError {
    unsigned long long offset;
    unsigned long long expected;
    unsigned long long actual;
};

struct RamTestResult {
    bool ran = false;
    bool cancelled = false;
    unsigned long long bytesTested = 0;
    unsigned long long passes = 0;
    unsigned long long totalErrors = 0;
    std::vector<RamError> errors;      // первые N ошибок
    std::vector<std::pair<unsigned long long, unsigned long long>> badRegions; // [start,end]
    DWORD durationMs = 0;
};

struct RamTestConfig {
    unsigned long long sizeBytes = 1ull << 30; // размер теста
    int passes = 2;                            // сколько кругов по паттернам
    bool deep = false;                         // walking bits (медленно)
};

void GetRamInfo(RamInfo& out);
void GetEccStatus(const RamInfo& info, EccStatus& out);

// report(line, progress 0..1) -> false если отменено
void RunRamStabilityTest(const RamTestConfig& cfg,
                         std::function<bool(const std::wstring&, double)> report,
                         volatile bool* cancel,
                         RamTestResult& out);