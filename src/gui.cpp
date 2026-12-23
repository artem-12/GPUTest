// ============================================================================
//  GPUTest GUI 1.6 — оболочка в стиле Windows 11
//  Windows x64, чистый Win32 (без внешних зависимостей), UTF-8
//
//  * автоматическое определение всех видеокарт NVIDIA (одной или нескольких)
//  * выбор карт галочками, параметры теста, кнопка запуска
//  * запуск gputest.exe (тот же движок) с живым логом
//
//  Сборка (MSVC x64):
//    cl /EHsc /O2 /utf-8 /W3 src\gui.cpp /Fe:gputest-gui.exe ^
//       /link user32.lib gdi32.lib dwmapi.lib
// ============================================================================

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <winioctl.h>
#include <ntddstor.h>
#include <dwmapi.h>
#include <objbase.h>
#include <wbemcli.h>
#include <wbemidl.h>
#include <dxgi.h>
#include <d2d1.h>
#include <dwrite.h>

#include <string>
#include <vector>
#include <map>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <algorithm>
#include "ramtest.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "/subsystem:windows")

// ---------------------------------------------------------------------------
//  Утилиты
// ---------------------------------------------------------------------------
static std::wstring U8(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}
static std::wstring Num2(double v) {
    wchar_t b[32];
    swprintf(b, 32, L"%.2f", v);
    return b;
}
static std::wstring FmtGiB(unsigned long long b) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.2f", (double)b / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

// Подробный лог в папке программы (gputest.log) — общий с движком файл.
static std::wstring g_logFilePath;
static std::mutex   g_logFileMtx;
static std::string U8s(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string r(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &r[0], n, nullptr, nullptr);
    return r;
}
static void FileLogW(const std::wstring& line) {
    std::lock_guard<std::mutex> lk(g_logFileMtx);
    if (g_logFilePath.empty()) {
        wchar_t selfW[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, selfW, MAX_PATH);
        std::wstring dir = selfW;
        size_t sl = dir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dir = dir.substr(0, sl);
        g_logFilePath = dir + L"\\gputest.log";
    }
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t ts[40];
    swprintf(ts, 40, L"[%04d-%02d-%02d %02d:%02d:%02d] ",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string utf8 = U8s(ts) + U8s(line) + "\n";
    FILE* f = _wfopen(g_logFilePath.c_str(), L"ab");
    if (f) { fwrite(utf8.data(), 1, utf8.size(), f); fclose(f); }
}



// ---------------------------------------------------------------------------
//  NVML — минимальный загрузчик (те же функции, что в движке)
// ---------------------------------------------------------------------------
typedef void*  NvmlDevice;
typedef int    NvmlReturn;
struct NvmlMemory   { unsigned long long total, free, used; };
struct NvmlMemoryV2 { unsigned version; unsigned long long total, reserved, free, used; };

struct NvmlGui {
    HMODULE dll = nullptr;
    NvmlReturn (*init)(void)                      = nullptr;
    NvmlReturn (*shutdown)(void)                  = nullptr;
    NvmlReturn (*getCount)(unsigned int*)         = nullptr;
    NvmlReturn (*getHandleByIndex)(unsigned int, NvmlDevice*) = nullptr;
    NvmlReturn (*getName)(NvmlDevice, char*, unsigned)         = nullptr;
    NvmlReturn (*getComputeCap)(NvmlDevice, int*, int*)        = nullptr;
    NvmlReturn (*getMemoryInfo)(NvmlDevice, NvmlMemory*)       = nullptr;
    NvmlReturn (*getMemoryInfoV2)(NvmlDevice, NvmlMemoryV2*)   = nullptr;
    NvmlReturn (*getDriverVersion)(char*, unsigned)            = nullptr;

    bool load() {
        dll = LoadLibraryA("nvml.dll");
        if (!dll) return false;
        auto get = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(dll, n)); };
        init             = (NvmlReturn (*)(void))get("nvmlInit_v2");
        if (!init) init  = (NvmlReturn (*)(void))get("nvmlInit");
        shutdown         = (NvmlReturn (*)(void))get("nvmlShutdown");
        getCount         = (NvmlReturn (*)(unsigned*))get("nvmlDeviceGetCount_v2");
        if (!getCount)   getCount = (NvmlReturn (*)(unsigned*))get("nvmlDeviceGetCount");
        getHandleByIndex = (NvmlReturn (*)(unsigned, NvmlDevice*))get("nvmlDeviceGetHandleByIndex_v2");
        if (!getHandleByIndex) getHandleByIndex = (NvmlReturn (*)(unsigned, NvmlDevice*))get("nvmlDeviceGetHandleByIndex");
        getName          = (NvmlReturn (*)(NvmlDevice, char*, unsigned))get("nvmlDeviceGetName");
        getComputeCap    = (NvmlReturn (*)(NvmlDevice, int*, int*))get("nvmlDeviceGetCudaComputeCapability");
        getMemoryInfo    = (NvmlReturn (*)(NvmlDevice, NvmlMemory*))get("nvmlDeviceGetMemoryInfo");
        getMemoryInfoV2  = (NvmlReturn (*)(NvmlDevice, NvmlMemoryV2*))get("nvmlDeviceGetMemoryInfo_v2");
        getDriverVersion = (NvmlReturn (*)(char*, unsigned))get("nvmlSystemGetDriverVersion");
        return init && getCount && getHandleByIndex && getName;
    }
};

static const wchar_t* ArchFromCC(int major, int minor) {
    if (major == 6) return L"Pascal (GTX 10xx)";
    if (major == 7 && (minor == 0 || minor == 2)) return L"Volta";
    if (major == 7 && minor == 5) return L"Turing (GTX 16xx / RTX 20xx)";
    if (major == 8 && minor == 9) return L"Ada Lovelace (RTX 40xx)";
    if (major == 8) return L"Ampere (RTX 30xx)";
    if (major == 9) return L"Hopper";
    if (major == 10) return L"Blackwell (дата-центр)";
    if (major >= 12) return L"Blackwell (RTX 50xx)";
    return L"—";
}

// ---------------------------------------------------------------------------
//  Состояние UI
// ---------------------------------------------------------------------------
struct GpuItem {
    std::wstring name;
    std::wstring arch;
    double vramGiB = 0;
    int index = 0;
    bool checked = true;
};

static HINSTANCE g_hInst   = nullptr;
static HWND      g_hMain   = nullptr;
static HWND      g_hLog    = nullptr;
static HWND      g_hEditSec = nullptr;
static HWND      g_hEditCyc = nullptr;

static NvmlGui              g_nvml;
static std::vector<GpuItem> g_gpus;
static std::wstring         g_driverVer;
static bool  g_nvmlOk = false;

static bool  g_quick   = false;    // чекбокс «Быстрый тест»
static bool  g_running = false;
static volatile bool g_gpuStop = false; // запрос остановки теста GPU

static std::wstring g_status = L"Ready";
static std::mutex   g_statusMtx;

static std::wstring g_logBuf;       // весь лог
static size_t       g_logShown = 0; // сколько уже в edit-контроле
static std::mutex   g_logMtx;
static const size_t LOG_CAP = 2 * 1024 * 1024;

static std::mutex g_childMtx;
static HANDLE     g_childProc = nullptr;

// --- вкладка «ОЗУ» ---
static int  g_tab = 0;                 // 0 = GPU/VRAM, 1 = ОЗУ (DDR4–DDR5), 2 = ОЗУ DDR3, 3 = Проверка ПК
static int  g_lang  = 0;               // язык интерфейса: 0 = English, 1 = Русский
static std::wstring g_pcStatus = L"Ready — press a check button.";
static std::mutex   g_pcStatusMtx;
static RamInfo    g_ramInfo;
static EccStatus  g_eccStatus;
static std::mutex g_ramInfoMtx;
static bool  g_ramInfoLoaded = false;
static bool  g_ramInfoLoading = false;
static bool  g_ramDeep   = false;
static bool  g_ramRunning = false;
static volatile bool g_ramCancel = false;
static std::wstring g_ramStatus = L"RAM test ready";
static std::mutex   g_ramStatusMtx;
static HWND g_hEditRamSize = nullptr;
static HWND g_hEditRamPasses = nullptr;
static std::vector<bool> g_dimmChecked;   // выбор планок для теста (равно g_ramInfo.dimms)
static std::vector<int>  g_ramVisible;    // индексы планок g_ramInfo.dimms, видимые на текущей вкладке (DDR3-вкладка — только DDR3)

// шрифты
static std::wstring g_uiFamily   = L"Segoe UI";
static std::wstring g_dispFamily = L"Segoe UI";
static std::wstring g_monoFamily = L"Consolas";
static HFONT g_fUi = nullptr, g_fUiBold = nullptr, g_fTitle = nullptr,
            g_fSmall = nullptr, g_fMono = nullptr;
static int g_dpi = 96;

// DirectWrite / Direct2D — красивый шрифт Segoe UI Variable (если недоступен — откат на GDI)
static ID2D1Factory*         g_d2dFactory    = nullptr;
static IDWriteFactory*       g_dwriteFactory = nullptr;
static ID2D1DCRenderTarget*  g_d2dcntx       = nullptr;
static IDWriteTextFormat*    g_tfUi = nullptr, *g_tfUiBold = nullptr, *g_tfTitle = nullptr,
                             *g_tfSmall = nullptr, *g_tfMono = nullptr;
static ID2D1SolidColorBrush* g_d2dBrush = nullptr;
static bool g_dwriteReady = false;

// цвета (стиль Windows 11, тёмная тема)
static const COLORREF COL_BG        = RGB(32, 32, 32);
static const COLORREF COL_CARD      = RGB(43, 43, 43);
static const COLORREF COL_CARD_HOV  = RGB(50, 50, 50);
static const COLORREF COL_BORDER    = RGB(58, 58, 58);
static const COLORREF COL_TEXT      = RGB(228, 228, 228);
static const COLORREF COL_TEXT2     = RGB(157, 157, 157);
static const COLORREF COL_ACCENT    = RGB(0, 103, 192);
static const COLORREF COL_ACCENT_HOV= RGB(26, 119, 204);
static const COLORREF COL_ACCENT_DN = RGB(0, 87, 163);
static const COLORREF COL_INPUT     = RGB(29, 29, 29);
static HBRUSH g_brushBg = nullptr, g_brushInput = nullptr;

// hit-области (физические пиксели клиентской области)
enum HitId {
    HIT_NONE = 0, HIT_RUN = 1, HIT_REFRESH = 2, HIT_QUICK = 3,
    HIT_TAB_GPU = 4, HIT_TAB_RAM = 5, HIT_RAM_DEEP = 6, HIT_RAM_RUN = 7,
    HIT_STOP = 8, HIT_RAM_STOP = 9, HIT_TAB_DDR3 = 10, HIT_LANG = 11,
    HIT_TAB_PC = 12, HIT_PC_BATT = 13, HIT_PC_DISK = 14, HIT_PC_DEV = 15, HIT_PC_ALL = 16,
    HIT_CARD_BASE = 100, HIT_DIMM_BASE = 200
};
struct Layout {
    RECT tabGpu, tabRam, tabDdr3, tabPc; // вкладки
    RECT langBtn;                        // кнопка переключения языка (EN/RU)
    // страница «Проверка ПК»
    RECT pcTitleRect, pcDescRect, pcBatt, pcDisk, pcDev, pcAll, pcStatusRect;
    // страница GPU/VRAM
    RECT cardArea;
    std::vector<RECT> cardRects;
    std::vector<RECT> checkRects;
    RECT quickCheck;
    RECT lblSec, editSec, lblCyc, editCyc;
    RECT btnRun, btnStop, btnRefresh, statusRect;
    // страница ОЗУ
    RECT ramInfoArea;
    std::vector<RECT> ramDimmRects;
    std::vector<RECT> ramDimmCheckRects;
    RECT ramEccRect, ramDeepCheck, ramCountRect;
    RECT lblRamSize, editRamSize, lblRamPasses, editRamPasses;
    RECT btnRamRun, btnRamStop, ramStatusRect;
    // общее
    RECT logArea;
};
static Layout g_lay = {};
static int  g_scroll  = 0;
static int  g_hover   = HIT_NONE;
static bool g_btnDown = false;

// Переключение языка интерфейса: 0 = English, 1 = Русский
static std::wstring TR(const wchar_t* en, const wchar_t* ru) {
    return std::wstring(g_lang == 0 ? en : ru);
}

#define WM_APP_LOG      (WM_APP + 1)
#define WM_APP_DONE     (WM_APP + 2)
#define WM_APP_STATUS   (WM_APP + 3)
#define WM_APP_RAM_DONE (WM_APP + 4)
#define WM_APP_RAM_INFO (WM_APP + 5) // инфо о планках загружено → перераскладка

static int S(int v) { return MulDiv(v, g_dpi, 96); }

// ---------------------------------------------------------------------------
//  Шрифты
// ---------------------------------------------------------------------------
static HFONT MakeFont(const std::wstring& face, double pt, int weight) {
    return CreateFontW(-MulDiv((int)pt, g_dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, face.c_str());
}

// COLORREF -> D2D1::ColorF
static D2D1::ColorF ColorFromRef(COLORREF c) {
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f);
}

