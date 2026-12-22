// AMD graphics through the display driver's own atiadlxx.dll; apart from the ADL context, only getter calls.
#include "sensors.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

// Reduced from AMD's ADL headers: adl_structures.h, adl_defines.h, adl_sdk.h.
//
// Copyright (c) 2016 - 2022 Advanced Micro Devices, Inc. All rights reserved.
//
// MIT LICENSE:
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
constexpr int kAdlMaxPath = 256;
constexpr int kAdlMaxSensors = 256;
constexpr int kAdlAsicIntegrated = 1 << 1;

struct AdapterInfo {
    int iSize;
    int iAdapterIndex;
    char strUDID[kAdlMaxPath];
    int iBusNumber;
    int iDeviceNumber;
    int iFunctionNumber;
    int iVendorID;  // the driver writes AMD's 1002 as a decimal number
    char strAdapterName[kAdlMaxPath];
    char strDisplayName[kAdlMaxPath];
    int iPresent;
    int iExist;
    char strDriverPath[kAdlMaxPath];
    char strDriverPathExt[kAdlMaxPath];
    char strPNPString[kAdlMaxPath];
    int iOSDisplayIndex;
};
static_assert(sizeof(AdapterInfo) == 1572, "layout of ADL's AdapterInfo");

struct SensorData {
    int supported;
    int value;
};
struct PmLogData {
    int size;
    SensorData sensors[kAdlMaxSensors];
};
static_assert(sizeof(PmLogData) == 2052, "layout of ADLPMLogDataOutput");

// From ADL_PMLOG_SENSORS. Clocks are in MHz, voltages in mV.
enum PmLogId {
    kClockGfx = 1,
    kClockMemory = 2,
    kTemperatureEdge = 8,
    kFanRpm = 14,
    kActivityGfx = 19,
    kVoltageGfx = 21,
    kAsicPower = 23,
    kTemperatureHotspot = 27,
    kTemperatureGfx = 28
};

using AdlContext = void *;
using AdlMalloc = void *(__stdcall *)(int);

void *__stdcall AdlAlloc(int size) { return std::malloc(static_cast<size_t>(size)); }

struct Api {
    int (*create)(AdlMalloc, int, AdlContext *) = nullptr;
    int (*destroy)(AdlContext) = nullptr;
    int (*count)(AdlContext, int *) = nullptr;
    int (*info)(AdlContext, AdapterInfo *, int) = nullptr;
    int (*family)(AdlContext, int, int *, int *) = nullptr;
    int (*query)(AdlContext, int, PmLogData *) = nullptr;
    int (*memoryUsed)(AdlContext, int, int *) = nullptr;
};

template <class F>
bool Load(HMODULE dll, const char *name, F &function) {
    function = reinterpret_cast<F>(GetProcAddress(dll, name));
    return function != nullptr;
}

struct Spec {
    PmLogId id;
    const wchar_t *name;
    Unit unit;
    Rank rank;
    double scale;
};

const Spec kDiscrete[] = {
    {kTemperatureEdge, L"Temperatură", Unit::Celsius, Rank::Temperature, 1},
    {kTemperatureHotspot, L"Temperatură hotspot", Unit::Celsius, Rank::Temperature, 1},
    {kAsicPower, L"Consum cip", Unit::Watt, Rank::Power, 1},  // the chip alone, not the whole board
    {kActivityGfx, L"Sarcină", Unit::Percent, Rank::Load, 1},
    {kClockGfx, L"Frecvență nucleu", Unit::Megahertz, Rank::Clock, 1},
    {kClockMemory, L"Frecvență memorie", Unit::Megahertz, Rank::Clock, 1},
    {kVoltageGfx, L"Tensiune nucleu", Unit::Volt, Rank::Voltage, 0.001},
    {kFanRpm, L"Ventilator", Unit::Rpm, Rank::Fan, 1},
};

// No power here: on an integrated part ASIC_POWER is that of the whole processor package.
const Spec kIntegrated[] = {
    {kTemperatureGfx, L"Temperatură", Unit::Celsius, Rank::Temperature, 1},
    {kActivityGfx, L"Sarcină", Unit::Percent, Rank::Load, 1},
    {kClockGfx, L"Frecvență nucleu", Unit::Megahertz, Rank::Clock, 1},
};

