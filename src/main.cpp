// ============================================================================
//  GPUTest 1.5 — диагностика GPU и VRAM (NVIDIA, Pascal → Blackwell)
//  Windows x64, C++17, MSVC / MinGW-w64
//
//  Что умеет:
//   * определение поколения GPU (Pascal/Turing/Ampere/Ada/Hopper/Blackwell)
//   * стресс-тест GPU на выносливость + мониторинг температур/частот/ТРоттлинга
//   * оценка износа и оставшегося ресурса (эвристика по тепловой/электрической
//     истории, retired pages, ECC, просадкам частот)
//   * тест пропускной способности VRAM (запись/чтение)
//   * тест целостности VRAM многими паттернами, поиск сбойных адресов/областей
//   * отчёт в консоль + файл gpustest_report.txt + gpustest_samples.csv
//
//   Сборка (MSVC x64):
//     cl /EHsc /O2 /utf-8 src\main.cpp /Fe:gputest.exe ^
//        /link d3d11.lib dxgi.lib d3dcompiler.lib
// ============================================================================

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wbemcli.h>
#include <wbemidl.h>
#include <comutil.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <functional>
#include <atomic>
#include <thread>
#include <chrono>
#include <mutex>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <cctype>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

static const char* APP_NAME    = "GPUTest";
static const char* APP_VERSION = "1.5";

// ============================================================================
//  NVML — загружаем nvml.dll динамически (без CUDA SDK)
// ============================================================================
typedef void*       NvmlDevice;
typedef int         NvmlReturn;          // 0 == SUCCESS

struct NvmlMemory      { unsigned long long total, free, used; };
struct NvmlMemoryV2    { unsigned version; unsigned long long total, reserved, free, used; };
struct NvmlUtilization { unsigned int gpu, memory; };

// температуры
#define NVML_TEMPERATURE_GPU 0
// типы частот
#define NVML_CLOCK_GRAPHICS 0
#define NVML_CLOCK_SM       1
#define NVML_CLOCK_MEM      2
// ECC
#define NVML_MEMORY_ERROR_TYPE_CORRECTED   0
#define NVML_MEMORY_ERROR_TYPE_UNCORRECTED 1
// retired pages
#define NVML_PAGE_RETIREMENT_CAUSE_MULTIPLE_SINGLE_BIT 0
#define NVML_PAGE_RETIREMENT_CAUSE_DOUBLE_BIT          1

// биты причин троттлинга (nvmlClocksEventReasons / ThrottleReasons)
#define THROTTLE_GPU_IDLE            0x0000000000000001ULL
#define THROTTLE_APP_CLOCKS          0x0000000000000002ULL
#define THROTTLE_SW_POWER_CAP        0x0000000000000004ULL
#define THROTTLE_HW_SLOWDOWN         0x0000000000000008ULL
#define THROTTLE_SYNC_BOOST          0x0000000000000010ULL
#define THROTTLE_SW_THERMAL          0x0000000000000020ULL
#define THROTTLE_HW_THERMAL          0x0000000000000040ULL
#define THROTTLE_HW_POWER_BRAKE      0x0000000000000080ULL
#define THROTTLE_DISPLAY_CLOCKS      0x0000000000000100ULL
#define THROTTLE_BOARD_LIMIT         0x0000000000000200ULL
#define THROTTLE_RELIABILITY         0x0000000000000400ULL

// архитектуры NVML (nvmlDeviceGetArchitecture)
#define NVML_ARCH_PASCAL    4
#define NVML_ARCH_VOLTA     5
#define NVML_ARCH_TURING    6
#define NVML_ARCH_AMPERE    7
#define NVML_ARCH_ADA       8
#define NVML_ARCH_HOPPER    9
#define NVML_ARCH_BLACKWELL 10
#define NVML_ARCH_RUBIN     13

struct NvmlApi {
    HMODULE dll = nullptr;
    NvmlReturn (*init)(void)                       = nullptr;
    NvmlReturn (*shutdown)(void)                   = nullptr;
    NvmlReturn (*getCount)(unsigned int*)          = nullptr;
    NvmlReturn (*getHandleByIndex)(unsigned int, NvmlDevice*) = nullptr;
    NvmlReturn (*getName)(NvmlDevice, char*, unsigned)        = nullptr;
    NvmlReturn (*getComputeCap)(NvmlDevice, int*, int*)       = nullptr;
    NvmlReturn (*getArch)(NvmlDevice, unsigned*)              = nullptr; // может отсутствовать
    NvmlReturn (*getMemoryInfo)(NvmlDevice, NvmlMemory*)      = nullptr;
    NvmlReturn (*getMemoryInfoV2)(NvmlDevice, NvmlMemoryV2*)  = nullptr;
    NvmlReturn (*getTemperature)(NvmlDevice, int, unsigned*)  = nullptr;
    NvmlReturn (*getClockInfo)(NvmlDevice, int, unsigned*)    = nullptr;
    NvmlReturn (*getMaxClockInfo)(NvmlDevice, int, unsigned*) = nullptr;
    NvmlReturn (*getPowerUsage)(NvmlDevice, unsigned*)        = nullptr;
    NvmlReturn (*getPowerLimit)(NvmlDevice, unsigned*)        = nullptr;
    NvmlReturn (*getFanSpeed)(NvmlDevice, unsigned*)          = nullptr;
    NvmlReturn (*getThrottleReasons)(NvmlDevice, unsigned long long*) = nullptr;
    NvmlReturn (*getUtilization)(NvmlDevice, NvmlUtilization*) = nullptr;
    NvmlReturn (*getTotalEccErrors)(NvmlDevice, int, unsigned*) = nullptr;
    NvmlReturn (*getRetiredPages)(NvmlDevice, unsigned, unsigned*, unsigned long long*) = nullptr;
    NvmlReturn (*getDriverVersion)(char*, unsigned)           = nullptr; // nvmlSystemGetDriverVersion
    NvmlReturn (*getVbiosVersion)(NvmlDevice, char*, unsigned)  = nullptr;

    bool load() {
        dll = LoadLibraryA("nvml.dll");
        if (!dll) return false;
        auto get = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(dll, n)); };
        init            = (NvmlReturn (*)(void))get("nvmlInit_v2");
        if (!init) init = (NvmlReturn (*)(void))get("nvmlInit");
        shutdown        = (NvmlReturn (*)(void))get("nvmlShutdown");
        getCount        = (NvmlReturn (*)(unsigned*))get("nvmlDeviceGetCount_v2");
        if (!getCount)  getCount        = (NvmlReturn (*)(unsigned*))get("nvmlDeviceGetCount");
        getHandleByIndex= (NvmlReturn (*)(unsigned, NvmlDevice*))get("nvmlDeviceGetHandleByIndex_v2");
        if (!getHandleByIndex) getHandleByIndex = (NvmlReturn (*)(unsigned, NvmlDevice*))get("nvmlDeviceGetHandleByIndex");
        getName         = (NvmlReturn (*)(NvmlDevice, char*, unsigned))get("nvmlDeviceGetName");
        getComputeCap   = (NvmlReturn (*)(NvmlDevice, int*, int*))get("nvmlDeviceGetCudaComputeCapability");
        getArch         = (NvmlReturn (*)(NvmlDevice, unsigned*))get("nvmlDeviceGetArchitecture");
        getMemoryInfo   = (NvmlReturn (*)(NvmlDevice, NvmlMemory*))get("nvmlDeviceGetMemoryInfo");
        getMemoryInfoV2 = (NvmlReturn (*)(NvmlDevice, NvmlMemoryV2*))get("nvmlDeviceGetMemoryInfo_v2");
        getTemperature  = (NvmlReturn (*)(NvmlDevice, int, unsigned*))get("nvmlDeviceGetTemperature");
        getClockInfo    = (NvmlReturn (*)(NvmlDevice, int, unsigned*))get("nvmlDeviceGetClockInfo");
        getMaxClockInfo = (NvmlReturn (*)(NvmlDevice, int, unsigned*))get("nvmlDeviceGetMaxClockInfo");
        getPowerUsage   = (NvmlReturn (*)(NvmlDevice, unsigned*))get("nvmlDeviceGetPowerUsage");
        getPowerLimit   = (NvmlReturn (*)(NvmlDevice, unsigned*))get("nvmlDeviceGetPowerManagementLimit");
        getFanSpeed     = (NvmlReturn (*)(NvmlDevice, unsigned*))get("nvmlDeviceGetFanSpeed");
        getThrottleReasons = (NvmlReturn (*)(NvmlDevice, unsigned long long*))get("nvmlDeviceGetCurrentClocksThrottleReasons");
        getUtilization  = (NvmlReturn (*)(NvmlDevice, NvmlUtilization*))get("nvmlDeviceGetUtilizationRates");
        getTotalEccErrors = (NvmlReturn (*)(NvmlDevice, int, unsigned*))get("nvmlDeviceGetTotalEccErrors");
        getRetiredPages = (NvmlReturn (*)(NvmlDevice, unsigned, unsigned*, unsigned long long*))get("nvmlDeviceGetRetiredPages");
        getDriverVersion= (NvmlReturn (*)(char*, unsigned))get("nvmlSystemGetDriverVersion");
        getVbiosVersion = (NvmlReturn (*)(NvmlDevice, char*, unsigned))get("nvmlDeviceGetVbiosVersion");
        return init && getCount && getHandleByIndex && getName && getComputeCap;
    }
};

// ============================================================================
//  Цветной вывод + отчёт
// ============================================================================
static std::vector<std::string> g_report;
static bool g_reportToFile = true;
static std::mutex g_reportMtx;

static void SetColor(WORD attr) { SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), attr); }

static std::string W2S(const std::wstring& w){
  if (w.empty()) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
  return s;
}
static void P(const std::string& s, WORD attr = 7) {
    SetColor(attr);
    std::fputs(s.c_str(), stdout);
    SetColor(7);
    std::fputc('\n', stdout);
    if (g_reportToFile) {
        std::lock_guard<std::mutex> lk(g_reportMtx);
        g_report.push_back(s);
    }
}
static void Pp(const std::string& s, WORD attr = 7) { // без перевода строки в отчёт
    SetColor(attr);
    std::fputs(s.c_str(), stdout);
    SetColor(7);
}