// Текстовые форматы DWrite — синхронно с GDI-шрифтами (семейство + кегль).
// Размер задаётся в единицах D2D (device-пиксели при g_dpi), как высота HFONT.
static void CreateDWriteFormats() {
    if (!g_dwriteFactory) { g_dwriteReady = false; return; }
    if (g_tfUi)     { g_tfUi->Release();     g_tfUi = nullptr; }
    if (g_tfUiBold) { g_tfUiBold->Release(); g_tfUiBold = nullptr; }
    if (g_tfTitle)  { g_tfTitle->Release();  g_tfTitle = nullptr; }
    if (g_tfSmall)  { g_tfSmall->Release();  g_tfSmall = nullptr; }
    if (g_tfMono)   { g_tfMono->Release();   g_tfMono = nullptr; }
    auto mk = [](const std::wstring& family, int pt, DWRITE_FONT_WEIGHT w, IDWriteTextFormat** out) -> bool {
        FLOAT size = (FLOAT)MulDiv(pt, g_dpi, 72);
        HRESULT hr = g_dwriteFactory->CreateTextFormat(family.c_str(), nullptr, w,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", out);
        if (FAILED(hr) || !*out) return false;
        (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };
    const std::wstring uiFam   = L"Segoe UI";
    const std::wstring monoFam = g_monoFamily.empty() ? L"Consolas" : g_monoFamily;
    bool ok  = mk(uiFam,   10, DWRITE_FONT_WEIGHT_NORMAL,   &g_tfUi);
    ok = mk(uiFam,   10, DWRITE_FONT_WEIGHT_SEMI_BOLD, &g_tfUiBold) && ok;
    ok = mk(uiFam,   18, DWRITE_FONT_WEIGHT_SEMI_BOLD, &g_tfTitle)  && ok;
    ok = mk(uiFam,   9,  DWRITE_FONT_WEIGHT_NORMAL,   &g_tfSmall)  && ok;
    ok = mk(monoFam, 10, DWRITE_FONT_WEIGHT_NORMAL,   &g_tfMono)   && ok;
    g_dwriteReady = ok && g_tfUi && g_tfUiBold && g_tfTitle && g_tfSmall && g_tfMono;
}

// DC-render target (пересоздаётся при смене DPI)
static void RecreateDCRenderTarget() {
    if (!g_d2dFactory) return;
    if (g_d2dcntx) { g_d2dcntx->Release(); g_d2dcntx = nullptr; }
    if (g_d2dBrush) { g_d2dBrush->Release(); g_d2dBrush = nullptr; }
    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        (FLOAT)g_dpi, (FLOAT)g_dpi);
    g_d2dFactory->CreateDCRenderTarget(&rtProps, &g_d2dcntx);
    if (g_d2dcntx && !g_d2dBrush) {   // кисть создаётся из render target
        D2D1_COLOR_F col = D2D1::ColorF(1, 1, 1);
        g_d2dcntx->CreateSolidColorBrush(&col, nullptr, &g_d2dBrush);
    }
}

static void RecreateFonts() {
    if (g_fUi)     DeleteObject(g_fUi);
    if (g_fUiBold) DeleteObject(g_fUiBold);
    if (g_fTitle)  DeleteObject(g_fTitle);
    if (g_fSmall)  DeleteObject(g_fSmall);
    if (g_fMono)   DeleteObject(g_fMono);

    // семейства с фолбэком: если preferred-шрифт не найден, GDI подставит свой,
    // и GetTextFaceW вернёт имя подстановки — по нему определяем наличие
    auto probe = [](const wchar_t* preferred, const wchar_t* fallback, const wchar_t* needle) -> std::wstring {
        HDC dc = GetDC(nullptr);
        HFONT f = CreateFontW(-MulDiv(10, g_dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH, preferred);
        HFONT old = (HFONT)SelectObject(dc, f);
        wchar_t face[64] = {};
        GetTextFaceW(dc, 64, face);
        SelectObject(dc, old);
        ReleaseDC(nullptr, dc);
        DeleteObject(f);
        return wcsstr(face, needle) ? std::wstring(preferred) : std::wstring(fallback);
    };

    g_uiFamily   = probe(L"Calibri", L"Segoe UI", L"Calibri");   // основной UI-шрифт
    g_dispFamily = probe(L"Calibri", L"Segoe UI", L"Calibri");   // заголовок — тот же гарнитур
    g_monoFamily = probe(L"Cascadia Mono", L"Consolas", L"Cascadia"); // лог — моноширинный

    g_fUi     = MakeFont(g_uiFamily,   10, FW_NORMAL);
    g_fUiBold = MakeFont(g_uiFamily,   10, FW_SEMIBOLD);
    g_fTitle  = MakeFont(g_dispFamily, 18, FW_SEMIBOLD);
    g_fSmall  = MakeFont(g_uiFamily,   9,  FW_NORMAL);
    g_fMono   = MakeFont(g_monoFamily, 10, FW_NORMAL);

    // синхронизация DWrite-форматов (если фабрика уже создана)
    CreateDWriteFormats();
}

// Инициализация DirectWrite/Direct2D: фабрики + render target + кисть + форматы.
// Если что-то не удалось — g_dwriteReady остаётся false, и рендер откатывается на GDI.
static void InitDWrite() {
    if (g_d2dFactory) return;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory),
                                 (void**)&g_d2dFactory)))
        return;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(&g_dwriteFactory))))
        return;
    RecreateDCRenderTarget();   // создаёт render target и кисть
    CreateDWriteFormats();
}

// шрифты контролов (иначе EDIT берёт системный по умолчанию)
static void ApplyControlFonts() {
    if (g_hEditSec)      SendMessageW(g_hEditSec,      WM_SETFONT, (WPARAM)g_fUi, TRUE);
    if (g_hEditCyc)      SendMessageW(g_hEditCyc,      WM_SETFONT, (WPARAM)g_fUi, TRUE);
    if (g_hEditRamSize)  SendMessageW(g_hEditRamSize,  WM_SETFONT, (WPARAM)g_fUi, TRUE);
    if (g_hEditRamPasses)SendMessageW(g_hEditRamPasses,WM_SETFONT, (WPARAM)g_fUi, TRUE);
    if (g_hLog)          SendMessageW(g_hLog,          WM_SETFONT, (WPARAM)g_fMono, TRUE);
}

// ---------------------------------------------------------------------------
//  Определение видеокарт (NVML)
// ---------------------------------------------------------------------------
static void RescanGpus() {
    g_gpus.clear();
    g_nvmlOk = false;
    if (!g_nvml.load()) {
        std::lock_guard<std::mutex> lk(g_statusMtx);
        g_status = TR(L"nvml.dll unavailable — NVIDIA driver required", L"nvml.dll недоступен — нужен драйвер NVIDIA");
        FileLogW(TR(L"GUI: nvml.dll недоступен — нужен драйвер NVIDIA | возможные причины: драйвер не установлен или повреждён",
                    L"GUI: nvml.dll недоступен — нужен драйвер NVIDIA | возможные причины: драйвер не установлен или повреждён"));
        return;
    }
    if (g_nvml.init() != 0) {
        std::lock_guard<std::mutex> lk(g_statusMtx);
        g_status = TR(L"NVML not initialized (NVIDIA driver not installed?)", L"NVML не инициализирован (драйвер NVIDIA не установлен?)");
        FileLogW(TR(L"GUI: NVML не инициализирован | возможные причины: служба NVIDIA не запущена; драйвер завис",
                    L"GUI: NVML не инициализирован | возможные причины: служба NVIDIA не запущена; драйвер завис"));
        return;
    }
    unsigned n = 0;
    if (g_nvml.getCount(&n) != 0 || n == 0) {
        std::lock_guard<std::mutex> lk(g_statusMtx);
        g_status = TR(L"No NVIDIA GPUs detected", L"Видеокарты NVIDIA не обнаружены");
        FileLogW(TR(L"GUI: видеокарты NVIDIA не обнаружены | возможные причины: GPU отсутствует; отключён в диспетчере устройств",
                    L"GUI: видеокарты NVIDIA не обнаружены | возможные причины: GPU отсутствует; отключён в диспетчере устройств"));
        return;
    }
    char drv[128] = {};
    if (g_nvml.getDriverVersion) g_nvml.getDriverVersion(drv, sizeof(drv));
    g_driverVer = U8(drv);

    for (unsigned i = 0; i < n; ++i) {
        NvmlDevice d = nullptr;
        if (g_nvml.getHandleByIndex(i, &d) != 0 || !d) continue;
        GpuItem it;
        it.index = (int)i;
        char name[128] = {};
        if (g_nvml.getName(d, name, sizeof(name)) == 0) it.name = U8(name);
        else it.name = L"GPU " + std::to_wstring(i);
        int cmaj = 0, cmin = 0;
        if (g_nvml.getComputeCap && g_nvml.getComputeCap(d, &cmaj, &cmin) == 0)
            it.arch = ArchFromCC(cmaj, cmin);
        unsigned long long total = 0;
        if (g_nvml.getMemoryInfoV2) {
            NvmlMemoryV2 m = {}; m.version = 2;
            if (g_nvml.getMemoryInfoV2(d, &m) == 0) total = m.total;
        }
        if (total == 0 && g_nvml.getMemoryInfo) {
            NvmlMemory m = {};
            if (g_nvml.getMemoryInfo(d, &m) == 0) total = m.total;
        }
        it.vramGiB = (double)total / (1024.0 * 1024.0 * 1024.0);
        g_gpus.push_back(it);
    }
    g_nvmlOk = true;
    FileLogW(L"GUI: видеокарт обнаружено: " + std::to_wstring(g_gpus.size()));
    std::lock_guard<std::mutex> lk(g_statusMtx);
    g_status = TR(L"Ready — select GPUs and press the Run test button.", L"Готов к тесту — выберите карты и нажмите «Запустить тест».");
}

// ---------------------------------------------------------------------------
//  Рисование: примитивы
// ---------------------------------------------------------------------------
// DWrite-формат, соответствующий HFONT (для выбора стиля в DrawText2/TextWidth)
static IDWriteTextFormat* FormatFor(HFONT f) {
    if      (f == g_fUi)     return g_tfUi;
    else if (f == g_fUiBold) return g_tfUiBold;
    else if (f == g_fTitle)  return g_tfTitle;
    else if (f == g_fSmall)  return g_tfSmall;
    else if (f == g_fMono)   return g_tfMono;
    return nullptr;
}

static void DrawText2(HDC hdc, const std::wstring& s, const RECT& r, HFONT f,
                      COLORREF col, UINT fmt) {
    if (g_dwriteReady && g_d2dcntx && g_d2dBrush && g_dwriteFactory) {
        IDWriteTextFormat* tf = FormatFor(f);
        if (tf) {
            IDWriteTextLayout* layout = nullptr;
            HRESULT hr = g_dwriteFactory->CreateTextLayout(
                s.c_str(), (UINT32)s.size(), tf,
                (FLOAT)(r.right - r.left), (FLOAT)(r.bottom - r.top), &layout);
            if (SUCCEEDED(hr) && layout) {
                DWRITE_TEXT_ALIGNMENT ha = DWRITE_TEXT_ALIGNMENT_LEADING;
                if (fmt & DT_CENTER)     ha = DWRITE_TEXT_ALIGNMENT_CENTER;
                else if (fmt & DT_RIGHT) ha = DWRITE_TEXT_ALIGNMENT_TRAILING;
                layout->SetTextAlignment(ha);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                g_d2dBrush->SetColor(ColorFromRef(col));
                g_d2dcntx->PushAxisAlignedClip(
                    D2D1::RectF((FLOAT)r.left, (FLOAT)r.top, (FLOAT)r.right, (FLOAT)r.bottom),
                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                g_d2dcntx->DrawTextLayout(
                    D2D1::Point2F((FLOAT)r.left, (FLOAT)r.top), layout, g_d2dBrush);
                g_d2dcntx->PopAxisAlignedClip();
                layout->Release();
                return;
            }
        }
    }
    // откат — GDI
    HFONT old = (HFONT)SelectObject(hdc, f);
    SetTextColor(hdc, col);
    SetBkMode(hdc, TRANSPARENT);
    RECT rr = r;
    DrawTextW(hdc, s.c_str(), -1, &rr, fmt | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    SelectObject(hdc, old);
}

static void DrawCheck(HDC hdc, const RECT& r, bool checked) {
    HBRUSH b = CreateSolidBrush(checked ? COL_ACCENT : COL_CARD);
    HPEN   p = CreatePen(PS_SOLID, S(1), checked ? COL_ACCENT : RGB(130, 130, 130));
    HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
    HPEN   op = (HPEN)SelectObject(hdc, p);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, S(6), S(6));
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(b);
    DeleteObject(p);
    if (checked) {
        HPEN   cp = CreatePen(PS_SOLID, S(2), RGB(255, 255, 255));
        HBRUSH nb = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN   no = (HPEN)SelectObject(hdc, cp);
        MoveToEx(hdc, r.left + S(5),  r.top + S(11), nullptr);
        LineTo  (hdc, r.left + S(9),  r.top + S(15));
        LineTo  (hdc, r.left + S(16), r.top + S(7));
        SelectObject(hdc, nb);
        SelectObject(hdc, no);
        DeleteObject(cp);
    }
}

static void DrawButton(HDC hdc, const RECT& r, const std::wstring& text,
                       bool accent, bool hov, bool down, bool enabled) {
    COLORREF fill;
    if (!enabled)      fill = RGB(52, 52, 52);
    else if (!accent)  fill = hov ? RGB(64, 64, 64) : RGB(52, 52, 52);
    else               fill = down ? COL_ACCENT_DN : (hov ? COL_ACCENT_HOV : COL_ACCENT);
    HBRUSH b = CreateSolidBrush(fill);
    HPEN   p = CreatePen(PS_SOLID, 1, enabled && accent ? fill : COL_BORDER);
    HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
    HPEN   op = (HPEN)SelectObject(hdc, p);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, S(6), S(6));
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(b);
    DeleteObject(p);
    DrawText2(hdc, text, r, g_fUiBold, enabled ? RGB(255, 255, 255) : COL_TEXT2, DT_CENTER);
}