double Value(const PmLogData &data, const Spec &spec) {
    const SensorData &sensor = data.sensors[spec.id];
    if (!sensor.supported) return NAN;
    // A temperature of 0 or an absurd one is not a reading.
    if (spec.unit == Unit::Celsius && (sensor.value <= 0 || sensor.value >= 200)) return NAN;
    return sensor.value * spec.scale;
}

// "AMD Radeon(TM) Graphics" -> "Radeon Graphics"
std::wstring CleanName(const char (&raw)[kAdlMaxPath]) {
    std::wstring name(raw, raw + strnlen(raw, kAdlMaxPath));
    for (const wchar_t *junk : {L"(TM)", L"(R)", L"AMD "})
        for (size_t at; (at = name.find(junk)) != std::wstring::npos;) name.erase(at, wcslen(junk));
    name.erase(name.find_last_not_of(L' ') + 1);
    return name;
}

struct Channel {
    size_t sensor;
    const Spec *spec;
};

struct Card {
    std::wstring device;
    int bus = 0;
    int adapter = 0;  // ADL's index of one of the card's outputs
    bool integrated = false;
    std::vector<Channel> channels;
    size_t memory = SIZE_MAX;  // index of the video memory sensor, if it has one
    int failures = 0;
};

constexpr int kFailuresBeforeReconnect = 3;
constexpr ULONGLONG kReconnectEveryMs = 30000;

class GpuProvider final : public Provider {
public:
    ~GpuProvider() override {
        Disconnect();
        if (dll_) FreeLibrary(dll_);
    }

    void Open(std::vector<Sensor> &list) override {
        try {
            AddCards(list);
        } catch (...) {
            problem_ = L"Nu pot citi plăcile video AMD.";
        }
    }

    void Read(std::vector<Sensor> &list) override {
        bool lost = false;
        for (Card &card : cards_) {
            PmLogData data;
            const bool ok = Query(card.adapter, data);
            card.failures = ok ? 0 : std::min(card.failures + 1, kFailuresBeforeReconnect);
            lost = lost || card.failures == kFailuresBeforeReconnect;
            for (const Channel &channel : card.channels)
                list[channel.sensor].value = ok ? Value(data, *channel.spec) : NAN;
            if (card.memory != SIZE_MAX) list[card.memory].value = MemoryUsed(card.adapter);
        }
        // A driver reset or update may leave the context dead, so a new one is tried.
        if (lost && GetTickCount64() >= retryAt_) Reconnect();
    }

    std::wstring Problem() const override {
        if (!problem_.empty()) return problem_;
        for (const Card &card : cards_)
            if (card.failures == kFailuresBeforeReconnect)
                return L"Nu pot citi senzorii plăcii video " + card.device + L".";
        return std::wstring();
    }

private:
    bool Connect() {
        // 1: present adapters only.
        if (api_.create(AdlAlloc, 1, &context_) >= 0) return true;
        context_ = nullptr;
        return false;
    }

    void Disconnect() {
        if (context_) api_.destroy(context_);
        context_ = nullptr;
    }

    // One entry per PCI bus: ADL lists an adapter for every display output of a card.
    std::vector<AdapterInfo> Adapters() const {
        std::vector<AdapterInfo> cards;
        int count = 0;
        if (api_.count(context_, &count) < 0 || count <= 0) return cards;
        std::vector<AdapterInfo> all(static_cast<size_t>(count));
        if (api_.info(context_, all.data(), count * static_cast<int>(sizeof(AdapterInfo))) < 0) return cards;
        for (const AdapterInfo &adapter : all) {
            if (adapter.iVendorID != 1002 && adapter.iVendorID != 0x1002) continue;
            const bool seen = std::any_of(cards.begin(), cards.end(), [&](const AdapterInfo &card) {
                return card.iBusNumber == adapter.iBusNumber;
            });
            if (!seen) cards.push_back(adapter);
        }
        return cards;
    }

    bool Query(int adapter, PmLogData &data) const {
        data = PmLogData{};
        data.size = sizeof data;
        return context_ && api_.query(context_, adapter, &data) >= 0;
    }

    // In GB, from ADL's figure in MB.
    double MemoryUsed(int adapter) const {
        int megabytes = -1;
        if (!context_ || api_.memoryUsed(context_, adapter, &megabytes) < 0 || megabytes < 0) return NAN;
        return megabytes / 1024.0;
    }