// ---------------------------------------------------------------------------
//  Подробный лог в папке программы: gputest.log
//  Пишут и движок, и GUI-оболочка (оба в свой каталог exe).
// ---------------------------------------------------------------------------
static std::string ExeDir() {
    // GUI-оболочка передаёт свою папку через GPUTEST_LOG_DIR, чтобы лог движка
    // писался в тот же gputest.log, а не в %TEMP%\GPUTest (распакованный движок).
    const char* env = getenv("GPUTEST_LOG_DIR");
    if (env && *env) return std::string(env);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string p(path);
    size_t sl = p.find_last_of("\\/");
    return (sl == std::string::npos) ? std::string(".") : p.substr(0, sl);
}
static std::string g_logPath;
static std::mutex  g_logFileMtx;
static void LogFile(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_logFileMtx);
    if (g_logPath.empty()) g_logPath = ExeDir() + "\\gputest.log";
    SYSTEMTIME st; GetLocalTime(&st);
    char ts[32];
    snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    FILE* f = fopen(g_logPath.c_str(), "ab");
    if (f) { fprintf(f, "[%s] %s\n", ts, line.c_str()); fclose(f); }
}
static void Header(const std::string& title) {
    std::string line(title.size() + 4, '=');
    P("", 0);
    P(" " + title + " ", 0xF);
    P(line, 0x8);
}
static void Section(const std::string& title) {
    P("", 0);
    P("[ " + title + " ]", 0x0E);
    P(std::string(title.size() + 4, '-'), 0x8);
}
static std::string Fmt(double v, int prec = 1) {
    std::ostringstream os; os << std::fixed << std::setprecision(prec) << v; return os.str();
}
static std::string FmtU(unsigned long long v) {
    std::ostringstream os; os << v; return os.str();
}

// ============================================================================
//  Информация о поколениях
// ============================================================================
static const char* ArchFromNvml(unsigned arch) {
    switch (arch) {
        case NVML_ARCH_PASCAL:    return "Pascal (GTX 10xx)";
        case NVML_ARCH_VOLTA:     return "Volta";
        case NVML_ARCH_TURING:    return "Turing (GTX 16xx / RTX 20xx)";
        case NVML_ARCH_AMPERE:    return "Ampere (RTX 30xx)";
        case NVML_ARCH_ADA:       return "Ada Lovelace (RTX 40xx)";
        case NVML_ARCH_HOPPER:    return "Hopper";
        case NVML_ARCH_BLACKWELL: return "Blackwell (RTX 50xx / B100+)";
        case NVML_ARCH_RUBIN:     return "Rubin (next-gen)";
        default:                  return nullptr;
    }
}
static const char* ArchFromComputeCap(int major, int minor) {
    if (major == 6)  return "Pascal (GTX 10xx)";
    if (major == 7 && minor == 0) return "Volta";
    if (major == 7 && minor == 2) return "Volta";
    if (major == 7 && minor == 5) return "Turing (GTX 16xx / RTX 20xx)";
    if (major == 8 && (minor == 0 || minor == 2 || minor == 4 || minor == 6 || minor == 7)) return "Ampere (RTX 30xx)";
    if (major == 8 && minor == 9) return "Ada Lovelace (RTX 40xx)";
    if (major == 9)  return "Hopper";
    if (major == 10) return "Blackwell (дата-центр)";
    if (major == 12) return "Blackwell (RTX 50xx)";
    if (major >= 13) return "Следующее поколение";
    return nullptr;
}

// ============================================================================
//  HLSL-шейдеры
// ============================================================================
static const char* HLSL_SOURCE = R"HL(
// Параметры передаются через SRV-текстуру 2x1 (pattern, mode, width, height |
// loopCount, x0, x1, y1) — обходной путь для сред, где constant buffer недоступен.
Texture2D<uint4> PTex : register(t0);

void GetParams(out uint pattern, out uint mode, out uint width, out uint height,
               out uint loopCount, out uint x0, out uint y0, out uint x1, out uint y1)
{
    uint4 a = PTex.Load(int3(0, 0, 0));
    uint4 b = PTex.Load(int3(1, 0, 0));
    uint4 c = PTex.Load(int3(0, 1, 0));
    pattern   = a.x; mode    = a.y; width  = a.z; height = a.w;
    loopCount = b.x; x0      = b.y; y0     = b.z; x1     = b.w;
    y1        = c.x;
}

uint4 ExpectedValue(uint2 p, uint pattern, uint mode)
{
    if (mode == 0u)
        return uint4(pattern, pattern, pattern, pattern);
    if (mode == 1u)
    {
        uint h = p.x * 2654435761u + p.y * 2246822519u;
        h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
        return uint4(h, h ^ 0x9E3779B9u, h + p.x, h ^ (p.y * 340573321u));
    }
    uint sel = ((p.x + p.y) & 1u) ? 0xAAAAAAAAu : 0x55555555u;
    return uint4(pattern ^ sel, pattern ^ sel, pattern ^ sel, pattern ^ sel);
}

RWTexture2D<uint4> Data    : register(u0);
RWTexture2D<uint>  Map     : register(u1);
RWTexture2D<uint4> Scratch : register(u2);

// ---------- запись (заполнение паттерном) ----------
[numthreads(8,8,1)]
void FillCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    if (dtid.x >= width || dtid.y >= height) return;
    Data[dtid.xy] = ExpectedValue(dtid.xy, pattern, mode);
}

// ---------- чтение (пропускная способность) ----------
[numthreads(8,8,1)]
void ReadCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    if (dtid.x >= width || dtid.y >= height) return;
    uint4 v = Data[dtid.xy];
    Scratch[uint2(dtid.x & 31u, dtid.y & 31u)] = v;
}

// ---------- проверка целостности (отметка сбойных пикселей; регион x0..x1, y0..y1) ----------
[numthreads(8,8,1)]
void VerifyCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    if (dtid.x >= x0 && dtid.x < x1 && dtid.y >= y0 && dtid.y < y1)
    {
        uint4 v = Data[dtid.xy];
        uint4 e = ExpectedValue(dtid.xy, pattern, mode);
        if (any(v != e))
            Map[dtid.xy] = 1u;
    }
}

// ---------- зонд: есть ли ошибки в регионе? ----------
// Сигнал — длительность работы GPU: один поток сканирует карту ошибок,
// и если находки есть, выполняется длинная задержка (её видит временной замер).
// Применяется, когда чтение GPU-памяти на CPU недоступно (staging запрещён средой).
[numthreads(1,1,1)]
void ProbeCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    bool found = false;
    for (uint y = y0; y < y1 && !found; ++y)
        for (uint x = x0; x < x1; ++x)
            if (Map[uint2(x, y)] != 0u) { found = true; break; }
    if (found)
    {
        float acc = 1.0f;
        for (uint i = 0u; i < 400000000u; ++i)
            acc = acc * 0.9999999f + 1e-12f;
        if (acc < -1.0f)
            Map[uint2(0u, 0u)] = 3u; // защита от оптимизации
    }
}

// ---------- сброс карты ошибок ----------
[numthreads(8,8,1)]
void ClearMapCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    if (dtid.x >= width || dtid.y >= height) return;
    Map[dtid.xy] = 0u;
}

// ---------- вычислительная нагрузка (стресс / износ) ----------
[numthreads(256,1,1)]
void StressCS(uint3 dtid : SV_DispatchThreadID)
{
    uint pattern, mode, width, height, loopCount, x0, y0, x1, y1;
    GetParams(pattern, mode, width, height, loopCount, x0, y0, x1, y1);
    float a = dtid.x * 0.0001f + 1.0f;
    float b = 1.0000001f;
    float c = 0.9999999f;
    uint  h = dtid.x * 2654435761u + 12345u;

    for (uint i = 0u; i < loopCount; ++i)
    {
        // FP-блок: FMA-цепочка
        a = a * b + c;
        b = b * c - a * 1e-9f;
        c = a * 1e-9f + 0.5f;
        a = abs(a) + 1e-6f;
        // INT-блок: хэш-смешивание
        h ^= h << 13; h ^= h >> 17; h ^= h << 5; h += i * 340573321u;
    }
    Scratch[uint2(dtid.x & 31u, dtid.y & 31u)] =
        uint4((uint)(a * 1e3f), h, (uint)b, h ^ (uint)c);
}
)HL";

// ============================================================================
//  Вспомогательные структуры
// ============================================================================
struct GpuInfo {
    std::string name, driver, vbios, arch;
    int ccMajor = 0, ccMinor = 0;
    unsigned long long memTotal = 0;
    unsigned powerLimitW = 0;
    unsigned long long throttleMask = 0;
};

struct Sample {
    double t;
    double tempC;
    unsigned smClock, memClock;
    double powerW;
    unsigned utilGpu, utilMem;
    unsigned long long throttle;
};

struct StressStats {
    double avgTemp = 0, maxTemp = 0;
    unsigned minSmClock = ~0u, maxSmClockSeen = 0;
    double avgSmClock = 0, avgPower = 0, maxPower = 0;
    double utilAvg = 0;
    double thermalThrottleFrac = 0, powerThrottleFrac = 0;
    double thermalDegHours = 0;   // градусо-часы выше 75C
    double minutesAbove85 = 0;
    int samples = 0;
};

struct VramError {
    unsigned bufferIdx;
    unsigned long long globalByteOffset; // приближённый офсет в VRAM
    unsigned wordOffset;
    unsigned rw = 0, rh = 0; // размер сбойной области в пикселях (0 = одиночный пиксель)
    int cycle;
    int mode;
    unsigned pattern;
};

// ============================================================================
//  Эталонная база: заводские спецификации моделей (reference-значения).
//  Сравнение измеренных показателей с эталоном — косвенный индикатор состояния;
//  прямых счётчиков износа кремния у потребительских GPU не существует.
// ============================================================================
struct RefSpec {
    const char* model;    // подстрока для сопоставления с именем GPU
    unsigned boostMHz;    // частота boost (заводская)
    double bwGBs;         // пропускная способность памяти, GB/s (теор.)
    unsigned tdpW;        // TDP, Вт
};