static int TextWidth(HDC hdc, const std::wstring& s, HFONT f) {
    if (g_dwriteReady && g_dwriteFactory) {
        IDWriteTextFormat* tf = FormatFor(f);
        if (tf) {
            IDWriteTextLayout* layout = nullptr;
            if (SUCCEEDED(g_dwriteFactory->CreateTextLayout(
                    s.c_str(), (UINT32)s.size(), tf, 100000.0f, 100000.0f, &layout)) && layout) {
                DWRITE_TEXT_METRICS m = {};
                layout->GetMetrics(&m);
                layout->Release();
                return (int)m.width;
            }
        }
    }
    HFONT old = (HFONT)SelectObject(hdc, f);
    SIZE sz;
    GetTextExtentPoint32W(hdc, s.c_str(), (int)s.size(), &sz);
    SelectObject(hdc, old);
    return sz.cx;
}

// ---------------------------------------------------------------------------
//  Раскладка (физические пиксели)
// ---------------------------------------------------------------------------
static void DoLayout() {
    RECT cr;
    GetClientRect(g_hMain, &cr);
    int W = cr.right - cr.left, H = cr.bottom - cr.top;
    int pad = S(20);
    int gap = S(10);
    int titleH = S(56);
    int tabH   = S(42);
    int optH   = S(44);
    int btnH   = S(40);

    // --- панель вкладок под заголовком ---
    int tabTop = pad + titleH;
    int tabW   = S(150);
    g_lay.tabGpu   = { pad, tabTop, pad + tabW, tabTop + S(32) };
    g_lay.tabRam   = { pad + tabW + S(8), tabTop, pad + 2 * tabW + S(8), tabTop + S(32) };
    g_lay.tabDdr3  = { pad + 2 * tabW + 2 * S(8), tabTop, pad + 3 * tabW + 2 * S(8), tabTop + S(32) };
    g_lay.tabPc    = { pad + 3 * tabW + 3 * S(8), tabTop, pad + 4 * tabW + 3 * S(8), tabTop + S(32) };
    g_lay.langBtn  = { W - pad - S(46), pad + S(2), W - pad, pad + S(2) + S(26) };

    int contentTop = tabTop + tabH;
    int logTop;

    if (g_tab == 0) {
        // ================= страница GPU / VRAM =================
        int secH = S(36);
        int secTop = contentTop;
        int cardTop = secTop + secH;
        int cardH = S(58), cgap = S(8);
        int cardsH = g_gpus.empty() ? S(64) : (int)g_gpus.size() * (cardH + cgap);
        int fixed = pad + titleH + tabH + secH + optH + btnH + gap * 2 + S(140) + pad;
        int avail = H - fixed;
        int cardAreaH = std::min(std::max(cardsH, S(64)), std::max(S(64), avail));

        g_lay.cardArea = { pad, cardTop, W - pad, cardTop + cardAreaH };
        g_lay.cardRects.clear();
        g_lay.checkRects.clear();
        for (size_t i = 0; i < g_gpus.size(); ++i) {
            int top = cardTop + (int)i * (cardH + cgap) - g_scroll;
            g_lay.cardRects.push_back({ pad, top, W - pad, top + cardH });
            int cs = S(22);
            int cy = top + (cardH - cs) / 2;
            g_lay.checkRects.push_back({ pad + S(14), cy, pad + S(14) + cs, cy + cs });
        }

        int optTop = g_lay.cardArea.bottom + gap;
        HDC hdc = GetDC(g_hMain);
        int paramLblW = TextWidth(hdc, TR(L"Parameters", L"Параметры"), g_fUiBold);
        int quickW = TextWidth(hdc, TR(L"Quick test (~10 s)", L"Быстрый тест (~10 с)"), g_fUi);
        int secLblW = TextWidth(hdc, TR(L"Stress, s:", L"Стресс, с:"), g_fUi);
        int cycLblW = TextWidth(hdc, TR(L"VRAM cycles:", L"Циклы VRAM:"), g_fUi);
        SIZE tsz = {};
        GetTextExtentPoint32W(hdc, L"45", 2, &tsz);
        ReleaseDC(g_hMain, hdc);

        int qs = S(22);
        int qx = pad + paramLblW + S(16);
        g_lay.quickCheck = { qx, optTop + (optH - qs) / 2, qx + qs, optTop + (optH - qs) / 2 + qs };

        int eH = std::max<int>(S(16), tsz.cy + S(2)), eW = S(56);
        int eTop = optTop + (optH - eH) / 2;
        int x = g_lay.quickCheck.right + S(8) + quickW + S(28);
        g_lay.lblSec  = { x, eTop, x + secLblW, eTop + eH };
        g_lay.editSec = { x + secLblW + S(8), eTop, x + secLblW + S(8) + eW, eTop + eH };
        x = g_lay.editSec.right + S(28);
        g_lay.lblCyc  = { x, eTop, x + cycLblW, eTop + eH };
        g_lay.editCyc = { x + cycLblW + S(8), eTop, x + cycLblW + S(8) + eW, eTop + eH };

        if (g_hEditSec)
            SetWindowPos(g_hEditSec, nullptr, g_lay.editSec.left, g_lay.editSec.top,
                         eW, eH, SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_hEditCyc)
            SetWindowPos(g_hEditCyc, nullptr, g_lay.editCyc.left, g_lay.editCyc.top,
                         eW, eH, SWP_NOZORDER | SWP_NOACTIVATE);

        int btnTop = optTop + optH + gap;
        g_lay.btnRun  = { pad, btnTop, pad + S(200), btnTop + btnH };
        g_lay.btnStop = { g_lay.btnRun.right + S(12), btnTop,
                          g_lay.btnRun.right + S(12) + S(120), btnTop + btnH };
        g_lay.statusRect = { g_lay.btnStop.right + S(16), btnTop, W - pad, btnTop + btnH };
        int rw = S(110);
        g_lay.btnRefresh = { W - pad - rw, secTop + S(2), W - pad, secTop + S(2) + S(30) };
        logTop = btnTop + btnH + gap;
    } else if (g_tab == 3) {
        // ================= страница «Проверка ПК» =================
        g_lay.pcTitleRect = { pad, contentTop, W - pad, contentTop + S(30) };
        g_lay.pcDescRect  = { pad, contentTop + S(32), W - pad, contentTop + S(32) + S(44) };
        int rowTop = contentTop + S(86);
        int bw = S(190), bh = btnH;
        g_lay.pcBatt = { pad,                    rowTop, pad + bw,                rowTop + bh };
        g_lay.pcDisk = { pad + bw + gap,         rowTop, pad + 2 * bw + gap,      rowTop + bh };
        g_lay.pcDev  = { pad + 2 * bw + 2 * gap, rowTop, pad + 3 * bw + 2 * gap,  rowTop + bh };
        g_lay.pcAll  = { pad,                    rowTop + bh + gap, pad + bw,     rowTop + 2 * bh + gap };
        g_lay.pcStatusRect = { g_lay.pcAll.right + S(16), rowTop + bh + gap, W - pad, rowTop + 2 * bh + gap };
        logTop = rowTop + 2 * bh + 2 * gap;
    } else {
        // ================= страница ОЗУ =================
        // Visible dimm list for the current tab: the DDR3 tab shows only DDR3 modules.
        g_ramVisible.clear();
        {
            std::lock_guard<std::mutex> lk(g_ramInfoMtx);
            for (size_t i = 0; i < g_ramInfo.dimms.size(); ++i) {
                if (g_tab == 2) {
                    if (g_ramInfo.dimms[i].typeName == L"DDR3")
                        g_ramVisible.push_back((int)i);
                } else {
                    g_ramVisible.push_back((int)i);
                }
            }
        }
        int nDimm = (int)g_ramVisible.size();
        int infoH = S(52) + std::max(1, nDimm) * S(24) + S(44);
        int maxInfo = std::max(S(120), H - pad - contentTop - optH - btnH - gap * 3 - S(140));
        infoH = std::min(infoH, maxInfo);
        g_lay.ramInfoArea = { pad, contentTop, W - pad, contentTop + infoH };

        g_lay.ramDimmRects.clear();
        g_lay.ramDimmCheckRects.clear();
        int lineTop = contentTop + S(44);
        int dcs = S(20); // чекбокс строки планки
        for (int i = 0; i < nDimm; ++i) {
            int top = lineTop + i * S(24);
            g_lay.ramDimmCheckRects.push_back({ pad + S(16), top + S(1),
                                                pad + S(16) + dcs, top + S(1) + dcs });
            g_lay.ramDimmRects.push_back({ pad + S(16) + dcs + S(10), top,
                                           W - pad - S(16), top + S(22) });
        }
        g_lay.ramCountRect = { g_lay.ramInfoArea.right - S(430), contentTop + S(10),
                               g_lay.ramInfoArea.right - S(16), contentTop + S(34) };
        g_lay.ramEccRect = { pad + S(16), lineTop + std::max(1, nDimm) * S(24) + S(6),
                             W - pad - S(16), lineTop + std::max(1, nDimm) * S(24) + S(38) };

        int optTop = g_lay.ramInfoArea.bottom + gap;
        HDC hdc = GetDC(g_hMain);
        int sizeLblW = TextWidth(hdc, TR(L"Test size, GB:", L"Размер теста, ГБ:"), g_fUi);
        int passLblW = TextWidth(hdc, TR(L"Passes:", L"Проходов:"), g_fUi);
        SIZE tsz = {};
        GetTextExtentPoint32W(hdc, L"45", 2, &tsz);
        ReleaseDC(g_hMain, hdc);

        int eH = std::max<int>(S(16), tsz.cy + S(2)), eW = S(56);
        int eTop = optTop + (optH - eH) / 2;
        int x = pad;
        g_lay.lblRamSize = { x, eTop, x + sizeLblW, eTop + eH };
        g_lay.editRamSize = { x + sizeLblW + S(8), eTop, x + sizeLblW + S(8) + eW, eTop + eH };
        x = g_lay.editRamSize.right + S(24);
        g_lay.lblRamPasses = { x, eTop, x + passLblW, eTop + eH };
        g_lay.editRamPasses = { x + passLblW + S(8), eTop, x + passLblW + S(8) + eW, eTop + eH };
        x = g_lay.editRamPasses.right + S(28);
        int ds = S(22);
        g_lay.ramDeepCheck = { x, optTop + (optH - ds) / 2, x + ds, optTop + (optH - ds) / 2 + ds };

        if (g_hEditRamSize)
            SetWindowPos(g_hEditRamSize, nullptr, g_lay.editRamSize.left, g_lay.editRamSize.top,
                         eW, eH, SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_hEditRamPasses)
            SetWindowPos(g_hEditRamPasses, nullptr, g_lay.editRamPasses.left, g_lay.editRamPasses.top,
                         eW, eH, SWP_NOZORDER | SWP_NOACTIVATE);

        int btnTop = optTop + optH + gap;
        g_lay.btnRamRun  = { pad, btnTop, pad + S(220), btnTop + btnH };
        g_lay.btnRamStop = { g_lay.btnRamRun.right + S(12), btnTop,
                             g_lay.btnRamRun.right + S(12) + S(120), btnTop + btnH };
        g_lay.ramStatusRect = { g_lay.btnRamStop.right + S(16), btnTop, W - pad, btnTop + btnH };
        logTop = btnTop + btnH + gap;
    }

    // показывать поля только своей вкладки
    if (g_hEditSec)       ShowWindow(g_hEditSec,       g_tab == 0 ? SW_SHOW : SW_HIDE);
    if (g_hEditCyc)       ShowWindow(g_hEditCyc,       g_tab == 0 ? SW_SHOW : SW_HIDE);
    if (g_hEditRamSize)   ShowWindow(g_hEditRamSize,   (g_tab == 1 || g_tab == 2) ? SW_SHOW : SW_HIDE);
    if (g_hEditRamPasses) ShowWindow(g_hEditRamPasses, (g_tab == 1 || g_tab == 2) ? SW_SHOW : SW_HIDE);

    // лог — общий, занимает остаток снизу
    g_lay.logArea = { pad, logTop, W - pad, H - pad };
    if (g_hLog)
        SetWindowPos(g_hLog, nullptr, pad + 1, logTop + 1, W - pad * 2 - 2, H - pad - logTop - 2,
                     SWP_NOZORDER | SWP_NOACTIVATE);
}

// ---------------------------------------------------------------------------
//  Лог и статус
// ---------------------------------------------------------------------------
static void AppendLogLine(const std::wstring& line) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    if (g_logBuf.size() > LOG_CAP) return;
    g_logBuf += line;
    g_logBuf += L"\r\n";
}

static void SetStatus(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(g_statusMtx);
        g_status = s;
    }
    if (g_hMain) PostMessageW(g_hMain, WM_APP_STATUS, 0, 0);
}

static void SetPcStatus(const std::wstring& s) {
    {
        std::lock_guard<std::mutex> lk(g_pcStatusMtx);
        g_pcStatus = s;
    }
    if (g_hMain) PostMessageW(g_hMain, WM_APP_STATUS, 0, 0);
}