    void AddCards(std::vector<Sensor> &list) {
        dll_ = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll_) {
            // Without the file there is simply no AMD graphics in this PC.
            if (GetLastError() != ERROR_MOD_NOT_FOUND) problem_ = L"Nu pot încărca biblioteca driverului AMD (atiadlxx.dll).";
            return;
        }
        const bool loaded = Load(dll_, "ADL2_Main_Control_Create", api_.create) &&
                            Load(dll_, "ADL2_Main_Control_Destroy", api_.destroy) &&
                            Load(dll_, "ADL2_Adapter_NumberOfAdapters_Get", api_.count) &&
                            Load(dll_, "ADL2_Adapter_AdapterInfo_Get", api_.info) &&
                            Load(dll_, "ADL2_Adapter_ASICFamilyType_Get", api_.family) &&
                            Load(dll_, "ADL2_New_QueryPMLogData_Get", api_.query) &&
                            Load(dll_, "ADL2_Adapter_DedicatedVRAMUsage_Get", api_.memoryUsed);
        if (!loaded || !Connect()) {
            problem_ = L"Driverul AMD nu răspunde, plăcile video nu pot fi citite.";
            return;
        }

        std::vector<Card> found;
        for (const AdapterInfo &adapter : Adapters()) {
            Card card;
            card.bus = adapter.iBusNumber;
            card.adapter = adapter.iAdapterIndex;
            card.device = CleanName(adapter.strAdapterName);
            int types = 0, valid = 0;
            if (api_.family(context_, card.adapter, &types, &valid) < 0) {
                problem_ = L"Nu pot citi senzorii plăcii video " + card.device + L".";
                continue;
            }
            card.integrated = (types & valid & kAdlAsicIntegrated) != 0;
            if (card.integrated) card.device += L" (integrată)";
            found.push_back(std::move(card));
        }
        if (found.empty()) {
            if (problem_.empty()) problem_ = L"Driverul AMD nu raportează nicio placă video.";
            return;
        }
        std::stable_sort(found.begin(), found.end(),
                         [](const Card &a, const Card &b) { return a.integrated < b.integrated; });

        for (Card &card : found) {
            PmLogData data;
            if (!Query(card.adapter, data)) {
                problem_ = L"Nu pot citi senzorii plăcii video " + card.device + L".";
                continue;
            }
            // Two identical cards still need two headings.
            const std::wstring model = card.device;
            for (int number = 2; std::any_of(cards_.begin(), cards_.end(),
                                             [&](const Card &other) { return other.device == card.device; });
                 number++)
                card.device = model + L" #" + std::to_wstring(number);

            const Spec *spec = card.integrated ? std::begin(kIntegrated) : std::begin(kDiscrete);
            const Spec *end = card.integrated ? std::end(kIntegrated) : std::end(kDiscrete);
            for (; spec != end; spec++) {
                if (!data.sensors[spec->id].supported) continue;
                card.channels.push_back({list.size(), spec});
                list.push_back({Group::Gpu, card.device, spec->name, spec->unit, spec->rank});
            }
            // The first of these calls takes a few hundred ms, so it is made here.
            if (!card.integrated && !std::isnan(MemoryUsed(card.adapter))) {
                card.memory = list.size();
                list.push_back({Group::Gpu, card.device, L"Memorie video folosită", Unit::Gigabyte, Rank::Capacity});
            }
            cards_.push_back(std::move(card));
        }
    }

    void Reconnect() {
        retryAt_ = GetTickCount64() + kReconnectEveryMs;
        Disconnect();
        if (!Connect()) return;
        try {
            // The adapter indices may have moved; the bus of a card does not.
            for (const AdapterInfo &adapter : Adapters())
                for (Card &card : cards_)
                    if (card.bus == adapter.iBusNumber) card.adapter = adapter.iAdapterIndex;
        } catch (...) {
            // Out of memory: the old indices stay and the next retry tries again.
        }
    }

    HMODULE dll_ = nullptr;
    Api api_;
    AdlContext context_ = nullptr;
    std::vector<Card> cards_;
    std::wstring problem_;  // set once, while opening
    ULONGLONG retryAt_ = 0;
};

}  // namespace

std::unique_ptr<Provider> MakeGpuProvider() { return std::make_unique<GpuProvider>(); }