// Заводские reference-спецификации (TechPowerUp GPU Database / NVIDIA).
// Сравнение измеренных показателей с эталоном — косвенный индикатор состояния.
static const RefSpec kRefSpecs[] = {
    // --- Pascal (GTX 10xx) ---
    { "GTX 1050",        1455, 112.1,  75 },
    { "GTX 1050 Ti",     1392, 112.1,  75 },
    { "GTX 1060",        1709, 192.2, 120 },  // 3GB/6GB: одна шина
    { "GTX 1070",        1683, 256.3, 150 },
    { "GTX 1070 Ti",     1683, 256.3, 180 },
    { "GTX 1080",        1733, 320.3, 180 },
    { "GTX 1080 Ti",     1582, 484.4, 250 },
    { "TITAN Xp",        1582, 547.6, 250 },
    // --- Turing (GTX 16xx / RTX 20xx) ---
    { "GTX 1650",        1665, 128.1,  75 },
    { "GTX 1650 Super",  1725, 192.0, 100 },
    { "GTX 1660",        1785, 192.1, 120 },
    { "GTX 1660 Super",  1785, 336.0, 125 },
    { "GTX 1660 Ti",     1770, 288.0, 120 },
    { "RTX 2060",        1680, 336.0, 160 },
    { "RTX 2060 Super",  1650, 448.0, 175 },
    { "RTX 2070",        1620, 448.0, 175 },
    { "RTX 2070 Super",  1770, 448.0, 215 },
    { "RTX 2080",        1710, 448.0, 215 },
    { "RTX 2080 Super",  1815, 495.9, 250 },
    { "RTX 2080 Ti",     1545, 616.0, 250 },
    // --- Ampere (RTX 30xx / A100) ---
    { "RTX 3050",        1777, 224.0, 130 },
    { "RTX 3060",        1777, 360.0, 170 },
    { "RTX 3060 Ti",     1665, 448.0, 200 },
    { "RTX 3070",        1725, 448.0, 220 },
    { "RTX 3070 Ti",     1770, 608.3, 290 },
    { "RTX 3080",        1710, 760.3, 320 },
    { "RTX 3080 Ti",     1665, 912.4, 350 },
    { "RTX 3090",        1695, 936.2, 350 },
    { "RTX 3090 Ti",     1860, 1008.0, 450 },
    { "A100",            1410, 1555.0, 400 }, // SXM4 40GB; у 80GB-версии ~2039 GB/s
    // --- Ada Lovelace (RTX 40xx) ---
    { "RTX 4060",        2460, 272.0, 115 },
    { "RTX 4060 Ti",     2535, 288.0, 160 },
    { "RTX 4070",        2475, 504.2, 200 },
    { "RTX 4070 Super",  2475, 504.2, 220 },
    { "RTX 4070 Ti",     2610, 504.2, 285 },
    { "RTX 4070 Ti Super", 2610, 672.3, 285 },
    { "RTX 4080",        2505, 716.8, 320 },
    { "RTX 4080 Super",  2550, 736.3, 320 },
    { "RTX 4090",        2520, 1008.0, 450 },
    // --- Hopper ---
    { "H100",            1980, 3360.0, 700 },
    // --- Blackwell (RTX 50xx) ---
    { "RTX 5060",        2497, 448.0, 145 },
    { "RTX 5060 Ti",     2572, 448.0, 180 },
    { "RTX 5070",        2512, 672.0, 250 },
    { "RTX 5070 Ti",     2452, 896.0, 300 },
    { "RTX 5080",        2617, 960.0, 360 },
    { "RTX 5090",        2407, 1792.0, 575 },
};

// Подстрока-поиск имени модели; при пересечениях побеждает самое длинное
// совпадение (чтобы "RTX 5060 Ti" не путалось с "RTX 5060").
static const RefSpec* FindRefSpec(const std::string& gpuName) {
    std::string up;
    for (char c : gpuName) up += (char)toupper((unsigned char)c);
    const RefSpec* best = nullptr;
    size_t bestLen = 0;
    for (const auto& r : kRefSpecs) {
        std::string m;
        for (const char* c = r.model; *c; ++c) m += (char)toupper((unsigned char)*c);
        if (up.find(m) != std::string::npos && m.size() > bestLen) {
            best = &r; bestLen = m.size();
        }
    }
    return best;
}

static std::vector<Sample> g_samples; // образцы мониторинга для CSV

static double NowSec() {
    using namespace std::chrono;
    static auto t0 = steady_clock::now();
    return duration<double>(steady_clock::now() - t0).count();
}

// ============================================================================
//  DXGI: поиск адаптера NVIDIA
// ============================================================================
static bool FindNvidiaAdapter(int nvmlIndex, IDXGIAdapter** outAdapter) {
    *outAdapter = nullptr;
    IDXGIFactory* factory = nullptr;
    if (FAILED(CreateDXGIFactory(__uuidof(IDXGIFactory), (void**)&factory))) {
        LogFile("DXGI: CreateDXGIFactory не удалась | возможные причины: сессия без доступа к GPU (RDP/служба), очень старый драйвер");
        return false;
    }

    std::vector<IDXGIAdapter*> nvidiaAdapters;
    std::string enumSummary;
    int total = 0;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter* a = nullptr;
        if (FAILED(factory->EnumAdapters(i, &a))) break;
        DXGI_ADAPTER_DESC desc;
        total++;
        if (SUCCEEDED(a->GetDesc(&desc))) {
            char buf[160];
            snprintf(buf, sizeof(buf), "%d: vid=0x%04X desc=%S", i, desc.VendorId, desc.Description);
            enumSummary += enumSummary.empty() ? buf : (std::string("; ") + buf);
            std::wstring wdesc = desc.Description;
            bool byName = wdesc.find(L"NVIDIA") != std::wstring::npos ||
                          wdesc.find(L"GeForce") != std::wstring::npos ||
                          wdesc.find(L"Quadro") != std::wstring::npos ||
                          wdesc.find(L"RTX") != std::wstring::npos ||
                          wdesc.find(L"GTX") != std::wstring::npos;
            if (desc.VendorId == 0x10DE || byName)
                nvidiaAdapters.push_back(a);
            else
                a->Release();
        } else {
            a->Release();
        }
    }
    factory->Release();
    LogFile("DXGI: всего адаптеров: " + std::to_string(total) +
            (enumSummary.empty() ? std::string(" (ни один не перечислен)") : (": " + enumSummary)));

    if (nvidiaAdapters.empty()) return false;
    UINT idx = (UINT)std::min<size_t>((size_t)nvmlIndex, nvidiaAdapters.size() - 1);
    *outAdapter = nvidiaAdapters[idx];
    // остальные освобождаем (idx-й оставаем вызывающему)
    for (size_t i = 0; i < nvidiaAdapters.size(); ++i)
        if (i != idx) nvidiaAdapters[i]->Release();
    return true;
}

// ============================================================================
//  NVML-обёртки
// ============================================================================
static std::string ThrottleDecode(unsigned long long mask) {
    if (!mask) return "нет";
    std::vector<std::string> parts;
    auto add = [&](unsigned long long bit, const char* name) {
        if (mask & bit) parts.push_back(name);
    };
    add(THROTTLE_GPU_IDLE,        "idle");
    add(THROTTLE_APP_CLOCKS,      "clocks приложения");
    add(THROTTLE_SW_POWER_CAP,    "SW power cap");
    add(THROTTLE_HW_SLOWDOWN,     "HW slowdown");
    add(THROTTLE_SYNC_BOOST,      "sync boost");
    add(THROTTLE_SW_THERMAL,      "SW thermal");
    add(THROTTLE_HW_THERMAL,      "HW thermal");
    add(THROTTLE_HW_POWER_BRAKE,  "HW power brake");
    add(THROTTLE_DISPLAY_CLOCKS,  "display clocks");
    add(THROTTLE_BOARD_LIMIT,     "board limit");
    add(THROTTLE_RELIABILITY,     "reliability");
    if (parts.empty()) {
        char buf[32]; snprintf(buf, sizeof(buf), "бит 0x%llX", mask);
        parts.push_back(buf);
    }
    std::string s;
    for (size_t i = 0; i < parts.size(); ++i) { if (i) s += ", "; s += parts[i]; }
    return s;
}

// ============================================================================
//  D3D11-хелперы
// ============================================================================
struct Params {
    unsigned pattern, mode, width, height, loopCount;
    unsigned x0, y0, x1, y1;
    unsigned pad0, pad1; // 12 uint = 48 байт (кратно 16)
};

static bool CompileShader(ID3D11Device* dev, const char* entry, ID3D11ComputeShader** out) {
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(HLSL_SOURCE, strlen(HLSL_SOURCE), nullptr, nullptr, nullptr,
                            entry, "cs_5_0", 0, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) { Pp((const char*)err->GetBufferPointer(), 0x0C); err->Release(); }
        return false;
    }
    hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr);
}

// Параметры передаются через SRV-текстуру 2x2 (обходной путь для сред,
// где constant buffer / dynamic-ресурсы недоступны).
struct ParamTex {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
};

static void SetParams(ID3D11Device* dev, ID3D11DeviceContext* ctx, ParamTex& pt, const Params& p) {
    if (pt.tex) { pt.tex->Release(); pt.tex = nullptr; }
    if (pt.srv) { pt.srv->Release(); pt.srv = nullptr; }
    // 2x2 RGBA32UINT: ряд0 = (pattern,mode,width,height | loopCount,x0,y0,x1),
    // ряд1 = (y1,0,0,0 | 0,0,0,0)
    unsigned full[16] = { 0 };
    full[0] = p.pattern;  full[1] = p.mode; full[2] = p.width;  full[3] = p.height;
    full[4] = p.loopCount; full[5] = p.x0;  full[6] = p.y0;     full[7] = p.x1;
    full[8] = p.y1;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 2; td.Height = 2; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = full;
    sd.SysMemPitch = 32; // 8 uint на ряд
    if (SUCCEEDED(dev->CreateTexture2D(&td, &sd, &pt.tex)))
        dev->CreateShaderResourceView(pt.tex, nullptr, &pt.srv);
    if (pt.srv) ctx->CSSetShaderResources(0, 1, &pt.srv);
}

static void BindUAVs(ID3D11DeviceContext* ctx, ID3D11UnorderedAccessView** views, int count) {
    ID3D11UnorderedAccessView* nulls[8] = {};
    for (int i = 0; i < count; ++i)
        ctx->CSSetUnorderedAccessViews(i, 1, &views[i], nullptr);
    for (int i = count; i < 8; ++i)
        ctx->CSSetUnorderedAccessViews(i, 1, &nulls[i], nullptr);
}

// Замер времени GPU (timestamp queries)
// Замер времени GPU: сначала timestamp-запросы (точно), если они не работают
// (виртуализация/ограниченная среда) — fallback на системные часы с ожиданием
// завершения GPU через event-запрос.
static double MeasureGpuMs(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                           const std::function<void()>& work) {
    ID3D11Query* qDisj = nullptr; ID3D11Query* q0 = nullptr; ID3D11Query* q1 = nullptr;
    D3D11_QUERY_DESC dDisj = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    D3D11_QUERY_DESC dTs   = { D3D11_QUERY_TIMESTAMP, 0 };
    bool haveTs = SUCCEEDED(dev->CreateQuery(&dDisj, &qDisj)) &&
                  SUCCEEDED(dev->CreateQuery(&dTs, &q0)) &&
                  SUCCEEDED(dev->CreateQuery(&dTs, &q1));

    LARGE_INTEGER freq, wall0, wall1;
    QueryPerformanceFrequency(&freq);

    if (haveTs) ctx->End(qDisj);
    QueryPerformanceCounter(&wall0);
    work();
    if (haveTs) { ctx->End(q0); ctx->End(q1); }

    // Event-запрос для ожидания завершения GPU (для wall-clock и синхронизации)
    ID3D11Query* qDone = nullptr;
    D3D11_QUERY_DESC dEv = { D3D11_QUERY_EVENT, 0 };
    bool haveDone = SUCCEEDED(dev->CreateQuery(&dEv, &qDone));
    if (haveDone) ctx->End(qDone);
    else ctx->Flush();

    ULONGLONG deadline = GetTickCount64() + 10000; // таймаут 10 с
    if (haveDone) {
        while (ctx->GetData(qDone, nullptr, 0, 0) != S_OK) {
            if (GetTickCount64() > deadline) break;
            Sleep(1);
        }
    }
    QueryPerformanceCounter(&wall1);
    double wallMs = (double)(wall1.QuadPart - wall0.QuadPart) * 1000.0 / (double)freq.QuadPart;

    double tsMs = -1;
    if (haveTs) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT di;
        HRESULT hr = ctx->GetData(qDisj, &di, sizeof(di), 0);
        unsigned long long t0 = 0, t1 = 0;
        if (SUCCEEDED(hr) && !di.Disjoint && di.Frequency > 0) {
            ctx->GetData(q0, &t0, sizeof(t0), 0);
            ctx->GetData(q1, &t1, sizeof(t1), 0);
            if (t1 > t0) tsMs = (double)(t1 - t0) * 1000.0 / (double)di.Frequency;
        }
    }
    if (qDisj) qDisj->Release();
    if (q0) q0->Release();
    if (q1) q1->Release();
    if (qDone) qDone->Release();

    if (tsMs > 0) return tsMs;
    return wallMs;
}