// ---------------------------------------------------------------------------
//  Вкладка «Проверка ПК»: батарея, диск (SMART), устройства (WMI/реестр)
// ---------------------------------------------------------------------------
static void PcwQuery(const std::wstring& wql, const std::vector<std::wstring>& props,
                     std::vector<std::map<std::wstring, std::wstring>>& out,
                     const std::wstring& ns = L"ROOT\\CIMV2") {
    IWbemLocator* pL = nullptr; IWbemServices* pS = nullptr; IEnumWbemClassObject* pE = nullptr;
    IWbemClassObject* objs[8]; ULONG ret = 1;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IWbemLocator, (LPVOID*)&pL)) && pL) {
        BSTR nsB = SysAllocString(ns.c_str());
        BSTR lang = SysAllocString(L"WQL");
        BSTR q    = SysAllocString(wql.c_str());
        if (SUCCEEDED(pL->ConnectServer(nsB, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &pS)) && pS) {
            CoSetProxyBlanket(pS, RPC_C_AUTHN_DEFAULT, RPC_C_AUTHZ_NONE, nullptr,
                              RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
            if (SUCCEEDED(pS->ExecQuery(lang, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                        nullptr, &pE)) && pE) {
                while (ret && SUCCEEDED(pE->Next(3000, 8, objs, &ret))) {
                    for (ULONG i = 0; i < ret; ++i) {
                        std::map<std::wstring, std::wstring> m;
                        for (const auto& p : props) {
                            VARIANT v;
                            if (SUCCEEDED(objs[i]->Get(p.c_str(), 0, &v, nullptr, nullptr))) {
                                std::wstring s;
                                if (v.vt == VT_BSTR && v.bstrVal) s = v.bstrVal;
                                else if (v.vt == VT_I4)           s = std::to_wstring(v.lVal);
                                else if (v.vt == VT_BOOL)         s = v.boolVal ? L"yes" : L"no";
                                else if (v.vt == VT_UI1)          s = std::to_wstring(v.bVal);
                                else if (v.vt == VT_UI2)          s = std::to_wstring(v.uiVal);
                                else if (v.vt == VT_UI4)          s = std::to_wstring(v.ulVal);
                                else if (v.vt == VT_I8)           s = std::to_wstring(v.llVal);
                                else if (v.vt == VT_UI8)          s = std::to_wstring(v.ullVal);
                                m[p] = s;
                                VariantClear(&v);
                            }
                        }
                        out.push_back(m);
                        objs[i]->Release();
                    }
                }
            }
            if (pE) pE->Release();
        }
        if (pS) pS->Release();
        if (pL) pL->Release();
        SysFreeString(nsB);
        SysFreeString(lang);
        SysFreeString(q);
    }
    CoUninitialize();
}

static long long RegDword(const std::wstring& path, const std::wstring& name) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    wchar_t b[64] = {}; DWORD sz = sizeof(b), t = 0; long long r = 0;
    if (RegQueryValueExW(k, name.c_str(), nullptr, &t, (LPBYTE)b, &sz) == ERROR_SUCCESS && t == REG_DWORD)
        r = *(DWORD*)b;
    RegCloseKey(k);
    return r;
}

// Вердикт для отчёта: 0 = ГОДЕН, 1 = ТОРГ, 2 = НЕ БРАТЬ
static std::wstring PcVerdictWord(int v) {
    return v >= 2 ? TR(L"DO NOT BUY", L"НЕ БРАТЬ")
         : v == 1 ? TR(L"NEGOTIATE", L"ТОРГ")
         :          TR(L"GOOD", L"ГОДЕН");
}

static int PcCheckBattery() {
    AppendLogLine(TR(L"--- Battery ---", L"--- Батарея ---"));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    const std::wstring base = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{72631e54-79a5-4481-8ee6-9a5ba72ba2b1}\\0000";
    long long D = RegDword(base, L"DesignCapacity");
    long long F = RegDword(base, L"FullChargeCapacity");
    long long C = RegDword(base, L"CycleCount");
    int verdict = 0;
    if (D > 0 && F > 0) {
        long long wear = 100 - (F * 100 / D);
        verdict = wear >= 50 ? 2 : (wear >= 20 ? 1 : 0);
        AppendLogLine(TR(L"wear ", L"износ ") + std::to_wstring(wear) + L"%  " +
                      TR(L"cycles: ", L"циклов: ") + std::to_wstring(C) + L"  [" +
                      PcVerdictWord(verdict) + L"]");
    } else {
        AppendLogLine(TR(L"no battery / no data  [ok]", L"нет батареи / нет данных  [ок]"));
    }
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    SetPcStatus(TR(L"Battery check done", L"Проверка батареи завершена"));
    FileLogW(L"GUI: проверка батареи выполнена");
    return verdict;
}

// Экранирование для строковых литералов WQL: \ -> \\, " -> \"
static std::wstring WqEsc(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        if (c == L'\\')      o += L"\\\\";
        else if (c == L'"')  o += L"\\\"";
        else                 o += c;
    }
    return o;
}

// Наработка и износ по физическим дискам: MSFT_PhysicalDisk + ASSOCIATORS OF (namespace Storage).
// Возвращает вердикт по износу: 0 = ГОДЕН, 1 = ТОРГ, 2 = НЕ БРАТЬ.
static int PcDiskWear() {
    int worst = 0;
    std::vector<std::map<std::wstring, std::wstring>> pd;
    PcwQuery(L"SELECT ObjectId,FriendlyName FROM MSFT_PhysicalDisk",
             { L"ObjectId", L"FriendlyName" }, pd, L"ROOT\\Microsoft\\Windows\\Storage");
    FileLogW(L"GUI: pd rows = " + std::to_wstring((int)pd.size()));
    for (auto& d : pd) {
        std::wstring name = d.count(L"FriendlyName") ? d[L"FriendlyName"] : std::wstring(L"?");
        std::wstring oid  = d.count(L"ObjectId") ? d[L"ObjectId"] : std::wstring();
        if (oid.empty()) continue;
        std::wstring wql = L"ASSOCIATORS OF {MSFT_PhysicalDisk.ObjectId=\"" + WqEsc(oid) +
                           L"\"} WHERE AssocClass=MSFT_PhysicalDiskToStorageReliabilityCounter";
        std::vector<std::map<std::wstring, std::wstring>> rc;
        PcwQuery(wql, { L"Wear", L"PowerOnHours", L"StartStopCycleCount", L"Temperature" },
                 rc, L"ROOT\\Microsoft\\Windows\\Storage");
        FileLogW(L"GUI: rc rows for [" + name + L"] = " + std::to_wstring((int)rc.size()));
        bool any = false;
        for (auto& c : rc) {
            any = true;
            std::wstring line = name + L": ";
            if (c.count(L"PowerOnHours") && !c[L"PowerOnHours"].empty())
                line += TR(L"power-on ", L"наработка ") + c[L"PowerOnHours"] + L" h";
            else
                line += TR(L"power-on: n/a", L"наработка: н/д");
            if (c.count(L"StartStopCycleCount") && !c[L"StartStopCycleCount"].empty())
                line += TR(L", cycles ", L", циклов ") + c[L"StartStopCycleCount"];
            if (c.count(L"Wear") && !c[L"Wear"].empty()) {
                long long w = _wtoi64(c[L"Wear"].c_str());
                if (w < 0) w = 0;
                if (w > 100) w = 100;
                if (w >= 60) worst = 2;
                else if (w >= 20 && worst < 1) worst = 1;
                line += TR(L", wear ", L", износ ") + std::to_wstring(w) + L"%  " +
                         TR(L"remaining life: ", L"остаточный ресурс: ") + std::to_wstring(100 - w) + L"%";
            } else {
                line += TR(L", wear: n/a", L", износ: н/д");
            }
            AppendLogLine(line);
        }
        if (!any)
            AppendLogLine(name + TR(L": reliability counters unavailable", L": счётчики надёжности недоступны"));
    }
    return worst;
}

static int PcCheckDisk() {
    AppendLogLine(TR(L"--- Disk (SMART) ---", L"--- Диск (SMART) ---"));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    int verdict = 0;
    std::vector<std::map<std::wstring, std::wstring>> v;
    PcwQuery(L"SELECT Model,Size,Status FROM Win32_DiskDrive", { L"Model", L"Size", L"Status" }, v);
    for (auto& r : v) {
        std::wstring st = r.count(L"Status") ? r[L"Status"] : L"";
        long long sz = r.count(L"Size") ? _wtoi64(r[L"Size"].c_str()) / 1073741824 : 0;
        if (!st.empty() && st.find(L"OK") == std::wstring::npos && verdict < 2) verdict = 2;
        AppendLogLine((r.count(L"Model") ? r[L"Model"] : std::wstring(L"?")) +
                      L" (" + std::to_wstring(sz) + L" GB, " + st + L") [" +
                      (st.find(L"OK") != std::wstring::npos ? PcVerdictWord(0) : PcVerdictWord(verdict)) + L"]");
    }
    // наработка и остаточный ресурс: счётчики надёжности (ассоциация PhysicalDisk↔ReliabilityCounter)
    int dw = PcDiskWear();
    if (dw > verdict) verdict = dw;
    std::vector<std::map<std::wstring, std::wstring>> pf;
    PcwQuery(L"SELECT PredictFailure FROM MSStorageDriver_FailurePredictStatus",
             { L"PredictFailure" }, pf);
    for (auto& r : pf)
        if (r.count(L"PredictFailure") && r[L"PredictFailure"] == L"yes") {
            AppendLogLine(TR(L"[warning] SMART predict failure", L"[внимание] SMART предсказывает отказ"));
            verdict = 2;
        }
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    SetPcStatus(TR(L"Disk check done", L"Проверка диска завершена"));
    FileLogW(L"GUI: проверка диска выполнена");
    return verdict;
}

static int PcCheckDevices() {
    AppendLogLine(TR(L"--- Devices ---", L"--- Устройства ---"));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    struct DevCat { const wchar_t* guid; const wchar_t* en; const wchar_t* ru; };
    static const DevCat cats[] = {
        { L"{6bdd1fc6-810f-11d0-bec7-08002be2092f}", L"Camera",       L"Камера" },
        { L"{4d36e96b-e325-11ce-bfc1-08002be10318}", L"Keyboard",     L"Клавиатура" },
        { L"{36fc9e60-c465-11cf-8056-444553540000}", L"USB",          L"USB" },
        { L"{4d36e972-e325-11ce-bfc1-08002be10318}", L"Network/Wi-Fi", L"Сеть/Wi-Fi" },
        { L"{4d36e96c-e325-11ce-bfc1-08002be10318}", L"Sound",        L"Звук" },
        { L"{4d36e96e-e325-11ce-bfc1-08002be10318}", L"Monitor",      L"Монитор" },
        { L"{4d36e96f-e325-11ce-bfc1-08002be10318}", L"Mouse",        L"Мышь" },
    };
    for (const auto& c : cats) {
        std::vector<std::map<std::wstring, std::wstring>> v;
        std::wstring wql = std::wstring(L"SELECT Name FROM Win32_PnPEntity WHERE ClassGuid=\"") + c.guid + L"\"";
        PcwQuery(wql, { L"Name" }, v);
        AppendLogLine(TR(c.en, c.ru) + L": " + std::to_wstring((int)v.size()) + L"  [" +
                      (v.size() > 0 ? TR(L"ok", L"ок") : TR(L"missing", L"нет")) + L"]");
    }
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    SetPcStatus(TR(L"Device check done", L"Проверка устройств завершена"));
    FileLogW(L"GUI: проверка устройств выполнена");
    return 0; // устройства — информационная часть, вердикт не портят
}

static void PcCheckAll() {
    AppendLogLine(TR(L"=== Full PC check ===", L"=== Полная проверка ПК ==="));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    int vb = PcCheckBattery();
    int vd = PcCheckDisk();
    int ve = PcCheckDevices();
    int worst = vb > vd ? vb : vd;
    if (ve > worst) worst = ve;
    AppendLogLine(TR(L"--- Verdict ---", L"--- Вердикт ---"));
    AppendLogLine(TR(L"Battery: ", L"Батарея: ") + PcVerdictWord(vb));
    AppendLogLine(TR(L"Disk: ", L"Диск: ") + PcVerdictWord(vd));
    AppendLogLine(TR(L"Devices: ", L"Устройства: ") + PcVerdictWord(ve));
    AppendLogLine(TR(L"VERDICT: ", L"ВЕРДИКТ: ") + PcVerdictWord(worst));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    SetPcStatus(TR(L"PC check finished", L"Проверка ПК завершена") + L" — " + PcVerdictWord(worst));
    FileLogW(L"GUI: полная проверка ПК выполнена, вердикт: " + std::wstring(PcVerdictWord(worst)));
}

// ---------------------------------------------------------------------------
//  Запуск тестов (воркер)
// ---------------------------------------------------------------------------
struct RunArgs {
    std::vector<std::pair<int, std::wstring>> sel; // NVML-индекс, имя
    bool quick;
    int sec, cyc;
};

