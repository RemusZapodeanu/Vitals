// RemeyMonitor: temperatures, clocks, power and fans of this PC in one list, with recording. No updater.
#include "sensors.h"

#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#define SECURITY_WIN32
#include <security.h>
#include <stdio.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>

#include "resource.h"

namespace {

const wchar_t kName[] = L"RemeyMonitor";
const wchar_t kSettingsKey[] = L"Software\\RemeyMonitor";

// Sizes in 96-dpi units.
const float kWidth = 540, kDefaultHeight = 1040, kMinHeight = 260;
const float kHeader = 52, kColumns = 24, kDevice = 30, kRow = 22, kFooter = 28, kGap = 8;
const float kValue = 82;  // width of each of the Acum, Min and Max columns

const UINT WM_TRAY = WM_APP + 1, WM_SHOW_REQUEST = WM_APP + 2, WM_QUIT_REQUEST = WM_APP + 3, WM_SAMPLE = WM_APP + 4;
const int kHotkey = 1;

const UINT_PTR kTrayTimer = 1;
const BYTE kOpacity = 246;  // a little of what is behind shows through
const int kFadeMs = 130;    // the window eases in over this long

enum { MENU_OPEN = 1, MENU_AUTOSTART, MENU_LOGS, MENU_EXIT };

struct Reading {
    double value = NAN, low = NAN, high = NAN;
};

// Shared with the sampling thread
std::mutex g_lock;
std::vector<Sensor> g_sensors;  // what exists; filled once
std::vector<Reading> g_readings;
std::wstring g_problem;
std::atomic<bool> g_record, g_reset, g_visible, g_quit;
std::atomic<bool> g_recordError;  // the last recording could not be written
HANDLE g_wake;

// The window
HINSTANCE g_instance;
HWND g_window;
UINT g_taskbarCreated;
UINT g_dpi = 96;
float g_scroll, g_contentHeight;
std::set<std::wstring> g_expanded;  // devices showing their detail rows
ULONGLONG g_recordStart, g_deactivated;
D2D1_RECT_F g_recordButton, g_resetButton, g_closeButton;
struct Heading {
    D2D1_RECT_F area;
    std::wstring device;
};
std::vector<Heading> g_headings;  // clickable ones, as last drawn

ID2D1Factory *g_d2d;
IDWriteFactory *g_dwrite;
ID2D1DCRenderTarget *g_target;
ID2D1SolidColorBrush *g_brush;
IDWriteTextFormat *g_titleFont, *g_deviceFont, *g_rowFont, *g_valueFont, *g_smallFont, *g_rightFont, *g_buttonFont;
HDC g_memory;
HBITMAP g_bitmap;
int g_bitmapWidth, g_bitmapHeight;

int Px(float units) { return static_cast<int>(units * g_dpi / 96.0f + 0.5f); }

D2D1_COLOR_F Rgb(int r, int g, int b, float a = 1.0f) { return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a); }
D2D1_COLOR_F White(float a) { return Rgb(241, 241, 243, a); }
D2D1_COLOR_F Accent() { return Rgb(224, 77, 116); }

// ---------------------------------------------------------------- text

std::wstring Number(double value, int decimals) {
    wchar_t text[32];
    swprintf_s(text, L"%.*f", decimals, value);
    std::wstring out = text;
    std::replace(out.begin(), out.end(), L'.', L',');
    return out;
}

const wchar_t *UnitName(Unit unit) {
    switch (unit) {
    case Unit::Celsius: return L"°C";
    case Unit::Watt: return L"W";
    case Unit::Percent: return L"%";
    case Unit::Megahertz: return L"MHz";
    case Unit::Volt: return L"V";
    case Unit::Rpm: return L"rpm";
    case Unit::Gigabyte: return L"GB";
    case Unit::Terabyte: return L"TB";
    case Unit::MegabytePerSecond: return L"MB/s";
    case Unit::Hours: return L"h";
    }
    return L"";
}

int Decimals(Unit unit, double value) {
    switch (unit) {
    case Unit::Volt: return 3;
    case Unit::Gigabyte:
    case Unit::Terabyte:
    case Unit::MegabytePerSecond: return 1;
    case Unit::Watt: return value < 10 ? 1 : 0;
    default: return 0;
    }
}

std::wstring Shown(double value, Unit unit) {
    if (std::isnan(value)) return L"—";
    return Number(value, Decimals(unit, value)) + (unit == Unit::Celsius || unit == Unit::Percent ? L"" : L" ") + UnitName(unit);
}

D2D1_COLOR_F ValueColor(double value, Unit unit, float alpha) {
    if (unit == Unit::Celsius && value >= 90) return Rgb(255, 92, 92, alpha);
    if (unit == Unit::Celsius && value >= 80) return Rgb(255, 160, 96, alpha);
    return White(alpha);
}