// ============================================================================
//  Мониторинг (отдельный поток)
// ============================================================================
struct Monitor {
    NvmlApi* api; NvmlDevice dev;
    std::atomic<bool> running{false};
    std::thread thr;
    std::mutex mtx;
    std::vector<Sample> samples;
    bool verbose = true;

    void start(bool verbose_) {
        verbose = verbose_;
        running = true;
        samples.clear();
        thr = std::thread([this] { loop(); });
    }
    void stop() {
        running = false;
        if (thr.joinable()) thr.join();
    }
    void loop() {
        double t0 = NowSec();
        int tick = 0;
        while (running) {
            Sample s;
            s.t = NowSec() - t0;
            unsigned temp = 0, smc = 0, memc = 0, pw = 0;
            unsigned long long reasons = 0;
            NvmlUtilization util = {};
            api->getTemperature(dev, NVML_TEMPERATURE_GPU, &temp);
            api->getClockInfo(dev, NVML_CLOCK_SM, &smc);
            api->getClockInfo(dev, NVML_CLOCK_MEM, &memc);
            api->getPowerUsage(dev, &pw);
            api->getThrottleReasons(dev, &reasons);
            api->getUtilization(dev, &util);
            s.tempC = (double)temp;
            s.smClock = smc; s.memClock = memc;
            s.powerW = pw / 1000.0;
            s.utilGpu = util.gpu; s.utilMem = util.memory;
            s.throttle = reasons;
            {
                std::lock_guard<std::mutex> lk(mtx);
                samples.push_back(s);
            }
            if (verbose && (++tick % 4 == 0)) {
                char buf[160];
                snprintf(buf, sizeof(buf), "  t=%5.1fs  T=%3u C  SM=%4u MHz  MEM=%4u MHz  P=%5.1f W  util=%3u%%  %s",
                         s.t, temp, smc, memc, s.powerW, util.gpu,
                         ThrottleDecode(reasons).c_str());
                P(buf, 0x8);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
};

// ============================================================================
//  Pro: HTML-отчёт с графиками + CSV
// ============================================================================
static std::string HtmlEsc(const std::string& s) {
    std::string o; o.reserve(s.size());
    for (char c : s) {
        if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '&') o += "&amp;";
        else o += c;
    }
    return o;
}

static std::string MakeChart(const std::vector<double>& xs, const std::vector<double>& ys,
                             const std::string& color, const std::string& title) {
    const int W = 620, H = 170, L = 42, B = 22, T = 16, R = 10;
    if (xs.empty()) return "";
    double xmin = xs[0], xmax = xs[0], ymin = ys[0], ymax = ys[0];
    for (size_t i = 0; i < xs.size(); ++i) {
        if (xs[i] < xmin) xmin = xs[i];
        if (xs[i] > xmax) xmax = xs[i];
        if (ys[i] < ymin) ymin = ys[i];
        if (ys[i] > ymax) ymax = ys[i];
    }
    if (xmax <= xmin) xmax = xmin + 1;
    if (ymax <= ymin) ymax = ymin + 1;
    std::string pts;
    for (size_t i = 0; i < xs.size(); ++i) {
        double px = L + (xs[i] - xmin) / (xmax - xmin) * (W - L - R);
        double py = (H - B) - (ys[i] - ymin) / (ymax - ymin) * (H - B - T);
        pts += std::to_string((int)px) + "," + std::to_string((int)py) + " ";
    }
    std::string svg = "<svg width='" + std::to_string(W) + "' height='" + std::to_string(H) + "'>";
    svg += "<rect x='0' y='0' width='" + std::to_string(W) + "' height='" + std::to_string(H) + "' fill='#101418'/>";
    svg += "<polyline points='" + pts + "' fill='none' stroke='" + color + "' stroke-width='1.6'/>";
    svg += "<text x='" + std::to_string(L) + "' y='12' fill='#9aa4b2' font-size='11' font-family='sans-serif'>" + HtmlEsc(title) + "</text>";
    svg += "</svg>";
    return svg;
}

static std::string BuildReportHtml(const std::string& gpuName, const std::string& scoreStr, const std::string& gradeStr) {
    std::vector<double> xs, temp, power, util;
    for (const auto& s : g_samples) { xs.push_back(s.t); temp.push_back(s.tempC); power.push_back(s.powerW); util.push_back((double)s.utilGpu); }
    std::string h = "<!doctype html><html><head><meta charset='utf-8'><title>GPUTest report</title></head>";
    h += "<body style='background:#0b0e12;color:#dfe3e8;font-family:sans-serif;margin:24px'>";
    h += "<h1>GPUTest — отчёт</h1>";
    h += "<p>GPU: " + HtmlEsc(gpuName) + " &nbsp; Оценка: <b>" + HtmlEsc(scoreStr) + "</b> (" + HtmlEsc(gradeStr) + ")</p>";
    h += MakeChart(xs, temp, "#ff6b6b", "Температура, C");
    h += "<br>";
    h += MakeChart(xs, power, "#ffd166", "Мощность, W");
    h += "<br>";
    h += MakeChart(xs, util, "#4dabf7", "Загрузка GPU, %");
    h += "<h2>Полный отчёт</h2><pre style='white-space:pre-wrap;color:#c6ccd4'>";
    for (auto& line : g_report) h += HtmlEsc(line) + "\n";
    h += "</pre></body></html>";
    return h;
}

static void WriteSamplesCsv() {
    if (g_samples.empty()) return;
    std::string csvPath = ExeDir() + "\\gpustest_samples.csv";
    std::ofstream f(csvPath);
    if (!f.good()) return;
    f << "t_sec,temp_c,sm_clock_mhz,mem_clock_mhz,power_w,util_gpu_pct,throttle_hex\n";
    f.precision(2); f << std::fixed;
    for (const Sample& s : g_samples)
        f << s.t << "," << s.tempC << "," << s.smClock << "," << s.memClock << ","
          << s.powerW << "," << s.utilGpu << ",0x" << std::hex << s.throttle << std::dec << "\n";
    P("Образцы мониторинга: gpustest_samples.csv", 0x0A);
}

static std::string HtmlReportPath() {
    SYSTEMTIME stNow; GetLocalTime(&stNow);
    char fname[260];
    snprintf(fname, sizeof(fname), "%s\\gpustest_report_%04d%02d%02d_%02d%02d%02d.html",
             ExeDir().c_str(), stNow.wYear, stNow.wMonth, stNow.wDay, stNow.wHour, stNow.wMinute, stNow.wSecond);
    return std::string(fname);
}

// ============================================================================
//  main
// ============================================================================
int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    // небуферизованный stdout: живой лог, когда вывод перенаправлен (GUI-оболочка)
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- аргументы ----
    int stressSec = 45;
    int vramPasses = 2;      // Each pass = 3 pattern modes
    bool doStress = true, doVram = true, listOnly = false;
    bool proHtml = false, proMonitor = false;
    int monitorSec = 60;
    int gpuIndex = 0;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
        if (a == "/quick")            { stressSec = 10; vramPasses = 1; }
        else if (a == "/no-stress")   doStress = false;
        else if (a == "/no-vram")     doVram = false;
        else if (a == "/list")        listOnly = true;
        else if (a.rfind("/d:", 0) == 0)  stressSec = std::max(1, atoi(a.c_str() + 3));
        else if (a.rfind("/p:", 0) == 0)  vramPasses = std::max(1, atoi(a.c_str() + 3));
        else if (a.rfind("/gpu:", 0) == 0) gpuIndex = std::max(0, atoi(a.c_str() + 5));
        else if (a == "/html") proHtml = true;
        else if (a == "/monitor") proMonitor = true;
        else if (a.rfind("/monitor:", 0) == 0) { proMonitor = true; monitorSec = std::max(5, atoi(a.c_str() + 8)); }
        else if (a == "/? " || a == "/?" || a == "/help") {
            P("GPUTest " + std::string(APP_VERSION) + " — тест GPU и VRAM (NVIDIA Pascal-Blackwell)", 0x0E);
            P("  /d:<сек>    длительность стресс-теста GPU (по умолчанию 45)");
            P("  /p:<N>      циклов теста VRAM, каждый цикл = 3 паттерна (по умолчанию 2)");
            P("  /gpu:<N>    номер GPU (по умолчанию 0)");
            P("  /quick      короткая проверка (~10 с стресс, 1 цикл VRAM)");
            P("  /no-stress  пропустить стресс-тест GPU");
            P("  /no-vram    пропустить тест VRAM");
            P("  /list       только показать информацию о GPU и выйти");
            P("  /html       Pro: HTML-отчёт с графиками температуры/мощности/загрузки");
            P("  /monitor    Pro: мониторинг NVML (60 с по умолчанию)");
            P("  /monitor:<сек>  длительность мониторинга");
            return 0;
        }
    }

    {
        std::string argsStr;
        for (int i = 1; i < argc; ++i) { argsStr += argv[i]; argsStr += " "; }
        LogFile("START: version=" + std::string(APP_VERSION) + " argv=[" + argsStr + "]");
    }

    P("==================================================================", 0x0F);
    P("  GPUTest " + std::string(APP_VERSION) + " — диагностика GPU и VRAM", 0x0F);
    P("  NVIDIA Pascal -> Blackwell | GPU-стресс, VRAM: пропускная способность,", 0x0F);
    P("  износ, оставшийся ресурс, сбойные области памяти", 0x0F);
    P("==================================================================", 0x0F);