static void RunOne(const std::wstring& childDir, const std::wstring& exePath,
                   const RunArgs& ra, size_t i) {
    SetStatus(TR(L"Testing GPU ", L"Идёт тест GPU ") + std::to_wstring(i + 1) + L"/" +
              std::to_wstring(ra.sel.size()) + L": " + ra.sel[i].second);

    std::wstring cmd = L"\"" + exePath + L"\" /gpu:" + std::to_wstring(ra.sel[i].first);
    if (ra.quick) cmd += L" /quick";
    else          cmd += L" /d:" + std::to_wstring(ra.sec) + L" /p:" + std::to_wstring(ra.cyc);
    FileLogW(L"GUI: запуск теста GPU: " + ra.sel[i].second +
             (ra.quick ? L" | быстрый" :
              L" | стресс " + std::to_wstring(ra.sec) + L" с, циклов VRAM " + std::to_wstring(ra.cyc)));

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        AppendLogLine(TR(L"[error] CreatePipe failed", L"[ошибка] CreatePipe не удался"));
        return;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError  = hWrite;

    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    SetEnvironmentVariableW(L"GPUTEST_LOG_DIR", childDir.c_str()); // лог движка — в папку оболочки
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, childDir.c_str(), &si, &pi);
    CloseHandle(hWrite);
    if (!ok) {
        CloseHandle(hRead);
        AppendLogLine(TR(L"[error] failed to start gputest.exe (code ", L"[ошибка] не удалось запустить gputest.exe (код ") +
                      std::to_wstring(GetLastError()) + L")");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_childMtx);
        g_childProc = pi.hProcess;
    }

    // читатель: движок пишет UTF-8 строками с '\n'
    std::thread reader([&hRead] {
        std::string pending;
        char chunk[4096];
        DWORD got = 0;
        while (ReadFile(hRead, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
            pending.append(chunk, got);
            size_t pos;
            while ((pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                pending.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                AppendLogLine(U8(line.c_str()));
                PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
            }
        }
        if (!pending.empty()) {
            AppendLogLine(U8(pending.c_str()));
            PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
        }
        CloseHandle(hRead);
    });

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    reader.join();
    {
        std::lock_guard<std::mutex> lk(g_childMtx);
        g_childProc = nullptr;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    AppendLogLine(exitCode == 0
        ? TR(L"— test completed successfully (code 0)", L"— тест завершён успешно (код 0)")
        : exitCode == 2
            ? TR(L"— test finished with limitations (code 2): NVML-only mode, see log",
                 L"— тест завершён с ограничениями (код 2): режим NVML-only, см. лог")
            : TR(L"— test finished with error (code ", L"— тест завершился с ошибкой (код ") + std::to_wstring(exitCode) + L")");
    FileLogW(exitCode == 0
        ? L"GUI: движок завершён, код 0 (успех)"
        : exitCode == 2
            ? L"GUI: движок завершён, код 2 (ограниченный режим NVML-only; подробности в gputest.log)"
            : L"GUI: движок завершён, код " + std::to_wstring(exitCode) + L" (ошибка; подробности в gputest.log движка)");
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
}

// ---------------------------------------------------------------------------
//  Встроенный движок: gputest.exe вложен как ресурс IDR_GPUTEST (RCDATA) и
//  распаковывается в %TEMP%\GPUTest, если рядом с оболочкой его нет.
// ---------------------------------------------------------------------------
#ifndef IDR_GPUTEST
#define IDR_GPUTEST 120
#endif

static std::wstring EnsureEngine() {
    // 1) если gputest.exe лежит рядом с оболочкой (и это не она сама) — берём его
    wchar_t selfW[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, selfW, MAX_PATH);
    std::wstring dir = selfW;
    size_t sl = dir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) dir = dir.substr(0, sl);
    std::wstring sibling = dir + L"\\gputest.exe";
    if (GetFileAttributesW(sibling.c_str()) != INVALID_FILE_ATTRIBUTES &&
        _wcsicmp(sibling.c_str(), selfW) != 0)
        return sibling;

    // 2) иначе распаковываем встроенную копию в %TEMP%\GPUTest
    HMODULE hMod = GetModuleHandleW(nullptr);
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(IDR_GPUTEST), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!hRes) return std::wstring();
    DWORD sz = SizeofResource(hMod, hRes);
    if (!sz) return std::wstring();
    HGLOBAL hData = LoadResource(hMod, hRes);
    if (!hData) return std::wstring();
    const BYTE* p = (const BYTE*)LockResource(hData);
    if (!p) return std::wstring();

    wchar_t tmpW[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmpW);
    std::wstring tdir = tmpW;
    if (!tdir.empty() && tdir.back() != L'\\') tdir += L"\\";
    tdir += L"GPUTest";
    CreateDirectoryW(tdir.c_str(), nullptr);
    std::wstring out = tdir + L"\\gputest.exe";

    // файл уже распакован и размер совпадает — переписывать не нужно
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(out.c_str(), GetFileExInfoStandard, &fad)) {
        unsigned long long have = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (have == sz) return out;
    }
    HANDLE hFile = CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return std::wstring();
    DWORD written = 0;
    BOOL ok = WriteFile(hFile, p, sz, &written, nullptr);
    CloseHandle(hFile);
    if (!ok || written != sz) return std::wstring();
    return out;
}

static void RunWorker(RunArgs ra) {
    g_gpuStop = false;
    wchar_t exePathW[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
    std::wstring dir = exePathW;
    size_t sl = dir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) dir = dir.substr(0, sl);
    std::wstring child = EnsureEngine();
    if (child.empty() || GetFileAttributesW(child.c_str()) == INVALID_FILE_ATTRIBUTES) {
        AppendLogLine(TR(L"[error] failed to unpack the built-in test engine", L"[ошибка] не удалось извлечь встроенный движок тестов"));
        PostMessageW(g_hMain, WM_APP_DONE, 0, 0);
        return;
    }
    AppendLogLine(TR(L"=== Start: ", L"=== Запуск: ") + std::to_wstring(ra.sel.size()) + L" GPU, " +
                  (ra.quick ? TR(L"quick mode", L"быстрый режим")
                            : TR(L"stress ", L"стресс ") + std::to_wstring(ra.sec) + TR(L" s, VRAM cycles ", L" с, циклов VRAM ") +
                              std::to_wstring(ra.cyc)) + L" ===");
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);

    for (size_t i = 0; i < ra.sel.size(); ++i) {
        RunOne(dir, child, ra, i);
        if (g_gpuStop) {
            AppendLogLine(TR(L"— GPU test stopped by user.", L"— Тест GPU остановлен пользователем."));
            PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
            break;
        }
    }

    PostMessageW(g_hMain, WM_APP_DONE, 0, 0);
}

// ---------------------------------------------------------------------------
//  Вкладка «ОЗУ»: загрузка информации и воркер теста
// ---------------------------------------------------------------------------
static std::wstring Hex64(unsigned long long v) {
    wchar_t b[32];
    swprintf(b, 32, L"%llX", v);
    return b;
}

static void RamInfoLoader() {
    g_ramInfoLoading = true;
    PostMessageW(g_hMain, WM_APP_STATUS, 0, 0);

    RamInfo info;
    EccStatus ecc;
    GetRamInfo(info);
    GetEccStatus(info, ecc);
    {
        std::lock_guard<std::mutex> lk(g_ramInfoMtx);
        g_ramInfo = info;
        g_eccStatus = ecc;
        g_dimmChecked.assign(info.dimms.size(), true); // все планки выбраны по умолчанию
        g_ramInfoLoaded = true;
    }
    g_ramInfoLoading = false;

    // размер теста по умолчанию: сумма объёмов установленных планок,
    // но не более ~85% доступной памяти (системе тоже нужна память)
    unsigned long long sumDimm = 0;
    for (const auto& d : info.dimms) sumDimm += d.capacityBytes;
    unsigned long long sug = sumDimm ? sumDimm : info.availBytes * 3 / 4;
    unsigned long long cap = info.availBytes * 85 / 100;
    if (sug > cap) sug = cap;
    if (sug < (1ull << 30)) sug = 1ull << 30;
    if (g_hEditRamSize) {
        wchar_t b[32];
        swprintf(b, 32, L"%llu", sug >> 30);
        SetWindowTextW(g_hEditRamSize, b);
    }
    {
        std::lock_guard<std::mutex> lk(g_ramStatusMtx);
        g_ramStatus = TR(L"Memory info loaded", L"Информация о памяти загружена");
    }
    AppendLogLine(TR(L"Memory info loaded: modules ", L"Информация о памяти загружена: модулей ") + std::to_wstring(g_ramInfo.dimms.size()) +
                  TR(L", total ", L", всего ") + FmtGiB(g_ramInfo.totalBytes) + TR(L" GB.", L" ГБ."));
    if (info.dimms.empty() && !info.diag.empty())
        AppendLogLine(TR(L"[WMI: DIMMs not read] ", L"[WMI: планки не прочитаны] ") + info.diag);
    PostMessageW(g_hMain, WM_APP_RAM_INFO, 0, 0); // перераскладка под реальное число планок
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
    PostMessageW(g_hMain, WM_APP_STATUS, 0, 0);
}

static void RamWorker(std::vector<int> visible) {
    g_ramCancel = false;

    RamTestConfig cfg;
    wchar_t tb[32] = {};
    if (g_hEditRamSize) {
        GetWindowTextW(g_hEditRamSize, tb, 32);
        long gb = wcstol(tb, nullptr, 10);
        gb = std::max(1L, std::min(1024L, gb));
        cfg.sizeBytes = (unsigned long long)gb << 30;
    } else {
        cfg.sizeBytes = 4ull << 30;
    }
    if (g_hEditRamPasses) {
        GetWindowTextW(g_hEditRamPasses, tb, 32);
        long p = wcstol(tb, nullptr, 10);
        cfg.passes = (int)std::max(1L, std::min(100L, p));
    } else {
        cfg.passes = 2;
    }
    cfg.deep = g_ramDeep;

    {
        std::lock_guard<std::mutex> lk(g_ramInfoMtx);
        int selCount = 0;
        std::wstring selNames;
        for (size_t r = 0; r < visible.size(); ++r) {
            int i = visible[r];
            if (i < 0 || i >= (int)g_ramInfo.dimms.size()) continue;
            bool chk = (i < g_dimmChecked.size()) ? g_dimmChecked[i] : true;
            if (chk) {
                selCount++;
                if (!selNames.empty()) selNames += L", ";
                selNames += g_ramInfo.dimms[i].slot.empty() ? TR(L"Module", L"Модуль") : g_ramInfo.dimms[i].slot;
            }
        }
        AppendLogLine(TR(L"Selected modules: ", L"Выбрано модулей: ") + std::to_wstring(selCount) + L"/" +
                      std::to_wstring(visible.size()) +
                      (selNames.empty() ? std::wstring() : L" (" + selNames + L")"));
        if (g_ramInfo.dimms.size() > 1)
            AppendLogLine(TR(L"Note: the controller interleaves memory across modules, so the test", L"Примечание: контроллер интерливает память между модулями, поэтому тест"));
        if (g_ramInfo.dimms.size() > 1)
            AppendLogLine(TR(L"checks the entire allocated size (spread across all DIMMs);", L"проверяет весь выделяемый объём (распределён по всем планкам);"));
        if (g_ramInfo.dimms.size() > 1)
            AppendLogLine(TR(L"exact isolation of a single DIMM in user mode is not possible.", L"точная изоляция одного DIMM в пользовательском режиме невозможна."));
    }

    AppendLogLine(TR(L"=== RAM stability test: ", L"=== Тест стабильности ОЗУ: ") + std::to_wstring(cfg.sizeBytes >> 30) +
                  TR(L" GB, passes ", L" ГБ, проходов ") + std::to_wstring(cfg.passes) +
                  (cfg.deep ? TR(L", deep mode ===", L", глубокий режим ===") : L" ==="));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);

    RamTestResult res;
    auto report = [](const std::wstring& line, double prog) -> bool {
        AppendLogLine(line);
        PostMessageW(g_hMain, WM_APP_LOG, 0, 0);
        return !g_ramCancel;
    };
    RunRamStabilityTest(cfg, report, &g_ramCancel, res);

    AppendLogLine(TR(L"— RAM test ", L"— Тест ОЗУ ") + std::wstring(res.cancelled ? TR(L"stopped", L"остановлен") : TR(L"finished", L"завершён")) +
                  TR(L": checked ", L": проверено ") + std::to_wstring(res.bytesTested >> 30) + TR(L" GB, ", L" ГБ, ") +
                  TR(L"errors found: ", L"ошибок найдено: ") + std::to_wstring(res.totalErrors));
    if (res.totalErrors > 0) {
        AppendLogLine(TR(L"!!! Memory errors detected. Failing regions (offset in test buffer):", L"!!! Обнаружены ошибки памяти. Сбойные области (смещение в тест-буфере):"));
        for (size_t i = 0; i < res.badRegions.size() && i < 20; ++i)
            AppendLogLine(L"    0x" + Hex64(res.badRegions[i].first) + L" – 0x" +
                          Hex64(res.badRegions[i].second));
        AppendLogLine(TR(L"Mapping to a specific module (DIMM): see ECC/WHEA and Event Viewer.", L"Привязка к конкретному модулю (DIMM): см. ECC/WHEA и «Просмотр событий»."));
    } else {
        AppendLogLine(TR(L"No memory errors detected — memory is stable.", L"Ошибок памяти не обнаружено — память стабильна."));
    }
    FileLogW(std::wstring(L"GUI: тест ОЗУ ") + (res.cancelled ? L"остановлен" : L"завершён") +
             L": проверено " + std::to_wstring(res.bytesTested >> 30) + L" ГБ, ошибок: " +
             std::to_wstring(res.totalErrors) +
             (res.totalErrors > 0
                 ? L" | возможные причины: нестабильность памяти, перегрев, неверный XMP/EXPO-профиль, деградация планки"
                 : std::wstring()));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);

    {
        std::lock_guard<std::mutex> lk(g_ramStatusMtx);
        g_ramStatus = res.totalErrors ? TR(L"RAM errors detected", L"Обнаружены ошибки ОЗУ") : TR(L"RAM test complete", L"Тест ОЗУ завершён");
    }
    g_ramRunning = false;
    PostMessageW(g_hMain, WM_APP_RAM_DONE, 0, 0);
}