// ---------------------------------------------------------------- recording

std::wstring LogFolder() {
    std::wstring folder;
    PWSTR documents = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents))) folder = std::wstring(documents) + L"\\" + kName;
    CoTaskMemFree(documents);
    return folder;
}

std::string Utf8(const std::wstring &text) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// One CSV file per press of REC, written the way the user's Excel expects it.
struct Recorder {
    FILE *file = nullptr;
    wchar_t separator = L',', decimal = L'.';

    bool Start(const std::vector<Sensor> &list) {
        const std::wstring folder = LogFolder();
        if (folder.empty()) return false;
        CreateDirectoryW(folder.c_str(), nullptr);
        SYSTEMTIME now;
        GetLocalTime(&now);
        wchar_t name[64];
        swprintf_s(name, L"\\%04d-%02d-%02d %02d-%02d-%02d.csv", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
        // c: fflush commits to the disk, so the last seconds before a crash are kept. x: never over another file.
        if (_wfopen_s(&file, (folder + name).c_str(), L"wbcx") != 0) return false;
        wchar_t mark[4];
        if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SDECIMAL, mark, 4)) decimal = mark[0];
        separator = decimal == L',' ? L';' : L',';
        std::wstring line = L"\uFEFFTimp";
        for (const Sensor &sensor : list) {
            std::wstring column = sensor.device + L" - " + sensor.name + L" (" + UnitName(sensor.unit) + L")";
            std::replace(column.begin(), column.end(), separator, L' ');
            line += separator + column;
        }
        return Write(line);
    }

    bool Line(const std::vector<Sensor> &list) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        wchar_t time[32];
        swprintf_s(time, L"%04d-%02d-%02d %02d:%02d:%02d", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
        std::wstring line = time;
        for (const Sensor &sensor : list) {
            line += separator;
            if (std::isnan(sensor.value)) continue;
            wchar_t text[32];
            swprintf_s(text, L"%.3f", sensor.value);
            std::wstring value = text;
            value.erase(value.find_last_not_of(L'0') + 1);
            if (!value.empty() && value.back() == L'.') value.pop_back();
            std::replace(value.begin(), value.end(), L'.', decimal);
            line += value;
        }
        return Write(line);
    }

    bool Write(const std::wstring &line) {
        const std::string bytes = Utf8(line) + "\r\n";
        return fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() && fflush(file) == 0;
    }

    void Stop() {
        if (file) fclose(file);
        file = nullptr;
    }
};

// ---------------------------------------------------------------- sampling

std::vector<std::unique_ptr<Provider>> OpenProviders(std::vector<Sensor> &list) {
    std::vector<std::unique_ptr<Provider>> providers;
    providers.push_back(MakeChipProvider());  // first, so temperatures head the processor's rows
    providers.push_back(MakeSystemProvider());
    providers.push_back(MakeGpuProvider());
    providers.push_back(MakeStorageProvider());
    for (auto &provider : providers) provider->Open(list);
    return providers;
}

std::wstring ReadAll(const std::vector<std::unique_ptr<Provider>> &providers, std::vector<Sensor> &list) {
    std::wstring problem;
    for (auto &provider : providers) {
        provider->Read(list);
        if (problem.empty()) problem = provider->Problem();
    }
    return problem;
}

void SampleThread() {
    std::vector<Sensor> list;
    auto providers = OpenProviders(list);
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_sensors = list;
        g_readings.assign(list.size(), Reading());
    }
    Recorder recorder;
    while (!g_quit) {
        std::wstring problem = ReadAll(providers, list);
        bool written = true;
        if (g_record && !recorder.file) written = recorder.Start(list);
        if (recorder.file && written) {
            if (g_record)
                written = recorder.Line(list);
            else
                recorder.Stop();
        }
        if (!written) {
            recorder.Stop();
            g_record = false;
            g_recordError = true;
        }
        if (g_recordError) problem = L"Înregistrarea s-a oprit: nu pot scrie în Documents\\RemeyMonitor.";
        {
            std::lock_guard<std::mutex> lock(g_lock);
            const bool reset = g_reset.exchange(false);
            for (size_t i = 0; i < list.size(); i++) {
                Reading &reading = g_readings[i];
                if (reset) reading = Reading();
                const double value = list[i].value;
                reading.value = value;
                if (std::isnan(value)) continue;
                reading.low = std::isnan(reading.low) ? value : std::min(reading.low, value);
                reading.high = std::isnan(reading.high) ? value : std::max(reading.high, value);
            }
            g_problem = problem;
        }
        PostMessageW(g_window, WM_SAMPLE, 0, 0);
        // Slower when nobody is looking, but still watching: the maximum during a game is the point.
        WaitForSingleObject(g_wake, g_visible || g_record ? 1000 : 2000);
    }
    recorder.Stop();
}