    // ---- NVML ----
    NvmlApi nvml;
    if (!nvml.load()) {
        P("ОШИБКА: не удалось загрузить nvml.dll (нужен драйвер NVIDIA).", 0x0C);
        LogFile("STOP code=1: nvml.dll не загрузился | возможные причины: драйвер NVIDIA не установлен или повреждён; в системе нет nvml.dll");
        return 1;
    }
    if (nvml.init() != 0) {
        P("ОШИБКА: nvmlInit не выполнен (драйвер NVIDIA не отвечает).", 0x0C);
        LogFile("STOP code=1: nvmlInit не выполнен | возможные причины: служба NVIDIA Display Driver не запущена; драйвер завис");
        return 1;
    }

    unsigned devCount = 0;
    if (nvml.getCount(&devCount) != 0 || devCount == 0) {
        P("ОШИБКА: GPU NVIDIA не обнаружены.", 0x0C);
        LogFile("STOP code=1: GPU NVIDIA не обнаружены | возможные причины: GPU NVIDIA отсутствует; отключён в диспетчере устройств; драйвер без поддержки NVML");
        nvml.shutdown();
        return 1;
    }
    if (gpuIndex >= (int)devCount) gpuIndex = (int)devCount - 1;

    NvmlDevice dev = nullptr;
    if (nvml.getHandleByIndex((unsigned)gpuIndex, &dev) != 0) {
        P("ОШИБКА: не удалось получить доступ к GPU #" + FmtU(gpuIndex), 0x0C);
        LogFile("STOP code=1: нет доступа к GPU #" + FmtU(gpuIndex) + " | возможные причины: GPU занят другим приложением; права доступа");
        nvml.shutdown();
        return 1;
    }

    // ---- соберём инфо ----
    GpuInfo info;
    char nameBuf[128] = {}; nvml.getName(dev, nameBuf, sizeof(nameBuf)); info.name = nameBuf;
    char drvBuf[96] = {}; if (nvml.getDriverVersion) nvml.getDriverVersion(drvBuf, sizeof(drvBuf)); info.driver = drvBuf;
    char vbiosBuf[96] = {}; if (nvml.getVbiosVersion) nvml.getVbiosVersion(dev, vbiosBuf, sizeof(vbiosBuf)); info.vbios = vbiosBuf;

    int ccMaj = 0, ccMin = 0;
    nvml.getComputeCap(dev, &ccMaj, &ccMin);
    info.ccMajor = ccMaj; info.ccMinor = ccMin;

    if (nvml.getArch) {
        unsigned arch = 0;
        if (nvml.getArch(dev, &arch) == 0) info.arch = ArchFromNvml(arch);
    }
    if (info.arch.empty()) info.arch = ArchFromComputeCap(ccMaj, ccMin);
    if (!info.arch.empty()) info.arch += "  (compute capability ";
    if (!info.arch.empty()) { info.arch += FmtU((unsigned)ccMaj) + "." + FmtU((unsigned)ccMin) + ")"; }
    else info.arch = "не определено (compute capability " + FmtU((unsigned)ccMaj) + "." + FmtU((unsigned)ccMin) + ")";

    NvmlMemory mem = {};
    bool memOk = false;
    if (nvml.getMemoryInfoV2) {
        NvmlMemoryV2 mem2 = {}; mem2.version = 2;
        if (nvml.getMemoryInfoV2(dev, &mem2) == 0) { mem.total = mem2.total; memOk = true; }
    }
    if (!memOk && nvml.getMemoryInfo)
        memOk = (nvml.getMemoryInfo(dev, &mem) == 0);
    if (memOk) info.memTotal = mem.total;
    unsigned pwLimit = 0;
    if (nvml.getPowerLimit && nvml.getPowerLimit(dev, &pwLimit) == 0) info.powerLimitW = pwLimit / 1000;
    if (nvml.getThrottleReasons) nvml.getThrottleReasons(dev, &info.throttleMask);

    Section("1. Графический процессор");
    P("Название:        " + info.name, 0xB);
    P("Поколение:       " + info.arch, 0xB);
    P("VRAM всего:      " + Fmt((double)info.memTotal / (1024.0 * 1024.0 * 1024.0), 2) + " GiB", 0xB);
    P("Драйвер:         " + info.driver);
    P("VBIOS:           " + info.vbios);
    if (info.powerLimitW) P("Лимит мощности: " + FmtU(info.powerLimitW) + " W", 0xB);

    // ---- Pro: режим мониторинга (только NVML, без D3D) ----
    if (proMonitor) {
        Section("Pro: мониторинг GPU");
        P("Телеметрия NVML (работает и на майнинг-картах). Длительность: " + FmtU(monitorSec) + " с.", 0x8);
        Monitor mon; mon.api = &nvml; mon.dev = dev;
        mon.start(true);
        double tEnd = NowSec() + monitorSec;
        while (NowSec() < tEnd) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        mon.stop();
        g_samples = mon.samples;
        double maxT = 0, maxP = 0;
        for (const auto& s : g_samples) { if (s.tempC > maxT) maxT = s.tempC; if (s.powerW > maxP) maxP = s.powerW; }
        P("Максимальная температура: " + Fmt(maxT, 0) + " C. Максимум мощности: " + Fmt(maxP, 1) + " W.", 0xB);
        if (maxT >= 85) P("ВНИМАНИЕ: температура достигала " + Fmt(maxT, 0) + " C — проверь охлаждение.", 0xC);
        WriteSamplesCsv();
        if (proHtml) {
            std::ofstream f(HtmlReportPath());
            if (f.good()) f << BuildReportHtml(info.name, "-", "-");
            P("HTML-отчёт: " + HtmlReportPath(), 0x0A);
        }
        nvml.shutdown();
        return 0;
    }

    // поддержка: Pascal и новее
    bool supported = (ccMaj >= 6);
    if (!supported) {
        P("ВНИМАНИЕ: поколение старее Pascal (compute capability < 6.0) — тесты могут быть недоступны.", 0x0E);
    }

    if (listOnly) {
        P("", 0);
        P("Режим /list — завершение.", 0x8);
        LogFile("FINISH code=0: режим /list");
        nvml.shutdown();
        return 0;
    }