// ---------------------------------------------------------------------------
//  Отрисовка окна
// ---------------------------------------------------------------------------
static void DrawTab(HDC hdc, const RECT& r, const std::wstring& text, bool active, bool hov) {
    COLORREF fill = active ? COL_CARD : (hov ? RGB(48, 48, 48) : RGB(38, 38, 38));
    HBRUSH b = CreateSolidBrush(fill);
    HPEN   p = CreatePen(PS_SOLID, 1, active ? COL_BORDER : RGB(38, 38, 38));
    HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
    HPEN   op = (HPEN)SelectObject(hdc, p);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, S(6), S(6));
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(b);
    DeleteObject(p);
    DrawText2(hdc, text, r, active ? g_fUiBold : g_fUi, active ? COL_TEXT : COL_TEXT2, DT_CENTER);
    if (active) {
        HBRUSH ab = CreateSolidBrush(COL_ACCENT);
        RECT bar = { r.left + S(12), r.bottom - S(3), r.right - S(12), r.bottom - S(1) };
        FillRect(hdc, &bar, ab);
        DeleteObject(ab);
    }
}

static void DrawGpuPage(HDC hdc, const RECT& cr) {
    int W = cr.right - cr.left, pad = S(20);
    int secTop = g_lay.cardArea.top - S(36);

    std::wstring secTitle = TR(L"Graphics cards", L"Видеокарты");
    DrawText2(hdc, secTitle, { pad, secTop, pad + S(140), secTop + S(28) }, g_fUiBold, COL_TEXT, DT_LEFT);
    int tw = TextWidth(hdc, secTitle, g_fUiBold);
    DrawText2(hdc, TR(L" — detected automatically: ", L" — обнаружено автоматически: ") + std::to_wstring(g_gpus.size()),
              { pad + tw, secTop, W - pad - S(130), secTop + S(28) }, g_fUi, COL_TEXT2, DT_LEFT);

    DrawButton(hdc, g_lay.btnRefresh, TR(L"Refresh", L"Обновить"), false,
               g_hover == HIT_REFRESH, false, !g_running);

    HRGN clip = CreateRectRgn(g_lay.cardArea.left, g_lay.cardArea.top,
                              g_lay.cardArea.right, g_lay.cardArea.bottom);
    SelectClipRgn(hdc, clip);
    if (g_gpus.empty()) {
        DrawText2(hdc, g_nvmlOk ? TR(L"No NVIDIA GPUs detected", L"Видеокарты NVIDIA не обнаружены")
                                : TR(L"NVML unavailable — install the NVIDIA driver", L"NVML недоступен — установите драйвер NVIDIA"),
                  g_lay.cardArea, g_fUi, COL_TEXT2, DT_CENTER);
    } else {
        for (size_t i = 0; i < g_gpus.size(); ++i) {
            const RECT& card = g_lay.cardRects[i];
            if (card.bottom < g_lay.cardArea.top || card.top > g_lay.cardArea.bottom) continue;
            bool hov = (g_hover == HIT_CARD_BASE + (int)i);
            HBRUSH b = CreateSolidBrush(hov ? COL_CARD_HOV : COL_CARD);
            HPEN   p = CreatePen(PS_SOLID, 1, COL_BORDER);
            HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
            HPEN   op = (HPEN)SelectObject(hdc, p);
            RoundRect(hdc, card.left, card.top, card.right, card.bottom, S(8), S(8));
            SelectObject(hdc, ob);
            SelectObject(hdc, op);
            DeleteObject(b);
            DeleteObject(p);

            DrawCheck(hdc, g_lay.checkRects[i], g_gpus[i].checked);
            int tx = g_lay.checkRects[i].right + S(12);
            DrawText2(hdc, g_gpus[i].name,
                      { tx, card.top + S(8), card.right - S(12), card.top + S(30) },
                      g_fUiBold, COL_TEXT, DT_LEFT);
            std::wstring sub = g_gpus[i].arch + L"  •  VRAM " + Num2(g_gpus[i].vramGiB) +
                               L" GiB  •  GPU #" + std::to_wstring(g_gpus[i].index) +
                               (g_driverVer.empty() ? std::wstring() : TR(L"  •  driver ", L"  •  драйвер ") + g_driverVer);
            DrawText2(hdc, sub,
                      { tx, card.top + S(30), card.right - S(12), card.top + S(50) },
                      g_fSmall, COL_TEXT2, DT_LEFT);
        }
    }
    {
        HRGN full = CreateRectRgn(0, 0, cr.right, cr.bottom);
        SelectClipRgn(hdc, full);
        DeleteObject(full);
    }
    DeleteObject(clip);

    int optTop = g_lay.cardArea.bottom + S(10);
    std::wstring optTitle = TR(L"Parameters", L"Параметры");
    int plw = TextWidth(hdc, optTitle, g_fUiBold);
    DrawText2(hdc, optTitle, { pad, optTop, pad + plw + S(6), optTop + S(44) },
              g_fUiBold, COL_TEXT, DT_LEFT);
    DrawCheck(hdc, g_lay.quickCheck, g_quick);
    std::wstring quickLbl = TR(L"Quick test (~10 s)", L"Быстрый тест (~10 с)");
    int qw = TextWidth(hdc, quickLbl, g_fUi);
    DrawText2(hdc, quickLbl,
              { g_lay.quickCheck.right + S(8), optTop,
                g_lay.quickCheck.right + S(8) + qw + S(6), optTop + S(44) },
              g_fUi, COL_TEXT, DT_LEFT);

    DrawText2(hdc, TR(L"Stress, s:", L"Стресс, с:"), g_lay.lblSec, g_fUi, COL_TEXT2, DT_RIGHT);
    DrawText2(hdc, TR(L"VRAM cycles:", L"Циклы VRAM:"), g_lay.lblCyc, g_fUi, COL_TEXT2, DT_RIGHT);

    {
        HPEN   p  = CreatePen(PS_SOLID, 1, RGB(72, 72, 72));
        HBRUSH nb = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN   op = (HPEN)SelectObject(hdc, p);
        RoundRect(hdc, g_lay.editSec.left - 1, g_lay.editSec.top - 1,
                  g_lay.editSec.right + 1, g_lay.editSec.bottom + 1, S(5), S(5));
        RoundRect(hdc, g_lay.editCyc.left - 1, g_lay.editCyc.top - 1,
                  g_lay.editCyc.right + 1, g_lay.editCyc.bottom + 1, S(5), S(5));
        SelectObject(hdc, nb);
        SelectObject(hdc, op);
        DeleteObject(p);
    }

    DrawButton(hdc, g_lay.btnRun, TR(L"Run test", L"Запустить тест"), true,
               g_hover == HIT_RUN && !g_running, g_btnDown, !g_running);
    DrawButton(hdc, g_lay.btnStop, TR(L"Stop", L"Стоп"), false,
               g_hover == HIT_STOP && g_running, false, g_running);
    std::wstring status;
    {
        std::lock_guard<std::mutex> lk(g_statusMtx);
        status = g_status;
    }
    // очищаем фон статусной строки: статус меняется между кадрами, а PaintWindow
    // не стирает старую подложку (InvalidateRect с FALSE) — без этого затравки
    // старых строк остаются под новым текстом (артефакты возле кнопки Stop).
    FillRect(hdc, &g_lay.statusRect, g_brushBg);
    DrawText2(hdc, status, g_lay.statusRect, g_fUi, COL_TEXT2, DT_LEFT);
}

static void DrawPcPage(HDC hdc, const RECT& cr) {
    int W = cr.right - cr.left, pad = S(20);

    DrawText2(hdc, TR(L"PC check", L"Проверка ПК"), g_lay.pcTitleRect, g_fUiBold, COL_TEXT, DT_LEFT);
    DrawText2(hdc, TR(L"Battery wear, disk SMART status and devices presence — quick hardware screen for buying and selling used PCs. Results appear in the log below.",
                      L"Износ батареи, состояние диска (SMART) и наличие устройств — быстрый hardware-скрин перед покупкой/продажей б/у ПК. Результаты — в журнале ниже."),
              g_lay.pcDescRect, g_fUi, COL_TEXT2, DT_LEFT);

    DrawButton(hdc, g_lay.pcBatt, TR(L"Battery", L"Батарея"), false,
               g_hover == HIT_PC_BATT, false, true);
    DrawButton(hdc, g_lay.pcDisk, TR(L"Disk (SMART)", L"Диск (SMART)"), false,
               g_hover == HIT_PC_DISK, false, true);
    DrawButton(hdc, g_lay.pcDev, TR(L"Devices", L"Устройства"), false,
               g_hover == HIT_PC_DEV, false, true);
    DrawButton(hdc, g_lay.pcAll, TR(L"Full PC check", L"Полная проверка ПК"), true,
               g_hover == HIT_PC_ALL, false, true);

    std::wstring st;
    {
        std::lock_guard<std::mutex> lk(g_pcStatusMtx);
        st = g_pcStatus;
    }
    FillRect(hdc, &g_lay.pcStatusRect, g_brushBg);
    DrawText2(hdc, st, g_lay.pcStatusRect, g_fUi, COL_TEXT2, DT_LEFT);
    (void)W;
}

static void DrawRamPage(HDC hdc, const RECT& cr) {
    int W = cr.right - cr.left, pad = S(20);

    // информационная панель
    {
        HBRUSH b = CreateSolidBrush(COL_CARD);
        HPEN   p = CreatePen(PS_SOLID, 1, COL_BORDER);
        HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
        HPEN   op = (HPEN)SelectObject(hdc, p);
        RoundRect(hdc, g_lay.ramInfoArea.left, g_lay.ramInfoArea.top,
                  g_lay.ramInfoArea.right, g_lay.ramInfoArea.bottom, S(8), S(8));
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(b);
        DeleteObject(p);
    }

    DrawText2(hdc, TR(L"Memory information", L"Информация о памяти"),
              { g_lay.ramInfoArea.left + S(16), g_lay.ramInfoArea.top + S(10),
                g_lay.ramInfoArea.left + S(320), g_lay.ramInfoArea.top + S(34) },
              g_fUiBold, COL_TEXT, DT_LEFT);

    std::lock_guard<std::mutex> ramLk(g_ramInfoMtx); // защита g_ramInfo/g_eccStatus от воркера
    if (!g_ramInfoLoaded) {
        DrawText2(hdc, g_ramInfoLoading ? TR(L"Loading memory information…", L"Загрузка информации о памяти…")
                                        : TR(L"Loading information…", L"Информация загружается…"),
                  { g_lay.ramInfoArea.left, g_lay.ramInfoArea.top + S(44),
                    g_lay.ramInfoArea.right, g_lay.ramInfoArea.top + S(80) },
                  g_fUi, COL_TEXT2, DT_CENTER);
    } else {
        unsigned long long visBytes = 0;
        for (size_t r = 0; r < g_ramVisible.size(); ++r) {
            int idx = g_ramVisible[r];
            if (idx >= 0 && idx < (int)g_ramInfo.dimms.size())
                visBytes += g_ramInfo.dimms[idx].capacityBytes;
        }
        std::wstring hdr;
        if (g_tab == 2) {
            hdr = TR(L"DDR3 modules: ", L"DDR3 модулей: ") + std::to_wstring(g_ramVisible.size());
            if (!g_ramVisible.empty())
                hdr += TR(L"  •  DDR3 capacity: ", L"  •  Объём DDR3: ") + FmtGiB(visBytes) + TR(L" GB", L" ГБ");
        } else {
            hdr = TR(L"Modules installed: ", L"Установлено модулей: ") + std::to_wstring(g_ramInfo.dimms.size()) +
                  TR(L"  •  Total: ", L"  •  Всего: ") + FmtGiB(g_ramInfo.totalBytes) + TR(L" GB  •  Available: ", L" ГБ  •  Доступно: ") +
                  FmtGiB(g_ramInfo.availBytes) + TR(L" GB", L" ГБ");
        }
        DrawText2(hdc, hdr, g_lay.ramCountRect, g_fUi, COL_TEXT2, DT_RIGHT);

        if (g_tab == 2 && g_ramVisible.empty()) {
            DrawText2(hdc, TR(L"No DDR3 modules detected", L"DDR3 модули не обнаружены"),
                      { g_lay.ramInfoArea.left + S(16), g_lay.ramInfoArea.top + S(44),
                        g_lay.ramInfoArea.right - S(16), g_lay.ramInfoArea.top + S(80) },
                      g_fUi, COL_TEXT2, DT_LEFT);
        } else {

            for (size_t r = 0; r < g_ramVisible.size() && r < g_lay.ramDimmRects.size(); ++r) {
                int i = g_ramVisible[r];
                if (i < 0 || i >= (int)g_ramInfo.dimms.size()) continue;
                const DimmInfo& d = g_ramInfo.dimms[i];
                bool chk = (i < g_dimmChecked.size()) ? g_dimmChecked[i] : true;
                DrawCheck(hdc, g_lay.ramDimmCheckRects[r], chk);
                std::wstring line = (d.slot.empty() ? TR(L"Module", L"Модуль") : d.slot) + L"  —  " + d.typeName +
                    L",  " + FmtGiB(d.capacityBytes) + TR(L" GB,  ", L" ГБ,  ") + std::to_wstring(d.speedMHz) + TR(L" MHz", L" МГц") +
                    L",  ECC: " + (d.ecc ? TR(L"yes", L"да") : TR(L"no", L"нет"));
                if (!d.manufacturer.empty())
                    line += L",  " + d.manufacturer + (d.manufacturerInferred ? TR(L" (by part number)", L" (по парт-номеру)") : std::wstring());
                if (!d.partNumber.empty())
                    line += L",  PN: " + d.partNumber;
                DrawText2(hdc, line, g_lay.ramDimmRects[r], g_fUi, COL_TEXT, DT_LEFT);
            }
        }

        std::wstring ecc;
        if (!g_eccStatus.wheaQueryOk) {
            ecc = L"ECC: " + std::wstring(g_eccStatus.hasEccCapable ? TR(L"supported", L"поддерживается") : TR(L"not detected", L"не обнаружен")) +
                  TR(L"  (WHEA log unavailable)", L"  (журнал WHEA недоступен)");
        } else {
            ecc = L"ECC: " + std::wstring(g_eccStatus.hasEccCapable ? TR(L"supported by modules", L"поддерживается модулями") : TR(L"not detected", L"не обнаружен")) +
                  TR(L"  •  hardware errors (WHEA) in log: ", L"  •  аппаратных ошибок (WHEA) в журнале: ") + std::to_wstring(g_eccStatus.wheaEvents);
        }
        DrawText2(hdc, ecc, g_lay.ramEccRect, g_fUi, COL_TEXT2, DT_LEFT);
    }

    // контролы
    DrawText2(hdc, TR(L"Test size, GB:", L"Размер теста, ГБ:"), g_lay.lblRamSize, g_fUi, COL_TEXT2, DT_RIGHT);
    DrawText2(hdc, TR(L"Passes:", L"Проходов:"), g_lay.lblRamPasses, g_fUi, COL_TEXT2, DT_RIGHT);
    DrawCheck(hdc, g_lay.ramDeepCheck, g_ramDeep);
    DrawText2(hdc, TR(L"Deep (walking bits)", L"Глубокий (walking bits)"),
              { g_lay.ramDeepCheck.right + S(8), g_lay.ramDeepCheck.top,
                g_lay.ramDeepCheck.right + S(220), g_lay.ramDeepCheck.bottom },
              g_fUi, COL_TEXT, DT_LEFT);

    {
        HPEN   p  = CreatePen(PS_SOLID, 1, RGB(72, 72, 72));
        HBRUSH nb = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN   op = (HPEN)SelectObject(hdc, p);
        RoundRect(hdc, g_lay.editRamSize.left - 1, g_lay.editRamSize.top - 1,
                  g_lay.editRamSize.right + 1, g_lay.editRamSize.bottom + 1, S(5), S(5));
        RoundRect(hdc, g_lay.editRamPasses.left - 1, g_lay.editRamPasses.top - 1,
                  g_lay.editRamPasses.right + 1, g_lay.editRamPasses.bottom + 1, S(5), S(5));
        SelectObject(hdc, nb);
        SelectObject(hdc, op);
        DeleteObject(p);
    }

    DrawButton(hdc, g_lay.btnRamRun, TR(L"RAM stability test", L"Тест стабильности ОЗУ"), true,
               g_hover == HIT_RAM_RUN && !g_ramRunning, g_btnDown, !g_ramRunning);
    DrawButton(hdc, g_lay.btnRamStop, TR(L"Stop", L"Стоп"), false,
               g_hover == HIT_RAM_STOP && g_ramRunning, false, g_ramRunning);
    std::wstring status;
    {
        std::lock_guard<std::mutex> lk(g_ramStatusMtx);
        status = g_ramStatus;
    }
    FillRect(hdc, &g_lay.ramStatusRect, g_brushBg); // см. комментарий в DrawGpuPage
    DrawText2(hdc, status, g_lay.ramStatusRect, g_fUi, COL_TEXT2, DT_LEFT);
}