// ---------------------------------------------------------------- drawing

IDWriteTextFormat *Font(const wchar_t *family, float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT alignment) {
    IDWriteTextFormat *format = nullptr;
    g_dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &format);
    if (!format) return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetTextAlignment(alignment);
    IDWriteInlineObject *dots = nullptr;
    if (SUCCEEDED(g_dwrite->CreateEllipsisTrimmingSign(format, &dots))) {
        const DWRITE_TRIMMING trimming = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        format->SetTrimming(&trimming, dots);
        dots->Release();
    }
    return format;
}

bool InitDrawing() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(&g_dwrite))))
        return false;
    const wchar_t *family = L"Segoe UI Variable Text";
    g_titleFont = Font(L"Segoe UI Variable Display", 16, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_deviceFont = Font(family, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_rowFont = Font(family, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_valueFont = Font(family, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    g_smallFont = Font(family, 11, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_rightFont = Font(family, 11, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);
    g_buttonFont = Font(family, 12, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
    g_memory = CreateCompatibleDC(nullptr);
    return g_titleFont && g_deviceFont && g_rowFont && g_valueFont && g_smallFont && g_rightFont && g_buttonFont && g_memory;
}

bool EnsureTarget() {
    if (g_target) return true;
    // Drawn by the processor: the graphics driver would cost tens of MB of memory for a list of numbers.
    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(g_d2d->CreateDCRenderTarget(&properties, &g_target))) return false;
    if (SUCCEEDED(g_target->CreateSolidColorBrush(White(1), &g_brush))) return true;
    g_target->Release();
    g_target = nullptr;
    return false;
}

bool EnsureBitmap(int width, int height) {
    if (width <= g_bitmapWidth && height <= g_bitmapHeight) return true;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return false;
    SelectObject(g_memory, bitmap);
    if (g_bitmap) DeleteObject(g_bitmap);
    g_bitmap = bitmap;
    g_bitmapWidth = width;
    g_bitmapHeight = height;
    return true;
}

void Fill(float left, float top, float right, float bottom, D2D1_COLOR_F color, float radius = 0) {
    g_brush->SetColor(color);
    const D2D1_RECT_F rect = D2D1::RectF(left, top, right, bottom);
    if (radius > 0)
        g_target->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), g_brush);
    else
        g_target->FillRectangle(rect, g_brush);
}

void Text(const std::wstring &text, IDWriteTextFormat *font, float left, float top, float right, float bottom, D2D1_COLOR_F color) {
    g_brush->SetColor(color);
    g_target->DrawText(text.c_str(), static_cast<UINT32>(text.size()), font, D2D1::RectF(left, top, right, bottom), g_brush,
                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Button(const D2D1_RECT_F &area, const std::wstring &label, D2D1_COLOR_F back, D2D1_COLOR_F color) {
    Fill(area.left, area.top, area.right, area.bottom, back, 8);
    Text(label, g_buttonFont, area.left, area.top, area.right, area.bottom, color);
}

struct Device {
    Group group;
    std::wstring name;
    std::vector<size_t> sensors;
    int details = 0;
};

// Devices by importance, and inside each its sensors by importance.
std::vector<Device> Devices() {
    std::vector<Device> devices;
    for (size_t i = 0; i < g_sensors.size(); i++) {
        const Sensor &sensor = g_sensors[i];
        auto at = std::find_if(devices.begin(), devices.end(),
                               [&](const Device &d) { return d.group == sensor.group && d.name == sensor.device; });
        if (at == devices.end()) at = devices.insert(devices.end(), Device{sensor.group, sensor.device, {}, 0});
        at->sensors.push_back(i);
        if (sensor.detail) at->details++;
    }
    std::stable_sort(devices.begin(), devices.end(), [](const Device &a, const Device &b) { return a.group < b.group; });
    for (Device &device : devices)
        std::stable_sort(device.sensors.begin(), device.sensors.end(), [](size_t a, size_t b) {
            const Sensor &x = g_sensors[a], &y = g_sensors[b];
            return x.detail != y.detail ? y.detail : x.rank < y.rank;
        });
    return devices;
}

void DrawList(float height) {
    const float top = kHeader + kColumns, bottom = height - kFooter;
    g_headings.clear();
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_sensors.empty()) {
        Text(L"Se citesc senzorii…", g_rowFont, 18, top, kWidth - 18, top + 40, White(0.5f));
        g_contentHeight = 0;
        return;
    }
    g_target->PushAxisAlignedClip(D2D1::RectF(0, top, kWidth, bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    const float maxColumn = kWidth - 16, minColumn = maxColumn - kValue, nowColumn = minColumn - kValue;
    float y = top - g_scroll;
    for (const Device &device : Devices()) {
        const bool expanded = g_expanded.count(device.name) != 0;
        if (y + kDevice > top && y < bottom) {
            Fill(8, y + 3, kWidth - 8, y + kDevice - 1, Rgb(164, 34, 66, 0.24f), 11);
            Fill(8, y + 9, 11, y + kDevice - 7, Accent(), 1.5f);
            Text(device.name, g_deviceFont, 20, y + 3, device.details ? kWidth - 100 : kWidth - 20, y + kDevice - 1, White(1));
            if (device.details)
                Text(expanded ? L"mai puțin ▴" : L"detalii ▾", g_rightFont, kWidth - 100, y + 3, maxColumn, y + kDevice - 1, White(0.55f));
        }
        if (device.details) g_headings.push_back({D2D1::RectF(8, std::max(y, top), kWidth - 8, std::min(y + kDevice, bottom)), device.name});
        y += kDevice + 2;
        for (size_t i : device.sensors) {
            const Sensor &sensor = g_sensors[i];
            if (sensor.detail && !expanded) continue;
            if (y + kRow > top && y < bottom) {
                const Reading &reading = g_readings[i];
                const float soft = sensor.detail ? 0.6f : 0.86f;
                Text(sensor.name, g_rowFont, sensor.detail ? 30.0f : 20.0f, y, nowColumn - kValue, y + kRow, White(soft));
                Text(Shown(reading.value, sensor.unit), g_valueFont, nowColumn - kValue, y, nowColumn, y + kRow,
                     ValueColor(reading.value, sensor.unit, 1));
                Text(Shown(reading.low, sensor.unit), g_valueFont, nowColumn, y, minColumn, y + kRow, White(0.45f));
                Text(Shown(reading.high, sensor.unit), g_valueFont, minColumn, y, maxColumn, y + kRow,
                     ValueColor(reading.high, sensor.unit, 0.7f));
            }
            y += kRow;
        }
        y += kGap;
    }
    g_target->PopAxisAlignedClip();
    g_contentHeight = y + g_scroll - top;
}

void DrawFrame(float height) {
    Text(kName, g_titleFont, 18, 0, 200, kHeader, White(1));

    g_closeButton = D2D1::RectF(kWidth - 42, 12, kWidth - 14, 40);
    g_resetButton = D2D1::RectF(kWidth - 122, 12, kWidth - 50, 40);
    g_recordButton = D2D1::RectF(kWidth - 236, 12, kWidth - 130, 40);
    Button(g_closeButton, L"✕", White(0.06f), White(0.7f));
    Button(g_resetButton, L"Reset", White(0.06f), White(0.8f));
    if (g_record) {
        const ULONGLONG seconds = (GetTickCount64() - g_recordStart) / 1000;
        wchar_t label[32];
        swprintf_s(label, L"■  %llu:%02llu:%02llu", seconds / 3600, seconds / 60 % 60, seconds % 60);
        Button(g_recordButton, label, Rgb(164, 34, 66, 0.85f), White(1));
    } else {
        Button(g_recordButton, L"●  REC", Rgb(164, 34, 66, 0.24f), Accent());
    }

    const float maxColumn = kWidth - 16, minColumn = maxColumn - kValue, nowColumn = minColumn - kValue;
    Text(L"Senzor", g_smallFont, 20, kHeader, 200, kHeader + kColumns, White(0.4f));
    Text(L"Acum", g_rightFont, nowColumn - kValue, kHeader, nowColumn, kHeader + kColumns, White(0.4f));
    Text(L"Min", g_rightFont, nowColumn, kHeader, minColumn, kHeader + kColumns, White(0.4f));
    Text(L"Max", g_rightFont, minColumn, kHeader, maxColumn, kHeader + kColumns, White(0.4f));
    Fill(0, kHeader + kColumns - 1, kWidth, kHeader + kColumns, White(0.08f));

    Fill(0, height - kFooter, kWidth, height - kFooter + 1, White(0.08f));
    std::wstring problem;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        problem = g_problem;
    }
    Text(problem, g_smallFont, 18, height - kFooter, kWidth - 120, height, Rgb(255, 160, 96, 0.9f));
    Text(L"made by Remey", g_rightFont, kWidth - 120, height - kFooter, kWidth - 16, height, White(0.3f));
}

void Render(HDC dc) {
    RECT client;
    GetClientRect(g_window, &client);
    if (client.right <= 0 || client.bottom <= 0 || !EnsureTarget() || !EnsureBitmap(client.right, client.bottom)) return;
    if (FAILED(g_target->BindDC(g_memory, &client))) return;
    const float height = client.bottom * 96.0f / g_dpi;
    g_scroll = std::max(0.0f, std::min(g_scroll, g_contentHeight - (height - kHeader - kColumns - kFooter)));
    g_target->SetDpi(static_cast<float>(g_dpi), static_cast<float>(g_dpi));
    g_target->BeginDraw();
    g_target->Clear(Rgb(19, 15, 18));
    g_target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    DrawList(height);
    DrawFrame(height);
    if (g_target->EndDraw() == D2DERR_RECREATE_TARGET) {
        g_brush->Release();
        g_target->Release();
        g_target = nullptr;
        InvalidateRect(g_window, nullptr, FALSE);
        return;
    }
    BitBlt(dc, 0, 0, client.right, client.bottom, g_memory, 0, 0, SRCCOPY);
    if (g_scroll > std::max(0.0f, g_contentHeight - (height - kHeader - kColumns - kFooter)) + 0.5f)
        InvalidateRect(g_window, nullptr, FALSE);
}

// ---------------------------------------------------------------- install and autostart

std::wstring ThisProgram() {
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

// Administrators only may write here, so nothing else can swap the program that starts elevated.
std::wstring InstallFolder() {
    std::wstring folder;
    PWSTR programs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &programs))) folder = std::wstring(programs) + L"\\" + kName;
    CoTaskMemFree(programs);
    return folder;
}

DWORD Run(std::wstring command) {
    STARTUPINFOW startup = {sizeof startup};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
        return 1;
    DWORD code = 1;
    if (WaitForSingleObject(process.hProcess, 20000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code;
}

std::wstring SystemTool(const wchar_t *name) {
    wchar_t folder[MAX_PATH] = L"";
    GetSystemDirectoryW(folder, MAX_PATH);
    return L"\"" + std::wstring(folder) + L"\\" + name + L"\"";
}

bool Autostarts() { return Run(SystemTool(L"schtasks.exe") + L" /query /tn " + kName) == 0; }

void QuitOtherCopy() {
    HWND other = FindWindowW(kName, nullptr);
    if (!other || other == g_window) return;
    DWORD id = 0;
    GetWindowThreadProcessId(other, &id);
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, id);
    PostMessageW(other, WM_QUIT_REQUEST, 0, 0);
    if (process) {
        WaitForSingleObject(process, 8000);
        CloseHandle(process);
    }
}

std::wstring Xml(const std::wstring &text) {
    std::wstring out;
    for (wchar_t c : text) {
        if (c == L'&')
            out += L"&amp;";
        else if (c == L'<')
            out += L"&lt;";
        else if (c == L'>')
            out += L"&gt;";
        else
            out += c;
    }
    return out;
}

// Copies the program to Program Files and has Windows start it, elevated, at logon.
bool EnableAutostart() {
    const std::wstring folder = InstallFolder();
    if (folder.empty()) return false;
    const std::wstring target = folder + L"\\" + kName + L".exe";
    if (_wcsicmp(ThisProgram().c_str(), target.c_str()) != 0) {
        QuitOtherCopy();
        CreateDirectoryW(folder.c_str(), nullptr);
        if (!CopyFileW(ThisProgram().c_str(), target.c_str(), FALSE)) return false;
    }
    wchar_t who[512] = L"";
    ULONG size = 512;
    if (!GetUserNameExW(NameSamCompatible, who, &size)) return false;
    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"<RegistrationInfo><Description>RemeyMonitor</Description></RegistrationInfo>\r\n"
        L"<Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + Xml(who) + L"</UserId></LogonTrigger></Triggers>\r\n"
        L"<Principals><Principal id=\"Author\"><UserId>" + Xml(who) + L"</UserId><LogonType>InteractiveToken</LogonType>"
        L"<RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
        L"<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
        L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries><StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
        L"<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>6</Priority></Settings>\r\n"
        L"<Actions Context=\"Author\"><Exec><Command>" + Xml(target) + L"</Command><Arguments>--startup</Arguments></Exec></Actions>\r\n"
        L"</Task>\r\n";
    const std::wstring file = folder + L"\\task.xml";
    HANDLE out = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const wchar_t mark = 0xFEFF;
    WriteFile(out, &mark, sizeof mark, &written, nullptr);
    WriteFile(out, xml.data(), static_cast<DWORD>(xml.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(out);
    const DWORD code = Run(SystemTool(L"schtasks.exe") + L" /create /f /tn " + kName + L" /xml \"" + file + L"\"");
    DeleteFileW(file.c_str());
    return code == 0;
}

void DisableAutostart() { Run(SystemTool(L"schtasks.exe") + L" /delete /f /tn " + kName); }

int Install() {
    if (!EnableAutostart()) return 1;
    if (Run(SystemTool(L"schtasks.exe") + L" /run /tn " + kName) != 0) return 1;
    for (int i = 0; i < 100; i++, Sleep(100)) {
        if (HWND window = FindWindowW(kName, nullptr)) {
            PostMessageW(window, WM_SHOW_REQUEST, 0, 0);
            return 0;
        }
    }
    return 1;
}

int Uninstall() {
    QuitOtherCopy();
    DisableAutostart();
    const std::wstring folder = InstallFolder();
    if (folder.empty()) return 1;
    const std::wstring program = folder + L"\\" + kName + L".exe";
    if (!DeleteFileW(program.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)  // it is the one running
        MoveFileExW(program.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    if (!RemoveDirectoryW(folder.c_str())) MoveFileExW(folder.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return 0;
}

// Every sensor read twice, to a text file: for checking the numbers.
int Dump(const wchar_t *path) {
    std::vector<Sensor> list;
    auto providers = OpenProviders(list);
    ReadAll(providers, list);
    Sleep(1500);
    const std::wstring problem = ReadAll(providers, list);
    FILE *file = nullptr;
    if (_wfopen_s(&file, path, L"wbx") != 0) return 1;  // a new file only
    for (const Sensor &sensor : list) {
        const std::wstring line = sensor.device + L" | " + sensor.name + L" | " + Shown(sensor.value, sensor.unit) +
                                  (sensor.detail ? L" | detail" : L"") + L"\r\n";
        fputs(Utf8(line).c_str(), file);
    }
    fputs(Utf8(L"problem: " + problem + L"\r\n").c_str(), file);
    fclose(file);
    return 0;
}

// ---------------------------------------------------------------- window

DWORD Setting(const wchar_t *name, DWORD fallback) {
    DWORD value = 0, size = sizeof value;
    return RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS ? value : fallback;
}

void Remember(const wchar_t *name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &value, sizeof value);
}

void SaveWindow() {
    RECT rc;
    if (!IsWindowVisible(g_window) || IsIconic(g_window) || !GetWindowRect(g_window, &rc)) return;
    Remember(L"x", static_cast<DWORD>(rc.left));
    Remember(L"y", static_cast<DWORD>(rc.top));
    Remember(L"height", static_cast<DWORD>((rc.bottom - rc.top) * 96 / static_cast<LONG>(g_dpi)));
}

// Where it was left, if that is still on a screen; else the right side of the main one.
void PlaceWindow() {
    const DWORD none = 0x7FFFFFFF;
    int x = static_cast<int>(Setting(L"x", none)), y = static_cast<int>(Setting(L"y", none));
    HMONITOR monitor = nullptr;
    if (x != static_cast<int>(none) && y != static_cast<int>(none))
        monitor = MonitorFromPoint(POINT{x + 40, y + 10}, MONITOR_DEFAULTTONULL);
    MONITORINFO info = {sizeof info};
    const bool known = monitor != nullptr;
    if (!monitor) monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(monitor, &info);
    SetWindowPos(g_window, nullptr, info.rcWork.left, info.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    g_dpi = GetDpiForWindow(g_window);
    const int width = Px(kWidth);
    const int room = static_cast<int>(info.rcWork.bottom - info.rcWork.top);
    const int height = std::min(Px(static_cast<float>(Setting(L"height", static_cast<DWORD>(kDefaultHeight)))), room);
    if (!known) {
        x = info.rcWork.right - width - Px(24);
        y = info.rcWork.top + (room - height) / 2;
    }
    SetWindowPos(g_window, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

// Short enough to simply wait for.
void FadeIn() {
    UpdateWindow(g_window);  // painted before the first step that can be seen
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (;;) {
        DwmFlush();  // one step per frame on screen
        QueryPerformanceCounter(&now);
        const float t = (now.QuadPart - start.QuadPart) * 1000.0f / frequency.QuadPart / kFadeMs;
        if (t >= 1) break;
        SetLayeredWindowAttributes(g_window, 0, static_cast<BYTE>(kOpacity * t * (2 - t)), LWA_ALPHA);
    }
    SetLayeredWindowAttributes(g_window, 0, kOpacity, LWA_ALPHA);
}

void Show() {
    const bool appearing = !IsWindowVisible(g_window) || IsIconic(g_window);
    if (!IsWindowVisible(g_window)) PlaceWindow();
    if (appearing) SetLayeredWindowAttributes(g_window, 0, 0, LWA_ALPHA);
    ShowWindow(g_window, IsIconic(g_window) ? SW_RESTORE : SW_SHOW);
    // Windows may refuse to give a background program the keyboard; at least come up in front.
    SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(g_window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetForegroundWindow(g_window);
    g_visible = true;
    SetEvent(g_wake);
    InvalidateRect(g_window, nullptr, FALSE);
    if (appearing) FadeIn();
}

void Hide() {
    SaveWindow();
    ShowWindow(g_window, SW_HIDE);
    g_visible = false;
}

void Toggle() {
    if (IsWindowVisible(g_window) && !IsIconic(g_window) && GetForegroundWindow() == g_window)
        Hide();
    else
        Show();
}

void TrayClick() {
    const bool front = GetForegroundWindow() == g_window || GetTickCount64() - g_deactivated < 500;
    if (IsWindowVisible(g_window) && !IsIconic(g_window) && front)
        Hide();
    else
        Show();
}

// Explorer can still be busy right after logon: try again until the icon is in.
void AddTrayIcon() {
    NOTIFYICONDATAW data = {sizeof data};
    data.hWnd = g_window;
    data.uID = 1;
    data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    data.uCallbackMessage = WM_TRAY;
    data.hIcon = static_cast<HICON>(LoadImageW(g_instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wcscpy_s(data.szTip, L"RemeyMonitor (Ctrl+Alt+H)");
    if (Shell_NotifyIconW(NIM_ADD, &data))
        KillTimer(g_window, kTrayTimer);
    else
        SetTimer(g_window, kTrayTimer, 5000, nullptr);
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW data = {sizeof data};
    data.hWnd = g_window;
    data.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &data);
}

void Notify(const wchar_t *text) {
    NOTIFYICONDATAW data = {sizeof data};
    data.hWnd = g_window;
    data.uID = 1;
    data.uFlags = NIF_INFO;
    wcscpy_s(data.szInfoTitle, kName);
    wcsncpy_s(data.szInfo, text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void OpenLogs() {
    const std::wstring folder = LogFolder();
    CreateDirectoryW(folder.c_str(), nullptr);
    // Through Explorer, so the window it opens is not elevated.
    wchar_t windows[MAX_PATH] = L"";
    GetWindowsDirectoryW(windows, MAX_PATH);
    const std::wstring explorer = std::wstring(windows) + L"\\explorer.exe";
    ShellExecuteW(nullptr, L"open", explorer.c_str(), (L"\"" + folder + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

void ShowTrayMenu() {
    const bool autostart = Autostarts();
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, MENU_OPEN, L"Deschide\tCtrl+Alt+H");
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : 0), MENU_AUTOSTART, L"Pornește cu Windows");
    AppendMenuW(menu, MF_STRING, MENU_LOGS, L"Deschide jurnalele");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, MENU_EXIT, L"Ieșire");
    POINT point;
    GetCursorPos(&point);
    SetForegroundWindow(g_window);
    const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, point.x, point.y, 0, g_window, nullptr);
    DestroyMenu(menu);
    if (chosen == MENU_OPEN) Show();
    if (chosen == MENU_LOGS) OpenLogs();
    if (chosen == MENU_EXIT) DestroyWindow(g_window);
    if (chosen == MENU_AUTOSTART) {
        if (autostart)
            DisableAutostart();
        else if (!EnableAutostart())
            Notify(L"Nu am putut activa pornirea cu Windows.");
    }
}

bool Inside(const D2D1_RECT_F &area, float x, float y) { return x >= area.left && x < area.right && y >= area.top && y < area.bottom; }

void Click(float x, float y) {
    if (Inside(g_closeButton, x, y)) {
        Hide();
        return;
    }
    if (Inside(g_resetButton, x, y)) {
        g_reset = true;
        g_recordError = false;
        SetEvent(g_wake);
    } else if (Inside(g_recordButton, x, y)) {
        g_recordStart = GetTickCount64();
        g_recordError = false;
        g_record = !g_record;
        SetEvent(g_wake);
    } else {
        for (const Heading &heading : g_headings)
            if (Inside(heading.area, x, y)) {
                if (!g_expanded.erase(heading.device)) g_expanded.insert(heading.device);
                break;
            }
    }
    InvalidateRect(g_window, nullptr, FALSE);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == g_taskbarCreated && g_taskbarCreated) {  // Explorer (re)started
        AddTrayIcon();
        return 0;
    }
    switch (message) {
    case WM_NCCALCSIZE:
        if (wParam) return 0;  // no frame of Windows' own; all of it is ours
        break;
    case WM_NCHITTEST: {
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(window, &point);
        RECT client;
        GetClientRect(window, &client);
        if (point.y >= client.bottom - Px(6)) return HTBOTTOM;
        if (point.y < Px(4)) return HTTOP;
        const float x = point.x * 96.0f / g_dpi, y = point.y * 96.0f / g_dpi;
        if (y < kHeader && !Inside(g_closeButton, x, y) && !Inside(g_resetButton, x, y) && !Inside(g_recordButton, x, y))
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDBLCLK: return 0;  // never maximised
    case WM_GETMINMAXINFO: {
        MINMAXINFO *limits = reinterpret_cast<MINMAXINFO *>(lParam);
        limits->ptMinTrackSize.x = limits->ptMaxTrackSize.x = Px(kWidth);
        limits->ptMinTrackSize.y = Px(kMinHeight);
        return 0;
    }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wParam);
        const RECT *next = reinterpret_cast<const RECT *>(lParam);
        SetWindowPos(window, nullptr, next->left, next->top, next->right - next->left, next->bottom - next->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    case WM_SIZE: InvalidateRect(window, nullptr, FALSE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        Render(dc);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_SAMPLE:
        if (g_visible) InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: Click(GET_X_LPARAM(lParam) * 96.0f / g_dpi, GET_Y_LPARAM(lParam) * 96.0f / g_dpi); return 0;
    case WM_MOUSEWHEEL:
        g_scroll -= GET_WHEEL_DELTA_WPARAM(wParam) * 3 * kRow / WHEEL_DELTA;
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) Hide();
        return 0;
    case WM_EXITSIZEMOVE: SaveWindow(); return 0;
    case WM_HOTKEY: Toggle(); return 0;
    case WM_SYSCOMMAND:  // restored from the taskbar or Alt+Tab: ease in like every other way of showing it
        if ((wParam & 0xFFF0) == SC_RESTORE && IsIconic(window)) {
            Show();
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) g_deactivated = GetTickCount64();
        break;
    case WM_TIMER:
        if (wParam == kTrayTimer) AddTrayIcon();
        return 0;
    case WM_TRAY:
        if (lParam == WM_LBUTTONUP) TrayClick();
        if (lParam == WM_RBUTTONUP) ShowTrayMenu();
        return 0;
    case WM_SHOW_REQUEST: Show(); return 0;
    case WM_CLOSE: Hide(); return 0;
    case WM_QUIT_REQUEST: DestroyWindow(window); return 0;
    case WM_ENDSESSION:
        if (wParam) {  // shutting down: let the recording be closed properly
            SaveWindow();
            g_record = false;
            SetEvent(g_wake);
        }
        return 0;
    case WM_DESTROY:
        SaveWindow();
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool CreateMain() {
    WNDCLASSEXW type = {sizeof type};
    type.lpfnWndProc = WindowProc;
    type.hInstance = g_instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_APP));
    type.lpszClassName = kName;
    if (!RegisterClassExW(&type)) return false;
    g_window = CreateWindowExW(WS_EX_LAYERED | WS_EX_APPWINDOW, kName, kName, WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_SYSMENU,
                               0, 0, static_cast<int>(kWidth), static_cast<int>(kDefaultHeight), nullptr, nullptr, g_instance, nullptr);
    if (!g_window) return false;
    g_dpi = GetDpiForWindow(g_window);
    SetLayeredWindowAttributes(g_window, 0, kOpacity, LWA_ALPHA);
    const DWORD rounded = 2;                                   // DWMWCP_ROUND
    DwmSetWindowAttribute(g_window, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &rounded, sizeof rounded);
    const COLORREF border = RGB(92, 30, 48);
    DwmSetWindowAttribute(g_window, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof border);
    // Explorer is not elevated; let its tray messages through.
    ChangeWindowMessageFilterEx(g_window, WM_TRAY, MSGFLT_ALLOW, nullptr);
    if (g_taskbarCreated) ChangeWindowMessageFilterEx(g_window, g_taskbarCreated, MSGFLT_ALLOW, nullptr);
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    PROCESS_MITIGATION_REDIRECTION_TRUST_POLICY links = {};
    links.EnforceRedirectionTrust = 1;
    SetProcessMitigationPolicy(ProcessRedirectionTrustPolicy, &links, sizeof links);
    int count = 0;
    wchar_t **arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const std::wstring command = arguments && count > 1 ? arguments[1] : L"";

    if (command == L"--dump" && count > 2) return Dump(arguments[2]);
    if (command == L"--install") return Install();
    if (command == L"--uninstall") return Uninstall();
    if (command == L"--quit") {
        QuitOtherCopy();
        return 0;
    }

    HANDLE only = CreateMutexW(nullptr, TRUE, L"RemeyMonitor.running");
    if (!only || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kName, nullptr)) {
            AllowSetForegroundWindow(ASFW_ANY);
            PostMessageW(other, WM_SHOW_REQUEST, 0, 0);
        }
        return 0;
    }

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_wake || !InitDrawing() || !CreateMain()) return 1;
    std::thread sampler(SampleThread);
    AddTrayIcon();
    if (!RegisterHotKey(g_window, kHotkey, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'H'))
        Notify(L"Ctrl+Alt+H e folosit de alt program. Deschide din iconița de lângă ceas.");
    if (command != L"--startup") Show();

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    g_quit = true;
    g_record = false;
    SetEvent(g_wake);
    sampler.join();
    return 0;
}