    // ---- D3D11 ----
    IDXGIAdapter* nAdapter = nullptr;
    bool nFound = FindNvidiaAdapter(gpuIndex, &nAdapter);
    if (!nFound) {
        // Майнинговые карты (P104-100 и т.п.) без видеовыходов: Windows может не
        // перечислять их через DXGI. Если NVML видит GPU — переходим к NVML-only
        // диагностике (тесты VRAM/стресса через D3D11 на этой карте невозможны).
        LogFile("DXGI: адаптер NVIDIA не найден в перечислении (майнинг-карта без видеовыхода или драйвер без DXGI-адаптера); при наличии GPU в NVML перехожу к NVML-only");
    }
    ID3D11Device* d3dDev = nullptr;
    ID3D11DeviceContext* d3dCtx = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(nAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   &d3dDev, &fl, &d3dCtx);
    if (nAdapter) nAdapter->Release();
    nAdapter = nullptr;
    char hrBuf[32];
    snprintf(hrBuf, sizeof(hrBuf), "0x%08X", (unsigned)hr);
    if (!nFound || FAILED(hr) || !d3dDev) {
        if (!nFound) {
            LogFile("D3D11: NVIDIA-адаптера нет в DXGI-перечислении — перебор адаптеров пропускаю, перехожу к NVML-only");
        } else {
        // Первый способ не сработал: перебираем все адаптеры DXGI и логируем
        // каждую попытку с HRESULT.
        LogFile(std::string("D3D11: создание на выбранном/дефолтном адаптере не удалось, hr=") + hrBuf +
                "; перебираю все адаптеры DXGI");
        IDXGIFactory* f2 = nullptr;
        if (SUCCEEDED(CreateDXGIFactory(__uuidof(IDXGIFactory), (void**)&f2))) {
            for (UINT i = 0;; ++i) {
                IDXGIAdapter* a = nullptr;
                if (FAILED(f2->EnumAdapters(i, &a))) break;
                DXGI_ADAPTER_DESC d = {};
                a->GetDesc(&d);
                ID3D11Device* d2 = nullptr;
                ID3D11DeviceContext* c2 = nullptr;
                D3D_FEATURE_LEVEL fl2;
                HRESULT hr2 = D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                                nullptr, 0, D3D11_SDK_VERSION,
                                                &d2, &fl2, &c2);
                char buf[220];
                snprintf(buf, sizeof(buf), "D3D11: попытка адаптера %d vid=0x%04X desc=%S -> hr=0x%08X",
                         i, d.VendorId, d.Description, (unsigned)hr2);
                LogFile(buf);
                a->Release();
                if (SUCCEEDED(hr2) && d2) {
                    d3dDev = d2; d3dCtx = c2; fl = fl2; hr = hr2;
                    break;
                }
                if (d2) d2->Release();
                if (c2) c2->Release();
            }
            f2->Release();
        } else {
            LogFile("D3D11: CreateDXGIFactory при переборе не удалась");
        }
        }
    }
    if (FAILED(hr) || !d3dDev) {
        P("ОШИБКА: не удалось создать D3D11-устройство на GPU NVIDIA.", 0x0C);
        LogFile(std::string("STOP: D3D11-устройство не создано ни на одном адаптере, последний hr=") + hrBuf +
                " | возможные причины: драйвер без поддержки D3D11 (майнинг-драйвер); устаревший драйвер; GPU отключён/занят; сессия RDP или служба без доступа к GPU; TCC-режим карты");
        // NVML-only диагностика: инфа о GPU уже выведена; добавляем ECC/retired/троттлинг
        P("", 0);
        P("D3D11 недоступен — диагностика ограничена данными NVML (без тестов VRAM и стресса).", 0x0E);
        LogFile("NVML-only: тесты VRAM и стресс пропущены (D3D11 недоступен)");
        unsigned eccC = 0, eccU = 0;
        if (nvml.getTotalEccErrors) {
            nvml.getTotalEccErrors(dev, NVML_MEMORY_ERROR_TYPE_CORRECTED, &eccC);
            nvml.getTotalEccErrors(dev, NVML_MEMORY_ERROR_TYPE_UNCORRECTED, &eccU);
        }
        P("ECC corrected: " + FmtU(eccC) + " | ECC uncorrected: " + FmtU(eccU), eccU ? 0x0E : 0x0A);
        if (nvml.getRetiredPages) {
            unsigned cnt = 0;
            if (nvml.getRetiredPages(dev, 0, &cnt, nullptr) == 0)
                P("Retired pages: " + FmtU(cnt), cnt ? 0x0E : 0x0A);
        }
        if (info.throttleMask)
            P("Троттлинг сейчас: " + ThrottleDecode(info.throttleMask), 0x0E);
        LogFile("NVML-only: ECC c=" + std::to_string(eccC) + " u=" + std::to_string(eccU) +
                ", throttle=0x" + std::to_string(info.throttleMask));
        LogFile("FINISH code=2: NVML-only диагностика завершена");
        nvml.shutdown();
        return 2;
    }

    // ---- шейдеры ----
    ID3D11ComputeShader *shFill = nullptr, *shRead = nullptr, *shVerify = nullptr,
                         *shStress = nullptr, *shClear = nullptr, *shProbe = nullptr;
    if (!CompileShader(d3dDev, "FillCS", &shFill) ||
        !CompileShader(d3dDev, "ReadCS", &shRead) ||
        !CompileShader(d3dDev, "VerifyCS", &shVerify) ||
        !CompileShader(d3dDev, "ClearMapCS", &shClear) ||
        !CompileShader(d3dDev, "ProbeCS", &shProbe) ||
        !CompileShader(d3dDev, "StressCS", &shStress)) {
        P("ОШИБКА: компиляция шейдеров не удалась.", 0x0C);
        LogFile("STOP code=1: компиляция шейдеров не удалась | возможные причины: слишком старый драйвер; неподдерживаемая модель шейдеров");
        return 1;
    }

    // ---- проверка доступности чтения GPU-памяти на CPU (staging) ----
    bool haveStaging = false;
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 4; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UINT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
        ID3D11Texture2D* t = nullptr;
        haveStaging = SUCCEEDED(d3dDev->CreateTexture2D(&td, nullptr, &t));
        if (t) t->Release();
    }

    // ---- chunks VRAM: текстуры 4096x4096 RGBA32UINT (256 MiB каждая) ----
    const unsigned TEXW = 4096, TEXH = 4096;
    const unsigned long long CHUNK = (unsigned long long)TEXW * TEXH * 16ULL; // 256 MiB
    unsigned long long reserve = std::max<unsigned long long>(info.memTotal / 8, 512ULL << 20);
    unsigned long long budget = (info.memTotal > reserve) ? info.memTotal - reserve : 0;
    size_t nBuf = (size_t)(budget / CHUNK);
    if (nBuf == 0) {
        P("ОШИБКА: недостаточно VRAM для теста (нет запаса после резерва системе).", 0x0C);
        LogFile("STOP code=1: недостаточно VRAM для теста | возможные причины: мало свободной VRAM; фоновые приложения занимают видеопамять");
        return 1;
    }

    struct VramChunk {
        ID3D11Texture2D* data = nullptr;    ID3D11UnorderedAccessView* dataUav = nullptr;
        ID3D11Texture2D* map = nullptr;     ID3D11UnorderedAccessView* mapUav = nullptr;
        ID3D11Texture2D* mapStage = nullptr;
    };
    std::vector<VramChunk> chunks;

    auto makeTex = [&](DXGI_FORMAT fmt, D3D11_USAGE usage, unsigned bind, ID3D11Texture2D** out) -> bool {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = TEXW; td.Height = TEXH;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = usage; td.BindFlags = bind;
        return SUCCEEDED(d3dDev->CreateTexture2D(&td, nullptr, out));
    };
    auto freeChunk = [](VramChunk& c) {
        if (c.mapStage) c.mapStage->Release();
        if (c.mapUav) c.mapUav->Release();
        if (c.map) c.map->Release();
        if (c.dataUav) c.dataUav->Release();
        if (c.data) c.data->Release();
        c = VramChunk();
    };

    for (size_t i = 0; i < nBuf; ++i) {
        VramChunk c;
        const char* step = "data tex";
        bool ok = makeTex(DXGI_FORMAT_R32G32B32A32_UINT, D3D11_USAGE_DEFAULT,
                          D3D11_BIND_UNORDERED_ACCESS, &c.data);
        step = "data UAV";
        ok = ok && SUCCEEDED(d3dDev->CreateUnorderedAccessView(c.data, nullptr, &c.dataUav));
        step = "map tex";
        ok = ok && makeTex(DXGI_FORMAT_R8_UINT, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_UNORDERED_ACCESS, &c.map);
        step = "map UAV";
        ok = ok && SUCCEEDED(d3dDev->CreateUnorderedAccessView(c.map, nullptr, &c.mapUav));
        if (haveStaging) {
            step = "stage tex";
            ok = ok && makeTex(DXGI_FORMAT_R8_UINT, D3D11_USAGE_STAGING, 0, &c.mapStage);
        }
        if (!ok) {
            P(std::string("ОШИБКА: chunk VRAM #") + FmtU((unsigned)i) + " (шаг: " + step + ").", 0x0C);
            freeChunk(c);
            break;
        }
        chunks.push_back(c);
    }
    if (chunks.empty()) {
        P("ОШИБКА: не удалось создать тестовую память VRAM.", 0x0C);
        return 1;
    }

    // Scratch-текстура (цель записи стресс/read-шейдеров)
    ID3D11Texture2D* scratchTex = nullptr;
    ID3D11UnorderedAccessView* scratchUav = nullptr;
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 32; td.Height = 32;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(d3dDev->CreateTexture2D(&td, nullptr, &scratchTex)) ||
            FAILED(d3dDev->CreateUnorderedAccessView(scratchTex, nullptr, &scratchUav))) {
            P("ОШИБКА: не удалось создать scratch-текстуру.", 0x0C);
            return 1;
        }
    }

    // Параметры для шейдеров — SRV-текстура (constant buffer в этой среде недоступен)
    ParamTex ptex;
    if (!haveStaging)
        P("Примечание: среда не отдаёт GPU-память на CPU (staging недоступен) —", 0x0E);
    if (!haveStaging)
        P("целостность VRAM проверяется GPU-зондом с бинарным поиском областей.", 0x0E);

    // ======================================================================
    //  СТРЕСС-ТЕСТ GPU
    // ======================================================================
    StressStats st;
    if (doStress) {
        Section("2. Стресс-тест GPU (нагрузка + нагрев)");
        P("Длительность: " + FmtU(stressSec) + " с. Нагрузка: FP+INT compute-шейдер, 100% GPU.", 0x8);

        Monitor mon; mon.api = &nvml; mon.dev = dev;
        mon.start(true);

        double tEnd = NowSec() + stressSec;
        Params p = {};
        p.loopCount = 30000;
        p.width = TEXW; p.height = TEXH;
        SetParams(d3dDev, d3dCtx, ptex, p);
        d3dCtx->CSSetShader(shStress, nullptr, 0);
        ID3D11UnorderedAccessView* stressViews[3] = { nullptr, nullptr, scratchUav };
        BindUAVs(d3dCtx, stressViews, 3);

        long dispatches = 0;
        while (NowSec() < tEnd) {
            d3dCtx->Dispatch(2048, 1, 1);
            d3dCtx->Flush();
            ++dispatches;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        // дождаться завершения последней диспетчи
        {
            ID3D11Query* q = nullptr;
            D3D11_QUERY_DESC dEv = { D3D11_QUERY_EVENT, 0 };
            d3dDev->CreateQuery(&dEv, &q);
            d3dCtx->End(q);
            while (d3dCtx->GetData(q, nullptr, 0, 0) != S_OK)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            q->Release();
        }
        mon.stop();

        // анализ образцов
        std::vector<Sample> smp;
        { std::lock_guard<std::mutex> lk(mon.mtx); smp = mon.samples; }
        g_samples = smp;
        double sumT = 0, sumSm = 0, sumP = 0, sumU = 0;
        int thermalN = 0, powerN = 0, warmSkip = std::max(1, (int)(smp.size() / 10));
        for (size_t i = 0; i < smp.size(); ++i) {
            const Sample& s = smp[i];
            sumT += s.tempC;
            st.maxTemp = std::max(st.maxTemp, s.tempC);
            // мин/ср частота SM — только по образцам под нагрузкой (после прогрева)
            if ((int)i >= warmSkip && s.smClock) {
                st.minSmClock = std::min(st.minSmClock, s.smClock);
                st.maxSmClockSeen = std::max(st.maxSmClockSeen, s.smClock);
            }
            sumP += s.powerW; st.maxPower = std::max(st.maxPower, s.powerW);
            sumU += (double)s.utilGpu;
            if (s.throttle & (THROTTLE_SW_THERMAL | THROTTLE_HW_THERMAL)) ++thermalN;
            if (s.throttle & (THROTTLE_SW_POWER_CAP | THROTTLE_HW_POWER_BRAKE)) ++powerN;
            double dtHours = 0.25 / 3600.0;
            if (s.tempC > 75.0) st.thermalDegHours += (s.tempC - 75.0) * dtHours;
            if (s.tempC > 85.0) st.minutesAbove85 += 0.25 / 60.0;
            if ((int)i >= warmSkip) { sumSm += (double)s.smClock; }
        }
        st.samples = (int)smp.size();
        if (!smp.empty()) {
            st.avgTemp = sumT / smp.size();
            st.avgPower = sumP / smp.size();
            st.utilAvg = sumU / smp.size();
            st.avgSmClock = sumSm / (double)std::max(1, (int)smp.size() - warmSkip);
            st.thermalThrottleFrac = (double)thermalN / smp.size();
            st.powerThrottleFrac = (double)powerN / smp.size();
        }

        P("", 0);
        P("Диспетчей шейдера:   " + FmtU((unsigned long long)dispatches), 0xB);
        P("Температура:         ср " + Fmt(st.avgTemp) + " C,  макс " + Fmt(st.maxTemp) + " C", 0xB);
        P("Частота SM под нагрузкой: мин " + FmtU(st.minSmClock) + " / ср " + Fmt(st.avgSmClock, 0) +
          " / макс seen " + FmtU(st.maxSmClockSeen) + " MHz", 0xB);
        P("Мощность:            ср " + Fmt(st.avgPower) + " W,  макс " + Fmt(st.maxPower) + " W", 0xB);
        P("Загрузка GPU (ср):   " + Fmt(st.utilAvg, 0) + " %", 0xB);
        P("Троттлинг по температуре: " + Fmt(st.thermalThrottleFrac * 100) + " % времени", 0xB);
        P("Троттлинг по мощности:    " + Fmt(st.powerThrottleFrac * 100) + " % времени", 0xB);

        // краткий вердикт по охлаждению/питанию
        if (st.maxTemp >= 90)       P("Вердикт: ПЕРЕГРЕВ — проверьте охлаждение/термопасту.", 0x0C);
        else if (st.maxTemp >= 83)  P("Вердикт: горячо — рекомендована проверка охлаждения.", 0x0E);
        else                        P("Вердикт: температура в норме.", 0x0A);
        if (st.powerThrottleFrac > 0.05) P("Заметен power-лимит: частота падает по лимиту мощности (часто норма, см. раздел износа).", 0x0E);
    }

    // ======================================================================
    //  ТЕСТ VRAM: пропускная способность
    // ======================================================================
    std::vector<double> bwWrite, bwRead;
    if (doVram) {
        Section("3. Пропускная способность VRAM");
        Params p = {};
        p.width = TEXW; p.height = TEXH;
        p.pattern = 0xDEADBEEF; p.mode = 0;
        SetParams(d3dDev, d3dCtx, ptex, p);

        for (auto& c : chunks) {
            // запись
            {
                ID3D11UnorderedAccessView* views[3] = { c.dataUav, nullptr, nullptr };
                d3dCtx->CSSetShader(shFill, nullptr, 0);
                BindUAVs(d3dCtx, views, 3);
                double msW = MeasureGpuMs(d3dDev, d3dCtx, [&] {
                    d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1);
                });
                if (msW > 0) bwWrite.push_back((double)CHUNK / (msW / 1000.0) / 1e9);
            }
            // чтение
            {
                ID3D11UnorderedAccessView* views[3] = { c.dataUav, nullptr, scratchUav };
                d3dCtx->CSSetShader(shRead, nullptr, 0);
                BindUAVs(d3dCtx, views, 3);
                double msR = MeasureGpuMs(d3dDev, d3dCtx, [&] {
                    d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1);
                });
                if (msR > 0) bwRead.push_back((double)CHUNK / (msR / 1000.0) / 1e9);
            }
        }
        double avgW = 0, avgR = 0;
        for (double v : bwWrite) avgW += v;
        for (double v : bwRead)  avgR += v;
        if (!bwWrite.empty()) avgW /= bwWrite.size();
        if (!bwRead.empty())  avgR /= bwRead.size();
        P("Чанков по " + Fmt((double)CHUNK / (1024.0 * 1024.0), 0) + " MiB: " + FmtU((unsigned)chunks.size()), 0x8);
        P("Запись в VRAM:  " + Fmt(avgW, 1) + " GB/s (средняя по чанкам)", 0xB);
        P("Чтение из VRAM: " + Fmt(avgR, 1) + " GB/s (средняя по чанкам)", 0xB);
        if (avgW > 0) P("Соотношение чтение/запись: " + Fmt(avgR / avgW, 2), 0x8);

        // сравнение с эталонной базой (заводская спецификация)
        const RefSpec* ref = FindRefSpec(info.name);
        if (ref) {
            double best = std::max(avgW, avgR);
            P("Эталон (" + std::string(ref->model) + ", спецификация): " +
              Fmt(ref->bwGBs, 1) + " GB/s", 0x8);
            if (best > 0)
                P("Измерено против эталона: " + Fmt(best / (double)ref->bwGBs * 100.0, 0) +
                  " % (compute-шейдер обычно достигает 60-90 % теоретического пика)", 0x8);
        } else {
            P("Эталон для этой модели не найден во встроенной базе — сравнение недоступно.", 0x8);
        }
    }

    // ======================================================================
    //  ТЕСТ VRAM: целостность + поиск сбойных областей
    // ======================================================================
    std::vector<VramError> vramErrors;
    unsigned long long retiredPages = 0;
    std::vector<unsigned long long> retiredAddrs;
    unsigned eccCorrected = 0, eccUncorrected = 0;

    if (doVram) {
        Section("4. Целостность VRAM (поиск сбойных ячеек/банков)");
        const unsigned patterns[] = { 0xFFFFFFFFu, 0x00000000u, 0xAAAAAAAAu, 0x55555555u, 0xDEADBEEFu, 0x0F0F0F0Fu };
        const int numPatterns = (int)(sizeof(patterns) / sizeof(patterns[0]));
        int totalCycles = vramPasses * 3; // mode 0,1,2 × passes

        P("Циклов: " + FmtU(totalCycles) + " (паттерны: константа, адресный, чередующийся).", 0x8);

        long long totalErr = 0;
        std::vector<double> chunkBaseline(chunks.size(), -1.0); // чистый замер verify+probe (Mode B)

        // verify+probe региона с замером времени GPU (Mode B)
        auto verifyProbe = [&](VramChunk& c, const Params& base,
                               unsigned rx0, unsigned ry0, unsigned rx1, unsigned ry1) -> double {
            Params pp = base;
            pp.x0 = rx0; pp.y0 = ry0; pp.x1 = rx1; pp.y1 = ry1;
            SetParams(d3dDev, d3dCtx, ptex, pp);
            ID3D11UnorderedAccessView* vViews[3] = { c.dataUav, c.mapUav, nullptr };
            d3dCtx->CSSetShader(shVerify, nullptr, 0);
            BindUAVs(d3dCtx, vViews, 3);
            ID3D11UnorderedAccessView* pViews[3] = { nullptr, c.mapUav, nullptr };
            return MeasureGpuMs(d3dDev, d3dCtx, [&] {
                d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1); // verify (регион — внутри шейдера)
                d3dCtx->CSSetShader(shProbe, nullptr, 0);
                BindUAVs(d3dCtx, pViews, 3);
                d3dCtx->Dispatch(1, 1, 1);               // зонд-сигнал
            });
        };

        for (int cycle = 0; cycle < totalCycles; ++cycle) {
            int mode = cycle % 3;
            unsigned pat = patterns[cycle % numPatterns];
            Params p = {};
            p.width = TEXW; p.height = TEXH;
            p.pattern = pat;
            p.mode = (unsigned)mode;
            p.x0 = 0; p.y0 = 0; p.x1 = TEXW; p.y1 = TEXH;
            SetParams(d3dDev, d3dCtx, ptex, p);

            long long cycleErr = 0;
            for (size_t ci = 0; ci < chunks.size(); ++ci) {
                VramChunk& c = chunks[ci];
                unsigned long long listCount = 0;

                // сброс карты ошибок
                {
                    ID3D11UnorderedAccessView* views[3] = { nullptr, c.mapUav, nullptr };
                    d3dCtx->CSSetShader(shClear, nullptr, 0);
                    BindUAVs(d3dCtx, views, 3);
                    d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1);
                }
                // fill
                {
                    ID3D11UnorderedAccessView* views[3] = { c.dataUav, nullptr, nullptr };
                    d3dCtx->CSSetShader(shFill, nullptr, 0);
                    BindUAVs(d3dCtx, views, 3);
                    d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1);
                    d3dCtx->Flush();
                }

                if (haveStaging) {
                    // ---- Mode A: verify, затем скан карты ошибок на CPU ----
                    {
                        ID3D11UnorderedAccessView* views[3] = { c.dataUav, c.mapUav, nullptr };
                        d3dCtx->CSSetShader(shVerify, nullptr, 0);
                        BindUAVs(d3dCtx, views, 3);
                        d3dCtx->Dispatch(TEXW / 8, TEXH / 8, 1);
                        d3dCtx->Flush();
                    }
                    {
                        ID3D11Query* q = nullptr;
                        D3D11_QUERY_DESC dEv = { D3D11_QUERY_EVENT, 0 };
                        d3dDev->CreateQuery(&dEv, &q);
                        d3dCtx->End(q);
                        while (d3dCtx->GetData(q, nullptr, 0, 0) != S_OK)
                            std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        q->Release();
                    }
                    d3dCtx->CopyResource(c.mapStage, c.map);
                    D3D11_MAPPED_SUBRESOURCE ms;
                    if (SUCCEEDED(d3dCtx->Map(c.mapStage, 0, D3D11_MAP_READ, 0, &ms))) {
                        const unsigned char* rows = (const unsigned char*)ms.pData;
                        for (UINT y = 0; y < TEXH; ++y) {
                            const unsigned char* row = rows + (size_t)y * ms.RowPitch;
                            for (UINT x = 0; x < TEXW; ++x) {
                                if (row[x]) {
                                    unsigned long long pixIdx = (unsigned long long)y * TEXW + x;
                                    ++cycleErr;
                                    if (listCount < 65536) {
                                        VramError e;
                                        e.bufferIdx = (unsigned)ci;
                                        e.wordOffset = (unsigned)pixIdx;
                                        e.globalByteOffset = (unsigned long long)ci * CHUNK + pixIdx * 16ULL;
                                        e.cycle = cycle;
                                        e.mode = mode;
                                        e.pattern = pat;
                                        vramErrors.push_back(e);
                                    }
                                    ++listCount;
                                }
                            }
                        }
                        d3dCtx->Unmap(c.mapStage, 0);
                    }
                } else {
                    // ---- Mode B: GPU-зонд + бинарный поиск сбойных областей ----
                    if (chunkBaseline[ci] < 0)
                        chunkBaseline[ci] = verifyProbe(c, p, 0, 0, TEXW, TEXH);
                    double base = chunkBaseline[ci];
                    if (base <= 0) continue; // замеры не работают
                    double threshold = base + 50.0;

                    struct Rect { unsigned x0, y0, x1, y1; };
                    std::vector<Rect> stack;
                    stack.push_back({ 0, 0, TEXW, TEXH });
                    while (!stack.empty()) {
                        Rect r = stack.back(); stack.pop_back();
                        double t = verifyProbe(c, p, r.x0, r.y0, r.x1, r.y1);
                        if (t <= threshold) continue; // регион чист
                        unsigned w = r.x1 - r.x0, h = r.y1 - r.y0;
                        if (w <= 32 && h <= 32) {
                            VramError e;
                            e.bufferIdx = (unsigned)ci;
                            e.wordOffset = 0;
                            e.rw = w; e.rh = h;
                            e.globalByteOffset = (unsigned long long)ci * CHUNK +
                                                 ((unsigned long long)r.y0 * TEXW + r.x0) * 16ULL;
                            e.cycle = cycle;
                            e.mode = mode;
                            e.pattern = pat;
                            vramErrors.push_back(e);
                            ++cycleErr;
                            ++listCount;
                            continue;
                        }
                        if (w >= h) {
                            unsigned mid = r.x0 + w / 2;
                            stack.push_back({ r.x0, r.y0, mid,   r.y1 });
                            stack.push_back({ mid,   r.y0, r.x1, r.y1 });
                        } else {
                            unsigned mid = r.y0 + h / 2;
                            stack.push_back({ r.x0, r.y0, r.x1, mid });
                            stack.push_back({ r.x0, mid,   r.x1, r.y1 });
                        }
                    }
                }
            }
            totalErr += cycleErr;
            char buf[160];
            if (haveStaging)
                snprintf(buf, sizeof(buf), "  цикл %d (mode=%d, pattern=0x%08X): ошибок %lld",
                         cycle, mode, pat, cycleErr);
            else
                snprintf(buf, sizeof(buf), "  цикл %d (mode=%d, pattern=0x%08X): сбойных областей %lld",
                         cycle, mode, pat, cycleErr);
            P(buf, cycleErr ? 0x0C : 0x0A);
        }

        P("", 0);
        P("Всего ошибок нецелостности VRAM: " + FmtU((unsigned long long)totalErr),
          totalErr ? 0x0C : 0x0A);

        // вывод сбойных областей
        if (!vramErrors.empty()) {
            bool anyRect = false;
            for (auto& e : vramErrors) if (e.rw) { anyRect = true; break; }
            if (anyRect) {
                P("Сбойные области (бинарный поиск, офсеты приблизительные):", 0x0E);
                int shown = 0;
                for (auto& e : vramErrors) {
                    if (shown++ >= 20) { P("  ...", 0x8); break; }
                    unsigned long long bytes = (unsigned long long)e.rw * e.rh * 16ULL;
                    char buf[192];
                    snprintf(buf, sizeof(buf),
                             "  chunk %u, VRAM offset ~0x%011llX (+0x%llX, %u×%u пикс, ~%llu KiB), цикл %d, mode %d",
                             e.bufferIdx, e.globalByteOffset, bytes, e.rw, e.rh,
                             bytes / 1024, e.cycle, e.mode);
                    P(buf, 0x0C);
                }
            } else {
                std::map<unsigned long long, size_t> regions; // regionKey -> count
                for (auto& e : vramErrors)
                    regions[e.globalByteOffset >> 20]++;
                std::vector<std::pair<unsigned long long, size_t>> sorted(regions.begin(), regions.end());
                std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
                P("Сбойные области (группировка по 1 MiB, офсеты приблизительные):", 0x0E);
                int shown = 0;
                for (auto& kv : sorted) {
                    if (shown++ >= 20) break;
                    char buf[160];
                    snprintf(buf, sizeof(buf), "  VRAM offset ~0x%011llX (область %llu MiB): %zu сбоев",
                             kv.first << 20, kv.first, kv.second);
                    P(buf, 0x0C);
                }
            }
            P("Примечание: D3D не отдаёт физическую карту VRAM, поэтому «банки» определяются", 0x8);
            P("как области адресного пространства; конкретный Physical Bank неизвестен драйверу.", 0x8);
        }
        if (!vramErrors.empty())
            LogFile("VRAM: ошибок нецелостности: " + FmtU((unsigned long long)vramErrors.size()) +
                    " | возможные причины: нестабильность VRAM (перегрев, разгон, деградация памяти); области — в отчёте");
        else
            LogFile("VRAM: ошибок нецелостности нет");
    }

    // ---- retired pages + ECC (физические признаки деградации) ----
    if (nvml.getRetiredPages) {
        unsigned cap = 4096;
        std::vector<unsigned long long> addrs(cap);
        for (int cause = 0; cause <= 1; ++cause) {
            unsigned cnt = cap;
            if (nvml.getRetiredPages(dev, (unsigned)cause, &cnt, addrs.data()) == 0) {
                for (unsigned i = 0; i < cnt; ++i) retiredAddrs.push_back(addrs[i]);
            }
        }
        // dedup
        std::sort(retiredAddrs.begin(), retiredAddrs.end());
        retiredAddrs.erase(std::unique(retiredAddrs.begin(), retiredAddrs.end()), retiredAddrs.end());
        retiredPages = retiredAddrs.size();
    }
    if (nvml.getTotalEccErrors) {
        nvml.getTotalEccErrors(dev, NVML_MEMORY_ERROR_TYPE_CORRECTED, &eccCorrected);
        nvml.getTotalEccErrors(dev, NVML_MEMORY_ERROR_TYPE_UNCORRECTED, &eccUncorrected);
    }

    Section("5. Физические признаки деградации памяти");
    P("Retired pages (NVML, физический адрес VRAM): " + FmtU(retiredPages), retiredPages ? 0x0E : 0x0A);
    if (!retiredAddrs.empty()) {
        int shown = 0;
        for (auto a : retiredAddrs) {
            if (shown++ >= 16) { P("  ...", 0x8); break; }
            char buf[64]; snprintf(buf, sizeof(buf), "  0x%016llX", a);
            P(buf, 0x0E);
        }
    }
    P("ECC corrected (всего за жизнь):   " + FmtU(eccCorrected), eccCorrected ? 0x0E : 0x0A);
    P("ECC uncorrected (всего за жизнь): " + FmtU(eccUncorrected), eccUncorrected ? 0x0C : 0x0A);
    if (eccCorrected == 0 && eccUncorrected == 0 && retiredPages == 0)
        P("(ECC не поддерживается этой моделью или счётчики нулевые — это нормально.)", 0x8);

    // ======================================================================
    //  Износ и оставшийся ресурс (эвристика)
    // ======================================================================
    Section("6. Износ и оставшийся ресурс (оценка)");
    double score = 100.0;
    std::vector<std::pair<std::string, double>> penalties;

    if (doStress && st.samples > 0) {
        double p1 = std::min(25.0, st.thermalDegHours * 3.0);
        penalties.push_back({ "тепловая история (градусо-часы >75C)", p1 });
        double p2 = std::min(20.0, st.minutesAbove85 * 0.8);
        penalties.push_back({ "время >85C", p2 });
        double p3 = std::min(15.0, st.thermalThrottleFrac * 100 * 0.5);
        penalties.push_back({ "троттлинг по температуре", p3 });
        double p4 = std::min(10.0, st.powerThrottleFrac * 100 * 0.3);
        penalties.push_back({ "троттлинг по мощности", p4 });
        double retention = (st.maxSmClockSeen > 0) ? (double)st.avgSmClock / (double)st.maxSmClockSeen : 1.0;
        double p5 = std::min(15.0, (1.0 - retention) * 60.0);
        penalties.push_back({ "просадка частот под нагрузкой", p5 });
    }
    double p6 = std::min(30.0, (double)retiredPages * 3.0);
    penalties.push_back({ "retired pages", p6 });
    double p7 = std::min(40.0, (double)eccUncorrected * 8.0);
    penalties.push_back({ "ECC uncorrected", p7 });
    double p8 = 0;
    if (!vramErrors.empty())
        p8 = std::min(50.0, 20.0 + std::log10((double)vramErrors.size() + 1) * 10.0);
    penalties.push_back({ "ошибки теста VRAM", p8 });

    for (auto& pr : penalties) {
        char buf[128];
        snprintf(buf, sizeof(buf), "  - %s: -%s", pr.first.c_str(), Fmt(pr.second, 1).c_str());
        P(buf, pr.second > 5 ? 0x0E : 0x8);
        score -= pr.second;
    }
    score = std::max(0.0, std::min(100.0, score));

    // справка: сравнение ключевых показателей с эталонной базой
    const RefSpec* ref = FindRefSpec(info.name);
    if (ref) {
        double avgW = 0, avgR = 0;
        for (double v : bwWrite) avgW += v;
        for (double v : bwRead)  avgR += v;
        if (!bwWrite.empty()) avgW /= bwWrite.size();
        if (!bwRead.empty())  avgR /= bwRead.size();
        P("", 0);
        P("Сравнение с эталоном (" + std::string(ref->model) + "):", 0x8);
        if (doStress && st.avgSmClock > 0 && ref->boostMHz > 0)
            P("  частота SM под нагрузкой: " + FmtU((unsigned)st.avgSmClock) + " MHz — " +
              Fmt((double)st.avgSmClock / (double)ref->boostMHz * 100.0, 0) +
              " % от заводского boost (" + FmtU(ref->boostMHz) + " MHz)", 0x8);
        if (ref->tdpW > 0 && st.avgPower > 0)
            P("  потребление под нагрузкой: ср " + Fmt(st.avgPower, 0) + " W при заводском TDP " +
              FmtU(ref->tdpW) + " W", 0x8);
        double bestBw = std::max(avgW, avgR);
        if (bestBw > 0 && ref->bwGBs > 0)
            P("  пропускная способность: " + Fmt(bestBw, 1) + " GB/s — " +
              Fmt(bestBw / ref->bwGBs * 100.0, 0) + " % эталона (" +
              Fmt(ref->bwGBs, 1) + " GB/s)", 0x8);
    }

    const char* grade; WORD gradeAttr;
    if (score >= 90)      { grade = "Отличное";  gradeAttr = 0x0A; }
    else if (score >= 75) { grade = "Хорошее";   gradeAttr = 0x0A; }
    else if (score >= 60) { grade = "Приемлемое";gradeAttr = 0x0E; }
    else if (score >= 40) { grade = "Тревожное"; gradeAttr = 0x0E; }
    else                  { grade = "Критическое";gradeAttr = 0x0C; }

    P("", 0);
    P("Оценка состояния/ресурса: " + Fmt(score, 0) + " / 100  (" + grade + ")", gradeAttr);
    P("ВНИМАНИЕ: это эвристическая оценка по текущему тесту и счётчикам драйвера.", 0x8);
    P("Прямых счётчиков износа кремния/памяти у GPU не существует: сравнение с", 0x8);
    P("заводским эталоном и косвенные признаки (частоты, ошибки, retired pages)", 0x8);
    P("— это индикаторы отклонения, а не точный ресурс в процентах.", 0x8);

    // ======================================================================
    //  Отчёт в файл + CSV образцов
    // ======================================================================
    if (g_reportToFile) {
        SYSTEMTIME stNow; GetLocalTime(&stNow);
        char fname[260];
        snprintf(fname, sizeof(fname), "%s\\gpustest_report_%04d%02d%02d_%02d%02d%02d.txt",
                 ExeDir().c_str(),
                 stNow.wYear, stNow.wMonth, stNow.wDay, stNow.wHour, stNow.wMinute, stNow.wSecond);
        std::ofstream f(fname);
        if (f.good()) {
            for (auto& line : g_report) f << line << "\r\n";
            P("Отчёт сохранён: " + std::string(fname), 0x0A);
        }
    }
    WriteSamplesCsv();
    if (proHtml && !g_samples.empty()) {
        std::ofstream f(HtmlReportPath());
        if (f.good()) f << BuildReportHtml(info.name, Fmt(score, 0), std::string(grade));
        P("HTML-отчёт сохранён: " + HtmlReportPath(), 0x0A);
    }

    P("", 0);
    P("Готово.", 0x0A);

    // ---- cleanup ----
    for (auto& c : chunks) freeChunk(c);
    if (scratchTex) scratchTex->Release();
    if (scratchUav) scratchUav->Release();
    if (ptex.tex) ptex.tex->Release();
    if (ptex.srv) ptex.srv->Release();
    shFill->Release(); shRead->Release(); shVerify->Release();
    shStress->Release(); shClear->Release(); shProbe->Release();
    d3dCtx->Release(); d3dDev->Release();
    LogFile("FINISH code=0: оценка=" + Fmt(score, 0) + " (" + std::string(grade) + ")" +
            ", ошибок VRAM=" + FmtU((unsigned long long)vramErrors.size()));
    nvml.shutdown();
    return 0;
}