static void PaintWindow(HWND hWnd, HDC hdc) {
    RECT cr;
    GetClientRect(hWnd, &cr);
    if (g_dwriteReady && g_d2dcntx) {
        if (FAILED(g_d2dcntx->BindDC(hdc, &cr)))
            g_dwriteReady = false;   // не удалось привязать к DC — откат на GDI
    }
    int W = cr.right - cr.left, H = cr.bottom - cr.top;
    int pad = S(20);
    int y = pad;

    // Заголовок: крупный, полужирный — чёткий рендеринг (без посимвольного трекинга)
    int titleY = y + S(2);
    DrawText2(hdc, L"PC-check", { pad, titleY, W - pad, titleY + S(30) }, g_fTitle, COL_TEXT, DT_LEFT);
    int titleW = TextWidth(hdc, L"PC-check", g_fTitle);
    // Бейдж версии — аккуратная «пилюля»
    {
        std::wstring ver = L"1.6";
        int verW = TextWidth(hdc, ver, g_fUi);
        RECT pill = { pad + titleW + S(10), titleY + S(5),
                      pad + titleW + S(10) + verW + S(16), titleY + S(5) + S(20) };
        HBRUSH pb = CreateSolidBrush(RGB(52, 52, 52));
        HPEN   pp = CreatePen(PS_SOLID, 1, RGB(72, 72, 72));
        HBRUSH ob = (HBRUSH)SelectObject(hdc, pb);
        HPEN   op = (HPEN)SelectObject(hdc, pp);
        RoundRect(hdc, pill.left, pill.top, pill.right, pill.bottom, S(10), S(10));
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(pb);
        DeleteObject(pp);
        DrawText2(hdc, ver, pill, g_fUi, COL_TEXT2, DT_CENTER);
    }
    // кнопка переключения языка (справа в строке заголовка)
    DrawButton(hdc, g_lay.langBtn, (g_lang == 0) ? L"RU" : L"EN", false,
               g_hover == HIT_LANG, false, true);
    y += S(34);
    DrawText2(hdc, TR(L"GPU, VRAM & RAM diagnostics — NVIDIA Pascal → Blackwell, DDR3 → DDR5",
                      L"Диагностика GPU, VRAM и ОЗУ — NVIDIA Pascal → Blackwell, DDR3 → DDR5"),
              { pad, y, W - pad, y + S(20) }, g_fUi, COL_TEXT2, DT_LEFT);

    DrawTab(hdc, g_lay.tabGpu, TR(L"GPU & VRAM", L"GPU и VRAM"), g_tab == 0, g_hover == HIT_TAB_GPU);
    DrawTab(hdc, g_lay.tabRam, TR(L"RAM (DDR4–DDR5)", L"ОЗУ (DDR4–DDR5)"), g_tab == 1, g_hover == HIT_TAB_RAM);
    DrawTab(hdc, g_lay.tabDdr3, TR(L"RAM DDR3", L"ОЗУ DDR3"), g_tab == 2, g_hover == HIT_TAB_DDR3);
    DrawTab(hdc, g_lay.tabPc, TR(L"PC check", L"Проверка ПК"), g_tab == 3, g_hover == HIT_TAB_PC);

    if (g_tab == 0)      DrawGpuPage(hdc, cr);
    else if (g_tab == 3) DrawPcPage(hdc, cr);
    else                 DrawRamPage(hdc, cr);

    // рамка панели лога (общая для вкладок)
    {
        HPEN   p  = CreatePen(PS_SOLID, 1, COL_BORDER);
        HBRUSH nb = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN   op = (HPEN)SelectObject(hdc, p);
        RoundRect(hdc, g_lay.logArea.left, g_lay.logArea.top,
                  g_lay.logArea.right, g_lay.logArea.bottom, S(8), S(8));
        SelectObject(hdc, nb);
        SelectObject(hdc, op);
        DeleteObject(p);
    }
}

// ---------------------------------------------------------------------------
//  Window procedure
// ---------------------------------------------------------------------------
static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        // DPI этого окна
        typedef UINT(WINAPI* PGDFW)(HWND);
        PGDFW f = (PGDFW)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
        if (f) {
            UINT d = f(hWnd);
            if (d > 0) g_dpi = (int)d;
        }
        g_brushBg    = CreateSolidBrush(COL_BG);
        g_brushInput = CreateSolidBrush(COL_INPUT);
        RecreateFonts();
        // D2D/DWrite-рендеринг отключён: при композите в GDI-DC часть меток
        // даёт удвоение глифов. Текст рисуем через GDI (чисто и надёжно).
        // InitDWrite();

        g_hEditSec = CreateWindowExW(0, L"EDIT", L"45",
            WS_CHILD | WS_VISIBLE | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
            0, 0, S(56), S(26), hWnd, nullptr, g_hInst, nullptr);
        g_hEditCyc = CreateWindowExW(0, L"EDIT", L"2",
            WS_CHILD | WS_VISIBLE | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
            0, 0, S(56), S(26), hWnd, nullptr, g_hInst, nullptr);
        g_hEditRamSize = CreateWindowExW(0, L"EDIT", L"4",
            WS_CHILD | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
            0, 0, S(56), S(26), hWnd, nullptr, g_hInst, nullptr);
        g_hEditRamPasses = CreateWindowExW(0, L"EDIT", L"2",
            WS_CHILD | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
            0, 0, S(56), S(26), hWnd, nullptr, g_hInst, nullptr);
        g_hLog = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
            0, 0, S(300), S(120), hWnd, nullptr, g_hInst, nullptr);
        SendMessageW(g_hLog, EM_SETSEL, 0, 0);
        // тёмный скроллбар стандартных контролов (Win10/11)
        typedef HRESULT(WINAPI* SBT)(HWND, PCWSTR, PCWSTR);
        HMODULE hUxt = LoadLibraryW(L"uxtheme.dll");
        if (hUxt) {
            SBT st = (SBT)(void*)GetProcAddress(hUxt, "SetWindowTheme");
            if (st) st(g_hLog, L"DarkMode_Explorer", nullptr);
        }
        ApplyControlFonts();

        // масштаб окна под DPI
        SetWindowPos(hWnd, nullptr, 0, 0, S(1020), S(700), SWP_NOMOVE | SWP_NOZORDER);

        RescanGpus();
        DoLayout();
        FileLogW(L"GUI: оболочка запущена, версия 1.6");
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_INPUT);
        return (LRESULT)g_brushInput;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, COL_TEXT);
        SetBkColor(hdc, COL_INPUT);
        return (LRESULT)g_brushInput;
    }
    case WM_ERASEBKGND: {
        RECT cr;
        GetClientRect(hWnd, &cr);
        FillRect((HDC)wParam, &cr, g_brushBg);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        PaintWindow(hWnd, hdc);
        EndPaint(hWnd, &ps);
        return 0;
    }
    case WM_SIZE:
        DoLayout();
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        g_dpi = LOWORD(wParam);
        RecreateFonts();
        RecreateDCRenderTarget();
        ApplyControlFonts();
        const RECT* pr = (const RECT*)lParam;
        SetWindowPos(hWnd, nullptr, pr->left, pr->top, pr->right - pr->left,
                     pr->bottom - pr->top, SWP_NOZORDER);
        DoLayout();
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        mmi->ptMinTrackSize.x = S(760);
        mmi->ptMinTrackSize.y = S(540);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        int h = HIT_NONE;
        if (PtInRect(&g_lay.langBtn, pt))     h = HIT_LANG;
        else if (PtInRect(&g_lay.tabGpu, pt)) h = HIT_TAB_GPU;
        else if (PtInRect(&g_lay.tabRam, pt)) h = HIT_TAB_RAM;
        else if (PtInRect(&g_lay.tabDdr3, pt)) h = HIT_TAB_DDR3;
        else if (PtInRect(&g_lay.tabPc, pt))   h = HIT_TAB_PC;
        else if (g_tab == 0) {
            if (PtInRect(&g_lay.btnRun, pt)) h = HIT_RUN;
            else if (PtInRect(&g_lay.btnStop, pt)) h = HIT_STOP;
            else if (PtInRect(&g_lay.btnRefresh, pt)) h = HIT_REFRESH;
            else if (PtInRect(&g_lay.quickCheck, pt)) h = HIT_QUICK;
            else if (PtInRect(&g_lay.cardArea, pt)) {
                for (size_t i = 0; i < g_lay.cardRects.size(); ++i)
                    if (PtInRect(&g_lay.cardRects[i], pt)) { h = HIT_CARD_BASE + (int)i; break; }
            }
        } else if (g_tab == 3) {
            if (PtInRect(&g_lay.pcBatt, pt)) h = HIT_PC_BATT;
            else if (PtInRect(&g_lay.pcDisk, pt)) h = HIT_PC_DISK;
            else if (PtInRect(&g_lay.pcDev, pt))  h = HIT_PC_DEV;
            else if (PtInRect(&g_lay.pcAll, pt))  h = HIT_PC_ALL;
        } else {
            if (PtInRect(&g_lay.btnRamRun, pt))    h = HIT_RAM_RUN;
            else if (PtInRect(&g_lay.btnRamStop, pt)) h = HIT_RAM_STOP;
            else if (PtInRect(&g_lay.ramDeepCheck, pt)) h = HIT_RAM_DEEP;
            else {
                for (size_t i = 0; i < g_lay.ramDimmCheckRects.size(); ++i)
                    if (PtInRect(&g_lay.ramDimmCheckRects[i], pt) ||
                        PtInRect(&g_lay.ramDimmRects[i], pt)) { h = HIT_DIMM_BASE + (int)i; break; }
            }
        }
        if (h != g_hover) {
            g_hover = h;
            InvalidateRect(hWnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_SETCURSOR: {
        bool clickable = false;
        if (g_hover == HIT_TAB_GPU || g_hover == HIT_TAB_RAM || g_hover == HIT_TAB_DDR3 ||
            g_hover == HIT_TAB_PC || g_hover == HIT_LANG) {
            clickable = true; // вкладки и кнопка языка нажимаются всегда
        } else if (g_hover != HIT_NONE) {
            if (g_tab == 0)
                clickable = g_running ? (g_hover == HIT_STOP)
                                      : (g_hover == HIT_RUN || g_hover == HIT_REFRESH ||
                                         g_hover == HIT_QUICK || g_hover >= HIT_CARD_BASE);
            else if (g_tab == 3)
                clickable = true; // проверки ПК всегда нажимаются
            else
                clickable = g_ramRunning ? (g_hover == HIT_RAM_STOP)
                                         : (g_hover == HIT_RAM_RUN || g_hover == HIT_RAM_DEEP ||
                                            g_hover >= HIT_DIMM_BASE);
        }
        if (LOWORD(lParam) == HTCLIENT && clickable) {
            SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_HAND));
            return TRUE;
        }
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
    case WM_LBUTTONDOWN:
        if (!g_running && g_hover == HIT_RUN) {
            g_btnDown = true;
            InvalidateRect(hWnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        bool wasDown = g_btnDown;
        g_btnDown = false;
        InvalidateRect(hWnd, nullptr, FALSE);

        // вкладки доступны всегда (даже во время теста GPU)
        if (PtInRect(&g_lay.tabGpu, pt) && g_tab != 0) {
            g_tab = 0; DoLayout(); InvalidateRect(hWnd, nullptr, FALSE); return 0;
        }
        if (PtInRect(&g_lay.tabRam, pt) && g_tab != 1) {
            g_tab = 1; DoLayout(); InvalidateRect(hWnd, nullptr, FALSE);
            if (!g_ramInfoLoaded && !g_ramInfoLoading)
                std::thread(RamInfoLoader).detach();
            return 0;
        }
        if (PtInRect(&g_lay.tabDdr3, pt) && g_tab != 2) {
            g_tab = 2; DoLayout(); InvalidateRect(hWnd, nullptr, FALSE);
            if (!g_ramInfoLoaded && !g_ramInfoLoading)
                std::thread(RamInfoLoader).detach();
            return 0;
        }
        if (PtInRect(&g_lay.tabPc, pt) && g_tab != 3) {
            g_tab = 3; DoLayout(); InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        }

        // переключатель языка (EN <-> RU)
        if (PtInRect(&g_lay.langBtn, pt)) {
            g_lang = (g_lang == 0) ? 1 : 0;
            if (!g_running)
                SetStatus(g_gpus.empty()
                    ? TR(L"No NVIDIA GPUs detected", L"Видеокарты NVIDIA не обнаружены")
                    : TR(L"Ready — select GPUs and press the Run test button.", L"Готов к тесту — выберите карты и нажмите «Запустить тест»."));
            if (!g_ramRunning) {
                std::lock_guard<std::mutex> lk(g_ramStatusMtx);
                g_ramStatus = g_ramInfoLoaded
                    ? TR(L"Memory info loaded", L"Информация о памяти загружена")
                    : TR(L"RAM test ready", L"Готово к тесту ОЗУ");
            }
            SetWindowTextW(hWnd, g_lang == 0
                ? L"PC-check — GPU, VRAM & RAM diagnostics (NVIDIA Pascal → Blackwell, DDR3 → DDR5)"
                : L"PC-check — диагностика GPU, VRAM и ОЗУ (NVIDIA Pascal → Blackwell, DDR3 → DDR5)");
            DoLayout();
            InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        }

        if (g_tab == 3) {
            // проверки «Проверка ПК» — быстрые, выполняются в фоне, чтобы не блокировать UI
            if (PtInRect(&g_lay.pcBatt, pt)) { SetPcStatus(TR(L"Battery check…", L"Проверка батареи…")); std::thread(PcCheckBattery).detach(); InvalidateRect(hWnd, nullptr, FALSE); return 0; }
            if (PtInRect(&g_lay.pcDisk, pt)) { SetPcStatus(TR(L"Disk check…", L"Проверка диска…"));     std::thread(PcCheckDisk).detach();    InvalidateRect(hWnd, nullptr, FALSE); return 0; }
            if (PtInRect(&g_lay.pcDev, pt))  { SetPcStatus(TR(L"Device check…", L"Проверка устройств…")); std::thread(PcCheckDevices).detach();  InvalidateRect(hWnd, nullptr, FALSE); return 0; }
            if (PtInRect(&g_lay.pcAll, pt))  { SetPcStatus(TR(L"Full PC check…", L"Полная проверка ПК…")); std::thread(PcCheckAll).detach();     InvalidateRect(hWnd, nullptr, FALSE); return 0; }
            return 0;
        }

        if (g_tab == 0) {
            // Остановить тест GPU
            if (g_running && PtInRect(&g_lay.btnStop, pt)) {
                g_gpuStop = true;
                {
                    std::lock_guard<std::mutex> lk(g_childMtx);
                    if (g_childProc) TerminateProcess(g_childProc, 1);
                }
                FileLogW(L"GUI: тест GPU остановлен пользователем (кнопка Стоп)");
                SetStatus(TR(L"Stopping GPU test…", L"Остановка теста GPU…"));
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            if (g_running) return 0;
            if (wasDown && PtInRect(&g_lay.btnRun, pt)) {
                if (g_gpus.empty()) { SetStatus(TR(L"No GPUs detected", L"Видеокарты не обнаружены")); return 0; }
                RunArgs ra;
                for (auto& g : g_gpus) if (g.checked) ra.sel.push_back({ g.index, g.name });
                if (ra.sel.empty()) { SetStatus(TR(L"Check at least one GPU", L"Отметьте галочкой хотя бы одну видеокарту")); return 0; }
                ra.quick = g_quick;
                wchar_t tb[32] = {};
                GetWindowTextW(g_hEditSec, tb, 32);
                long v = wcstol(tb, nullptr, 10);
                ra.sec = (int)std::max(1L, std::min(100000L, v));
                GetWindowTextW(g_hEditCyc, tb, 32);
                v = wcstol(tb, nullptr, 10);
                ra.cyc = (int)std::max(1L, std::min(100L, v));
                g_running = true;
                SetStatus(TR(L"Starting…", L"Запуск…"));
                std::thread(RunWorker, ra).detach();
                return 0;
            }
            if (PtInRect(&g_lay.btnRefresh, pt)) {
                RescanGpus();
                DoLayout();
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&g_lay.quickCheck, pt)) {
                g_quick = !g_quick;
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&g_lay.cardArea, pt)) {
                for (size_t i = 0; i < g_lay.cardRects.size(); ++i)
                    if (PtInRect(&g_lay.cardRects[i], pt)) {
                        g_gpus[i].checked = !g_gpus[i].checked;
                        InvalidateRect(hWnd, nullptr, FALSE);
                        return 0;
                    }
            }
        } else {
            // Остановить тест ОЗУ
            if (g_ramRunning && PtInRect(&g_lay.btnRamStop, pt)) {
                g_ramCancel = true;
                FileLogW(L"GUI: тест ОЗУ остановлен пользователем (кнопка Стоп)");
                { std::lock_guard<std::mutex> lk(g_ramStatusMtx); g_ramStatus = TR(L"Stopping test…", L"Остановка теста…"); }
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&g_lay.btnRamRun, pt)) {
                if (!g_ramRunning && !g_running) {
                    std::vector<int> visSnapshot;
                    bool noDdr3 = false;
                    bool anySelected = true;
                    {
                        std::lock_guard<std::mutex> lk(g_ramInfoMtx);
                        visSnapshot = g_ramVisible;
                        if (g_tab == 2 && g_ramInfoLoaded && g_ramVisible.empty())
                            noDdr3 = true;
                        else if (!g_ramInfo.dimms.empty()) {
                            anySelected = false;
                            for (size_t r = 0; r < g_ramVisible.size(); ++r) {
                                int idx = g_ramVisible[r];
                                if (idx >= 0 && idx < (int)g_dimmChecked.size() && g_dimmChecked[idx])
                                    { anySelected = true; break; }
                            }
                        }
                    }
                    if (noDdr3) {
                        { std::lock_guard<std::mutex> lk(g_ramStatusMtx);
                          g_ramStatus = TR(L"No DDR3 modules detected", L"DDR3 модули не обнаружены"); }
                        InvalidateRect(hWnd, nullptr, FALSE);
                        return 0;
                    }
                    if (!anySelected) {
                        { std::lock_guard<std::mutex> lk(g_ramStatusMtx);
                          g_ramStatus = TR(L"Check at least one memory module", L"Отметьте галочкой хотя бы один модуль памяти"); }
                        InvalidateRect(hWnd, nullptr, FALSE);
                        return 0;
                    }
                    g_ramRunning = true;
                    { std::lock_guard<std::mutex> lk(g_ramStatusMtx); g_ramStatus = TR(L"RAM test started…", L"Тест ОЗУ запущен…"); }
                    std::thread(RamWorker, visSnapshot).detach();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            }
            if (PtInRect(&g_lay.ramDeepCheck, pt)) {
                g_ramDeep = !g_ramDeep;
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            // переключение выбора планок (строка списка → реальный индекс планки)
            for (size_t r = 0; r < g_lay.ramDimmCheckRects.size(); ++r) {
                if (PtInRect(&g_lay.ramDimmCheckRects[r], pt) ||
                    PtInRect(&g_lay.ramDimmRects[r], pt)) {
                    int idx = (r < g_ramVisible.size()) ? g_ramVisible[r] : -1;
                    if (idx >= 0 && idx < (int)g_dimmChecked.size()) {
                        std::lock_guard<std::mutex> lk(g_ramInfoMtx);
                        g_dimmChecked[idx] = !g_dimmChecked[idx];
                    }
                    InvalidateRect(hWnd, nullptr, FALSE);
                    return 0;
                }
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (PtInRect(&g_lay.cardArea, pt)) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            int cardStep = S(58) + S(8);
            int total = (int)g_gpus.size() * cardStep;
            int vis = g_lay.cardArea.bottom - g_lay.cardArea.top;
            int maxScroll = std::max(0, total - vis);
            g_scroll = std::max(0, std::min(maxScroll, g_scroll - (delta / 120) * S(66)));
            InvalidateRect(hWnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_APP_STATUS:
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    case WM_APP_LOG: {
        std::wstring add;
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_logShown < g_logBuf.size()) {
                add.assign(g_logBuf, g_logShown, std::wstring::npos);
                g_logShown = g_logBuf.size();
            }
        }
        if (!add.empty() && g_hLog) {
            int len = GetWindowTextLengthW(g_hLog);
            SendMessageW(g_hLog, EM_SETSEL, len, len);
            SendMessageW(g_hLog, EM_REPLACESEL, FALSE, (LPARAM)add.c_str());
            SendMessageW(g_hLog, EM_SETSEL, len + (int)add.size(), len + (int)add.size());
            SendMessageW(g_hLog, EM_SCROLLCARET, 0, 0);
        }
        return 0;
    }
    case WM_APP_DONE:
        g_running = false;
        SetStatus(TR(L"Done", L"Готово"));
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    case WM_APP_RAM_DONE:
        g_ramRunning = false;
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    case WM_APP_RAM_INFO:
        DoLayout(); // число планок изменилось — пересчитать раскладку
        InvalidateRect(hWnd, nullptr, FALSE);
        return 0;
    case WM_DESTROY:
        g_ramCancel = true;
        if (g_running) {
            std::lock_guard<std::mutex> lk(g_childMtx);
            if (g_childProc) TerminateProcess(g_childProc, 1);
        }
        if (g_nvml.shutdown) g_nvml.shutdown();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
//  WinMain
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    g_hInst = hInst;

    // DPI-awareness: PerMonitorV2, если доступно
    typedef BOOL(WINAPI* PDA)(DPI_AWARENESS_CONTEXT);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    PDA pda = (PDA)(void*)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
    if (pda) pda((DPI_AWARENESS_CONTEXT)-4);
    else     SetProcessDPIAware();

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = nullptr; // фон рисуем сами
    wc.lpszClassName = L"GPUTestGuiWnd";
    wc.hIcon         = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    RegisterClassExW(&wc);

    g_hMain = CreateWindowExW(0, wc.lpszClassName,
        L"PC-check — GPU, VRAM & RAM diagnostics (NVIDIA Pascal → Blackwell, DDR3 → DDR5)",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1020, 700,
        nullptr, nullptr, hInst, nullptr);
    if (!g_hMain) return 1;

    // тёмный заголовок (Win11) + Mica-фон, если поддерживается
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hMain, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    DwmSetWindowAttribute(g_hMain, 19, &dark, sizeof(dark)); // старые сборки Win10
    int backdrop = 2; // DWMSBT_MAINWINDOW (Mica)
    DwmSetWindowAttribute(g_hMain, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdrop, sizeof(backdrop));

    ShowWindow(g_hMain, SW_SHOW);
    UpdateWindow(g_hMain);

    EnsureEngine(); // заранее распаковать встроенный движок в %TEMP%\GPUTest



    AppendLogLine(TR(L"Welcome to PC-check. Tabs: «GPU & VRAM» — GPU test, «RAM (DDR4–DDR5)» and «RAM DDR3» — memory test, «PC check» — battery/disk/devices. Press «Run test».",
                     L"Добро пожаловать в PC-check. Вкладки: «GPU и VRAM» — тест видеокарт, «ОЗУ (DDR4–DDR5)» и «ОЗУ DDR3» — тест памяти, «Проверка ПК» — батарея/диск/устройства. Нажмите «Запустить тест»."));
    PostMessageW(g_hMain, WM_APP_LOG, 0, 0);

    // фоновая загрузка информации о планках ОЗУ — вкладка «ОЗУ» готова сразу
    std::thread(RamInfoLoader).detach();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return (int)m.wParam;
}